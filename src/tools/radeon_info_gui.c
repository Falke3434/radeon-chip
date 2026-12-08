/*
 * RadeonInfo -- ReAction window that shows what radeon.chip knows about
 * the card (0.57 first draft; 0.58 English, detail list on the clock page;
 * 0.60 DPM levels, fan control and thermal limit; 0.60f performance
 * level auto/low/high, at once and saved in ENV(ARC):radeon.chip/dpm_level).
 *
 * Data sources, nothing is estimated:
 *   - the info block radeon.chip publishes (Exec named memory
 *     "resident"/"radeon.chip.info", include/rchip/rchip_info.h): card,
 *     VBIOS, clocks and voltages as the driver read and set them from the
 *     VBIOS, memory, features, mesa.library counters, screen mode;
 *   - registers, read-only, at the register BAR the block names:
 *     engine clock (SPLL, the formula of radeon_golden.c), temperature
 *     (CG_MULT_THERMAL_STATUS, Linux si_get_temperature), fan duty
 *     (CG_THERMAL_STATUS / CG_FDO_CTRL1, Linux
 *     si_fan_ctrl_get_fan_speed_percent), GPU load (GRBM_STATUS GUI_ACTIVE,
 *     sampled 20 times a second).
 * NI memory clock: live AD/DQ PLL words matched against ATOM/SMC records.
 * For other families the DPM table remains the source of the memory clock.
 *
 * Build: make -f Makefile.radeon info   (links -lauto -lraauto)
 */
#include <exec/exec.h>
#include <exec/exectags.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <intuition/intuition.h>
#include <intuition/gadgetclass.h>
#include <classes/window.h>
#include <gadgets/layout.h>
#include <gadgets/clicktab.h>
#include <gadgets/listbrowser.h>
#include <gadgets/fuelgauge.h>
#include <gadgets/chooser.h>
#include <gadgets/button.h>
#include <dos/var.h>
#include <dos/dostags.h>
#include <images/label.h>
#include <reaction/reaction.h>
#include <reaction/reaction_macros.h>

#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/window.h>
#include <proto/layout.h>
#include <proto/clicktab.h>
#include <proto/listbrowser.h>
#include <proto/fuelgauge.h>
#include <proto/chooser.h>
#include <proto/button.h>
#include <proto/dos.h>
#include <proto/label.h>

#include <stdio.h>
#include <string.h>

#include "rchip/rchip_info.h"
#include "rchip/rchip_library_version.h"
#include "radeon/radeon_telemetry.h"

#include "radeon/radeon_version.h"

static const char vers[] __attribute__((used)) =
    "$VER: RadeonInfo " RADEON_RELEASE_TEXT " (" RADEON_RELEASE_DATE ")";

/* ---- registers (byte offsets, Linux radeon sid.h) ---------------------- */
#define CG_SPLL_FUNC_CNTL       0x600
#define CG_SPLL_FUNC_CNTL_3     0x608
#define CG_THERMAL_STATUS       0x704   /* FDO_PWM_DUTY bits 16:9 */
#define CG_MULT_THERMAL_STATUS  0x714   /* CTF_TEMP bits 17:9 */
#define CG_FDO_CTRL1            0x758   /* FMAX_DUTY100 bits 7:0 */
#define TARGET_AND_CURRENT_PROFILE_INDEX 0x798  /* 0.60: CURRENT_STATE_INDEX bits 7:4 */
#define GRBM_STATUS             0x8010  /* GUI_ACTIVE bit 31 */

static const struct RChipInfo *I;

static uint32 rreg(uint32 off)
{
    uint32 r;
    if (!I->mmio_base || off + 4 > I->mmio_size)
        return 0xFFFFFFFFu;
    __asm__ volatile("lwbrx %0,0,%1; eieio" : "=r"(r) : "r"(I->mmio_base + off) : "memory");
    return r;
}

/* radeon_golden.c radeon_si_sclk_khz() */
static uint32 sclk_khz(void)
{
    uint32 f1 = rreg(CG_SPLL_FUNC_CNTL), f3 = rreg(CG_SPLL_FUNC_CNTL_3), ref = I->ref_khz;
    if (f1 == 0xFFFFFFFFu || f3 == 0xFFFFFFFFu)
        return 0;
    uint32 refdiv = ((f1 >> 4) & 0x3f) + 1, pdiv = (f1 >> 20) & 0x7f, fb = f3 & 0x03ffffffu;
    if (pdiv == 0 || (f1 & 1u) || fb == 0 || ref == 0)
        return 0;
    return (ref * (fb >> 14) + (ref * (fb & 0x3fff)) / 16384) / (refdiv * pdiv);
}

/* Read both NI PLLs twice to avoid a mixed transition snapshot. */
static uint32 ni_live_mclk(void)
{
    uint32 a=rreg(0x624), a2=rreg(0x628), d=rreg(0x62c), d2=rreg(0x630);
    if(a!=rreg(0x624) || a2!=rreg(0x628) || d!=rreg(0x62c) || d2!=rreg(0x630)) return 0;
    return rchip_info_ni_mclk(I,a,a2,d,d2);
}

/* Linux si_get_temperature(): -1 = not readable / not valid */
static int temperature(void)
{
    uint32 t = rreg(!strcmp(I->chip,"cayman")?0x740:CG_MULT_THERMAL_STATUS);
    if (t == 0xFFFFFFFFu)
        return -1;
    if (!strcmp(I->chip,"cayman")) {
        t=(t>>16)&0x7ffu;
        return (t&0x700)?-1:(int)(t/2);
    }
    t = (t & 0x0003fe00u) >> 9;
    if (t & 0x200)
        return -1;
    return (int)(t & 0x1ff);
}

/* Linux si_fan_ctrl_get_fan_speed_percent(): -1 = unknown */
static int fan_percent(void)
{
    if (!strcmp(I->chip,"cayman")) return -1;
    uint32 c1 = rreg(CG_FDO_CTRL1), st = rreg(CG_THERMAL_STATUS);
    if (c1 == 0xFFFFFFFFu || st == 0xFFFFFFFFu)
        return -1;
    uint32 duty100 = c1 & 0xff, duty = (st >> 9) & 0xff;
    if (!duty100)
        return -1;
    uint32 p = duty * 100 / duty100;
    return p > 100 ? 100 : (int)p;
}

/* 0.60: the DPM level the SMC runs now (Linux
 * si_dpm_debugfs_print_current_performance_level); -1 = no DPM */
static int dpm_level(void)
{
    if (I->dpm_state != 1 || !I->dpm_n_levels)
        return -1;
    uint32 r = rreg(!strcmp(I->chip,"cayman")?0x66c:TARGET_AND_CURRENT_PROFILE_INDEX);
    if (r == 0xFFFFFFFFu)
        return -1;
    r = (r >> 4) & 0xf;
    return r < I->dpm_n_levels ? (int)r : -1;
}

/* ---- text helpers ------------------------------------------------------ */
static void mhz(char *b, size_t n, uint32 khz)
{
    if (!khz) snprintf(b, n, "-");
    else snprintf(b, n, "%lu MHz", (unsigned long)((khz + 500) / 1000));
}

static void mv(char *b, size_t n, uint32 v)
{
    if (!v) snprintf(b, n, "-");
    else snprintf(b, n, "%lu.%03lu V", (unsigned long)(v / 1000), (unsigned long)(v % 1000));
}

static const char *yesno(BOOL v) { return v ? "yes" : "no"; }

static const char *mem_type(uint8 t)
{
    switch (t) {           /* amdgpu gmc_v6_0, MC_SEQ_MISC0__MT__* */
    case 1:  return "GDDR1";
    case 2:  return "DDR2";
    case 3:  return "GDDR3";
    case 4:  return "GDDR4";
    case 5:  return "GDDR5";
    case 6:  return "HBM";
    case 11: return "DDR3";
    default: return NULL;
    }
}

static const char *sub_vendor(uint16 v)
{
    switch (v) {           /* PCI-SIG vendor IDs */
    case 0x1002: return "AMD/ATI";
    case 0x1028: return "Dell";
    case 0x103C: return "HP";
    case 0x1043: return "ASUS";
    case 0x1458: return "Gigabyte";
    case 0x1462: return "MSI";
    case 0x148C: return "PowerColor";
    case 0x1682: return "XFX";
    case 0x174B: return "Sapphire";
    case 0x1787: return "HIS";
    case 0x17AA: return "Lenovo";
    case 0x1DA2: return "Sapphire";
    default:     return NULL;
    }
}

static const char *pcie_gen(uint8 s)
{
    switch (s) {
    case 1:  return "2.5 GT/s (PCIe 1.x)";
    case 2:  return "5 GT/s (PCIe 2.0)";
    case 3:  return "8 GT/s (PCIe 3.0)";
    default: return "?";
    }
}

/* ---- lists: one list browser each; tab_of[] is the tab that shows it ---- */
enum { PG_CARD, PG_CLOCK, PG_DPM, PG_CLKDET, PG_SENS, PG_MEM, PG_DISP, PG_CONN, PG_NUM };
static const int tab_of[PG_NUM] = { 0, 1, 1, 1, 2, 3, 4, 4 };
enum {
    GID_TABS = 1, GID_LOAD, GID_TEMP, GID_FAN, GID_LEVEL, GID_SAVE, GID_LB0,
    GID_DISPLAY_CHOICE = 32, GID_DISPLAY_APPLY, GID_DISPLAY_REFRESH,
    GID_SYSTEM_WARM, GID_SYSTEM_COLD
};

struct Page {
    Object *lb;
    struct List list;
    struct ColumnInfo *ci;
    int cols;
};

static struct Page P[PG_NUM];
static Object *win_obj, *tabs, *g_load, *g_temp, *g_fan, *g_level;
static Object *g_display_choice, *g_display_apply, *g_display_refresh;
static char display_choice_text[RCHIP_DISPLAY_MAX_CONNECTORS][80];
static CONST_STRPTR display_choices[RCHIP_DISPLAY_MAX_CONNECTORS + 1];
static BOOL display_waiting;
static uint32 display_generation_seen;
/* 0.60f: Linux power_dpm_force_performance_level, chooser order = enum radeon_dpm_forced_level */
static CONST_STRPTR level_labels[] = { "auto (by load)", "low", "high", NULL };
static CONST_STRPTR level_env[] = { "auto", "low", "high" };
static struct Window *win;
static int cur_page;

static void page_begin(struct Page *p)
{
    IIntuition->SetAttrs(p->lb, LISTBROWSER_Labels, ~0UL, TAG_DONE);
    IListBrowser->FreeListBrowserList(&p->list);
    IExec->NewList(&p->list);
}

/* one row: up to 6 texts, NULL = empty */
static void row(struct Page *p, const char *a, const char *b, const char *c,
                const char *d, const char *e, const char *f)
{
    const char *t[6] = { a, b, c, d, e, f };
    struct TagItem tags[6 * 4 + 1];
    int k = 0;
    for (int i = 0; i < p->cols; i++) {
        tags[k].ti_Tag = LBNA_Column;     tags[k++].ti_Data = (uint32)i;
        tags[k].ti_Tag = LBNCA_CopyText;  tags[k++].ti_Data = TRUE;
        tags[k].ti_Tag = LBNCA_Text;      tags[k++].ti_Data = (uint32)(t[i] ? t[i] : "");
    }
    tags[k].ti_Tag = TAG_DONE;
    struct Node *n = IListBrowser->AllocListBrowserNodeA((UWORD)p->cols, tags);
    if (n)
        IExec->AddTail(&p->list, n);
}

static void row2(struct Page *p, const char *a, const char *b)
{
    row(p, a, b, NULL, NULL, NULL, NULL);
}

static void page_end(struct Page *p, int index)
{
    uint32 top = 0;
    IIntuition->GetAttr(LISTBROWSER_Top, p->lb, &top);
    if (win && tab_of[index] == cur_page)
        IIntuition->SetGadgetAttrs((struct Gadget *)p->lb, win, NULL,
                                   LISTBROWSER_Labels, &p->list, LISTBROWSER_Top, top, TAG_DONE);
    else
        IIntuition->SetAttrs(p->lb, LISTBROWSER_Labels, &p->list, LISTBROWSER_Top, top, TAG_DONE);
}

/* Read the on-disk version without opening/initialising any 3D library.
 * This is inventory, not a live Mesa context test. Scan once
 * when RadeonInfo starts, not from the timer or the resident chip module.
 * Preserve 256 bytes across reads, including split $VER strings. */
struct LibraryInventory {
    const char *name, *path;
    char status[96];
    int found;
};
enum { LIB_MESA };
static struct LibraryInventory inventory[] = {
    { "mesa.library", "LIBS:mesa.library", "not checked", 0 }
};
static void scan_libraries(void)
{
    static unsigned char buf[4096+256];
    for (unsigned i=0; i<sizeof(inventory)/sizeof(inventory[0]); ++i) {
        struct LibraryInventory *v=&inventory[i];
        BPTR f=IDOS->Open(v->path, MODE_OLDFILE);
        if (!f) {
            LONG err=IDOS->IoErr();
            v->found=0;
            if (err==ERROR_OBJECT_NOT_FOUND || err==ERROR_DIR_NOT_FOUND)
                snprintf(v->status,sizeof(v->status),"not found in LIBS:");
            else snprintf(v->status,sizeof(v->status),"cannot inspect (DOS error %ld)",(long)err);
            continue;
        }
        v->found=1;
        size_t keep=0; unsigned total=0, major=0, minor=0;
        snprintf(v->status,sizeof(v->status),"file found; version unknown");
        while (total<64u*1024u*1024u) {
            LONG got=IDOS->Read(f,buf+keep,4096);
            if (got<0) {
                snprintf(v->status,sizeof(v->status),"file found; read error %ld",(long)IDOS->IoErr());
                break;
            }
            if (!got) break;
            total+=(unsigned)got;
            size_t n=keep+(size_t)got;
            if (rchip_library_version(buf,n,v->name,&major,&minor)) {
                snprintf(v->status,sizeof(v->status),"v%u.%u found (disk)",major,minor);
                break;
            }
            keep=n<256?n:256;
            memmove(buf,buf+n-keep,keep);
        }
        IDOS->Close(f);
    }
}
static int known_si_gpu(void)
{
    return !strcmp(I->chip,"tahiti") || !strcmp(I->chip,"pitcairn") ||
           !strcmp(I->chip,"verde") || !strcmp(I->chip,"oland");
}
static const char *mesa_backend_status(void)
{
    if (!strcmp(I->chip,"cayman")) return "R600 required; known OS4 port lacks it";
    if (!known_si_gpu()) return "GPU support not verified";
    if (!(I->features & RCHIP_F_RM)) return "RM unavailable";
    if (!inventory[LIB_MESA].found) return "library not detected on disk";
    return "RadeonSI candidate; context not tested";
}
static void fill_3d_inventory(struct Page *p)
{
    row2(p,"RadeonHD_RM.resource",yesno(I->features & RCHIP_F_RM));
    row2(p,"mesa.library",inventory[LIB_MESA].status);
    row2(p,"Mesa GPU compatibility",mesa_backend_status());
}

/* ---- the pages' contents ----------------------------------------------- */
static void fill_card(void)
{
    struct Page *p = &P[PG_CARD];
    char b[160];
    const char *sv = sub_vendor(I->sub_vendor);

    page_begin(p);
    snprintf(b, sizeof(b), "%s %s", rchip_info_module(I), I->driver);
    row2(p, "Driver", b);
    snprintf(b, sizeof(b), "%s, %s", I->chip, I->family);
    row2(p, "Graphics chip", b);
    snprintf(b, sizeof(b), "%04X:%04X, revision %02X", I->vendor, I->device, I->revision);
    row2(p, "Device ID", b);
    snprintf(b, sizeof(b), "%04X:%04X%s%s%s", I->sub_vendor, I->sub_device,
             sv ? " (" : "", sv ? sv : "", sv ? ")" : "");
    row2(p, "Subsystem (vendor)", b);
    snprintf(b, sizeof(b), "bus %u, device %u, function %u", I->bus, I->dev, I->fn);
    row2(p, "PCI address", b);
    if (I->pcie_found) {
        snprintf(b, sizeof(b), "%s x%u", pcie_gen(I->pcie_speed), I->pcie_width);
        row2(p, "PCIe link", b);
        snprintf(b, sizeof(b), "%s x%u", pcie_gen(I->pcie_cap_speed), I->pcie_cap_width);
        row2(p, "PCIe link maximum", b);
    } else
        row2(p, "PCIe link", "no PCIe capability");
    row2(p, "VBIOS", I->vbios_name[0] ? I->vbios_name : "-");
    row2(p, "VBIOS message", I->vbios_msg[0] ? I->vbios_msg : "-");
    snprintf(b, sizeof(b), "%lu KB", (unsigned long)(I->vbios_size >> 10));
    row2(p, "VBIOS size", I->vbios_size ? b : "-");
    row2(p, "VBIOS published for mesa.library", yesno(I->features & RCHIP_F_VBIOS_PUB));
    row2(p, "Screen modes set by the driver", yesno(I->features & RCHIP_F_KMS));
    row2(p, "DMA engine (2D copies)", yesno(I->features & RCHIP_F_DMA));
    row2(p, "3D engine", yesno(I->features & RCHIP_F_GFX));
    row2(p, "Native 2D raster ops on 3D engine", yesno(I->features & RCHIP_F_GFX2D));
    if (!strcmp(I->chip,"cayman"))
        row2(p, "Native VLIW4 rendering", (I->features & RCHIP_F_RM) ?
             "Render prerequisite passed at init" : "See native render self-tests");
    row2(p, "GART", yesno(I->features & RCHIP_F_GART));
    fill_3d_inventory(p);
    page_end(p, PG_CARD);
}

static const char *dpm_text(void)
{
    switch (I->dpm_state) {
    case 1:  return I->dpm_forced==2?"DPM: forced high":I->dpm_forced==1?"DPM: forced low":"DPM: automatic (SMC by load)";
    case 2:  return "static: DPM could not be started (see the log)";
    default: return "static";
    }
}

/* 0.60: the levels of the current power state, the one running marked */
static void fill_dpm(int cur)
{
    struct Page *p = &P[PG_DPM];
    char n[16], e[24], m[24], v[24], vi[24], g[16];

    page_begin(p);
    if (I->dpm_state != 1) {
        row(p, "-", I->dpm_state == 2 ? "DPM failed" : "no DPM", NULL, NULL, NULL, NULL);
        page_end(p, PG_DPM);
        return;
    }
    for (uint32 i = 0; i < I->dpm_n_levels && i < 8; i++) {
        const struct RChipDpmLevel *l = &I->dpm_level[i];
        snprintf(n, sizeof(n), "%s %lu", (int)i == cur ? "\xbb" : " ", (unsigned long)i);
        mhz(e, sizeof(e), l->sclk);
        mhz(m, sizeof(m), l->mclk);
        mv(v, sizeof(v), l->vddc);
        mv(vi, sizeof(vi), l->vddci);
        snprintf(g, sizeof(g), "gen %u", l->pcie_gen);
        row(p, n, e, m, v, vi, g);
    }
    page_end(p, PG_DPM);
}

static void fill_clock(uint32 live_sclk)
{
    struct Page *p = &P[PG_CLOCK], *d = &P[PG_CLKDET];
    char a[24], s[24], pp[24], bt[24], mx[24], b[120];
    uint32 f = I->clk_flags;
    int cur = dpm_level();
    const struct RChipDpmLevel *cl = cur >= 0 ? &I->dpm_level[cur] : NULL;

    page_begin(p);
    page_begin(d);
    if (!(f & RCHIP_C_VALID)) {
        row(p, "No clock/voltage data from the driver", NULL, NULL, NULL, NULL, NULL);
        row2(d, "Reason", "no supported clock/voltage information");
        page_end(p, PG_CLOCK);
        page_end(d, PG_CLKDET);
        return;
    }
    /* with DPM, "Set" is the level the SMC runs now; without DPM what the
     * driver set once at start */
    mhz(a, sizeof(a), live_sclk); mhz(s, sizeof(s), cl ? cl->sclk : I->sclk); mhz(pp, sizeof(pp), I->pp_sclk);
    mhz(bt, sizeof(bt), I->boot_sclk); mhz(mx, sizeof(mx), I->max_sclk);
    row(p, "Engine clock", a, s, pp, bt, mx);

    mhz(a, sizeof(a), !strcmp(I->chip,"cayman") ? ni_live_mclk() : cl ? cl->mclk : I->mclk); mhz(s, sizeof(s), cl ? cl->mclk : I->mclk);
    mhz(pp, sizeof(pp), I->pp_mclk); mhz(bt, sizeof(bt), I->boot_mclk); mhz(mx, sizeof(mx), I->max_mclk);
    row(p, !strcmp(I->chip,"cayman") ? "Memory clock (PLL / table)" : "Memory clock", a, s, pp, bt, mx);

    /* VDDC: the level's (DPM), what the driver set, otherwise the boot value */
    mv(a, sizeof(a), cl ? cl->vddc : (f & RCHIP_C_VDDC_SET) ? I->vddc : I->boot_vddc);
    mv(s, sizeof(s), cl ? cl->vddc : (f & RCHIP_C_VDDC_SET) ? I->vddc : 0);
    mv(pp, sizeof(pp), I->pp_vddc); mv(bt, sizeof(bt), I->boot_vddc);
    row(p, cl ? "VDDC (level table)" : "VDDC (GPU)", a, s, pp, bt, "-");

    mv(a, sizeof(a), cl ? cl->vddci : (f & RCHIP_C_VDDCI_SET) ? I->vddci : 0);
    mv(s, sizeof(s), cl ? cl->vddci : (f & RCHIP_C_VDDCI_SET) ? I->vddci : 0);
    mv(pp, sizeof(pp), I->pp_vddci);
    row(p, cl ? "VDDCI (level table)" : "VDDCI (memory I/O)", a, s, pp, "-", "-");
    page_end(p, PG_CLOCK);
    fill_dpm(cur);

    snprintf(b, sizeof(b), "%lu.%02lu MHz", (unsigned long)(I->ref_khz / 1000),
             (unsigned long)((I->ref_khz % 1000) / 10));
    row2(d, "Reference clock", b);
    row2(d, "Power management", dpm_text());
    if (I->dpm_state == 1) {
        if (cur >= 0)
            snprintf(b, sizeof(b), "%d of %lu (0 = lowest)", cur, (unsigned long)I->dpm_n_levels);
        else
            snprintf(b, sizeof(b), "not readable");
        row2(d, "Current level", b);
        row2(d, "Forced level", I->dpm_forced == 2 ? "high" : I->dpm_forced == 1 ? "low" : "auto (by load)");
        snprintf(b, sizeof(b), "%lu (class 0x%04lx of the current one)", (unsigned long)I->dpm_num_ps,
                 (unsigned long)I->dpm_ps_class);
        row2(d, "Power states (VBIOS)", b);
    } else {
        snprintf(b, sizeof(b), "%s (%lu states in the table)",
                 (f & RCHIP_C_PP) ? "highest performance level" : "not used (850 MHz)",
                 (unsigned long)I->pp_states);
        row2(d, "PowerPlay", b);
        row2(d, "Memory clock raised", (f & RCHIP_C_MCLK_RAISED) ? "yes (memory test passed)" : "no (boot clock)");
    }
    row2(d, "Memory controller microcode", (f & RCHIP_C_MC_UCODE) ? "running" : "not running");
    {
        int n = 0;
        b[0] = 0;
        for (int k = 0; k < 4; k++)
            if (I->leak_mv[k])
                n += snprintf(b + n, sizeof(b) - n, "%s0xFF0%d = %u mV", n ? ", " : "", k + 1, I->leak_mv[k]);
        row2(d, "Leakage voltages (VBIOS)", n ? b : "-");
    }
    row2(d, "ASIC maximum", (I->max_sclk || I->max_mclk) ? "from FirmwareInfo v1.x"
                                                         : "- (FirmwareInfo v2.x has none)");
    if (I->dpm_state == 1) {
        row2(d, "Current", "engine clock from the SPLL registers; memory clock and voltages");
        row2(d, "", "of the level the SMC runs now (marked in the level list)");
    } else {
        row2(d, "Current", "engine clock from the SPLL registers; memory clock and voltages");
        row2(d, "", "as set by the driver (without DPM they do not change afterwards)");
    }
    page_end(d, PG_CLKDET);
}

static void fill_sens(uint32 live_sclk, int temp, int fan, uint32 load, BOOL load_ok, const struct radeon_load_sample *ls)
{
    struct Page *p = &P[PG_SENS];
    char b[64];

    page_begin(p);
    mhz(b, sizeof(b), live_sclk);
    row2(p, "Engine clock", b);
    if (temp >= 0) snprintf(b, sizeof(b), "%d \xb0" "C", temp); else snprintf(b, sizeof(b), "not readable");
    row2(p, "GPU temperature", b);
    if (I->dpm_state == 1) {
        int cur = dpm_level();
        if (cur >= 0) {
            snprintf(b, sizeof(b), "%d of %lu", cur, (unsigned long)I->dpm_n_levels);
            row2(p, "Power level (DPM)", b);
            mhz(b, sizeof(b), !strcmp(I->chip,"cayman") ? ni_live_mclk() : I->dpm_level[cur].mclk);
            row2(p, !strcmp(I->chip,"cayman") ? "Memory clock (PLL decode/match)" : "Memory clock", b);
        } else
            row2(p, "Power level (DPM)", "not readable");
    }
    if (fan >= 0) snprintf(b, sizeof(b), "%d %%", fan); else snprintf(b, sizeof(b), "not readable");
    row2(p, "Fan (PWM duty cycle)", b);
    if (!strcmp(I->chip,"cayman")) {
        row2(p, "Fan speed (RPM)", "not verified / not readable");
        if (I->version >= 6 && I->fan_max_rpm && I->fan_min_rpm <= I->fan_max_rpm) {
            snprintf(b,sizeof(b),"%u - %u RPM (not measured)",(unsigned)I->fan_min_rpm,(unsigned)I->fan_max_rpm);
            row2(p,"Fan range (VBIOS)",b);
        }
        if (!I->fan_none) {
            int nominal=radeon_fan_curve(temp*100,I->fan_t_min,I->fan_t_med,I->fan_t_high,
                                         I->fan_pwm_min,I->fan_pwm_med,I->fan_pwm_high);
            if(nominal>=0) {
                snprintf(b,sizeof(b),"%d.%02d %% (not measured)",nominal/100,nominal%100);
                row2(p,"Nominal fan curve (VBIOS)",b);
            }
            snprintf(b,sizeof(b),"%u",I->fan_pulses); row2(p,"Tach pulses / revolution",b);
        }
    }
    if (I->fan_none)
        row2(p, "Fan control", "no fan (VBIOS)");
    else
        row2(p, "Fan control", !strcmp(I->chip,"cayman") ? "NI control/PWM not verified" : I->fan_ucode ? "SMC, by the VBIOS fan table" : "VBIOS default");
    if (!I->fan_none && (I->fan_ucode || I->fan_t_max)) {
        char t[96];
        snprintf(t, sizeof(t), "%u \xb0" "C %u %%, %u \xb0" "C %u %%, %u \xb0" "C %u %%",
                 I->fan_t_min / 100, I->fan_pwm_min / 100, I->fan_t_med / 100, I->fan_pwm_med / 100,
                 I->fan_t_high / 100, I->fan_pwm_high / 100);
        row2(p, "Fan table (VBIOS)", t);
    }
    if (I->temp_alert_max) {
        snprintf(b, sizeof(b), "%ld \xb0" "C", (long)(I->temp_alert_max / 1000));
        row2(p, "Thermal limit (configured)", b);
    }
    if (load_ok && ls && !ls->busy && ls->movement && !strcmp(I->chip,"cayman"))
        snprintf(b,sizeof(b),"0 %% sampled; CP active (not actual load)");
    else if (load_ok) snprintf(b, sizeof(b), "%lu %%", (unsigned long)load); else snprintf(b, sizeof(b), "not readable");
    row2(p, "GPU load (sampled GUI_ACTIVE)", b);
    if (!strcmp(I->chip,"cayman") && ls) {
        snprintf(b,sizeof(b),"%lu / %lu intervals (not load %%)",(unsigned long)ls->movement,(unsigned long)ls->intervals);
        row2(p,"CP ring submission activity",b);
        snprintf(b,sizeof(b),"%lu valid / %lu busy",(unsigned long)ls->valid,(unsigned long)ls->busy);
        row2(p,"GPU load samples",b);
    }
    page_end(p, PG_SENS);
}

static void fill_mem(void)
{
    struct Page *p = &P[PG_MEM];
    char b[96];
    const char *t = mem_type(I->vram_type);

    page_begin(p);
    snprintf(b, sizeof(b), "%lu MB", (unsigned long)I->vram_mb);
    row2(p, "Video memory", b);
    if (t) snprintf(b, sizeof(b), "%s", t);
    else snprintf(b, sizeof(b), "unknown (MC_SEQ_MISC0 0x%08lX)", (unsigned long)I->mc_seq_misc0);
    row2(p, "Memory type", b);
    if (I->vram_bus_bits) snprintf(b, sizeof(b), "%u bit", I->vram_bus_bits); else snprintf(b, sizeof(b), "-");
    row2(p, "Memory bus", b);
    {   /* GDDR5: 4 transfers per memory clock, DDR3: 2 */
        uint32 per = I->vram_type == 5 ? 4 : I->vram_type == 11 ? 2 : 0;
        if (per && I->mclk && I->vram_bus_bits) {
            uint32 mbs = (uint32)(((uint64)(I->mclk / 1000) * per * I->vram_bus_bits) / 8);
            snprintf(b, sizeof(b), "%lu.%lu GB/s", (unsigned long)(mbs / 1000), (unsigned long)((mbs % 1000) / 100));
        } else
            snprintf(b, sizeof(b), "-");
    }
    row2(p, "Bandwidth (from clock and bus width)", b);
    snprintf(b, sizeof(b), "%lu MB", (unsigned long)I->vram_aperture_mb);
    row2(p, "CPU-visible (BAR0)", b);
    snprintf(b, sizeof(b), "%lu.%lu MB", (unsigned long)(I->p96_kb >> 10), (unsigned long)(((I->p96_kb & 1023) * 10) >> 10));
    row2(p, "Picasso96 video memory", b);
    snprintf(b, sizeof(b), "%lu MB", (unsigned long)I->rm_vram_mb);
    row2(p, "VRAM for RM", I->rm_vram_mb ? b : "-");
    snprintf(b, sizeof(b), "%lu MB", (unsigned long)I->gart_mb);
    row2(p, "GART", I->gart_mb ? b : "off");
    snprintf(b, sizeof(b), "%lu MB (main memory, on demand)", (unsigned long)I->gtt_mb);
    row2(p, "GTT for RM", I->gtt_mb ? b : "-");
    row2(p, "", "");
    snprintf(b, sizeof(b), "%lu", (unsigned long)I->live_rm_contexts);
    row2(p, "RM contexts open", b);
    snprintf(b, sizeof(b), "%lu", (unsigned long)I->live_rm_buffers);
    row2(p, "RM buffers", b);
    snprintf(b, sizeof(b), "%lu.%lu MB", (unsigned long)(I->live_vram_used_kb >> 10),
             (unsigned long)(((I->live_vram_used_kb & 1023) * 10) >> 10));
    row2(p, "VRAM in use (RM)", b);
    snprintf(b, sizeof(b), "%lu.%lu MB", (unsigned long)(I->live_gtt_used_kb >> 10),
             (unsigned long)(((I->live_gtt_used_kb & 1023) * 10) >> 10));
    row2(p, "GTT in use (RM)", b);
    snprintf(b, sizeof(b), "%lu", (unsigned long)I->live_rm_refused);
    row2(p, "Memory requests refused", b);
    snprintf(b, sizeof(b), "%lu", (unsigned long)I->live_client_ibs);
    row2(p, "RM command buffers run", b);
    page_end(p, PG_MEM);
}

static void fill_disp(void)
{
    struct Page *p = &P[PG_DISP];
    char b[64];

    page_begin(p);
    if (I->live_mode_w) {
        snprintf(b, sizeof(b), "%lu x %lu", (unsigned long)I->live_mode_w, (unsigned long)I->live_mode_h);
        row2(p, "Resolution", b);
        if (I->live_mode_hz10)
            snprintf(b, sizeof(b), "%lu.%lu Hz", (unsigned long)(I->live_mode_hz10 / 10), (unsigned long)(I->live_mode_hz10 % 10));
        else
            snprintf(b, sizeof(b), "-");
        row2(p, "Refresh rate", b);
        snprintf(b, sizeof(b), "%lu.%02lu MHz", (unsigned long)(I->live_pixclk_khz / 1000),
                 (unsigned long)((I->live_pixclk_khz % 1000) / 10));
        row2(p, "Pixel clock", b);
    } else
        row2(p, "Screen mode", "not known to the driver yet");
    page_end(p, PG_DISP);
}

static int display_api_valid(void)
{
    return rchip_info_has_display_api(I);
}

static void build_display_choices(void)
{
    uint32 n = display_api_valid() ? I->display_count : 0;
    if (n > RCHIP_DISPLAY_MAX_CONNECTORS) n = RCHIP_DISPLAY_MAX_CONNECTORS;
    for (uint32 i = 0; i < n; i++) {
        const struct RChipDisplayInfo *d = &I->display[i];
        const char *state = !d->connected ? "not connected" :
                            !d->edid_valid ? "present; EDID unavailable" :
                            d->active ? "active" : "connected";
        snprintf(display_choice_text[i], sizeof(display_choice_text[i]), "%s - %s (%s)",
                 d->connector[0] ? d->connector : "Connector",
                 d->monitor[0] ? d->monitor : "unknown monitor", state);
        display_choices[i] = display_choice_text[i];
    }
    if (!n) {
        snprintf(display_choice_text[0], sizeof(display_choice_text[0]), "%s",
                 display_api_valid() ? "No monitor connectors found" : "Display control unavailable");
        display_choices[0] = display_choice_text[0];
    }
    display_choices[n ? n : 1] = NULL;
}

static void refresh_display_chooser(void)
{
    uint32 selected = 0;
    BOOL disabled = !display_api_valid() || I->display_count == 0;
    if (display_api_valid() && I->display_active < I->display_count)
        selected = I->display_active;
    if (g_display_choice) {
        if (win)
            IIntuition->SetGadgetAttrs((struct Gadget *)g_display_choice, win, NULL,
                CHOOSER_LabelArray, display_choices, CHOOSER_Selected, selected,
                GA_Disabled, disabled, TAG_DONE);
        else
            IIntuition->SetAttrs(g_display_choice, CHOOSER_LabelArray, display_choices,
                CHOOSER_Selected, selected, GA_Disabled, disabled, TAG_DONE);
    }
}

static void fill_connectors(void)
{
    struct Page *p = &P[PG_CONN];
    uint32 n = display_api_valid() ? I->display_count : 0;
    page_begin(p);
    if (n > RCHIP_DISPLAY_MAX_CONNECTORS) n = RCHIP_DISPLAY_MAX_CONNECTORS;
    if (!display_api_valid()) {
        row(p, "Connector data", "driver API too old", "", "", NULL, NULL);
    } else if (!n) {
        row(p, "Connectors", "none reported", "", "", NULL, NULL);
    } else {
        for (uint32 i = 0; i < n; i++) {
            const struct RChipDisplayInfo *d = &I->display[i];
            const char *state = !d->connected ? "not connected" :
                                !d->edid_valid ? "present; no valid EDID" : "connected";
            row(p, d->connector[0] ? d->connector : "Unknown",
                d->monitor[0] ? d->monitor : (d->edid_valid ? "EDID monitor" : "-"),
                state, d->active ? "YES" : "", NULL, NULL);
        }
    }
    page_end(p, PG_CONN);
}

static void update_display_controls(void)
{
    BOOL ready = display_api_valid() && I->display_control_ready && !display_waiting;
    if (g_display_choice) {
        if (win) IIntuition->SetGadgetAttrs((struct Gadget *)g_display_choice, win, NULL,
            GA_Disabled, !display_api_valid() || I->display_count == 0, TAG_DONE);
        else IIntuition->SetAttrs(g_display_choice,
            GA_Disabled, !display_api_valid() || I->display_count == 0, TAG_DONE);
    }
    if (g_display_apply) {
        if (win) IIntuition->SetGadgetAttrs((struct Gadget *)g_display_apply, win, NULL,
                                             GA_Disabled, !ready, TAG_DONE);
        else IIntuition->SetAttrs(g_display_apply, GA_Disabled, !ready, TAG_DONE);
    }
    if (g_display_refresh) {
        if (win) IIntuition->SetGadgetAttrs((struct Gadget *)g_display_refresh, win, NULL,
                                             GA_Disabled, !ready, TAG_DONE);
        else IIntuition->SetAttrs(g_display_refresh, GA_Disabled, !ready, TAG_DONE);
    }
}

static void submit_display_request(uint32 request)
{
    struct RChipInfo *rw = (struct RChipInfo *)I;
    if (!display_api_valid() || !rw->display_control_ready) {
        struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info",
            "The display-control worker is not available in the active chip driver.", "OK", NULL, NULL };
        IIntuition->EasyRequestArgs(win, &es, NULL, NULL);
        return;
    }
    if (display_waiting || rw->display_request) return;
    rw->display_result = RCHIP_DISPLAY_RESULT_PENDING;
    __asm__ volatile("sync" ::: "memory");
    rw->display_request = request;
    display_waiting = TRUE;
    update_display_controls();
}

static void display_request_complete(void)
{
    uint32 result;
    if (!display_waiting || !display_api_valid()) return;
    result = I->display_result;
    if (result == RCHIP_DISPLAY_RESULT_PENDING) return;
    display_waiting = FALSE;
    if (result == RCHIP_DISPLAY_RESULT_OK) {
        struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info",
            "Display request completed.", "OK", NULL, NULL };
        IIntuition->EasyRequestArgs(win, &es, NULL, NULL);
    } else {
        struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info",
            result == RCHIP_DISPLAY_RESULT_NO_MODE
                ? "The selected monitor does not support the current Workbench resolution. The previous output was restored."
                : "The display request failed. The previous output should remain active.",
            "OK", NULL, NULL };
        IIntuition->EasyRequestArgs(win, &es, NULL, NULL);
    }
    display_generation_seen = 0xffffffffu;
    update_display_controls();
}

/* FAST reboot keeps loaded kernel modules resident.  RadeonBoard therefore
 * verifies/reinstalls its PCIGraphics hooks and radeon.chip rebinds the new
 * BoardInfo to the existing GPU runtime, rings and worker tasks.  Both
 * reboot commands run asynchronously with private NIL: handles so RadeonInfo
 * exits before DOS inhibits volumes. */
static void request_reboot(BOOL warm, BOOL *done)
{
    struct EasyStruct confirm = { sizeof(struct EasyStruct), 0, "Radeon Info",
        warm
          ? "Warm Reboot restarts AmigaOS while retaining the loaded kernel modules. The Radeon driver will reuse its resident GPU runtime and rebind the new graphics.library BoardInfo.\nSave all work before continuing."
          : "Cold Reboot will perform a full system restart.\nSave all work before continuing.",
        "Restart|Cancel", NULL, NULL };
    struct TagItem tags[4];
    BPTR nil_in = 0, nil_out = 0;
    LONG result;

    if (IIntuition->EasyRequestArgs(win, &confirm, NULL, NULL) != 1)
        return;

    nil_in = IDOS->Open("NIL:", MODE_OLDFILE);
    nil_out = IDOS->Open("NIL:", MODE_NEWFILE);
    if (!nil_in || !nil_out) {
        if (nil_in) IDOS->Close(nil_in);
        if (nil_out) IDOS->Close(nil_out);
        {
            struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info",
                "Could not open private NIL: streams for the reboot command.", "OK", NULL, NULL };
            IIntuition->EasyRequestArgs(win, &es, NULL, NULL);
        }
        return;
    }

    tags[0].ti_Tag = SYS_Input;       tags[0].ti_Data = (Tag)nil_in;
    tags[1].ti_Tag = SYS_Output;      tags[1].ti_Data = (Tag)nil_out;
    /* The OS4 SDK used by the target build has no SYS_ErrorOutput tag.
     * Only pass supported DOS tags; do not allocate an unused error stream. */
    tags[2].ti_Tag = SYS_Asynch;      tags[2].ti_Data = TRUE;
    tags[3].ti_Tag = TAG_DONE;        tags[3].ti_Data = 0;
    result = IDOS->SystemTagList(warm ? "Reboot FAST SYNC" : "Reboot SYNC", tags);
    if (result < 0) {
        IDOS->Close(nil_in);
        IDOS->Close(nil_out);
        {
            char msg[128];
            struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info", msg, "OK", NULL, NULL };
            snprintf(msg, sizeof(msg), "Could not start the reboot command (result %ld).", (long)result);
            IIntuition->EasyRequestArgs(win, &es, NULL, NULL);
        }
        return;
    }
    if (done) *done = TRUE; /* dispose the GUI before volume inhibition */
}

static void set_gauge(Object *g, uint32 level, const char *text)
{
    if (win)
        IIntuition->SetGadgetAttrs((struct Gadget *)g, win, NULL, FUELGAUGE_Level, level,
                                   GA_Text, text, TAG_DONE);
    else
        IIntuition->SetAttrs(g, FUELGAUGE_Level, level, GA_Text, text, TAG_DONE);
}

/* ---- GUI --------------------------------------------------------------- */
static Object *make_lb(int pg, int cols, const char *const *titles, const int16 *weights)
{
    struct Page *p = &P[pg];
    p->cols = cols;
    IExec->NewList(&p->list);
    p->ci = IListBrowser->AllocLBColumnInfo((UWORD)cols, TAG_DONE);
    if (!p->ci)
        return NULL;
    for (int i = 0; i < cols; i++)
        IListBrowser->SetLBColumnInfoAttrs(p->ci, LBCIA_Column, i, LBCIA_Title, titles[i],
                                           LBCIA_Weight, weights[i], TAG_DONE);
    p->lb = ListBrowserObject,
        GA_ID, GID_LB0 + pg,
        GA_ReadOnly, TRUE,
        LISTBROWSER_ColumnInfo, p->ci,
        LISTBROWSER_ColumnTitles, TRUE,
        LISTBROWSER_Labels, &p->list,
        LISTBROWSER_HorizSeparators, TRUE,
    End;
    return p->lb;
}

static char t_temp[16] = "-";

static Object *make_gui(void)
{
    static const char *const two[] = { "Property", "Value" };
    static const int16 w2[] = { 45, 55 };
    static const char *const six[] = { "", "Current", "Set", "PowerPlay (VBIOS)", "Boot (VBIOS)", "ASIC max." };
    static const int16 w6[] = { 30, 14, 14, 16, 14, 12 };
    static const char *const dpmc[] = { "DPM level", "Engine", "Memory", "VDDC", "VDDCI", "PCIe" };
    static const int16 wd[] = { 16, 18, 18, 16, 16, 16 };
    static const char *const connector_cols[] = { "Connector", "Monitor", "Detection", "Active" };
    static const int16 connector_weights[] = { 18, 34, 30, 10 };
    static CONST_STRPTR tab_labels[] = {
        "Card", "Clocks & voltages", "Sensors", "Memory & RM", "Display", "System", NULL
    };

    Object *lb_card = make_lb(PG_CARD, 2, two, w2);
    Object *lb_clock = make_lb(PG_CLOCK, 6, six, w6);
    Object *lb_dpm = make_lb(PG_DPM, 6, dpmc, wd);
    Object *lb_clkdet = make_lb(PG_CLKDET, 2, two, w2);
    Object *lb_sens = make_lb(PG_SENS, 2, two, w2);
    Object *lb_mem = make_lb(PG_MEM, 2, two, w2);
    Object *lb_disp = make_lb(PG_DISP, 2, two, w2);
    Object *lb_conn = make_lb(PG_CONN, 4, connector_cols, connector_weights);
    if (!lb_card || !lb_clock || !lb_dpm || !lb_clkdet || !lb_sens || !lb_mem || !lb_disp || !lb_conn)
        return NULL;

    Object *pg_clock = VLayoutObject,
        LAYOUT_AddChild, lb_clock,
        CHILD_WeightedHeight, 28,
        LAYOUT_AddChild, HLayoutObject,
            LAYOUT_AddChild, g_level = ChooserObject,
                GA_ID, GID_LEVEL,
                GA_RelVerify, TRUE,
                GA_Disabled, I->dpm_state != 1,
                CHOOSER_LabelArray, level_labels,
                CHOOSER_Selected, I->dpm_forced <= 2 ? I->dpm_forced : 0,
            End,
            CHILD_Label, LabelObject, LABEL_Text, "Performance level", End,
            LAYOUT_AddChild, ButtonObject,
                GA_ID, GID_SAVE,
                GA_RelVerify, TRUE,
                GA_Disabled, I->dpm_state != 1,
                GA_Text, "Save",
            End,
            CHILD_WeightedWidth, 0,
        End,
        CHILD_WeightedHeight, 0,
        LAYOUT_AddChild, lb_dpm,
        CHILD_WeightedHeight, 27,
        LAYOUT_AddChild, lb_clkdet,
        CHILD_WeightedHeight, 45,
    End;

    Object *pg_sens = VLayoutObject,
        LAYOUT_AddChild, VLayoutObject,
            LAYOUT_BevelStyle, BVS_GROUP,
            LAYOUT_Label, "Live (once a second)",
            LAYOUT_AddChild, g_load = FuelGaugeObject,
                GA_ID, GID_LOAD,
                FUELGAUGE_Min, 0, FUELGAUGE_Max, 100, FUELGAUGE_Level, 0,
                FUELGAUGE_Percent, TRUE, FUELGAUGE_Ticks, 10,
            End,
            CHILD_Label, LabelObject, LABEL_Text, "GPU load (sampled)", End,
            LAYOUT_AddChild, g_temp = FuelGaugeObject,
                GA_ID, GID_TEMP,
                FUELGAUGE_Min, 0, FUELGAUGE_Max, 110, FUELGAUGE_Level, 0,
                FUELGAUGE_Percent, FALSE, FUELGAUGE_Ticks, 11,
                GA_Text, t_temp,
            End,
            CHILD_Label, LabelObject, LABEL_Text, "Temperature", End,
            LAYOUT_AddChild, g_fan = FuelGaugeObject,
                GA_ID, GID_FAN,
                FUELGAUGE_Min, 0, FUELGAUGE_Max, 100, FUELGAUGE_Level, 0,
                FUELGAUGE_Percent, TRUE, FUELGAUGE_Ticks, 10,
            End,
            CHILD_Label, LabelObject, LABEL_Text, "Fan PWM", End,
        End,
        CHILD_WeightedHeight, 0,
        LAYOUT_AddChild, lb_sens,
    End;

    Object *pg_disp = VLayoutObject,
        LAYOUT_AddChild, lb_disp,
        CHILD_WeightedHeight, 0,
        LAYOUT_AddChild, lb_conn,
        CHILD_WeightedHeight, 1,
        LAYOUT_AddChild, HLayoutObject,
            LAYOUT_AddChild, g_display_choice = ChooserObject,
                GA_ID, GID_DISPLAY_CHOICE,
                GA_RelVerify, TRUE,
                CHOOSER_LabelArray, display_choices,
                CHOOSER_Selected, display_api_valid() && I->display_active < I->display_count ? I->display_active : 0,
                GA_Disabled, !display_api_valid() || I->display_count == 0,
            End,
            CHILD_Label, LabelObject, LABEL_Text, "Output", End,
            CHILD_WeightedWidth, 1,
            LAYOUT_AddChild, ButtonObject,
                GA_ID, GID_DISPLAY_APPLY,
                GA_RelVerify, TRUE,
                GA_Text, "Switch",
                GA_Disabled, !display_api_valid() || !I->display_control_ready,
            End,
            CHILD_WeightedWidth, 0,
            CHILD_WeightedHeight, 0,
            LAYOUT_AddChild, ButtonObject,
                GA_ID, GID_DISPLAY_REFRESH,
                GA_RelVerify, TRUE,
                GA_Text, "Rescan",
                GA_Disabled, !display_api_valid() || !I->display_control_ready,
            End,
            CHILD_WeightedWidth, 0,
            CHILD_WeightedHeight, 0,
        End,
    End;

    Object *pg_system = VLayoutObject,
        LAYOUT_AddChild, VLayoutObject,
            LAYOUT_BevelStyle, BVS_GROUP,
            LAYOUT_Label, "AmigaOS system restart",
            LAYOUT_AddChild, LabelObject,
                LABEL_Text, "Warm Reboot restarts AmigaOS with the same kernel modules. RadeonBoard verifies/reinstalls its hooks and radeon.chip rebinds the new BoardInfo to the resident GPU runtime.",
            End,
            LAYOUT_AddChild, ButtonObject,
                GA_ID, GID_SYSTEM_WARM,
                GA_RelVerify, TRUE,
                GA_Text, "Warm Reboot",
            End,
            LAYOUT_AddChild, LabelObject,
                LABEL_Text, "Cold Reboot performs a full system restart. RadeonInfo exits before the reboot command syncs volumes; it does not power off the QEMU host.",
            End,
            LAYOUT_AddChild, ButtonObject,
                GA_ID, GID_SYSTEM_COLD,
                GA_RelVerify, TRUE,
                GA_Text, "Cold Reboot",
            End,
        End,
        CHILD_WeightedHeight, 0,
    End;

    tabs = ClickTabObject,
        GA_ID, GID_TABS,
        GA_RelVerify, TRUE,
        GA_Text, tab_labels,
        CLICKTAB_Current, 0,
        CLICKTAB_PageGroup, PageObject,
            PAGE_Add, lb_card,
            PAGE_Add, pg_clock,
            PAGE_Add, pg_sens,
            PAGE_Add, lb_mem,
            PAGE_Add, pg_disp,
            PAGE_Add, pg_system,
        End,
    End;
    if (!tabs)
        return NULL;

    Object *w = WindowObject,
        WA_Title, "Radeon Info",
        WA_ScreenTitle, rchip_info_module(I),
        WA_DragBar, TRUE,
        WA_CloseGadget, TRUE,
        WA_SizeGadget, TRUE,
        WA_DepthGadget, TRUE,
        WA_Activate, TRUE,
        WA_InnerWidth, 760,
        WA_InnerHeight, 520,
        WINDOW_Position, WPOS_CENTERSCREEN,
        WINDOW_ParentGroup, VLayoutObject,
            LAYOUT_SpaceOuter, TRUE,
            LAYOUT_AddChild, tabs,
        End,
    End;
    return w;
}

/* ---- main -------------------------------------------------------------- */
int main(void)
{
    int rc = 0;
    struct MsgPort *tport = NULL;
    struct TimeRequest *treq = NULL;
    BOOL timer_open = FALSE, timer_busy = FALSE;

    I = (const struct RChipInfo *)IExec->FindNamedMemory(RCHIP_INFO_SPACE, RCHIP_INFO_NAME);
    if (!rchip_info_valid(I)) {
        struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info",
            I ? "The Radeon-Skeleton info block has another version.\n"
                "Install matching RadeonInfo and chip modules."
              : "No Radeon-Skeleton chip is active\n(no shared driver info block found).",
            "OK", NULL, NULL };
        IIntuition->EasyRequestArgs(NULL, &es, NULL, NULL);
        return 5;
    }
    __asm__ volatile("sync" ::: "memory");

    scan_libraries();
    build_display_choices();
    tport = (struct MsgPort *)IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    if (tport)
        treq = (struct TimeRequest *)IExec->AllocSysObjectTags(ASOT_IOREQUEST,
                    ASOIOR_Size, sizeof(struct TimeRequest), ASOIOR_ReplyPort, tport, TAG_DONE);
    if (treq && !IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)treq, 0))
        timer_open = TRUE;
    if (!timer_open) {
        printf("RadeonInfo: timer.device not available\n");
        rc = 10;
        goto out;
    }

    win_obj = make_gui();
    if (!win_obj) {
        printf("RadeonInfo: could not create the window objects\n");
        rc = 10;
        goto out;
    }

    uint32 live_sclk = sclk_khz();
    fill_card();
    fill_clock(live_sclk);
    fill_sens(live_sclk, temperature(), fan_percent(), 0, FALSE, NULL);
    fill_mem();
    fill_disp();
    fill_connectors();
    display_generation_seen = display_api_valid() ? I->display_generation : 0;

    win = RA_OpenWindow(win_obj);
    if (!win) {
        printf("RadeonInfo: could not open the window\n");
        rc = 10;
        goto out;
    }
    refresh_display_chooser();
    update_display_controls();

    uint32 sigwin = 0;
    IIntuition->GetAttr(WINDOW_SigMask, win_obj, &sigwin);
    uint32 sigtim = 1UL << tport->mp_SigBit;
    struct radeon_load_sample ls={0};
    BOOL ni=!strcmp(I->chip,"cayman");
    uint32 period=ni?5000u:50000u, report_ticks=ni?200u:20u;
    BOOL done = FALSE;

    treq->Request.io_Command = TR_ADDREQUEST;
    treq->Time.Seconds = 0;
    treq->Time.Microseconds = period;
    IExec->SendIO((struct IORequest *)treq);
    timer_busy = TRUE;

    while (!done) {
        uint32 got = IExec->Wait(sigwin | sigtim | SIGBREAKF_CTRL_C);
        if (got & SIGBREAKF_CTRL_C)
            done = TRUE;
        if (got & sigtim) {
            IExec->WaitIO((struct IORequest *)treq);
            timer_busy = FALSE;
            radeon_load_add(&ls,rreg(GRBM_STATUS),ni?rreg(0xc114):0xffffffffu);
            static uint32 ticks;
            if (++ticks >= report_ticks) { /* approx once per second */
                ticks = 0;
                uint32 load = radeon_load_percent(&ls);
                int temp = temperature(), fan = fan_percent();
                live_sclk = sclk_khz();
                set_gauge(g_load, load, !ls.valid?"n/a":(ni && !ls.busy && ls.movement)?"active; busy not captured":NULL);
                if (temp >= 0) snprintf(t_temp, sizeof(t_temp), "%d \xb0" "C", temp);
                else snprintf(t_temp, sizeof(t_temp), "-");
                set_gauge(g_temp, temp >= 0 ? (uint32)temp : 0, t_temp);
                set_gauge(g_fan, fan >= 0 ? (uint32)fan : 0, fan >= 0 ? NULL : "n/a");
                fill_clock(live_sclk);
                fill_sens(live_sclk, temp, fan, load, ls.valid != 0, &ls);
                fill_mem();
                fill_disp();
                if (display_api_valid()) {
                    if (I->display_generation != display_generation_seen) {
                        __asm__ volatile("sync" ::: "memory");
                        display_generation_seen = I->display_generation;
                        fill_connectors();
                        build_display_choices();
                        refresh_display_chooser();
                    }
                    display_request_complete();
                    update_display_controls();
                }
                radeon_load_clear(&ls);
            }
            if (!done) {
                treq->Request.io_Command = TR_ADDREQUEST;
                treq->Time.Seconds = 0;
                treq->Time.Microseconds = period;
                IExec->SendIO((struct IORequest *)treq);
                timer_busy = TRUE;
            }
        }
        if (got & sigwin) {
            uint32 result;
            uint16 code = 0;
            while ((result = RA_HandleInput(win_obj, &code)) != WMHI_LASTMSG) {
                switch (result & WMHI_CLASSMASK) {
                case WMHI_CLOSEWINDOW:
                    done = TRUE;
                    break;
                case WMHI_GADGETUP:
                    if ((result & WMHI_GADGETMASK) == GID_TABS) {
                        uint32 c = 0;
                        IIntuition->GetAttr(CLICKTAB_Current, tabs, &c);
                        cur_page = (int)c;
                    } else if ((result & WMHI_GADGETMASK) == GID_LEVEL) {
                        /* radeon.chip's DPM monitor applies it within 0.1 s */
                        uint32 c = 0;
                        IIntuition->GetAttr(CHOOSER_Selected, g_level, &c);
                        if (c <= 2)
                            ((struct RChipInfo *)I)->dpm_force_req = 1 + c;
                    } else if ((result & WMHI_GADGETMASK) == GID_SAVE) {
                        /* ENV: for now, ENVARC: for the next start; radeon.chip
                         * reads ENV:radeon.chip/dpm_level once after boot */
                        uint32 c = 0;
                        IIntuition->GetAttr(CHOOSER_Selected, g_level, &c);
                        if (c > 2 || !IDOS->SetVar("radeon.chip/dpm_level", level_env[c], -1,
                                                   GVF_GLOBAL_ONLY | GVF_SAVE_VAR)) {
                            struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info",
                                "Could not save ENVARC:radeon.chip/dpm_level.", "OK", NULL, NULL };
                            IIntuition->EasyRequestArgs(win, &es, NULL, NULL);
                        }
                    } else if ((result & WMHI_GADGETMASK) == GID_DISPLAY_APPLY) {
                        uint32 c = 0;
                        IIntuition->GetAttr(CHOOSER_Selected, g_display_choice, &c);
                        if (display_api_valid() && c < I->display_count && I->display[c].connected && I->display[c].edid_valid)
                            submit_display_request(c + 1);
                        else {
                            struct EasyStruct es = { sizeof(struct EasyStruct), 0, "Radeon Info",
                                "Select a connected monitor with a valid EDID first.", "OK", NULL, NULL };
                            IIntuition->EasyRequestArgs(win, &es, NULL, NULL);
                        }
                    } else if ((result & WMHI_GADGETMASK) == GID_DISPLAY_REFRESH) {
                        submit_display_request(RCHIP_DISPLAY_REQ_REFRESH);
                    } else if ((result & WMHI_GADGETMASK) == GID_SYSTEM_WARM) {
                        request_reboot(TRUE, &done);
                    } else if ((result & WMHI_GADGETMASK) == GID_SYSTEM_COLD) {
                        request_reboot(FALSE, &done);
                    }
                    break;
                }
            }
        }
    }

out:
    if (timer_busy) {
        IExec->AbortIO((struct IORequest *)treq);
        IExec->WaitIO((struct IORequest *)treq);
    }
    if (win_obj) {
        IIntuition->DisposeObject(win_obj);   /* also the gadgets and pages */
        win = NULL;
    }
    for (int i = 0; i < PG_NUM; i++) {
        IListBrowser->FreeListBrowserList(&P[i].list);
        if (P[i].ci)
            IListBrowser->FreeLBColumnInfo(P[i].ci);
    }
    if (timer_open)
        IExec->CloseDevice((struct IORequest *)treq);
    if (treq)
        IExec->FreeSysObject(ASOT_IOREQUEST, treq);
    if (tport)
        IExec->FreeSysObject(ASOT_PORT, tport);
    return rc;
}
