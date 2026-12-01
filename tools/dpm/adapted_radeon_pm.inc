
/* ======================================================================
 * ADAPTED from Linux radeon_pm.c (radeon_pm_init_dpm, line 1416;
 * radeon_pm_late_init, line 1586; radeon_pm_compute_clocks_dpm, line
 * 1765): the same steps in the same order.  What differs, and why:
 *  - no sysfs/hwmon/debugfs files and no thermal work item (no Linux
 *    device model; the thermal interrupt is not serviced either, see
 *    radeon_si_dpm_glue.c);
 *  - the active CRTCs come from rdev->mode_info.crtcs[] instead of the
 *    DRM CRTC list (as in r600_dpm_get_vblank_time above);
 *  - AC power: a desktop card, power_supply_is_system_supplied() > 0;
 *  - the three functions are not static: radeon_si_dpm_glue.c calls them
 *    where radeon_pm_init / radeon_pm_late_init / a mode set would.
 *  - Linux ignores the return value of radeon_dpm_init() and does not
 *    check boot_ps; si_dpm_enable() then dereferences the missing boot
 *    state.  Here a failed init or a table without a boot state ends at
 *    dpm_failed before any power-management register is touched, so
 *    radeon.chip keeps its clocks and the system still starts.
 * The failure path for BARTS..CAYMAN (default clocks back) is not taken
 * for Southern Islands in Linux either and is left out.
 * ====================================================================== */
int radeon_pm_init_dpm(struct radeon_device *rdev)
{
	int ret;

	/* default to balanced state */
	rdev->pm.dpm.state = POWER_STATE_TYPE_BALANCED;
	rdev->pm.dpm.user_state = POWER_STATE_TYPE_BALANCED;
	rdev->pm.dpm.forced_level = RADEON_DPM_FORCED_LEVEL_AUTO;
	rdev->pm.default_sclk = rdev->clock.default_sclk;
	rdev->pm.default_mclk = rdev->clock.default_mclk;
	rdev->pm.current_sclk = rdev->clock.default_sclk;
	rdev->pm.current_mclk = rdev->clock.default_mclk;
	rdev->pm.int_thermal_type = THERMAL_TYPE_NONE;

	radeon_atombios_get_power_modes(rdev);

	mutex_lock(&rdev->pm.mutex);
	ret = radeon_dpm_init(rdev);
	if (ret || !rdev->pm.dpm.boot_ps) {
		mutex_unlock(&rdev->pm.mutex);
		DRM_ERROR("radeon: dpm_init: error %d, %d power states, boot state %s\n",
			  ret, rdev->pm.dpm.num_ps, rdev->pm.dpm.boot_ps ? "found" : "missing");
		if (!ret)
			ret = -EINVAL;
		goto dpm_failed;
	}
	rdev->pm.dpm.current_ps = rdev->pm.dpm.requested_ps = rdev->pm.dpm.boot_ps;
	if (radeon_dpm == 1)
		radeon_dpm_print_power_states(rdev);
	radeon_dpm_setup_asic(rdev);
	ret = radeon_dpm_enable(rdev);
	mutex_unlock(&rdev->pm.mutex);
	if (ret)
		goto dpm_failed;
	rdev->pm.dpm_enabled = true;

	DRM_INFO("radeon: dpm initialized\n");

	return 0;

dpm_failed:
	rdev->pm.dpm_enabled = false;
	DRM_ERROR("radeon: dpm initialization failed\n");
	return ret;
}

void radeon_pm_compute_clocks_dpm(struct radeon_device *rdev)
{
	struct radeon_crtc *radeon_crtc;
	int i;

	if (!rdev->pm.dpm_enabled)
		return;

	mutex_lock(&rdev->pm.mutex);

	/* update active crtc counts */
	rdev->pm.dpm.new_active_crtcs = 0;
	rdev->pm.dpm.new_active_crtc_count = 0;
	rdev->pm.dpm.high_pixelclock_count = 0;
	if (rdev->num_crtc && rdev->mode_info.mode_config_initialized) {
		for (i = 0; i < rdev->num_crtc; i++) {
			radeon_crtc = rdev->mode_info.crtcs[i];
			if (radeon_crtc->base.enabled) {
				rdev->pm.dpm.new_active_crtcs |= (1 << radeon_crtc->crtc_id);
				rdev->pm.dpm.new_active_crtc_count++;
				/* Linux: connector->pixelclock_for_modeset > 297000 */
				if (radeon_crtc->base.mode.clock > 297000)
					rdev->pm.dpm.high_pixelclock_count++;
			}
		}
	}

	/* update battery/ac status */
	rdev->pm.dpm.ac_power = true;

	radeon_dpm_change_power_state_locked(rdev);

	mutex_unlock(&rdev->pm.mutex);
}

int radeon_pm_late_init_dpm(struct radeon_device *rdev)
{
	int ret = 0;

	if (rdev->pm.dpm_enabled) {
		mutex_lock(&rdev->pm.mutex);
		ret = radeon_dpm_late_enable(rdev);
		mutex_unlock(&rdev->pm.mutex);
		if (ret) {
			rdev->pm.dpm_enabled = false;
			DRM_ERROR("radeon_pm_late_init failed, disabling dpm\n");
		} else {
			/* set the dpm state for PX since there won't be
			 * a modeset to call this.
			 */
			radeon_pm_compute_clocks_dpm(rdev);
		}
	}
	return ret;
}

/* radeon.chip: the user can pick the power state type and a forced level
 * (Linux sysfs power_dpm_state / power_dpm_force_performance_level, the
 * store functions at radeon_pm.c lines 479 and 527 do the same) */
void radeon_pm_set_dpm_state(struct radeon_device *rdev, enum radeon_pm_state_type state)
{
	mutex_lock(&rdev->pm.mutex);
	rdev->pm.dpm.user_state = state;
	mutex_unlock(&rdev->pm.mutex);
	radeon_pm_compute_clocks_dpm(rdev);
}

int radeon_pm_force_level(struct radeon_device *rdev, enum radeon_dpm_forced_level level)
{
	int ret = -EINVAL;

	mutex_lock(&rdev->pm.mutex);
	if (rdev->pm.dpm.thermal_active) {
		ret = -EINVAL;
		goto fail;
	}
	ret = radeon_dpm_force_performance_level(rdev, level);
	if (ret)
		ret = -EINVAL;
fail:
	mutex_unlock(&rdev->pm.mutex);
	return ret;
}
