/* SPDX-License-Identifier: MIT */
/*
 * radeon_si_dpm_glue.c -- Linux SI dynamic power management in radeon.chip
 * (0.60).
 *
 * The power management is Linux's, unchanged (third_party/radeon/dpm/
 * si_dpm.c and si_smc.c, src/radeon/dpm/lx_*.c generated from the other
 * Linux files, tree 4dce97c6c265).  This file is what Linux's device
 * set-up does for it:
 *
 *  - struct radeon_device is filled from radeon.chip's state: PCI ids,
 *    family, RADEON_IS_PCIE (every Southern Islands board), the AtomBIOS
 *    context, FirmwareInfo (radeon_atom_get_clock_info), the CRTCs
 *    (num_crtc and crtc_offsets as Linux radeon_device.c / si.c), the
 *    MC and SMC microcode picked as Linux si_init_microcode() picks it
 *    (new-format files with header, so new_fw = 1, checked with
 *    radeon_ucode_validate), the asic hooks as Linux radeon_asic.c si_asic;
 *  - radeon_dpm_si_init() = Linux radeon_pm_init() for SI with
 *    radeon.dpm=1 (radeon_pm_init_dpm);
 *  - radeon_dpm_si_late() = the end of Linux radeon_modeset_init():
 *    mode_config_initialized, then radeon_pm_late_init (late enable and
 *    the first power state change, with no CRTC set yet).  Linux does this
 *    before the first mode set; the first state change is where
 *    eg_pi->requested_rps is filled, which the watermark code
 *    (dce6_program_watermarks -> ni_dpm_get_mclk) reads.  0.60/0.60b
 *    did it after the first watermark update -> NULL read at the first
 *    SetGC;
 *  - radeon_dpm_si_display() = what the Linux mode set does: the CRTC's
 *    mode into radeon_crtc (drm_mode_set_crtcinfo), radeon_bandwidth_update
 *    (atombios_crtc_mode_set) and radeon_pm_compute_clocks
 *    (atombios_crtc_dpms);
 *  - kernel services the DPM code calls: register access through
 *    radeon.chip's mapping, "wait for the rings to drain" = radeon.chip's
 *    engine sync (the caller holds the engine lock, as Linux holds
 *    ring_lock), drm_mode_vrefresh (copied from drm_modes.c).
 *
 * Differences from Linux, all because radeon.chip is not the Linux driver:
 *  - no interrupt ring: the thermal interrupt (Linux switches to the
 *    thermal state on it) is not serviced.  The SMC's own protection
 *    (si_enable_thermal_protection, DIG_THERM_DPM at the alert limit)
 *    runs as in Linux;
 *  - no RLC: Linux starts it (si_rlc_resume, clock gating) before DPM;
 *    radeon.chip has never run it, si_dpm.c does not use it;
 *  - no ACPI and no PCIe root port on the AmigaOne: the PCIe speed mask
 *    stays 0, as Linux has it without a root port; no PCIe gen switching;
 *  - one CRTC is used (the one radeon_kms.c drives).
 */
#include "radeon.h"
#include "radeon_asic.h"
#include "atom.h"
#include "r600_dpm.h"
#include "evergreen.h"
#include "ni_dpm.h"
#include "si_dpm.h"
#include "sid.h"
#include "radeon_ucode.h"
#include "radeon/radeon_dpm.h"
#include "rv770_dpm.h"
#include "rv770_smc.h"
#include "rv770.h"
#include "radeon/radeon_build_family.h"

/* Linux radeon_drv.c module parameters: radeon.dpm=1 (also prints the power
 * states into the log, as with radeon.dpm=1 in Linux), radeon.disp_priority=0 */
int radeon_dpm = 1;
int radeon_disp_priority = 0;

/* the adapted Linux functions in lx_radeon_pm.c / lx_radeon_atombios.c */
int  radeon_pm_init_dpm(struct radeon_device *rdev);
int  radeon_pm_late_init_dpm(struct radeon_device *rdev);
void radeon_pm_compute_clocks_dpm(struct radeon_device *rdev);
int  radeon_pm_force_level(struct radeon_device *rdev, enum radeon_dpm_forced_level level);
bool radeon_atom_get_clock_info_rdev(struct radeon_device *rdev);
int  radeon_ucode_validate(const struct firmware *fw);
int  radeon_si_rlc_init_lx(struct radeon_device *rdev, volatile u32 *sr_cpu, u64 sr_gpu,
			   volatile u32 *cs_cpu, u64 cs_gpu, u32 room_bytes);
int  radeon_si_rlc_resume_lx(struct radeon_device *rdev);
void radeon_si_reset_prep_lx(struct radeon_device *rdev);
bool r600_gui_idle(struct radeon_device *rdev);

static struct radeon_device g_rdev;
static struct radeon_asic   g_asic;
static struct radeon_crtc   g_crtc[RADEON_MAX_CRTCS];
static struct pci_dev       g_pdev;
static struct pci_bus       g_bus;
static struct firmware      g_mc_fw, g_smc_fw;
#if RAD_BUILD_SI
static struct firmware g_rlc_fw;
#endif
static void (*g_idle)(void *);
static void *g_idle_ctx;
static bool g_late_done;
static uint32 g_state = RADEON_DPM_OFF;

/* ---- kernel services ----------------------------------------------------- */
u32 radeon_dpm_rreg(struct radeon_device *rdev, u32 reg)
{
	return rad_rreg32(rdev->rs, reg);
}

void radeon_dpm_wreg(struct radeon_device *rdev, u32 reg, u32 v)
{
	rad_wreg32(rdev->rs, reg, v);
}

void radeon_dpm_bug(const char *file, int line)
{
	DRM_ERROR("BUG at %s:%d -- stopped\n", file, line);
	for (;;)
		radeon_msleep(1000);
}

void radeon_dpm_warn(const char *file, int line)
{
	DRM_ERROR("WARNING at %s:%d\n", file, line);
}

/* Linux radeon_fence_wait_empty: the ring is idle.  radeon.chip has one
 * 3D ring and one DMA ring; the caller's hook waits for both. */
int radeon_fence_wait_empty(struct radeon_device *rdev, int ring)
{
	(void)rdev; (void)ring;
	if (g_idle)
		g_idle(g_idle_ctx);
	return 0;
}

/* no PCIe root port on the AmigaOne (pci_is_root_bus is true, so si_dpm_init
 * does not call this) */
enum pci_bus_speed pcie_get_speed_cap(struct pci_dev *dev)
{
	(void)dev;
	return PCI_SPEED_UNKNOWN;
}

/* external thermal chips on I2C: not supported (SI boards use the internal one) */
struct radeon_i2c_bus_rec radeon_lookup_i2c_gpio(struct radeon_device *rdev, uint8_t id)
{
	struct radeon_i2c_bus_rec r;
	(void)rdev; (void)id;
	memset(&r, 0, sizeof(r));
	return r;
}

struct radeon_i2c_chan *radeon_i2c_lookup(struct radeon_device *rdev, struct radeon_i2c_bus_rec *b)
{
	(void)rdev; (void)b;
	return NULL;
}

/* Linux drivers/gpu/drm/drm_modes.c, line 1287, drm_mode_vrefresh() --
 * check_mul_overflow / DIV_ROUND_CLOSEST_ULL / mul_u32_u32 written out */
int drm_mode_vrefresh(const struct drm_display_mode *mode)
{
	unsigned int num = 1, den = 1;
	u64 n;

	if (mode->htotal == 0 || mode->vtotal == 0)
		return 0;

	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		num *= 2;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		den *= 2;
	if (mode->vscan > 1)
		den *= mode->vscan;

	if (__builtin_mul_overflow(mode->clock, num, &num))
		return 0;

	if (__builtin_mul_overflow(mode->htotal * mode->vtotal, den, &den))
		return 0;

	n = (u64)num * 1000;
	return (int)((n + den / 2) / den);
}

/* ---- device set-up -------------------------------------------------------- */
/* Linux si.c crtc_offsets[] (evergreen_reg.h) */
static const u32 si_crtc_offsets[RADEON_MAX_CRTCS] = {
	EVERGREEN_CRTC0_REGISTER_OFFSET,
	EVERGREEN_CRTC1_REGISTER_OFFSET,
	EVERGREEN_CRTC2_REGISTER_OFFSET,
	EVERGREEN_CRTC3_REGISTER_OFFSET,
	EVERGREEN_CRTC4_REGISTER_OFFSET,
	EVERGREEN_CRTC5_REGISTER_OFFSET
};

static void si_dpm_idle_none(void *ctx) { (void)ctx; }

/* Linux si_init_microcode(): the MC and SMC files for this board */
#if RAD_BUILD_SI
static bool si_pick_microcode(struct radeon_device *rdev)
{
	const char *chip;
	bool new_smc = false, si58_fw = false, banks2_fw = false;
	char name[24];
	uint32 size;
	const u8 *d;
	int i, j;

	switch (rdev->family) {
	case CHIP_TAHITI:
		chip = "tahiti";
		break;
	case CHIP_PITCAIRN:
		chip = "pitcairn";
		if ((rdev->pdev->revision == 0x81) &&
		    ((rdev->pdev->device == 0x6810) ||
		     (rdev->pdev->device == 0x6811)))
			new_smc = true;
		break;
	case CHIP_VERDE:
		chip = "verde";
		if (((rdev->pdev->device == 0x6820) &&
		     ((rdev->pdev->revision == 0x81) ||
		      (rdev->pdev->revision == 0x83))) ||
		    ((rdev->pdev->device == 0x6821) &&
		     ((rdev->pdev->revision == 0x83) ||
		      (rdev->pdev->revision == 0x87))) ||
		    ((rdev->pdev->revision == 0x87) &&
		     ((rdev->pdev->device == 0x6823) ||
		      (rdev->pdev->device == 0x682b))))
			new_smc = true;
		break;
	case CHIP_OLAND:
		chip = "oland";
		if (((rdev->pdev->revision == 0x81) &&
		     ((rdev->pdev->device == 0x6600) ||
		      (rdev->pdev->device == 0x6604) ||
		      (rdev->pdev->device == 0x6605) ||
		      (rdev->pdev->device == 0x6610))) ||
		    ((rdev->pdev->revision == 0x83) &&
		     (rdev->pdev->device == 0x6610)))
			new_smc = true;
		break;
	case CHIP_HAINAN:
		chip = "hainan";
		if (((rdev->pdev->revision == 0x81) &&
		     (rdev->pdev->device == 0x6660)) ||
		    ((rdev->pdev->revision == 0x83) &&
		     ((rdev->pdev->device == 0x6660) ||
		      (rdev->pdev->device == 0x6663) ||
		      (rdev->pdev->device == 0x6665) ||
		      (rdev->pdev->device == 0x6667))))
			new_smc = true;
		else if ((rdev->pdev->revision == 0xc3) &&
			 (rdev->pdev->device == 0x6665))
			banks2_fw = true;
		break;
	default:
		return false;
	}

	/* this memory configuration requires special firmware */
	if (((RREG32(MC_SEQ_MISC0) & 0xff000000) >> 24) == 0x58)
		si58_fw = true;

	/* "<chip>_mc" or "si58_mc" */
	for (i = 0; chip[i]; i++) name[i] = chip[i];
	name[i] = 0;
	if (si58_fw) {
		name[0] = 's'; name[1] = 'i'; name[2] = '5'; name[3] = '8'; i = 4;
	}
	name[i++] = '_'; name[i++] = 'm'; name[i++] = 'c'; name[i] = 0;
	d = radeon_si_fw_blob(name, &size);
	if (!d) {
		DRM_ERROR("si_mc: no firmware \"%s\"\n", name);
		return false;
	}
	g_mc_fw.data = d;
	g_mc_fw.size = size;
	if (radeon_ucode_validate(&g_mc_fw)) {
		DRM_ERROR("si_mc: validation failed for firmware \"%s\"\n", name);
		return false;
	}

	/* "<chip>_smc", "<chip>_k_smc" or "banks_k_2_smc" */
	if (banks2_fw) {
		const char *b = "banks_k_2_smc";
		for (j = 0; b[j]; j++) name[j] = b[j];
		name[j] = 0;
	} else {
		for (i = 0; chip[i]; i++) name[i] = chip[i];
		if (new_smc) { name[i++] = '_'; name[i++] = 'k'; }
		name[i++] = '_'; name[i++] = 's'; name[i++] = 'm'; name[i++] = 'c'; name[i] = 0;
	}
	d = radeon_si_fw_blob(name, &size);
	if (!d) {
		DRM_ERROR("smc: error loading firmware \"%s\"\n", name);
		return false;
	}
	g_smc_fw.data = d;
	g_smc_fw.size = size;
	if (radeon_ucode_validate(&g_smc_fw)) {
		DRM_ERROR("si_cp: validation failed for firmware \"%s\"\n", name);
		return false;
	}
	rdev->mc_fw = &g_mc_fw;
	rdev->smc_fw = &g_smc_fw;
	rdev->new_fw = 1;
	DRM_INFO("microcode %s_mc%s, %s (%lu bytes)\n", si58_fw ? "si58" : chip,
		 si58_fw ? " (memory type 0x58)" : "", name, (unsigned long)size);
	return true;
}

#endif
/* Linux radeon_asic.c radeon_asic_init() for SI: clock/power gating flags
 * (line 2487 ff., unchanged values), PCIE index mask
 * (radeon_register_accessor_init: 0x7ff from RV515 on).  has_uvd: Linux
 * sets it, and clears it again when UVD cannot be started (si_uvd_init);
 * radeon.chip does not start UVD, so it is false as in that case. */
static void si_asic_flags(struct radeon_device *rdev)
{
	switch (rdev->family) {
	case CHIP_TAHITI:
		rdev->cg_flags = RADEON_CG_SUPPORT_GFX_MGCG | RADEON_CG_SUPPORT_GFX_MGLS |
			RADEON_CG_SUPPORT_GFX_CGLS | RADEON_CG_SUPPORT_GFX_CGTS |
			RADEON_CG_SUPPORT_GFX_CP_LS | RADEON_CG_SUPPORT_MC_MGCG |
			RADEON_CG_SUPPORT_SDMA_MGCG | RADEON_CG_SUPPORT_BIF_LS |
			RADEON_CG_SUPPORT_VCE_MGCG | RADEON_CG_SUPPORT_UVD_MGCG |
			RADEON_CG_SUPPORT_HDP_LS | RADEON_CG_SUPPORT_HDP_MGCG;
		rdev->pg_flags = 0;
		break;
	case CHIP_PITCAIRN:
		rdev->cg_flags = RADEON_CG_SUPPORT_GFX_MGCG | RADEON_CG_SUPPORT_GFX_MGLS |
			RADEON_CG_SUPPORT_GFX_CGLS | RADEON_CG_SUPPORT_GFX_CGTS |
			RADEON_CG_SUPPORT_GFX_CP_LS | RADEON_CG_SUPPORT_GFX_RLC_LS |
			RADEON_CG_SUPPORT_MC_LS | RADEON_CG_SUPPORT_MC_MGCG |
			RADEON_CG_SUPPORT_SDMA_MGCG | RADEON_CG_SUPPORT_BIF_LS |
			RADEON_CG_SUPPORT_VCE_MGCG | RADEON_CG_SUPPORT_UVD_MGCG |
			RADEON_CG_SUPPORT_HDP_LS | RADEON_CG_SUPPORT_HDP_MGCG;
		rdev->pg_flags = 0;
		break;
	case CHIP_VERDE:
		rdev->cg_flags = RADEON_CG_SUPPORT_GFX_MGCG | RADEON_CG_SUPPORT_GFX_MGLS |
			RADEON_CG_SUPPORT_GFX_CGLS | RADEON_CG_SUPPORT_GFX_CGTS |
			RADEON_CG_SUPPORT_GFX_CP_LS | RADEON_CG_SUPPORT_GFX_RLC_LS |
			RADEON_CG_SUPPORT_MC_LS | RADEON_CG_SUPPORT_MC_MGCG |
			RADEON_CG_SUPPORT_SDMA_MGCG | RADEON_CG_SUPPORT_BIF_LS |
			RADEON_CG_SUPPORT_VCE_MGCG | RADEON_CG_SUPPORT_UVD_MGCG |
			RADEON_CG_SUPPORT_HDP_LS | RADEON_CG_SUPPORT_HDP_MGCG;
		rdev->pg_flags = RADEON_PG_SUPPORT_SDMA;
		break;
	case CHIP_OLAND:
		rdev->cg_flags = RADEON_CG_SUPPORT_GFX_MGCG | RADEON_CG_SUPPORT_GFX_MGLS |
			RADEON_CG_SUPPORT_GFX_CGLS | RADEON_CG_SUPPORT_GFX_CGTS |
			RADEON_CG_SUPPORT_GFX_CP_LS | RADEON_CG_SUPPORT_GFX_RLC_LS |
			RADEON_CG_SUPPORT_MC_LS | RADEON_CG_SUPPORT_MC_MGCG |
			RADEON_CG_SUPPORT_SDMA_MGCG | RADEON_CG_SUPPORT_BIF_LS |
			RADEON_CG_SUPPORT_UVD_MGCG |
			RADEON_CG_SUPPORT_HDP_LS | RADEON_CG_SUPPORT_HDP_MGCG;
		rdev->pg_flags = 0;
		break;
	default:	/* CHIP_HAINAN */
		rdev->cg_flags = RADEON_CG_SUPPORT_GFX_MGCG | RADEON_CG_SUPPORT_GFX_MGLS |
			RADEON_CG_SUPPORT_GFX_CGLS | RADEON_CG_SUPPORT_GFX_CGTS |
			RADEON_CG_SUPPORT_GFX_CP_LS | RADEON_CG_SUPPORT_GFX_RLC_LS |
			RADEON_CG_SUPPORT_MC_LS | RADEON_CG_SUPPORT_MC_MGCG |
			RADEON_CG_SUPPORT_SDMA_MGCG | RADEON_CG_SUPPORT_BIF_LS |
			RADEON_CG_SUPPORT_HDP_LS | RADEON_CG_SUPPORT_HDP_MGCG;
		rdev->pg_flags = 0;
		break;
	}
	rdev->pcie_reg_mask = 0x7ff;
	rdev->has_uvd = false;
}

/* Native NI hooks, as selected by Linux cayman_asic. DCE5 watermarks are
 * the Evergreen path, never the SI/DCE6 path. */
int ni_dpm_init(struct radeon_device *);
void ni_dpm_setup_asic(struct radeon_device *);
int ni_dpm_enable(struct radeon_device *);
void ni_dpm_disable(struct radeon_device *);
int ni_dpm_pre_set_power_state(struct radeon_device *);
int ni_dpm_set_power_state(struct radeon_device *);
void ni_dpm_post_set_power_state(struct radeon_device *);
void ni_dpm_fini(struct radeon_device *);
int ni_dpm_force_performance_level(struct radeon_device *, enum radeon_dpm_forced_level);
u32 ni_dpm_get_current_sclk(struct radeon_device *);
u32 ni_dpm_get_current_mclk(struct radeon_device *);
int rv770_dpm_late_enable(struct radeon_device *);
void evergreen_bandwidth_update(struct radeon_device *);
void cypress_dpm_display_configuration_changed(struct radeon_device *);

#if RAD_BUILD_NI
static u32 ni_xclk(struct radeon_device *rdev)
{
    u32 tmp = RREG32(0x660); /* rv770_get_xclk: CG_CLKPIN_CNTL */
    if (tmp & (1u<<8)) return 1000;
    return rdev->clock.spll.reference_freq / ((tmp & (1u<<9)) ? 4 : 1);
}
static int ni_temperature(struct radeon_device *rdev)
{
    u32 t=(RREG32(0x740)>>16)&0x7ffu; /* evergreend.h: CG_MULT_THERMAL_STATUS */
    if (t&0x400) return -128000;
    if (t&0x200) return 127500;
    if (t&0x100) return ((int)t-512)*500;
    return (int)t*500;
}
static int ni_uvd_unavailable(struct radeon_device *rdev,u32 v,u32 d)
{ (void)rdev; (void)v; (void)d; return -EINVAL; }
static bool ni_voltage_in_table(const struct atom_voltage_table *t,u16 mv)
{
    if (mv<500 || mv>1500 || !t->count || t->count>MAX_VOLTAGE_ENTRIES) return false;
    for (u32 j=0;j<t->count;j++) if(t->entries[j].value==mv) return true;
    return false;
}
/* Check the length and terminator before the legacy Linux VRAM_Info 2.1
 * parser walks a variable-sized MC register table. No register writes. */
static u32 ni_read_le(const u8 *b,unsigned n)
{ u32 v=0; for(unsigned i=0;i<n;i++) v|=(u32)b[i]<<(8*i); return v; }
static bool ni_mc_table_bounds(struct radeon_device *rdev,u32 max_mclk)
{
    u16 sz,off; u8 fr,cr;
    u32 at,idx,step,n,words=0,pos,ranges=0,last=0,mod=rv770_get_memory_module_index(rdev);
    const u8 *b;
    if (!atom_parse_data_header(rdev->mode_info.atom_context,GetIndexIntoMasterTable(DATA, VRAM_Info),&sz,&fr,&cr,&off) ||
        fr!=2 || cr!=1 || sz<20 || (u32)off+sz>rdev->rs->rom_size) return false;
    b=(const u8*)rdev->mode_info.atom_context->bios+off;
    if(mod>=b[16]) return false;
    at=ni_read_le(b+6,2);
    if(at<20 || at+4>sz) return false;
    idx=ni_read_le(b+at,2); step=ni_read_le(b+at+2,2);
    if(idx<6 || idx%3 || idx/3-1>VBIOS_MC_REGISTER_ARRAY_SIZE ||
       at+4+idx>sz || step<4 || (step&3)) return false;
    n=idx/3-1;
    for(u32 i=0;i<n;i++) {
        u8 flags=b[at+4+3*i+2];
        if(flags&0x80) break; /* ACCESS_PLACEHOLDER */
        if((flags&15)==4) words++;
        else if((flags&15)!=0 || !i) return false;
    }
    if(!words || 4+4*words>step) return false;
    for(pos=at+4+idx;pos+4<=sz;) {
        u32 v=ni_read_le(b+pos,4), m=v&0xffffffu;
        if(!v) return ranges && last>=max_mclk;
        if(pos+step>sz) return false;
        if((v>>24)==mod) {
            if(++ranges>VBIOS_MAX_AC_TIMING_ENTRIES || !m || m<=last) return false;
            last=m;
        }
        pos+=step;
    }
    return false;
}
static int ni_prepare(struct radeon_device *rdev)
{
    struct rv7xx_power_info *pi;
    struct evergreen_power_info *eg;
    u32 max_mclk=0;
    int ret=ni_dpm_init(rdev);
    if(ret) return ret;
    pi=rv770_get_pi(rdev); eg=evergreen_get_pi(rdev);
    if(!rdev->pm.dpm.boot_ps || !pi->thermal_protection || !pi->voltage_control || !eg->vddci_control) {
        DRM_ERROR("NI: boot/thermal/GPIO voltage prerequisites missing\n"); return -EINVAL;
    }
    ret=cypress_construct_voltage_tables(rdev);
    if(ret) return ret;
    for(int i=0;i<rdev->pm.dpm.num_ps;i++) {
        struct ni_ps *s=ni_get_ps(&rdev->pm.dpm.ps[i]);
        if(!s || !s->performance_level_count || s->performance_level_count>16) return -EINVAL;
        for(int j=0;j<s->performance_level_count;j++) {
            const struct rv7xx_pl *l=&s->performance_levels[j];
            if(!l->sclk || l->sclk>150000 || !l->mclk || l->mclk>200000 ||
               !ni_voltage_in_table(&eg->vddc_voltage_table,l->vddc) ||
               !ni_voltage_in_table(&eg->vddci_voltage_table,l->vddci)) {
                DRM_ERROR("NI: state %d level %d voltage/clock not covered by BIOS tables\n",i,j); return -EINVAL;
            }
            if(l->mclk>max_mclk) max_mclk=l->mclk;
        }
    }
    if(!ni_mc_table_bounds(rdev,max_mclk)) { DRM_ERROR("NI: memory timing table incomplete\n"); return -EINVAL; }
    /* AmigaOne has no Linux root-port policy or NI RLC initialization yet. */
    pi->dynamic_pcie_gen2=false; pi->gfx_clock_gating=false; pi->mg_clock_gating=false;
    eg->ls_clock_gating=false;
    DRM_INFO("NI: parsed voltage levels and MC timing coverage validated\n");
    return 0;
}
static bool ni_setup_ok;
static void ni_setup_checked(struct radeon_device *rdev)
{
    ni_setup_ok=false;
    /* Once hardware is modified, do not silently fall back to ATOM clocks
     * on an incomplete SMC start. */
    rdev->rs->clk.flags|=RADEON_CLK_NI_DPM_UNSAFE;
    if(radeon_cayman_mc_load(rdev->rs)<0) return;
    ni_dpm_setup_asic(rdev);
    ni_setup_ok=(RREG32(0x28c8)&1u)!=0;
}
static int ni_enable_checked(struct radeon_device *rdev)
{
    int ret;
    if(!ni_setup_ok) return -EINVAL;
    ret=ni_dpm_enable(rdev);
    if(ret || !(RREG32(0x63c)&1u) || !rv770_is_smc_running(rdev) ||
       radeon_cayman_thermal_enable(rdev->rs)!=0) {
        DRM_ERROR("NI: hardware start failed; state not assumed safe for ATOM fallback\n");
        return ret?ret:-EINVAL;
    }
    rdev->rs->clk.flags &= ~RADEON_CLK_NI_DPM_UNSAFE;
    return 0;
}

#endif
BOOL radeon_dpm_si_init(struct RadeonState *rs, void (*idle)(void *ctx), void *ctx)
{
	struct radeon_device *rdev = &g_rdev;
	int i, ret;

	g_state = RADEON_DPM_OFF;
	if (!rs->atom || rs->shared || (rs->chip != CHIP_CAYMAN && (rs->chip < CHIP_TAHITI || rs->chip > CHIP_HAINAN)))
		return FALSE;
	if (rs->chip == CHIP_CAYMAN && !radeon_atom_cayman_dpm_preflight(rs)) return FALSE;

	memset(rdev, 0, sizeof(*rdev));
	memset(&g_asic, 0, sizeof(g_asic));
	memset(g_crtc, 0, sizeof(g_crtc));
	g_idle = idle ? idle : si_dpm_idle_none;
	g_idle_ctx = ctx;
	g_late_done = false;

	rdev->rs = rs;
	rdev->family = rs->chip;
	rdev->flags = RADEON_IS_PCIE | rs->chip;	/* radeon_drv.c pciidlist: SI is PCIE */
	rdev->usec_timeout = 100000;			/* RADEON_MAX_USEC_TIMEOUT */
	si_asic_flags(rdev);
	rdev->ring[0].ready = true;			/* the 3D ring (waited for in radeon_fence_wait_empty) */

	g_bus.parent = NULL;
	g_bus.self = NULL;
	g_pdev.bus = &g_bus;
	g_pdev.vendor = rs->vendor;
	g_pdev.device = rs->device;
	g_pdev.revision = rs->revision;
	g_pdev.subsystem_vendor = rs->pci ? rs->pci->ReadConfigWord(0x2c) : 0;
	g_pdev.subsystem_device = rs->pci ? rs->pci->ReadConfigWord(0x2e) : 0;
	rdev->pdev = &g_pdev;

	/* Linux radeon_asic.c si_asic: the hooks the DPM code calls */
	g_asic.gui_idle = &r600_gui_idle;
	g_asic.pm.get_pcie_lanes = &r600_get_pcie_lanes;
	g_asic.pm.set_pcie_lanes = &r600_set_pcie_lanes;
	g_asic.dpm.get_sclk = &ni_dpm_get_sclk;
	g_asic.dpm.get_mclk = &ni_dpm_get_mclk;
	g_asic.dpm.print_power_state = &ni_dpm_print_power_state;
	g_asic.dpm.vblank_too_short = &ni_dpm_vblank_too_short;
#if RAD_BUILD_SI
	g_asic.get_xclk = &si_get_xclk;
	g_asic.display.bandwidth_update = &dce6_bandwidth_update;
	g_asic.pm.set_uvd_clocks = &si_set_uvd_clocks;
	g_asic.pm.set_vce_clocks = &si_set_vce_clocks;
	g_asic.pm.get_temperature = &si_get_temp;
	g_asic.dpm.init = &si_dpm_init;
	g_asic.dpm.setup_asic = &si_dpm_setup_asic;
	g_asic.dpm.enable = &si_dpm_enable;
	g_asic.dpm.late_enable = &si_dpm_late_enable;
	g_asic.dpm.disable = &si_dpm_disable;
	g_asic.dpm.pre_set_power_state = &si_dpm_pre_set_power_state;
	g_asic.dpm.set_power_state = &si_dpm_set_power_state;
	g_asic.dpm.post_set_power_state = &si_dpm_post_set_power_state;
	g_asic.dpm.display_configuration_changed = &si_dpm_display_configuration_changed;
	g_asic.dpm.fini = &si_dpm_fini;
	g_asic.dpm.debugfs_print_current_performance_level = &si_dpm_debugfs_print_current_performance_level;
	g_asic.dpm.force_performance_level = &si_dpm_force_performance_level;
	g_asic.dpm.fan_ctrl_set_mode = &si_fan_ctrl_set_mode;
	g_asic.dpm.fan_ctrl_get_mode = &si_fan_ctrl_get_mode;
	g_asic.dpm.get_fan_speed_percent = &si_fan_ctrl_get_fan_speed_percent;
	g_asic.dpm.set_fan_speed_percent = &si_fan_ctrl_set_fan_speed_percent;
	g_asic.dpm.get_current_sclk = &si_dpm_get_current_sclk;
	g_asic.dpm.get_current_mclk = &si_dpm_get_current_mclk;
#endif
#if RAD_BUILD_NI
	if (rs->chip == CHIP_CAYMAN) {
        rdev->cg_flags=0; rdev->pg_flags=0; rdev->pcie_reg_mask=0x7ff;
        g_asic.get_xclk=ni_xclk;
        g_asic.display.bandwidth_update=evergreen_bandwidth_update;
        g_asic.pm.set_uvd_clocks=ni_uvd_unavailable;
        g_asic.pm.set_vce_clocks=ni_uvd_unavailable;
        g_asic.pm.get_temperature=ni_temperature;
        g_asic.dpm.init=ni_prepare;
        g_asic.dpm.setup_asic=ni_setup_checked;
        g_asic.dpm.enable=ni_enable_checked;
        g_asic.dpm.late_enable=rv770_dpm_late_enable;
        g_asic.dpm.disable=ni_dpm_disable;
        g_asic.dpm.pre_set_power_state=ni_dpm_pre_set_power_state;
        g_asic.dpm.set_power_state=ni_dpm_set_power_state;
        g_asic.dpm.post_set_power_state=ni_dpm_post_set_power_state;
        g_asic.dpm.display_configuration_changed=cypress_dpm_display_configuration_changed;
        g_asic.dpm.fini=ni_dpm_fini;
        g_asic.dpm.debugfs_print_current_performance_level=ni_dpm_debugfs_print_current_performance_level;
        g_asic.dpm.force_performance_level=ni_dpm_force_performance_level;
        g_asic.dpm.get_current_sclk=ni_dpm_get_current_sclk;
        g_asic.dpm.get_current_mclk=ni_dpm_get_current_mclk;
        g_asic.dpm.fan_ctrl_set_mode=NULL; g_asic.dpm.fan_ctrl_get_mode=NULL;
        g_asic.dpm.get_fan_speed_percent=NULL; g_asic.dpm.set_fan_speed_percent=NULL;
    }
#endif
    rdev->asic = &g_asic;

	/* Linux radeon_device.c / si.c: number of CRTCs and their registers */
	if (rdev->family == CHIP_OLAND)
		rdev->num_crtc = 2;
	else if (rdev->family == CHIP_HAINAN)
		rdev->num_crtc = 0;
	else
		rdev->num_crtc = 6;
	for (i = 0; i < RADEON_MAX_CRTCS; i++) {
		g_crtc[i].crtc_id = i;
		g_crtc[i].crtc_offset = si_crtc_offsets[i];
		g_crtc[i].rmx_type = RMX_OFF;
		g_crtc[i].vsc.full = dfixed_const(1);
		g_crtc[i].hsc.full = dfixed_const(1);
		rdev->mode_info.crtcs[i] = &g_crtc[i];
	}
	rdev->mode_info.atom_context = rs->atom;
	rdev->mode_info.mode_config_initialized = false;	/* until the first mode set */

	if (!radeon_atom_get_clock_info_rdev(rdev)) {
		DRM_ERROR("no FirmwareInfo table\n");
		g_state = RADEON_DPM_FAILED;
		return FALSE;
	}
#if RAD_BUILD_NI
	if (rs->chip == CHIP_CAYMAN) {
        uint32 mc_bytes=0, smc_bytes=0;
        g_mc_fw.data=radeon_si_fw_blob("CAYMAN_mc",&mc_bytes);
        g_smc_fw.data=radeon_si_fw_blob("CAYMAN_smc",&smc_bytes);
        g_mc_fw.size=mc_bytes; g_smc_fw.size=smc_bytes;
        if (!g_mc_fw.data || mc_bytes!=24148 || !radeon_cayman_smc_validate(g_smc_fw.data,smc_bytes) ||
            !radeon_atom_cayman_boot_clocks_match(rs,rdev->clock.default_sclk*10,
                rdev->clock.default_mclk*10,rdev->clock.spll.reference_freq*10)) {
            DRM_ERROR("NI: firmware or boot clocks not verified\n");
            g_state=RADEON_DPM_FAILED; return FALSE;
        }
        rdev->mc_fw=&g_mc_fw; rdev->smc_fw=&g_smc_fw; rdev->new_fw=0;
    } else
#endif
#if RAD_BUILD_SI
    if (!si_pick_microcode(rdev)) {
		g_state = RADEON_DPM_FAILED;
		return FALSE;
	}
#else
    { g_state=RADEON_DPM_FAILED; return FALSE; }
#endif
	DRM_INFO("FirmwareInfo: boot e %lu MHz, m %lu MHz, reference %lu kHz, display clock %lu MHz\n",
		 (unsigned long)rdev->clock.default_sclk / 100, (unsigned long)rdev->clock.default_mclk / 100,
		 (unsigned long)rdev->clock.spll.reference_freq * 10,
		 (unsigned long)rdev->clock.current_dispclk / 100);

	/* the thermal alert Linux enables in si_dpm_late_enable reaches the CPU
	 * only through the interrupt ring; 0.61: radeon.chip turns the ring on
	 * later (rchip_irq.c) for the VBlank source only */
	DRM_INFO("interrupt ring: IH_RB_CNTL 0x%08lx, IH_CNTL 0x%08lx (state on entry; VBlank IH setup is attempted later for Cayman and SI)\n",
		 (unsigned long)RREG32(IH_RB_CNTL), (unsigned long)RREG32(IH_CNTL));

	rdev->pm.pm_method = PM_METHOD_DPM;
	ret = radeon_pm_init_dpm(rdev);
	if (ret || !rdev->pm.dpm_enabled) {
		g_state = RADEON_DPM_FAILED;
		return FALSE;
	}
	g_state = RADEON_DPM_ACTIVE;
	return TRUE;
}

void radeon_dpm_si_forget(void)
{
    g_state = RADEON_DPM_OFF;
    g_late_done = false;
    g_idle = NULL;
    g_idle_ctx = NULL;
    memset(&g_rdev, 0, sizeof(g_rdev));
    memset(&g_asic, 0, sizeof(g_asic));
    memset(g_crtc, 0, sizeof(g_crtc));
}

BOOL radeon_dpm_si_shutdown(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_rdev;
    uint32 reg, pm;
    if (!rs || rs->shared) return FALSE;
    if (rs->chip == CHIP_CAYMAN) reg = 0x63c;
    else if (rs->chip >= CHIP_TAHITI && rs->chip <= CHIP_HAINAN) reg = 0x780;
    else return TRUE;
    pm = rad_rreg32(rs, reg);
    if (pm == 0xffffffffu) return FALSE;
    if (!(pm & 1u)) return TRUE;
    if (g_state != RADEON_DPM_ACTIVE || rdev->rs != rs ||
        !rdev->pm.dpm_enabled || !rdev->pm.dpm.boot_ps || !g_asic.dpm.disable)
        return FALSE;
    /* Linux disable uses the CURRENT power-state tables, not pointers from
     * the previous OS. This callback runs before Exec discards those tables.
     * Its waits are the port's bounded time-base waits (no DOS/timer I/O). */
    g_asic.dpm.disable(rdev);
    pm = rad_rreg32(rs, reg);
    if (pm == 0xffffffffu || (pm & 1u)) return FALSE;
    rdev->pm.dpm_enabled = false;
    g_state = RADEON_DPM_OFF;
    /* NI disable clears thermal protection; restore the known sensor guard. */
    if (rs->chip == CHIP_CAYMAN && radeon_cayman_thermal_enable(rs) != 0)
        return FALSE;
    return TRUE;
}

BOOL radeon_dpm_si_active(void)
{
	return g_state == RADEON_DPM_ACTIVE && g_rdev.pm.dpm_enabled;
}

/* drm_mode_set_crtcinfo(mode, 0) for a progressive mode */
static void set_mode(struct drm_display_mode *d, const struct radeon_mode *m)
{
	memset(d, 0, sizeof(*d));
	d->clock = (int)m->clock;
	d->hdisplay = m->hdisplay;
	d->hsync_start = m->hsync_start;
	d->hsync_end = m->hsync_end;
	d->htotal = m->htotal;
	d->vdisplay = m->vdisplay;
	d->vsync_start = m->vsync_start;
	d->vsync_end = m->vsync_end;
	d->vtotal = m->vtotal;
	d->crtc_clock = d->clock;
	d->crtc_hdisplay = d->hdisplay;
	d->crtc_hsync_start = d->hsync_start;
	d->crtc_hsync_end = d->hsync_end;
	d->crtc_htotal = d->htotal;
	d->crtc_vdisplay = d->vdisplay;
	d->crtc_vsync_start = d->vsync_start;
	d->crtc_vsync_end = d->vsync_end;
	d->crtc_vtotal = d->vtotal;
	d->crtc_hblank_start = min(d->crtc_hsync_start, d->crtc_hdisplay);
	d->crtc_hblank_end = max(d->crtc_hsync_end, d->crtc_htotal);
	d->crtc_vblank_start = min(d->crtc_vsync_start, d->crtc_vdisplay);
	d->crtc_vblank_end = max(d->crtc_vsync_end, d->crtc_vtotal);
}

void radeon_dpm_si_display(struct RadeonState *rs, int crtc, const struct radeon_mode *m)
{
	struct radeon_device *rdev = &g_rdev;
	int i;

	if (!g_late_done && rs->chip != CHIP_CAYMAN)		/* SI: modeset init comes before any mode set */
		radeon_dpm_si_late(rs);
	if (!radeon_dpm_si_active())
		return;
	for (i = 0; i < RADEON_MAX_CRTCS; i++) {
		bool on = (i == crtc) && m && i < rdev->num_crtc;
		g_crtc[i].base.enabled = on;
		g_crtc[i].enabled = on;
		if (on) {
			set_mode(&g_crtc[i].base.mode, m);
			g_crtc[i].hw_mode = g_crtc[i].base.mode;
		} else {
			memset(&g_crtc[i].base.mode, 0, sizeof(g_crtc[i].base.mode));
			memset(&g_crtc[i].hw_mode, 0, sizeof(g_crtc[i].hw_mode));
		}
	}
    if (!g_late_done) { /* NI: first transition must see the real scanout */
        radeon_dpm_si_late(rs);
        return;
    }
	radeon_bandwidth_update(rdev);
	radeon_pm_compute_clocks_dpm(rdev);
}

void radeon_dpm_si_late(struct RadeonState *rs)
{
	struct radeon_device *rdev = &g_rdev;

	(void)rs;
	if (!radeon_dpm_si_active() || g_late_done)
		return;
	g_late_done = true;
	rdev->mode_info.mode_config_initialized = true;
	if (radeon_pm_late_init_dpm(rdev))
		g_state = RADEON_DPM_FAILED;
}

/* 0.60e: Linux si_startup() "allocate rlc buffers" + si_irq_init() ->
 * si_rlc_resume(): RLC microcode (new-format "<chip>_rlc", as
 * si_init_microcode() picks it), power gating bases, clock gating
 * (si_init_cg), load balancing, RLC start.  Linux does this after
 * si_gpu_init and before the CP is started; rchip_gfx.c calls it there.
 * buf: room in VRAM for the save/restore and the clear-state block (two
 * halves).  Runs whether DPM started or not, as in Linux.
 * THIS WRITES TO THE GPU. */
#if RAD_BUILD_SI
BOOL radeon_dpm_si_rlc(struct RadeonState *rs, volatile uint32 *buf_cpu, uint64 buf_gpu,
		       uint32 buf_bytes, uint32 se, uint32 sh_per_se, uint32 cu_per_sh)
{
	struct radeon_device *rdev = &g_rdev;
	static const char *const names[] = { "tahiti", "pitcairn", "verde", "oland", "hainan" };
	char name[24];
	uint32 i, size, half = (buf_bytes / 2) & ~255u;
	const uint8 *d;
	int r;

	if (rs->chip < CHIP_TAHITI || rs->chip > CHIP_HAINAN || rs->shared || !buf_cpu)
		return FALSE;
	if (!rdev->rs) {		/* DPM was not started: the fields radeon_dpm_si_init sets */
		rdev->rs = rs;
		rdev->family = rs->chip;
		rdev->flags = RADEON_IS_PCIE | rs->chip;
		rdev->usec_timeout = 100000;
		si_asic_flags(rdev);
	}
	rdev->config.si.max_shader_engines = se;
	rdev->config.si.max_sh_per_se = sh_per_se;
	rdev->config.si.max_cu_per_sh = cu_per_sh;

	{
		const char *c = names[rs->chip - CHIP_TAHITI];
		for (i = 0; c[i]; i++) name[i] = c[i];
		name[i++] = '_'; name[i++] = 'r'; name[i++] = 'l'; name[i++] = 'c'; name[i] = 0;
	}
	d = radeon_si_fw_blob(name, &size);
	if (!d) {
		DRM_ERROR("si_rlc: no firmware \"%s\"\n", name);
		return FALSE;
	}
	g_rlc_fw.data = d;
	g_rlc_fw.size = size;
	if (radeon_ucode_validate(&g_rlc_fw)) {
		DRM_ERROR("si_rlc: validation failed for firmware \"%s\"\n", name);
		return FALSE;
	}
	rdev->rlc_fw = &g_rlc_fw;
	rdev->new_fw = 1;

	r = radeon_si_rlc_init_lx(rdev, (volatile u32 *)buf_cpu, buf_gpu,
				  (volatile u32 *)buf_cpu + half / 4, buf_gpu + half, half);
	if (r) {
		DRM_ERROR("Failed to init rlc BOs!\n");
		return FALSE;
	}
	r = radeon_si_rlc_resume_lx(rdev);
	if (r) {
		DRM_ERROR("si_rlc_resume failed (%d)\n", r);
		return FALSE;
	}
	DRM_INFO("RLC running (%s, %lu bytes), clock gating as Linux (cg_flags 0x%08lx, pg_flags 0x%08lx), "
		 "clear state %lu dwords, RLC_CGCG_CGLS_CTRL 0x%08lx\n", name, (unsigned long)size,
		 (unsigned long)rdev->cg_flags, (unsigned long)rdev->pg_flags,
		 (unsigned long)rdev->rlc.clear_state_size, (unsigned long)RREG32(RLC_CGCG_CGLS_CTRL));
	return TRUE;
}

/* 0.61: GPU reset (rchip_gfx.c): Linux si_gpu_soft_reset() starts with
 * si_fini_pg, si_fini_cg and si_rlc_stop on the device the RLC was started
 * with.  Nothing to do when the RLC never ran. */
void radeon_dpm_si_reset_prep(struct RadeonState *rs)
{
	struct radeon_device *rdev = &g_rdev;

	if (rdev->rs != rs || !rdev->rlc_fw)
		return;
	radeon_si_reset_prep_lx(rdev);
}

#else
BOOL radeon_dpm_si_rlc(struct RadeonState *rs, volatile uint32 *buf_cpu, uint64 buf_gpu,
		       uint32 buf_bytes, uint32 se, uint32 sh_per_se, uint32 cu_per_sh)
{ return FALSE; }

void radeon_dpm_si_reset_prep(struct RadeonState *rs)
{  }

#endif
BOOL radeon_dpm_si_force(struct RadeonState *rs, uint32 level)
{
	(void)rs;
	if (!radeon_dpm_si_active() || level > RADEON_DPM_FORCED_LEVEL_HIGH)
		return FALSE;
	return radeon_pm_force_level(&g_rdev, (enum radeon_dpm_forced_level)level) == 0;
}

/* ---- status --------------------------------------------------------------- */
static void level_of(struct radeon_dpm_level *o, const struct rv7xx_pl *pl)
{
	o->sclk_khz = pl->sclk * 10;
	o->mclk_khz = pl->mclk * 10;
	o->vddc_mv = pl->vddc;
	o->vddci_mv = pl->vddci;
	o->pcie_gen = (uint8)pl->pcie_gen;
}

void radeon_dpm_si_status(struct RadeonState *rs, struct radeon_dpm_status *st)
{
	struct radeon_device *rdev = &g_rdev;
	struct radeon_dpm_fan *f = &rdev->pm.dpm.fan;
	u32 i;

	(void)rs;
	memset(st, 0, sizeof(*st));
	st->state = (g_state == RADEON_DPM_ACTIVE && !rdev->pm.dpm_enabled) ? RADEON_DPM_FAILED : g_state;
	if (g_state == RADEON_DPM_OFF || !rdev->pm.dpm.priv ||
        (rs->chip==CHIP_CAYMAN && st->state!=RADEON_DPM_ACTIVE))
		return;
	st->num_ps = (uint32)rdev->pm.dpm.num_ps;
	st->forced = rdev->pm.dpm.forced_level;
	st->thermal_type = rdev->pm.int_thermal_type;
	st->temp_min_mc = rdev->pm.dpm.thermal.min_temp;
	st->temp_max_mc = rdev->pm.dpm.thermal.max_temp;
	st->no_fan = rdev->pm.no_fan;
	/* NI has a parsed VBIOS fan table but no verified active fan hook. */
	st->ucode_fan = rs->chip!=CHIP_CAYMAN && f->ucode_fan_control;
	if (rs->chip==CHIP_CAYMAN) {
		u32 tc=rad_rreg32(rs,0x72c), ti=rad_rreg32(rs,0x734);
		if(tc!=0xffffffffu) st->temp_max_mc=((tc>>14)&255)*1000;
		if(ti!=0xffffffffu) st->temp_min_mc=((ti>>16)&255)*1000;
	}
#if RAD_BUILD_NI
	if (rs->chip == CHIP_CAYMAN && st->state == RADEON_DPM_ACTIVE) {
		struct ni_power_info *np = ni_get_pi(rdev);
		const NISLANDS_SMC_STATETABLE *tab = &np->smc_statetable;
		st->ni_mpll_ref_khz = rdev->clock.mpll.reference_freq * 10;
        const NISLANDS_SMC_MCLK_VALUE *m=&tab->initialState.level.mclk;
        struct radeon_ni_mpll_entry *e=&st->ni_mpll[0];
        extern u32 ni_os4_mpll_snapshot(struct radeon_ni_mpll_entry *);
        e->khz=be32_to_cpu(m->mclk_value)*10;
        e->ad=be32_to_cpu(m->vMPLL_AD_FUNC_CNTL); e->ad2=be32_to_cpu(m->vMPLL_AD_FUNC_CNTL_2);
        e->dq=be32_to_cpu(m->vMPLL_DQ_FUNC_CNTL); e->dq2=be32_to_cpu(m->vMPLL_DQ_FUNC_CNTL_2);
        st->ni_mpll_count=1+ni_os4_mpll_snapshot(st->ni_mpll+1);
	}
#endif
	st->fan_pulses = rdev->pm.fan_pulses_per_revolution;
	st->fan_min_rpm = (uint16)rdev->pm.fan_min_rpm * 100u;
	st->fan_max_rpm = (uint16)rdev->pm.fan_max_rpm * 100u;
	st->fan_t_min = f->t_min;
	st->fan_t_med = f->t_med;
	st->fan_t_high = f->t_high;
	st->fan_t_max = f->t_max;
	st->fan_pwm_min = f->pwm_min;
	st->fan_pwm_med = f->pwm_med;
	st->fan_pwm_high = f->pwm_high;
	st->fan_t_hyst = f->t_hyst;
	if (rdev->pm.dpm.boot_ps) {
		struct ni_ps *b = ni_get_ps(rdev->pm.dpm.boot_ps);
		if (b->performance_level_count) {
			st->boot_sclk_khz = b->performance_levels[0].sclk * 10;
			st->boot_mclk_khz = b->performance_levels[0].mclk * 10;
			st->boot_vddc_mv = b->performance_levels[0].vddc;
			st->boot_vddci_mv = b->performance_levels[0].vddci;
		}
	}
	if (radeon_dpm_si_active()) {
		struct evergreen_power_info *eg_pi = evergreen_get_pi(rdev);
		struct radeon_ps *rps = &eg_pi->current_rps;
		struct ni_ps *ps = ni_get_ps(rps);
		st->ps_class = rps->class;
		st->ps_class2 = rps->class2;
		st->ps_caps = rps->caps;
		st->n_levels = ps->performance_level_count;
		if (st->n_levels > RADEON_DPM_MAX_LEVELS)
			st->n_levels = RADEON_DPM_MAX_LEVELS;
		for (i = 0; i < st->n_levels; i++)
			level_of(&st->level[i], &ps->performance_levels[i]);
	}
}

/* si_dpm_debugfs_print_current_performance_level: the level the SMC runs */
uint32 radeon_dpm_si_current_level(struct RadeonState *rs)
{
	struct radeon_device *rdev = &g_rdev;
	(void)rs;
	if (!radeon_dpm_si_active())
		return 0;
	return (RREG32(rs->chip==CHIP_CAYMAN?0x66c:TARGET_AND_CURRENT_PROFILE_INDEX) & CURRENT_STATE_INDEX_MASK) >>
		CURRENT_STATE_INDEX_SHIFT;
}

uint32 radeon_dpm_si_current_sclk(struct RadeonState *rs)
{
	(void)rs;
	return radeon_dpm_si_active() ? g_asic.dpm.get_current_sclk(&g_rdev) * 10 : 0;
}

uint32 radeon_dpm_si_current_mclk(struct RadeonState *rs)
{
	(void)rs;
	return radeon_dpm_si_active() ? g_asic.dpm.get_current_mclk(&g_rdev) * 10 : 0;
}

int32 radeon_dpm_si_temp(struct RadeonState *rs)
{
	(void)rs;
	return g_rdev.rs && g_asic.pm.get_temperature ? g_asic.pm.get_temperature(&g_rdev) : 0;
}

int32 radeon_dpm_si_fan_percent(struct RadeonState *rs)
{
	u32 speed = 0;
	(void)rs;
	if (!radeon_dpm_si_active() || !g_asic.dpm.get_fan_speed_percent || g_asic.dpm.get_fan_speed_percent(&g_rdev, &speed))
		return -1;
	return (int32)speed;
}
