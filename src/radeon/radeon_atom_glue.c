/*
 * radeon_atom_glue.c -- binds Linux's atom.c (the AtomBIOS interpreter,
 * third_party/atom/) to this driver.
 *
 * Built in two modes:
 *   without -DRADEON_HAVE_ATOM : stubs that say "atom.c not in this build".
 *   with    -DRADEON_HAVE_ATOM : real glue (make -f Makefile.radeon ATOM=1).
 *
 * Mirrors Linux radeon_atombios_init() / radeon_atombios_fini()
 * (radeon_device.c) and the accessors it installs:
 *   reg   cail_reg_read/write    RREG32/WREG32(reg * 4), with the
 *                                MM_INDEX/MM_DATA path beyond the BAR
 *                                (rad_rreg32/rad_wreg32)
 *   ioreg cail_ioreg_read/write  always the MMIO accessors -- Linux's own
 *                                fallback ("Unable to find PCI I/O BAR;
 *                                using MMIO for ATOM IIO").  On AmigaOS the
 *                                I/O BAR is reported as a PCI port number
 *                                (seen: BAR4 base 0x00002000 on a Pitcairn
 *                                in an AmigaOne), not as a CPU address, so
 *                                it cannot be accessed like memory.
 *   pll   rdev->pll_rreg/wreg    r100_pll_rreg/wreg for chips <= R580,
 *                                invalid from R600 on
 *   mc    rdev->mc_rreg/wreg     rv515_mc_rreg/wreg for RV515..R580,
 *                                invalid from R600 on
 * "Invalid" is radeon_invalid_rreg/wreg in Linux (DRM_ERROR + BUG_ON);
 * here it is logged and counted, so a failing table shows why.
 *
 * Nothing here writes to the GPU unless radeon_atom_asic_init() is called;
 * radeon_atom_setup() only parses the ROM and allocates memory.
 */
#include "radeon/radeon_hw.h"

#ifndef RADEON_HAVE_ATOM

BOOL radeon_atom_available(void) { return FALSE; }
BOOL radeon_atom_setup(struct RadeonState *rs)
{ (void)rs; DRAD("atom.c not in this build (make ATOM=1)"); return FALSE; }
BOOL radeon_atom_asic_init(struct RadeonState *rs)
{ (void)rs; DRAD("atom.c not in this build (make ATOM=1)"); return FALSE; }
void radeon_atom_teardown(struct RadeonState *rs) { (void)rs; }
BOOL radeon_atom_ref_clock(struct RadeonState *rs, uint32 *khz)
{ (void)rs; (void)khz; return FALSE; }
BOOL radeon_atom_raise_clocks(struct RadeonState *rs)
{ (void)rs; DRAD("clock: this build has no ATOM (make ATOM=1): engine clock stays at the boot value"); return FALSE; }
BOOL radeon_atom_sclk_fallback(struct RadeonState *rs) { (void)rs; return FALSE; }

#else /* RADEON_HAVE_ATOM */

#include "radeon/radeon_kpi.h"
#include "radeon.h"             /* shim: struct radeon_device */
#include "atom.h"
#include "pptable.h"
#include "radeon/radeon_golden.h"

BOOL radeon_time_open(struct ExecIFace *IExec);
void radeon_time_close(void);

static struct radeon_device g_rdev;
static struct drm_device    g_atom_dev;
static struct card_info    *g_atom_card;

static struct RadeonState *rs_of(struct card_info *info)
{ return ((struct radeon_device *)info->dev->dev_private)->rs; }

/* ---- MMIO registers (cail_reg_*) */
static uint32_t cb_reg_read(struct card_info *info, uint32_t reg)
{ return rad_rreg32(rs_of(info), reg * 4); }

static void cb_reg_write(struct card_info *info, uint32_t reg, uint32_t val)
{ rad_wreg32(rs_of(info), reg * 4, val); }

/* ---- PLL (r100_pll_rreg/wreg; Linux installs them for family <= R580).
 * The PLL errata workarounds in Linux only apply to R100..R300-class
 * chips (r100_errata/r300_errata), not to RV515 and newer. */
static uint32_t cb_pll_read(struct card_info *info, uint32_t reg)
{
    struct RadeonState *rs = rs_of(info);
    if (rs->chip > CHIP_R580) {
        rs->atom_unhandled_io++;
        DRAD("ATOM PLL read 0x%lx: no PLL port on this chip (Linux: invalid)", (unsigned long)reg);
        return 0;
    }
    rad_wreg8(rs, RAD_REG_CLOCK_CNTL_INDEX, (uint8)(reg & 0x3f));
    return rad_rreg32(rs, RAD_REG_CLOCK_CNTL_DATA);
}
static void cb_pll_write(struct card_info *info, uint32_t reg, uint32_t val)
{
    struct RadeonState *rs = rs_of(info);
    if (rs->chip > CHIP_R580) {
        rs->atom_unhandled_io++;
        DRAD("ATOM PLL write 0x%lx: no PLL port on this chip (Linux: invalid)", (unsigned long)reg);
        return;
    }
    rad_wreg8(rs, RAD_REG_CLOCK_CNTL_INDEX, (uint8)((reg & 0x3f) | RAD_PLL_WR_EN));
    rad_wreg32(rs, RAD_REG_CLOCK_CNTL_DATA, val);
}

/* ---- MC (rv515_mc_rreg/wreg; Linux installs them for RV515..R580). */
static uint32_t cb_mc_read(struct card_info *info, uint32_t reg)
{
    struct RadeonState *rs = rs_of(info);
    if (rs->chip < CHIP_RV515 || rs->chip > CHIP_R580) {
        rs->atom_unhandled_io++;
        DRAD("ATOM MC read 0x%lx: no MC port on this chip (Linux: invalid)", (unsigned long)reg);
        return 0;
    }
    rad_wreg32(rs, RAD_REG_RV515_MC_IND_INDEX, 0x7f0000u | (reg & 0xffffu));
    uint32 r = rad_rreg32(rs, RAD_REG_RV515_MC_IND_DATA);
    rad_wreg32(rs, RAD_REG_RV515_MC_IND_INDEX, 0);
    return r;
}
static void cb_mc_write(struct card_info *info, uint32_t reg, uint32_t val)
{
    struct RadeonState *rs = rs_of(info);
    if (rs->chip < CHIP_RV515 || rs->chip > CHIP_R580) {
        rs->atom_unhandled_io++;
        DRAD("ATOM MC write 0x%lx: no MC port on this chip (Linux: invalid)", (unsigned long)reg);
        return;
    }
    rad_wreg32(rs, RAD_REG_RV515_MC_IND_INDEX, 0xff0000u | (reg & 0xffffu));
    rad_wreg32(rs, RAD_REG_RV515_MC_IND_DATA, val);
    rad_wreg32(rs, RAD_REG_RV515_MC_IND_INDEX, 0);
}

BOOL radeon_atom_available(void) { return TRUE; }

BOOL radeon_atom_setup(struct RadeonState *rs)
{
    if (rs->bios_kind != RADEON_BIOS_ATOM || !rs->rom) {
        DRAD("no ATOM BIOS image loaded");
        return FALSE;
    }
    if (rs->atom) return TRUE;

    g_radeon_iexec = rs->IExec;

    /* Parsing needs no clock.  Running tables does (delays, and the 5 s
     * loop guard in atom.c watches jiffies): the PowerPC time base, which
     * needs no device and so also works in HardwareInit (radeon_time.c). */
    g_rdev.family = rs->chip;
    g_rdev.rs     = rs;
    g_atom_dev.dev_private = &g_rdev;

    g_atom_card = (struct card_info *)radeon_kzalloc(sizeof(*g_atom_card));
    if (!g_atom_card) return FALSE;
    g_atom_card->dev       = &g_atom_dev;
    g_atom_card->reg_read  = cb_reg_read;
    g_atom_card->reg_write = cb_reg_write;
    /* ATOM IIO over MMIO, see the header comment */
    g_atom_card->ioreg_read  = cb_reg_read;
    g_atom_card->ioreg_write = cb_reg_write;
    g_atom_card->mc_read   = cb_mc_read;
    g_atom_card->mc_write  = cb_mc_write;
    g_atom_card->pll_read  = cb_pll_read;
    g_atom_card->pll_write = cb_pll_write;

    rs->atom = atom_parse(g_atom_card, rs->rom);
    if (!rs->atom) {
        DRAD("atom_parse failed");
        radeon_kfree(g_atom_card); g_atom_card = NULL;
        return FALSE;
    }
    mutex_init(&rs->atom->mutex);
    mutex_init(&rs->atom->scratch_mutex);

    /* Linux radeon_atombios_init() also calls
     * radeon_atom_initialize_bios_scratch_regs() here.  That one WRITES
     * GPU registers, so it is done in radeon_atom_asic_init(), before
     * ASIC_Init, which keeps this function read-only.
     * atom_allocate_fb_scratch() only allocates memory. */
    if (atom_allocate_fb_scratch(rs->atom) != 0)
        DRAD("ATOM scratch allocation failed (tables using FB scratch will fail)");

    if (!radeon_time_open(rs->IExec))
        DRAD("no time base: ATOM tables cannot run");
    DRAD("ATOM tables parsed, IIO via MMIO");
    return TRUE;
}

/* Linux radeon_atom_initialize_bios_scratch_regs() (radeon_atombios.c).
 * Registers: r600_reg.h R600_BIOS_2/6_SCRATCH 0x172c/0x173c,
 * radeon_reg.h RADEON_BIOS_2/6_SCRATCH 0x0018/0x0028.  THIS WRITES. */
#define RAD_REG_R600_BIOS_2_SCRATCH   0x172c
#define RAD_REG_R600_BIOS_6_SCRATCH   0x173c
#define RAD_REG_RADEON_BIOS_2_SCRATCH 0x0018
#define RAD_REG_RADEON_BIOS_6_SCRATCH 0x0028

static void radeon_atom_init_bios_scratch(struct RadeonState *rs)
{
    uint32 r2 = (rs->chip >= CHIP_R600) ? RAD_REG_R600_BIOS_2_SCRATCH
                                        : RAD_REG_RADEON_BIOS_2_SCRATCH;
    uint32 r6 = (rs->chip >= CHIP_R600) ? RAD_REG_R600_BIOS_6_SCRATCH
                                        : RAD_REG_RADEON_BIOS_6_SCRATCH;
    uint32 s2 = rad_rreg32(rs, r2);
    uint32 s6 = rad_rreg32(rs, r6);

    s2 &= ~(uint32)ATOM_S2_VRI_BRIGHT_ENABLE;          /* bios controls backlight */
    s6 |= (uint32)ATOM_S6_ACC_BLOCK_DISPLAY_SWITCH;    /* bios: no mode switching */
    if (rs->chip >= CHIP_CEDAR)                        /* ASIC_IS_DCE4 */
        s2 &= ~(uint32)ATOM_S2_DEVICE_DPMS_STATE;      /* clear vbios dpms state */

    rad_wreg32(rs, r2, s2);
    rad_wreg32(rs, r6, s6);
}

/* Runs the ASIC_Init master table.  THIS WRITES TO THE GPU.
 * Linux radeon_device_init(): atom_asic_init() when !radeon_card_posted(). */
BOOL radeon_atom_asic_init(struct RadeonState *rs)
{
    if (!rs->atom) { DRAD("ATOM not set up"); return FALSE; }
    if (rs->shared) {
        DRAD("card is in use by another driver: not running ASIC_Init");
        return FALSE;
    }
    if (!radeon_time_open(rs->IExec)) {
        DRAD("ASIC_Init needs a time base (delays, 5 s loop guard in atom.c)");
        return FALSE;
    }
    rs->atom_unhandled_io = 0;
    radeon_atom_init_bios_scratch(rs);
    DRAD("running ASIC_Init ...");
    int r = atom_asic_init(rs->atom);
    DRAD("ASIC_Init returned %d, unhandled MC/PLL accesses: %lu",
         r, (unsigned long)rs->atom_unhandled_io);
    return (r == 0) && (rs->atom_unhandled_io == 0);
}

/* Reference clock of the SPLL from the ATOM FirmwareInfo table, in kHz
 * (radeon_atom_get_clock_info(): spll.reference_freq = usReferenceClock,
 * 10 kHz units).  Reads the BIOS image only, never the card. */
BOOL radeon_atom_ref_clock(struct RadeonState *rs, uint32 *khz)
{
    uint16 data_offset;
    uint8 frev, crev;
    int index = GetIndexIntoMasterTable(DATA, FirmwareInfo);

    if (!rs->atom || !atom_parse_data_header(rs->atom, index, NULL, &frev, &crev, &data_offset))
        return FALSE;
    ATOM_FIRMWARE_INFO *fw = (ATOM_FIRMWARE_INFO *)((u8 *)rs->atom->bios + data_offset);
    *khz = (uint32)le16_to_cpu(fw->usReferenceClock) * 10;
    return *khz != 0;
}


/* ---- engine clock ------------------------------------------------------
 * The card boots in its lowest state (SCLK 150 MHz on this Pitcairn); the
 * old RadeonHD.chip runs it at 850 MHz (radeon_probe --hw on both, 0.35
 * data).  Linux radeon_pm (no DPM) does the same in radeon_pm_resume(): the
 * default engine clock of the VBIOS FirmwareInfo goes to the SetEngineClock
 * command table (radeon_atom_set_engine_clock(): ulTargetEngineClock in
 * 10 kHz units).  Done in steps with a read-back of the SPLL after each,
 * because the supply voltage is not touched here: on any doubt the start
 * clock is restored.  THIS WRITES TO THE GPU. */
#define SPLL_F1  0x600
#define SPLL_F3  0x608

static uint32 sclk_now(struct RadeonState *rs, uint32 ref)
{
    return radeon_si_sclk_khz(ref, rad_rreg32(rs, SPLL_F1), rad_rreg32(rs, SPLL_F3));
}

/* Sets the clock; TRUE when the SPLL then reads within 3 % of the target. */
static BOOL sclk_step(struct RadeonState *rs, uint32 ref, uint32 khz)
{
    uint32_t args[16];
    int index = GetIndexIntoMasterTable(COMMAND, SetEngineClock), i;
    uint8 frev, crev;
    uint32 now = 0;

    if (!atom_parse_cmd_header(rs->atom, index, &frev, &crev)) {
        DRAD("clock: the BIOS has no SetEngineClock table");
        return FALSE;
    }
    for (i = 0; i < 16; i++) args[i] = 0;
    args[0] = cpu_to_le32(khz / 10);
    if (atom_execute_table(rs->atom, index, args, sizeof(args)) != 0) {
        DRAD("clock: SetEngineClock table failed");
        return FALSE;
    }
    for (i = 0; i < 20; i++) {                       /* PLL lock: up to 20 ms */
        radeon_udelay(1000);
        now = sclk_now(rs, ref);
        if (now && now > khz - khz / 33 && now < khz + khz / 33) break;
        now = 0;
    }
    if (rad_rreg32(rs, 0x8010) == 0xFFFFFFFFu)       /* GRBM_STATUS gone */
        return FALSE;
    return now != 0;
}

/* ---- voltages: virtual ids (0.54) -------------------------------------
 * The PowerPlay levels of this card give VDDC as 0xFF01/0xFF02: virtual
 * voltage ids ("leakage index"), not millivolts.  The real voltage depends
 * on the chip (its leakage, what GPU-Z shows as ASIC quality) and comes
 * from the VBIOS: SetVoltage v1.3 with ATOM_GET_VOLTAGE_LEVEL returns it
 * (Linux si_get_leakage_vddc() -> radeon_atom_get_leakage_vddc_based_on_
 * leakage_idx() -> radeon_atom_get_max_vddc(), ids 0xFF01..0xFF04; a level
 * with such an id is then patched to the real value, si_parse_pplib_clock_
 * info()).  0 = unknown. */
#define LEAK_FIRST 0xff01
#define LEAK_COUNT 4
static uint16 leak_mv[LEAK_COUNT];

static uint16 atom_leakage_vddc(struct RadeonState *rs, uint16 id)
{
    uint32_t args[16];
    int index = GetIndexIntoMasterTable(COMMAND, SetVoltage), i;
    uint8 frev, crev;
    uint8 *a = (uint8 *)args;
    uint16 v;

    if (!atom_parse_cmd_header(rs->atom, index, &frev, &crev) || crev != 3)
        return 0;                                  /* Linux: only v1.3 maps an id */
    for (i = 0; i < 16; i++) args[i] = 0;
    a[0] = VOLTAGE_TYPE_VDDC;
    a[1] = ATOM_GET_VOLTAGE_LEVEL;
    a[2] = (uint8)(id & 0xff);
    a[3] = (uint8)(id >> 8);
    if (atom_execute_table(rs->atom, index, args, sizeof(args)) != 0)
        return 0;
    v = (uint16)(a[2] | (a[3] << 8));
    return (v > 0 && v <= 0xff00) ? v : 0;          /* Linux si_get_leakage_vddc() */
}

/* real VDDC of a PowerPlay value: millivolts as they are, a virtual id
 * through the table above; 0 = unknown */
static uint16 vddc_mv(uint16 v)
{
    if (v >= LEAK_FIRST && v < LEAK_FIRST + LEAK_COUNT)
        return leak_mv[v - LEAK_FIRST];
    return (v >= 0xff00) ? 0 : v;
}

/* VBIOS PowerPlay table (ATOM_PPLIB_POWERPLAYTABLE, Southern Islands
 * clock infos; Linux si_dpm.c si_parse_power_table()): the performance
 * level = the DPM level with the highest engine clock of all states --
 * what Linux and Windows run under load (1070 MHz / 1400 MHz on this card,
 * GPU-Z "Default Clock").  Voltages patched as above.  Units: clocks
 * 10 kHz, voltages mV. */
struct pp_level { uint32 sclk, mclk; uint16 vddc, vddci, vddc_raw; };

static BOOL pp_best_level(struct RadeonState *rs, struct pp_level *best, uint32 *nstates)
{
    uint16 size, data_offset;
    uint8 frev, crev;
    int index = GetIndexIntoMasterTable(DATA, PowerPlayInfo);
    u8 *base;
    ATOM_PPLIB_POWERPLAYTABLE *pt;
    uint32 st_off, ci_off, i, j, ns, esz, best_sclk = 0;
    u8 *sp, *cip;

    *nstates = 0;
    if (!atom_parse_data_header(rs->atom, index, &size, &frev, &crev, &data_offset)) return FALSE;
    base = (u8 *)rs->atom->bios + data_offset;
    pt = (ATOM_PPLIB_POWERPLAYTABLE *)base;
    st_off = le16_to_cpu(pt->usStateArrayOffset);
    ci_off = le16_to_cpu(pt->usClockInfoArrayOffset);
    if (size < sizeof(*pt) || st_off + 1 > size || ci_off + 2 > size) return FALSE;
    ns  = base[st_off];
    esz = base[ci_off + 1];                       /* ClockInfoArray.ucEntrySize */
    if (esz < sizeof(ATOM_PPLIB_SI_CLOCK_INFO) || ns == 0 || ns > 16) return FALSE;
    sp  = base + st_off + 1;
    cip = base + ci_off + 2;
    for (i = 0; i < ns; i++) {
        uint32 nl;
        if ((uint32)(sp - base) + 2 > size) return FALSE;
        nl = sp[0];                               /* ucNumDPMLevels */
        if (nl == 0 || nl > 16 || (uint32)(sp - base) + 2 + nl > size) return FALSE;
        for (j = 0; j < nl; j++) {
            uint32 ci = sp[2 + j];
            ATOM_PPLIB_SI_CLOCK_INFO *c;
            uint32 sclk, mclk;
            uint16 raw, vddci;
            if (ci_off + 2 + (ci + 1) * esz > size) return FALSE;
            c = (ATOM_PPLIB_SI_CLOCK_INFO *)(cip + ci * esz);
            sclk = (uint32)le16_to_cpu(c->usEngineClockLow) | ((uint32)c->ucEngineClockHigh << 16);
            mclk = (uint32)le16_to_cpu(c->usMemoryClockLow) | ((uint32)c->ucMemoryClockHigh << 16);
            raw = le16_to_cpu(c->usVDDC);
            vddci = le16_to_cpu(c->usVDDCI);
            if (raw >= 0xff00)
                DRAD("clock: PowerPlay state %lu level %lu: e %lu MHz, m %lu MHz, vddc %lu mV (id 0x%04lX), vddci %lu mV",
                     (unsigned long)i, (unsigned long)j, (unsigned long)(sclk / 100),
                     (unsigned long)(mclk / 100), (unsigned long)vddc_mv(raw), (unsigned long)raw,
                     (unsigned long)vddci);
            else
                DRAD("clock: PowerPlay state %lu level %lu: e %lu MHz, m %lu MHz, vddc %lu mV, vddci %lu mV",
                     (unsigned long)i, (unsigned long)j, (unsigned long)(sclk / 100),
                     (unsigned long)(mclk / 100), (unsigned long)raw, (unsigned long)vddci);
            if (sclk > best_sclk && sclk <= 150000) {
                best_sclk = sclk;
                best->sclk  = sclk;
                best->mclk  = mclk;
                best->vddc_raw = raw;
                best->vddc  = vddc_mv(raw);
                best->vddci = vddci;
            }
        }
        sp += 2 + nl;
    }
    *nstates = ns;
    return best_sclk != 0;
}

/* Linux radeon_atom_set_voltage(); 0xff01.. are virtual ids, no voltage. */
static BOOL atom_set_voltage(struct RadeonState *rs, uint8 type, uint16 level)
{
    uint32_t args[16];
    int index = GetIndexIntoMasterTable(COMMAND, SetVoltage), i;
    uint8 frev, crev;
    uint8 *a = (uint8 *)args;

    if (level == 0 || level >= 0xff01) {
        DRAD("clock: voltage type %u level 0x%x is a flag/unused, not set", (unsigned)type, (unsigned)level);
        return TRUE;
    }
    if (!atom_parse_cmd_header(rs->atom, index, &frev, &crev)) {
        DRAD("clock: the BIOS has no SetVoltage table");
        return FALSE;
    }
    for (i = 0; i < 16; i++) args[i] = 0;
    if (crev == 1) {                               /* v1: index, not mV: cannot map */
        DRAD("clock: SetVoltage table v1.1 uses voltage indices: not set");
        return FALSE;
    }
    a[0] = type;
    a[1] = (crev == 2) ? SET_ASIC_VOLTAGE_MODE_SET_VOLTAGE : ATOM_SET_VOLTAGE;
    a[2] = (uint8)(level & 0xff);                  /* usVoltageLevel, little endian */
    a[3] = (uint8)(level >> 8);
    if (atom_execute_table(rs->atom, index, args, sizeof(args)) != 0) {
        DRAD("clock: SetVoltage (type %u, %u mV) failed", (unsigned)type, (unsigned)level);
        return FALSE;
    }
    DRAD("clock: SetVoltage type %u -> %u mV (table v%u.%u)", (unsigned)type, (unsigned)level,
         (unsigned)frev, (unsigned)crev);
    return TRUE;
}

static BOOL atom_set_mclk(struct RadeonState *rs, uint32 khz)
{
    uint32_t args[16];
    int index = GetIndexIntoMasterTable(COMMAND, SetMemoryClock), i;
    uint8 frev, crev;

    if (!atom_parse_cmd_header(rs->atom, index, &frev, &crev)) {
        DRAD("clock: the BIOS has no SetMemoryClock table");
        return FALSE;
    }
    for (i = 0; i < 16; i++) args[i] = 0;
    args[0] = cpu_to_le32(khz / 10);
    if (atom_execute_table(rs->atom, index, args, sizeof(args)) != 0) {
        DRAD("clock: SetMemoryClock table failed");
        return FALSE;
    }
    return TRUE;
}

/* CPU write/read test of card memory (top 64 KB of the aperture, not yet
 * in use): after a memory clock change the memory must still hold what
 * was written.  Returns the number of wrong words. */
static uint32 vram_test(struct RadeonState *rs)
{
    volatile uint32 *p;
    uint32 i, bad = 0;
    if (!rs->vram_base || rs->vram_aperture < 0x100000)
        return 0xFFFFFFFFu;
    p = (volatile uint32 *)(rs->vram_base + rs->vram_aperture - 0x10000);
    for (i = 0; i < 0x4000; i++)
        p[i] = (i * 0x9E3779B9u) ^ (i << 7) ^ 0xA5A55A5Au;
    for (i = 0; i < 0x4000; i++)
        if (p[i] != ((i * 0x9E3779B9u) ^ (i << 7) ^ 0xA5A55A5Au))
            bad++;
    for (i = 0; i < 0x4000; i++)
        p[i] = ~((i * 0x9E3779B9u) ^ (i << 7) ^ 0xA5A55A5Au);
    for (i = 0; i < 0x4000; i++)
        if (p[i] != ~((i * 0x9E3779B9u) ^ (i << 7) ^ 0xA5A55A5Au))
            bad++;
    return bad;
}

static uint32 mclk_now(struct RadeonState *rs, uint32 ref)
{
    return radeon_si_mclk_khz(ref, rad_rreg32(rs, 0x2bb8), rad_rreg32(rs, 0x2bc0));
}

/* Memory clock to khz with the SetMemoryClock table; TRUE when the MPLL
 * changed and card memory passes the test afterwards. */
static BOOL mclk_try(struct RadeonState *rs, uint32 ref, uint32 khz)
{
    uint32 m1_before = rad_rreg32(rs, 0x2bb8), m1, bad;
    if (!atom_set_mclk(rs, khz))
        return FALSE;
    radeon_udelay(3000);
    m1 = rad_rreg32(rs, 0x2bb8);
    if (rad_rreg32(rs, 0x8010) == 0xFFFFFFFFu) {
        DRAD("clock: SetMemoryClock %lu MHz: registers no longer readable", (unsigned long)(khz / 1000));
        return FALSE;
    }
    if (m1 == m1_before) {
        DRAD("clock: SetMemoryClock %lu MHz: memory PLL unchanged (MPLL_FUNC_CNTL_1 0x%08lx)",
             (unsigned long)(khz / 1000), (unsigned long)m1);
        return FALSE;
    }
    bad = vram_test(rs);
    DRAD("clock: SetMemoryClock %lu MHz: MPLL_FUNC_CNTL_1 0x%08lx -> 0x%08lx, AD 0x%08lx, "
         "MCLK_PWRMGT_CNTL 0x%08lx = %lu MHz; card memory test: %lu of 32768 words wrong",
         (unsigned long)(khz / 1000), (unsigned long)m1_before, (unsigned long)m1,
         (unsigned long)rad_rreg32(rs, 0x2bc0), (unsigned long)rad_rreg32(rs, 0x2ba0),
         (unsigned long)(mclk_now(rs, ref) / 1000), (unsigned long)bad);
    return bad == 0;
}

/* Clocks and voltages from the VBIOS, as Linux/Windows take them (0.54).
 *  1. memory controller sequencer microcode (radeon_si_mc_load_microcode),
 *     MC_SEQ_PMG_PG_HWCNTL golden value first -- RadeonHD.chip sets no
 *     clocks without the microcode either;
 *  2. leakage voltages 0xFF01..0xFF04 -> mV (SetVoltage v1.3);
 *  3. PowerPlay performance level (highest engine clock): VDDC (real mV),
 *     VDDCI, then the engine clock in steps, then the memory clock --
 *     RadeonHD.chip's order (SetVoltage VDDC, VDDCI, SetEngineClock,
 *     SetMemoryClock);
 *  4. memory clock checked: MPLL changed and card memory holds a test
 *     pattern, else back to the boot clock.
 * Without a real VDDC for the level (no v1.3 table, id not resolved,
 * outside 800..1300 mV) the engine clock stays at 850 MHz as before 0.54:
 * 1070 MHz at the boot voltage stopped the CP in 0.38.  If the CP does not
 * start at the PowerPlay clock, rchip_gfx_init() goes back to 850 MHz
 * (radeon_atom_sclk_fallback) and tries again.  THIS WRITES TO THE GPU. */
BOOL radeon_atom_raise_clocks(struct RadeonState *rs)
{
    uint16 data_offset;
    uint8 frev, crev;
    uint32 ref, start, target, steps[4], n = 0, k, i, nstates, def_sclk, def_mclk, max_sclk, max_mclk;
    uint32 boot_vddc = 0;
    struct pp_level lv;
    BOOL have_lv, use_pp = FALSE;
    int mc, index = GetIndexIntoMasterTable(DATA, FirmwareInfo);

    rs->clk_sclk_khz = 0;
    memset(&rs->clk, 0, sizeof(rs->clk));
    DRAD("clock: clocks and voltages from the VBIOS (atom %s, shared %d, chip %d)",
         rs->atom ? "yes" : "NO", (int)rs->shared, (int)rs->chip);
    if (!rs->atom || rs->shared || rs->chip < CHIP_TAHITI || rs->chip > CHIP_HAINAN) {
        DRAD("clock: not done (needs ATOM, no shared mode, Southern Islands)");
        return FALSE;
    }
    if (!radeon_atom_ref_clock(rs, &ref)) { DRAD("clock: no reference clock in the BIOS, clock left as it is"); return FALSE; }
    start = sclk_now(rs, ref);
    if (!start) { DRAD("clock: SPLL not readable, clock left as it is"); return FALSE; }
    if (!atom_parse_data_header(rs->atom, index, NULL, &frev, &crev, &data_offset)) {
        DRAD("clock: no FirmwareInfo table in the BIOS, clock left as it is");
        return FALSE;
    }
    {
        u8 *fwb = (u8 *)rs->atom->bios + data_offset;
        ATOM_FIRMWARE_INFO *fw = (ATOM_FIRMWARE_INFO *)fwb;
        def_sclk = le32_to_cpu(fw->ulDefaultEngineClock);
        def_mclk = le32_to_cpu(fw->ulDefaultMemoryClock);
        /* 0.58: ulASICMaxEngineClock / ulASICMaxMemoryClock exist only in
         * FirmwareInfo v1.x; from v2.1 on those places hold
         * ulBinaryAlteredInfo and ulDefaultDispEngineClkFreq (atombios.h) --
         * up to 0.57 the display engine clock (600 MHz) was shown as
         * "ASIC max. memory clock".  v2.x has no ASIC maximum: 0. */
        max_sclk = frev == 1 ? le32_to_cpu(fw->ulASICMaxEngineClock) : 0;
        max_mclk = frev == 1 ? le32_to_cpu(fw->ulASICMaxMemoryClock) : 0;
        if (frev == 2 && crev >= 2)
            boot_vddc = le16_to_cpu(((ATOM_FIRMWARE_INFO_V2_2 *)fwb)->usBootUpVDDCVoltage);
        else if (frev == 2)
            boot_vddc = le16_to_cpu(((ATOM_FIRMWARE_INFO_V2_1 *)fwb)->usBootUpVDDCVoltage);
        else if (frev == 1 && crev >= 4)
            boot_vddc = le16_to_cpu(((ATOM_FIRMWARE_INFO_V1_4 *)fwb)->usBootUpVDDCVoltage);
        rs->clk.flags = RADEON_CLK_VALID;
        rs->clk.ref_khz = ref;
        rs->clk.boot_sclk = def_sclk * 10;
        rs->clk.boot_mclk = def_mclk * 10;
        rs->clk.boot_vddc = boot_vddc;
        rs->clk.max_sclk = max_sclk * 10;
        rs->clk.max_mclk = max_mclk * 10;
        rs->clk.sclk = start;
        rs->clk.mclk = def_mclk * 10;
        if (frev == 1)
            DRAD("clock: FirmwareInfo v%u.%u: boot e %lu MHz, m %lu MHz, VDDC %lu mV; ASIC max e %lu / m %lu MHz",
                 (unsigned)frev, (unsigned)crev, (unsigned long)def_sclk / 100, (unsigned long)def_mclk / 100,
                 (unsigned long)boot_vddc, (unsigned long)max_sclk / 100, (unsigned long)max_mclk / 100);
        else
            DRAD("clock: FirmwareInfo v%u.%u: boot e %lu MHz, m %lu MHz, VDDC %lu mV (no ASIC maximum in v2.x)",
                 (unsigned)frev, (unsigned)crev, (unsigned long)def_sclk / 100, (unsigned long)def_mclk / 100,
                 (unsigned long)boot_vddc);
    }

    /* 1. memory controller sequencer */
    if (radeon_golden_apply_reg(rs, 0x2ae4))
        DRAD("clock: MC_SEQ_PMG_PG_HWCNTL golden value written (0x%08lx)", (unsigned long)rad_rreg32(rs, 0x2ae4));
#ifdef RADEON_CHIP
    mc = radeon_si_mc_load_microcode(rs);
#else
    mc = -1;                                       /* radeon_probe: microcode only in radeon.chip */
#endif
    if (mc >= 0)
        rs->clk.flags |= RADEON_CLK_MC_UCODE;

    /* 2. leakage voltages */
    for (i = 0; i < LEAK_COUNT; i++) {
        leak_mv[i] = atom_leakage_vddc(rs, (uint16)(LEAK_FIRST + i));
        rs->clk.leak_mv[i] = leak_mv[i];
        if (leak_mv[i])
            DRAD("clock: VDDC id 0x%04lX = %u mV (leakage table of this chip)",
                 (unsigned long)(LEAK_FIRST + i), (unsigned)leak_mv[i]);
    }

    /* 3. PowerPlay performance level */
    lv.sclk = lv.mclk = 0; lv.vddc = lv.vddci = lv.vddc_raw = 0;
    have_lv = pp_best_level(rs, &lv, &nstates);
    if (have_lv) {
        rs->clk.pp_sclk = lv.sclk * 10;
        rs->clk.pp_mclk = lv.mclk * 10;
        rs->clk.pp_vddc = lv.vddc;
        rs->clk.pp_vddci = lv.vddci < 0xff00 ? lv.vddci : 0;
        rs->clk.pp_states = nstates;
        DRAD("clock: performance level: e %lu MHz, m %lu MHz, VDDC %u mV%s, VDDCI %u mV",
             (unsigned long)lv.sclk / 100, (unsigned long)lv.mclk / 100, (unsigned)lv.vddc,
             lv.vddc_raw >= 0xff00 ? " (from the leakage id)" : "", (unsigned)lv.vddci);
        use_pp = lv.vddc >= 800 && lv.vddc <= 1300 && lv.sclk >= 30000;
        if (!use_pp)
            DRAD("clock: no usable VDDC for that level -- engine clock stays at 850 MHz");
    }
    if (use_pp) {
        if (!atom_set_voltage(rs, SET_VOLTAGE_TYPE_ASIC_VDDC, lv.vddc)) {
            DRAD("clock: VDDC not set -- engine clock stays at 850 MHz");
            use_pp = FALSE;
        } else {
            rs->clk.vddc = lv.vddc;
            rs->clk.flags |= RADEON_CLK_VDDC_SET;
        }
    }
    if (use_pp)
        rs->clk.flags |= RADEON_CLK_PP;
    if (have_lv && lv.vddci && lv.vddci < 0xff00 &&
        atom_set_voltage(rs, SET_VOLTAGE_TYPE_ASIC_VDDCI, lv.vddci)) {
        rs->clk.vddci = lv.vddci;
        rs->clk.flags |= RADEON_CLK_VDDCI_SET;
    }

    if (use_pp)
        target = lv.sclk * 10;
    else {
        target = def_sclk * 10;
        if (target < 300000 || target > 900000)
            target = 850000;                       /* RadeonHD.chip's engine clock here */
    }
    DRAD("clock: engine clock now %lu kHz, target %lu kHz (%s), reference %lu kHz",
         (unsigned long)start, (unsigned long)target, use_pp ? "PowerPlay performance level" : "850 MHz",
         (unsigned long)ref);
    if (start < target - target / 33) {
        static const uint32 mid[3] = { 300000, 500000, 700000 };
        for (i = 0; i < 3; i++)
            if (mid[i] > start + start / 10 && mid[i] < target - target / 10) steps[n++] = mid[i];
        steps[n++] = target;
        for (k = 0; k < n; k++) {
            if (!sclk_step(rs, ref, steps[k])) {
                DRAD("clock: step to %lu MHz failed (SPLL reads %lu kHz) -- back to %lu MHz",
                     (unsigned long)(steps[k] / 1000), (unsigned long)sclk_now(rs, ref),
                     (unsigned long)(start / 1000));
                sclk_step(rs, ref, start);
                return FALSE;
            }
        }
        DRAD("clock: engine clock %lu -> %lu MHz (SetEngineClock, %lu step(s))",
             (unsigned long)(start / 1000), (unsigned long)(sclk_now(rs, ref) / 1000), (unsigned long)n);
    }
    rs->clk_sclk_khz = sclk_now(rs, ref);
    rs->clk.sclk = rs->clk_sclk_khz;

    /* 4. memory clock */
    {
        uint32 boot_khz = def_mclk * 10, bad0 = vram_test(rs);
        BOOL ok = FALSE;
        DRAD("clock: memory clock now %lu MHz (MPLL), card memory test before: %lu of 32768 words wrong",
             (unsigned long)(mclk_now(rs, ref) / 1000), (unsigned long)bad0);
        if (mc < 0)
            DRAD("clock: memory controller sequencer not running -- memory clock stays at %lu MHz",
                 (unsigned long)(boot_khz / 1000));
        else if (bad0)
            DRAD("clock: card memory test fails at the boot clock -- memory clock not changed");
        else if (!have_lv || !lv.mclk)
            DRAD("clock: no PowerPlay memory clock -- memory clock not changed");
        else {
            ok = mclk_try(rs, ref, lv.mclk * 10);
            if (!ok && rad_rreg32(rs, 0x2bb8) != 0xFFFFFFFFu) {
                /* back to the boot clock if the PLL moved but memory failed */
                if (vram_test(rs)) {
                    atom_set_mclk(rs, boot_khz);
                    radeon_udelay(3000);
                    DRAD("clock: back to %lu MHz: MPLL_FUNC_CNTL_1 0x%08lx, card memory test %lu wrong",
                         (unsigned long)(boot_khz / 1000), (unsigned long)rad_rreg32(rs, 0x2bb8),
                         (unsigned long)vram_test(rs));
                }
            }
        }
        if (ok) {
            rs->clk.mclk = lv.mclk * 10;
            rs->clk.flags |= RADEON_CLK_MCLK_RAISED;
        }
        DRAD("clock: result: engine %lu MHz, memory %lu MHz (%s)",
             (unsigned long)(sclk_now(rs, ref) / 1000), (unsigned long)(mclk_now(rs, ref) / 1000),
             ok ? "PowerPlay performance level" : "boot clock");
    }
    return TRUE;
}

/* 0.54: the CP did not start at the PowerPlay engine clock: back to the
 * 850 MHz every version before ran with.  THIS WRITES TO THE GPU. */
BOOL radeon_atom_sclk_fallback(struct RadeonState *rs)
{
    uint32 ref;
    if (!rs->atom || rs->shared || rs->clk_sclk_khz <= 880000 || !radeon_atom_ref_clock(rs, &ref))
        return FALSE;
    BOOL ok = sclk_step(rs, ref, 850000);
    DRAD("clock: engine clock back to 850 MHz: %s (SPLL %lu kHz)", ok ? "done" : "FAILED",
         (unsigned long)sclk_now(rs, ref));
    if (ok) {
        rs->clk_sclk_khz = sclk_now(rs, ref);
        rs->clk.sclk = rs->clk_sclk_khz;
        rs->clk.flags &= ~RADEON_CLK_PP;
    }
    return ok;
}

/* Linux radeon_atombios_fini() frees scratch and iio itself; atom_destroy()
 * only frees iio and the context. */
void radeon_atom_teardown(struct RadeonState *rs)
{
    if (rs->atom) {
        if (rs->atom->scratch) { radeon_kfree(rs->atom->scratch); rs->atom->scratch = NULL; }
        atom_destroy(rs->atom);
        rs->atom = NULL;
    }
    if (g_atom_card) { radeon_kfree(g_atom_card); g_atom_card = NULL; }
    radeon_time_close();
}

#endif /* RADEON_HAVE_ATOM */
