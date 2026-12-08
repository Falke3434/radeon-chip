/* SPDX-License-Identifier: MIT */
/*
 * rchip_cursor.c -- hardware mouse pointer and vertical blank state
 * (DCE4 and newer).
 *
 * Cursor: Linux radeon_cursor.c, DCE4 branch: 64x64 ARGB image in VRAM
 * (4 KB aligned), CUR_CONTROL enable + mode 24.8 + urgent 1/2, surface
 * address, position/hot spot/size, all under CUR_UPDATE lock.  Mode 24.8
 * NOT premultiplied (as RadeonHD.chip 3.7, CUR_CONTROL 0x301): the AISS
 * truecolour pointer has straight alpha; the classic colours are opaque,
 * where both modes give the same.  Position is in surface coordinates on AVIVO and newer
 * (radeon_cursor_move_locked adds the CRTC pan offset), i.e. bitmap
 * coordinates plus the surface skew of rchip_scanout.c.  Negative
 * positions use the hot spot register as clip origin, as Linux does.
 * The cursor engine reads the image as little-endian dwords 0xAARRGGBB;
 * the CPU writes them byte-reversed.
 *
 * Truecolour (AISS) pointer: bi+1638 (boardinfo_sprite_argb, see
 * boardinfo.h), as RadeonHD.chip 3.7 and RadeonRX.chip use it.  Without
 * it the classic image below.
 *
 * Picasso96 sprite image (bi->MouseImage): row 0 is a header; per row a data and a mask
 * word (16 bits wide, 32 bits for sprites wider than 16); colour index
 * (mask << 1) | data, 0 transparent, 1..3 = SetSpriteColor 0..2.
 * bi->MouseX/MouseY are taken as the top-left corner of the image (the
 * UAE P96 board emulation, picasso96.c, uses them the same way).
 *
 * Vertical blank: no interrupt (that needs the IH ring and the RLC
 * microcode); WaitVerticalSync, GetVSyncState and GetCurrentY read the
 * CRTC scan position (radeon_get_crtc_scanoutpos(), DCE4 branch).
 */

#include "rchip/rchip.h"

#define EG_CUR_CONTROL                  0x6998
#define   EG_CURSOR_EN                  (1u << 0)
#define   EG_CURSOR_MODE(x)             (((uint32)(x) & 0x3) << 8)
#define   EG_CURSOR_24_8_PRE_MULT       2
#define   EG_CURSOR_24_8_UNPREMULT      3
#define   EG_CURSOR_URGENT_CONTROL(x)   (((uint32)(x) & 0x7) << 24)
#define   EG_CURSOR_URGENT_1_2          4
#define EG_CUR_SURFACE_ADDRESS          0x699c
#define EG_CUR_SIZE                     0x69a0
#define EG_CUR_SURFACE_ADDRESS_HIGH     0x69a4
#define EG_CUR_POSITION                 0x69a8
#define EG_CUR_HOT_SPOT                 0x69ac
#define EG_CUR_UPDATE                   0x69b8
#define   EG_CURSOR_UPDATE_LOCK         (1u << 16)
#define EG_CRTC_V_TOTAL                 0x6e1c
#define EG_CRTC_V_BLANK_START_END       0x6e34
#define EG_CRTC_STATUS_POSITION         0x6e90

#define CUR_W 64
#define CUR_H 64

static void cur_lock(struct RChip *rc, BOOL lock)
{
    uint32 o = radeon_eg_crtc_offset(rc->crtc);
    uint32 v = rad_rreg32(&rc->rs, EG_CUR_UPDATE + o);
    v = lock ? (v | EG_CURSOR_UPDATE_LOCK) : (v & ~EG_CURSOR_UPDATE_LOCK);
    rad_wreg32(&rc->rs, EG_CUR_UPDATE + o, v);
}

static void cur_show(struct RChip *rc, BOOL on)
{
    uint32 o = radeon_eg_crtc_offset(rc->crtc);
    uint64 a = rchip_cursor_gpu(rc);
    cur_lock(rc, TRUE);
    if (on) {
        rad_wreg32(&rc->rs, EG_CUR_SURFACE_ADDRESS_HIGH + o, (uint32)(a >> 32));
        rad_wreg32(&rc->rs, EG_CUR_SURFACE_ADDRESS + o, (uint32)a & 0xfffff000u);
        rad_wreg32(&rc->rs, EG_CUR_CONTROL + o, EG_CURSOR_EN |
                   EG_CURSOR_MODE(EG_CURSOR_24_8_UNPREMULT) |
                   EG_CURSOR_URGENT_CONTROL(EG_CURSOR_URGENT_1_2));
    } else {
        rad_wreg32(&rc->rs, EG_CUR_CONTROL + o,
                   EG_CURSOR_MODE(EG_CURSOR_24_8_UNPREMULT) |
                   EG_CURSOR_URGENT_CONTROL(EG_CURSOR_URGENT_1_2));
    }
    cur_lock(rc, FALSE);
}

/* radeon_cursor_move_locked(), DCE4+ (x, y: surface coordinates) */
static void cur_move(struct RChip *rc, int x, int y)
{
    uint32 o = radeon_eg_crtc_offset(rc->crtc);
    int xo = 0, yo = 0;
    if (x < 0) { xo = -x < CUR_W - 1 ? -x : CUR_W - 1; x = 0; }
    if (y < 0) { yo = -y < CUR_H - 1 ? -y : CUR_H - 1; y = 0; }
    cur_lock(rc, TRUE);
    rad_wreg32(&rc->rs, EG_CUR_POSITION + o, ((uint32)x << 16) | (uint32)y);
    rad_wreg32(&rc->rs, EG_CUR_HOT_SPOT + o, ((uint32)xo << 16) | (uint32)yo);
    rad_wreg32(&rc->rs, EG_CUR_SIZE + o, ((uint32)(CUR_W - 1) << 16) | (CUR_H - 1));
    cur_lock(rc, FALSE);
}

static BOOL rchip_SetSprite(struct BoardInfo *bi, BOOL activate, RGBFTYPE format)
{
    (void)bi; (void)format;
    struct RChip *rc = g_rchip;
    if (!rc || rc->resetting || !rc->cursor_ok) return FALSE;
    rc->cursor_on = activate;
    cur_show(rc, activate);
    return activate;
}

static void rchip_SetSpritePosition(struct BoardInfo *bi, WORD x, WORD y, RGBFTYPE format)
{
    (void)format;
    struct RChip *rc = g_rchip;
    if (!rc || rc->resetting || !rc->cursor_ok) return;
    /* Picasso96: x/y are bitmap coordinates; the cursor is placed relative
     * to the visible part: sprite_xpos = XPos - bi->XOffset,
     * sprite_ypos = YPos - bi->YOffset (P96 driver development docs,
     * CirrusGD5434.chip SetSpritePosition).  Without panning both are 0. */
    int px = (int)x - (bi ? (int)bi->XOffset : 0);
    int py = (int)y - (bi ? (int)bi->YOffset : 0);
    cur_move(rc, px + (int)rc->scan_skew, py);
}

static void rchip_SetSpriteImage(struct BoardInfo *bi, RGBFTYPE format)
{
    (void)format;
    struct RChip *rc = g_rchip;
    if (!rc || rc->resetting || !rc->cursor_ok || !bi) return;
    volatile uint32 *cur = (volatile uint32 *)rchip_cursor_cpu(rc);
    const uint32 *argb = boardinfo_sprite_argb(bi);
    if (argb) {
        /* truecolour pointer: width/height from the low bytes of the two
         * UWORDs (as RadeonHD.chip/RadeonRX.chip), pixels from +8, rows of
         * width x 4 bytes; 0 x 0 hides the pointer (all transparent) */
        uint32 hdr = argb[0], w = (hdr >> 16) & 0xffu, h = hdr & 0xffu;
        uint32 cw = w > CUR_W ? CUR_W : w, ch = h > CUR_H ? CUR_H : h;
        const uint32 *px = argb + 2;
        for (uint32 row = 0; row < CUR_H; row++)
            for (uint32 col = 0; col < CUR_W; col++) {
                uint32 v = 0;
                if (row < ch && col < cw) {
                    v = px[row * w + col];
                    v = (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
                }
                cur[row * CUR_W + col] = v;
            }
        cur_move(rc, (int)bi->MouseX + (int)rc->scan_skew, (int)bi->MouseY);
        if (rc->cursor_on)
            cur_show(rc, TRUE);
        return;
    }
    UBYTE *img = (UBYTE *)bi->MouseImage;
    UBYTE mw = bi->MouseWidth, mh = bi->MouseHeight;
    if (mw > CUR_W) mw = CUR_W;
    if (mh > CUR_H) mh = CUR_H;

    /* colours as the cursor reads them: LE 0xAARRGGBB, opaque, so
     * premultiplied = plain; stored byte-reversed for the BE CPU */
    uint32 colors[4];
    colors[0] = 0;
    for (int c = 0; c < 3; c++) {
        uint32 argb = 0xff000000u | ((uint32)rc->cursor_rgb[c][0] << 16) |
                      ((uint32)rc->cursor_rgb[c][1] << 8) | rc->cursor_rgb[c][2];
        colors[c + 1] = (argb >> 24) | ((argb >> 8) & 0xff00u) |
                        ((argb << 8) & 0xff0000u) | (argb << 24);
    }

    BOOL wide = mw > 16;
    for (int row = 0; row < CUR_H; row++) {
        uint32 data = 0, mask = 0;
        if (img && row < mh) {
            if (wide) {
                const uint32 *s = (const uint32 *)(img + (uint32)(row + 1) * 8);
                data = s[0]; mask = s[1];
            } else {
                const uint16 *s = (const uint16 *)(img + (uint32)(row + 1) * 4);
                data = (uint32)s[0] << 16; mask = (uint32)s[1] << 16;
            }
        }
        for (int col = 0; col < CUR_W; col++) {
            uint32 v = 0;
            if (col < mw && col < 32) {
                uint32 bit = 1u << (31 - col);
                v = colors[((mask & bit) ? 2 : 0) | ((data & bit) ? 1 : 0)];
            }
            cur[row * CUR_W + col] = v;
        }
    }
    cur_move(rc, (int)bi->MouseX + (int)rc->scan_skew, (int)bi->MouseY);
    if (rc->cursor_on)
        cur_show(rc, TRUE);
}

static void rchip_SetSpriteColor(struct BoardInfo *bi, UBYTE idx,
                                 UBYTE r, UBYTE g, UBYTE b, RGBFTYPE format)
{
    (void)bi; (void)format;
    struct RChip *rc = g_rchip;
    if (!rc || idx > 2) return;
    rc->cursor_rgb[idx][0] = r;
    rc->cursor_rgb[idx][1] = g;
    rc->cursor_rgb[idx][2] = b;
}

/* ---------------------------------------------------------------------
 * Vertical blank (polled)
 * --------------------------------------------------------------------- */
static BOOL in_vblank(struct RChip *rc, uint32 *line)
{
    uint32 o = radeon_eg_crtc_offset(rc->crtc);
    uint32 vbl = rad_rreg32(&rc->rs, EG_CRTC_V_BLANK_START_END + o);
    uint32 pos = rad_rreg32(&rc->rs, EG_CRTC_STATUS_POSITION + o);
    uint32 vpos = pos & 0x1fff;
    uint32 vbl_start = vbl & 0x1fff, vbl_end = (vbl >> 16) & 0x1fff;
    if (line) {
        uint32 vtotal = (rad_rreg32(&rc->rs, EG_CRTC_V_TOTAL + o) & 0x1fff) + 1;
        *line = vpos >= vbl_end ? vpos - vbl_end : vpos + vtotal - vbl_end;
    }
    return vpos >= vbl_start || vpos < vbl_end;
}

static void rchip_WaitVerticalSync(struct BoardInfo *bi, BOOL beam)
{
    (void)bi; (void)beam;
    struct RChip *rc = g_rchip;
    if (!rc || rc->crtc < 0 || !rc->display_on) return;
    unsigned long t0 = radeon_jiffies();
    if (!t0) return;                            /* no time base: no timeout */
    while (in_vblank(rc, NULL))                 /* leave the current blank */
        if (radeon_jiffies() - t0 > 100) return;
    while (!in_vblank(rc, NULL))                /* wait for the next one */
        if (radeon_jiffies() - t0 > 100) return;
}

static BOOL rchip_GetVSyncState(struct BoardInfo *bi, BOOL toggle)
{
    (void)bi; (void)toggle;
    struct RChip *rc = g_rchip;
    if (!rc || rc->crtc < 0) return FALSE;
    return in_vblank(rc, NULL);
}

static ULONG rchip_GetCurrentY(struct BoardInfo *bi)
{
    (void)bi;
    struct RChip *rc = g_rchip;
    uint32 line = 0;
    if (!rc || rc->crtc < 0) return 0;
    in_vblank(rc, &line);
    return line;
}

/* After a mode change: the CRTC was reprogrammed, set the pointer again. */
void rchip_cursor_restore(struct RChip *rc)
{
    if (rc->cursor_ok && rc->cursor_on && rc->bi) {
        cur_move(rc, (int)rc->bi->MouseX + (int)rc->scan_skew, (int)rc->bi->MouseY);
        cur_show(rc, TRUE);
    }
}

/* Hooks the sprite and vertical blank slots; the cursor needs a running
 * CRTC (DCE4+) and the reserved VRAM block. */
void rchip_cursor_init(struct RChip *rc, struct BoardInfo *bi)
{
    bi->WaitVerticalSync  = rchip_WaitVerticalSync;
    bi->GetVSyncState     = rchip_GetVSyncState;
    bi->GetCurrentY       = rchip_GetCurrentY;
    bi->SetSprite         = rchip_SetSprite;
    bi->SetSpritePosition = rchip_SetSpritePosition;
    bi->SetSpriteImage    = rchip_SetSpriteImage;
    bi->SetSpriteColor    = rchip_SetSpriteColor;

    rc->cursor_ok = rc->crtc >= 0 && rchip_cursor_cpu(rc) != NULL;
    if (!rc->cursor_ok) {
        DCHIP("cursor: no running CRTC or no reserved VRAM -- software pointer");
        return;
    }
    volatile uint32 *cur = (volatile uint32 *)rchip_cursor_cpu(rc);
    for (int i = 0; i < CUR_W * CUR_H; i++) cur[i] = 0;
    cur_show(rc, FALSE);
    bi->Flags |= BIF_HARDWARESPRITE;
    DCHIP("cursor: hardware pointer on CRTC%d, image at GPU 0x%08lx%08lx",
          rc->crtc, (unsigned long)(rchip_cursor_gpu(rc) >> 32),
          (unsigned long)rchip_cursor_gpu(rc));
}
