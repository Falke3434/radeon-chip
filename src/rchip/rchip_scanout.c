/* SPDX-License-Identifier: MIT */
/*
 * rchip_scanout.c -- the display side of Picasso96's calls: scanout
 * surface (address, pitch, format, byte swap, extent, viewport), colour
 * table, and mode switches through radeon_kms.c.
 *
 * Without mode setting (no monitor found) the CRTC keeps the timing the
 * firmware (U-Boot, or the host BIOS under QEMU passthrough) set up and
 * only the surface registers change.
 *
 * Register sequence and values as Linux dce4_crtc_do_set_base()
 * (atombios_crtc.c) for linear surfaces on DCE4 and newer: VGA mode off
 * for the CRTC, flip control 0, primary + secondary surface address,
 * GRPH_CONTROL (depth/format, array mode linear), GRPH_SWAP_CONTROL
 * (ENDIAN_8IN16 for 16 bpp, ENDIAN_8IN32 for 32 bpp on big-endian),
 * surface offsets and extent, pitch in pixels, enable, desktop height,
 * viewport start (x multiple of 4, y multiple of 2).  Register offsets:
 * evergreen_reg.h, r500_reg.h (D1/D2VGA_CONTROL), cik_reg.h
 * (CIK_LB_DESKTOP_HEIGHT).  GRPH_CONTROL keeps the bits this code does
 * not set (pipe config etc.) from what the firmware programmed.
 * The display LUT is used for every depth on DCE4 and newer, so it is
 * loaded whenever the surface registers change: the Picasso96 palette
 * (bi->CLUT) for 8 bpp, a linear ramp for 16 and 32 bpp (the table Linux
 * starts with).  Sequence as Linux dce5_crtc_load_lut (Barts and newer)
 * and dce4_crtc_load_lut (Evergreen), radeon_display.c; offsets from
 * evergreen_reg.h and ni_reg.h, checked against amdgpu dce_6_0_d.h and
 * dce_8_0_d.h.  Differences: no msleep(10) at the start (no timer at
 * HardwareInit), OUTPUT_CSC is left as the firmware set it (Linux takes
 * it from the connector, which radeon.chip does not know yet), and the
 * DCE8 cursor alpha write is left out (no hardware cursor).
 *
 * rchip_scanout_read_timing() reads the firmware mode back from the CRTC
 * timing registers (amdgpu dce_6_0_d.h / dce_8_0_d.h, same block on
 * Evergreen) so radeon.chip can offer exactly that mode.  The firmware
 * may scan out a smaller viewport through the scaler (seen: 1280x768
 * viewport on 1280x1024 timing), so the mode offered is the active area,
 * and the viewport is set to it with the scaler off: on DCE6 the
 * "no scaling" sequence of amdgpu DC dce60_transform_set_scaler()
 * (dce_transform.c): SCL_UPDATE locked, bypass mode 0, scaler disabled,
 * taps / automatic mode / sharpness 0, no overscan border, viewport,
 * unlock.  On other families only the viewport is written for now.
 */

#include "rchip/rchip.h"
#include "rchip/rchip_info.h"

#define EG_GRPH_ENABLE                      0x6800
#define EG_GRPH_CONTROL                     0x6804
#define   EG_GRPH_CONTROL_KEEP_MASK         (~(0x3u | (0x7u << 8) | (0x7u << 20)))
#define EG_GRPH_SWAP_CONTROL                0x680c
#define EG_GRPH_PRIMARY_SURFACE_ADDRESS     0x6810
#define EG_GRPH_SECONDARY_SURFACE_ADDRESS   0x6814
#define EG_GRPH_PITCH                       0x6818
#define EG_GRPH_PRIMARY_SURFACE_ADDRESS_HIGH   0x681c
#define EG_GRPH_SECONDARY_SURFACE_ADDRESS_HIGH 0x6820
#define EG_GRPH_SURFACE_OFFSET_X            0x6824
#define EG_GRPH_SURFACE_OFFSET_Y            0x6828
#define EG_GRPH_X_START                     0x682c
#define EG_GRPH_Y_START                     0x6830
#define EG_GRPH_X_END                       0x6834
#define EG_GRPH_Y_END                       0x6838
#define EG_GRPH_FLIP_CONTROL                0x6848
#define EG_DESKTOP_HEIGHT                   0x6b04
#define CIK_LB_DESKTOP_HEIGHT               0x6b0c
#define EG_VIEWPORT_START                   0x6d70
#define EG_VIEWPORT_SIZE                    0x6d74
#define EG_SURFACE_ADDRESS_MASK             0xffffff00u

/* D1..D6 VGA_CONTROL: AVIVO_D1/D2VGA_CONTROL, EVERGREEN_D3..D6VGA_CONTROL */
static const uint32 vga_control[6] = { 0x0330, 0x0338, 0x03e0, 0x03e4, 0x03e8, 0x03ec };

/* MC_VM_FB_LOCATION: VRAM start in the GPU address space (bits 15:0 = start >> 24) */
#define REG_MC_VM_FB_LOCATION               0x2024

/* LUT (evergreen_reg.h, ni_reg.h) */
#define EG_GRPH_LUT_10BIT_BYPASS_CONTROL    0x6808
#define   EG_LUT_10BIT_BYPASS_EN            (1u << 8)
#define NI_INPUT_GAMMA_CONTROL              0x6840      /* 0: GRPH+OVL use LUT */
#define NI_PRESCALE_GRPH_CONTROL            0x68b4
#define   NI_GRPH_PRESCALE_BYPASS           (1u << 4)
#define NI_PRESCALE_OVL_CONTROL             0x68c4
#define   NI_OVL_PRESCALE_BYPASS            (1u << 4)
#define NI_INPUT_CSC_CONTROL                0x68d4      /* 0: bypass           */
#define NI_DENORM_CONTROL                   0x6940      /* Linux writes 0      */
#define NI_DEGAMMA_CONTROL                  0x6960      /* 0: all bypass       */
#define NI_GAMUT_REMAP_CONTROL              0x6964      /* 0: bypass           */
#define EG_DC_LUT_RW_MODE                   0x69e0
#define EG_DC_LUT_RW_INDEX                  0x69e4
#define EG_DC_LUT_30_COLOR                  0x69f0
#define EG_DC_LUT_WRITE_EN_MASK             0x69f8
#define EG_DC_LUT_CONTROL                   0x6a00
#define EG_DC_LUT_BLACK_OFFSET_BLUE         0x6a04
#define EG_DC_LUT_BLACK_OFFSET_GREEN        0x6a08
#define EG_DC_LUT_BLACK_OFFSET_RED          0x6a0c
#define EG_DC_LUT_WHITE_OFFSET_BLUE         0x6a10
#define EG_DC_LUT_WHITE_OFFSET_GREEN        0x6a14
#define EG_DC_LUT_WHITE_OFFSET_RED          0x6a18
#define NI_REGAMMA_CONTROL                  0x6a80      /* 0: bypass           */

/* CRTC timing (amdgpu dce_6_0_d.h: mmCRTC_* dword index * 4) */
#define EG_CRTC_H_TOTAL                     0x6e00
#define EG_CRTC_H_BLANK_START_END           0x6e04
#define EG_CRTC_H_SYNC_A                    0x6e08
#define EG_CRTC_H_SYNC_A_CNTL               0x6e0c
#define EG_CRTC_V_TOTAL                     0x6e1c
#define EG_CRTC_V_BLANK_START_END           0x6e34
#define EG_CRTC_V_SYNC_A                    0x6e38
#define EG_CRTC_V_SYNC_A_CNTL               0x6e3c
#define EG_CRTC_INTERLACE_CONTROL           0x6e78
#define EG_CRTC_FIELD_MASK                  0x1fffu

/* Scaler (amdgpu dce_6_0_d.h: mmSCL_* dword index * 4) */
#define SI_SCL_SCALER_ENABLE                0x6d08
#define SI_SCL_TAP_CONTROL                  0x6d0c
#define SI_SCL_BYPASS_CONTROL               0x6d14
#define SI_SCL_AUTOMATIC_MODE_CONTROL       0x6d1c
#define SI_SCL_HORZ_FILTER_SCALE_RATIO      0x6d2c
#define SI_SCL_VERT_FILTER_SCALE_RATIO      0x6d3c
#define SI_SCL_UPDATE                       0x6d44
#define   SI_SCL_UPDATE_LOCK                0x00010000u
#define SI_SCL_F_SHARP_CONTROL              0x6d4c
#define EG_EXT_OVERSCAN_LEFT_RIGHT          0x6d78
#define EG_EXT_OVERSCAN_TOP_BOTTOM          0x6d7c

/* First running CRTC, -1 if none.  Called once from HardwareInit, before
 * radeon.chip changes anything. */
int rchip_scanout_find_crtc(const struct RadeonState *rs)
{
    if (rs->family < RADEON_FAMILY_EVERGREEN) return -1;
    int n = radeon_num_crtc(rs->chip);
    for (int i = 0; i < n; i++) {
        uint32 v = rad_rreg32(rs, RAD_REG_EG_CRTC_CONTROL + radeon_eg_crtc_offset(i));
        if (v != 0xFFFFFFFFu && (v & RAD_EG_CRTC_MASTER_EN))
            return i;
    }
    return -1;
}

/* Read the mode the firmware runs on `crtc`.  The CRTC counts from the
 * start of horizontal sync: sync 0..SYNC_A_END, active BLANK_END ..
 * BLANK_START, front porch BLANK_START .. TOTAL (register = total - 1);
 * same vertically.  Polarity bit 1 = active low (amdgpu DC programs
 * POL = positive ? 0 : 1), which is Picasso96's GMF_H/VPOLARITY. */
BOOL rchip_scanout_read_timing(const struct RadeonState *rs, int crtc,
                               struct RChipTiming *t)
{
    if (crtc < 0) return FALSE;
    uint32 o   = radeon_eg_crtc_offset(crtc);
    uint32 ht  = (rad_rreg32(rs, EG_CRTC_H_TOTAL + o) & EG_CRTC_FIELD_MASK) + 1;
    uint32 hb  = rad_rreg32(rs, EG_CRTC_H_BLANK_START_END + o);
    uint32 hs  = rad_rreg32(rs, EG_CRTC_H_SYNC_A + o);
    uint32 vt  = (rad_rreg32(rs, EG_CRTC_V_TOTAL + o) & EG_CRTC_FIELD_MASK) + 1;
    uint32 vb  = rad_rreg32(rs, EG_CRTC_V_BLANK_START_END + o);
    uint32 vs  = rad_rreg32(rs, EG_CRTC_V_SYNC_A + o);
    uint32 vp  = rad_rreg32(rs, EG_VIEWPORT_SIZE + o);
    uint32 hbs = hb & EG_CRTC_FIELD_MASK, hbe = (hb >> 16) & EG_CRTC_FIELD_MASK;
    uint32 vbs = vb & EG_CRTC_FIELD_MASK, vbe = (vb >> 16) & EG_CRTC_FIELD_MASK;
    uint32 hss = hs & EG_CRTC_FIELD_MASK, hse = (hs >> 16) & EG_CRTC_FIELD_MASK;
    uint32 vss = vs & EG_CRTC_FIELD_MASK, vse = (vs >> 16) & EG_CRTC_FIELD_MASK;

    if (hbs > ht || vbs > vt || hbe >= hbs || vbe >= vbs || hse <= hss || vse <= vss) {
        DCHIP("CRTC%d timing unreadable: h %lu/%08lx/%08lx v %lu/%08lx/%08lx, viewport %08lx",
              crtc, (unsigned long)ht, (unsigned long)hb, (unsigned long)hs,
              (unsigned long)vt, (unsigned long)vb, (unsigned long)vs, (unsigned long)vp);
        return FALSE;
    }
    t->width       = (UWORD)(hbs - hbe);
    t->height      = (UWORD)(vbs - vbe);
    t->htotal      = (UWORD)ht;
    t->hsync_start = (UWORD)(ht - hbs);
    t->hsync_size  = (UWORD)(hse - hss);
    t->vtotal      = (UWORD)vt;
    t->vsync_start = (UWORD)(vt - vbs);
    t->vsync_size  = (UWORD)(vse - vss);
    t->flags = 0;
    if (rad_rreg32(rs, EG_CRTC_H_SYNC_A_CNTL + o) & 1) t->flags |= GMF_HPOLARITY;
    if (rad_rreg32(rs, EG_CRTC_V_SYNC_A_CNTL + o) & 1) t->flags |= GMF_VPOLARITY;
    if (rad_rreg32(rs, EG_CRTC_INTERLACE_CONTROL + o) & 1) t->flags |= GMF_INTERLACE;

    DCHIP("CRTC%d firmware mode: active %ux%u, viewport %lux%lu, h total %u sync +%u/%u, "
          "v total %u sync +%u/%u%s%s%s",
          crtc, (unsigned)t->width, (unsigned)t->height,
          (unsigned long)(vp >> 16), (unsigned long)(vp & 0x3FFFu),
          (unsigned)t->htotal, (unsigned)t->hsync_start, (unsigned)t->hsync_size,
          (unsigned)t->vtotal, (unsigned)t->vsync_start, (unsigned)t->vsync_size,
          (t->flags & GMF_HPOLARITY) ? " -hsync" : " +hsync",
          (t->flags & GMF_VPOLARITY) ? " -vsync" : " +vsync",
          (t->flags & GMF_INTERLACE) ? " interlaced" : "");
    if (rs->chip >= CHIP_TAHITI && rs->chip <= CHIP_HAINAN)
        DCHIP("CRTC%d scaler: enable %08lx bypass %08lx taps %08lx auto %08lx "
              "ratio h %08lx v %08lx, overscan %08lx %08lx",
              crtc,
              (unsigned long)rad_rreg32(rs, SI_SCL_SCALER_ENABLE + o),
              (unsigned long)rad_rreg32(rs, SI_SCL_BYPASS_CONTROL + o),
              (unsigned long)rad_rreg32(rs, SI_SCL_TAP_CONTROL + o),
              (unsigned long)rad_rreg32(rs, SI_SCL_AUTOMATIC_MODE_CONTROL + o),
              (unsigned long)rad_rreg32(rs, SI_SCL_HORZ_FILTER_SCALE_RATIO + o),
              (unsigned long)rad_rreg32(rs, SI_SCL_VERT_FILTER_SCALE_RATIO + o),
              (unsigned long)rad_rreg32(rs, EG_EXT_OVERSCAN_LEFT_RIGHT + o),
              (unsigned long)rad_rreg32(rs, EG_EXT_OVERSCAN_TOP_BOTTOM + o));
    return TRUE;
}

/* Load LUT entries start .. start+count-1 of the running CRTC: the
 * Picasso96 palette in 8 bpp, a linear ramp otherwise.  The 8-bit values
 * are widened to 10 bits like Linux does with its 16-bit gamma table
 * (top 10 bits of c * 0x101). */
void rchip_lut_load(struct RChip *rc, uint32 start, uint32 count)
{
    struct RadeonState *rs = &rc->rs;
    if (rc->crtc < 0 || rs->shared || start >= 256)
        return;
    if (count > 256 - start)
        count = 256 - start;

    uint32 o = radeon_eg_crtc_offset(rc->crtc);
    const UBYTE *clut = (rc->format == RGBFB_CLUT && rc->bi) ? rc->bi->CLUT : NULL;

    if (rs->chip >= CHIP_BARTS) {
        rad_wreg32(rs, NI_INPUT_CSC_CONTROL + o, 0);
        rad_wreg32(rs, NI_PRESCALE_GRPH_CONTROL + o, NI_GRPH_PRESCALE_BYPASS);
        rad_wreg32(rs, NI_PRESCALE_OVL_CONTROL + o, NI_OVL_PRESCALE_BYPASS);
        rad_wreg32(rs, NI_INPUT_GAMMA_CONTROL + o, 0);
    }
    rad_wreg32(rs, EG_DC_LUT_CONTROL + o, 0);
    rad_wreg32(rs, EG_DC_LUT_BLACK_OFFSET_BLUE + o, 0);
    rad_wreg32(rs, EG_DC_LUT_BLACK_OFFSET_GREEN + o, 0);
    rad_wreg32(rs, EG_DC_LUT_BLACK_OFFSET_RED + o, 0);
    rad_wreg32(rs, EG_DC_LUT_WHITE_OFFSET_BLUE + o, 0xffff);
    rad_wreg32(rs, EG_DC_LUT_WHITE_OFFSET_GREEN + o, 0xffff);
    rad_wreg32(rs, EG_DC_LUT_WHITE_OFFSET_RED + o, 0xffff);
    rad_wreg32(rs, EG_DC_LUT_RW_MODE + o, 0);
    rad_wreg32(rs, EG_DC_LUT_WRITE_EN_MASK + o, 0x00000007);
    rad_wreg32(rs, EG_DC_LUT_RW_INDEX + o, start);
    for (uint32 i = start; i < start + count; i++) {
        uint32 r, g, b;
        if (clut) { r = clut[i * 3]; g = clut[i * 3 + 1]; b = clut[i * 3 + 2]; }
        else      { r = g = b = i; }
        r = (r << 2) | (r >> 6);
        g = (g << 2) | (g >> 6);
        b = (b << 2) | (b >> 6);
        rad_wreg32(rs, EG_DC_LUT_30_COLOR + o, (r << 20) | (g << 10) | b);
    }
    if (rs->chip >= CHIP_BARTS) {
        rad_wreg32(rs, NI_DEGAMMA_CONTROL + o, 0);
        rad_wreg32(rs, NI_GAMUT_REMAP_CONTROL + o, 0);
        rad_wreg32(rs, NI_REGAMMA_CONTROL + o, 0);
        rad_wreg32(rs, NI_DENORM_CONTROL + o, 0);
    }
}

void rchip_scanout_apply(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    uint32 bpp, depth, fmt, swap;

    if (rc->crtc < 0 || !rc->scan_mem)
        return;

    switch (rc->format) {
    case RGBFB_CLUT:     bpp = 1; depth = 0; fmt = 0; swap = 0; break;  /* 8BPP, INDEXED, ENDIAN_NONE  */
    case RGBFB_R5G6B5:   bpp = 2; depth = 1; fmt = 1; swap = 1; break;  /* 16BPP, ARGB565, ENDIAN_8IN16 */
    case RGBFB_A8R8G8B8: bpp = 4; depth = 2; fmt = 0; swap = 2; break;  /* 32BPP, ARGB8888, ENDIAN_8IN32 */
    default:
        DCHIP("scanout: format %ld not supported", (long)rc->format);
        return;
    }

    uint32 off;
    if (!rchip_mem_offset(rc, rc->scan_mem, &off)) {
        DCHIP("scanout: bitmap %p is not in VRAM", rc->scan_mem);
        return;
    }

    uint32 o      = radeon_eg_crtc_offset(rc->crtc);
    uint64 fb     = (uint64)(rad_rreg32(rs, REG_MC_VM_FB_LOCATION) & 0xFFFFu) << 24;
    uint64 gpu    = fb + off;
    /* The surface address has 256-byte granularity.  Card memory blocks
     * are 256-byte aligned (rchip_mem.c), so a bitmap start never has a
     * remainder; should a caller pass an address inside a block, it is
     * rounded down and the viewport moved right by the remainder (rows
     * are 256-byte multiples, rchip_CalculateBytesPerRow). */
    uint64 base   = gpu & ~(uint64)0xFF;
    uint32 skew   = (uint32)(gpu & 0xFF) / bpp;
    rc->scan_skew = skew;
    uint32 pitch  = rchip_pitch_pixels(rc->scan_width, bpp);
    uint32 vpsize = rc->hw_w ? ((rc->hw_w << 16) | rc->hw_h)
                             : rad_rreg32(rs, EG_VIEWPORT_SIZE + o);
    uint32 vis_h  = vpsize & 0x3FFFu;
    uint32 x0     = ((uint32)(rc->pan_x > 0 ? rc->pan_x : 0) + skew) & ~3u;
    uint32 y0     = (uint32)(rc->pan_y > 0 ? rc->pan_y : 0) & ~1u;
    uint32 y_end  = y0 + (vis_h > rc->height ? vis_h : rc->height);
    if(rs->chip==CHIP_CAYMAN) {
        uint32 vis_w=(vpsize>>16)&0x3fffu;
        uint64 span=y_end?(uint64)(y_end-1)*pitch*bpp+(uint64)(skew+rc->scan_width)*bpp:0;
        /* SetPanning can precede SetGC (SysMon switches depth and size).
         * Never program the old viewport against a smaller new allocation. */
        if((rc->mode_bpp && rc->mode_bpp!=bpp) || !pitch || !span ||
           x0+vis_w>skew+rc->scan_width || skew+rc->scan_width>pitch ||
           !rchip_mem_contains(rc,off&~255u,span)) {
            if(rc->scan_applied) DCHIP("scanout: Cayman deferred incompatible/past-end surface (GC bpp %lu, bitmap bpp %lu, view %lux%lu)",
                (unsigned long)rc->mode_bpp,(unsigned long)bpp,(unsigned long)vis_w,(unsigned long)vis_h);
            rc->scan_applied=FALSE;
            /* Disable only the plane; preserve the verified encoder/CRTC. */
            rad_wreg32(rs,EG_GRPH_ENABLE+o,0);
            return;
        }
    }
    uint32 ctl    = (rad_rreg32(rs, EG_GRPH_CONTROL + o) & EG_GRPH_CONTROL_KEEP_MASK)
                  | depth | (fmt << 8);         /* array mode 0: linear general */

    /* SetPanning comes often (screen dragging, double buffering): only
     * touch the registers when something changed. */
    uint32 sig[6] = { (uint32)base, pitch, ctl, swap, (x0 << 16) | y0, y_end };
    BOOL same = rc->scan_applied;
    for (int i = 0; i < 6; i++)
        if (rc->scan_sig[i] != sig[i]) { same = FALSE; rc->scan_sig[i] = sig[i]; }
    if (same)
        return;
    if(rs->chip==CHIP_CAYMAN && !rchip_accel_sync_checked(rc)) {rc->scan_applied=FALSE;return;}
    rc->scan_applied = TRUE;

    rad_wreg32(rs, vga_control[rc->crtc], 0);
    rad_wreg32(rs, EG_GRPH_FLIP_CONTROL + o, 0);
    rad_wreg32(rs, EG_GRPH_PRIMARY_SURFACE_ADDRESS_HIGH + o,   (uint32)(base >> 32));
    rad_wreg32(rs, EG_GRPH_SECONDARY_SURFACE_ADDRESS_HIGH + o, (uint32)(base >> 32));
    rad_wreg32(rs, EG_GRPH_PRIMARY_SURFACE_ADDRESS + o,   (uint32)base & EG_SURFACE_ADDRESS_MASK);
    rad_wreg32(rs, EG_GRPH_SECONDARY_SURFACE_ADDRESS + o, (uint32)base & EG_SURFACE_ADDRESS_MASK);
    rad_wreg32(rs, EG_GRPH_CONTROL + o, ctl);
    rad_wreg32(rs, EG_GRPH_SWAP_CONTROL + o, swap);
    rad_wreg32(rs, EG_GRPH_LUT_10BIT_BYPASS_CONTROL + o,
               rad_rreg32(rs, EG_GRPH_LUT_10BIT_BYPASS_CONTROL + o) & ~EG_LUT_10BIT_BYPASS_EN);
    rad_wreg32(rs, EG_GRPH_SURFACE_OFFSET_X + o, 0);
    rad_wreg32(rs, EG_GRPH_SURFACE_OFFSET_Y + o, 0);
    rad_wreg32(rs, EG_GRPH_X_START + o, 0);
    rad_wreg32(rs, EG_GRPH_Y_START + o, 0);
    rad_wreg32(rs, EG_GRPH_X_END + o, skew + rc->scan_width);
    rad_wreg32(rs, EG_GRPH_Y_END + o, y_end);
    rad_wreg32(rs, EG_GRPH_PITCH + o, pitch);
    rad_wreg32(rs, EG_GRPH_ENABLE + o, 1);
    rad_wreg32(rs, (rs->chip >= CHIP_BONAIRE ? CIK_LB_DESKTOP_HEIGHT : EG_DESKTOP_HEIGHT) + o,
               y_end);
    rad_wreg32(rs, EG_VIEWPORT_START + o, (x0 << 16) | y0);
    if (rc->hw_w) {
        BOOL si = rs->chip >= CHIP_TAHITI && rs->chip <= CHIP_HAINAN;
        if (si) {
            rad_wreg32(rs, SI_SCL_UPDATE + o, SI_SCL_UPDATE_LOCK);
            rad_wreg32(rs, SI_SCL_BYPASS_CONTROL + o, 0);
            rad_wreg32(rs, SI_SCL_SCALER_ENABLE + o, 0);
            rad_wreg32(rs, SI_SCL_TAP_CONTROL + o, 0);
            rad_wreg32(rs, SI_SCL_AUTOMATIC_MODE_CONTROL + o, 0);
            rad_wreg32(rs, SI_SCL_F_SHARP_CONTROL + o, 0);
            rad_wreg32(rs, EG_EXT_OVERSCAN_LEFT_RIGHT + o, 0);
            rad_wreg32(rs, EG_EXT_OVERSCAN_TOP_BOTTOM + o, 0);
        }
        rad_wreg32(rs, EG_VIEWPORT_SIZE + o, vpsize);
        if (si)
            rad_wreg32(rs, SI_SCL_UPDATE + o, 0);
    }
    rchip_lut_load(rc, 0, 256);

    DCHIP("scanout CRTC%d: VRAM +0x%08lx, %lu bpp, pitch %lu px, bitmap width %lu, "
          "view %lux%lu at %lu,%lu (Workbench %lux%lu)",
          rc->crtc, (unsigned long)off, (unsigned long)(bpp * 8), (unsigned long)pitch,
          (unsigned long)rc->scan_width,
          (unsigned long)(vpsize >> 16), (unsigned long)vis_h,
          (unsigned long)x0, (unsigned long)y0,
          (unsigned long)rc->width, (unsigned long)rc->height);
}

/* Program the CRTC for w x h (radeon_kms.c) when it runs something else.
 * On failure the previous mode, or else the firmware mode, is set again
 * so the screen does not stay dark. */
static const struct radeon_mode *rchip_find_timing(struct RChip *rc, uint32 w, uint32 h)
{
    for (int i = 0; i < rc->n_modes; i++)
        if (rc->modes[i].w == w && rc->modes[i].h == h)
            return &rc->modes[i].tm;
    return NULL;
}

/* graphics.library may build its own modes from the EDID (automatic
 * monitor detection); then the timing comes from its ModeInfo. */
static BOOL rchip_timing_from_modeinfo(const struct ModeInfo *mi, struct radeon_mode *m)
{
    if (!mi->PixelClock || !mi->HorTotal || !mi->VerTotal)
        return FALSE;
    m->clock       = mi->PixelClock / 1000;
    m->hdisplay    = mi->Width;
    m->hsync_start = (uint16)(mi->Width + mi->HorSyncStart);
    m->hsync_end   = (uint16)(m->hsync_start + mi->HorSyncSize);
    m->htotal      = mi->HorTotal;
    m->vdisplay    = mi->Height;
    m->vsync_start = (uint16)(mi->Height + mi->VerSyncStart);
    m->vsync_end   = (uint16)(m->vsync_start + mi->VerSyncSize);
    m->vtotal      = mi->VerTotal;
    m->flags       = ((mi->Flags & GMF_HPOLARITY) ? RADEON_MODE_NHSYNC : 0) |
                     ((mi->Flags & GMF_VPOLARITY) ? RADEON_MODE_NVSYNC : 0);
    return (mi->Flags & (GMF_INTERLACE | GMF_DOUBLESCAN)) == 0 &&
           radeon_kms_mode_valid(m);
}

void rchip_mode_switch(struct RChip *rc, struct ModeInfo *mi)
{
    static struct radeon_mode from_mi;
    struct radeon_mode target_mode, back_mode;
    const struct radeon_mode *m;
    uint32 w, h;
    BOOL changed, set_ok = FALSE, back_ok = FALSE;

    if (!rc || !mi || !rc->kms)
        return;
    w = mi->Width;
    h = mi->Height;

    /* Serialize KMS/AtomBIOS state with RadeonInfo connector requests and
     * wait for both drawing engines before changing the active route. */
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (!rchip_accel_idle_checked_locked(rc)) {
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        DCHIP("mode switch: refused; GPU completion uncertain");
        return;
    }

    changed = rc->dpms_level == DPMS_ON && radeon_kms_hpd_check(&rc->rs);
    if (changed) {
        DCHIP("mode switch: monitor found on another output -- mode is set there");
        if (rc->rs.chip != CHIP_CAYMAN) rc->hw_w = rc->hw_h = 0;
    }
    if (!changed && rc->hw_w == w && rc->hw_h == h &&
        (rc->rs.chip != CHIP_CAYMAN || radeon_kms_active())) {
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        return;
    }

    m = rchip_find_timing(rc, w, h);
    if (!m && rchip_timing_from_modeinfo(mi, &from_mi)) {
        DCHIP("mode switch: %lux%lu not in the list, timing from graphics.library "
              "(%lu kHz, h %u/%u/%u, v %u/%u/%u)", (unsigned long)w, (unsigned long)h,
              (unsigned long)from_mi.clock, from_mi.hsync_start, from_mi.hsync_end,
              from_mi.htotal, from_mi.vsync_start, from_mi.vsync_end, from_mi.vtotal);
        m = &from_mi;
    }
    if (!m) {
        DCHIP("mode switch: no usable timing for %lux%lu", (unsigned long)w, (unsigned long)h);
        if (changed) {
            radeon_kms_cancel_switch(&rc->rs);
            back_mode = rc->hw_mode_ok ? rc->hw_mode : rc->fw_mode;
            if (!radeon_kms_set_mode(&rc->rs, &back_mode))
                DCHIP("mode switch: restoring old connector failed");
            rc->scan_applied = FALSE;
        }
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        return;
    }

    target_mode = *m;
    if (radeon_kms_set_mode(&rc->rs, &target_mode)) {
        set_ok = TRUE;
        rc->hw_w = target_mode.hdisplay;
        rc->hw_h = target_mode.vdisplay;
        rc->hw_mode = target_mode;
        rc->hw_mode_ok = TRUE;
    } else {
        back_mode = rc->rs.chip == CHIP_CAYMAN && rc->hw_mode_ok
                  ? rc->hw_mode : (rc->hw_mode_ok ? rc->hw_mode : rc->fw_mode);
        DCHIP("mode switch to %lux%lu failed, setting %ux%u again",
              (unsigned long)w, (unsigned long)h, back_mode.hdisplay, back_mode.vdisplay);
        if (radeon_kms_set_mode(&rc->rs, &back_mode)) {
            back_ok = TRUE;
            rc->hw_w = back_mode.hdisplay;
            rc->hw_h = back_mode.vdisplay;
            rc->hw_mode = back_mode;
            rc->hw_mode_ok = TRUE;
        } else {
            DCHIP("mode switch: restoring failed as well");
        }
    }
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);

    if (set_ok) {
        rchip_info_mode(&target_mode);
        rc->scan_applied = FALSE;           /* rewrite surface + viewport */
        rchip_cursor_restore(rc);
        rchip_dpm_display(rc, &target_mode);
        rchip_audio_after_modeset(rc);
        rchip_info_display_update(rc);
        return;
    }
    if (back_ok) {
        rchip_info_mode(&back_mode);
        rchip_dpm_display(rc, &back_mode);
        rchip_info_display_update(rc);
    }
    rc->scan_applied = FALSE;
    rchip_cursor_restore(rc);
}

/* RadeonInfo manual output selection.  Keep the current Workbench mode
 * and framebuffer; only switch if the target monitor advertises the same
 * active resolution.  A failed probe/mode set restores the previous route. */
uint32 rchip_display_select_connector(struct RChip *rc, int connector)
{
    struct radeon_mode old_mode, new_mode;
    struct radeon_connector_info selected;
    const struct radeon_mode *target;
    BOOL ok = FALSE;
    if (!rc || !rc->kms || !rc->hw_mode_ok || rc->dpms_level != DPMS_ON)
        return RCHIP_DISPLAY_RESULT_FAILED;
    old_mode = rc->hw_mode;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (radeon_kms_get_connector_info(connector, &selected) && selected.active) {
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        return RCHIP_DISPLAY_RESULT_OK;
    }
    if (!rchip_accel_idle_checked_locked(rc)) {
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        DCHIP("display control: refused connector switch; GPU completion uncertain");
        return RCHIP_DISPLAY_RESULT_FAILED;
    }
    if (!radeon_kms_select_connector(&rc->rs, connector)) {
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        DCHIP("display control: connector %d is not connected or has no valid EDID", connector);
        return RCHIP_DISPLAY_RESULT_NO_DEVICE;
    }
    target = radeon_kms_find_mode(rc->hw_w, rc->hw_h);
    if (!target) {
        radeon_kms_cancel_switch(&rc->rs);
        (void)radeon_kms_set_mode(&rc->rs, &old_mode);
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        DCHIP("display control: connector %d does not advertise current mode %lux%lu",
              connector, (unsigned long)rc->hw_w, (unsigned long)rc->hw_h);
        return RCHIP_DISPLAY_RESULT_NO_MODE;
    }
    new_mode = *target; /* KMS mode storage changes on the next connector scan. */
    if (radeon_kms_set_mode(&rc->rs, &new_mode)) {
        rc->hw_mode = new_mode;
        rc->hw_mode_ok = TRUE;
        rc->hw_w = new_mode.hdisplay;
        rc->hw_h = new_mode.vdisplay;
        rc->scan_applied = FALSE;
        ok = TRUE;
    } else {
        /* radeon_kms_set_mode() restores the old connector metadata on
         * failure; explicitly put its previous timing back on the CRTC. */
        (void)radeon_kms_set_mode(&rc->rs, &old_mode);
    }
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (!ok) {
        DCHIP("display control: connector %d mode commit failed; previous output restored", connector);
        return RCHIP_DISPLAY_RESULT_FAILED;
    }
    rchip_info_mode(&new_mode);
    rchip_scanout_apply(rc);
    rchip_cursor_restore(rc);
    rchip_dpm_display(rc, &new_mode);
    rchip_audio_after_modeset(rc);
    DCHIP("display control: active connector changed to index %d at %ux%u",
          connector, new_mode.hdisplay, new_mode.vdisplay);
    return RCHIP_DISPLAY_RESULT_OK;
}

/* 0.61: SetDPMSLevel.  Linux (DRM helper, legacy radeon): DPMS off =
 * encoder and CRTC off (radeon_kms_dpms), then radeon_pm_compute_clocks
 * with no display active; on = CRTC and encoder on, the LUT loaded again
 * (atombios_crtc_dpms: radeon_crtc_load_lut) and the power state for the
 * mode.  Up to 0.60 the level was only stored. */
void rchip_dpms(struct RChip *rc, ULONG level)
{
    BOOL on = level == DPMS_ON, was = rc->dpms_level == DPMS_ON;

    rc->dpms_level = level;
    if (on == was || !rc->kms || rc->crtc < 0)
        return;
    if (!on)
        rchip_accel_sync(rc);
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    BOOL ok = rchip_accel_idle_checked_locked(rc) && radeon_kms_dpms(&rc->rs, on);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (!ok)
        DCHIP("DPMS: switching the display %s failed", on ? "on" : "off");
    else
        DCHIP("DPMS: display switched %s", on ? "on" : "off");
    if (on) {
        rc->scan_applied = FALSE;           /* surface and LUT again */
        rchip_scanout_apply(rc);
        rchip_cursor_restore(rc);
        rchip_dpm_display(rc, rc->hw_mode_ok ? &rc->hw_mode : &rc->fw_mode);
    } else {
        rchip_dpm_display(rc, NULL);
    }
}

/* 0.61: after a GPU reset.  evergreen_mc_stop() switched the CRTCs off
 * (CRTC_MASTER_EN, "hack to avoid strange behavior with EFI") and
 * evergreen_mc_resume() put VRAM offset 0 into the surface addresses;
 * Linux radeon_gpu_reset() then sets the mode again
 * (drm_helper_resume_force_mode).  Here: the mode set when this driver has
 * set one, otherwise (firmware mode) the two CRTC registers as they were;
 * then the surface, the LUT and the pointer. */
#define RST_CRTC_CONTROL        0x6e70
#define RST_CRTC_BLANK_CONTROL  0x6e74
#define RST_CRTC_UPDATE_LOCK    0x6ed4
void rchip_display_after_reset(struct RChip *rc, uint32 crtc_ctl, uint32 blank_ctl, BOOL dc_reset)
{
    struct RadeonState *rs = &rc->rs;
    BOOL done = FALSE;

    if (rc->crtc < 0)
        return;
    if (rc->kms && radeon_kms_active() && rc->hw_mode_ok) {
        done = radeon_kms_set_mode(rs, &rc->hw_mode);
        DCHIP("gfx reset: mode %ux%u set again%s", rc->hw_mode.hdisplay, rc->hw_mode.vdisplay,
              done ? "" : " -- FAILED");
    }
    if (!done) {
        uint32 o = radeon_eg_crtc_offset(rc->crtc);
        if (dc_reset)
            DCHIP("gfx reset: the display block was reset as well; CRTC registers written back");
        rad_wreg32(rs, RST_CRTC_UPDATE_LOCK + o, 1);
        rad_wreg32(rs, RST_CRTC_CONTROL + o, crtc_ctl);
        rad_wreg32(rs, RST_CRTC_BLANK_CONTROL + o, blank_ctl);
        rad_wreg32(rs, RST_CRTC_UPDATE_LOCK + o, 0);
    }
    rc->scan_applied = FALSE;
    rchip_scanout_apply(rc);
    rchip_cursor_restore(rc);
    if (rc->dpms_level != DPMS_ON && rc->kms)
        radeon_kms_dpms(rs, FALSE);
}
