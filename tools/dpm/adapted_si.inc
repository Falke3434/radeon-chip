
/* ======================================================================
 * ADAPTED from Linux si.c si_startup() (lines 6622-6629, "allocate rlc
 * buffers") and evergreen.c sumo_rlc_init() (line 4158, the Southern
 * Islands branches: save/restore block, clear-state block).  What differs:
 *  - no radeon_bo: the two buffers are given by the caller (radeon.chip's
 *    reserved VRAM block, CPU and GPU address, 256-byte aligned); Linux
 *    allocates them with radeon_bo_create/pin/kmap.  The contents are
 *    written exactly as sumo_rlc_init writes them (cpu_to_le32);
 *  - room_bytes: each buffer's size; too small -> -ENOMEM, as a failed
 *    radeon_bo_create would.
 * ====================================================================== */
int radeon_si_rlc_init_lx(struct radeon_device *rdev,
			  volatile u32 *sr_cpu, u64 sr_gpu,
			  volatile u32 *cs_cpu, u64 cs_gpu, u32 room_bytes)
{
	const u32 *src_ptr;
	volatile u32 *dst_ptr;
	u32 dws, i;
	u64 reg_list_mc_addr;

	/* si_startup */
	if (rdev->family == CHIP_VERDE) {
		rdev->rlc.reg_list = verde_rlc_save_restore_register_list;
		rdev->rlc.reg_list_size =
			(u32)ARRAY_SIZE(verde_rlc_save_restore_register_list);
	}
	rdev->rlc.cs_data = si_cs_data;

	/* sumo_rlc_init, SI */
	src_ptr = rdev->rlc.reg_list;
	if (src_ptr) {
		/* save restore block */
		if (rdev->rlc.reg_list_size * 4 > room_bytes)
			return -ENOMEM;
		rdev->rlc.sr_ptr = sr_cpu;
		rdev->rlc.save_restore_gpu_addr = sr_gpu;
		/* write the sr buffer */
		dst_ptr = rdev->rlc.sr_ptr;
		for (i = 0; i < rdev->rlc.reg_list_size; i++)
			dst_ptr[i] = cpu_to_le32(src_ptr[i]);
	}

	/* clear state block */
	rdev->rlc.clear_state_size = si_get_csb_size(rdev);
	dws = rdev->rlc.clear_state_size + (256 / 4);
	if (dws * 4 > room_bytes)
		return -ENOMEM;
	rdev->rlc.cs_ptr = cs_cpu;
	rdev->rlc.clear_state_gpu_addr = cs_gpu;
	/* set up the cs buffer */
	dst_ptr = rdev->rlc.cs_ptr;
	reg_list_mc_addr = rdev->rlc.clear_state_gpu_addr + 256;
	dst_ptr[0] = cpu_to_le32(upper_32_bits(reg_list_mc_addr));
	dst_ptr[1] = cpu_to_le32(lower_32_bits(reg_list_mc_addr));
	dst_ptr[2] = cpu_to_le32(rdev->rlc.clear_state_size);
	si_get_csb_buffer(rdev, &dst_ptr[(256/4)]);
	return 0;
}

/* radeon.chip: si_rlc_resume() is static in si.c; Linux calls it from
 * si_irq_init(), which radeon.chip does not have (no interrupt ring). */
int radeon_si_rlc_resume_lx(struct radeon_device *rdev)
{
	return si_rlc_resume(rdev);
}

/* Linux si.c, line 5651 (0.61: for the GPU reset, si_gpu_soft_reset) */
static void si_fini_cg(struct radeon_device *rdev)
{
	if (rdev->has_uvd) {
		si_update_cg(rdev, RADEON_CG_BLOCK_UVD, false);
	}
	si_update_cg(rdev, (RADEON_CG_BLOCK_GFX |
			    RADEON_CG_BLOCK_MC |
			    RADEON_CG_BLOCK_SDMA |
			    RADEON_CG_BLOCK_BIF |
			    RADEON_CG_BLOCK_HDP), false);
}

/* Linux si.c, line 5776 (0.61: for the GPU reset, si_gpu_soft_reset) */
static void si_fini_pg(struct radeon_device *rdev)
{
	if (rdev->pg_flags) {
		si_enable_dma_pg(rdev, false);
		si_enable_gfx_cgpg(rdev, false);
	}
}

/* radeon.chip 0.61: the start of Linux si_gpu_soft_reset() -- power and
 * clock gating off, RLC stopped -- before the engines are reset. */
void radeon_si_reset_prep_lx(struct radeon_device *rdev)
{
	/* disable PG/CG */
	si_fini_pg(rdev);
	si_fini_cg(rdev);

	/* stop the rlc */
	si_rlc_stop(rdev);
}
