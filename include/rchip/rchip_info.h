/* SPDX-License-Identifier: MIT */
/*
 * rchip_info.h -- what radeon.chip tells tools about the card (0.57).
 *
 * radeon.chip fills one block at start and publishes it as Exec named
 * memory: name space "resident", name RCHIP_INFO_NAME.  A tool finds it with
 *   IExec->FindNamedMemory("resident", RCHIP_INFO_NAME)
 * and reads it.  RadeonInfo writes only the documented request fields at
 * the tail; the driver task performs all hardware actions.  The block stays
 * as long as the system runs.
 *
 * Static part: set once (card, VBIOS, clocks and voltages as set from the
 * VBIOS, memory, features).  Live part ("live_*"): the driver updates it as
 * it goes (RM resource for mesa.library).  Sensors that change all the time
 * (temperature, fan, engine clock, load) are not in the block: a tool reads
 * them from the registers itself (mmio_base, read-only).
 *
 * Every value is what the driver read or set -- nothing is estimated.  A 0
 * means "not known / not set".  Clocks in kHz, voltages in mV.
 */
#ifndef RCHIP_INFO_H
#define RCHIP_INFO_H

#include <exec/types.h>
#include <stddef.h>
#include "radeon/radeon_ni_mpll.h"

#define RCHIP_INFO_SPACE    "resident"
#define RCHIP_INFO_NAME     "radeon.chip.info"
#define RCHIP_INFO_MAGIC    0x52434849UL    /* 'RCHI' */
#define RCHIP_INFO_VERSION  7     /* display connector inventory/control appended */
#define RCHIP_DISPLAY_MAX_CONNECTORS 8
#define RCHIP_DISPLAY_REQ_REFRESH 0x00000100u
#define RCHIP_DISPLAY_RESULT_IDLE       0u
#define RCHIP_DISPLAY_RESULT_PENDING    1u
#define RCHIP_DISPLAY_RESULT_OK         2u
#define RCHIP_DISPLAY_RESULT_FAILED     3u
#define RCHIP_DISPLAY_RESULT_NO_MODE    4u
#define RCHIP_DISPLAY_RESULT_NO_DEVICE  5u

/* features */
#define RCHIP_F_KMS         0x0001  /* modes can be set */
#define RCHIP_F_DMA         0x0002  /* DMA engine (2D copies) */
#define RCHIP_F_GFX         0x0004  /* 3D engine running (ring test passed) */
#define RCHIP_F_GFX2D       0x0008  /* 2D drawing with the 3D engine */
#define RCHIP_F_GART        0x0010  /* GART on (self-test passed) */
#define RCHIP_F_RM          0x0020  /* RadeonHD_RM.resource for mesa.library */
#define RCHIP_F_VBIOS_PUB   0x0040  /* VBIOS published as named memory for mesa.library */

/* clock flags: RADEON_CLK_* of radeon_hw.h, the same bits */
#define RCHIP_C_VALID       0x01
#define RCHIP_C_PP          0x02    /* PowerPlay performance level in use */
#define RCHIP_C_VDDC_SET    0x04
#define RCHIP_C_VDDCI_SET   0x08
#define RCHIP_C_MCLK_RAISED 0x10
#define RCHIP_C_MC_UCODE    0x20

struct RChipInfo {
    uint32  magic;                  /* RCHIP_INFO_MAGIC */
    uint32  version;                /* RCHIP_INFO_VERSION */
    uint32  size;                   /* sizeof(struct RChipInfo) */
    char    driver[16];             /* "0.57" */

    /* card (PCI) */
    uint16  vendor, device;
    uint16  sub_vendor, sub_device;
    uint8   revision, bus, dev, fn;
    char    chip[16];               /* Linux chip name: "pitcairn" */
    char    family[32];             /* "Southern Islands" */
    uint32  features;               /* RCHIP_F_* */

    /* VBIOS */
    uint32  vbios_size;             /* bytes */
    char    vbios_name[64];         /* "ATOM BIOS:" name as Linux prints it (up to the first
                                     * character below '.' -- the part number) */
    char    vbios_msg[96];          /* the whole boot message line of the ROM, printable ASCII */

    /* memory */
    uint32  vram_mb;                /* CONFIG_MEMSIZE */
    uint32  vram_aperture_mb;       /* CPU-visible (BAR0) */
    uint32  p96_kb;                 /* Picasso96 board memory, KB */
    uint8   vram_type;              /* MC_SEQ_MISC0 bits 31:28 (amdgpu gmc_v6_0): 1 GDDR1, 2 DDR2,
                                     * 3 GDDR3, 4 GDDR4, 5 GDDR5, 6 HBM, 0xB DDR3 */
    uint8   pad1;
    uint16  vram_bus_bits;          /* channels x channel width */
    uint32  mc_seq_misc0;           /* raw */

    /* clocks / voltages (RADEON_CLK of radeon_hw.h) */
    uint32  clk_flags;              /* RCHIP_C_* */
    uint32  ref_khz;
    uint32  boot_sclk, boot_mclk, boot_vddc;
    uint32  max_sclk, max_mclk;
    uint32  pp_sclk, pp_mclk, pp_vddc, pp_vddci, pp_states;
    uint32  sclk, mclk;             /* set by the driver */
    uint32  vddc, vddci;            /* set by the driver, 0 = boot value */
    uint16  leak_mv[4];             /* leakage ids 0xFF01..0xFF04 */

    /* PCI Express link at driver start */
    uint8   pcie_cap_speed, pcie_cap_width;     /* speed 1 = 2.5, 2 = 5, 3 = 8 GT/s */
    uint8   pcie_speed, pcie_width;
    uint8   pcie_found, pad0[3];

    /* registers (for a tool's read-only sensor reads) */
    uint32  mmio_base, mmio_size;   /* CPU address and size of the register BAR */

    /* GART and the RM heaps */
    uint32  gart_mb;                /* GART address space */
    uint32  gtt_mb;                 /* GTT heap for mesa.library */
    uint32  rm_vram_mb;             /* VRAM heap for mesa.library */

    /* live (updated by the driver) */
    volatile uint32 live_rm_contexts;   /* mesa.library contexts open */
    volatile uint32 live_rm_buffers;    /* buffers allocated */
    volatile uint32 live_rm_refused;    /* AllocBuffer refused, total */
    volatile uint32 live_gtt_used_kb;
    volatile uint32 live_vram_used_kb;  /* RM VRAM heap */
    volatile uint32 live_client_ibs;    /* command buffers of mesa.library run */
    volatile uint32 live_mode_w, live_mode_h;   /* screen mode now */
    volatile uint32 live_mode_hz10;     /* refresh rate x 10, 0 = unknown */
    volatile uint32 live_pixclk_khz;

    /* 0.60 (version 2): dynamic power management, Linux SI DPM.  The level
     * the SMC runs now is not here: a tool reads it from the register
     * TARGET_AND_CURRENT_PROFILE_INDEX (0x798), bits 7:4 = index into
     * dpm_level[] (Linux si_dpm_debugfs_print_current_performance_level). */
    uint32  dpm_state;              /* 0 not tried, 1 active, 2 failed (static clocks) */
    uint32  dpm_num_ps;             /* power states in the VBIOS PowerPlay table */
    uint32  dpm_ps_class, dpm_ps_class2;    /* ATOM_PPLIB_CLASSIFICATION(2)_* of the current state */
    uint32  dpm_forced;             /* Linux enum radeon_dpm_forced_level: 0 auto, 1 low, 2 high */
    uint32  dpm_n_levels;           /* levels of the current state */
    struct RChipDpmLevel {
        uint32 sclk, mclk;          /* kHz */
        uint16 vddc, vddci;         /* mV */
        uint8  pcie_gen;            /* 1, 2, 3 */
        uint8  pad[3];
    } dpm_level[8];
    uint32  dpm_boot_sclk, dpm_boot_mclk;   /* kHz, the boot state */
    uint32  thermal_type;           /* Linux enum radeon_int_thermal_type: 9 = SI internal */
    int32   temp_alert_min, temp_alert_max; /* millidegrees C (thermal interrupt range) */
    uint8   fan_none;               /* the VBIOS says: no fan */
    uint8   fan_ucode;              /* the SMC regulates the fan from the VBIOS fan table */
    uint8   fan_pulses;             /* tachometer pulses per revolution, 0 = none */
    uint8   fan_t_hyst;             /* degrees C */
    uint16  fan_t_min, fan_t_med, fan_t_high, fan_t_max;   /* 0.01 degrees C */
    uint16  fan_pwm_min, fan_pwm_med, fan_pwm_high;        /* 0.01 % */
    uint16  pad2;
    /* 0.60f (version 3): a tool asks for a performance level (Linux
     * power_dpm_force_performance_level): it writes 1 + level (1 auto,
     * 2 low, 3 high); radeon.chip's DPM monitor applies it within 0.1 s,
     * sets dpm_forced and writes 0 back. */
    volatile uint32 dpm_force_req;
    char module[32];                /* actual Resident / library name */
    uint32 ni_mpll_ref_khz, ni_mpll_count;
    struct radeon_ni_mpll_entry ni_mpll[RADEON_NI_MPLL_MAX];
    uint16 fan_min_rpm, fan_max_rpm; /* VBIOS only */

    /* 0.64 RadeonInfo display control.  The driver owns the connector
     * snapshots; a tool may only submit display_request.  Requests are
     * consumed by the driver's control task, never executed from GUI code. */
    volatile uint32 display_count;
    volatile uint32 display_active;          /* connector index, 0xffffffff = unknown */
    volatile uint32 display_generation;      /* increments after rescan or switch */
    volatile uint32 display_control_ready;   /* worker task is running */
    volatile uint32 display_request;/* index + 1, or RCHIP_DISPLAY_REQ_REFRESH */
    volatile uint32 display_result; /* RCHIP_DISPLAY_RESULT_* */
    struct RChipDisplayInfo {
        uint16 conn_id, manufacturer, product, reserved;
        uint32 max_clock_khz;
        uint8 type, hpd, connected, edid_valid;
        uint8 active, digital, is_hdmi, edid_blocks;
        char connector[16];
        char monitor[32];
    } display[RCHIP_DISPLAY_MAX_CONNECTORS];
};

/* Version 3 is the old universal module. Do not read the appended field
 * unless both version and size allow it. Version 4 is required for new names. */
static inline int rchip_info_valid(const struct RChipInfo *in)
{
    if (!in || in->magic != RCHIP_INFO_MAGIC) return 0;
    if (in->version == 3) return in->size == offsetof(struct RChipInfo, module);
    return ((in->version == 4 && in->size == offsetof(struct RChipInfo, ni_mpll_ref_khz)) ||
            (in->version == 5 && in->size == offsetof(struct RChipInfo, fan_min_rpm)) ||
            (in->version == 6 && in->size == offsetof(struct RChipInfo, display_count)) ||
            (in->version == RCHIP_INFO_VERSION && in->size == sizeof(*in))) &&
           in->module[0] && in->module[sizeof(in->module)-1] == 0;
}
static inline int rchip_info_has_display_api(const struct RChipInfo *in)
{
    return rchip_info_valid(in) && in->version >= 7 &&
           in->size >= offsetof(struct RChipInfo, display) + sizeof(in->display);
}
static inline const char *rchip_info_module(const struct RChipInfo *in)
{
    return !rchip_info_valid(in) ? "unknown" : in->version == 3 ?
           "radeon.chip" : in->module;
}
/* New tools may still inspect version 3/4; never read beyond their block. */
static inline uint32 rchip_info_ni_mclk(const struct RChipInfo *in,uint32 ad,uint32 ad2,uint32 dq,uint32 dq2)
{
    if (!rchip_info_valid(in) || in->version < 5) return 0;
    uint32 khz=radeon_ni_mpll_calculate(in->ni_mpll,in->ni_mpll_count,in->ni_mpll_ref_khz,ad,ad2,dq,dq2);
    if (khz) return khz;
    return radeon_ni_mpll_match(in->ni_mpll,in->ni_mpll_count,ad,ad2,dq,dq2);
}
struct RadeonState;
const struct RChipInfo *radeon_probe_driver_info(struct RadeonState *rs);

#endif /* RCHIP_INFO_H */
