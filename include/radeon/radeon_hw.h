/*
 * radeon_hw.h -- Hardware side of radeon.chip and radeon_probe: PCI,
 * registers, VBIOS, AtomBIOS, mode setting.  Shared by both; the
 * Picasso96 side is include/rchip/rchip.h.
 *
 * Everything the probe path does is READ-ONLY with respect to the GPU (PCI config
 * writes: only the memory-space enable bit if the firmware left it off,
 * and the AmigaOne 64-bit BAR repair).
 *
 * Shared mode (RadeonState.shared): if another driver (RadeonHD.chip,
 * RadeonRX.chip) holds the card, the probe does not lock it and runs
 * strictly read-only: no PCI config writes, no register writes at all,
 * and no MM_INDEX/MM_DATA accesses (writing MM_INDEX would change the
 * index register under the running driver).  Plain register reads inside
 * the BAR have no side effects on the registers read here.
 *
 * Register offsets and access rules below were checked against the Linux
 * radeon driver (drivers/gpu/drm/radeon, tree noted in
 * third_party/atom/README.md); the source of each is given next to it.
 */
#ifndef RADEON_HW_H
#define RADEON_HW_H

#include <stddef.h>
#ifdef RADEON_HOSTCHECK
#include "os4_shim.h"
#else
#include <exec/exec.h>
#include <exec/types.h>
#include <exec/nodes.h>
#include <exec/io.h>
#include <exec/devices.h>
#include <exec/memory.h>
#include <exec/resident.h>
#include <exec/exectags.h>
#include <exec/interfaces.h>
#include <exec/semaphores.h>
#include <proto/exec.h>
#include <expansion/pci.h>
#include <interfaces/expansion.h>
#include <interfaces/exec.h>
#endif

/* Linux enum radeon_family (CHIP_*) and chip flags (RADEON_IS_*),
 * unchanged from drivers/gpu/drm/radeon/radeon_family.h (MIT). */
#include "radeon_family.h"

#define RADEON_PCI_VENDOR_ATI   0x1002

/* Raw PCI config offsets (standard PCI layout).  Own names for the ones
 * the existing chip sources do not use, so nothing depends on SDK names
 * that were never compiled here. */
#define RAD_PCI_VENDOR_ID       0x00    /* word */
#define RAD_PCI_DEVICE_ID       0x02    /* word */
#define RAD_PCI_REVISION_CLASS  0x08    /* dword: class<<24 | subclass<<16 | prog-if<<8 | rev */
#define RAD_PCI_CLASS_DISPLAY   0x03

/* ---- Generation classes -------------------------------------------------
 * Coarse grouping of the Linux CHIP_* values, for log output and for the
 * few decisions that only depend on the generation.  Anything that needs
 * the exact chip (RV515 quirk in atom.c, Hainan without display engine,
 * register BAR from Bonaire on) uses RadeonState.chip instead. */
enum RadeonFamily {
    RADEON_FAMILY_UNKNOWN = 0,
    RADEON_FAMILY_R5XX,         /* RV515..R580: X1000 (AVIVO, ATOM)          */
    RADEON_FAMILY_R600,         /* R600..RV635: HD 2000/3000                 */
    RADEON_FAMILY_R700,         /* RV770..RV740: HD 4000                     */
    RADEON_FAMILY_EVERGREEN,    /* CEDAR..HEMLOCK: HD 5000                   */
    RADEON_FAMILY_NI,           /* BARTS..CAYMAN: HD 6000 (Northern Islands) */
    RADEON_FAMILY_SI,           /* TAHITI..HAINAN: HD 7000/R7/R9 (GCN 1)     */
    RADEON_FAMILY_CIK           /* BONAIRE, HAWAII: Sea Islands (GCN 2)      */
};

enum RadeonBiosKind {
    RADEON_BIOS_NONE = 0,
    RADEON_BIOS_ATOM,
    RADEON_BIOS_NOT_ATOM,       /* valid PC ROM, but no ATOM header (COMBIOS) */
    RADEON_BIOS_NOT_X86,        /* ROM image with a non-x86 code type      */
    RADEON_BIOS_INVALID
};

/* One row of the generated PCI ID table (src/radeon/radeon_ids.c). */
struct RadeonIdEntry {
    uint16 device;
    enum radeon_family chip;    /* Linux CHIP_*; CHIP_LAST = terminator    */
    uint32 flags;               /* Linux RADEON_IS_* / RADEON_NEW_MEMMAP    */
};
extern const struct RadeonIdEntry radeon_id_table[];

struct RadeonBar {
    BOOL   valid;
    uint32 base;        /* CPU-visible address (PCIResourceRange.BaseAddress) */
    uint32 physical;
    uint32 size;
    uint32 flags;       /* PCI_RANGE_IO / _MEMORY / _PREFETCH */
};

struct atom_context;    /* from Linux atom.c, see third_party/atom/README */

struct RadeonState {
    struct ExecIFace *IExec;
    struct Library   *ExpBase;
    struct PCIIFace  *IPCI;
    struct PCIDevice *pci;
    BOOL   pci_locked;
    BOOL   shared;          /* card held by another driver: read-only, no lock */
    BOOL   require_exclusive; /* chip driver: fail instead of shared mode */
    BOOL   mem_space_off;   /* PCI memory decoding off (shared mode: left off) */

    uint16 vendor, device;
    uint8  revision;
    enum radeon_family chip;    /* Linux CHIP_*, CHIP_LAST = unknown      */
    uint32 chip_flags;          /* Linux RADEON_IS_* flags of the ID entry */
    enum RadeonFamily family;

    struct RadeonBar bars[6];
    int    vram_bar;        /* -1 = none */
    int    reg_bar;         /* -1 = none */
    int    io_bar;          /* -1 = none */

    uint32 mmio_base, mmio_size;        /* register BAR                      */
    uint32 io_base, io_size;            /* I/O BAR: PCI port number, NOT a CPU
                                         * address on AmigaOS; info only      */
    uint32 vram_base, vram_aperture;    /* CPU-visible part of VRAM          */
    uint32 vram_size;                   /* full VRAM from CONFIG_MEMSIZE, 0=unknown */
    BOOL   vram_size_suspect;           /* SI: garbage in the upper 16 bits  */
    uint32 clk_sclk_khz;                /* 0.54: engine clock set by radeon_atom_raise_clocks, 0 = none */
    struct radeon_clk_info {            /* 0.57: what radeon_atom_raise_clocks read and set */
        uint32 flags;                   /* RADEON_CLK_* */
        uint32 ref_khz;                 /* reference clock (FirmwareInfo) */
        uint32 boot_sclk, boot_mclk;    /* kHz, FirmwareInfo default (boot) clocks */
        uint32 boot_vddc;               /* mV, FirmwareInfo boot VDDC, 0 = not given */
        uint32 max_sclk, max_mclk;      /* kHz, FirmwareInfo ASIC maximum */
        uint32 pp_sclk, pp_mclk;        /* kHz, PowerPlay performance level */
        uint32 pp_vddc, pp_vddci;       /* mV, of that level (leakage id resolved) */
        uint32 pp_states;               /* PowerPlay states in the table */
        uint32 sclk, mclk;              /* kHz, set: engine clock read back from the SPLL,
                                         * memory clock as given to SetMemoryClock (or boot) */
        uint32 vddc, vddci;             /* mV set with SetVoltage, 0 = not set (boot value) */
        uint16 leak_mv[4];              /* leakage voltages of ids 0xFF01..0xFF04, 0 = none */
    } clk;

    uint8 *rom;
    uint32 rom_size;
    BOOL   rom_from_file;
    enum RadeonBiosKind bios_kind;

    struct atom_context *atom;
    BOOL   posted;
    BOOL   posted_by_crtc;          /* TRUE: a CRTC was running             */
    BOOL   regs_dead;               /* CONFIG_MEMSIZE read as all-ones      */
    unsigned watch_s;               /* radeon_probe --watch: seconds to sample the GPU rings */
    BOOL     report_hw;             /* radeon_probe --hw: clocks, temperature, configuration */
    BOOL     regs_check;            /* radeon_probe --regs: compare registers with the Linux golden table */
    BOOL   bench;                   /* radeon_probe --bench: CPU read speed of VRAM */
    BOOL   force_post;              /* run ASIC_Init even if the card looks posted */
    uint32 atom_unhandled_io;       /* ATOM accesses we could not serve      */
    /* Internal Cayman geometry, not part of the published RChipInfo ABI. */
    uint32 cayman_tile_config, cayman_backend_map, cayman_active_simds;
    BOOL cayman_tiling_valid;
    /* Internal init-derived snapshot; not part of RChipInfo/RM v1 ABI. */
    uint32 cayman_topo_gb, cayman_topo_ram;
    uint32 cayman_topo_simd[2], cayman_topo_rb[2];
    BOOL cayman_topo_valid;
};

#define RADEON_CLK_VALID       0x01    /* radeon_atom_raise_clocks ran up to FirmwareInfo */
#define RADEON_CLK_PP          0x02    /* the PowerPlay performance level was used */
#define RADEON_CLK_VDDC_SET    0x04
#define RADEON_CLK_VDDCI_SET   0x08
#define RADEON_CLK_MCLK_RAISED 0x10    /* memory clock changed and the memory test passed */
#define RADEON_CLK_MCLK_UNSAFE 0x40    /* failed memory clock recovery */
#define RADEON_CLK_NI_DPM_UNSAFE 0x80  /* NI initialization modified hardware but did not complete */
#define RADEON_CLK_MC_UCODE    0x20    /* memory controller sequencer running */

/* ---- Logging ----------------------------------------------------------
 * Shell tool: radeon_log() (radeon_log.c, vsnprintf + stdout).
 * radeon.chip (RADEON_CHIP): straight to IExec->DebugPrintF, no newlib --
 * the chip is linked -nostartfiles without newlib's runtime (INewlib), so
 * vsnprintf & co. cannot be used there.  Same format strings either way. */
extern struct ExecIFace *g_radeon_iexec;            /* radeon_mem.c */
#ifdef RADEON_CHIP
#include "radeon/radeon_build_family.h"
#define DRAD(fmt, ...) do { if (g_radeon_iexec) \
        g_radeon_iexec->DebugPrintF("[" RAD_BUILD_MODULE "] " fmt "\n", ##__VA_ARGS__); } while (0)
#else
void radeon_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern BOOL g_radeon_log_stdout;        /* TRUE in shell tools */
#define DRAD(fmt, ...) radeon_log("[radeon] " fmt "\n", ##__VA_ARGS__)
#endif

/* radeon_mem.c */
void *radeon_kzalloc(size_t size);
void  radeon_kfree(void *p);

/* ---- MMIO -------------------------------------------------------------
 * Radeon registers are little-endian.  On big-endian PPC that means
 * byte-reversed accesses (lwbrx/stwbrx).
 * Register offsets are BYTE offsets into the register BAR. */
static inline uint32 rad_mmio_read32(uint32 addr)
{
#if defined(__powerpc__) || defined(__PPC__)
    volatile uint32 *a = (volatile uint32 *)addr;
    uint32 r;
    __asm__ volatile("lwbrx %0,0,%1; mbar" : "=r"(r) : "r"(a) : "memory");
    return r;
#else
    return *(volatile uint32 *)(uintptr_t)addr;     /* LE host: no swap needed */
#endif
}
static inline void rad_mmio_write32(uint32 addr, uint32 v)
{
#if defined(__powerpc__) || defined(__PPC__)
    volatile uint32 *a = (volatile uint32 *)addr;
    __asm__ volatile("stwbrx %1,0,%0; mbar" : : "r"(a), "r"(v) : "memory");
#else
    *(volatile uint32 *)(uintptr_t)addr = v;
#endif
}
/* Byte write (Linux WREG8).  A byte has no byte order, so a plain stb. */
static inline void rad_mmio_write8(uint32 addr, uint8 v)
{
#if defined(__powerpc__) || defined(__PPC__)
    volatile uint8 *a = (volatile uint8 *)addr;
    __asm__ volatile("stb %1,0(%0); mbar" : : "b"(a), "r"(v) : "memory");
#else
    *(volatile uint8 *)(uintptr_t)addr = v;
#endif
}

/* Indirect register window, radeon_reg.h: RADEON_MM_INDEX / RADEON_MM_DATA */
#define RAD_REG_MM_INDEX        0x0000
#define RAD_REG_MM_DATA         0x0004

/* Register access with the same rule as Linux r100_mm_rreg()/wreg():
 * offsets inside the mapped BAR are accessed directly, anything beyond it
 * goes through the MM_INDEX/MM_DATA window (r100_mm_rreg_slow).  Linux also
 * uses the direct path for every offset below 64 KB (RADEON_MIN_MMIO_SIZE);
 * here the direct path is limited to what is really mapped, so a short
 * BAR can never make us touch memory outside it.
 * No mapping at all: reads return all-ones (what a dead PCI read looks
 * like), writes are dropped.
 * Shared mode: every write is dropped, and offsets beyond the BAR read as
 * all-ones instead of going through MM_INDEX/MM_DATA. */
static inline uint32 rad_rreg32(const struct RadeonState *rs, uint32 byte_off)
{
    if (!rs->mmio_base || rs->mmio_size < 8)
        return 0xFFFFFFFFu;
    if (byte_off + 4 <= rs->mmio_size && byte_off + 4 > byte_off)
        return rad_mmio_read32(rs->mmio_base + byte_off);
    if (rs->shared)
        return 0xFFFFFFFFu;
    rad_mmio_write32(rs->mmio_base + RAD_REG_MM_INDEX, byte_off);
    return rad_mmio_read32(rs->mmio_base + RAD_REG_MM_DATA);
}
static inline void rad_wreg32(const struct RadeonState *rs, uint32 byte_off, uint32 v)
{
    if (!rs->mmio_base || rs->mmio_size < 8 || rs->shared)
        return;
    if (byte_off + 4 <= rs->mmio_size && byte_off + 4 > byte_off) {
        rad_mmio_write32(rs->mmio_base + byte_off, v);
        return;
    }
    rad_mmio_write32(rs->mmio_base + RAD_REG_MM_INDEX, byte_off);
    rad_mmio_write32(rs->mmio_base + RAD_REG_MM_DATA, v);
}
static inline void rad_wreg8(const struct RadeonState *rs, uint32 byte_off, uint8 v)
{
    if (!rs->mmio_base || byte_off >= rs->mmio_size || rs->shared)
        return;
    rad_mmio_write8(rs->mmio_base + byte_off, v);
}

/* ---- Registers (checked against Linux radeon) -------------------------- */
/* VRAM size.  rv515d.h / radeon_reg.h: CONFIG_MEMSIZE 0x00F8 (R5xx);
 * r600_reg.h R600_CONFIG_MEMSIZE, r600d.h/rv770d.h/evergreend.h/nid.h/
 * sid.h/cikd.h CONFIG_MEMSIZE: all 0x5428. */
#define RAD_REG_CONFIG_MEMSIZE_R5XX   0x00F8
#define RAD_REG_CONFIG_MEMSIZE_R600   0x5428

/* CRTC enable bits for radeon_card_posted().
 * r500_reg.h (AVIVO, RS600..RV740): D1CRTC_CONTROL 0x6080,
 *   D2CRTC_CONTROL 0x6880, AVIVO_CRTC_EN bit 0.
 * evergreen_reg.h (DCE4 and newer): CRTC_CONTROL 0x6e70 plus
 *   CRTC0 offset 0, CRTC1 offset 0x79f0-0x6df0, MASTER_EN bit 0. */
#define RAD_REG_AVIVO_D1CRTC_CONTROL  0x6080
#define RAD_REG_AVIVO_D2CRTC_CONTROL  0x6880
#define RAD_AVIVO_CRTC_EN             (1u << 0)
#define RAD_REG_EG_CRTC_CONTROL       0x6e70
#define RAD_EG_CRTC0_OFFSET           (0x6df0 - 0x6df0)
#define RAD_EG_CRTC1_OFFSET           (0x79f0 - 0x6df0)
#define RAD_EG_CRTC_MASTER_EN         (1u << 0)

/* Indexed spaces used by ATOM on R5xx only (radeon_asic.c installs PLL and
 * MC accessors for family <= R580 / RV515..R580; from R600 on both stay
 * radeon_invalid_rreg/wreg).
 * radeon_reg.h: CLOCK_CNTL_INDEX 0x0008, CLOCK_CNTL_DATA 0x000c,
 *   PLL_WR_EN bit 7 (r100_pll_rreg/wreg).
 * rv515d.h: MC_IND_INDEX 0x0070, MC_IND_DATA 0x0074 (rv515_mc_rreg/wreg). */
#define RAD_REG_CLOCK_CNTL_INDEX      0x0008
#define RAD_REG_CLOCK_CNTL_DATA       0x000c
#define RAD_PLL_WR_EN                 (1u << 7)
#define RAD_REG_RV515_MC_IND_INDEX    0x0070
#define RAD_REG_RV515_MC_IND_DATA     0x0074

/* ---- radeon_ids.c / radeon_pci.c ----------------------------------------- */
BOOL   radeon_pci_open(struct RadeonState *rs, uint16 want_device);
BOOL   radeon_pci_attach(struct RadeonState *rs, struct PCIDevice *dev);
/* First supported Radeon display controller (want_device = 0: any device
 * in radeon_id_table), or the ATI display controller with that device ID.
 * Takes the PCI interface as an argument: the board hook calls it before
 * graphics.library is up. */
struct PCIDevice *radeon_pci_find_gpu(struct PCIIFace *IPCI, uint16 want_device);
void   radeon_pci_close(struct RadeonState *rs);
/* HDA hook (optional): called only for an unambiguous companion function.
 * Hook must acquire its own exclusive lock before touching its BAR.
 * Probe passes NULL and stays configuration-space read only. */
typedef void (*radeon_hda_hook)(struct RadeonState *rs, struct PCIDevice *dev,
                                uint32 base, uint32 physical, uint32 size);
void   radeon_pci_audio_report(struct RadeonState *rs, radeon_hda_hook hda); /* 0.62: HD Audio function */
/* Config validation/repair, only with caller-held HDA lock. */
BOOL radeon_hda_prepare_bar(struct PCIDevice *d, uint32 base, uint32 phys, uint32 size, BOOL early);
void radeon_hda_snapshot(struct RadeonState *rs, struct PCIDevice *d,
                         uint32 base, uint32 phys, uint32 size, BOOL early);
const struct RadeonIdEntry *radeon_id_lookup(uint16 device);
enum RadeonFamily radeon_family_of_chip(enum radeon_family chip);
const char *radeon_chip_name(enum radeon_family chip);
int    radeon_reg_bar_index(enum radeon_family chip);
int    radeon_num_crtc(enum radeon_family chip);
uint32 radeon_eg_crtc_offset(int crtc);     /* DCE4+, 0..5 */
const char *radeon_family_name(enum RadeonFamily f);
BOOL   radeon_mmu_set_attrs(struct ExecIFace *IExec, uint32 addr, uint32 size,
                            uint32 clear_mask, uint32 set_mask);
/* Read-only: MMU attributes of one address (0xFFFFFFFF if the mmu interface
 * is unavailable). */
uint32 radeon_mmu_get_attrs(struct ExecIFace *IExec, uint32 addr);
BOOL radeon_mmu_ci_range(struct ExecIFace *IExec,uint32 addr,uint32 size);

/* ---- radeon_bios.c ---------------------------------------------------- */
BOOL   radeon_bios_load(struct RadeonState *rs, const char *path_or_null); /* radeon_bios_file.c, tool only */
BOOL   radeon_bios_read_from_card(struct RadeonState *rs);
enum RadeonBiosKind radeon_bios_validate(const uint8 *rom, uint32 size);
void   radeon_bios_free(struct RadeonState *rs);

/* ---- radeon_atom_glue.c ----------------------------------------------- */
BOOL   radeon_atom_available(void);
BOOL   radeon_atom_setup(struct RadeonState *rs);
BOOL   radeon_atom_asic_init(struct RadeonState *rs);
uint32 radeon_si_sclk_khz(uint32 ref_khz, uint32 spll_func_cntl, uint32 spll_func_cntl_3);
uint32 radeon_si_mclk_khz(uint32 ref_khz, uint32 mpll_func_cntl_1, uint32 mpll_ad_func_cntl);
/* radeon_si_gfx.c (0.60e): hook between si_gpu_init and the CP start (RLC) */
void   radeon_si_gfx_set_pre_cp(void (*fn)(void *ctx, uint32 se, uint32 sh_per_se, uint32 cu_per_sh),
                                void *ctx);
/* 0.60d: what the card runs right now, from direct registers only (no SMC
 * indirect access, no writes; safe from any task and in the read-only
 * probe): DPM level the SMC runs and aims at, engine and memory clock from
 * the PLLs, temperature, fan duty, 3D engine busy bit */
struct radeon_si_live {
    uint32 cur_level, target_level;     /* TARGET_AND_CURRENT_PROFILE_INDEX */
    uint32 sclk_khz, mclk_khz;          /* SPLL / MPLL, 0 = not computable */
    int32  temp_c;                      /* -1 = sensor not valid */
    int32  fan_pct;                     /* -1 = not readable */
    BOOL   gui_busy;                    /* GRBM_STATUS GUI_ACTIVE */
};
void   radeon_si_live_read(struct RadeonState *rs, uint32 ref_khz, struct radeon_si_live *o);
/* 0.54: Linux si_mc_load_microcode(): 0 the sequencer was running already,
 * 1 microcode loaded and training done, -1 not possible / training timed out */
struct RadeonCaymanDisplaySave { uint32 control[6], vga, changed; };
int radeon_cayman_display_stop(struct RadeonState *, struct RadeonCaymanDisplaySave *);
void radeon_cayman_display_resume(struct RadeonState *, struct RadeonCaymanDisplaySave *);
int    radeon_cayman_mrrs(struct RadeonState *rs);
int    radeon_cayman_mc_aperture(struct RadeonState *rs, uint64 scratch);
int    radeon_cayman_thermal_enable(struct RadeonState *rs);
BOOL   radeon_atom_cayman_internal_thermal(struct RadeonState *rs);
BOOL   radeon_atom_cayman_dpm_preflight(struct RadeonState *rs);
BOOL   radeon_atom_cayman_boot_clocks_match(struct RadeonState *, uint32, uint32, uint32);
int    radeon_cayman_gpu_init(struct RadeonState *rs);
BOOL   radeon_cayman_smc_validate(const uint8 *data, uint32 size);
BOOL   radeon_atom_cayman_restore_sclk(struct RadeonState *rs);
int    radeon_cayman_mc_load(struct RadeonState *rs);
BOOL radeon_cayman_cp_idle(struct RadeonState *);
BOOL radeon_cayman_cp_copy(struct RadeonState *,uint64,uint64,uint32);
BOOL radeon_cayman_cp_copy_rows(struct RadeonState *,uint64,uint32,uint64,uint32,uint32,uint32);
BOOL radeon_si_gart_range(uint64 addr,uint64 bytes);
BOOL radeon_cayman_client_ib(struct RadeonState *,uint64,uint32,uint32 *);
BOOL radeon_cayman_seq_done(struct RadeonState *,uint32);
BOOL radeon_cayman_render_ok(struct RadeonState *);
BOOL radeon_cayman_cp_init(struct RadeonState *rs, volatile uint32 *cpu, uint64 gpu, uint32 bytes, uint64 wb);
uint32 radeon_cayman_composite_test(struct RadeonState *, volatile uint32 *, uint64, volatile uint32 *, uint64);
uint32 radeon_cayman_composite_modes(struct RadeonState *);
uint32 radeon_cayman_raster_modes(struct RadeonState *);
uint32 radeon_cayman_raster_test(struct RadeonState *,volatile uint32 *,uint64);
void radeon_cayman_raster_fast_test(struct RadeonState *,volatile uint32 *,uint64);
BOOL radeon_cayman_raster_draw(struct RadeonState *,uint64,uint64,uint32,uint32,uint8,BOOL);
BOOL radeon_cayman_raster_fast(struct RadeonState *);
BOOL radeon_cayman_raster_sync(struct RadeonState *);
void radeon_cayman_raster_batch(struct RadeonState *,uint32);
uint32 radeon_cayman_raster_pending(struct RadeonState *);
void radeon_cayman_raster_stats(struct RadeonState *,uint32 *,uint32 *,uint32 *);
BOOL radeon_cayman_raster_direct(struct RadeonState *,uint64,uint32,uint64,uint32,uint32,uint32,uint8,
                                volatile uint8 *,uint64,uint32,uint64);

uint32 radeon_cayman_pixel_raster_modes(struct RadeonState *);
int radeon_cayman_pixel_raster(struct RadeonState *,uint64,uint32,uint64,uint32,uint32,uint32,unsigned,uint8,volatile uint8 *,uint64,uint32,uint64);
BOOL radeon_cayman_pixel_composite_ok(struct RadeonState *,unsigned,unsigned,unsigned,BOOL,unsigned);
int radeon_cayman_pixel_composite(struct RadeonState *,uint64,uint32,unsigned,uint64,uint32,unsigned,uint32,uint32,unsigned,uint64,BOOL,uint64,uint32,unsigned);
void radeon_cayman_pixel_stats(struct RadeonState *,uint32 *,uint32 *,uint32 *);
BOOL radeon_cayman_composite_argb(struct RadeonState *, uint32, BOOL, uint64, uint64, uint64, uint64, uint32, uint32, uint32, uint32, uint32);
/* Optional native VLIW4 source preparation. Verified independently at boot.
 * Source and destination are already validated/mapped by the P96 bridge.
 * Mask, when present, is a CPU-readable ARGB staging texture (not blended by CPU). */
#define NI_EXT_COLOR  1u
#define NI_EXT_ALPHA_OVERRIDE 2u
#define NI_EXT_MASK 4u
#define NI_EXT_SCALE 8u
#define NI_EXT_FILTER 16u
#define NI_EXT_SOLID 32u
#define NI_EXT_MASK_SCALE 0x100u
#define NI_EXT_MASK_FILTER 0x200u
#define NI_EXT_SOLID_MASK 0x400u
struct RadeonNIComposite {
    uint64 src, dst, out, temp;
    volatile uint8 *temp_cpu;
    uint32 temp_bytes, sp, dp, sw, sh, w, h;
    uint32 op, features;
    BOOL keep, solid, override_alpha, bil;
    float sx, sy, stepx, stepy, color[4]; /* RGBA multipliers (incl. SrcAlpha) */
    uint32 solid_argb;
    const uint8 *mask; uint32 mask_pitch, mask_width, mask_height, mask_bpp, mask_alpha;
    int32 mask_x, mask_y;
    uint64 mask_gpu; /* optional verified native GPU alpha texture */
    /* Destination alpha preparation in private VRAM. Modes 1=modulate,
     * 2=override, 3/4=A8 mask with/without modulation (4=modulated),
     * 5/6=ARGB mask with/without modulation (6=modulated). */
    uint32 dest_mode;
    float dest_alpha;
    const uint8 *dest_mask;
    uint32 dest_mask_pitch, dest_mask_bpp, dest_mask_alpha;

};
int radeon_cayman_composite_mask_direct(struct RadeonState *,const struct RadeonNIComposite *);
BOOL radeon_cayman_optional95_failed(void);
void radeon_cayman_mask_stats(struct RadeonState *,uint32 *,uint32 *,uint32 *);
uint32 radeon_cayman_extended_modes(struct RadeonState *);
BOOL radeon_cayman_dest_alpha_ok(struct RadeonState *,uint32,uint32);
uint32 radeon_cayman_native_mask_modes(struct RadeonState *);
BOOL radeon_cayman_composite_extended(struct RadeonState *,const struct RadeonNIComposite *);
/* Direct visible composite: 0 not submitted, 1 completed, -1 submitted/failed. */
int radeon_cayman_composite_visible(struct RadeonState *,uint64,uint32,uint32,uint32,uint64,uint32,uint32,uint32,float,float,float,float,BOOL);
int radeon_cayman_composite_visible_extended(struct RadeonState *,const struct RadeonNIComposite *);
/* Native affine triangle lists for opaque destinations. The caller owns
 * accel_mutex, preflights every triangle and fences a temporary texture
 * before reusing its storage. One packet can carry up to eight triangles. */
#define NI_VERTEX_CHUNK 8u
struct RadeonNIVertexDraw {
    uint64 src, dst, temp;
    uint32 sp, dp, sw, sh, dw, dh, x0, y0, x1, y1, temp_bytes, op;
    BOOL bil, override_alpha;
    float alpha; /* constant SrcAlpha, 0..1; default 1 */
};
uint64 radeon_cayman_vertex_modes(struct RadeonState *);
BOOL radeon_cayman_vertex_mode_ok(struct RadeonState *,const struct RadeonNIVertexDraw *);
BOOL radeon_cayman_vertex_prepare(struct RadeonState *,struct RadeonNIVertexDraw *);
int radeon_cayman_vertex_draw(struct RadeonState *,const struct RadeonNIVertexDraw *,const float *,uint32);
void radeon_cayman_visible_stats(struct RadeonState *,uint32 *,uint32 *);
int    radeon_cayman_cp_upload(struct RadeonState *rs);
int    radeon_si_mc_load_microcode(struct RadeonState *rs);
void   radeon_report_hw(struct RadeonState *rs);             /* radeon_report.c, tool only */
BOOL   radeon_atom_ref_clock(struct RadeonState *rs, uint32 *khz);   /* SPLL reference, BIOS only */
BOOL   radeon_atom_raise_clocks(struct RadeonState *rs);          /* PowerPlay performance level, WRITES */
BOOL   radeon_atom_sclk_fallback(struct RadeonState *rs);         /* 0.54: back to 850 MHz, WRITES */
void   radeon_atom_forget(void);
void   radeon_kms_forget(void);
void   radeon_si_gfx_forget(void);
void   radeon_si_gart_forget(void);
void   radeon_atom_teardown(struct RadeonState *rs);

/* ---- radeon_time.c (PowerPC time base) -------------------------------- */
BOOL          radeon_time_open(struct ExecIFace *IExec);
unsigned long radeon_jiffies(void);         /* ms; 0 = no time base         */
/* A ring counts as hung only when it makes no progress (read pointer or
 * fence unchanged) for this long -- Linux radeon_ring_test_lockup() with
 * radeon_lockup_timeout = 10000 ms.  How long the queued work takes as a
 * whole does not matter: at low DPM clocks a full ring can need seconds. */
#define RADEON_LOCKUP_MS 10000UL
uint64 radeon_ticks(void);                  /* time base counter */
unsigned long radeon_tick_hz(void);         /* ticks per second; 0 = no time base */
void          radeon_udelay(unsigned long us);

/* ---- radeon_kms.c (mode setting, DCE4..DCE8) --------------------------- */
#define RADEON_MODE_NHSYNC     0x01
#define RADEON_MODE_NVSYNC     0x02
#define RADEON_MODE_DETAILED   0x04     /* timing from an EDID descriptor   */
#define RADEON_MODE_PREFERRED  0x08     /* the monitor's preferred mode     */
struct radeon_mode {
    uint32 clock;                       /* pixel clock in kHz               */
    uint16 hdisplay, hsync_start, hsync_end, htotal;
    uint16 vdisplay, vsync_start, vsync_end, vtotal;
    uint32 flags;
};
#define RADEON_KMS_MAX_MODES   32
#define RADEON_KMS_MAX_CONNECTORS 8

enum radeon_connector_type {
    RADEON_CONN_UNKNOWN = 0, RADEON_CONN_DVII, RADEON_CONN_DVID,
    RADEON_CONN_VGA, RADEON_CONN_HDMI_A, RADEON_CONN_HDMI_B,
    RADEON_CONN_DP, RADEON_CONN_EDP, RADEON_CONN_LVDS, RADEON_CONN_TV
};

/* Snapshot for RadeonInfo.  The connector name and monitor name are copied
 * out of the AtomBIOS/EDID state; tools never read display registers. */
struct radeon_connector_info {
    uint16 conn_id;
    uint16 manufacturer, product;
    uint32 max_clock_khz;
    uint8 type, hpd, connected, edid_valid;
    uint8 active, digital, is_hdmi, edid_blocks;
    char connector[16];
    char monitor[32];
};

/* Finds the output with a monitor (DDC/AUX EDID) and builds its mode
 * list; reads only, apart from the DDC GPIO pads and DP AUX. */
BOOL   radeon_kms_init(struct RadeonState *rs, int crtc);
int    radeon_kms_mode_count(void);
const struct radeon_mode *radeon_kms_get_mode(int i);
const struct radeon_mode *radeon_kms_find_mode(uint32 width, uint32 height);
int    radeon_kms_connector_count(void);
BOOL   radeon_kms_get_connector_info(int i, struct radeon_connector_info *out);
BOOL   radeon_kms_refresh_connectors(struct RadeonState *rs);
BOOL   radeon_kms_select_connector(struct RadeonState *rs, int i);
/* Programs PLL, CRTC timing and the output for mode m.  THIS WRITES.
 * The scanout surface (address, pitch, viewport) is set by the caller. */
BOOL   radeon_kms_set_mode(struct RadeonState *rs, const struct radeon_mode *m);
/* The monitor's EDID (bytes, 128 per block; 0 = none). */
int    radeon_kms_get_edid(const uint8 **edid);
/* TRUE if m is consistent and within the output's and monitor's limits. */
BOOL   radeon_kms_mode_valid(const struct radeon_mode *m);
BOOL   radeon_kms_dpms(struct RadeonState *rs, BOOL on);   /* 0.61: DPMS on / off */
BOOL   radeon_kms_active(void);                            /* 0.61: a mode of this driver is set */
void   radeon_kms_cancel_switch(struct RadeonState *rs); /* Abort pending Cayman route */
BOOL   radeon_kms_hpd_check(struct RadeonState *rs);      /* 0.61: TRUE = output changed */
int    radeon_kms_dig_encoder(void);                    /* 0.62: DIG of the output, -1 none */
/* Highest pixel clock of the output with its monitor, kHz (0 = unknown). */
uint32 radeon_kms_max_clock(void);

/* radeon_si_gfx.c (radeon.chip only): graphics engine of Southern Islands.
 * Loads the CP microcode, starts ring 0 (ring_bytes, a power of two >= 4 KB,
 * 256-byte aligned GPU address) and tests it.  THIS WRITES.  FALSE: the CP
 * is halted again. */
BOOL   radeon_si_gfx_init(struct RadeonState *rs, volatile uint32 *ring_cpu,
                          uint64 ring_gpu, uint32 ring_bytes, uint64 rptr_wb_gpu);
void   radeon_si_gfx_stop(struct RadeonState *rs);
/* 0.61: GPU reset after a hang (Linux si_asic_reset, soft reset only) */
BOOL   radeon_si_gfx_hung(struct RadeonState *rs);          /* a fence did not come */
uint32 radeon_si_gfx_reset_check(struct RadeonState *rs);   /* si_gpu_check_soft_reset */
uint32 radeon_si_gfx_soft_reset(struct RadeonState *rs, uint32 reset_mask); /* -> mask still busy */
BOOL   radeon_si_gfx_restart(struct RadeonState *rs);       /* gpu_init, RLC, CP, ring test */
BOOL   radeon_si_gfx_2d_restart(struct RadeonState *rs);    /* 2D state, fences completed */
/* 2D drawing with the 3D engine (after radeon_si_gfx_init): shader block
 * (256-byte aligned, 0x500 bytes), fence dword, test block (2 KB, 256-byte
 * aligned).  Runs a self-test; FALSE: no drawing.  The drawing calls wait
 * until the engine has finished; value is the pixel as a little-endian
 * dword (bytes as in memory), rop3 a ROP3 code (0xCC copy). */
BOOL   radeon_si_gfx_2d_init(struct RadeonState *rs, volatile uint8 *sh_cpu, uint64 sh_gpu,
                             volatile uint32 *fence_cpu, uint64 fence_gpu,
                             volatile uint32 *test_cpu, uint64 test_gpu);
BOOL   radeon_si_gfx_fill(struct RadeonState *rs, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                          uint32 x, uint32 y, uint32 w, uint32 h, uint32 value, uint8 rop3);
/* 1 bit per pixel (MSB first) from bits_gpu: pixel (px, py) uses bit
 * ((px + xoff) & xmask) of row ((py + yoff) & ymask); jam2: foreground /
 * background, else only set bits are written (fg; rop3 0x55 inverts). */
BOOL   radeon_si_gfx_mono(struct RadeonState *rs, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                          uint32 x, uint32 y, uint32 w, uint32 h,
                          uint64 bits_gpu, uint32 stride, int32 xoff, int32 yoff,
                          uint32 xmask, uint32 ymask, BOOL invert, BOOL jam2,
                          uint32 fg, uint32 bg, uint8 rop3);
/* Porter-Duff composite (graphics.library CompositeTags operators 0..14) of a
 * 32 bit source into a 32 bit destination, both in card memory.  src_sel:
 * byte index of R,G,B,A of the source format; dst_swap: byte order of the
 * destination (0 RGBA, 1 BGRA, 2 ABGR, 3 ARGB).  Source position of the
 * destination pixel (px + 0.5, py + 0.5) is (px+.5)*step + off, clamped to
 * the columns sx0..sx1 and rows sy0..sy1; alpha = pixel alpha * ka + kb;
 * dst_alpha: the destination alpha counts (else 1).  FALSE: not done. */
BOOL   radeon_si_gfx_composite(struct RadeonState *rs, uint32 op,
                               uint64 src_gpu, uint32 src_pitch, const uint8 *src_sel,
                               uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                               uint32 dx, uint32 dy, uint32 w, uint32 h,
                               float stepx, float stepy, float offx, float offy,
                               uint32 sx0, uint32 sx1, uint32 sy0, uint32 sy1,
                               float ka, float kb, BOOL bilinear, BOOL dst_alpha);
BOOL   radeon_si_gfx_composite_ok(struct RadeonState *rs);   /* self-test passed */
/* 0.49: composite with a parameter block (source alpha mask, solid colour,
 * colour-1 modulation); words 0..15 from radeon_si_gfx_composite_words */
/* 0.52: command buffers of a client (radeon.chip's RM resource) */
BOOL   radeon_si_gfx_client_ib(struct RadeonState *rs, uint64 ib_gpu, uint32 ndw, uint32 *seq);
BOOL   radeon_si_gfx_client_ib_mode(struct RadeonState *rs, uint64 ib_gpu, uint32 ndw, uint32 *seq, BOOL defer_2d);
BOOL   radeon_si_gfx_seq_done(struct RadeonState *rs, uint32 seq);
BOOL   radeon_si_gfx_seq_wait(struct RadeonState *rs, uint32 seq);
BOOL   radeon_si_gfx_composite_mask_ok(struct RadeonState *rs);
void   radeon_si_gfx_composite_words(uint32 *wd, uint32 op,
                                     uint64 src_gpu, uint32 src_pitch, const uint8 *src_sel,
                                     BOOL src_none,
                                     uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                                     float stepx, float stepy, float offx, float offy,
                                     uint32 sx0, uint32 sx1, uint32 sy0, uint32 sy1,
                                     float ka, float kb, BOOL dst_alpha);
BOOL   radeon_si_gfx_composite_m(struct RadeonState *rs, uint32 op, const uint32 *blk,
                                 volatile uint32 *blk_cpu, uint64 blk_gpu,
                                 uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                                 uint32 dx, uint32 dy, uint32 w, uint32 h);
/* 0.58: composite with a general affine source mapping (vertex arrays,
 * triangles of any orientation with an edge test), nearest or bilinear,
 * mask, solid colour, colour-1 modulation, SrcAlpha and DestAlpha in one
 * shader (tools/shaders/gen_composite_t.py).  The 48-word parameter
 * blocks are written by the CPU into the staging area first
 * (radeon_si_gfx_compt_words, then radeon_si_gfx_compt_written once for
 * all of them), then one draw per block. */
struct radeon_compt {
    uint32 op;
    uint64 src_gpu;  uint32 src_pitch;  uint8 src_sel[4];  BOOL src_none;
    uint64 mask_gpu; uint32 mask_pitch, mask_bpp, mask_w3;  BOOL mask;
    int32  mdx, mdy; uint32 mask_lc, mask_lr;
    uint64 dst_gpu;  uint32 dst_pitch, dst_swap;  BOOL dst_alpha;
    float  m[6];                        /* sx = m0 px + m1 py + m2, sy = m3 px + m4 py + m5 */
    uint32 sx0, sx1, sy0, sy1;          /* source clamp */
    float  ka, kb, kd, kdb, km;
    float  mul[4], add[4];              /* R,G,B,A */
    BOOL   bilinear;
    BOOL   edges;  float e[9];  uint32 incl;   /* inclusive edges: bits 0..2 */
};
BOOL   radeon_si_gfx_compt_ok(struct RadeonState *rs);
/* 0.59: COMPFLAG_IgnoreDestAlpha for the next composite draws: the alpha
 * channel of the destination is not written; FALSE if that failed its self-test */
BOOL   radeon_si_gfx_composite_keep_alpha(struct RadeonState *rs, BOOL keep);
BOOL   radeon_si_gfx_compt_tri(struct radeon_compt *c, const float *v);   /* 3 x (x, y, s, t) */
void   radeon_si_gfx_compt_words(uint32 *wd, const struct radeon_compt *c);
void   radeon_si_gfx_compt_written(struct RadeonState *rs, volatile uint32 *last_word);
BOOL   radeon_si_gfx_composite_t(struct RadeonState *rs, uint64 blk_gpu, BOOL kill,
                                 uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                                 uint32 dx, uint32 dy, uint32 w, uint32 h,
                                 uint64 src_lo, uint64 src_hi);
void   radeon_si_gfx_measure(struct RadeonState *rs, uint64 area_gpu);
/* 0.45: pitch series over all fill/copy paths (scratch area, synchronous);
 * returns bit 0 pixel shader wrong for some bpp, bit 1 compute wrong,
 * bit 2 CP DMA wrong.  Then pixel shader against compute timed. */
uint32 radeon_si_gfx_series(struct RadeonState *rs, volatile uint32 *cpu, uint64 gpu);
void   radeon_si_gfx_choose_paths(struct RadeonState *rs, uint64 area_gpu);
/* 0.46: the fence elsewhere (main memory over the GART); inval drops the
 * CPU's cached copy of the fence before each read */
BOOL   radeon_si_gfx_move_fence(struct RadeonState *rs, volatile uint32 *cpu, uint64 gpu,
                                BOOL in_ram, void (*inval)(volatile void *p));

/* radeon_si_gart.c (radeon.chip only): GART = VM context 0, page table in VRAM */
BOOL   radeon_si_gart_enable(const struct RadeonState *rs, volatile uint32 *table_cpu,
                             uint64 table_gpu, uint32 pages, uint64 dummy_gpu, uint64 *start_out);
void   radeon_si_gart_disable(const struct RadeonState *rs);
void   radeon_si_gart_flush(const struct RadeonState *rs);
void   radeon_si_gart_reprogram(const struct RadeonState *rs);   /* 0.61: after a GPU reset */
void   radeon_si_gart_map(uint32 page, uint64 bus);
void   radeon_si_gart_unmap(uint32 page);
BOOL   radeon_si_gart_on(void);
void   radeon_si_gart_quiesce(const struct RadeonState *rs, uint64 table_gpu);
/* async: drawing calls return without waiting (each still ends with a
 * fence); radeon_si_gfx_sync waits for all of it.  FALSE: engine hung. */
void   radeon_si_gfx_set_async(struct RadeonState *rs, BOOL on);
/* Operations are written into the ring at once, but the engine is only
 * started (doorbell + fence with cache flush) for every batch, when
 * somebody waits (radeon_si_gfx_sync) or when the trailing flush asks for
 * it (radeon_si_gfx_flush).  radeon_si_gfx_pending: draws not started yet.
 * radeon_si_gfx_touch: the CPU or the DMA engine changed card memory the
 * 3D engine may read: the next operation invalidates its caches. */
BOOL   radeon_si_gfx_flush(struct RadeonState *rs, BOOL trailing);
void   radeon_si_gfx_set_batch(struct RadeonState *rs, uint32 n);   /* draws per start; 1 = each */
uint32 radeon_si_gfx_pending(struct RadeonState *rs);
void   radeon_si_gfx_touch(struct RadeonState *rs);
/* every step counted on its own (see rchip_accel_stats) */
struct radeon_gfx_stats {
    uint32 ops;
    uint32 barrier_emit, barrier_skip;      /* PS flush + surface sync before a draw  */
    uint32 cb_emit, cb_skip;                /* colour buffer / ROP state              */
    uint32 ps_emit, ps_skip;                /* pixel shader pointers                  */
    uint32 fences, doorbells;               /* fence with cache flush, write pointer  */
    uint32 rptr_reads, rptr_cached;         /* ring space: register read / cached     */
    uint32 sync_calls, sync_idle, sync_waits;
    uint32 forced, trailing;                /* flushes: ring full / trailing flush    */
    uint32 cs_ops;                          /* fills/copies done by compute (0.45)    */
    uint32 fence_lost;                      /* fence in main memory not written (0.48) */
    uint32 fence_late;                      /* ... but there on the second read (0.60h) */
    uint32 client_ibs;                      /* command buffers of the RM client (0.52) */
    uint32 restores, restore_max_dw, restore_overrun; /* deferred 2D state restores (0.65) */
    uint64 t_begin, t_emit, t_finish, t_wait;   /* ticks: space+barrier, state+draw, fence+doorbell, waiting */
};
void   radeon_si_gfx_get_stats(struct RadeonState *rs, struct radeon_gfx_stats *out, BOOL reset);
BOOL   radeon_si_gfx_sync(struct RadeonState *rs);
BOOL   radeon_si_gfx_cpcopy(struct RadeonState *rs, uint64 src_gpu, uint32 src_pitch,
                            uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                            uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h);
BOOL   radeon_si_gfx_copy(struct RadeonState *rs, uint64 src_gpu, uint32 src_pitch,
                          uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                          uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h,
                          uint8 rop3);

/* ---- radeon_dump.c ---------------------------------------------------- */
void   radeon_dump_state(const struct RadeonState *rs);

/* ---- radeon_probe.c --------------------------------------------------- */
BOOL   radeon_card_posted(struct RadeonState *rs);
BOOL   radeon_read_vram_size(struct RadeonState *rs);
BOOL   radeon_hw_setup_regs(struct RadeonState *rs, enum radeon_family chip_override,
                            BOOL *unsupported);
BOOL   radeon_hw_probe(struct RadeonState *rs, uint16 want_device,
                       const char *rom_path, enum radeon_family chip_override);

#endif /* RADEON_HW_H */
