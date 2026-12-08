/* SPDX-License-Identifier: MIT */
/*
 * rchip_p96.c -- radeon.chip's BoardInfo function table: display state,
 * memory layout, pixel clocks.
 *
 * Card memory: rchip_mem.c.  Drawing: rchip_accel.c replaces the slots
 * the DMA engine accelerates; all other drawing slots stay with
 * graphics.library's own routines.  Cursor and vertical blank:
 * rchip_cursor.c.  Picasso96's display calls (SetGC, SetPanning,
 * SetDisplay, SetColorArray) go to rchip_scanout.c.
 */

#include "rchip/rchip.h"

/* -----------------------------------------------------------------------
 * Slots without function on a Radeon (planar VGA-era registers): log the
 * first call, then stay silent.
 * ----------------------------------------------------------------------- */
static volatile uint32 stub_seen_mask = 0;

static inline void stub_log_once(uint32 bit, const char *name)
{
    uint32 m = 1U << bit;
    if (!(stub_seen_mask & m)) {
        stub_seen_mask |= m;
        DCHIP("STUB: %s called (BoardInfo vtable slot bit=%lu) -- no-op",
              name, (unsigned long)bit);
    }
}

#define STUB_VOID(NAME, BIT)                                                  \
    static void stub_##NAME(void) { stub_log_once((BIT), #NAME); }

STUB_VOID(SetClock,      0)
STUB_VOID(SetMemoryMode, 1)
STUB_VOID(SetWriteMask,  2)
STUB_VOID(SetClearMask,  3)
STUB_VOID(SetReadPlane,  4)
STUB_VOID(WaitBlitter,   5)     /* replaced by rchip_accel.c if the engine runs */
STUB_VOID(ResetChip,     6)

/* -----------------------------------------------------------------------
 * Memory layout
 * ----------------------------------------------------------------------- */

/* Rows aligned as Linux radeon_align_pitch() does for AVIVO and newer
 * (every family handled here): width rounded up to 256 / 128 / 64 pixels
 * for 1 / 2 / 4 bytes per pixel, i.e. 256-byte rows.  The display engine
 * takes the pitch in pixels (GRPH_PITCH), so screen bitmaps must follow
 * this rule to be scanned out directly. */
uint32 rchip_pitch_pixels(uint32 width, uint32 bpp)
{
    uint32 mask = (bpp == 1) ? 255 : (bpp == 2) ? 127 : 63;
    return (width + mask) & ~mask;
}

static UWORD rchip_CalculateBytesPerRow(struct BoardInfo *bi, UWORD width,
                                        RGBFTYPE format)
{
    (void)bi;
    ULONG bpp = rchip_format_bpp(format);
    ULONG bpr = rchip_pitch_pixels(width, bpp) * bpp;
    return (UWORD)(bpr > 0xFFFFu ? 0xFFFFu : bpr);
}

static APTR rchip_CalculateMemory(struct BoardInfo *bi, ULONG mem, RGBFTYPE format)
{
    (void)bi; (void)format;
    return (APTR)mem;       /* board memory is linear, no aliasing windows */
}

static ULONG rchip_GetCompatibleFormats(struct BoardInfo *bi, RGBFTYPE format)
{
    (void)bi; (void)format;
    return RGBFF_CLUT | RGBFF_R5G6B5 | RGBFF_A8R8G8B8;
}

/* -----------------------------------------------------------------------
 * Pixel clocks: the ascending table of rchip_modes.c.  A size radeon.chip
 * offers keeps its exact mode clock; anything else gets the nearest table
 * clock.  The timing itself is found by size when the mode is set
 * (rchip_scanout.c), or taken from the ModeInfo.
 * ----------------------------------------------------------------------- */
static ULONG rchip_ResolvePixelClock(struct BoardInfo *bi, struct ModeInfo *mi,
                                     ULONG pixelClock, RGBFTYPE format)
{
    struct RChip *rc = g_rchip;
    (void)bi; (void)format;
    if (!mi || !rc) return 0;

    uint32 khz = pixelClock / 1000, exact = 0;
    for (int i = 0; i < rc->n_modes; i++)
        if (rc->modes[i].w == mi->Width && rc->modes[i].h == mi->Height) {
            exact = rc->modes[i].clock_hz;
            khz   = exact / 1000;
            break;
        }
    uint32 idx = rchip_clock_index(rc, khz);
    mi->PixelClock = exact ? exact : rchip_clock_khz(rc, idx) * 1000;
    mi->clock      = (UBYTE)idx;
    mi->clock_div  = 1;
    return idx;
}

static ULONG rchip_GetPixelClock(struct BoardInfo *bi, struct ModeInfo *mi,
                                 ULONG index, RGBFTYPE format)
{
    struct RChip *rc = g_rchip;
    (void)bi; (void)mi; (void)format;
    return rc ? rchip_clock_khz(rc, index) * 1000 : 0;
}

/* -----------------------------------------------------------------------
 * Display state
 * ----------------------------------------------------------------------- */
static void rchip_SetGC(struct BoardInfo *bi, struct ModeInfo *mi, BOOL border)
{
    if (g_rchip && g_rchip->resetting) return;
    (void)border;
    struct RChip *rc = g_rchip;
    if (!mi || !rc) return;

    RGBFTYPE fmt;
    if (mi->Depth <= 8)       fmt = RGBFB_CLUT;
    else if (mi->Depth <= 16) fmt = RGBFB_R5G6B5;
    else                      fmt = RGBFB_A8R8G8B8;

    bi->ModeInfo  = mi;
    bi->Depth     = mi->Depth;
    bi->RGBFormat = fmt;

    uint32 bpp=rchip_format_bpp(fmt);
    if(rc->rs.chip==CHIP_CAYMAN && !rchip_accel_sync_checked(rc)) return;
    if (rc->mode == mi && rc->width == mi->Width && rc->height == mi->Height &&
        (rc->rs.chip==CHIP_CAYMAN?rc->mode_bpp==bpp:rc->format==fmt)) {
        if (rc->rs.chip == CHIP_CAYMAN && rc->kms) {
            rchip_mode_switch(rc, mi);
            rchip_scanout_apply(rc);
        }
        return;
    }
    rc->mode   = mi;
    rc->width  = mi->Width;
    rc->height = mi->Height;
    rc->mode_bpp=bpp;
    if(rc->rs.chip!=CHIP_CAYMAN || !rc->scan_mem) rc->format = fmt;
    DCHIP("SetGC: %ux%u depth %u, pixel clock %lu Hz",
          (unsigned)mi->Width, (unsigned)mi->Height, (unsigned)mi->Depth,
          (unsigned long)mi->PixelClock);
    rchip_mode_switch(rc, mi);
    rchip_scanout_apply(rc);
}

static void rchip_SetPanning(struct BoardInfo *bi, APTR mem, UWORD width,
                             WORD xOff, WORD yOff, RGBFTYPE format)
{
    if (g_rchip && g_rchip->resetting) return;
    struct RChip *rc = g_rchip;
    if (bi) {
        bi->XOffset = xOff;
        bi->YOffset = yOff;
    }
    if (!rc) return;
    if (rc->scan_mem != mem || rc->scan_width != width || rc->format != format) {
        DCHIP("SetPanning: mem=%p (VRAM +0x%lx) width %u, offset %d,%d, format %ld",
              mem, (unsigned long)((UBYTE *)mem - rc->vram_cpu),
              (unsigned)width, (int)xOff, (int)yOff, (long)format);
    }
    rc->scan_mem   = mem;
    rc->scan_width = width;
    rc->pan_x      = xOff;
    rc->pan_y      = yOff;
    rc->format     = format;
    rchip_scanout_apply(rc);
}

static BOOL rchip_SetDisplay(struct BoardInfo *bi, BOOL enabled)
{
    if (g_rchip && g_rchip->resetting) return TRUE;
    (void)bi;
    if (g_rchip) {
        g_rchip->display_on = enabled ? TRUE : FALSE;
        rchip_scanout_apply(g_rchip);
    }
    DCHIP("SetDisplay(%ld)", (long)enabled);
    if (g_rchip) rchip_accel_stats(g_rchip, TRUE);
    return TRUE;
}

static BOOL rchip_SetSwitch(struct BoardInfo *bi, BOOL enabled)
{
    (void)bi;
    DCHIP("SetSwitch(%ld)", (long)enabled);
    return TRUE;
}

/* bi->CLUT holds the new palette; only 8-bit screens use it (16 and
 * 32 bpp keep the linear ramp rchip_scanout_apply loaded). */
static void rchip_SetColorArray(struct BoardInfo *bi, UWORD start, UWORD count)
{
    if (g_rchip && g_rchip->resetting) return;
    struct RChip *rc = g_rchip;
    (void)bi;
    if (rc && rc->format == RGBFB_CLUT)
        rchip_lut_load(rc, start, count);
}

static void rchip_SetDAC(struct BoardInfo *bi, RGBFTYPE format)
{
    (void)bi; (void)format;
}

static void rchip_SetDPMSLevel(struct BoardInfo *bi, ULONG level)
{
    if (g_rchip && g_rchip->resetting) return;
    (void)bi;
    DCHIP("SetDPMSLevel(%lu)", (unsigned long)level);
    if (g_rchip) {
        rchip_dpms(g_rchip, level);         /* 0.61: display really off / on */
        rchip_accel_stats(g_rchip, TRUE);
    }
}

/* 0.61: the VBlank interrupt source on / off (rchip_irq.c); without the
 * interrupt (BIF_VBLANKINTERRUPT not set) nothing to do */
static BOOL rchip_SetInterrupt(struct BoardInfo *bi, BOOL enable)
{
    (void)bi;
    if (g_rchip && g_rchip->irq)
        return rchip_irq_set(g_rchip, enable);
    return TRUE;
}

/* -----------------------------------------------------------------------
 * rchip_fill_vtable -- the BoardInfo functions radeon.chip provides
 * ----------------------------------------------------------------------- */
void rchip_fill_vtable(struct BoardInfo *bi)
{
    rchip_mem_fill_vtable(bi);
    /* Drawing slots: graphics.library has put its own (AltiVec) routines
     * there and compares the slots with them afterwards to see what the
     * chip accelerates.  Only what radeon.chip really does in hardware is
     * replaced (rchip_accel.c); the rest stays graphics.library's. */

    bi->SetSwitch            = rchip_SetSwitch;
    bi->SetColorArray        = rchip_SetColorArray;
    bi->SetDAC               = rchip_SetDAC;
    bi->SetGC                = rchip_SetGC;
    bi->SetPanning           = rchip_SetPanning;
    bi->CalculateBytesPerRow = rchip_CalculateBytesPerRow;
    bi->CalculateMemory      = rchip_CalculateMemory;
    bi->GetCompatibleFormats = rchip_GetCompatibleFormats;
    bi->SetDisplay           = rchip_SetDisplay;
    bi->ResolvePixelClock    = rchip_ResolvePixelClock;
    bi->GetPixelClock        = rchip_GetPixelClock;
    bi->SetClock        = (void (*)(struct BoardInfo *))stub_SetClock;
    bi->SetMemoryMode   = (void (*)(struct BoardInfo *, RGBFTYPE))stub_SetMemoryMode;
    bi->SetWriteMask    = (void (*)(struct BoardInfo *, UBYTE))stub_SetWriteMask;
    bi->SetClearMask    = (void (*)(struct BoardInfo *, UBYTE))stub_SetClearMask;
    bi->SetReadPlane    = (void (*)(struct BoardInfo *, UBYTE))stub_SetReadPlane;
    bi->SetInterrupt    = rchip_SetInterrupt;
    bi->WaitBlitter     = (void (*)(struct BoardInfo *))stub_WaitBlitter;
    bi->SetDPMSLevel    = rchip_SetDPMSLevel;
    bi->ResetChip       = (void (*)(struct BoardInfo *))stub_ResetChip;
    /* Slots 21-24, 43-52, 57, 65-67 (meaning on AOS4 not known) stay as
     * graphics.library set them -- its defaults or NULL.  A no-op stub
     * there is harmful: graphics.library 54.256 calls slot 50 when
     * BIF_BLITTER is set and takes any return value other than 3 as
     * "done" (radeon.chip 0.7: windows only partly drawn). */
}
