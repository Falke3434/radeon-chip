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
    if (!rc->gfx)
        return;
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
        rchip_rm_init(rc);
    }
}
