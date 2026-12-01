
/* ======================================================================
 * ADAPTED from Linux r600_dpm.c, lines 154-198: r600_dpm_get_vblank_time()
 * and r600_dpm_get_vrefresh() walk the DRM CRTC list
 * (dev->mode_config.crtc_list).  radeon.chip has no DRM device; the same
 * CRTCs are in rdev->mode_info.crtcs[0 .. num_crtc-1] (Linux keeps them
 * there too, dce6_bandwidth_update() walks that array).  Only the loop
 * header differs; the body is Linux's.
 * ====================================================================== */
u32 r600_dpm_get_vblank_time(struct radeon_device *rdev)
{
	struct radeon_crtc *radeon_crtc;
	u32 vblank_in_pixels;
	u32 vblank_time_us = 0xffffffff; /* if the displays are off, vblank time is max */
	int i;

	if (rdev->num_crtc && rdev->mode_info.mode_config_initialized) {
		for (i = 0; i < rdev->num_crtc; i++) {
			radeon_crtc = rdev->mode_info.crtcs[i];
			if (radeon_crtc->base.enabled && radeon_crtc->enabled && radeon_crtc->hw_mode.clock) {
				vblank_in_pixels =
					radeon_crtc->hw_mode.crtc_htotal *
					(radeon_crtc->hw_mode.crtc_vblank_end -
					 radeon_crtc->hw_mode.crtc_vdisplay +
					 (radeon_crtc->v_border * 2));

				vblank_time_us = vblank_in_pixels * 1000 / radeon_crtc->hw_mode.clock;
				break;
			}
		}
	}

	return vblank_time_us;
}

u32 r600_dpm_get_vrefresh(struct radeon_device *rdev)
{
	struct radeon_crtc *radeon_crtc;
	u32 vrefresh = 0;
	int i;

	if (rdev->num_crtc && rdev->mode_info.mode_config_initialized) {
		for (i = 0; i < rdev->num_crtc; i++) {
			radeon_crtc = rdev->mode_info.crtcs[i];
			if (radeon_crtc->base.enabled && radeon_crtc->enabled && radeon_crtc->hw_mode.clock) {
				vrefresh = drm_mode_vrefresh(&radeon_crtc->hw_mode);
				break;
			}
		}
	}
	return vrefresh;
}
