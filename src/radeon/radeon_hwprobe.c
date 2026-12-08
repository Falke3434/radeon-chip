/*
 * radeon_hwprobe.c -- the stage-0 report of the shell tool radeon_probe.
 * Tool only: it loads a VBIOS from a file (radeon_bios_file.c, newlib
 * stdio), which radeon.chip cannot link.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "radeon/radeon_hw.h"
#include "radeon/radeon_golden.h"
#include "rchip/rchip_info.h"

/* Tool only: snprintf is not available in radeon.chip (no libc). */
static const char *radeon_mmu_attr_str(uint32 a, char *buf, int len)
{
    int n = 0;
    buf[0] = 0;
    if (a == 0xFFFFFFFFu) { snprintf(buf, len, "n/a"); return buf; }
#define ADDF(bit, name) do { if (a & (bit)) \
        n += snprintf(buf + n, len - n, "%s%s", n ? "|" : "", name); } while (0)
    ADDF(MEMATTRF_WRITETHROUGH, "WT");
    ADDF(MEMATTRF_CACHEINHIBIT, "CI");
    ADDF(MEMATTRF_COHERENT,     "M");
    ADDF(MEMATTRF_GUARDED,      "G");
#undef ADDF
    if (!(a & (MEMATTRF_WRITETHROUGH | MEMATTRF_CACHEINHIBIT)))
        n += snprintf(buf + n, len - n, "%scopy-back", n ? "|" : "");
    return buf;
}


/* ---- MMU attribute map ---------------------------------------------------
 * Walks a range and prints runs of equal attributes, so one run shows which
 * part of the aperture the running driver made cached (WT) or left
 * cache-inhibited (CI).  Read-only.  step: bytes between samples. */
static void mmu_map(struct RadeonState *rs, const char *what, uint32 base, uint32 size,
                    uint32 step)
{
    struct ExecBase *SysBase = *(struct ExecBase **)4;
    struct MMUIFace *IMMU = (struct MMUIFace *)
        rs->IExec->GetInterface((struct Library *)SysBase, "mmu", 1, NULL);
    char b[40];
    uint32 run_start = base, cur = 0;
    uint32 off;
    BOOL have = FALSE;

    if (!IMMU) { DRAD("MMU map: no mmu interface"); return; }
    for (off = 0; off < size; off += step) {
        uint32 a = IMMU->GetMemoryAttrs((APTR)(base + off), 0);
        if (!have) { cur = a; have = TRUE; run_start = base + off; }
        else if (a != cur) {
            DRAD("MMU map %s: 0x%08lx..0x%08lx  %s (0x%lx)", what,
                 (unsigned long)run_start, (unsigned long)(base + off - 1),
                 radeon_mmu_attr_str(cur, b, sizeof b), (unsigned long)cur);
            cur = a; run_start = base + off;
        }
    }
    if (have)
        DRAD("MMU map %s: 0x%08lx..0x%08lx  %s (0x%lx)", what,
             (unsigned long)run_start, (unsigned long)(base + size - 1),
             radeon_mmu_attr_str(cur, b, sizeof b), (unsigned long)cur);
    rs->IExec->DropInterface((struct Interface *)IMMU);
}

/* ---- CPU read speed -------------------------------------------------------
 * Sequential 32-bit reads over `len` bytes, repeated until >= 100 ms have
 * passed; returns MB/s (0 if the clock does not run).  Block sizes 16 KB
 * (L1), 256 KB (L2) and 8 MB (beyond the caches) show whether reads are
 * cached and how fast the bus is. */
static unsigned long read_speed(const volatile uint32 *p, uint32 len)
{
    uint32 words = len / 4, sink = 0;
    unsigned long t0 = radeon_jiffies(), t1;
    unsigned long long bytes = 0;

    if (!t0) return 0;
    do {
        for (uint32 i = 0; i < words; i += 8)
            sink += p[i] + p[i + 1] + p[i + 2] + p[i + 3] +
                    p[i + 4] + p[i + 5] + p[i + 6] + p[i + 7];
        bytes += len;
        t1 = radeon_jiffies();
    } while (t1 - t0 < 100);
    if (sink == 0x12345678u) DRAD("(sink)");      /* keep the loop */
    return (unsigned long)(bytes / 1024 / 1024 * 1000 / (t1 - t0));
}

/* ---- --watch: how much does the running driver use the GPU? ------------
 * Polls GRBM_STATUS and the read/write pointers of the CP ring and the two
 * SI DMA rings as fast as the bus allows (read-only, works in shared mode),
 * for rs->watch_s seconds and prints one line per second:
 *   busy    share of samples with GUI_ACTIVE set (graphics engine working)
 *   CP/DMA  dwords the engine consumed (rptr advance), and how often wptr
 *           moved (a submission).  A ring is small (4 KB = 1024 dwords)
 *           and the sampling is far faster than it can wrap.
 *   dpm     (Southern Islands, 0.60d) share of samples per DPM level the
 *           SMC ran, the level and target at the end of the second, the
 *           engine and memory clock from the PLLs, temperature, fan duty
 * Run it while using the Workbench under RadeonHD.chip and again under
 * radeon.chip with the same actions, then compare. */
#define W_GRBM        0x8010u
#define W_CP_CNTL     0xc104u
#define W_CP_RPTR     0x8700u
#define W_CP_WPTR     0xc114u
#define W_DMA_CNTL    0xd000u
#define W_DMA_RPTR    0xd008u
#define W_DMA_WPTR    0xd00cu
#define W_DMA1        0x800u

struct wring {
    uint32 cntl_reg, rptr_reg, wptr_reg, unit;  /* unit: pointer step in dwords (1) or bytes (4) */
    uint32 size_dw, last_r, last_w;
    unsigned long used, subs, total_used, total_subs;
    BOOL on;
};

static void wring_init(struct RadeonState *rs, struct wring *w, uint32 cntl_reg,
                       uint32 rptr_reg, uint32 wptr_reg, BOOL cp)
{
    uint32 c = rad_rreg32(rs, cntl_reg);
    memset(w, 0, sizeof(*w));
    w->cntl_reg = cntl_reg; w->rptr_reg = rptr_reg; w->wptr_reg = wptr_reg;
    if (cp) {
        w->on = c != 0xffffffffu && (c & 0x3f) != 0;
        if (rs->chip == CHIP_CAYMAN && (rad_rreg32(rs, 0x86d8) & 0x14000000u)) w->on = FALSE;
        w->unit = 1;
        w->size_dw = w->on && (c & 0x3f) < 22 ? 2u << (c & 0x3f) : 0;
    } else {
        w->on = (c & 1) != 0;                   /* DMA ring: 4 << log2 bytes, pointers in bytes */
        w->unit = 4;
        w->size_dw = (uint32)(((uint64)4 << ((c >> 1) & 0x1F)));
    }
    if (!w->size_dw || w->size_dw > (1u << 22)) w->on = FALSE;
    w->last_r = rad_rreg32(rs, rptr_reg) / w->unit;
    w->last_w = rad_rreg32(rs, wptr_reg) / w->unit;
}

static void wring_sample(struct RadeonState *rs, struct wring *w)
{
    if (!w->on) return;
    uint32 r = rad_rreg32(rs, w->rptr_reg) / w->unit;
    uint32 wp = rad_rreg32(rs, w->wptr_reg) / w->unit;
    r %= w->size_dw;
    if (r != w->last_r) {
        w->used += (r + w->size_dw - w->last_r) % w->size_dw;
        w->last_r = r;
    }
    if (wp != w->last_w) { w->subs++; w->last_w = wp; }
}

static void wring_line(struct wring *w, const char *name, char *out, size_t n)
{
    if (!w->on) { snprintf(out, n, " %s off", name); return; }
    snprintf(out, n, " %s %lu dwords in %lu submits", name, w->used, w->subs);
    w->total_used += w->used; w->total_subs += w->subs;
    w->used = w->subs = 0;
}

static void watch_gpu(struct RadeonState *rs)
{
    struct wring cp, d0, d1;
    unsigned long t0, now, next, samples = 0, busy = 0, tsamples = 0, tbusy = 0;
    unsigned long lvl[16];
    unsigned sec = 0, k;
    BOOL si = rs->chip >= CHIP_TAHITI && rs->chip <= CHIP_HAINAN;
    BOOL ni = rs->chip==CHIP_CAYMAN;
    const struct RChipInfo *info = radeon_probe_driver_info(rs);
    uint32 ref = 0;

    if ((si || ni) && !radeon_atom_ref_clock(rs, &ref))
        ref = info && info->ref_khz ? info->ref_khz : 27000;
    for (k = 0; k < 16; k++) lvl[k] = 0;

    if (!radeon_time_open(rs->IExec) || !radeon_jiffies()) {
        DRAD("watch: no time base"); return;
    }
    wring_init(rs, &cp, W_CP_CNTL, W_CP_RPTR, W_CP_WPTR, TRUE);
    wring_init(rs, &d0, W_DMA_CNTL, W_DMA_RPTR, W_DMA_WPTR, FALSE);
    wring_init(rs, &d1, W_DMA_CNTL + W_DMA1, W_DMA_RPTR + W_DMA1, W_DMA_WPTR + W_DMA1, FALSE);
    DRAD("watch: sampling %u s -- use the Workbench now (rings: CP %lu dwords, DMA0 %s, DMA1 %s)",
         rs->watch_s, (unsigned long)cp.size_dw, d0.on ? "on" : "off", d1.on ? "on" : "off");
    t0 = radeon_jiffies();
    next = t0 + 1000;
    do {
        wring_sample(rs, &cp); wring_sample(rs, &d0); wring_sample(rs, &d1);
        samples++;
        if (rad_rreg32(rs, W_GRBM) & 0x80000000u) busy++;
        if (si || ni) lvl[(rad_rreg32(rs, ni?0x66c:0x798) >> 4) & 0xf]++;     /* current DPM level */
        now = radeon_jiffies();
        if (now >= next) {
            char a[64], b[64], c[64];
            wring_line(&cp, "CP", a, sizeof a);
            wring_line(&d0, "DMA0", b, sizeof b);
            wring_line(&d1, "DMA1", c, sizeof c);
            DRAD("watch: %us: busy %lu%% (%lu samples);%s;%s;%s", ++sec,
                 samples ? busy * 100 / samples : 0, samples, a, b, c);
            if (si || ni) {
                struct radeon_si_live lv;
                char pl[96];
                size_t p = 0;
                radeon_si_live_read(rs, ref, &lv);
                pl[0] = 0;
                for (k = 0; k < 16; k++)
                    if (lvl[k] && p < sizeof pl - 16)
                        p += (size_t)snprintf(pl + p, sizeof pl - p, "%s%u:%lu%%", p ? " " : "", k,
                                              samples ? lvl[k] * 100 / samples : 0);
                /* memory clock: the level's value from radeon.chip's info block
                 * (what Linux reports); the MPLL decode only fits the boot setting */
                {
                    const struct RChipInfo *in = radeon_probe_driver_info(rs);
                    unsigned long mk = (unsigned long)lv.mclk_khz / 1000;
                    const char *src = "MPLL, boot setting only";
                    if (in && in->dpm_state == 1 &&
                        lv.cur_level < in->dpm_n_levels && lv.cur_level < 8) {
                        mk = (unsigned long)in->dpm_level[lv.cur_level].mclk / 1000;
                        src = "level table";
                    }
                    if (ni) {
                        uint32 ad=rad_rreg32(rs,0x624),ad2=rad_rreg32(rs,0x628),dq=rad_rreg32(rs,0x62c),dq2=rad_rreg32(rs,0x630);
                        uint32 live=0;
                        if (ad==rad_rreg32(rs,0x624) && ad2==rad_rreg32(rs,0x628) && dq==rad_rreg32(rs,0x62c) && dq2==rad_rreg32(rs,0x630))
                            live=rchip_info_ni_mclk(in,ad,ad2,dq,dq2);
                        if (live) DRAD("watch: %us: NI MCLK %lu.%03lu MHz (live PLL decode/match)",sec,(unsigned long)(live/1000),(unsigned long)(live%1000));
                        else DRAD("watch: %us: NI MCLK PLL decode/match unavailable",sec);
                        if (in && in->dpm_state==1 && lv.cur_level<in->dpm_n_levels && lv.cur_level<8)
                            DRAD("watch: %us: NI DPM %s; levels %s; current %lu target %lu; SCLK %lu kHz, MCLK %lu MHz, VDDC %lu mV, VDDCI %lu mV (level table), %ld C, fan n/a",
                                 sec,in->dpm_forced==2?"high":in->dpm_forced==1?"low":"auto",pl,
                                 (unsigned long)lv.cur_level,(unsigned long)lv.target_level,(unsigned long)lv.sclk_khz,mk,
                                 (unsigned long)in->dpm_level[lv.cur_level].vddc,(unsigned long)in->dpm_level[lv.cur_level].vddci,(long)lv.temp_c);
                        else DRAD("watch: %us: NI levels %s; current %lu target %lu; SCLK %lu kHz, MCLK/voltage/fan unavailable, %ld C",
                                  sec,pl,(unsigned long)lv.cur_level,(unsigned long)lv.target_level,(unsigned long)lv.sclk_khz,(long)lv.temp_c);
                    } else DRAD("watch: %us: dpm: time per level %s; now level %lu (target %lu), engine %lu MHz (SPLL), "
                         "memory %lu MHz (%s), %ld C, fan %ld%%", sec, pl, (unsigned long)lv.cur_level,
                         (unsigned long)lv.target_level, (unsigned long)lv.sclk_khz / 1000,
                         mk, src, (long)lv.temp_c, (long)lv.fan_pct);
                }
                for (k = 0; k < 16; k++) lvl[k] = 0;
            }
            tsamples += samples; tbusy += busy; samples = busy = 0;
            next += 1000;
        }
    } while (now - t0 < (unsigned long)rs->watch_s * 1000);
    DRAD("watch: total: busy %lu%%; CP %lu dwords in %lu submits; DMA0 %lu in %lu; DMA1 %lu in %lu",
         tsamples ? tbusy * 100 / tsamples : 0, cp.total_used, cp.total_subs,
         d0.total_used, d0.total_subs, d1.total_used, d1.total_subs);
}

static void bench_reads(struct RadeonState *rs)
{
    static const uint32 sizes[3] = { 16 * 1024, 256 * 1024, 8 * 1024 * 1024 };
    const char *names[3] = { "16 KB", "256 KB", "8 MB" };
    uint32 *ram = (uint32 *)malloc(8 * 1024 * 1024 + 64);

    if (!radeon_time_open(rs->IExec) || !radeon_jiffies()) {
        DRAD("bench: no time base"); free(ram); return;
    }
    if (rs->vram_aperture < 8 * 1024 * 1024) {
        DRAD("bench: aperture smaller than 8 MB"); free(ram); return;
    }
    for (int i = 0; i < 3; i++) {
        unsigned long v, r = 0;
        read_speed((volatile uint32 *)rs->vram_base, sizes[i]);        /* warm-up */
        v = read_speed((volatile uint32 *)rs->vram_base, sizes[i]);
        if (ram) {
            for (uint32 k = 0; k < sizes[i] / 4; k++) ram[k] = k;
            read_speed(ram, sizes[i]);
            r = read_speed(ram, sizes[i]);
        }
        DRAD("bench: CPU reads %-6s  VRAM %5lu MB/s   system RAM %5lu MB/s",
             names[i], v, r);
    }
    free(ram);
}

const struct RChipInfo *radeon_probe_driver_info(struct RadeonState *rs)
{
    const struct RChipInfo *in;
    uint8 b = 0, d = 0, f = 0;
    if (!rs || !rs->IExec || !rs->IExec->FindNamedMemory || !rs->pci || !rs->shared)
        return NULL;
    in = (const struct RChipInfo *)rs->IExec->FindNamedMemory(RCHIP_INFO_SPACE, RCHIP_INFO_NAME);
    if (!rchip_info_valid(in) || in->vendor != rs->vendor || in->device != rs->device)
        return NULL;
    rs->pci->GetAddress(&b, &d, &f);
    return in->bus == b && in->dev == d && in->fn == f ? in : NULL;
}

BOOL radeon_hw_probe(struct RadeonState *rs, uint16 want_device,
                     const char *rom_path, enum radeon_family chip_override)
{
    BOOL unsupported;

    g_radeon_iexec = rs->IExec;

    if (!radeon_pci_open(rs, want_device))
        return FALSE;

    {
        const struct RChipInfo *in = radeon_probe_driver_info(rs);
        if (in) DRAD("active driver: %s %s (PCI %u:%u.%u)", rchip_info_module(in),
                     in->driver, (unsigned)in->bus, (unsigned)in->dev, (unsigned)in->fn);
        else DRAD("active driver: %s", rs->shared ? "external or unknown (no matching Radeon-Skeleton info block)" : "none (probe has exclusive access)");
    }
    if (!radeon_hw_setup_regs(rs, chip_override, &unsupported)) {
        if (unsupported)
            return TRUE;    /* PCI part worked; report that */
        if (!rs->mem_space_off)
            return FALSE;
        goto bios_stage;
    }

    /* Status */
    radeon_card_posted(rs);
    radeon_read_vram_size(rs);
    DRAD("VRAM aperture (BAR%d): @0x%08lx size 0x%lx; VRAM total: %lu MB%s",
         rs->vram_bar, (unsigned long)rs->vram_base,
         (unsigned long)rs->vram_aperture,
         (unsigned long)(rs->vram_size / (1024 * 1024)),
         rs->vram_size_suspect ? " (register had garbage, corrected)" : "");
    /* How the CPU currently maps the card: tells which driver set which
     * cache mode (WT = write-through, CI = cache-inhibited, G = guarded). */
    {
        char b1[40], b2[40], b3[40];
        uint32 last = rs->vram_base + (rs->vram_aperture ? rs->vram_aperture - 4096 : 0);
        DRAD("MMU attrs: VRAM first page %s, VRAM last page %s, registers %s "
             "(raw 0x%lx / 0x%lx / 0x%lx)",
             radeon_mmu_attr_str(radeon_mmu_get_attrs(rs->IExec, rs->vram_base), b1, sizeof b1),
             radeon_mmu_attr_str(radeon_mmu_get_attrs(rs->IExec, last), b2, sizeof b2),
             radeon_mmu_attr_str(radeon_mmu_get_attrs(rs->IExec, rs->mmio_base), b3, sizeof b3),
             (unsigned long)radeon_mmu_get_attrs(rs->IExec, rs->vram_base),
             (unsigned long)radeon_mmu_get_attrs(rs->IExec, last),
             (unsigned long)radeon_mmu_get_attrs(rs->IExec, rs->mmio_base));
    }
    /* Where exactly the running driver changed the cache mode */
    if (rs->vram_aperture) {
        mmu_map(rs, "VRAM", rs->vram_base, rs->vram_aperture, 64 * 1024);
        if (rs->vram_aperture > 4 * 1024 * 1024)       /* fine map of the top 4 MB */
            mmu_map(rs, "VRAM top", rs->vram_base + rs->vram_aperture - 4 * 1024 * 1024,
                    4 * 1024 * 1024, 4096);
    }
    if (rs->mmio_size)
        mmu_map(rs, "registers", rs->mmio_base, rs->mmio_size, 4096);
    if (rs->bench && rs->vram_aperture)
        bench_reads(rs);
    if (rs->watch_s && rs->mmio_base && !rs->regs_dead)
        watch_gpu(rs);
    if (rs->regs_check && rs->mmio_base && !rs->regs_dead)
        radeon_golden_report(rs);
    if (rs->report_hw && rs->mmio_base && !rs->regs_dead)
        radeon_report_hw(rs);
    if (rs->io_bar >= 0)
        DRAD("I/O BAR%d: port 0x%08lx size 0x%lx (not used; ATOM IIO goes over MMIO)",
             rs->io_bar, (unsigned long)rs->io_base, (unsigned long)rs->io_size);
    if (rs->regs_dead)
        DRAD("CONFIG_MEMSIZE reads 0xFFFFFFFF: register BAR does not answer");
    else
        DRAD("posted: %s%s", rs->posted ? "yes" : "NO",
             rs->posted_by_crtc ? " (CRTC running)" : "");

    /* What the card is doing right now (read-only, both modes) */
    radeon_dump_state(rs);

bios_stage:
    /* BIOS + ATOM (parse only; touches memory, not the card) */
    if (rom_path) {
        if (radeon_bios_load(rs, rom_path) && rs->bios_kind == RADEON_BIOS_ATOM) {
            if (radeon_atom_available())
                radeon_atom_setup(rs);
            else
                DRAD("ATOM image OK, but this build has no atom.c (ATOM=1)");
        }
    } else {
        DRAD("no ROM file given: skipping BIOS/ATOM stage");
    }
    return TRUE;
}
