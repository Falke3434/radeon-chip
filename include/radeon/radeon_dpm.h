/*
 * radeon_dpm.h -- dynamic power management for Southern Islands (0.60).
 *
 * The power management itself is Linux's (third_party/radeon/dpm/si_dpm.c,
 * si_smc.c and the functions in src/radeon/dpm/lx_*.c, all unchanged from
 * tree 4dce97c6c265).  src/radeon/radeon_si_dpm_glue.c sets up the Linux
 * device structure from radeon.chip's state and calls it in the order
 * Linux does (radeon_pm_init -> mode set -> radeon_pm_late_init ->
 * radeon_pm_compute_clocks).  This header is what radeon.chip sees of it:
 * no Linux types.
 */
#ifndef RADEON_DPM_H
#define RADEON_DPM_H

#include "radeon/radeon_hw.h"
#include "radeon/radeon_ni_mpll.h"

#define RADEON_DPM_MAX_LEVELS 8

/* state of DPM */
#define RADEON_DPM_OFF       0      /* not tried (not Southern Islands, no VBIOS) */
#define RADEON_DPM_ACTIVE    1      /* SMC running, clocks follow the load */
#define RADEON_DPM_FAILED    2      /* Linux si_dpm_init/enable failed: static clocks */

struct radeon_dpm_level {
    uint32 sclk_khz, mclk_khz;
    uint16 vddc_mv, vddci_mv;
    uint8  pcie_gen;                /* 0 = gen 1, 1 = gen 2, 2 = gen 3 */
};

struct radeon_dpm_status {
    uint32 state;                   /* RADEON_DPM_* */
    uint32 num_ps;                  /* power states in the VBIOS PowerPlay table */
    uint32 ps_class, ps_class2, ps_caps;    /* of the current state (ATOM_PPLIB_*) */
    uint32 n_levels;                /* levels of the current state */
    struct radeon_dpm_level level[RADEON_DPM_MAX_LEVELS];
    uint32 boot_sclk_khz, boot_mclk_khz;
    uint16 boot_vddc_mv, boot_vddci_mv;
    uint32 forced;                  /* 0 auto, 1 low, 2 high (Linux enum radeon_dpm_forced_level) */
    /* thermal controller and fan (Linux rdev->pm, rdev->pm.dpm.fan) */
    uint32 thermal_type;            /* Linux enum radeon_int_thermal_type (9 = SI) */
    int32  temp_min_mc, temp_max_mc;    /* alert range, millidegrees C */
    BOOL   no_fan;
    BOOL   ucode_fan;               /* the SMC regulates the fan from the VBIOS fan table */
    uint8  fan_pulses;              /* tachometer pulses per revolution, 0 = none */
    uint16 fan_t_min, fan_t_med, fan_t_high, fan_t_max;   /* 0.01 degrees C */
    uint16 fan_pwm_min, fan_pwm_med, fan_pwm_high;        /* 0.01 % */
    uint8  fan_t_hyst;              /* degrees C */
    uint16 fan_min_rpm, fan_max_rpm; /* VBIOS display limits, not measurements */
    uint32 ni_mpll_ref_khz, ni_mpll_count;
    struct radeon_ni_mpll_entry ni_mpll[RADEON_NI_MPLL_MAX];
};

/* Linux radeon_pm_init() for SI (radeon.dpm=1): FirmwareInfo, thermal
 * controller, si_dpm_init, si_dpm_setup_asic (MC microcode), si_dpm_enable
 * (SMC started in the boot state).  idle(ctx) is called where Linux waits
 * for the rings to drain.  TRUE: DPM runs.  THIS WRITES TO THE GPU. */
/* Reset path: old objects may only be used BEFORE restarting Exec. */
void   radeon_dpm_si_forget(void);
BOOL   radeon_dpm_si_shutdown(struct RadeonState *rs);
BOOL   radeon_dpm_si_init(struct RadeonState *rs, void (*idle)(void *ctx), void *ctx);
/* The display changed (mode set; m == NULL: CRTC off).  The first call
 * does Linux radeon_pm_late_init (thermal range, first switch to the
 * performance state); later calls do what Linux does after a mode set:
 * radeon_bandwidth_update (dce6 watermarks) and radeon_pm_compute_clocks.
 * The caller holds the engine lock.  THIS WRITES TO THE GPU. */
/* 0.60e: Linux si_rlc_resume (RLC microcode, clock/power gating), after
 * si_gpu_init and before the CP start; buf: VRAM room for the RLC's
 * save/restore and clear-state blocks.  THIS WRITES TO THE GPU. */
BOOL   radeon_dpm_si_rlc(struct RadeonState *rs, volatile uint32 *buf_cpu, uint64 buf_gpu,
                         uint32 buf_bytes, uint32 se, uint32 sh_per_se, uint32 cu_per_sh);
void   radeon_dpm_si_reset_prep(struct RadeonState *rs); /* 0.61: PG/CG off, RLC stop (GPU reset) */
void   radeon_dpm_si_late(struct RadeonState *rs);     /* end of modeset init, before any mode set */
void   radeon_dpm_si_display(struct RadeonState *rs, int crtc, const struct radeon_mode *m);
/* Linux sysfs power_dpm_force_performance_level: 0 auto, 1 low, 2 high */
BOOL   radeon_dpm_si_force(struct RadeonState *rs, uint32 level);
/* Tables and settings (no register access apart from the current level) */
void   radeon_dpm_si_status(struct RadeonState *rs, struct radeon_dpm_status *st);
/* Live values: index of the level the SMC runs (TARGET_AND_CURRENT_PROFILE_INDEX),
 * engine and memory clock of it (kHz), temperature (millidegrees), fan
 * duty (percent, -1 = not readable) */
uint32 radeon_dpm_si_current_level(struct RadeonState *rs);
uint32 radeon_dpm_si_current_sclk(struct RadeonState *rs);
uint32 radeon_dpm_si_current_mclk(struct RadeonState *rs);
int32  radeon_dpm_si_temp(struct RadeonState *rs);
int32  radeon_dpm_si_fan_percent(struct RadeonState *rs);
BOOL   radeon_dpm_si_active(void);

/* radeon_si_gfx.c: microcode by linux-firmware name ("pitcairn_smc") */
const uint8 *radeon_si_fw_blob(const char *name, uint32 *size);

#endif
