/*
 * radeon_report.c -- "radeon_probe --hw": what the card is really running at,
 * read-only.  Clocks (SPLL, MPLL), power state, temperature, activity,
 * memory configuration, tiling table against Linux, PCIe link.
 *
 * Safety (this runs against a card another driver is using):
 *   - only direct reads inside the register BAR (rad_rreg32 clamps to the
 *     mapped size); no register is written, no indexed/indirect register
 *     (SMC_IND, PCIE_INDEX, GRBM_GFX_INDEX) is touched, ATOM tables are not
 *     executed;
 *   - no loop waits for hardware; the PCI capability walk is bounded;
 *   - a register that reads back all-ones is reported as "not readable".
 *
 * The offsets below are Southern Islands' (sid.h).  13 of them differ on
 * Northern Islands (nid.h/evergreend.h); Barts, Turks, Caicos and Cayman get
 * rep_ni() with their own offsets, other families no clock/power/thermal decode.
 *
 * Register offsets and fields: Linux drivers/gpu/drm/radeon sid.h (same
 * values in amdgpu gfx_6_0/gmc_6_0), formulas from radeon si_dpm.c
 * (si_calculate_sclk_params, si_get_temperature) and amdgpu si.c
 * (si_get_xclk, si_mc_init).  Where a value cannot be decoded without the
 * SMC firmware (memory clock), the raw fields are printed and nothing is
 * guessed.
 */
#include <proto/exec.h>
#include "radeon/radeon_hw.h"
#include "radeon/radeon_cayman_tiling.h"
#include "rchip/rchip_info.h"

#define R(r) rad_rreg32(rs, (r))
#define DEAD 0xFFFFFFFFu

/* ---- registers (byte offsets) */
#define CG_SPLL_FUNC_CNTL      0x600
#define CG_SPLL_FUNC_CNTL_2    0x604
#define CG_SPLL_FUNC_CNTL_3    0x608
#define CG_SPLL_FUNC_CNTL_4    0x60c
#define SPLL_STATUS            0x614
#define SPLL_CNTL_MODE         0x618
#define CG_CLKPIN_CNTL         0x660
#define CG_CLKPIN_CNTL_2       0x664
#define CG_MULT_THERMAL_STATUS 0x714
#define CG_FDO_CTRL0           0x754
#define CG_FDO_CTRL1           0x758
#define CG_FDO_CTRL2           0x75c
#define CG_TACH_STATUS         0x774
#define SCLK_PWRMGT_CNTL       0x788
#define TARGET_AND_CURRENT_PROFILE_INDEX 0x798
#define SMC_MESSAGE_0          0x22c
#define SMC_RESP_0             0x230
#define CG_THERMAL_CTRL        0x700
#define CG_THERMAL_STATUS      0x704
#define CG_THERMAL_INT         0x708
#define CG_TACH_CTRL           0x770
#define GENERAL_PWRMGT         0x780
#define SRBM_STATUS2           0xe4c
#define SRBM_STATUS            0xe50
#define MC_SHARED_CHMAP        0x2004
#define MC_ARB_RAMCFG          0x2760
#define MC_SEQ_MISC0           0x2a00
#define MCLK_PWRMGT_CNTL       0x2ba0
#define DLL_CNTL               0x2ba4
#define MPLL_FUNC_CNTL         0x2bb4
#define MPLL_FUNC_CNTL_1       0x2bb8
#define MPLL_FUNC_CNTL_2       0x2bbc
#define MPLL_AD_FUNC_CNTL      0x2bc0
#define MPLL_DQ_FUNC_CNTL      0x2bc4
#define CONFIG_MEMSIZE         0x5428
#define GRBM_STATUS2           0x8008
#define GRBM_STATUS            0x8010
#define CP_STAT                0x8680
#define GB_ADDR_CONFIG         0x98f8
#define GB_TILE_MODE0          0x9910
#define CGTT_SQ_CLK_CTRL       0x8d88
#define CGTS_SM_CTRL_REG       0x9150
#define RLC_CGCG_CGLS_CTRL     0xc404

/* ---- Northern Islands (Barts, Turks, Caicos, Cayman): offsets that differ from
 * the Southern Islands ones above.  Linux radeon nid.h / evergreend.h. */
#define NI_MPLL_AD_FUNC_CNTL   0x624
#define NI_MPLL_DQ_FUNC_CNTL   0x62c
#define NI_GENERAL_PWRMGT      0x63c
#define NI_SCLK_PWRMGT_CNTL    0x644
#define NI_MCLK_PWRMGT_CNTL    0x648
#define NI_DLL_CNTL            0x64c
#define NI_TARGET_AND_CURRENT_PROFILE_INDEX 0x66c
#define NI_CG_THERMAL_STATUS   0x678
#define NI_CG_THERMAL_CTRL     0x72c
#define NI_CG_THERMAL_INT      0x734
#define NI_CG_MULT_THERMAL_STATUS 0x740
#define NI_SRBM_STATUS2        0xec4
#define NI_MC_SEQ_SUP_CNTL     0x28c8

#define L(x) (unsigned long)(x)

/* ---- clocks ---------------------------------------------------------- */

static void rep_clocks(struct RadeonState *rs)
{
    uint32 f1 = R(CG_SPLL_FUNC_CNTL), f2 = R(CG_SPLL_FUNC_CNTL_2), f3 = R(CG_SPLL_FUNC_CNTL_3);
    uint32 f4 = R(CG_SPLL_FUNC_CNTL_4), st = R(SPLL_STATUS), mode = R(SPLL_CNTL_MODE);
    uint32 ref = 0, refdiv, pdiv, fb, mux, clkpin = R(CG_CLKPIN_CNTL), clkpin2 = R(CG_CLKPIN_CNTL_2);
    BOOL from_bios = radeon_atom_ref_clock(rs, &ref);

    DRAD("clocks: ---- engine clock (SCLK), from the SPLL registers ----");
    if (f1 == DEAD && f3 == DEAD) { DRAD("clocks: SPLL registers not readable"); return; }
    if (!from_bios) ref = 27000;
    DRAD("clocks: SPLL reference %lu kHz (%s)", L(ref),
         from_bios ? "ATOM FirmwareInfo of the card's BIOS" : "ASSUMED, no BIOS image parsed -- use -r or a build with ATOM=1");
    refdiv = ((f1 >> 4) & 0x3f) + 1;
    pdiv   = (f1 >> 20) & 0x7f;
    fb     = f3 & 0x03ffffffu;
    mux    = f2 & 0x1ff;
    DRAD("clocks: CG_SPLL_FUNC_CNTL 0x%08lx (reset %lu, sleep %lu, bypass %lu, ref_div %lu, post_div A %lu)",
         L(f1), L(f1 & 1), L((f1 >> 1) & 1), L((f1 >> 3) & 1), L(refdiv - 1), L(pdiv));
    DRAD("clocks: CG_SPLL_FUNC_CNTL_2 0x%08lx (SCLK_MUX_SEL 0x%03lx), _3 0x%08lx (FB_DIV 0x%07lx, dither %lu), "
         "_4 0x%08lx, SPLL_STATUS 0x%08lx, SPLL_CNTL_MODE 0x%08lx",
         L(f2), L(mux), L(f3), L(fb), L((f3 >> 28) & 1), L(f4), L(st), L(mode));
    {
        uint32 khz = radeon_si_sclk_khz(ref, f1, f3);
        if (!khz) {
            DRAD("clocks: SCLK not decoded (PLL in reset or a divider is 0)");
        } else {
            uint32 whole = fb >> 14, frac = fb & 0x3fff;
            DRAD("clocks: SCLK = %lu.%03lu MHz  (reference %lu kHz x FB_DIV %lu.%04lu / (ref_div %lu x post_div %lu))",
                 L(khz / 1000), L(khz % 1000), L(ref), L(whole), L((frac * 10000) / 16384), L(refdiv), L(pdiv));
        }
    }
    {   /* si_get_xclk() */
        uint32 x = ref;
        if (clkpin2 & (1u << 8)) x = 10000;           /* MUX_TCLK_TO_XCLK */
        else if (clkpin & (1u << 1)) x = ref / 4;     /* XTALIN_DIVIDE */
        DRAD("clocks: XCLK = %lu.%03lu MHz (CG_CLKPIN_CNTL 0x%08lx, _2 0x%08lx)",
             L(x / 1000), L(x % 1000), L(clkpin), L(clkpin2));
    }

    DRAD("clocks: ---- memory clock (MCLK), from the MPLL registers ----");
    {
        uint32 m0 = R(MPLL_FUNC_CNTL), m1 = R(MPLL_FUNC_CNTL_1), m2 = R(MPLL_FUNC_CNTL_2);
        uint32 ad = R(MPLL_AD_FUNC_CNTL), dq = R(MPLL_DQ_FUNC_CNTL);
        DRAD("clocks: MPLL_FUNC_CNTL 0x%08lx (BWCTRL %lu), _1 0x%08lx (CLKF %lu, CLKFRAC %lu, VCO_MODE %lu), _2 0x%08lx",
             L(m0), L((m0 >> 20) & 0xff), L(m1), L((m1 >> 16) & 0xfff), L((m1 >> 4) & 0xfff), L(m1 & 3), L(m2));
        DRAD("clocks: MPLL_AD_FUNC_CNTL 0x%08lx (YCLK_POST_DIV %lu), MPLL_DQ_FUNC_CNTL 0x%08lx (YCLK_POST_DIV %lu)",
             L(ad), L(ad & 0xf), L(dq), L(dq & 0xf));
        DRAD("clocks: MCLK_PWRMGT_CNTL 0x%08lx, DLL_CNTL 0x%08lx, SCLK_PWRMGT_CNTL 0x%08lx",
             L(R(MCLK_PWRMGT_CNTL)), L(R(DLL_CNTL)), L(R(SCLK_PWRMGT_CNTL)));
        {
            uint32 mk = radeon_si_mclk_khz(ref, m1, ad), sup = R(0x28c8);
            if (mk)
                DRAD("clocks: MCLK = %lu.%03lu MHz  (reference %lu kHz x CLKF %lu.%04lu / (8 x YCLK_POST_DIV %lu); "
                     "gives the VBIOS boot value 150 MHz from the boot registers, as Windows shows them idle)",
                     L(mk / 1000), L(mk % 1000), L(ref), L((m1 >> 16) & 0xfff),
                     L((((m1 >> 4) & 0xfff) * 10000) / 2048), L(ad & 7));
            DRAD("clocks: memory controller sequencer: %s (MC_SEQ_SUP_CNTL 0x%08lx, MC_SEQ_TRAIN_WAKEUP_CNTL 0x%08lx)",
                 sup == DEAD ? "not readable" : (sup & 1) ? "running (microcode loaded)" : "NOT running (no microcode: memory stays at its boot clock)",
                 L(sup), L(R(0x28e8)));
        }
    }
    {
        uint32 pi = R(TARGET_AND_CURRENT_PROFILE_INDEX);
        DRAD("clocks: power state: TARGET_AND_CURRENT_PROFILE_INDEX 0x%08lx -> current state index %lu "
             "(0 = lowest; a driver without DPM stays in the boot state)",
             L(pi), L((pi >> 4) & 0xf));
    }
}

/* ---- thermal, activity ------------------------------------------------ */
static void rep_thermal(struct RadeonState *rs)
{
    uint32 t = R(CG_MULT_THERMAL_STATUS), f0 = R(CG_FDO_CTRL0), f1 = R(CG_FDO_CTRL1);
    uint32 f2 = R(CG_FDO_CTRL2), tach = R(CG_TACH_STATUS);
    DRAD("hw: ---- temperature, fan ----");
    if (t == DEAD) { DRAD("hw: thermal registers not readable"); }
    else {
        uint32 c = (t & 0x0003fe00u) >> 9;                  /* si_get_temperature() */
        if (c & 0x200) c = 255; else c &= 0x1ff;
        DRAD("hw: GPU temperature %lu C (CG_MULT_THERMAL_STATUS 0x%08lx; 255 = sensor not valid)", L(c), L(t));
    }
    DRAD("hw: fan: CG_FDO_CTRL0 0x%08lx (static duty %lu of 255), _1 0x%08lx, _2 0x%08lx, CG_TACH_STATUS 0x%08lx",
         L(f0), L(f0 & 0xff), L(f1), L(f2), L(tach));
}

/* ---- dynamic power management (0.60) ------------------------------------
 * Direct registers only (no SMC indirect access): the power management and
 * thermal fields si_dpm.c writes, the fan duty the way Linux
 * si_fan_ctrl_get_fan_speed_percent() computes it, the last SMC message
 * and its answer.  The level table comes from radeon.chip's info block
 * (named memory), when radeon.chip runs and publishes version 2 or newer. */
static void rep_dpm_info(struct RadeonState *rs, uint32 pi)
{
    const struct RChipInfo *in = radeon_probe_driver_info(rs);
    if (!in) {
        DRAD("hw: no matching Radeon-Skeleton info block -- no level table");
        return;
    }
    DRAD("hw: %s %s: DPM %s; %lu power state(s) in the VBIOS, boot state engine %lu MHz, memory %lu MHz",
         rchip_info_module(in), in->driver, in->dpm_state == 1 ? "ACTIVE" : in->dpm_state == 2 ? "FAILED (static clocks)" : "not used",
         L(in->dpm_num_ps), L(in->dpm_boot_sclk / 1000), L(in->dpm_boot_mclk / 1000));
    if (in->dpm_state == 1) {
        uint32 cur = (pi >> 4) & 0xf, i;
        DRAD("hw: current state class 0x%04lx / 0x%04lx, forced level %s, %lu level(s):",
             L(in->dpm_ps_class), L(in->dpm_ps_class2),
             in->dpm_forced == 2 ? "high" : in->dpm_forced == 1 ? "low" : "auto", L(in->dpm_n_levels));
        for (i = 0; i < in->dpm_n_levels && i < 8; i++)
            DRAD("hw:   %s level %lu: engine %lu MHz, memory %lu MHz, VDDC %lu mV, VDDCI %lu mV, PCIe gen %lu",
                 i == cur ? "->" : "  ", L(i), L(in->dpm_level[i].sclk / 1000), L(in->dpm_level[i].mclk / 1000),
                 L(in->dpm_level[i].vddc), L(in->dpm_level[i].vddci), L(in->dpm_level[i].pcie_gen));
    }
    DRAD("hw: thermal controller type %lu (9 = Southern Islands internal), alert range %ld..%ld C",
         L(in->thermal_type), (long)in->temp_alert_min / 1000, (long)in->temp_alert_max / 1000);
    if (in->fan_none)
        DRAD("hw: fan: the VBIOS says the board has no fan");
    else
        DRAD("hw: fan: %s; VBIOS fan table: %lu.%02lu C -> %lu.%02lu %%, %lu.%02lu C -> %lu.%02lu %%, "
             "%lu.%02lu C -> %lu.%02lu %%, max %lu.%02lu C, hysteresis %lu C, %lu tachometer pulse(s) per revolution",
             rs->chip==CHIP_CAYMAN ? "NI active control/PWM unverified" : in->fan_ucode ? "regulated by the SMC from the VBIOS fan table" : "VBIOS default control",
             L(in->fan_t_min / 100), L(in->fan_t_min % 100), L(in->fan_pwm_min / 100), L(in->fan_pwm_min % 100),
             L(in->fan_t_med / 100), L(in->fan_t_med % 100), L(in->fan_pwm_med / 100), L(in->fan_pwm_med % 100),
             L(in->fan_t_high / 100), L(in->fan_t_high % 100), L(in->fan_pwm_high / 100), L(in->fan_pwm_high % 100),
             L(in->fan_t_max / 100), L(in->fan_t_max % 100), L(in->fan_t_hyst), L(in->fan_pulses));
}

static void rep_dpm(struct RadeonState *rs)
{
    uint32 gp = R(GENERAL_PWRMGT), sp = R(SCLK_PWRMGT_CNTL), pi = R(TARGET_AND_CURRENT_PROFILE_INDEX);
    uint32 tc = R(CG_THERMAL_CTRL), ts = R(CG_THERMAL_STATUS), ti = R(CG_THERMAL_INT);
    uint32 f1 = R(CG_FDO_CTRL1), f2 = R(CG_FDO_CTRL2), tach = R(CG_TACH_CTRL);
    uint32 msg = R(SMC_MESSAGE_0), resp = R(SMC_RESP_0);
    uint32 duty100 = f1 & 0xff, duty = (ts >> 9) & 0xff;

    DRAD("hw: ---- dynamic power management (direct registers, read-only) ----");
    if (gp == DEAD) { DRAD("hw: power management registers not readable"); return; }
    DRAD("hw: GENERAL_PWRMGT 0x%08lx: global power management %s, static PM %s, thermal protection %s, "
         "dynamic spread spectrum %s", L(gp), (gp & 1) ? "ON" : "off", (gp & 2) ? "on" : "off",
         (gp & 4) ? "OFF" : "on", (gp & (1u << 23)) ? "on" : "off");
    DRAD("hw: SCLK_PWRMGT_CNTL 0x%08lx (engine clock power management %s)", L(sp),
         (sp & 1) ? "OFF" : "on");
    DRAD("hw: TARGET_AND_CURRENT_PROFILE_INDEX 0x%08lx: current level %lu, target level %lu",
         L(pi), L((pi >> 4) & 0xf), L(pi & 0xf));
    DRAD("hw: SMC: last message 0x%08lx, answer 0x%08lx (%s)", L(msg), L(resp),
         resp == 1 ? "OK" : resp == 0 ? "none yet / busy" : resp == 0xff ? "failed" : "other");
    DRAD("hw: thermal: CG_THERMAL_CTRL 0x%08lx (DPM thermal limit %lu C), CG_THERMAL_INT 0x%08lx "
         "(alert high %lu C, low %lu C, %s)", L(tc), L((tc >> 14) & 0xff), L(ti), L((ti >> 8) & 0xff),
         L((ti >> 16) & 0xff), (ti & (3u << 24)) == (3u << 24) ? "both masked" : "unmasked");
    DRAD("hw: fan: mode %lu (CG_FDO_CTRL2 FDO_PWM_MODE; 0 = VBIOS default, 1 = static, 5 = static rpm), "
         "TMIN %lu, duty %lu of %lu = %lu%% (CG_THERMAL_STATUS 0x%08lx, CG_FDO_CTRL1 0x%08lx), "
         "tachometer edges per revolution %lu",
         L((f2 >> 11) & 7), L(f2 & 0xff), L(duty), L(duty100), L(duty100 ? (duty * 100) / duty100 : 0),
         L(ts), L(f1), L((tach & 7) + 1));

    rep_dpm_info(rs, pi);
}

static void rep_activity(struct RadeonState *rs)
{
    uint32 g = R(GRBM_STATUS), g2 = R(GRBM_STATUS2), s = R(SRBM_STATUS), s2 = R(SRBM_STATUS2), cp = R(CP_STAT);
    DRAD("hw: ---- activity (a single sample; --watch shows it over time) ----");
    if (rs->family != RADEON_FAMILY_SI) {
        /* GRBM_STATUS2, CGTT_SQ_CLK_CTRL and RLC_CGCG_CGLS_CTRL are not Northern Islands
         * registers, and SRBM_STATUS2 sits elsewhere (0xec4 there) */
        BOOL ni = rs->family == RADEON_FAMILY_NI;
        DRAD("hw: GRBM_STATUS 0x%08lx (GUI_ACTIVE %lu), SRBM_STATUS 0x%08lx, SRBM_STATUS2 %s0x%08lx, CP_STAT 0x%08lx",
             L(g), L(g >> 31), L(s), ni ? "" : "(not decoded for this family) ", L(ni ? R(NI_SRBM_STATUS2) : 0), L(cp));
        DRAD("hw: clock gating: CGTS_SM_CTRL_REG 0x%08lx", L(R(CGTS_SM_CTRL_REG)));
        return;
    }
    DRAD("hw: GRBM_STATUS 0x%08lx (GUI_ACTIVE %lu), GRBM_STATUS2 0x%08lx, SRBM_STATUS 0x%08lx, SRBM_STATUS2 0x%08lx, "
         "CP_STAT 0x%08lx", L(g), L(g >> 31), L(g2), L(s), L(s2), L(cp));
    DRAD("hw: clock gating: CGTS_SM_CTRL_REG 0x%08lx, CGTT_SQ_CLK_CTRL 0x%08lx, RLC_CGCG_CGLS_CTRL 0x%08lx",
         L(R(CGTS_SM_CTRL_REG)), L(R(CGTT_SQ_CLK_CTRL)), L(R(RLC_CGCG_CGLS_CTRL)));
}

/* ---- memory ------------------------------------------------------------ */
static void rep_memory(struct RadeonState *rs, unsigned *row_kb)
{
    /* MC_SEQ_MISC0 bits 31:28 as amdgpu gmc_v6_0 (MC_SEQ_MISC0__MT__*): 0xB is DDR3, 6 HBM */
    static const char *const mt[] = { "?", "GDDR1", "DDR2", "GDDR3", "GDDR4", "GDDR5", "HBM", "?",
                                      "?", "?", "?", "DDR3", "?", "?", "?", "?" };
    static const unsigned nch[] = { 1, 2, 4, 8, 3, 6, 10, 12, 16 };
    uint32 ram = R(MC_ARB_RAMCFG), chm = R(MC_SHARED_CHMAP), m0 = R(MC_SEQ_MISC0), sz = R(CONFIG_MEMSIZE);
    uint32 ch = (chm >> 12) & 0xf, cols = (ram >> 6) & 3, chansize = (ram >> 8) & 1, type = (m0 >> 28) & 0xf;
    unsigned n = ch < 9 ? nch[ch] : 0, rk = (4u * (1u << (8 + cols))) / 1024u;
    if (rk > 4) rk = 4;
    *row_kb = rk;
    DRAD("hw: ---- memory ----");
    if (ram == DEAD) { DRAD("hw: memory controller registers not readable"); return; }
    DRAD("hw: type %s (MC_SEQ_MISC0 0x%08lx), %lu channels x %lu bit = %lu bit bus, row size %lu KB "
         "(MC_ARB_RAMCFG 0x%08lx, MC_SHARED_CHMAP 0x%08lx)",
         mt[type & 0xf], L(m0), L(n), L(chansize ? 64 : 32), L(n * (chansize ? 64 : 32)), L(rk),
         L(ram), L(chm));
    DRAD("hw: CONFIG_MEMSIZE 0x%08lx = %lu MB", L(sz), L(sz & 0xffff));
}

/* ---- tiling table against Linux --------------------------------------- */
#include "radeon_report_tiles.inc"

static void rep_tiles(struct RadeonState *rs, unsigned row_kb)
{
    const struct tile_set *best = 0;
    unsigned i, k, same = 0, bestsame = 0, shown = 0;
    DRAD("hw: ---- tiling (GB_ADDR_CONFIG 0x%08lx) ----", L(R(GB_ADDR_CONFIG)));
    if (rs->chip == CHIP_CAYMAN) {
        struct RadeonCaymanTiling t;
        uint32 gb = R(GB_ADDR_CONFIG), ram = R(MC_ARB_RAMCFG);
        if (!radeon_cayman_decode_tiling(gb, ram, &t)) {
            DRAD("hw: Cayman tiling geometry invalid/unreadable"); return;
        }
        DRAD("hw: Cayman legacy tiling config 0x%04lx: %lu pipes, %lu banks, %lu B interleave, %lu KB address row; MC row %lu KB",
             L(t.tile_config), L(t.pipes), L(t.banks), L(t.interleave_bytes), L(t.row_kb), L(row_kb));
        DRAD("hw: Cayman backend map 0x%08lx, DMIF 0x%08lx, HDP 0x%08lx, DMA0 0x%08lx, DMA1 0x%08lx (no SI tile-mode table)",
             L(R(0x98fc)), L(R(0x0bd4)), L(R(0x2f48)), L(R(0xd0b8)), L(R(0xd8b8)));
        return;
    }
    for (i = 0; i < sizeof(tile_sets) / sizeof(tile_sets[0]); i++) {
        if (tile_sets[i].chip != rs->chip)
            continue;
        same = 0;
        for (k = 0; k < 32; k++)
            if (R(GB_TILE_MODE0 + 4 * k) == tile_sets[i].m[k]) same++;
        if (!best || same > bestsame || (same == bestsame && tile_sets[i].row_kb == row_kb)) {
            best = &tile_sets[i];
            bestsame = same;
        }
    }
    if (!best) { DRAD("hw: no Linux tiling table for chip %s", radeon_chip_name(rs->chip)); return; }
    DRAD("hw: GB_TILE_MODE0..31 against Linux radeon si.c (%s, row size %lu KB, best match): %lu of 32 equal",
         radeon_chip_name(rs->chip), L(best->row_kb), L(bestsame));
    for (k = 0; k < 32 && shown < 32; k++) {
        uint32 v = R(GB_TILE_MODE0 + 4 * k);
        if (v != best->m[k]) {
            DRAD("hw: GB_TILE_MODE%lu now 0x%08lx, Linux 0x%08lx", L(k), L(v), L(best->m[k]));
            shown++;
        }
    }
}

/* ---- PCIe link ---------------------------------------------------------- */
static void rep_pcie(struct RadeonState *rs)
{
    static const char *const spd[] = { "?", "2.5 GT/s (Gen1)", "5 GT/s (Gen2)", "8 GT/s (Gen3)" };
    unsigned guard, off;
    DRAD("hw: ---- PCI Express link (PCI configuration space, read-only) ----");
    if (!rs->pci) { DRAD("hw: no PCI device"); return; }
    if (!(rs->pci->ReadConfigWord(0x06) & 0x10)) { DRAD("hw: no capability list"); return; }
    off = rs->pci->ReadConfigByte(0x34) & 0xfc;
    for (guard = 0; off >= 0x40 && guard < 48; guard++) {
        uint32 hdr = rs->pci->ReadConfigLong(off);
        if ((hdr & 0xff) == 0x10) {                 /* PCI Express capability */
            uint32 cap = rs->pci->ReadConfigLong(off + 0x0c);
            uint16 sta = rs->pci->ReadConfigWord(off + 0x12);
            unsigned cs = cap & 0xf, ss = sta & 0xf;
            DRAD("hw: link capability: %s x%lu; link status now: %s x%lu",
                 cs < 4 ? spd[cs] : "?", L((cap >> 4) & 0x3f), ss < 4 ? spd[ss] : "?", L((sta >> 4) & 0x3f));
            DRAD("hw: (in a virtual machine with passthrough the link shown can be the virtual one)");
            return;
        }
        off = ((hdr >> 8) & 0xff) & 0xfc;
    }
    DRAD("hw: no PCI Express capability found");
}

/* ---- Northern Islands: Barts, Turks, Caicos, Cayman -----------------
 * Linux radeon: sclk from the SPLL (same registers as SI, ni_dpm.c
 * ni_calculate_sclk_params), power management registers nid.h/evergreend.h,
 * temperature evergreen_get_temp() (btc_asic and cayman_asic use it).  Where
 * the memory clock would need a formula that is not verified here, raw fields
 * are printed and nothing is guessed. NI has a separate SMC mailbox.
 * NI fan PWM registers are not verified; no SI fan offsets are used. */
static BOOL ni_chip(const struct RadeonState *rs)
{
    return rs->chip >= CHIP_BARTS && rs->chip <= CHIP_CAYMAN;
}

static void rep_ni(struct RadeonState *rs)
{
    uint32 f1 = R(CG_SPLL_FUNC_CNTL), f2 = R(CG_SPLL_FUNC_CNTL_2), f3 = R(CG_SPLL_FUNC_CNTL_3);
    uint32 ref = 0, refdiv, pdiv, fb, khz;
    BOOL from_bios = radeon_atom_ref_clock(rs, &ref);
    const struct RChipInfo *info = radeon_probe_driver_info(rs);
    BOOL from_info = !from_bios && info && info->ref_khz;
    if (from_info) ref=info->ref_khz;
    uint32 gp = R(NI_GENERAL_PWRMGT), sp = R(NI_SCLK_PWRMGT_CNTL), pi = R(NI_TARGET_AND_CURRENT_PROFILE_INDEX);
    uint32 ad = R(NI_MPLL_AD_FUNC_CNTL), dq = R(NI_MPLL_DQ_FUNC_CNTL), mc = R(NI_MCLK_PWRMGT_CNTL), dll = R(NI_DLL_CNTL);
    uint32 sup = R(NI_MC_SEQ_SUP_CNTL);
    uint32 tm = R(NI_CG_MULT_THERMAL_STATUS), tc = R(NI_CG_THERMAL_CTRL), ts = R(NI_CG_THERMAL_STATUS), ti = R(NI_CG_THERMAL_INT);

    DRAD("clocks: ---- engine clock (SCLK), from the SPLL registers (Northern Islands) ----");
    if (f1 == DEAD || f3 == DEAD) { DRAD("clocks: SPLL registers not readable"); }
    else {
        if (!from_bios && !from_info) ref = 27000;
        refdiv = ((f1 >> 4) & 0x3f) + 1;
        pdiv   = (f1 >> 20) & 0x7f;
        fb     = f3 & 0x03ffffffu;
        DRAD("clocks: SPLL reference %lu kHz (%s); CG_SPLL_FUNC_CNTL 0x%08lx (ref_div %lu, post_div A %lu), "
             "_2 0x%08lx (SCLK_MUX_SEL 0x%03lx), _3 0x%08lx (FB_DIV 0x%07lx)",
             L(ref), from_bios ? "ATOM FirmwareInfo of the card's BIOS" : from_info ? "active driver ATOM reference" : "ASSUMED, no BIOS image parsed",
             L(f1), L(refdiv - 1), L(pdiv), L(f2), L(f2 & 0x1ff), L(f3), L(fb));
        khz = radeon_si_sclk_khz(ref, f1, f3);
        if (!khz) DRAD("clocks: SCLK not decoded (PLL in reset or a divider is 0)");
        else DRAD("clocks: SCLK = %lu.%03lu MHz  (reference %lu kHz x FB_DIV %lu.%04lu / (ref_div %lu x post_div %lu); "
                  "FB_DIV has 14 fraction bits, as the Southern Islands formula)",
                  L(khz / 1000), L(khz % 1000), L(ref), L(fb >> 14), L(((fb & 0x3fff) * 10000) / 16384), L(refdiv), L(pdiv));
    }
    DRAD("clocks: ---- memory clock (MCLK), NI MPLL ----");
    if (rs->chip == CHIP_CAYMAN) {
        uint32 ad2=R(NI_MPLL_AD_FUNC_CNTL+4),dq2=R(NI_MPLL_DQ_FUNC_CNTL+4);
        uint32 measured=0;
        if (ad==R(NI_MPLL_AD_FUNC_CNTL) && dq==R(NI_MPLL_DQ_FUNC_CNTL) &&
            ad2==R(NI_MPLL_AD_FUNC_CNTL+4) && dq2==R(NI_MPLL_DQ_FUNC_CNTL+4))
            measured=rchip_info_ni_mclk(info,ad,ad2,dq,dq2);
        DRAD("clocks: MPLL AD2 0x%08lx DQ2 0x%08lx, CLKF %lu CLKFRAC %lu CLKR code %lu YCLK_POST_DIV code %lu",
             L(ad2),L(dq2),L(ad&127),L((ad>>12)&31),L((ad>>7)&31),L((ad>>17)&3));
        if (rchip_info_valid(info) && info->version>=5)
            DRAD("clocks: MPLL BIOS reference %lu kHz; %lu ATOM/SMC PLL records",L(info->ni_mpll_ref_khz),L(info->ni_mpll_count));
        if (measured) DRAD("clocks: MCLK = %lu.%03lu MHz (live PLL calculation calibrated by ATOM/SMC or exact PLL match, not profile index)",L(measured/1000),L(measured%1000));
        else DRAD("clocks: MCLK not decoded (no calibrated divider or unique stable PLL match)");
    }
    DRAD("clocks: MPLL_AD_FUNC_CNTL 0x%08lx, MPLL_DQ_FUNC_CNTL 0x%08lx, MCLK_PWRMGT_CNTL 0x%08lx, DLL_CNTL 0x%08lx",
         L(ad), L(dq), L(mc), L(dll));
    DRAD("clocks: memory controller sequencer: %s (MC_SEQ_SUP_CNTL 0x%08lx, RUN_MASK as ni_mc_load_microcode)",
         sup == DEAD ? "not readable" : (sup & 1) ? "running (microcode loaded)" : "NOT running", L(sup));

    DRAD("hw: ---- power management registers (Northern Islands offsets) ----");
    if (gp == DEAD) { DRAD("hw: power management registers not readable"); }
    else {
        DRAD("hw: GENERAL_PWRMGT 0x%08lx: global power management %s, static PM %s, thermal protection %s, "
             "voltage power management %s, dynamic spread spectrum %s", L(gp),
             (gp & 1) ? "ON" : "off", (gp & 2) ? "on" : "off", (gp & 4) ? "OFF" : "on",
             (gp & (1u << 10)) ? "on" : "off", (gp & (1u << 23)) ? "on" : "off");
        DRAD("hw: SCLK_PWRMGT_CNTL 0x%08lx (engine clock power management %s), "
             "TARGET_AND_CURRENT_PROFILE_INDEX 0x%08lx (current %lu, target %lu)",
             L(sp), (sp & 1) ? "OFF" : "on", L(pi), L((pi >> 4) & 0xf), L(pi&15));
    }
    DRAD("hw: ---- temperature (evergreen_get_temp) ----");
    if (tm == DEAD) { DRAD("hw: thermal registers not readable"); }
    else {
        uint32 t = (tm & 0x07FF0000u) >> 16;
        int32 half;                                   /* half degrees, as the Linux code */
        if (t & 0x400) half = -256;
        else if (t & 0x200) half = 255;
        else if (t & 0x100) half = (int32)((t & 0x1ff) | ~0x1ffu);
        else half = (int32)(t & 0xff);
        DRAD("hw: GPU temperature %ld.%ld C (CG_MULT_THERMAL_STATUS 0x%08lx; the register counts half degrees%s)",
             (long)(half / 2), (long)((half < 0 ? -half : half) % 2 ? 5 : 0), L(tm),
             (t & 0x200) && !(t & 0x400) ? "; at its upper limit 127.5 C, evergreen_get_temp() gives this for a sensor that "
                                           "is saturated or not valid" : "");
    }
    DRAD("hw: thermal raw: CG_THERMAL_CTRL 0x%08lx, CG_THERMAL_STATUS 0x%08lx, CG_THERMAL_INT 0x%08lx", L(tc), L(ts), L(ti));
    if (rs->chip == CHIP_CAYMAN && gp != DEAD && tc != DEAD) {
        DRAD("hw: Cayman thermal event source %lu (2 = digital), limit %lu C; protection bit %s, global DPM %s (thermal response not tested)",
             L(tc & 7), L((tc >> 14) & 0xff), (gp & 4) ? "disabled" : "enabled", (gp & 1) ? "on" : "off");
        if (ti != DEAD)
            DRAD("hw: Cayman digital thermal IRQ thresholds: low %lu C, high %lu C (IRQ configuration unchanged)",
                 L((ti >> 16) & 0xff), L((ti >> 8) & 0xff));
        if(mc!=DEAD) DRAD("hw: NI DLL speed code 0x%lx (GDDR5 legacy table max 0x0f)",L(mc&31));
        uint32 msg=R(0x20c);
        if(msg!=DEAD) DRAD("hw: NI SMC mailbox 0x%08lx, host message 0x%02lx, response 0x%02lx",L(msg),L(msg&255),L((msg>>8)&255));
        rep_dpm_info(rs,pi);
    }
}

void radeon_report_hw(struct RadeonState *rs)
{
    unsigned row_kb = 4;
    if (R(CONFIG_MEMSIZE) == DEAD) {
        DRAD("hw: register BAR does not answer, nothing to report");
        return;
    }
    DRAD("hw: ======== hardware report (read-only: direct register reads, no indirect access, "
         "no ATOM execution) ========");
    if (rs->family == RADEON_FAMILY_SI) {
        rep_clocks(rs);
        rep_thermal(rs);
        rep_dpm(rs);
    } else if (ni_chip(rs)) {
        rep_ni(rs);
    } else {
        /* These decodes are Southern Islands' (sid.h); on other families they read other registers */
        DRAD("hw: clocks, power management, temperature and fan are decoded for Southern Islands and "
             "Barts/Turks/Caicos/Cayman only (this is %s)", radeon_family_name(rs->family));
    }
    rep_activity(rs);
    rep_memory(rs, &row_kb);
    rep_tiles(rs, row_kb);
    rep_pcie(rs);
    DRAD("hw: ======== end of the hardware report ========");
}
