/* SPDX-License-Identifier: MIT */
/*
 * rchip_gfx.c -- radeon.chip's start of the graphics engine (command
 * processor, GFX ring) with the microcode built into the driver, as
 * RadeonHD.chip does it.  The hardware side is
 * src/radeon/radeon_si_gfx.c (Southern Islands).
 *
 * rchip_gfx_init() starts the engine and tests the ring (the CP writes a
 * value into a scratch register).  It runs before the DMA engine is
 * started: si_gpu_init() also sets the DMA engines' tiling configuration.
 * rchip_gfx_2d_init() then sets up 2D drawing with it and tests that;
 * whatever fails, the DMA engine and graphics.library draw as before.
 */

#include "rchip/rchip.h"
#include "radeon/radeon_dpm.h"
#include "radeon/radeon_cayman_raster.h"

/* 0.60e: Linux starts the RLC between si_gpu_init and the CP (si_startup ->
 * si_irq_init -> si_rlc_resume), with its clear-state block in VRAM */
static void gfx_pre_cp(void *ctx, uint32 se, uint32 sh_per_se, uint32 cu_per_sh)
{
    struct RChip *rc = (struct RChip *)ctx;
    volatile uint32 *buf = (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_RLC);
    if (!radeon_dpm_si_rlc(&rc->rs, buf, rc->res_gpu + RCHIP_RES_RLC, RCHIP_RLC_BYTES,
                           se, sh_per_se, cu_per_sh))
        DCHIP("gfx: RLC not started -- clock gating as the VBIOS left it");
}

void rchip_gfx_init(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;

    rc->gfx = FALSE;
    if (rs->chip == CHIP_CAYMAN) {
        if (rc->res_off) rc->gfx = radeon_cayman_cp_init(rs, (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_GFX_RING), rc->res_gpu + RCHIP_RES_GFX_RING, RCHIP_GFX_RING_BYTES, rc->res_gpu + RCHIP_RES_TEST + 0xfe0);
        if (rc->gfx) {
            volatile uint8 *res = (volatile uint8 *)(rc->vram_cpu + rc->res_off);
            uint32 modes = radeon_cayman_composite_test(rs,
                (volatile uint32 *)(res + RCHIP_RES_GFX_SHADER),
                rc->res_gpu + RCHIP_RES_GFX_SHADER,
                (volatile uint32 *)(res + RCHIP_RES_SCRATCH),
                rc->res_gpu + RCHIP_RES_SCRATCH);
            if (radeon_cayman_render_ok(rs)) {
                uint32 baseline=radeon_cayman_raster_test(rs,(volatile uint32 *)(res+RCHIP_RES_SCRATCH),
                                                rc->res_gpu+RCHIP_RES_SCRATCH);
                BOOL baseline_idle=radeon_cayman_cp_idle(rs);
                if(baseline_idle) radeon_cayman_raster_fast_test(rs,(volatile uint32 *)(res+RCHIP_RES_SCRATCH),
                                                rc->res_gpu+RCHIP_RES_SCRATCH);
                if (!radeon_cayman_cp_idle(rs)) {
                    BOOL new_test_failed=radeon_cayman_optional95_failed();
                    /* Optional new raster tests must not permanently replace
                     * the earlier, verified compositor. DMA/GART are not yet
                     * started. Use the existing guarded CP init once and
                     * reverify the baseline, without repeating raster tests. */
                    DCHIP("cayman: optional raster test stalled; attempting baseline CP/render recovery (fast path disabled)");
                    rc->gfx=radeon_cayman_cp_init(rs,(volatile uint32 *)(res+RCHIP_RES_GFX_RING),
                        rc->res_gpu+RCHIP_RES_GFX_RING,RCHIP_GFX_RING_BYTES,rc->res_gpu+RCHIP_RES_TEST+0xfe0);
                    modes=rc->gfx?radeon_cayman_composite_test(rs,
                        (volatile uint32 *)(res+RCHIP_RES_GFX_SHADER),rc->res_gpu+RCHIP_RES_GFX_SHADER,
                        (volatile uint32 *)(res+RCHIP_RES_SCRATCH),rc->res_gpu+RCHIP_RES_SCRATCH):0;
                    if(baseline_idle && baseline && radeon_cayman_render_ok(rs))
                        (void)radeon_cayman_raster_test(rs,(volatile uint32 *)(res+RCHIP_RES_SCRATCH),
                                                      rc->res_gpu+RCHIP_RES_SCRATCH);
                    if(new_test_failed && radeon_cayman_cp_idle(rs)) {
                        DCHIP("cayman: failed optional test blacklisted; reverify surviving optional paths");
                        radeon_cayman_raster_fast_test(rs,(volatile uint32 *)(res+RCHIP_RES_SCRATCH),
                                                      rc->res_gpu+RCHIP_RES_SCRATCH);
                    }
                }
            }
            DCHIP("cayman: VLIW4 verified composite mode mask 0x%lx", (unsigned long)modes);
            if (rad_rreg32(rs, 0x86d8) & 0x14000000u) rc->gfx = FALSE;
        }
        return;
    }
    if (rs->chip < CHIP_TAHITI || rs->chip > CHIP_HAINAN) {
        DCHIP("gfx: graphics engine start is implemented for Southern Islands only");
        return;
    }
    if (!rc->res_off) {
        DCHIP("gfx: no reserved VRAM");
        return;
    }
    volatile uint32 *ring = (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_GFX_RING);
    uint64 ring_gpu = rc->res_gpu + RCHIP_RES_GFX_RING;
    uint64 wb_gpu   = rc->res_gpu + RCHIP_RES_TEST + 0xfe0;

    /* a GART an earlier run of this driver left on (warm reboot) goes off */
    radeon_si_gart_quiesce(rs, rc->res_gpu + RCHIP_RES_GART_TABLE);
    radeon_si_gart_quiesce(rs, rc->fb_gpu + rs->vram_aperture - RCHIP_GART_OLD_TOP);
    radeon_si_gfx_set_pre_cp(gfx_pre_cp, rc);
    rc->gfx = radeon_si_gfx_init(rs, ring, ring_gpu, RCHIP_GFX_RING_BYTES, wb_gpu);
    if (!rc->gfx && radeon_atom_sclk_fallback(rs)) {
        /* 0.54: the CP did not start at the PowerPlay engine clock */
        DCHIP("gfx: ring test failed at the PowerPlay engine clock -- again at 850 MHz");
        rc->gfx = radeon_si_gfx_init(rs, ring, ring_gpu, RCHIP_GFX_RING_BYTES, wb_gpu);
    }
    if (rc->gfx)
        DCHIP("gfx: graphics engine running (ring at VRAM +0x%08lx)",
              (unsigned long)(rc->res_off + RCHIP_RES_GFX_RING));
    else
        DCHIP("gfx: graphics engine not started -- drawing unchanged");
}

/* 2D drawing with the 3D engine: shaders into the reserved block, the
 * constant state into the ring, then a self-test (fill, copy, ROP3) in
 * the reserved test area.  Called from rchip_accel_init once the DMA
 * engine runs (the drawing functions fall back to it). */
void rchip_gfx_2d_init(struct RChip *rc)
{
    rc->gfx2d = FALSE;
    rc->cp_copy = TRUE;                 /* the diag tests switch it off on a failure */
    if (!rc->gfx || rc->rs.chip == CHIP_CAYMAN) {
        rc->cp_copy = FALSE;
        if(rc->rs.chip==CHIP_CAYMAN && rc->gfx) {
            uint32 modes=radeon_cayman_raster_modes(&rc->rs);
            DCHIP("gfx: native Cayman 2D raster mask %05lx (%s); DMA preferred for large fills/copies",
                (unsigned long)modes,modes==NI_RASTER_ALL?"all tests passed":"partial or unavailable");
        }
        return;
    }
    UBYTE *res = rc->vram_cpu + rc->res_off;
    rc->gfx2d = radeon_si_gfx_2d_init(&rc->rs,
        (volatile uint8 *)(res + RCHIP_RES_GFX_SHADER), rc->res_gpu + RCHIP_RES_GFX_SHADER,
        (volatile uint32 *)(res + RCHIP_RES_TEST + RCHIP_GFX_FENCE),
        rc->res_gpu + RCHIP_RES_TEST + RCHIP_GFX_FENCE,
        (volatile uint32 *)(res + RCHIP_RES_GFX_TEST), rc->res_gpu + RCHIP_RES_GFX_TEST);
    if (!rc->gfx2d)
        DCHIP("gfx: 2D drawing stays with the DMA engine");
    else {
        uint32 bad = radeon_si_gfx_series(&rc->rs,
            (volatile uint32 *)(res + RCHIP_RES_SCRATCH), rc->res_gpu + RCHIP_RES_SCRATCH);
        if (bad & 4)
            rc->cp_copy = FALSE;
        radeon_si_gfx_choose_paths(&rc->rs, rc->res_gpu + RCHIP_RES_SCRATCH);
        radeon_si_gfx_measure(&rc->rs, rc->res_gpu + RCHIP_RES_SCRATCH);
        /* from here on operations queue up; WaitBlitter and every CPU
         * access in radeon.chip wait for them (rchip_accel_sync) */
        radeon_si_gfx_set_async(&rc->rs, TRUE);
        rc->staging_pos = 0;
        rchip_gart_init(rc);

    }
}

/* ---------------------------------------------------------------------
 * 0.61: GPU reset after a hang, as Linux radeon_gpu_reset() does when a
 * fence does not come (radeon_fence_wait -> lockup -> radeon_gpu_reset):
 *   si_asic_reset (soft reset of what is busy, si_gpu_soft_reset with
 *   evergreen_mc_stop/resume around it), then what si_startup does for
 *   the parts radeon.chip runs: GART registers (when the VM block was
 *   reset), si_gpu_init, RLC, CP, ring test, DMA engine, the interrupt
 *   ring; the fences of the lost work are completed (radeon_fence_driver_
 *   force_completion) and the mode is set again (drm_helper_resume_force_
 *   mode).  Not done (Linux radeon_resume -> si_resume): atom_asic_init
 *   and the power management resume -- the soft reset leaves the SMC and
 *   the clocks alone.  At most 3 resets per boot; after that 2D drawing
 *   stays with the DMA engine and the CPU, as before 0.61.
 * The caller holds accel_mutex.
 * --------------------------------------------------------------------- */
#define RST_MAX         3
#define RESET_DMA_BIT   (1u << 2)
#define RESET_VMC_BIT   (1u << 9)
#define RESET_IH_BIT    (1u << 8)
#define RESET_DC_BIT    (1u << 11)

void rchip_gfx_reset_locked(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    uint32 mask, left, crtc_ctl = 0, blank_ctl = 0;
    BOOL ok;

    if (rs->chip == CHIP_CAYMAN || !rc->gfx || !radeon_si_gfx_hung(rs))
        return;
    if (rc->gfx_resets >= RST_MAX) {
        if (rc->gfx_resets == RST_MAX) {
            DCHIP("gfx: engine hung again -- %u resets done, 2D drawing with the 3D engine stays off",
                  (unsigned)RST_MAX);
            rc->gfx_resets++;
        }
        return;
    }
    rc->gfx_resets++;
    mask = radeon_si_gfx_reset_check(rs);
    DCHIP("gfx: engine hung -- GPU reset %lu of %u (Linux radeon_gpu_reset), busy blocks 0x%08lx",
          (unsigned long)rc->gfx_resets, (unsigned)RST_MAX, (unsigned long)mask);
    if (rc->crtc >= 0) {
        uint32 o = radeon_eg_crtc_offset(rc->crtc);
        crtc_ctl  = rad_rreg32(rs, 0x6e70 + o);         /* CRTC_CONTROL */
        blank_ctl = rad_rreg32(rs, 0x6e74 + o);         /* CRTC_BLANK_CONTROL */
    }
    if (mask)
        radeon_dpm_si_reset_prep(rs);                   /* PG/CG off, RLC stop */
    left = radeon_si_gfx_soft_reset(rs, mask);
    if (left)
        DCHIP("gfx: still busy after the soft reset: 0x%08lx", (unsigned long)left);
    if (mask & RESET_VMC_BIT)
        radeon_si_gart_reprogram(rs);
    ok = radeon_si_gfx_restart(rs);
    if (!ok)
        DCHIP("gfx: graphics engine did not start again after the reset");
    else {
        ok = radeon_si_gfx_2d_restart(rs);
        if (!ok)
            DCHIP("gfx: 2D state after the reset: the fence did not come");
    }
    if (mask & RESET_DMA_BIT)
        rchip_accel_dma_restart(rc);
    if (mask & RESET_IH_BIT)
        rchip_irq_resume(rc);
    if (mask)
        rchip_display_after_reset(rc, crtc_ctl, blank_ctl, (mask & RESET_DC_BIT) != 0);
    rc->gfx2d = ok;
    DCHIP("gfx: GPU reset %s -- 2D drawing with the 3D engine %s",
          ok ? "succeeded" : "failed", ok ? "on again" : "stays off");
}
