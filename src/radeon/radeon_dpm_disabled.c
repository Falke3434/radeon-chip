/* No native CIK DPM in this release. Shared entry points must not touch the GPU. */
#include "radeon/radeon_dpm.h"

void radeon_dpm_si_forget(void) {}
BOOL radeon_dpm_si_shutdown(struct RadeonState *rs) { (void)rs; return TRUE; }

BOOL radeon_dpm_si_init(struct RadeonState *rs, void (*idle)(void *ctx), void *ctx)
{ return FALSE; }

BOOL radeon_dpm_si_active(void)
{ return FALSE; }

void radeon_dpm_si_display(struct RadeonState *rs, int crtc, const struct radeon_mode *m)
{  }

void radeon_dpm_si_late(struct RadeonState *rs)
{  }

BOOL radeon_dpm_si_rlc(struct RadeonState *rs, volatile uint32 *buf_cpu, uint64 buf_gpu,
		       uint32 buf_bytes, uint32 se, uint32 sh_per_se, uint32 cu_per_sh)
{ return FALSE; }

void radeon_dpm_si_reset_prep(struct RadeonState *rs)
{  }

BOOL radeon_dpm_si_force(struct RadeonState *rs, uint32 level)
{ return FALSE; }

void radeon_dpm_si_status(struct RadeonState *rs, struct radeon_dpm_status *st)
{ for (unsigned i=0; i<sizeof(*st); i++) ((uint8 *)st)[i]=0; }

uint32 radeon_dpm_si_current_level(struct RadeonState *rs)
{ return 0; }

uint32 radeon_dpm_si_current_sclk(struct RadeonState *rs)
{ return 0; }

uint32 radeon_dpm_si_current_mclk(struct RadeonState *rs)
{ return 0; }

int32 radeon_dpm_si_temp(struct RadeonState *rs)
{ return 0; }

int32 radeon_dpm_si_fan_percent(struct RadeonState *rs)
{ return -1; }
