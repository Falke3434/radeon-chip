/* SPDX-License-Identifier: MIT */
/*
 * rchip_modes.c -- radeon.chip's screen modes.
 *
 * Source of the modes, in this order:
 *   1. mode setting works (radeon_kms.c found the monitor and read its
 *      EDID): the monitor's modes, and the EDID goes to graphics.library
 *      for its automatic monitor detection (callback at BoardInfo+1714);
 *   2. otherwise the mode the firmware left on the CRTC (its timing read
 *      back; the pixel clock is not read from the PLL, 60 Hz assumed);
 *   3. no CRTC running at all: a list of VESA/CEA timings, so that
 *      Picasso96 has modes (without mode setting there is no picture).
 *
 * Every mode becomes one Picasso96 Resolution with a ModeInfo per depth
 * (8 bit CLUT, 16 bit R5G6B5, 32 bit A8R8G8B8).  Its slot (index in
 * rc->modes + 1) is part of the DisplayID; rchip_scanout.c finds the
 * timing kept with it by size.
 *
 * Pixel clocks: Picasso96 expects PixelClockCount clocks in ascending
 * order, GetPixelClock(index) and ResolvePixelClock (nearest index); with
 * automatic monitor detection graphics.library builds its own modes from
 * the EDID against them.  The display PLL reaches any clock up to the
 * output's limit, so the table covers 20 MHz up to that limit (or the
 * highest mode clock) evenly in at most 255 steps.
 */

#include "rchip/rchip.h"
#include <graphics/displayinfo.h>
#include <graphics/modeid.h>

/* 3: no CRTC running.  Clock in kHz; flags: sync polarity. */
#define NH RADEON_MODE_NHSYNC
#define NV RADEON_MODE_NVSYNC
static const struct radeon_mode vesa_modes[] = {
    /* clock   hdisp hss   hse   htot  vdisp vss   vse   vtot  flags      */
    {  25175,   640,  656,  752,  800,  480,  490,  492,  525, NH | NV }, /* DMT */
    {  40000,   800,  840,  968, 1056,  600,  601,  605,  628, 0 },       /* DMT */
    {  65000,  1024, 1048, 1184, 1344,  768,  771,  777,  806, NH | NV }, /* DMT */
    {  74250,  1280, 1390, 1430, 1650,  720,  725,  730,  750, 0 },       /* CEA */
    { 108000,  1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, 0 },       /* DMT */
    {  88750,  1440, 1488, 1520, 1600,  900,  903,  909,  926, NV },      /* CVT-RB */
    { 162000,  1600, 1664, 1856, 2160, 1200, 1201, 1204, 1250, 0 },       /* DMT */
    { 148500,  1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 0 },       /* CEA */
    { 154000,  1920, 1968, 2000, 2080, 1200, 1203, 1209, 1235, NV },      /* CVT-RB */
};
#undef NH
#undef NV

/* Picasso96 mode classes used: 1 CHUNKY, 2 HICOLOR, 4 TRUEALPHA */
static const struct { int mode_class; UBYTE depth; } depths[] = {
    { 1,  8 }, { 2, 16 }, { 4, 32 },
};

static BOOL resolution_exists(struct RChip *rc, struct BoardInfo *bi, UWORD w, UWORD h)
{
    struct ExecIFace *IExec = rc->IExec;
    for (struct Node *n = IExec->GetHead((struct List *)&bi->ResolutionsList);
         n; n = IExec->GetSucc(n)) {
        struct Resolution *r = (struct Resolution *)n;
        if (r->Width == w && r->Height == h)
            return TRUE;
    }
    return FALSE;
}

static char *put_uint(char *p, UWORD v)
{
    char d[6];
    int n = 0;
    do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = d[--n];
    return p;
}

/* One Resolution with its ModeInfos. */
static BOOL add_resolution(struct RChip *rc, struct BoardInfo *bi,
                           const struct radeon_mode *m, ULONG slot)
{
    struct ExecIFace *IExec = rc->IExec;
    UWORD w = m->hdisplay, h = m->vdisplay;
    UBYTE flags = ((m->flags & RADEON_MODE_NHSYNC) ? GMF_HPOLARITY : 0) |
                  ((m->flags & RADEON_MODE_NVSYNC) ? GMF_VPOLARITY : 0);

    if (!w || !h)
        return FALSE;
    if (resolution_exists(rc, bi, w, h))
        return FALSE;                   /* one timing per size */

    struct Resolution *res = (struct Resolution *)IExec->AllocVecTags(
        sizeof(struct Resolution), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (!res) {
        DCHIP("modes: out of memory for %ux%u", (unsigned)w, (unsigned)h);
        return FALSE;
    }
    res->P96ID[0] = 'R'; res->P96ID[1] = 'T'; res->P96ID[2] = 'G';
    res->P96ID[3] = '-'; res->P96ID[4] = (char)('0' + bi->BoardNum % 10);
    res->P96ID[5] = ':';
    {
        char *p = res->Name;
        for (const char *q = "Radeon:"; *q; ) *p++ = *q++;
        p = put_uint(p, w);
        *p++ = 'x';
        p = put_uint(p, h);
        *p = '\0';
    }
    res->Node.ln_Name = res->P96ID;
    res->DisplayID    = 0x00050000 | ((slot & 0xFF) << 8);
    res->Width        = w;
    res->Height       = h;
    res->Flags        = P96F_FAMILY;
    res->BoardInfo    = bi;

    int made = 0;
    for (unsigned d = 0; d < sizeof(depths) / sizeof(depths[0]); d++) {
        struct ModeInfo *mi = (struct ModeInfo *)IExec->AllocVecTags(
            sizeof(struct ModeInfo), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
        if (!mi)
            continue;
        mi->Width        = w;
        mi->Height       = h;
        mi->Depth        = depths[d].depth;
        mi->Flags        = flags;
        mi->HorTotal     = m->htotal;
        mi->HorBlankSize = (UWORD)(m->htotal - w);
        mi->HorSyncStart = (UWORD)(m->hsync_start - w);
        mi->HorSyncSize  = (UWORD)(m->hsync_end - m->hsync_start);
        mi->VerTotal     = m->vtotal;
        mi->VerBlankSize = (UWORD)(m->vtotal - h);
        mi->VerSyncStart = (UWORD)(m->vsync_start - h);
        mi->VerSyncSize  = (UWORD)(m->vsync_end - m->vsync_start);
        mi->PixelClock   = m->clock * 1000;
        mi->clock        = (UBYTE)rchip_clock_index(rc, m->clock);
        mi->clock_div    = 1;
        res->Modes[depths[d].mode_class] = mi;
        made++;
    }
    if (!made) {
        IExec->FreeVec(res);
        DCHIP("modes: out of memory for %ux%u", (unsigned)w, (unsigned)h);
        return FALSE;
    }
    IExec->AddTail((struct List *)&bi->ResolutionsList, (struct Node *)res);
    DCHIP("modes: %s, %lu kHz, DisplayID 0x%08lx", res->Name,
          (unsigned long)m->clock, (unsigned long)res->DisplayID);
    return TRUE;
}

static void offer_mode(struct RChip *rc, struct BoardInfo *bi, const struct radeon_mode *m)
{
    if (!m || rc->n_modes >= RADEON_KMS_MAX_MODES)
        return;
    if (!add_resolution(rc, bi, m, (ULONG)rc->n_modes + 1))
        return;
    struct RChipMode *r = &rc->modes[rc->n_modes++];
    r->w        = m->hdisplay;
    r->h        = m->vdisplay;
    r->clock_hz = m->clock * 1000;
    r->tm       = *m;
}

#define CLK_MIN_KHZ  20000
#define CLK_STEPS    255                /* indices 1..255 (UBYTE clock index) */

uint32 rchip_clock_khz(const struct RChip *rc, uint32 index)
{
    if (!rc->clk_count || index >= rc->clk_count)
        return 0;
    return rc->clk_min + (index ? index - 1 : 0) * rc->clk_step;
}

uint32 rchip_clock_index(const struct RChip *rc, uint32 khz)
{
    if (rc->clk_count < 2)
        return 1;
    if (khz <= rc->clk_min)
        return 1;
    uint32 i = (khz - rc->clk_min + rc->clk_step / 2) / rc->clk_step + 1;
    return i < rc->clk_count ? i : rc->clk_count - 1;
}

static void clock_table(struct RChip *rc, uint32 max_khz)
{
    if (max_khz < CLK_MIN_KHZ + 1000)
        max_khz = CLK_MIN_KHZ + 1000;
    uint32 span = max_khz - CLK_MIN_KHZ;
    rc->clk_min   = CLK_MIN_KHZ;
    rc->clk_step  = (span + CLK_STEPS - 2) / (CLK_STEPS - 1);
    rc->clk_count = span / rc->clk_step + 2;             /* + index 0 */
    if (rc->clk_min + (rc->clk_count - 2) * rc->clk_step < max_khz)
        rc->clk_count++;
}

/* EDID for graphics.library's automatic monitor detection: a node in the
 * list at BoardInfo+1714 whose callback copies the EDID out. */
static LONG edid_callback(APTR entry, ULONG p2, ULONG p3, ULONG p4,
                          UBYTE *outBuf, ULONG totalBytes)
{
    (void)entry; (void)p2; (void)p3; (void)p4;
    const uint8 *edid;
    int len = radeon_kms_get_edid(&edid);

    if (!outBuf || totalBytes == 0 || len <= 0) {
        DCHIP("EDID: requested, none available");
        return 0;
    }
    ULONG n = totalBytes < (ULONG)len ? totalBytes : (ULONG)len;
    for (ULONG i = 0; i < n; i++)
        outBuf[i] = edid[i];
    DCHIP("EDID: %lu bytes handed to graphics.library", (unsigned long)n);
    return 1;
}

static void register_edid(struct RChip *rc, struct BoardInfo *bi)
{
    struct ExecIFace *IExec = rc->IExec;
    uint32 gate = boardinfo_edid_gate(bi);

    if (gate <= BOARDINFO_EDID_GATE_MIN) {
        DCHIP("EDID: no monitor list in this graphics.library (gate %lu)", (unsigned long)gate);
        return;
    }
    uint8 *entry = (uint8 *)IExec->AllocVecTags(128,
        AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (!entry) {
        DCHIP("EDID: out of memory");
        return;
    }
    static const char disp_name[] = "Radeon";
    *(const char **)(entry + 10)       = disp_name;
    *(uint32 *)(entry + 32)            = 40;
    *(uint32 *)(entry + 36)            = 100;
    *(struct BoardInfo **)(entry + 40) = bi;
    *(APTR *)(entry + 44)              = (APTR)(entry + 64);
    *(APTR *)(entry + 56)              = (APTR)edid_callback;
    IExec->AddTail((struct List *)boardinfo_edid_modelist(bi), (struct Node *)entry);
    DCHIP("EDID: callback registered");
}

static void rchip_modes_build(struct RChip *rc, struct BoardInfo *bi)
{
    struct RadeonState *rs = &rc->rs;
    struct RChipTiming t;
    const struct radeon_mode *list[RADEON_KMS_MAX_MODES];
    int n = 0;
    uint32 max_khz = 0;
    const char *src;

    rc->n_modes = 0;
    rc->hw_w = rc->hw_h = 0;
    if (rchip_scanout_read_timing(rs, rc->crtc, &t)) {
        struct radeon_mode *f = &rc->fw_mode;
        f->hdisplay    = t.width;
        f->hsync_start = (uint16)(t.width + t.hsync_start);
        f->hsync_end   = (uint16)(f->hsync_start + t.hsync_size);
        f->htotal      = t.htotal;
        f->vdisplay    = t.height;
        f->vsync_start = (uint16)(t.height + t.vsync_start);
        f->vsync_end   = (uint16)(f->vsync_start + t.vsync_size);
        f->vtotal      = t.vtotal;
        f->clock       = (uint32)t.htotal * t.vtotal * 60 / 1000;
        f->flags       = ((t.flags & GMF_HPOLARITY) ? RADEON_MODE_NHSYNC : 0) |
                         ((t.flags & GMF_VPOLARITY) ? RADEON_MODE_NVSYNC : 0);
        rc->hw_w = t.width;
        rc->hw_h = t.height;

        BOOL kms_ok = rs->atom && radeon_kms_init(rs, rc->crtc);
        if (kms_ok) {
            for (int i = 0; i < radeon_kms_mode_count() && n < RADEON_KMS_MAX_MODES; i++)
                if (radeon_kms_get_mode(i))
                    list[n++] = radeon_kms_get_mode(i);
            max_khz = radeon_kms_max_clock();
        }
        if (n) {
            rc->kms = TRUE;
            src = "monitor (EDID), mode setting active";
        } else {
            rc->kms = FALSE;
            list[n++] = f;
            src = "firmware mode only";
        }
    } else {
        rc->kms = FALSE;
        for (unsigned i = 0; i < sizeof(vesa_modes) / sizeof(vesa_modes[0]); i++)
            list[n++] = &vesa_modes[i];
        src = "VESA list (no CRTC running, no picture)";
    }

    /* clock table first: the ModeInfos take their clock index from it */
    for (int i = 0; i < n; i++)
        if (list[i]->clock > max_khz)
            max_khz = list[i]->clock;
    clock_table(rc, max_khz);
    for (int c = 1; c <= 4; c++)
        if (c != 3)
            bi->PixelClockCount[c] = rc->clk_count;
    DCHIP("modes: pixel clocks %lu..%lu kHz in steps of %lu kHz (%lu entries)",
          (unsigned long)rchip_clock_khz(rc, 1),
          (unsigned long)rchip_clock_khz(rc, rc->clk_count - 1),
          (unsigned long)rc->clk_step, (unsigned long)rc->clk_count);

    if (rc->kms)
        register_edid(rc, bi);
    for (int i = 0; i < n; i++)
        offer_mode(rc, bi, list[i]);
    DCHIP("modes: %d offered -- %s", rc->n_modes, src);
}

void rchip_modes_init(struct RChip *rc, struct BoardInfo *bi)
{
    rchip_modes_build(rc, bi);
}

