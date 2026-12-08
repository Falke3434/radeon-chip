/*
 * radeon_dump.c -- read-only report of how the card is set up right now:
 * memory controller layout, scanout surfaces per CRTC, GART/VM context 0,
 * command processor ring, DMA rings.
 *
 * Purpose: with RadeonHD.chip / RadeonRX.chip running (shared mode), this
 * shows what that driver configured -- the facts a takeover driver needs
 * (where the visible screen lives in VRAM, its format and pitch, where the
 * rings and the GART table are).  Only plain register READS inside the
 * register BAR; nothing is written, no indexed register is touched.
 *
 * Register offsets, fields and units are taken from Linux
 * drivers/gpu/drm/radeon (evergreen_reg.h, evergreend.h, nid.h, sid.h,
 * cikd.h) and from the code that programs them (atombios_crtc.c
 * dce4_crtc_do_set_base, evergreen/si/cik *_mc_program, si_cp_resume,
 * si_pcie_gart_enable, cayman_dma_resume).  The offsets used below are
 * identical in all four headers unless noted.
 *
 * Coverage: display engine DCE4 and newer (Evergreen, Northern Islands,
 * Southern Islands, Sea Islands); MC/VM/CP for the same families; DMA
 * rings for Southern Islands.  Older generations (AVIVO) only get a note.
 */
#include "radeon/radeon_hw.h"

/* 64-bit values are printed as two 32-bit halves: 64-bit printf
 * conversions in the AmigaOS C library were not checked, %lx is used
 * everywhere else. */
#define X64F        "0x%02lx%08lx"
#define X64(v)      (unsigned long)(((uint64)(v)) >> 32), \
                    (unsigned long)(((uint64)(v)) & 0xFFFFFFFFu)

/* Ring size from a log2 field; 0 if the register holds nonsense. */
static unsigned long ring_kb(uint32 unit_bytes, uint32 log2)
{
    if (log2 > 24) return 0;
    return (unsigned long)(((uint64)unit_bytes << log2) >> 10);
}

/* ---- display, evergreen_reg.h (DCE4+, also used by DCE6/DCE8 through
 *      dce4_crtc_do_set_base) */
#define EG_GRPH_ENABLE                    0x6800
#define EG_GRPH_CONTROL                   0x6804
#define EG_GRPH_SWAP_CONTROL              0x680c
#define EG_GRPH_PRIMARY_SURFACE_ADDRESS   0x6810
#define EG_GRPH_PITCH                     0x6818
#define EG_GRPH_PRIMARY_SURFACE_ADDRESS_HIGH 0x681c
#define EG_GRPH_X_START                   0x682c
#define EG_GRPH_Y_START                   0x6830
#define EG_GRPH_X_END                     0x6834
#define EG_GRPH_Y_END                     0x6838
#define EG_VIEWPORT_START                 0x6d70
#define EG_VIEWPORT_SIZE                  0x6d74
#define EG_SURFACE_ADDRESS_MASK           0xffffff00u


/* ---- memory controller / VM (evergreend.h, nid.h, sid.h, cikd.h) */
#define REG_MC_VM_FB_LOCATION             0x2024   /* (end>>24)<<16 | start>>24 */
#define REG_MC_VM_AGP_TOP                 0x2028
#define REG_MC_VM_AGP_BOT                 0x202c
#define REG_MC_VM_SYSTEM_APERTURE_LOW     0x2034   /* >>12 */
#define REG_MC_VM_SYSTEM_APERTURE_HIGH    0x2038   /* >>12 */
#define REG_HDP_NONSURFACE_BASE           0x2c04   /* vram_start >> 8 */
#define REG_VM_L2_CNTL                    0x1400   /* bit 0 ENABLE_L2_CACHE */
#define REG_VM_CONTEXT0_CNTL              0x1410   /* bit 0 ENABLE_CONTEXT, bits 1-2 depth */
#define REG_VM_CONTEXT1_CNTL              0x1414
#define REG_VM_CONTEXT0_PT_BASE           0x153c   /* table phys/GPU addr >> 12 */
#define REG_VM_CONTEXT0_PT_START          0x155c   /* gtt_start >> 12 */
#define REG_VM_CONTEXT0_PT_END            0x157c   /* gtt_end >> 12 */

/* ---- command processor ring 0 (CP_RB_* in evergreend.h, CP_RB0_* in
 *      nid.h/sid.h/cikd.h -- same offsets) */
#define REG_GRBM_STATUS                   0x8010   /* bit 31 GUI_ACTIVE */
#define REG_SRBM_STATUS                   0x0e50
#define REG_CP_ME_CNTL                    0x86d8   /* SI/CIK: 24 CE, 26 PFP, 28 ME halt */
#define REG_CP_RB0_RPTR                   0x8700
#define REG_CP_RB0_BASE                   0xc100   /* ring GPU addr >> 8 */
#define REG_CP_RB0_CNTL                   0xc104   /* bits 0-5: log2(size/8), 16-17 swap */
#define REG_CP_RB0_RPTR_ADDR              0xc10c
#define REG_CP_RB0_WPTR                   0xc114

/* ---- DMA rings, sid.h (DMA0 at +0, DMA1 at +0x800) */
#define REG_SI_DMA_RB_CNTL                0xd000   /* bit 0 enable, 1-5 log2(dwords), 9 swap */
#define REG_SI_DMA_RB_BASE                0xd004   /* GPU addr >> 8 */
#define REG_SI_DMA_RB_RPTR                0xd008
#define REG_SI_DMA_RB_WPTR                0xd00c
#define SI_DMA1_OFFSET                    0x800

static const char *eg_depth_name(uint32 ctl)
{
    static const char *const n[4] = { "8 bpp", "16 bpp", "32 bpp", "64 bpp" };
    return n[ctl & 3];
}

/* EVERGREEN_GRPH_FORMAT per depth (evergreen_reg.h) */
static const char *eg_format_name(uint32 ctl)
{
    uint32 d = ctl & 3, f = (ctl >> 8) & 7;
    static const char *const f16[8] = { "ARGB1555", "RGB565", "ARGB4444", "AI88",
                                        "MONO16", "BGRA5551", "?", "?" };
    static const char *const f32[8] = { "ARGB8888", "ARGB2101010", "32BPP_DIG",
                                        "8B_ARGB2101010", "BGRA1010102",
                                        "8B_BGRA1010102", "RGB111110", "BGR101111" };
    if (d == 0) return f == 0 ? "indexed" : "?";
    if (d == 1) return f16[f];
    if (d == 2) return f32[f];
    return "?";
}

static const char *eg_array_mode_name(uint32 ctl)
{
    switch ((ctl >> 20) & 7) {
    case 0: return "linear general";
    case 1: return "linear aligned";
    case 2: return "1D tiled";
    case 4: return "2D tiled";
    default: return "other";
    }
}

static const char *eg_swap_name(uint32 swap)
{
    static const char *const n[4] = { "none", "8in16", "8in32", "8in64" };
    return n[swap & 3];
}

/* VRAM range as the GPU sees it (MC_VM_FB_LOCATION, *_mc_program). */
static void fb_range(const struct RadeonState *rs, uint64 *start, uint64 *end)
{
    uint32 v = rad_rreg32(rs, REG_MC_VM_FB_LOCATION);
    *start = (uint64)(v & 0xFFFFu) << 24;
    *end   = ((uint64)((v >> 16) & 0xFFFFu) << 24) | 0xFFFFFFull;
}

static void dump_mc(const struct RadeonState *rs)
{
    uint64 fb_s, fb_e;
    fb_range(rs, &fb_s, &fb_e);
    DRAD("MC: VRAM at GPU " X64F "-" X64F " (FB_LOCATION 0x%08lx)",
         X64(fb_s), X64(fb_e),
         (unsigned long)rad_rreg32(rs, REG_MC_VM_FB_LOCATION));
    DRAD("MC: system aperture " X64F "-" X64F ", AGP top/bot 0x%08lx/0x%08lx, "
         "HDP base 0x%08lx",
         X64((uint64)rad_rreg32(rs, REG_MC_VM_SYSTEM_APERTURE_LOW) << 12),
         X64((uint64)rad_rreg32(rs, REG_MC_VM_SYSTEM_APERTURE_HIGH) << 12),
         (unsigned long)rad_rreg32(rs, REG_MC_VM_AGP_TOP),
         (unsigned long)rad_rreg32(rs, REG_MC_VM_AGP_BOT),
         (unsigned long)rad_rreg32(rs, REG_HDP_NONSURFACE_BASE));
}

static void dump_display(const struct RadeonState *rs)
{
    int n = radeon_num_crtc(rs->chip);
    uint64 fb_s, fb_e;

    if (n == 0) { DRAD("display: none on this chip"); return; }
    fb_range(rs, &fb_s, &fb_e);

    for (int i = 0; i < n; i++) {
        uint32 o = radeon_eg_crtc_offset(i);
        uint32 crtc = rad_rreg32(rs, RAD_REG_EG_CRTC_CONTROL + o);
        uint32 gen  = rad_rreg32(rs, EG_GRPH_ENABLE + o);
        if (crtc == 0xFFFFFFFFu) { DRAD("CRTC%d: not readable", i); continue; }
        if (!(crtc & RAD_EG_CRTC_MASTER_EN)) { DRAD("CRTC%d: off", i); continue; }

        uint32 ctl  = rad_rreg32(rs, EG_GRPH_CONTROL + o);
        uint32 swap = rad_rreg32(rs, EG_GRPH_SWAP_CONTROL + o);
        uint64 addr = ((uint64)(rad_rreg32(rs, EG_GRPH_PRIMARY_SURFACE_ADDRESS_HIGH + o) & 0xFFu) << 32) |
                      (rad_rreg32(rs, EG_GRPH_PRIMARY_SURFACE_ADDRESS + o) & EG_SURFACE_ADDRESS_MASK);
        uint32 pitch = rad_rreg32(rs, EG_GRPH_PITCH + o);
        uint32 xs = rad_rreg32(rs, EG_GRPH_X_START + o), ys = rad_rreg32(rs, EG_GRPH_Y_START + o);
        uint32 xe = rad_rreg32(rs, EG_GRPH_X_END + o),   ye = rad_rreg32(rs, EG_GRPH_Y_END + o);
        uint32 vps = rad_rreg32(rs, EG_VIEWPORT_START + o);
        uint32 vpz = rad_rreg32(rs, EG_VIEWPORT_SIZE + o);

        DRAD("CRTC%d: on, graphics %s, %s %s, %s, swap %s",
             i, (gen & 1) ? "enabled" : "disabled",
             eg_depth_name(ctl), eg_format_name(ctl), eg_array_mode_name(ctl),
             eg_swap_name(swap));
        DRAD("CRTC%d: surface %lux%lu (x %lu-%lu, y %lu-%lu), pitch %lu px, "
             "viewport %lux%lu at %lu,%lu",
             i, (unsigned long)(xe - xs), (unsigned long)(ye - ys),
             (unsigned long)xs, (unsigned long)xe, (unsigned long)ys, (unsigned long)ye,
             (unsigned long)pitch,
             (unsigned long)(vpz >> 16), (unsigned long)(vpz & 0xFFFFu),
             (unsigned long)(vps >> 16), (unsigned long)(vps & 0xFFFFu));

        if (addr >= fb_s && addr <= fb_e) {
            uint64 off = addr - fb_s;
            if (off < rs->vram_aperture)
                DRAD("CRTC%d: scanout GPU " X64F " = VRAM +0x%08lx = CPU 0x%08lx",
                     i, X64(addr), (unsigned long)off,
                     (unsigned long)(rs->vram_base + (uint32)off));
            else
                DRAD("CRTC%d: scanout GPU " X64F " = VRAM +" X64F
                     " (outside the CPU-visible %lu MB)", i,
                     X64(addr), X64(off),
                     (unsigned long)(rs->vram_aperture >> 20));
        } else {
            DRAD("CRTC%d: scanout GPU " X64F " (not in VRAM: GART/system memory)",
                 i, X64(addr));
        }
    }
}

static void dump_vm(const struct RadeonState *rs)
{
    uint32 l2  = rad_rreg32(rs, REG_VM_L2_CNTL);
    uint32 c0  = rad_rreg32(rs, REG_VM_CONTEXT0_CNTL);
    uint32 c1  = rad_rreg32(rs, REG_VM_CONTEXT1_CNTL);
    uint32 pts = rad_rreg32(rs, REG_VM_CONTEXT0_PT_START);
    uint32 pte = rad_rreg32(rs, REG_VM_CONTEXT0_PT_END);
    uint32 ptb = rad_rreg32(rs, REG_VM_CONTEXT0_PT_BASE);

    DRAD("GART (VM context 0): %s, depth %lu, L2 cache %s, context 1 %s",
         (c0 & 1) ? "enabled" : "disabled", (unsigned long)((c0 >> 1) & 3),
         (l2 & 1) ? "on" : "off", (c1 & 1) ? "enabled" : "disabled");
    if (c0 & 1) {
        uint64 s = (uint64)pts << 12, e = ((uint64)pte << 12) | 0xFFFull;
        DRAD("GART: GPU " X64F "-" X64F " (%lu MB), page table at " X64F,
             X64(s), X64(e),
             (unsigned long)((e >= s) ? ((e - s + 1) >> 20) : 0),
             X64((uint64)ptb << 12));
    }
}

static void dump_cp(const struct RadeonState *rs)
{
    uint32 grbm = rad_rreg32(rs, REG_GRBM_STATUS);
    uint32 me   = rad_rreg32(rs, REG_CP_ME_CNTL);
    uint32 cntl = rad_rreg32(rs, REG_CP_RB0_CNTL);
    uint32 base = rad_rreg32(rs, REG_CP_RB0_BASE);

    DRAD("GPU: GRBM_STATUS 0x%08lx (%s), SRBM_STATUS 0x%08lx",
         (unsigned long)grbm, (grbm & 0x80000000u) ? "busy" : "idle",
         (unsigned long)rad_rreg32(rs, REG_SRBM_STATUS));
    if (rs->family >= RADEON_FAMILY_SI)
        DRAD("CP: ME %s, PFP %s, CE %s (CP_ME_CNTL 0x%08lx)",
             (me & (1u << 28)) ? "halted" : "running",
             (me & (1u << 26)) ? "halted" : "running",
             (me & (1u << 24)) ? "halted" : "running", (unsigned long)me);
    else
        DRAD("CP: CP_ME_CNTL 0x%08lx", (unsigned long)me);
    if (rs->chip == CHIP_CAYMAN && ((me & 0x14000000u) || !(cntl & 0x3fu))) {
        DRAD("CP ring 0: inactive (halted or unconfigured)");
        return;
    }
    /* BUF_SWAP field: sid.h/cikd.h define only BUF_SWAP_32BIT (2 << 16),
     * which Linux sets on big-endian hosts */
    uint32 sw = (cntl >> 16) & 3;
    char swb[8] = "32bit";
    if (sw != 2) { swb[0] = (char)('0' + sw); swb[1] = '\0'; }
    DRAD("CP ring 0: GPU " X64F ", %lu KB, rptr %lu, wptr %lu, swap %s, "
         "rptr writeback 0x%08lx",
         X64((uint64)base << 8),
         ring_kb(8, cntl & 0x3Fu),
         (unsigned long)rad_rreg32(rs, REG_CP_RB0_RPTR),
         (unsigned long)rad_rreg32(rs, REG_CP_RB0_WPTR),
         swb,
         (unsigned long)rad_rreg32(rs, REG_CP_RB0_RPTR_ADDR));
}

static void dump_si_dma(const struct RadeonState *rs)
{
    for (int i = 0; i < 2; i++) {
        uint32 o = i ? SI_DMA1_OFFSET : 0;
        uint32 cntl = rad_rreg32(rs, REG_SI_DMA_RB_CNTL + o);
        if (!(cntl & 1)) { DRAD("DMA%d ring: off", i); continue; }
        DRAD("DMA%d ring: GPU " X64F ", %lu KB, rptr %lu, wptr %lu, swap %s",
             i, X64((uint64)rad_rreg32(rs, REG_SI_DMA_RB_BASE + o) << 8),
             ring_kb(4, (cntl >> 1) & 0x1Fu),
             (unsigned long)rad_rreg32(rs, REG_SI_DMA_RB_RPTR + o),
             (unsigned long)rad_rreg32(rs, REG_SI_DMA_RB_WPTR + o),
             (cntl & (1u << 9)) ? "8in32" : "none");
    }
}

void radeon_dump_state(const struct RadeonState *rs)
{
    if (!rs->mmio_base || rs->regs_dead) return;
    if (rs->family < RADEON_FAMILY_EVERGREEN) {
        DRAD("state dump: only Evergreen and newer are covered so far");
        return;
    }
    DRAD("---- current card state (read-only) ----");
    dump_mc(rs);
    dump_display(rs);
    dump_vm(rs);
    dump_cp(rs);
    if (rs->family == RADEON_FAMILY_SI)
        dump_si_dma(rs);
}
