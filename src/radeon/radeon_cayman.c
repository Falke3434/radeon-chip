/*
 * Copyright 2010 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Alex Deucher
 */
/* Cayman-only hardware defaults, adapted from Linux ni.c. */
#include "radeon/radeon_hw.h"
#include "nid.h"
#include "radeon/radeon_cayman_tiling.h"
#define RREG32(r) rad_rreg32(rs,(r))
#define WREG32(r,v) rad_wreg32(rs,(r),(v))
#include "radeon/radeon_build_family.h"
#if RAD_BUILD_NI
static BOOL cayman_reg_matches(struct RadeonState *rs, uint32 reg, uint32 want, uint32 mask)
{
    uint32 got = RREG32(reg);
    if (got != 0xffffffffu && !((got ^ want) & mask)) return TRUE;
    DRAD("cayman: tiling reg %04lx: wanted %08lx, got %08lx, mask %08lx",
         (unsigned long)reg, (unsigned long)want, (unsigned long)got, (unsigned long)mask);
    return FALSE;
}
int radeon_cayman_gpu_init(struct RadeonState *rs)
{
    uint32 gb_addr_config=CAYMAN_GB_ADDR_CONFIG_GOLDEN, cgts_tcc_disable, sx_debug_1, smx_dc_ctl0, cgts_sm_ctrl_reg, hdp_host_path_cntl, tmp, disabled_rb_mask;
    int i,j,display_active=0;
    struct RadeonCaymanTiling tiling;
    uint32 ramcfg;
    /* Keep an all-or-nothing snapshot of the addressing registers. */
    static const uint32 geom_regs[]={GB_ADDR_CONFIG,DMIF_ADDR_CONFIG,HDP_ADDR_CONFIG,
        DMA_TILING_CONFIG+DMA0_REGISTER_OFFSET,DMA_TILING_CONFIG+DMA1_REGISTER_OFFSET,
        UVD_UDEC_ADDR_CONFIG,UVD_UDEC_DB_ADDR_CONFIG,UVD_UDEC_DBW_ADDR_CONFIG,GB_BACKEND_MAP};
    static const uint32 geom_masks[]={0x33773777u,0x70073777u,0x33773777u,
        0x73773777u,0x73773777u,0x33773777u,0x33773777u,0x33773777u,0xffffffffu};
    uint32 geom_saved[sizeof(geom_regs)/sizeof(geom_regs[0])];
    BOOL geom_changed=FALSE, topo_valid=TRUE;
    if (!rs || rs->chip != CHIP_CAYMAN || rs->shared || !rs->mmio_base || rs->mmio_size < 0x20000) return -1;
    if ((RREG32(GRBM_STATUS)&GUI_ACTIVE) || (RREG32(CP_ME_CNTL)&0x14000000u)!=0x14000000u || (RREG32(DMA_RB_CNTL)|RREG32(DMA_RB_CNTL+DMA1_REGISTER_OFFSET))&1) return -1;
    for (i=0;i<radeon_num_crtc(rs->chip);i++) if (RREG32(0x6e70+radeon_eg_crtc_offset(i))&1) display_active=1;
    rs->cayman_tiling_valid = FALSE;
    rs->cayman_topo_valid = FALSE;
    (void)RREG32(MC_SHARED_CHMAP);
    ramcfg = RREG32(MC_ARB_RAMCFG);
    if (!radeon_cayman_mc_geometry(CAYMAN_GB_ADDR_CONFIG_GOLDEN,ramcfg,&gb_addr_config) ||
        !radeon_cayman_decode_tiling(gb_addr_config, ramcfg, &tiling)) {
        DRAD("cayman: invalid MC/GB geometry, GPU defaults not changed");
        return -1;
    }
    if (display_active) {
        DRAD("cayman: display active; no address geometry changes, native rendering deferred");
        return 0;
    }
    for (i=0;i<(int)(sizeof(geom_regs)/sizeof(geom_regs[0]));i++) {
        geom_saved[i]=RREG32(geom_regs[i]);
        if (geom_saved[i]==0xffffffffu && (i<5 || i==8)) {
            DRAD("cayman: address geometry register unreadable; native rendering deferred");
            return -1;
        }
    }
    DRAD("cayman: MC-derived GB_ADDR_CONFIG %08lx (MC %08lx; previous GB %08lx)",
        (unsigned long)gb_addr_config,(unsigned long)ramcfg,(unsigned long)geom_saved[0]);
	/* Initialize HDP */
	for (i = 0, j = 0; i < 32; i++, j += 0x18) {
		WREG32((0x2c14 + j), 0x00000000);
		WREG32((0x2c18 + j), 0x00000000);
		WREG32((0x2c1c + j), 0x00000000);
		WREG32((0x2c20 + j), 0x00000000);
		WREG32((0x2c24 + j), 0x00000000);
	}

	WREG32(GRBM_CNTL, GRBM_READ_TIMEOUT(0xff));
	/* IRQ handler not installed yet: leave SRBM interrupt masked. */
	WREG32(SRBM_INT_CNTL, 0);
	WREG32(SRBM_INT_ACK, 0x1);



	tmp = 0;
	for (i = (2 - 1); i >= 0; i--) {
		uint32 rb_disable_bitmap;

		WREG32(GRBM_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_INDEX(i));
		WREG32(RLC_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_INDEX(i));
		{ uint32 raw = RREG32(CC_RB_BACKEND_DISABLE);
          if (raw == 0xffffffffu) topo_valid=FALSE;
          rb_disable_bitmap = (raw & 0x00ff0000) >> 16;
          rs->cayman_topo_rb[i] = (~rb_disable_bitmap)&0xfu;
        }
		tmp <<= 4;
		tmp |= rb_disable_bitmap & 0xf;
	}
	/* enabled rb are just the one not disabled :) */
	disabled_rb_mask = tmp;
	tmp = 0;
	for (i = 0; i < (4 * 2); i++)
		tmp |= (1 << i);
    /* Do not invent enabled backends if the fuse read is invalid. */
    if ((disabled_rb_mask & tmp) == tmp) {
        WREG32(GRBM_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_BROADCAST_WRITES);
        WREG32(RLC_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_BROADCAST_WRITES);
        DRAD("cayman: no usable render backends reported");
        return -1;
    }

	tmp = 0;
	for (i = 0; i < 2; i++) {
		uint32 simd_disable_bitmap;

		WREG32(GRBM_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_INDEX(i));
		WREG32(RLC_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_INDEX(i));
		{ uint32 raw = RREG32(CC_GC_SHADER_PIPE_CONFIG);
          if (raw == 0xffffffffu) topo_valid=FALSE;
          simd_disable_bitmap = (raw & 0xffff0000) >> 16;
          rs->cayman_topo_simd[i] = (~simd_disable_bitmap)&0xfffu;
        }
		DRAD("cayman: SE%u SIMD disable mask 0x%03x", (unsigned)i, (unsigned)(simd_disable_bitmap & 0xfffu));
		/* Each SE contributes exactly 16 bits, including four absent SIMDs. */
		tmp = (tmp << 16) | ((simd_disable_bitmap & 0xfffu) | 0xf000u);
	}
    rs->cayman_active_simds = (uint32)__builtin_popcount(~tmp);
	DRAD("cayman: active SIMD count %u", (unsigned)rs->cayman_active_simds);

	WREG32(GRBM_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_BROADCAST_WRITES);
	WREG32(RLC_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_BROADCAST_WRITES);

    /* Linux ni.c writes the full address-config word to each client.
     * Unavailable UVD clients are not touched (the driver does not use UVD). */
    for (i=0;i<8;i++) if (geom_saved[i]!=0xffffffffu) WREG32(geom_regs[i],gb_addr_config);
    geom_changed=TRUE;

	tmp = 0;
    { unsigned count = 0, remain, ratio, rb;
      for (rb=0; rb<8; rb++) if (!(disabled_rb_mask & (1u<<rb))) count++;
      if (!count) return -1;
      ratio=8/count; remain=8%count;
      for (int rb=7; rb>=0; rb--) if (!(disabled_rb_mask & (1u<<rb))) {
          for (unsigned k=0;k<ratio;k++) tmp=(tmp<<4)|rb;
          if (remain) { tmp=(tmp<<4)|rb; remain--; }
      }
    }
    WREG32(GB_BACKEND_MAP, tmp);
    rs->cayman_backend_map = tmp;

	cgts_tcc_disable = 0xffff0000;
	for (i = 0; i < 8; i++)
		cgts_tcc_disable &= ~(1 << (16 + i));
	WREG32(CGTS_TCC_DISABLE, cgts_tcc_disable);
	WREG32(CGTS_SYS_TCC_DISABLE, cgts_tcc_disable);
	WREG32(CGTS_USER_SYS_TCC_DISABLE, cgts_tcc_disable);
	WREG32(CGTS_USER_TCC_DISABLE, cgts_tcc_disable);

	/* reprogram the shader complex */
	cgts_sm_ctrl_reg = RREG32(CGTS_SM_CTRL_REG);
	for (i = 0; i < 16; i++)
		WREG32(CGTS_SM_CTRL_REG, OVERRIDE);
	WREG32(CGTS_SM_CTRL_REG, cgts_sm_ctrl_reg);

	/* set HW defaults for 3D engine */
	WREG32(CP_MEQ_THRESHOLDS, MEQ1_START(0x30) | MEQ2_START(0x60));

	sx_debug_1 = RREG32(SX_DEBUG_1);
	sx_debug_1 |= ENABLE_NEW_SMX_ADDRESS;
	WREG32(SX_DEBUG_1, sx_debug_1);

	smx_dc_ctl0 = RREG32(SMX_DC_CTL0);
	smx_dc_ctl0 &= ~NUMBER_OF_SETS(0x1ff);
	smx_dc_ctl0 |= NUMBER_OF_SETS(8);
	WREG32(SMX_DC_CTL0, smx_dc_ctl0);

	WREG32(SPI_CONFIG_CNTL_1, VTX_DONE_DELAY(4) | CRC_SIMD_ID_WADDR_DISABLE);

	/* need to be explicitly zero-ed */
	WREG32(VGT_OFFCHIP_LDS_BASE, 0);
	WREG32(SQ_LSTMP_RING_BASE, 0);
	WREG32(SQ_HSTMP_RING_BASE, 0);
	WREG32(SQ_ESTMP_RING_BASE, 0);
	WREG32(SQ_GSTMP_RING_BASE, 0);
	WREG32(SQ_VSTMP_RING_BASE, 0);
	WREG32(SQ_PSTMP_RING_BASE, 0);

	WREG32(TA_CNTL_AUX, DISABLE_CUBE_ANISO);

	WREG32(SX_EXPORT_BUFFER_SIZES, (COLOR_BUFFER_SIZE((256 / 4) - 1) |
					POSITION_BUFFER_SIZE((64 / 4) - 1) |
					SMX_BUFFER_SIZE((192 / 4) - 1)));

	WREG32(PA_SC_FIFO_SIZE, (SC_PRIM_FIFO_SIZE(256) |
				 SC_HIZ_TILE_FIFO_SIZE(48) |
				 SC_EARLYZ_TILE_FIFO_SIZE(304)));


	WREG32(VGT_NUM_INSTANCES, 1);

	WREG32(CP_PERFMON_CNTL, 0);

	WREG32(SQ_MS_FIFO_SIZES, (CACHE_FIFO_SIZE(16 * 2) |
				  FETCH_FIFO_HIWATER(0x4) |
				  DONE_FIFO_HIWATER(0xe0) |
				  ALU_UPDATE_FIFO_HIWATER(0x8)));

	WREG32(SQ_GPR_RESOURCE_MGMT_1, NUM_CLAUSE_TEMP_GPRS(4));
	WREG32(SQ_CONFIG, (VC_ENABLE |
			   EXPORT_SRC_C |
			   GFX_PRIO(0) |
			   CS1_PRIO(0) |
			   CS2_PRIO(1)));
	WREG32(SQ_DYN_GPR_CNTL_PS_FLUSH_REQ, DYN_GPR_ENABLE);

	WREG32(PA_SC_FORCE_EOV_MAX_CNTS, (FORCE_EOV_MAX_CLK_CNT(4095) |
					  FORCE_EOV_MAX_REZ_CNT(255)));

	WREG32(VGT_CACHE_INVALIDATION, CACHE_INVALIDATION(VC_AND_TC) |
	       AUTO_INVLD_EN(ES_AND_GS_AUTO));

	WREG32(VGT_GS_VERTEX_REUSE, 16);
	WREG32(PA_SC_LINE_STIPPLE_STATE, 0);

	WREG32(CB_PERF_CTR0_SEL_0, 0);
	WREG32(CB_PERF_CTR0_SEL_1, 0);
	WREG32(CB_PERF_CTR1_SEL_0, 0);
	WREG32(CB_PERF_CTR1_SEL_1, 0);
	WREG32(CB_PERF_CTR2_SEL_0, 0);
	WREG32(CB_PERF_CTR2_SEL_1, 0);
	WREG32(CB_PERF_CTR3_SEL_0, 0);
	WREG32(CB_PERF_CTR3_SEL_1, 0);

	tmp = RREG32(HDP_MISC_CNTL);
	tmp |= HDP_FLUSH_INVALIDATE_CACHE;
	WREG32(HDP_MISC_CNTL, tmp);

	hdp_host_path_cntl = RREG32(HDP_HOST_PATH_CNTL);
	WREG32(HDP_HOST_PATH_CNTL, hdp_host_path_cntl);

	WREG32(PA_CL_ENHANCE, CLIP_VTX_REORDER_ENA | NUM_CLIP_SEQ(3));

	radeon_udelay(50);

    /* Read back the programmed geometry; restore the entire snapshot if
     * any of the rendering/display/DMA clients disagrees. UVD is not used
     * by this driver, but is programmed consistently as in ni.c. */
    for (i=0;i<9;i++) {
        if (i>=5 && i<=7) continue;
        if (!cayman_reg_matches(rs,geom_regs[i],i==8?rs->cayman_backend_map:gb_addr_config,geom_masks[i])) {
            BOOL restored=TRUE;
            if (geom_changed) {
                for (j=8;j>=0;j--) if (geom_saved[j]!=0xffffffffu) WREG32(geom_regs[j],geom_saved[j]);
                for (j=0;j<9;j++) {
                    if (j>=5 && j<=7) continue;
                    if (!cayman_reg_matches(rs,geom_regs[j],geom_saved[j],geom_masks[j])) restored=FALSE;
                }
            }
            DRAD("cayman: address geometry readback FAILED, rollback %s",restored?"PASS":"FAIL");
            return restored?-1:-2;
        }
    }
    rs->cayman_tile_config = tiling.tile_config;
    rs->cayman_tiling_valid = !display_active;
    rs->cayman_topo_gb = RREG32(GB_ADDR_CONFIG);
    rs->cayman_topo_ram = ramcfg;
    rs->cayman_topo_valid = topo_valid && rs->cayman_tiling_valid &&
        rs->cayman_topo_gb != 0xffffffffu;
    DRAD("cayman: tiling config %04lx: %lu pipes, %lu banks, %lu B interleave, %lu KB row, backend %08lx%s",
         (unsigned long)tiling.tile_config, (unsigned long)tiling.pipes,
         (unsigned long)tiling.banks, (unsigned long)tiling.interleave_bytes,
         (unsigned long)tiling.row_kb, (unsigned long)rs->cayman_backend_map,
         display_active ? " (display geometry preserved)" : " (readback PASS)");
    DRAD("cayman: GPU defaults initialized, display active %d",display_active);
    return 0;
}

/* Preserve firmware scanout addresses. DCE5 DP streams need a separate
 * encoder stop/resume path; refuse them rather than disrupt the link. */
void radeon_cayman_display_resume(struct RadeonState *rs, struct RadeonCaymanDisplaySave *save)
{
    for(unsigned i=0;i<6;i++) if(save->changed & (1u<<i)) {
        uint32 o=radeon_eg_crtc_offset(i);
        WREG32(0x6ed4+o,1); WREG32(0x6e70+o,save->control[i]); WREG32(0x6ed4+o,0);
    }
    WREG32(0x300,save->vga); save->changed=0;
    DRAD("cayman: display controls restored");
}
int radeon_cayman_display_stop(struct RadeonState *rs, struct RadeonCaymanDisplaySave *save)
{
    static const uint32 dig[]={0,0xc00,0x9800,0xa400,0xb000,0xbc00};
    unsigned n,i; uint32 o,frame;
    if(!rs || rs->shared || rs->chip!=CHIP_CAYMAN || rs->mmio_size<0x20000) return -1;
    if((RREG32(GRBM_STATUS)&GUI_ACTIVE) || (RREG32(CP_ME_CNTL)&0x14000000u)!=0x14000000u || ((RREG32(DMA_RB_CNTL)|RREG32(DMA_RB_CNTL+DMA1_REGISTER_OFFSET))&1)) return -1;
    for(i=0;i<6;i++) if(RREG32(0x730c+dig[i])&1) { DRAD("cayman: active DP stream, display stop deferred"); return -1; }
    save->changed=0; save->vga=RREG32(0x300);
    for(i=0;i<6;i++) {
        o=radeon_eg_crtc_offset(i); save->control[i]=RREG32(0x6e70+o);
        if((save->control[i]&1) && (RREG32(0x6ed4+o)&1)) return -1;
    }
    WREG32(0x300,0);
    for(i=0;i<6;i++) if(save->control[i]&1) {
        o=radeon_eg_crtc_offset(i); frame=RREG32(0x6e98+o);
        for(n=0;n<100000 && RREG32(0x6e98+o)==frame;n++) radeon_udelay(1);
        if(n==100000) goto fail;
        save->changed|=1u<<i;
        WREG32(0x6ed4+o,1); WREG32(0x6e70+o,save->control[i]|(1u<<24)); WREG32(0x6ed4+o,0);
        frame=RREG32(0x6e98+o);
        for(n=0;n<100000 && RREG32(0x6e98+o)==frame;n++) radeon_udelay(1);
        if(n==100000) goto fail;
        WREG32(0x6ed4+o,1); WREG32(0x6e70+o,(save->control[i]|(1u<<24))&~1u); WREG32(0x6ed4+o,0);
        for(n=0;n<100000 && (RREG32(0x6e70+o)&1);n++) radeon_udelay(1);
        if(n==100000) goto fail;
    }
    for(n=0;n<10000 && (RREG32(SRBM_STATUS)&0x1f00);n++) radeon_udelay(1);
    if(n==10000) goto fail;
    DRAD("cayman: display stopped, mask %x",(unsigned)save->changed); return 0;
fail:
    radeon_cayman_display_resume(rs,save); DRAD("cayman: display stop timeout, restored"); return -1;
}

/* Static thermal register setup, following rv770_set_dpm_event_sources(),
 * rv770_enable_thermal_protection() and rv770_set_thermal_temperature_range().
 * Cayman SMC/DPM is not running: this configures the hardware event path,
 * not the complete Linux DPM thermal throttling state machine. Keep BIOS fan
 * policy and interrupt masks untouched. Use 90 C (Linux R600_TEMP_RANGE_MIN)
 * as a conservative cap, retaining a lower nonzero firmware threshold. */
#define NI_THERM_CTRL       0x72cu
#define NI_THERM_STATUS     0x740u
#define NI_THERM_INT        0x734u
#define NI_THERM_INT_HIGH   0x0000ff00u
#define NI_THERM_INT_LOW    0x00ff0000u
#define NI_THERM_SRC_MASK   0x7u
#define NI_THERM_SRC_DIG    2u
#define NI_THERM_LIMIT_MASK 0x003fc000u
#define NI_THERM_LIMIT_SHIFT 14
#define NI_THERM_CAP_C      90u
int radeon_cayman_thermal_enable(struct RadeonState *rs)
{
    uint32 ctrl, pm, sensor, temp, limit, next, actual, actual_pm, irq, irq_next, irq_actual, high, low;
    if (!rs || rs->shared || rs->chip != CHIP_CAYMAN || !rs->mmio_base ||
        rs->mmio_size < NI_THERM_STATUS + 4 ||
        !radeon_atom_cayman_internal_thermal(rs)) {
        DRAD("cayman: thermal setup deferred: internal sensor not confirmed by ATOM");
        return -1;
    }
    ctrl = RREG32(NI_THERM_CTRL); pm = RREG32(GENERAL_PWRMGT);
    sensor = RREG32(NI_THERM_STATUS);
    irq = RREG32(NI_THERM_INT);
    temp = (sensor >> 16) & 0x7ffu; /* evergreen_get_temp(): half-degrees */
    if (ctrl == 0xffffffffu || pm == 0xffffffffu || sensor == 0xffffffffu || irq == 0xffffffffu ||
        (temp & 0x700u)) {
        DRAD("cayman: thermal sensor/registers invalid, no clock increase");
        return -1;
    }
    limit = (ctrl & NI_THERM_LIMIT_MASK) >> NI_THERM_LIMIT_SHIFT;
    if (!limit || limit > NI_THERM_CAP_C) limit = NI_THERM_CAP_C;
    next = (ctrl & ~(NI_THERM_SRC_MASK | NI_THERM_LIMIT_MASK)) |
           NI_THERM_SRC_DIG | (limit << NI_THERM_LIMIT_SHIFT);
    WREG32(NI_THERM_CTRL, next);
    actual = RREG32(NI_THERM_CTRL);
    if (actual == 0xffffffffu || ((actual ^ next) & (NI_THERM_SRC_MASK | NI_THERM_LIMIT_MASK))) {
        WREG32(NI_THERM_CTRL, ctrl);
        DRAD("cayman: thermal control readback failed (wanted %08lx, got %08lx)",
             (unsigned long)next, (unsigned long)actual);
        return -1;
    }
    /* Keep firmware interrupt masks/status/control bits intact. There is
     * no OS4 thermal interrupt worker, so do not unmask thermal interrupts. */
    high = (irq & NI_THERM_INT_HIGH) >> 8;
    if (!high || high > limit) high = limit;
    low = (irq & NI_THERM_INT_LOW) >> 16;
    if (low >= high) low = 0;
    irq_next = (irq & ~(NI_THERM_INT_HIGH | NI_THERM_INT_LOW)) |
               (high << 8) | (low << 16);
    WREG32(NI_THERM_INT, irq_next);
    irq_actual = RREG32(NI_THERM_INT);
    if (irq_actual == 0xffffffffu || ((irq_actual ^ irq_next) & (NI_THERM_INT_HIGH | NI_THERM_INT_LOW))) {
        WREG32(NI_THERM_INT, irq);
        WREG32(NI_THERM_CTRL, ctrl);
        DRAD("cayman: thermal range readback failed");
        return -1;
    }
    WREG32(GENERAL_PWRMGT, pm & ~THERMAL_PROTECTION_DIS);
    actual_pm = RREG32(GENERAL_PWRMGT);
    if (actual_pm == 0xffffffffu || (actual_pm & THERMAL_PROTECTION_DIS)) {
        WREG32(NI_THERM_INT, irq);
        WREG32(NI_THERM_CTRL, ctrl);
        DRAD("cayman: thermal protection enable readback failed (%08lx)", (unsigned long)actual_pm);
        return -1;
    }
    DRAD("cayman: digital thermal event enabled, limit %lu C, GPU %lu.%lu C; SMC/DPM throttling not verified",
         (unsigned long)limit, (unsigned long)(temp / 2), (unsigned long)((temp & 1) * 5));
    if (temp >= limit * 2) {
        DRAD("cayman: thermal limit reached, no clock increase");
        return -1;
    }
    return 0;
}

/* evergreen_mc_program, PCIe path. Keep firmware FB placement; never relocate
 * live scanout. Only run with all display and submission engines stopped.
 * Compare address fields, not reserved bits. The Cayman PCIe AGP disable
 * writes are the Linux sentinel 0x0fffffff to TOP and BOT with BASE=0.
 * On the 1002:6719 test hardware both boundaries read 0x0003ffff.
 * Accept this exact paired encoding only for the new disabled aperture;
 * do not infer a general AGP address width or relax rollback checks.
 */
#define NI_AGP_DISABLED_WRITE 0x0fffffffu
#define NI_AGP_DISABLED_CAYMAN_READ 0x0003ffffu
#define NI_AGP_DISABLED_24BIT_READ 0x00ffffffu
static const uint32 mc_regs[] = {0x2034,0x2038,0x203c,0x2024,0x2c04,0x2c08,0x2c0c,0x2030,0x2028,0x202c};
static const uint32 mc_masks[] = {0x0fffffffu,0x0fffffffu,0x0fffffffu,0xffffffffu,
                                 0xffffffffu,0xffffffffu,0x3fffffffu,0x0003ffffu,0xffffffffu,0xffffffffu};
static BOOL mc_readback(struct RadeonState *rs, const uint32 *expected, BOOL agp_disable)
{
    uint32 actual[10];
    BOOL ok = TRUE;
    BOOL paired_disable;
    for (unsigned i=0; i<10; i++) actual[i] = RREG32(mc_regs[i]);
    paired_disable = agp_disable && expected[7]==0 && expected[8]==NI_AGP_DISABLED_WRITE &&
        expected[9]==NI_AGP_DISABLED_WRITE && actual[7]==0 && actual[8]==actual[9] &&
        (actual[8]==NI_AGP_DISABLED_WRITE || actual[8]==NI_AGP_DISABLED_CAYMAN_READ ||
         actual[8]==NI_AGP_DISABLED_24BIT_READ);
    for (unsigned i=0; i<10; i++) {
        uint32 got = actual[i];
        if (i>=8 && paired_disable) {
            if (i==8) DRAD("cayman: AGP disabled, TOP/BOT readback %08lx (Linux write %08lx)",
                 (unsigned long)got, (unsigned long)expected[i]);
            continue;
        }
        if (got == 0xffffffffu || ((got ^ expected[i]) & mc_masks[i])) {
            DRAD("cayman: MC reg %04lx: wanted %08lx, got %08lx, mask %08lx",
                 (unsigned long)mc_regs[i], (unsigned long)expected[i],
                 (unsigned long)got, (unsigned long)mc_masks[i]);
            ok = FALSE;
        } else if (got != expected[i]) {
            DRAD("cayman: MC reg %04lx: reserved bits differ (%08lx -> %08lx)",
                 (unsigned long)mc_regs[i], (unsigned long)expected[i], (unsigned long)got);
        }
    }
    return ok;
}
static BOOL mc_idle(struct RadeonState *rs)
{
    for (unsigned i=0; i<10000; i++) {
        if (!(RREG32(SRBM_STATUS) & 0x1f00u)) return TRUE;
        radeon_udelay(1);
    }
    return FALSE;
}
static BOOL mc_unlock(struct RadeonState *rs, uint32 blackout, uint32 bif, uint32 vga)
{
    WREG32(0x20ac,blackout); WREG32(0x5490,bif); WREG32(0x328,vga);
    (void)RREG32(0x5490); radeon_udelay(100);
    return ((RREG32(0x20ac) ^ blackout) & 7u) == 0 &&
           ((RREG32(0x5490) ^ bif) & 3u) == 0 &&
           ((RREG32(0x328) ^ vga) & 16u) == 0;
}
static BOOL mc_lock(struct RadeonState *rs, uint32 blackout, uint32 vga)
{
    WREG32(0x328,vga|16); WREG32(0x5490,0); WREG32(0x20ac,(blackout&~7u)|1);
    (void)RREG32(0x20ac); radeon_udelay(100);
    return (RREG32(0x20ac) & 7u) == 1 && (RREG32(0x5490) & 3u) == 0 &&
           (RREG32(0x328) & 16u) != 0;
}
int radeon_cayman_mc_aperture(struct RadeonState *rs, uint64 scratch)
{
    uint32 old[10], val[10], fb, vga, blackout, bif; uint64 lo,hi; unsigned i,j;
    if (!rs || rs->shared || rs->chip!=CHIP_CAYMAN || !rs->mmio_base || rs->mmio_size<0x20000) return -1;
    if ((RREG32(GRBM_STATUS)&GUI_ACTIVE) || (RREG32(CP_ME_CNTL)&0x14000000u)!=0x14000000u || ((RREG32(DMA_RB_CNTL)|RREG32(DMA_RB_CNTL+DMA1_REGISTER_OFFSET))&1)) return -1;
    for(i=0;i<(unsigned)radeon_num_crtc(rs->chip);i++) if(RREG32(0x6e70+radeon_eg_crtc_offset(i))&1) return -1;
    if ((RREG32(0x1410)|RREG32(0x1414))&1) return -1;
    fb=RREG32(0x2024); lo=(uint64)(fb&0xffff)<<24; hi=((uint64)(fb>>16)<<24)|0xffffff;
    if (fb==0xffffffffu || hi<lo || !rs->vram_size || hi-lo+1<rs->vram_size || scratch<lo || scratch>hi-4095 || (scratch&4095)) return -1;
    if(!mc_idle(rs)) { DRAD("cayman: MC not idle before aperture setup"); return -1; }
    for(i=0;i<10;i++) { old[i]=RREG32(mc_regs[i]); if(old[i]==0xffffffffu) return -1; }
    val[0]=lo>>12; val[1]=hi>>12; val[2]=scratch>>12; val[3]=fb;
    val[4]=lo>>8; val[5]=(2u<<7)|(1u<<30); val[6]=0x3fffffff;
    val[7]=0; val[8]=val[9]=NI_AGP_DISABLED_WRITE;
    vga=RREG32(0x328); blackout=RREG32(0x20ac); bif=RREG32(0x5490);
    if ((blackout&7)==1 || vga==0xffffffffu || blackout==0xffffffffu || bif==0xffffffffu) return -1;
    /* Linux clears the HDP registers before MC stop. No CPU VRAM access while blacked out. */
    for(i=0;i<32;i++) for(j=0;j<5;j++) WREG32(0x2c14+i*0x18+j*4,0);
    WREG32(0x54a0,0);
    if (!mc_lock(rs,blackout,vga)) {
        DRAD("cayman: MC blackout not verified, aperture unchanged");
        return mc_unlock(rs,blackout,bif,vga) ? -1 : -2;
    }
    for(i=0;i<10;i++) WREG32(mc_regs[i],val[i]);
    if(!mc_idle(rs)) {
        DRAD("cayman: MC idle timeout during aperture programming");
        goto restore_locked;
    }
    /* Verify committed registers with BIF restored, rather than while blocked. */
    if(mc_unlock(rs,blackout,bif,vga) && mc_readback(rs,val,TRUE)) {
        DRAD("cayman: MC aperture programmed, FB placement preserved, readback PASS");
        return 0;
    }
    if (!mc_lock(rs,blackout,vga)) {
        (void)mc_unlock(rs,blackout,bif,vga);
        DRAD("cayman: cannot lock MC for aperture rollback");
        return -2;
    }
restore_locked:
    for(i=0;i<10;i++) WREG32(mc_regs[i],old[i]);
    BOOL idle = mc_idle(rs);
    BOOL unlocked = mc_unlock(rs,blackout,bif,vga);
    if (!idle || !unlocked || !mc_readback(rs,old,FALSE)) {
        DRAD("cayman: MC aperture rollback NOT verified");
        return -2;
    }
    DRAD("cayman: MC aperture rejected, previous aperture verified");
    return -1;
}

/* Legacy Cayman firmware from rv770_smc.c: upload starts at SRAM 0x100;
 * its header is at that same address, so offsets below are file-relative.
 * ni_process_firmware_header() consumes these seven big-endian pointers.
 * This only verifies the embedded image layout; it does not touch the SMC. */
BOOL radeon_cayman_smc_validate(const uint8 *data, uint32 size)
{
    static const unsigned offsets[] = {8,12,16,20,32,44,48};
    if (!data || size != 0x79ecu) return FALSE;
    for (unsigned i=0; i<sizeof(offsets)/sizeof(offsets[0]); i++) {
        const uint8 *b = data + offsets[i];
        uint32 addr = ((uint32)b[0]<<24) | ((uint32)b[1]<<16) |
                      ((uint32)b[2]<<8) | b[3];
        if (addr < 0x134u || addr > 0xbffcu || (addr & 3u)) return FALSE;
    }
    return TRUE;
}

#else
int radeon_cayman_gpu_init(struct RadeonState *rs)
{ return -1; }

void radeon_cayman_display_resume(struct RadeonState *rs, struct RadeonCaymanDisplaySave *save)
{  }

int radeon_cayman_display_stop(struct RadeonState *rs, struct RadeonCaymanDisplaySave *save)
{ return -1; }

int radeon_cayman_thermal_enable(struct RadeonState *rs)
{ return -1; }

int radeon_cayman_mc_aperture(struct RadeonState *rs, uint64 scratch)
{ return -1; }

BOOL radeon_cayman_smc_validate(const uint8 *data, uint32 size)
{ return FALSE; }

#endif
