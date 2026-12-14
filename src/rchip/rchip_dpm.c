/* SPDX-License-Identifier: MIT */
/*
 * rchip_dpm.c -- dynamic power management in radeon.chip (0.60).
 *
 * Linux radeon (Southern Islands, radeon.dpm=1) enables DPM in
 * radeon_pm_init() early in si_init(): the SMC starts in the boot state
 * (the clocks the card came up with).  After the first mode set
 * radeon_pm_late_init() sets the thermal range and switches to the
 * performance state; from then on the SMC moves between the levels of that
 * state by load.  radeon.chip does the same (radeon_si_dpm_glue.c):
 *   rchip_dpm_init()    where 0.54..0.59 raised the clocks statically
 *                       (radeon_atom_raise_clocks); if DPM cannot be
 *                       started the static path is taken as before;
 *   rchip_dpm_display() after every mode set (rchip_scanout.c), and once
 *                       with the firmware mode when there is no mode
 *                       setting (rchip_modes.c);
 *   monitor task (0.60d) from late init: services RadeonInfo display
 *                       requests every 100 ms and, when DPM is active,
 *                       samples live values and writes one line every 5 s
 *                       into the debug log (busy share, time per level,
 *                       PLL clocks, temperature, fan).
 * Every call that may change clocks holds accel_mutex and waits for both
 * engines first (Linux holds ring_lock and waits for the rings).
 */
#include "rchip/rchip.h"
#include "radeon/radeon_dpm.h"
#include "radeon/radeon_golden.h"
#include <devices/timer.h>
#include <exec/exectags.h>
#include <dos/dos.h>
#include <dos/var.h>
#include <dos/dostags.h>
#include <proto/dos.h>
#include "radeon/radeon_telemetry.h"

/* "1920x1080" or "no display" (0.61: DPMS off) -- no sprintf in the chip */
static const char *dpm_mode_name(const struct radeon_mode *m)
{
    static char buf[24];
    char *p = buf;
    unsigned long v[2];
    if (!m)
        return "no display";
    v[0] = m->hdisplay;
    v[1] = m->vdisplay;
    for (int k = 0; k < 2; k++) {
        char tmp[12];
        int n = 0;
        do { tmp[n++] = (char)('0' + v[k] % 10); v[k] /= 10; } while (v[k] && n < 11);
        while (n) *p++ = tmp[--n];
        if (k == 0) *p++ = 'x';
    }
    *p = 0;
    return buf;
}

static void monitor_start(struct RChip *rc);
static volatile BOOL dpm_changing;
static struct RChip *g_mon_rc;
static BOOL monitor_tried;

static void dpm_idle(void *ctx)
{
    rchip_accel_idle_locked((struct RChip *)ctx);
}

/* what the clocks block of the info structure and RadeonInfo show */
static void dpm_clk_info(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    struct radeon_dpm_status st;
    radeon_dpm_si_status(rs, &st);
    if (st.state != RADEON_DPM_ACTIVE)
        return;
    rs->clk.flags |= RADEON_CLK_VALID | RADEON_CLK_PP | RADEON_CLK_MC_UCODE;
    rs->clk.boot_sclk = st.boot_sclk_khz;
    rs->clk.boot_mclk = st.boot_mclk_khz;
    rs->clk.boot_vddc = st.boot_vddc_mv;
    if (st.n_levels) {
        const struct radeon_dpm_level *hi = &st.level[st.n_levels - 1];
        rs->clk.pp_sclk = hi->sclk_khz;
        rs->clk.pp_mclk = hi->mclk_khz;
        rs->clk.pp_vddc = hi->vddc_mv;
        rs->clk.pp_vddci = hi->vddci_mv;
    }
    rs->clk.pp_states = st.num_ps;
    rs->clk.sclk = radeon_dpm_si_current_sclk(rs);
    rs->clk.mclk = radeon_dpm_si_current_mclk(rs);
    if (rs->chip == CHIP_CAYMAN) {
        uint32 cur = radeon_dpm_si_current_level(rs);
        rs->clk.vddc = cur < st.n_levels ? st.level[cur].vddc_mv :
                      (!st.n_levels && cur==0 ? st.boot_vddc_mv : 0);
        rs->clk.vddci = cur < st.n_levels ? st.level[cur].vddci_mv :
                       (!st.n_levels && cur==0 ? st.boot_vddci_mv : 0);
    }
    rs->clk_sclk_khz = 0;               /* no static engine clock: no 850 MHz fallback */
}

BOOL rchip_dpm_init(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    uint32 ref = 0;

    if (!rs->atom || rs->shared || (rs->chip != CHIP_CAYMAN && (rs->chip < CHIP_TAHITI || rs->chip > CHIP_HAINAN)))
        return FALSE;
    {
        uint8 *p = (uint8 *)&rs->clk;
        for (uint32 i = 0; i < sizeof(rs->clk); i++) p[i] = 0;
    }
    rs->clk_sclk_khz = 0;
    if (radeon_atom_ref_clock(rs, &ref))
        rs->clk.ref_khz = ref;
    /* Linux si_init_golden_registers() runs before radeon_pm_init(): 0.61
     * writes the whole table just before this (rchip_init.c), including
     * MC_SEQ_PMG_PG_HWCNTL, which 0.54..0.60 wrote here on its own */
    DCHIP("dpm: starting Linux %s DPM", rs->chip==CHIP_CAYMAN?"NI":"SI");
    dpm_changing = TRUE;
    BOOL started = radeon_dpm_si_init(rs, dpm_idle, rc);
    dpm_changing = FALSE;
    if (!started) {
        DCHIP("dpm: not started%s", (rs->clk.flags & RADEON_CLK_NI_DPM_UNSAFE)?"; partial NI hardware start, no ATOM fallback":"; clocks are set statically as before");
        return FALSE;
    }
    dpm_clk_info(rc);
    DCHIP("dpm: running in the boot state (engine %lu MHz, memory %lu MHz); the power "
          "state is chosen at the end of the init", (unsigned long)rs->clk.sclk / 1000,
          (unsigned long)rs->clk.mclk / 1000);
    return TRUE;
}

/* the end of Linux radeon_modeset_init(): radeon_pm_late_init (late
 * enable, first power state change) before the first mode set */
/* 0.60f: performance level as Linux power_dpm_force_performance_level
 * (radeon_pm.c radeon_set_dpm_forced_performance_level -> si_dpm
 * force_performance_level): 0 auto (the SMC picks by load), 1 low, 2 high.
 * radeon.chip starts with high: under AmigaOS the 3D engine is busy only
 * 10..25 % even in games (the CPU is the limit) and the SMC stays at the
 * lowest level, while every wait for a drawing operation takes longer
 * there (log 0.60d/e).  Thermal protection and the fan stay with the SMC
 * at every level.  Changed by RadeonInfo (at once) and by
 * ENV:radeon.chip/dpm_level = auto|low|high (read once after boot). */
#define DPM_LEVEL_DEFAULT  2
static const char *const g_level_name[] = { "auto", "low", "high" };
static uint32 g_level = 0;              /* what is set now */

static BOOL dpm_set_level(struct RChip *rc, uint32 level, const char *why)
{
    BOOL ok;
    if (rc->resetting || level > 2 || !radeon_dpm_si_active())
        return FALSE;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    ok = rchip_accel_idle_checked_locked(rc);
    if (ok) {
        dpm_changing = TRUE;
        ok = radeon_dpm_si_force(&rc->rs, level);
        dpm_changing = FALSE;
    }
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (ok) {
        g_level = level;
        if(rc->rs.chip==CHIP_CAYMAN && level==0) DCHIP("dpm: Cayman AUTO SMC accepted; actual level transitions require monitor observation");
        if (rc->rs.chip==CHIP_CAYMAN) dpm_clk_info(rc);
        DCHIP("dpm: performance level %s (%s)", g_level_name[level], why);
        rchip_dpm_info(rc);
    } else {
        DCHIP("dpm: performance level %s refused (%s)", g_level_name[level], why);
        if (rc->rs.chip==CHIP_CAYMAN) rchip_dpm_info(rc);
    }
    return ok;
}

static void monitor_start(struct RChip *rc);

void rchip_dpm_late(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    struct radeon_dpm_status st;

    if (!radeon_dpm_si_active()) {
        if (rc->kms) monitor_start(rc);
        return;
    }
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if(!rchip_accel_idle_checked_locked(rc)) {
        if(rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        DCHIP("dpm: late state change skipped (GPU completion uncertain)");
        if (rc->kms) monitor_start(rc);
        return;
    }
    dpm_changing = TRUE;
    if (rs->chip == CHIP_CAYMAN)
        radeon_dpm_si_display(rs, rc->crtc,
            rc->crtc>=0 && rc->fw_mode.clock ? &rc->fw_mode : NULL);
    else radeon_dpm_si_late(rs);
    dpm_changing = FALSE;
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);

    radeon_dpm_si_status(rs, &st);
    if (st.state != RADEON_DPM_ACTIVE) {
        DCHIP("dpm: late enable failed; PM state not confirmed");
        rchip_dpm_info(rc);
        if (rc->kms) monitor_start(rc);
        return;
    }
    dpm_clk_info(rc);
    DCHIP("dpm: late enable done, now level %lu (engine %lu MHz, memory %lu MHz), %ld C",
          (unsigned long)radeon_dpm_si_current_level(rs),
          (unsigned long)radeon_dpm_si_current_sclk(rs) / 1000,
          (unsigned long)radeon_dpm_si_current_mclk(rs) / 1000,
          (long)radeon_dpm_si_temp(rs) / 1000);
    rchip_dpm_info(rc);
    if(rs->chip==CHIP_CAYMAN)
        DCHIP("dpm: Cayman VBIOS fan metadata: no_fan %u, tach pulses %u, fan table %u/%u/%u (0.01 percent); firmware policy preserved, PWM/RPM hardware readback unavailable",
              (unsigned)st.no_fan,(unsigned)st.fan_pulses,(unsigned)st.fan_pwm_min,(unsigned)st.fan_pwm_med,(unsigned)st.fan_pwm_high);
    dpm_set_level(rc, DPM_LEVEL_DEFAULT,
                  "default; RadeonInfo or ENV:radeon.chip/dpm_level = auto|low|high change it");
    if (rc->kms) monitor_start(rc);
}

void rchip_dpm_display(struct RChip *rc, const struct radeon_mode *m)
{
    struct RadeonState *rs = &rc->rs;
    struct radeon_dpm_status st;
    uint32 i;

    if (rc->resetting || !radeon_dpm_si_active())
        return;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if(!rchip_accel_idle_checked_locked(rc)) {
        if(rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        DCHIP("dpm: display state change skipped (GPU completion uncertain)"); return;
    }
    dpm_changing = TRUE;
    radeon_dpm_si_display(rs, rc->crtc, m);
    dpm_changing = FALSE;
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);

    radeon_dpm_si_status(rs, &st);
    if (st.state != RADEON_DPM_ACTIVE) {
        DCHIP("dpm: display state change failed; PM state not confirmed");
        rchip_dpm_info(rc);
        return;
    }
    dpm_clk_info(rc);
    DCHIP("dpm: %s: state class 0x%04lx, %lu level(s), now level %lu (engine %lu MHz, memory %lu MHz), "
          "%ld C, fan %s",
          dpm_mode_name(m),
          (unsigned long)st.ps_class, (unsigned long)st.n_levels,
          (unsigned long)radeon_dpm_si_current_level(rs),
          (unsigned long)radeon_dpm_si_current_sclk(rs) / 1000,
          (unsigned long)radeon_dpm_si_current_mclk(rs) / 1000,
          (long)radeon_dpm_si_temp(rs) / 1000,
          st.no_fan ? "none" : rs->chip==CHIP_CAYMAN ? "control/PWM not verified (NI)" : st.ucode_fan ? "controlled by the SMC (VBIOS fan table)" : "VBIOS default");
    for (i = 0; i < st.n_levels; i++)
        DCHIP("dpm:   level %lu: engine %lu MHz, memory %lu MHz, VDDC %u mV, VDDCI %u mV, PCIe gen %u",
              (unsigned long)i, (unsigned long)st.level[i].sclk_khz / 1000,
              (unsigned long)st.level[i].mclk_khz / 1000, (unsigned)st.level[i].vddc_mv,
              (unsigned)st.level[i].vddci_mv, (unsigned)st.level[i].pcie_gen + 1);
    rchip_dpm_info(rc);
    monitor_start(rc);
}

/* ---------------------------------------------------------------------
 * 0.60d monitor.  Direct register reads only (radeon_si_live_read), no
 * lock needed, nothing written.  Every 5 s one line; a line that would
 * only repeat the idle line before it is written at most once a minute.
 * --------------------------------------------------------------------- */
#define MON_SAMPLE_US   100000
#define MON_SAMPLES     50              /* 5 s */

/* "k:pp%" (space before all but the first), no C library in the chip */
static uint32 put_level(char *b, uint32 p, uint32 k, uint32 pct)
{
    char d[4];
    int n = 0;
    if (p) b[p++] = ' ';
    if (k >= 10) b[p++] = (char)('0' + k / 10);
    b[p++] = (char)('0' + k % 10);
    b[p++] = ':';
    do { d[n++] = (char)('0' + pct % 10); pct /= 10; } while (pct && n < 3);
    while (n) b[p++] = d[--n];
    b[p++] = '%';
    return p;
}

/* ENV:radeon.chip/dpm_level, read once after boot by a DOS process
 * (Exec tasks may not call DOS file functions).  It waits until ENV:
 * exists (the Startup-Sequence assigns it and copies ENVARC: there),
 * gives the copy 5 s, reads the variable and leaves the wish in the info
 * block's request field, where the monitor applies it. */
static void env_main(void)
{
    struct ExecIFace *IExec = g_mon_rc ? g_mon_rc->IExec : NULL;
    struct Library *DOSBase;
    struct DOSIFace *IDOS;
    volatile uint32 *req = rchip_info_force_req();
    char v[16];
    int tries;

    if (!IExec || !req)
        return;
    DOSBase = IExec->OpenLibrary("dos.library", 50);
    if (!DOSBase)
        return;
    IDOS = (struct DOSIFace *)IExec->GetInterface(DOSBase, "main", 1, NULL);
    if (!IDOS) {
        IExec->CloseLibrary(DOSBase);
        return;
    }
    for (tries = 0; tries < 300; tries++) {         /* up to 10 minutes */
        BPTR l = IDOS->Lock("ENV:", SHARED_LOCK);   /* no requester: NP_WindowPtr -1 */
        if (l) {
            IDOS->UnLock(l);
            IDOS->Delay(250);
            if (IDOS->GetVar("radeon.chip/dpm_level", v, sizeof(v), GVF_GLOBAL_ONLY) > 0) {
                char c = v[0] | 0x20;
                if (c == 'a' || c == 'l' || c == 'h') {
                    *req = 1 + (c == 'a' ? 0 : c == 'l' ? 1 : 2);
                    DCHIP("dpm: ENV:radeon.chip/dpm_level = %s", v);
                } else
                    DCHIP("dpm: ENV:radeon.chip/dpm_level = \"%s\" not understood (auto, low or high)", v);
            }
            /* 0.60h, test switch: off = no mesa.library buffer in card memory */
            if (IDOS->GetVar("radeon.chip/rm_vram", v, sizeof(v), GVF_GLOBAL_ONLY) > 0) {
                char c0 = v[0] | 0x20, c1 = v[1] | 0x20;
                BOOL off = c0 == '0' || c0 == 'n' || (c0 == 'o' && c1 == 'f');
                rchip_rm_set_vram(!off);
                DCHIP("rm: ENV:radeon.chip/rm_vram = %s -- mesa.library buffers %s", v,
                      off ? "only in main memory (GTT), as RadeonHD.chip gives them out"
                          : "in card memory where the flags ask for it (default)");
            }
            if (IDOS->GetVar("radeon.chip/rm_vram3", v, sizeof(v), GVF_GLOBAL_ONLY) > 0) {
                char c0 = v[0] | 0x20, c1 = v[1] | 0x20;
                BOOL off = c0 == '0' || c0 == 'n' || (c0 == 'o' && c1 == 'f');
                rchip_rm_set_vram3(!off);
                DCHIP("rm: ENV:radeon.chip/rm_vram3 = %s -- CPU-visible card memory (heap 3) %s", v,
                      off ? "not used" : "used where the flags ask for it (default)");
            }
            if (IDOS->GetVar("radeon.chip/defer_2d", v, sizeof(v), GVF_GLOBAL_ONLY) > 0) {
                char c0 = v[0] | 0x20, c1 = v[1] | 0x20;
                BOOL off = c0 == '0' || c0 == 'n' || (c0 == 'o' && c1 == 'f');
                rchip_rm_set_defer_2d(!off);
                DCHIP("rm: ENV:radeon.chip/defer_2d = %s -- 2D state %s", v,
                      off ? "restored after every mesa.library command buffer"
                          : "restored before the next 2D operation (default)");
            }
            break;
        }
        IDOS->Delay(100);
    }
    IExec->DropInterface((struct Interface *)IDOS);
    IExec->CloseLibrary(DOSBase);
}

/* from the monitor task once dos.library is there */
static BOOL env_start(struct ExecIFace *IExec)
{
    struct Library *DOSBase = IExec->OpenLibrary("dos.library", 50);
    struct DOSIFace *IDOS;
    BOOL ok = FALSE;

    if (!DOSBase)
        return FALSE;
    IDOS = (struct DOSIFace *)IExec->GetInterface(DOSBase, "main", 1, NULL);
    if (IDOS) {
        ok = IDOS->CreateNewProcTags(NP_Entry, (APTR)env_main,
                                     NP_Name, RCHIP_LIB_NAME " dpm settings",
                                     NP_WindowPtr, (APTR)-1,
                                     NP_Child, FALSE,
                                     TAG_END) != NULL;
        if (!ok)
            DCHIP("dpm: no process for ENV:radeon.chip/dpm_level -- stays %s", g_level_name[g_level]);
        IExec->DropInterface((struct Interface *)IDOS);
    }
    IExec->CloseLibrary(DOSBase);
    return TRUE;                /* dos.library was there: do not try again */
}

static void monitor_main(void)
{
    struct RChip *rc = g_mon_rc;
    struct ExecIFace *IExec;
    struct MsgPort *port = NULL;
    struct TimeRequest *tr = NULL;
    uint32 lvl[16], busy = 0, n = 0, quiet = 0, i;
    int32 last_temp = -100;
    uint32 last_level = 99;
    uint32 auto_seen=0; BOOL auto_reported=FALSE;
    uint32 auto_samples=0;
    BOOL env_tried = FALSE;
    uint32 env_wait = 0;
    struct radeon_load_sample ni_load={0};

    if (!rc || !rc->IExec)
        return;
    IExec = rc->IExec;
    port = (struct MsgPort *)IExec->AllocSysObjectTags(ASOT_PORT, TAG_END);
    if (port)
        tr = (struct TimeRequest *)IExec->AllocSysObjectTags(ASOT_IOREQUEST,
                ASOIOR_Size, sizeof(struct TimeRequest), ASOIOR_ReplyPort, port, TAG_END);
    if (!tr || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) != 0) {
        DCHIP("dpm/control: no timer.device -- display requests and DPM monitor unavailable");
        rchip_info_display_control_ready(FALSE);
        if (tr) IExec->FreeSysObject(ASOT_IOREQUEST, tr);
        if (port) IExec->FreeSysObject(ASOT_PORT, port);
        return;
    }
    rchip_info_display_control_ready(TRUE);
    DCHIP("dpm/control: monitor running (display requests every 100 ms; DPM telemetry when active)");
    for (i = 0; i < 16; i++) lvl[i] = 0;
    while (!rc->resetting) {
        struct radeon_si_live lv;
        /* Fast NI read-only sampling, but keep the power-state/SMC update
         * cadence at 100ms. SI path is unchanged. */
        unsigned sub=rc->rs.chip==CHIP_CAYMAN?20:1;
        for(unsigned j=0;j<sub;j++) {
            tr->Request.io_Command = TR_ADDREQUEST;
            tr->Time.Seconds = 0;
            tr->Time.Microseconds = MON_SAMPLE_US/sub;
            IExec->DoIO((struct IORequest *)tr);
            if (rc->resetting) return; /* Exec reset owns the old task/resources */
            if(sub>1 && radeon_dpm_si_active())
                radeon_load_add(&ni_load,rad_rreg32(&rc->rs,0x8010),rad_rreg32(&rc->rs,0xc114));
        }
        rchip_info_display_process(rc);
        if (!radeon_dpm_si_active())
            continue;
        {
            volatile uint32 *req = rchip_info_force_req();
            if (req && *req) {
                uint32 r = *req;
                *req = 0;
                if (r >= 1 && r <= 3 && r - 1 != g_level)
                    dpm_set_level(rc, r - 1, "asked by a tool");
            }
            if (!env_tried && ++env_wait >= 50) {  /* every 5 s until DOS is up */
                env_wait = 0;
                env_tried = env_start(IExec);
            }
        }
        radeon_si_live_read(&rc->rs, rc->rs.clk.ref_khz, &lv);
        if(rc->rs.chip==CHIP_CAYMAN) {
            if(g_level==0 && lv.cur_level<3 && lv.cur_level==lv.target_level && lv.sclk_khz && lv.temp_c>=0) {
                /* Match the actual SPLL clock against the selected table
                 * entry (1% or 1 MHz tolerance). Never count a transient. */
                uint32 nominal=radeon_dpm_si_current_sclk(&rc->rs);
                uint32 delta=lv.sclk_khz>nominal?lv.sclk_khz-nominal:nominal-lv.sclk_khz;
                if(nominal && delta<=nominal/100+1000u) { auto_seen|=1u<<lv.cur_level; auto_samples++; }
                if(!auto_reported && (auto_seen&(auto_seen-1))) {
                    DCHIP("dpm: Cayman AUTO observed multiple valid hardware levels (mask %lx); thermal/fan regulation not proven",(unsigned long)auto_seen);
                    auto_reported=TRUE;
                }
            } else if(g_level!=0) { auto_seen=0; auto_samples=0; auto_reported=FALSE; }
        }
        lvl[lv.cur_level & 15]++;
        if (lv.gui_busy) busy++;
        if (++n < MON_SAMPLES)
            continue;
        {
            BOOL same = busy == 0 && ni_load.busy == 0 && ni_load.movement == 0 && lvl[lv.cur_level & 15] == n && lv.cur_level == last_level &&
                        lv.temp_c >= last_temp - 1 && lv.temp_c <= last_temp + 1;
            if(rc->rs.chip==CHIP_CAYMAN && g_level==0 && (!same || quiet>=11 || auto_samples==n)) {
                uint32 pm=rad_rreg32(&rc->rs,0x63c), th=rad_rreg32(&rc->rs,0x72c);
                DCHIP("dpm: Cayman AUTO evidence levels %lx, valid matched samples %lu; thermal register protection %s, threshold %lu C; fan PWM/RPM not verified",
                      (unsigned long)auto_seen,(unsigned long)auto_samples,
                      pm==0xffffffffu || th==0xffffffffu?"unreadable":(pm&4u)?"disabled":"enabled",
                      (unsigned long)(th==0xffffffffu?0:(th>>14)&255u));
            }
            if (!same || ++quiet >= 12) {
                char pl[96];
                uint32 p = 0, k;
                for (k = 0; k < 16 && p < sizeof(pl) - 12; k++)
                    if (lvl[k])
                        p = put_level(pl, p, k, lvl[k] * 100 / n);
                pl[p] = 0;
                /* '%' goes in through %s: DebugPrintF is not printf */
                /* engine clock from the SPLL; memory clock as Linux reports it
                 * (si_dpm_get_current_mclk: the level's value) -- the MPLL
                 * decode is only right for the boot setting (0.60d showed 699
                 * for 1400 MHz) */
                if (rc->rs.chip==CHIP_CAYMAN) {
                    DCHIP("dpm: Cayman sampled GPU busy %lu%s (%lu/%lu valid); CP submissions seen in %lu/%lu intervals (not utilization)",
                          (unsigned long)radeon_load_percent(&ni_load),ni_load.valid?"%":" unavailable",
                          (unsigned long)ni_load.busy,(unsigned long)ni_load.valid,
                          (unsigned long)ni_load.movement,(unsigned long)ni_load.intervals);
                    DCHIP("dpm: 5 s: sampled 3D engine busy %lu%s, time per level %s; now level %lu (target %lu, %s), engine %lu.%03lu MHz (SPLL), memory %lu MHz (level table), %ld C, fan n/a (NI PWM/RPM not decoded)",
                          (unsigned long)radeon_load_percent(&ni_load), ni_load.valid?"%":" unavailable", pl, (unsigned long)lv.cur_level,
                          (unsigned long)lv.target_level, g_level_name[g_level],
                          (unsigned long)lv.sclk_khz / 1000, (unsigned long)lv.sclk_khz % 1000,
                          (unsigned long)radeon_dpm_si_current_mclk(&rc->rs) / 1000, (long)lv.temp_c);
                } else DCHIP("dpm: 5 s: 3D engine busy %lu%s, time per level %s; now level %lu (target %lu, %s), "
                      "engine %lu MHz (SPLL), memory %lu MHz, %ld C, fan %ld%s",
                      (unsigned long)(busy * 100 / n), "%", pl, (unsigned long)lv.cur_level,
                      (unsigned long)lv.target_level, g_level_name[g_level],
                      (unsigned long)lv.sclk_khz / 1000,
                      (unsigned long)radeon_dpm_si_current_mclk(&rc->rs) / 1000,
                      (long)lv.temp_c, (long)lv.fan_pct, "%");
                quiet = 0;
                last_temp = lv.temp_c;
                last_level = lv.cur_level;
            }
        }
        for (i = 0; i < 16; i++) lvl[i] = 0;
        busy = n = 0;
        auto_samples=0;
        radeon_load_clear(&ni_load);
    }
}

static void monitor_start(struct RChip *rc)
{
    if (monitor_tried || !rc || !rc->kms || rc->resetting)
        return;
    monitor_tried = TRUE;
    g_mon_rc = rc;
    if (!rc->IExec->CreateTaskTags(RCHIP_LIB_NAME " dpm/control monitor", 0,
                                   (CONST_APTR)monitor_main, 16384, TAG_END)) {
        DCHIP("dpm/control: no task -- RadeonInfo display requests unavailable");
        rchip_info_display_control_ready(FALSE);
    }
}

void rchip_dpm_forget(void)
{
    g_mon_rc = NULL;
    monitor_tried = FALSE;
    dpm_changing = FALSE;
    g_level = 0;
    radeon_dpm_si_forget();
}

BOOL rchip_dpm_reset_stop(struct RChip *rc)
{
    if (dpm_changing) {
        DCHIP("reboot: DPM transition interrupted; no unsafe power-state change");
        return FALSE;
    }
    return radeon_dpm_si_shutdown(&rc->rs);
}
