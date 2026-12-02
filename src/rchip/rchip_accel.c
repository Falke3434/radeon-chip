/* SPDX-License-Identifier: MIT */
/*
 * rchip_accel.c -- 2D acceleration with the asynchronous DMA engine
 * (Southern Islands: Tahiti, Pitcairn, Cape Verde, Oland).
 *
 * The DMA engine needs no microcode.  Ring setup as Linux
 * cayman_dma_resume() (radeon/ni_dma.c, used for Cayman and SI), with
 * the big-endian settings Linux uses (ring and IB fetch swapped 8in32),
 * without read-pointer write-back (the read pointer is read from its
 * register).  Packets: COPY in its dword form (Linux
 * cayman/evergreen_copy_dma) and CONSTANT_FILL (amdgpu si_dma.c), both
 * with a dword count; NOP for padding.  HDP
 * flush before the engine reads what the CPU wrote, HDP invalidate after
 * it wrote (amdgpu si.c si_flush_hdp / si_invalidate_hdp).
 *
 * The engine addresses VRAM physically (MC address = FB_LOCATION base +
 * offset); GART/VM stay off, as the firmware left them.  Whether that
 * works is checked once at start: a fill and a copy into a test area,
 * read back by the CPU.  The fill test also tells in which byte order
 * the engine writes the fill value.  Any failure: acceleration off,
 * graphics.library draws everything.
 *
 * BIF_BLITTER is set, as RadeonHD.chip does (0.25): graphics.library keeps
 * every bitmap in card memory and the engines blit between them (window
 * drag, scrolling, compositing).  What no engine does (icons with alpha,
 * anti-aliased text) it draws with the CPU in uncached VRAM, reading it
 * too -- see the "stats:" lines (calls handed back to graphics.library).
 * Before 0.17 this was slower (0.7 to 0.11; NOBLITTER tooltype of
 * PCIGraphics.card confirmed it): only fills and copies were accelerated.
 * Every accelerated call waits until the engine is idle before it returns:
 * graphics.library draws into card memory with the CPU without always
 * calling WaitBlitter first.
 *
 * Accelerated: FillRect, BlitRect, BlitRectNoMaskComplete (SrcCopy,
 * Clear, Set) on card memory, dword-aligned rows.  Only these main slots
 * are replaced.
 *
 * How graphics.library 54.256 fills the drawing slots (disassembly):
 * before HardwareInit it puts a marker into every slot -- the address of
 * a byte in its data section, NOT code.  After HardwareInit it compares
 * each slot with its marker; a slot still holding it gets
 * graphics.library's own software routine, the main slot and its *FB
 * slot alike.  So: a marker must never be called, and the software
 * routine only exists in the *FB slot, and only after HardwareInit.  A
 * case the engine cannot do therefore goes to bi->xxxFB, read at call
 * time; rchip_cpu.c only if that slot still holds the marker or is
 * empty.
 * Overlapping copies inside one bitmap (scrolling) go through a scratch
 * buffer in bands, with a wait between reading and writing.
 *
 * Register offsets: radeon sid.h / nid.h (DMA_*, SRBM), amdgpu
 * bif_3_0_d.h (HDP_MEM_COHERENCY_FLUSH_CNTL 0x1520 * 4 = 0x5480, same as
 * radeon sid.h) and oss_1_0_d.h (HDP_DEBUG0 0x0BCC * 4 = 0x2F30).
 */

#include "rchip/rchip.h"
#include <devices/timer.h>
#include <exec/exectags.h>

#define DMA_RB_CNTL                       0xd000
#define   DMA_RB_ENABLE                   (1u << 0)
#define   DMA_RB_SWAP_ENABLE              (1u << 9)
#define   DMA_RPTR_WRITEBACK_SWAP_ENABLE  (1u << 13)
#define DMA_RB_BASE                       0xd004
#define DMA_RB_RPTR                       0xd008
#define DMA_RB_WPTR                       0xd00c
#define DMA_RB_RPTR_ADDR_HI               0xd01c
#define DMA_RB_RPTR_ADDR_LO               0xd020
#define DMA_IB_CNTL                       0xd024
#define   DMA_IB_ENABLE                   (1u << 0)
#define   DMA_IB_SWAP_ENABLE              (1u << 4)
#define   CMD_VMID_FORCE                  (1u << 31)
#define DMA_CNTL                          0xd02c
#define   CTXEMPTY_INT_ENABLE             (1u << 28)
#define DMA_STATUS_REG                    0xd034
#define   DMA_IDLE                        (1u << 0)
#define DMA_SEM_INCOMPLETE_TIMER_CNTL     0xd044
#define DMA_SEM_WAIT_FAIL_TIMER_CNTL      0xd048
#define HDP_MEM_COHERENCY_FLUSH_CNTL      0x5480
#define HDP_DEBUG0                        0x2f30
#define REG_MC_VM_FB_LOCATION             0x2024

#define DMA_PACKET(cmd, b, t, s, n)  ((((uint32)(cmd) & 0xF) << 28) | \
                                      (((uint32)(b) & 0x1) << 26) |  \
                                      (((uint32)(t) & 0x1) << 23) |  \
                                      (((uint32)(s) & 0x1) << 22) |  \
                                      (((uint32)(n) & 0xFFFFF) << 0))
#define DMA_PACKET_COPY            0x3
#define DMA_PACKET_CONSTANT_FILL   0xd
#define DMA_PACKET_NOP             0xf

#define DMA_MAX_BYTES     0xffff8u          /* amdgpu si_dma copy/fill max */
#define ACCEL_MIN_BYTES   1024              /* smaller: the CPU is quicker */

/* Drawing slots taken over by the DMA engine: FillRect, BlitRect,
 * BlitRectNoMaskComplete, WaitBlitter.  Tested on the card: 0.14 with them
 * boots cleanly (then without BIF_BLITTER) and the Workbench was quick; with
 * the NOBLITTER tooltype (graphics.library's routines in every slot) it
 * drew white areas first and was slow, and 0.15, which left the slots to
 * graphics.library the same way, was therefore a step back. */
#define RCHIP_DMA_SLOTS   1

/* reserved block: see rchip.h */
#define RING_DW           4096
#define RES_RING          RCHIP_RES_DMA_RING
#define RES_TEST          RCHIP_RES_TEST
#define RES_CURSOR        RCHIP_RES_CURSOR
#define RES_SCRATCH       RCHIP_RES_SCRATCH
#define SCRATCH_BYTES     0x100000

static inline void ppc_sync(void)
{
#if defined(__powerpc__) || defined(__PPC__)
    __asm__ __volatile__ ("sync" ::: "memory");
#endif
}

static inline uint32 bswap32(uint32 v)
{
    return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

/* graphics.library's markers in the *FB slots at HardwareInit time (see
 * above): never to be called. */
static APTR mark_FillRectFB, mark_BlitRectFB, mark_BlitRectNMCFB;
static APTR mark_InvertRectFB, mark_BlitTemplateFB, mark_BlitPatternFB;

static BOOL fb_usable(APTR fn, APTR mark, APTR self)
{
    return fn != NULL && fn != mark && fn != self;
}

/* ---------------------------------------------------------------------
 * Ring
 * --------------------------------------------------------------------- */
static void ring_emit(struct RChip *rc, uint32 v)
{
    rc->ring_cpu[rc->ring_wptr & (RING_DW - 1)] = v;
    rc->ring_wptr++;
    rc->ring_pending++;
}

static void dma_stop(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    rad_wreg32(rs, DMA_RB_CNTL, rad_rreg32(rs, DMA_RB_CNTL) & ~DMA_RB_ENABLE);
    rc->accel = FALSE;
}

static uint32 ring_rptr(struct RChip *rc)
{
    return (rad_rreg32(&rc->rs, DMA_RB_RPTR) >> 2) & (RING_DW - 1);
}

/* Pads to 8 dwords, makes CPU writes visible to the GPU (HDP flush) and
 * starts the engine on everything queued.  Does not wait. */
static void ring_commit(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    if (rc->ring_pending == 0)
        return;
    while (rc->ring_wptr & 7)
        ring_emit(rc, DMA_PACKET(DMA_PACKET_NOP, 0, 0, 0, 0));
    ppc_sync();
    radeon_si_gfx_touch(rs);                /* the DMA engine writes card memory */
    rad_wreg32(rs, HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)rad_rreg32(rs, HDP_MEM_COHERENCY_FLUSH_CNTL);
    rad_wreg32(rs, DMA_RB_WPTR, (rc->ring_wptr & (RING_DW - 1)) << 2);
    rc->ring_pending = 0;
    rc->ring_busy = TRUE;
}

static BOOL ring_timeout(struct RChip *rc, unsigned long t0, uint32 rptr)
{
    if (radeon_jiffies() - t0 <= 500)
        return FALSE;
    DCHIP("accel: DMA engine timeout (rptr %lu, wptr %lu, status 0x%08lx) "
          "-- acceleration off", (unsigned long)rptr,
          (unsigned long)(rc->ring_wptr & (RING_DW - 1)),
          (unsigned long)rad_rreg32(&rc->rs, DMA_STATUS_REG));
    dma_stop(rc);
    return TRUE;
}

/* Starts what is queued and waits until the engine is idle; then the
 * CPU may read and write board memory again (HDP invalidate).
 * FALSE: timeout, acceleration off. */
static BOOL ring_kick_wait(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;

    ring_commit(rc);
    if (!rc->ring_busy)
        return TRUE;
    uint32 want = rc->ring_wptr & (RING_DW - 1);
    unsigned long t0 = radeon_jiffies();
    for (;;) {
        uint32 rptr = ring_rptr(rc);
        if (rptr == want && (rad_rreg32(rs, DMA_STATUS_REG) & DMA_IDLE))
            break;
        if (ring_timeout(rc, t0, rptr))
            return FALSE;
    }
    rad_wreg32(rs, HDP_DEBUG0, 1);
    (void)rad_rreg32(rs, HDP_DEBUG0);
    rc->ring_busy = FALSE;
    rc->ring_rptr_seen = want;
    return TRUE;
}

/* Room for n more dwords: start what is queued and wait until the engine
 * has fetched far enough. */
static BOOL ring_reserve(struct RChip *rc, uint32 n)
{
    uint32 need = n + 16;
    /* last read pointer seen: the engine is at least that far */
    uint32 used = (rc->ring_wptr - rc->ring_rptr_seen) & (RING_DW - 1);
    if (RING_DW - used > need)
        return TRUE;
    ring_commit(rc);
    unsigned long t0 = radeon_jiffies();
    for (;;) {
        uint32 rptr = ring_rptr(rc);
        rc->ring_rptr_seen = rptr;
        used = (rc->ring_wptr - rptr) & (RING_DW - 1);
        if (RING_DW - used > need)
            return TRUE;
        if (ring_timeout(rc, t0, rptr))
            return FALSE;
    }
}

/* 0.61: the 3D engine failed (an operation or a wait did not finish).  Up
 * to 0.60 2D drawing with it simply stayed off; now the GPU is reset as
 * Linux radeon_gpu_reset does when a fence does not come (rchip_gfx.c),
 * which switches it on again if that works.  The caller holds accel_mutex. */
static void gfx_lost(struct RChip *rc)
{
    rc->gfx2d = FALSE;
    rchip_gfx_reset_locked(rc);
}

/* Public: wait for the engine (WaitBlitter, CPU drawing, memory freed,
 * mode switch). */
/* Both engines finished and their writes visible to the CPU: before any
 * CPU access to card memory (WaitBlitter, the CPU fallbacks, FreeCardMem). */
void rchip_accel_sync(struct RChip *rc)
{
    if (!rc || (!(rc->accel && rc->ring_busy) && !rc->gfx2d))
        return;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (rc->accel && rc->ring_busy)
        ring_kick_wait(rc);
    if (rc->gfx2d && !radeon_si_gfx_sync(&rc->rs))
        gfx_lost(rc);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
}

/* 0.60: both engines idle, for a caller that already holds accel_mutex
 * (the DPM code waits here before it changes clocks, as Linux waits for
 * the rings to drain in radeon_dpm_change_power_state_locked) */
void rchip_accel_idle_locked(struct RChip *rc)
{
    if (!rc)
        return;
    if (rc->accel && rc->ring_busy)
        ring_kick_wait(rc);
    if (rc->gfx2d && !radeon_si_gfx_sync(&rc->rs))
        gfx_lost(rc);
}

/* before the DMA engine touches card memory: the 3D engine is done */
static void gfx_idle(struct RChip *rc)
{
    if (rc->gfx2d && !radeon_si_gfx_sync(&rc->rs))
        gfx_lost(rc);
}

static BOOL emit_fill(struct RChip *rc, uint64 dst, uint32 bytes, uint32 value)
{
    while (bytes) {
        uint32 n = bytes > DMA_MAX_BYTES ? DMA_MAX_BYTES : bytes;
        if (!ring_reserve(rc, 4)) return FALSE;
        ring_emit(rc, DMA_PACKET(DMA_PACKET_CONSTANT_FILL, 0, 0, 0, n / 4));
        ring_emit(rc, (uint32)dst);
        ring_emit(rc, value);
        ring_emit(rc, (uint32)(dst >> 32) << 16);
        dst += n;
        bytes -= n;
    }
    return TRUE;
}

static BOOL emit_copy(struct RChip *rc, uint64 dst, uint64 src, uint32 bytes)
{
    while (bytes) {
        uint32 n = bytes > DMA_MAX_BYTES ? DMA_MAX_BYTES : bytes;
        if (!ring_reserve(rc, 5)) return FALSE;
        ring_emit(rc, DMA_PACKET(DMA_PACKET_COPY, 0, 0, 0, n / 4));
        ring_emit(rc, (uint32)dst);
        ring_emit(rc, (uint32)src);
        ring_emit(rc, (uint32)(dst >> 32) & 0xff);
        ring_emit(rc, (uint32)(src >> 32) & 0xff);
        dst += n;
        src += n;
        bytes -= n;
    }
    return TRUE;
}

/* rectangle helpers; rows are dword aligned (checked by the callers) */
static BOOL fill_rect(struct RChip *rc, uint64 dst, uint32 pitch, uint32 row_bytes,
                      uint32 h, uint32 pattern_be)
{
    uint32 value = rc->fill_swap ? bswap32(pattern_be) : pattern_be;
    if (row_bytes == pitch)
        return emit_fill(rc, dst, row_bytes * h, value);
    for (uint32 r = 0; r < h; r++)
        if (!emit_fill(rc, dst + (uint64)r * pitch, row_bytes, value))
            return FALSE;
    return TRUE;
}

static BOOL copy_rect(struct RChip *rc, uint64 dst, uint32 d_pitch, uint64 src,
                      uint32 s_pitch, uint32 row_bytes, uint32 h, BOOL bottom_up)
{
    if (row_bytes == d_pitch && row_bytes == s_pitch && !bottom_up)
        return emit_copy(rc, dst, src, row_bytes * h);
    for (uint32 i = 0; i < h; i++) {
        uint32 r = bottom_up ? h - 1 - i : i;
        if (!emit_copy(rc, dst + (uint64)r * d_pitch, src + (uint64)r * s_pitch, row_bytes))
            return FALSE;
    }
    return TRUE;
}

/* Overlapping copy in one bitmap: bands through the scratch buffer.
 * Moving up (or sideways): bands top-down; moving down: bottom-up. */
static BOOL copy_overlapping(struct RChip *rc, uint64 dst, uint64 src, uint32 pitch,
                             uint32 row_bytes, uint32 h, BOOL down)
{
    uint32 band = SCRATCH_BYTES / row_bytes;
    if (band == 0) return FALSE;
    uint64 scr = rc->res_gpu + RES_SCRATCH;
    if (!ring_kick_wait(rc))                  /* earlier writes to src done */
        return FALSE;
    for (uint32 done = 0; done < h; ) {
        uint32 n = h - done < band ? h - done : band;
        uint32 first = down ? h - done - n : done;
        if (!copy_rect(rc, scr, row_bytes, src + (uint64)first * pitch, pitch, row_bytes, n, FALSE) ||
            !ring_kick_wait(rc) ||
            !copy_rect(rc, dst + (uint64)first * pitch, pitch, scr, row_bytes, row_bytes, n, FALSE) ||
            !ring_kick_wait(rc))
            return FALSE;
        done += n;
    }
    return TRUE;
}

/* ---------------------------------------------------------------------
 * Picasso96 entry points
 * --------------------------------------------------------------------- */
/* slot wrappers (timing) are defined after the implementations */
static void rchip_FillRect(struct BoardInfo *bi, struct RenderInfoChip *ri,
                           WORD x, WORD y, UWORD w, UWORD h,
                           ULONG color, UBYTE mask, RGBFTYPE format);
static void rchip_BlitRect(struct BoardInfo *bi, struct RenderInfoChip *ri,
                           WORD x, WORD y, WORD dx, WORD dy,
                           UWORD w, UWORD h, UBYTE mask);
static void rchip_BlitRectNMC(struct BoardInfo *bi, struct RenderInfoChip *src,
                              struct RenderInfoChip *dst, WORD x, WORD y,
                              WORD dx, WORD dy, UWORD w, UWORD h,
                              UBYTE opcode, RGBFTYPE format);
static void rchip_InvertRect(struct BoardInfo *bi, struct RenderInfoChip *ri,
                             WORD x, WORD y, UWORD w, UWORD h, UBYTE mask, RGBFTYPE format);
static void rchip_BlitTemplate(struct BoardInfo *bi, struct RenderInfoChip *ri,
                               struct ChipTemplate *t, WORD x, WORD y, UWORD w, UWORD h,
                               UBYTE mask, RGBFTYPE format);
static void rchip_BlitPattern(struct BoardInfo *bi, struct RenderInfoChip *ri,
                              struct ChipPattern *p, WORD x, WORD y, UWORD w, UWORD h,
                              UBYTE mask, RGBFTYPE format);

/* statistics: a call goes to graphics.library's routine (slot k: 0 Fill,
 * 1 Blit, 2 BlitNMC, 3 Invert, 4 Template, 5 Pattern) */
#define FB_NOTE(k, w, h) do { if (g_rchip) { g_rchip->fb_calls[k]++; \
        g_rchip->fb_px[k] += ((uint32)(w) * (uint32)(h)) >> 4; } } while (0)

static void size_note(struct RChip *rc, int which, UWORD w, UWORD h)
{
    uint32 px = (uint32)w * h;
    int b = px <= 16 ? 0 : px <= 64 ? 1 : px <= 256 ? 2 : px <= 1024 ? 3 : px <= 4096 ? 4 : 5;
    rc->size_hist[which][b]++;
    if (which == 0 && (w == 1 || h == 1)) rc->fill_thin++;
}

static void accel_note(struct RChip *rc, int kind)
{
    static const char *const names[11] = {
        "DMA fill", "DMA copy", "DMA overlapping copy",
        "3D fill", "3D copy", "3D raster op",
        "3D overlapping copy", "3D template", "3D pattern", "CP DMA copy",
        "copy with main memory over the GART" };
    if (rc->accel_count[kind]++ == 0)
        DCHIP("accel: first %s", names[kind]);
    else if ((rc->accel_count[kind] & 0xffff) == 0)
        DCHIP("accel: %lu %ss", (unsigned long)rc->accel_count[kind], names[kind]);
}

/* ---------------------------------------------------------------------
 * 3D engine (radeon_si_gfx.c): one draw per rectangle, any ROP3.  The
 * pixel value goes in as a little-endian dword with the bytes as they
 * lie in memory; the pattern is built like the DMA fill pattern.
 * --------------------------------------------------------------------- */
static inline uint32 swap32(uint32 v)
{
    return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);
}

/* A pixel value as the 3D engine takes it: the bytes the pixel has in
 * memory, read as a little-endian number of the pixel's size.  The colour
 * buffer is a single-channel UINT format: a larger number would be
 * clamped to the format's maximum (0.17 to 0.19 handed over the 32-bit
 * pattern, so 8- and 16-bit fills came out as 0xFF / 0xFFFF). */
static inline uint32 gfx_value(ULONG pen, UWORD bpp)
{
    if (bpp == 1) return (uint32)pen & 0xff;
    if (bpp == 2) return (((uint32)pen & 0xff) << 8) | (((uint32)pen >> 8) & 0xff);
    return swap32((uint32)pen);
}

/* ---------------------------------------------------------------------
 * Trailing flush.  Draws stay in the ring until a batch is full or
 * somebody waits (WaitBlitter, CPU access, memory freed); what is left
 * when no further call follows is started by this task, a few
 * milliseconds after the first draw of the batch.  The task is created
 * with the first draw (timer.device is open by then); when it cannot run,
 * every draw is started at once, as before.
 * --------------------------------------------------------------------- */
#define FLUSH_US    3000
#define GFX_BATCH   24

static void flusher_main(void)
{
    struct RChip *rc = g_rchip;
    struct ExecIFace *IExec;
    struct MsgPort *port = NULL;
    struct TimeRequest *tr = NULL;
    BYTE sig = -1;
    BOOL dev = FALSE;

    if (!rc || !rc->IExec)
        return;
    IExec = rc->IExec;
    sig = IExec->AllocSignal(-1);
    port = (struct MsgPort *)IExec->AllocSysObjectTags(ASOT_PORT, TAG_END);
    if (port)
        tr = (struct TimeRequest *)IExec->AllocSysObjectTags(ASOT_IOREQUEST,
                ASOIOR_Size, sizeof(struct TimeRequest), ASOIOR_ReplyPort, port, TAG_END);
    if (sig >= 0 && tr &&
        IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) == 0)
        dev = TRUE;
    if (!dev) {
        DCHIP("flush: no timer.device -- draws are started one by one");
        if (tr) IExec->FreeSysObject(ASOT_IOREQUEST, tr);
        if (port) IExec->FreeSysObject(ASOT_PORT, port);
        if (sig >= 0) IExec->FreeSignal(sig);
        return;
    }
    rc->flush_sig = 1UL << sig;
    rc->flusher_up = TRUE;
    radeon_si_gfx_set_batch(&rc->rs, GFX_BATCH);
    DCHIP("flush: trailing flush task running (%u draws per start, %u us)",
          (unsigned)GFX_BATCH, (unsigned)FLUSH_US);
    for (;;) {
        IExec->Wait(rc->flush_sig);
        tr->Request.io_Command = TR_ADDREQUEST;
        tr->Time.Seconds = 0;
        tr->Time.Microseconds = FLUSH_US;
        IExec->DoIO((struct IORequest *)tr);
        if (rc->accel_mutex) IExec->MutexObtain(rc->accel_mutex);
        rc->flush_armed = FALSE;
        radeon_si_gfx_flush(&rc->rs, TRUE);
        if (rc->accel_mutex) IExec->MutexRelease(rc->accel_mutex);
    }
}

/* after a successful draw, accel_mutex held */
static void gfx_arm(struct RChip *rc)
{
    if (!rc->flusher_tried) {
        rc->flusher_tried = TRUE;
        rc->flusher = rc->IExec->CreateTaskTags("radeon.chip flush", 5,
                                                (CONST_APTR)flusher_main, 16384, TAG_END);
        if (!rc->flusher)
            DCHIP("flush: no task -- draws are started one by one");
    }
    if (rc->flusher_up && rc->flusher && !rc->flush_armed && radeon_si_gfx_pending(&rc->rs)) {
        rc->flush_armed = TRUE;
        rc->IExec->Signal(rc->flusher, rc->flush_sig);
    }
}

static BOOL gfx_fill(struct RChip *rc, struct RenderInfoChip *ri, WORD x, WORD y,
                     UWORD w, UWORD h, ULONG color, UWORD bpp, UBYTE rop3, BOOL small_ok)
{
    uint32 off;
    if (!rc->gfx2d || !rchip_mem_offset(rc, ri->Memory, &off) || x < 0 || y < 0 || bpp == 3)
        return FALSE;
    if (!small_ok && (uint32)w * bpp * h < ACCEL_MIN_BYTES)
        return FALSE;
    BOOL ok;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (rc->accel && rc->ring_busy)
        ring_kick_wait(rc);
    ok = rc->gfx2d && radeon_si_gfx_fill(&rc->rs, rc->fb_gpu + off, ri->BytesPerRow, bpp,
                                         (uint32)x, (uint32)y, w, h, gfx_value(color, bpp), rop3);
    if (!ok) gfx_lost(rc);
    else gfx_arm(rc);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (ok) { size_note(rc, 0, w, h); accel_note(rc, rop3 == 0xCC ? 3 : 5); }
    return ok;
}

#define CP_COPY_MIN 393216     /* bytes: from here on CP DMA copies (0.42 log: 128x128 = 64 KB took
                                  88 us with CP DMA against 34 us on the 3D engine, 512x512 107 against 184) */

static BOOL gfx_copy(struct RChip *rc, struct RenderInfoChip *s, struct RenderInfoChip *d,
                     WORD x, WORD y, WORD dx, WORD dy, UWORD w, UWORD h, UWORD bpp,
                     UBYTE rop3, BOOL small_ok)
{
    uint32 soff, doff;
    if (!rc->gfx2d || !rchip_mem_offset(rc, s->Memory, &soff) ||
        !rchip_mem_offset(rc, d->Memory, &doff) ||
        x < 0 || y < 0 || dx < 0 || dy < 0 || bpp == 3)
        return FALSE;
    if (!small_ok && (uint32)w * bpp * h < ACCEL_MIN_BYTES / 4)
        return FALSE;
    /* one draw reads and writes in no defined order: overlapping
     * rectangles of one bitmap go through the scratch area in bands,
     * two draws per band, in the order that never overwrites source
     * rows still to be read */
    BOOL overlap = s->Memory == d->Memory && x < dx + w && dx < x + w &&
                   y < dy + h && dy < y + h && !(x == dx && y == dy);
    uint32 sp = ((uint32)w * bpp + 255) & ~255u, band = sp ? SCRATCH_BYTES / sp : 0;
    if (overlap && (rop3 != 0xCC || band == 0))
        return FALSE;
    BOOL ok;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (rc->accel && rc->ring_busy)
        ring_kick_wait(rc);
    /* big plain copies: the CP's DMA engine, one packet per row (what the
     * old driver does); a horizontal shift inside one bitmap and the
     * rest stay with the 3D engine */
    BOOL block = !overlap && (uint32)w * bpp == s->BytesPerRow && (uint32)w * bpp == d->BytesPerRow;
    if (rc->cp_copy && (block ? rc->cp_block_fast : rc->cp_rows_fast) &&
        rop3 == 0xCC && (uint32)w * bpp * h >= CP_COPY_MIN &&
        radeon_si_gfx_cpcopy(&rc->rs, rc->fb_gpu + soff, s->BytesPerRow,
                             rc->fb_gpu + doff, d->BytesPerRow, bpp,
                             (uint32)x, (uint32)y, (uint32)dx, (uint32)dy, w, h)) {
        gfx_arm(rc);
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        size_note(rc, 1, w, h);
        accel_note(rc, 9);
        return TRUE;
    }
    if (!overlap) {
        ok = rc->gfx2d && radeon_si_gfx_copy(&rc->rs, rc->fb_gpu + soff, s->BytesPerRow,
                                             rc->fb_gpu + doff, d->BytesPerRow, bpp,
                                             (uint32)x, (uint32)y, (uint32)dx, (uint32)dy,
                                             w, h, rop3);
    } else {
        uint64 sg = rc->res_gpu + RES_SCRATCH;
        ok = rc->gfx2d;
        for (uint32 done = 0; ok && done < h; ) {
            uint32 n = h - done < band ? h - done : band;
            /* moving down: bottom band first */
            uint32 r = dy > y ? h - done - n : done;
            ok = radeon_si_gfx_copy(&rc->rs, rc->fb_gpu + soff, s->BytesPerRow, sg, sp, bpp,
                                    (uint32)x, (uint32)y + r, 0, 0, w, n, 0xCC) &&
                 radeon_si_gfx_copy(&rc->rs, sg, sp, rc->fb_gpu + doff, d->BytesPerRow, bpp,
                                    0, 0, (uint32)dx, (uint32)dy + r, w, n, 0xCC);
            done += n;
        }
    }
    if (!ok) gfx_lost(rc);
    else gfx_arm(rc);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (ok) { size_note(rc, 1, w, h); accel_note(rc, overlap ? 6 : rop3 == 0xCC ? 4 : 5); }
    return ok;
}

static BOOL dma_fill(struct RChip *rc, struct RenderInfoChip *ri, WORD x, WORD y,
                     UWORD w, UWORD h, ULONG color, UWORD bpp)
{
    uint32 off;
    if (!rc->accel || !rchip_mem_offset(rc, ri->Memory, &off) || x < 0 || y < 0)
        return FALSE;
    uint32 pitch = ri->BytesPerRow, rb = (uint32)w * bpp;
    uint32 start = off + (uint32)y * pitch + (uint32)x * bpp;
    if (bpp == 3 || ((start | rb | pitch) & 3) || rb * h < ACCEL_MIN_BYTES)
        return FALSE;
    uint32 pat = bpp == 4 ? (uint32)color
               : bpp == 2 ? (((uint32)color & 0xffff) * 0x00010001u)
                          : (((uint32)color & 0xff) * 0x01010101u);
    BOOL ok;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    gfx_idle(rc);
    ok = rc->accel && fill_rect(rc, rc->fb_gpu + start, pitch, rb, h, pat) &&
         ring_kick_wait(rc);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (ok) accel_note(rc, 0);
    return ok;
}

/* src and dst rectangles; same = same bitmap memory */
static BOOL dma_copy(struct RChip *rc, struct RenderInfoChip *s, struct RenderInfoChip *d,
                     WORD x, WORD y, WORD dx, WORD dy, UWORD w, UWORD h, UWORD bpp)
{
    uint32 soff, doff;
    if (!rc->accel || !rchip_mem_offset(rc, s->Memory, &soff) || !rchip_mem_offset(rc, d->Memory, &doff) ||
        x < 0 || y < 0 || dx < 0 || dy < 0)
        return FALSE;
    uint32 sp = s->BytesPerRow, dp = d->BytesPerRow, rb = (uint32)w * bpp;
    uint32 sa = soff + (uint32)y * sp + (uint32)x * bpp;
    uint32 da = doff + (uint32)dy * dp + (uint32)dx * bpp;
    if (bpp == 3 || ((sa | da | rb | sp | dp) & 3) || rb * h < ACCEL_MIN_BYTES / 4)
        return FALSE;

    BOOL same = s->Memory == d->Memory;
    BOOL overlap = same && x < dx + w && dx < x + w && y < dy + h && dy < y + h;
    BOOL ok;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    gfx_idle(rc);
    if (!rc->accel)
        ok = FALSE;
    else if (overlap)
        ok = sp == dp && rb <= SCRATCH_BYTES &&
             copy_overlapping(rc, rc->fb_gpu + da, rc->fb_gpu + sa, sp, rb, h, dy > y);
    else
        ok = copy_rect(rc, rc->fb_gpu + da, dp, rc->fb_gpu + sa, sp, rb, h, FALSE) &&
             ring_kick_wait(rc);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (ok) accel_note(rc, overlap ? 2 : 1);
    return ok;
}

/* 0.60g: a drawing call on a bitmap whose pixel format is not one of the
 * 8/16/24/32-bit RGB formats (YUV, ALPHA8, ...) goes to the log once per
 * slot and format -- rchip_format_bpp() takes those as 4 bytes per pixel */
static BOOL fmt_rgb(RGBFTYPE f)
{
    switch (f) {
    case RGBFB_CLUT: case RGBFB_R8G8B8: case RGBFB_B8G8R8:
    case RGBFB_R5G6B5PC: case RGBFB_R5G5B5PC: case RGBFB_R5G6B5: case RGBFB_R5G5B5:
    case RGBFB_B5G6R5PC: case RGBFB_B5G5R5PC:
    case RGBFB_A8R8G8B8: case RGBFB_A8B8G8R8: case RGBFB_R8G8B8A8: case RGBFB_B8G8R8A8:
        return TRUE;
    default:
        return FALSE;
    }
}

static void note_format(int slot, const char *what, RGBFTYPE f)
{
    static uint32 seen[6];
    if (fmt_rgb(f))
        return;
    uint32 bit = 1u << ((uint32)f & 31);
    if (slot < 0 || slot > 5 || (seen[slot] & bit))
        return;
    seen[slot] |= bit;
    DCHIP("accel: %s on a bitmap with pixel format %lu (not 8/16/24/32-bit RGB, e.g. YUV) -- "
          "left to graphics.library", what, (unsigned long)f);
}

/* 0.60h: radeon.chip draws only on 8/16/24/32-bit RGB bitmaps.  Any other
 * format (YUV420P from video players, ALPHA8, ...) goes to graphics.library's
 * own routine, which knows its layout; up to 0.60g radeon.chip took it as 4
 * bytes per pixel (rchip_format_bpp) and drew past the image.  Without that
 * routine nothing is drawn rather than something wrong. */
#define OTHER_FORMAT(f, fb, mark, self, k, w, h, call)                          \
    do {                                                                        \
        if (!fmt_rgb(f)) {                                                      \
            rchip_accel_sync(g_rchip);                                          \
            if (bi && fb_usable((APTR)bi->fb, mark, (APTR)self))                \
                { FB_NOTE(k, w, h); call; }                                     \
            return;                                                             \
        }                                                                       \
    } while (0)

static void rchip_FillRect_impl(struct BoardInfo *bi, struct RenderInfoChip *ri,
                           WORD x, WORD y, UWORD w, UWORD h,
                           ULONG color, UBYTE mask, RGBFTYPE format)
{
    OTHER_FORMAT(format, FillRectFB, mark_FillRectFB, rchip_FillRect, 0, w, h,
                 bi->FillRectFB(bi, ri, x, y, w, h, color, mask, format));
    struct RChip *rc = g_rchip;
    UWORD bpp = rchip_format_bpp(format);
    if (rc && ri && ri->Memory && w && h && (bpp != 1 || mask == 0xff) &&
        (gfx_fill(rc, ri, x, y, w, h, color, bpp, 0xCC, TRUE) ||
         dma_fill(rc, ri, x, y, w, h, color, bpp)))
        return;
    rchip_accel_sync(rc);
    if (bi && fb_usable((APTR)bi->FillRectFB, mark_FillRectFB, (APTR)rchip_FillRect))
        { FB_NOTE(0, w, h); bi->FillRectFB(bi, ri, x, y, w, h, color, mask, format); }
    else
        rchip_cpu_fill(ri, x, y, w, h, color, mask, format);
}

static void rchip_FillRect(struct BoardInfo *bi, struct RenderInfoChip *ri,
                           WORD x, WORD y, UWORD w, UWORD h,
                           ULONG color, UBYTE mask, RGBFTYPE format)
{
    uint64 t0 = radeon_ticks();
    note_format(0, "FillRect", format);
    rchip_FillRect_impl(bi, ri, x, y, w, h, color, mask, format);
    if (g_rchip) { g_rchip->slot_ticks[0] += radeon_ticks() - t0; g_rchip->slot_calls[0]++; }
}


static void rchip_BlitRect_impl(struct BoardInfo *bi, struct RenderInfoChip *ri,
                           WORD x, WORD y, WORD dx, WORD dy,
                           UWORD w, UWORD h, UBYTE mask)
{
    if (ri)
        OTHER_FORMAT(ri->RGBFormat, BlitRectFB, mark_BlitRectFB, rchip_BlitRect, 1, w, h,
                     bi->BlitRectFB(bi, ri, x, y, dx, dy, w, h, mask));
    struct RChip *rc = g_rchip;
    UWORD bpp = ri ? rchip_format_bpp(ri->RGBFormat) : 0;
    if (rc && ri && ri->Memory && w && h && (bpp != 1 || mask == 0xff) &&
        (gfx_copy(rc, ri, ri, x, y, dx, dy, w, h, bpp, 0xCC, TRUE) ||
         dma_copy(rc, ri, ri, x, y, dx, dy, w, h, bpp)))
        return;
    rchip_accel_sync(rc);
    if (bi && fb_usable((APTR)bi->BlitRectFB, mark_BlitRectFB, (APTR)rchip_BlitRect))
        { FB_NOTE(1, w, h); bi->BlitRectFB(bi, ri, x, y, dx, dy, w, h, mask); }
    else if (ri)
        rchip_cpu_blit(ri, ri, x, y, dx, dy, w, h, 0xC, mask, ri->RGBFormat);
}

static void rchip_BlitRect(struct BoardInfo *bi, struct RenderInfoChip *ri,
                           WORD x, WORD y, WORD dx, WORD dy,
                           UWORD w, UWORD h, UBYTE mask)
{
    uint64 t0 = radeon_ticks();
    if (ri) note_format(1, "BlitRect", ri->RGBFormat);
    rchip_BlitRect_impl(bi, ri, x, y, dx, dy, w, h, mask);
    if (g_rchip) { g_rchip->slot_ticks[1] += radeon_ticks() - t0; g_rchip->slot_calls[1]++; }
}


/* 0.49: off.  radeon_probe 0.48: BltBitMap RAM->RTG and RTG->RAM 128x128
 * took 1048 us this way (StartDMA, cache write-back, mapping, wait per
 * call) against 36 us in 0.43 without it -- graphics.library's own path
 * is quicker for these calls. */
#define RCHIP_GART_COPY 0

/* 0.46: plain copy with one side in main memory, over the GART: CP DMA
 * for whole dwords, else the 3D engine (destination in card memory).
 * The rows in use are mapped; the call waits for the GPU (main memory is
 * the caller's again when it returns). */
static BOOL gart_copy(struct RChip *rc, struct RenderInfoChip *s, struct RenderInfoChip *d,
                      WORD x, WORD y, WORD dx, WORD dy, UWORD w, UWORD h, UWORD bpp)
{
    uint32 soff, doff;
    if (!rc->gart || !rc->gfx2d || x < 0 || y < 0 || dx < 0 || dy < 0 || bpp == 3 || !bpp)
        return FALSE;
    BOOL s_vram = rchip_mem_offset(rc, s->Memory, &soff);
    BOOL d_vram = rchip_mem_offset(rc, d->Memory, &doff);
    if (s_vram && d_vram)
        return FALSE;
    if (!s_vram && !d_vram)
        return FALSE;                       /* main memory to main memory: the CPU is quicker */
    const UBYTE *sa = (const UBYTE *)s->Memory + (uint32)y * s->BytesPerRow;
    const UBYTE *da = (const UBYTE *)d->Memory + (uint32)dy * d->BytesPerRow;
    uint32 slen = (uint32)(h - 1) * s->BytesPerRow + ((uint32)x + w) * bpp;
    uint32 dlen = (uint32)(h - 1) * d->BytesPerRow + ((uint32)dx + w) * bpp;
    uint64 sg = rc->fb_gpu + soff + (uint64)y * s->BytesPerRow, dg = rc->fb_gpu + doff + (uint64)dy * d->BytesPerRow;
    BOOL ok, ms = FALSE, md = FALSE;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (rc->accel && rc->ring_busy)
        ring_kick_wait(rc);
    ok = radeon_si_gfx_sync(&rc->rs);
    if (ok) {
        rchip_gart_begin(rc);
        ms = s_vram || rchip_gart_map(rc, sa, slen, TRUE, &sg);
        md = ms && (d_vram || rchip_gart_map(rc, da, dlen, FALSE, &dg));
        ok = ms && md;
    }
    if (ok) {
        radeon_si_gfx_touch(&rc->rs);
        /* row 0 of the mapping is row y / dy of the bitmap */
        ok = radeon_si_gfx_cpcopy(&rc->rs, sg, s->BytesPerRow, dg, d->BytesPerRow, bpp,
                                  (uint32)x, 0, (uint32)dx, 0, w, h) ||
             (d_vram && !((uint32)dg & 0xFF) &&
              radeon_si_gfx_copy(&rc->rs, sg, s->BytesPerRow, dg, d->BytesPerRow, bpp,
                                 (uint32)x, 0, (uint32)dx, 0, w, h, 0xCC));
        ok = ok && radeon_si_gfx_sync(&rc->rs);
    }
    if (md && !d_vram) rchip_gart_unmap(rc, da, dlen, FALSE);
    if (ms && !s_vram) rchip_gart_unmap(rc, sa, slen, TRUE);
    rc->gart_calls++;
    if (!ok) rc->gart_fails++;
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (ok) accel_note(rc, 10);
    return ok;
}

/* opcode: graphics.library passes the 4-bit raster op (0xC copy, 0x0
 * clear, 0xF set, ...) for screen dragging and the minterm byte (op in
 * the high nibble, 0xC0) elsewhere: both are accepted. */
static void rchip_BlitRectNMC_impl(struct BoardInfo *bi, struct RenderInfoChip *src,
                              struct RenderInfoChip *dst, WORD x, WORD y,
                              WORD dx, WORD dy, UWORD w, UWORD h,
                              UBYTE opcode, RGBFTYPE format)
{
    OTHER_FORMAT(format, BlitRectNoMaskCompleteFB, mark_BlitRectNMCFB, rchip_BlitRectNMC, 2, w, h,
                 bi->BlitRectNoMaskCompleteFB(bi, src, dst, x, y, dx, dy, w, h, opcode, format));
    struct RChip *rc = g_rchip;
    UBYTE rop = (opcode > 0x0F) ? (UBYTE)(opcode >> 4) : opcode;
    UWORD bpp = rchip_format_bpp(format);

    if (rc && src && dst && src->Memory && dst->Memory && w && h) {
        UBYTE rop3 = (UBYTE)((rop & 0xF) | ((rop & 0xF) << 4));
        /* does the result depend on S? (bit 3 = bit 1 and bit 2 = bit 0: no) */
        BOOL need_s = ((rop >> 2) & 3) != (rop & 3);
        if (rop == 0xC && (gfx_copy(rc, src, dst, x, y, dx, dy, w, h, bpp, 0xCC, TRUE) ||
                           dma_copy(rc, src, dst, x, y, dx, dy, w, h, bpp) ||
                           (RCHIP_GART_COPY && gart_copy(rc, src, dst, x, y, dx, dy, w, h, bpp))))
            return;
        if ((rop == 0x0 || rop == 0xF) &&
            (gfx_fill(rc, dst, dx, dy, w, h, rop ? 0xffffffffu : 0, bpp, 0xCC, TRUE) ||
             dma_fill(rc, dst, dx, dy, w, h, rop ? 0xffffffffu : 0, bpp)))
            return;
        /* the other raster ops read the destination: on the card at any size */
        if (rop != 0xC && rop != 0x0 && rop != 0xF && rop != 0xA &&
            (need_s ? gfx_copy(rc, src, dst, x, y, dx, dy, w, h, bpp, rop3, TRUE)
                    : gfx_fill(rc, dst, dx, dy, w, h, 0, bpp, rop3, TRUE)))
            return;
        if (rop == 0xA)                 /* D: nothing to do */
            return;
    }
    rchip_accel_sync(rc);
    if (bi && fb_usable((APTR)bi->BlitRectNoMaskCompleteFB, mark_BlitRectNMCFB,
                        (APTR)rchip_BlitRectNMC))
        { FB_NOTE(2, w, h); bi->BlitRectNoMaskCompleteFB(bi, src, dst, x, y, dx, dy, w, h, opcode, format); }
    else
        rchip_cpu_blit(src, dst, x, y, dx, dy, w, h, rop, 0xff, format);
}

static void rchip_BlitRectNMC(struct BoardInfo *bi, struct RenderInfoChip *src,
                              struct RenderInfoChip *dst, WORD x, WORD y,
                              WORD dx, WORD dy, UWORD w, UWORD h,
                              UBYTE opcode, RGBFTYPE format)
{
    uint64 t0 = radeon_ticks();
    note_format(2, "BlitRectNoMaskComplete", format);
    rchip_BlitRectNMC_impl(bi, src, dst, x, y, dx, dy, w, h, opcode, format);
    if (g_rchip) { g_rchip->slot_ticks[2] += radeon_ticks() - t0; g_rchip->slot_calls[2]++; }
}


/* ---------------------------------------------------------------------
 * InvertRect, BlitTemplate, BlitPattern on the 3D engine.  Draw modes
 * (graphics/rastport.h): JAM1 0, JAM2 1, COMPLEMENT 2, INVERSVID 4.
 * Bits are 1 bpp, MSB first; template rows start XOffset bits into the
 * first byte, patterns are 16 pixels wide and (1 << Size) rows high and
 * start at (XOffset, YOffset) (as WinUAE's uaegfx draws them).  The bits
 * are copied by the CPU into the staging area in VRAM (they lie in RAM,
 * which the engine cannot read without GART).
 * --------------------------------------------------------------------- */
#define DM_JAM2        1
#define DM_COMPLEMENT  2
#define DM_INVERSVID   4

/* graphics.library always fills the *FB slots with its own routines
 * (0.11 on); should one be missing, say so once instead of drawing wrong */
static void no_fallback(const char *what)
{
    static BOOL said;
    if (g_rchip) g_rchip->nodraw++;
    if (!said) {
        said = TRUE;
        DCHIP("accel: %s case the 3D engine cannot do, and no graphics.library routine -- not drawn", what);
    }
}

static BOOL gfx_target(struct RChip *rc, struct RenderInfoChip *ri, WORD x, WORD y,
                       UWORD w, UWORD h, UBYTE mask, RGBFTYPE format, uint32 *off, UWORD *bpp)
{
    if (!rc || !rc->gfx2d || !ri || !ri->Memory || !w || !h || x < 0 || y < 0)
        return FALSE;
    *bpp = rchip_format_bpp(format);
    if (*bpp == 3 || (*bpp == 1 && mask != 0xff))
        return FALSE;
    return rchip_mem_offset(rc, ri->Memory, off);
}


/* staging: rows of `bytes` from src (stride sstride) to VRAM, 4-byte rows.
 * The 3D engine runs behind the CPU, so the area is used as a ring: each
 * block goes behind the previous one; only when it wraps does the CPU
 * wait for the engine (which then no longer reads any of it). */
/* size bytes of the staging area (256-byte aligned); *at = offset in it.
 * Waits for the engine when the ring of staging space wraps. */
static volatile uint32 *staging_alloc(struct RChip *rc, uint32 size, uint32 *at)
{
    size = (size + 255) & ~255u;
    if (!size || size > RCHIP_STAGING_BYTES)
        return NULL;
    if (rc->staging_pos + size > RCHIP_STAGING_BYTES) {
        if (!radeon_si_gfx_sync(&rc->rs))
            return NULL;
        rc->staging_pos = 0;
    }
    *at = rc->staging_pos;
    rc->staging_pos += size;
    radeon_si_gfx_touch(&rc->rs);           /* the CPU writes what the shader reads */
    return (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_STAGING + *at);
}

static uint32 stage_bits(struct RChip *rc, const UBYTE *src, int32 sstride,
                         uint32 bytes, uint32 rows, uint32 *at)
{
    uint32 stride = (bytes + 3) & ~3u;
    if (!bytes || (uint64)stride * rows > RCHIP_STAGING_BYTES)
        return 0;
    volatile uint32 *dst = staging_alloc(rc, stride * rows, at);
    if (!dst)
        return 0;
    for (uint32 r = 0; r < rows; r++) {
        const UBYTE *s = src + (int32)r * sstride;
        for (uint32 i = 0; i < stride; i += 4) {
            uint32 v = 0;
            for (uint32 k = 0; k < 4; k++)
                v = (v << 8) | (i + k < bytes ? s[i + k] : 0);
            dst[(r * stride + i) / 4] = v;
        }
    }
    return stride;
}

/* The colour bits of a pixel, as a pen value: COMPLEMENT and InvertRect
 * flip only these -- not the alpha byte, not bit 15 of the 15-bit
 * formats (Picasso96 CirrusGD5434.chip: InvertRect/BlitTemplate/
 * BlitPattern XOR with $00ffffff / $ffffff00 / $7fff / $ff7f).  In 8 bit
 * the plane mask decides (only 0xFF reaches the engine). */
static ULONG color_mask(RGBFTYPE f)
{
    switch (f) {
    case RGBFB_A8R8G8B8: case RGBFB_A8B8G8R8: return 0x00FFFFFFUL;
    case RGBFB_R8G8B8A8: case RGBFB_B8G8R8A8: return 0xFFFFFF00UL;
    case RGBFB_R5G5B5:                        return 0x7FFFUL;
    case RGBFB_R5G5B5PC: case RGBFB_B5G5R5PC: return 0xFF7FUL;
    case RGBFB_R5G6B5: case RGBFB_R5G6B5PC: case RGBFB_B5G6R5PC: return 0xFFFFUL;
    default:                                  return 0xFFFFFFFFUL;
    }
}

/* Draw modes as Picasso96 defines them for its chip drivers (CirrusGD5434.chip):
 * JAM1 / JAM2 with the pens; INVERSVID inverts the bits first; COMPLEMENT
 * XORs the colour bits -- for templates always where a bit is set (JAM1),
 * for patterns with JAM2 the whole rectangle (both pens = colour mask). */
static BOOL gfx_mono(struct RChip *rc, struct RenderInfoChip *ri, uint32 off, UWORD bpp,
                     WORD x, WORD y, UWORD w, UWORD h, uint32 stride, uint32 at,
                     int32 xoff, int32 yoff, uint32 xmask, uint32 ymask,
                     UBYTE dm, ULONG fg, ULONG bg, int kind, RGBFTYPE format)
{
    BOOL compl = (dm & DM_COMPLEMENT) != 0;
    BOOL jam2  = (dm & DM_JAM2) != 0;
    if (compl) {
        fg = color_mask(format);
        bg = jam2 && kind == 8 ? fg : 0;
        jam2 = jam2 && kind == 8;
    }
    BOOL ok = rc->gfx2d && radeon_si_gfx_mono(&rc->rs, rc->fb_gpu + off, ri->BytesPerRow, bpp,
                                              (uint32)x, (uint32)y, w, h,
                                              rc->res_gpu + RCHIP_RES_STAGING + at, stride,
                                              xoff, yoff, xmask, ymask,
                                              (dm & DM_INVERSVID) != 0, jam2,
                                              gfx_value(fg, bpp), gfx_value(bg, bpp),
                                              compl ? 0x66 : 0xCC);
    if (!ok) gfx_lost(rc);
    else { gfx_arm(rc); accel_note(rc, kind); }
    return ok;
}

static void rchip_InvertRect_impl(struct BoardInfo *bi, struct RenderInfoChip *ri,
                             WORD x, WORD y, UWORD w, UWORD h, UBYTE mask, RGBFTYPE format)
{
    OTHER_FORMAT(format, InvertRectFB, mark_InvertRectFB, rchip_InvertRect, 3, w, h,
                 bi->InvertRectFB(bi, ri, x, y, w, h, mask, format));
    struct RChip *rc = g_rchip;
    uint32 off;
    UWORD bpp;
    if (gfx_target(rc, ri, x, y, w, h, mask, format, &off, &bpp)) {
        BOOL ok;
        if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
        if (rc->accel && rc->ring_busy)
            ring_kick_wait(rc);
        /* XOR with the colour bits (alpha and unused bits stay) */
        ok = rc->gfx2d && radeon_si_gfx_fill(&rc->rs, rc->fb_gpu + off, ri->BytesPerRow, bpp,
                                             (uint32)x, (uint32)y, w, h,
                                             gfx_value(color_mask(format), bpp), 0x66);
        if (!ok) gfx_lost(rc);
        else gfx_arm(rc);
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        if (ok) { accel_note(rc, 5); return; }
    }
    rchip_accel_sync(rc);
    if (bi && fb_usable((APTR)bi->InvertRectFB, mark_InvertRectFB, (APTR)rchip_InvertRect))
        { FB_NOTE(3, w, h); bi->InvertRectFB(bi, ri, x, y, w, h, mask, format); }
    else
        rchip_cpu_blit(NULL, ri, 0, 0, x, y, w, h, 0x5, mask, format);   /* NOT D */
}

static void rchip_InvertRect(struct BoardInfo *bi, struct RenderInfoChip *ri,
                             WORD x, WORD y, UWORD w, UWORD h, UBYTE mask, RGBFTYPE format)
{
    uint64 t0 = radeon_ticks();
    note_format(3, "InvertRect", format);
    rchip_InvertRect_impl(bi, ri, x, y, w, h, mask, format);
    if (g_rchip) { g_rchip->slot_ticks[3] += radeon_ticks() - t0; g_rchip->slot_calls[3]++; }
}


static void rchip_BlitTemplate_impl(struct BoardInfo *bi, struct RenderInfoChip *ri,
                               struct ChipTemplate *t, WORD x, WORD y, UWORD w, UWORD h,
                               UBYTE mask, RGBFTYPE format)
{
    OTHER_FORMAT(format, BlitTemplateFB, mark_BlitTemplateFB, rchip_BlitTemplate, 4, w, h,
                 bi->BlitTemplateFB(bi, ri, t, x, y, w, h, mask, format));
    struct RChip *rc = g_rchip;
    uint32 off;
    UWORD bpp;
    if (t && t->Memory && gfx_target(rc, ri, x, y, w, h, mask, format, &off, &bpp)) {
        BOOL ok = FALSE;
        uint32 bytes = ((uint32)t->XOffset + w + 7) >> 3;
        if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
        if (rc->accel && rc->ring_busy)
            ring_kick_wait(rc);
        uint32 at = 0;
        uint32 stride = stage_bits(rc, (const UBYTE *)t->Memory, t->BytesPerRow, bytes, h, &at);
        if (stride)
            ok = gfx_mono(rc, ri, off, bpp, x, y, w, h, stride, at,
                          (int32)t->XOffset - x, -(int32)y, 0xFFFFFFFF, 0xFFFFFFFF,
                          t->DrawMode, t->FgPen, t->BgPen, 7, format);
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        if (ok) return;
    }
    rchip_accel_sync(rc);
    if (bi && fb_usable((APTR)bi->BlitTemplateFB, mark_BlitTemplateFB, (APTR)rchip_BlitTemplate))
        { FB_NOTE(4, w, h); bi->BlitTemplateFB(bi, ri, t, x, y, w, h, mask, format); }
    else
        no_fallback("BlitTemplate");
}

static void rchip_BlitTemplate(struct BoardInfo *bi, struct RenderInfoChip *ri,
                               struct ChipTemplate *t, WORD x, WORD y, UWORD w, UWORD h,
                               UBYTE mask, RGBFTYPE format)
{
    uint64 t0 = radeon_ticks();
    note_format(4, "BlitTemplate", format);
    rchip_BlitTemplate_impl(bi, ri, t, x, y, w, h, mask, format);
    if (g_rchip) { g_rchip->slot_ticks[4] += radeon_ticks() - t0; g_rchip->slot_calls[4]++; }
}


static void rchip_BlitPattern_impl(struct BoardInfo *bi, struct RenderInfoChip *ri,
                              struct ChipPattern *p, WORD x, WORD y, UWORD w, UWORD h,
                              UBYTE mask, RGBFTYPE format)
{
    OTHER_FORMAT(format, BlitPatternFB, mark_BlitPatternFB, rchip_BlitPattern, 5, w, h,
                 bi->BlitPatternFB(bi, ri, p, x, y, w, h, mask, format));
    struct RChip *rc = g_rchip;
    uint32 off;
    UWORD bpp;
    if (p && p->Memory && p->Size <= 8 && gfx_target(rc, ri, x, y, w, h, mask, format, &off, &bpp)) {
        BOOL ok = FALSE;
        uint32 rows = 1u << p->Size;
        if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
        if (rc->accel && rc->ring_busy)
            ring_kick_wait(rc);
        uint32 at = 0;
        uint32 stride = stage_bits(rc, (const UBYTE *)p->Memory, 2, 2, rows, &at);
        if (stride)
            ok = gfx_mono(rc, ri, off, bpp, x, y, w, h, stride, at,
                          (int32)p->XOffset - x, (int32)p->YOffset - y, 15, rows - 1,
                          p->DrawMode, p->FgPen, p->BgPen, 8, format);
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        if (ok) return;
    }
    rchip_accel_sync(rc);
    if (bi && fb_usable((APTR)bi->BlitPatternFB, mark_BlitPatternFB, (APTR)rchip_BlitPattern))
        { FB_NOTE(5, w, h); bi->BlitPatternFB(bi, ri, p, x, y, w, h, mask, format); }
    else
        no_fallback("BlitPattern");
}

static void rchip_BlitPattern(struct BoardInfo *bi, struct RenderInfoChip *ri,
                              struct ChipPattern *p, WORD x, WORD y, UWORD w, UWORD h,
                              UBYTE mask, RGBFTYPE format)
{
    uint64 t0 = radeon_ticks();
    note_format(5, "BlitPattern", format);
    rchip_BlitPattern_impl(bi, ri, p, x, y, w, h, mask, format);
    if (g_rchip) { g_rchip->slot_ticks[5] += radeon_ticks() - t0; g_rchip->slot_calls[5]++; }
}


/* ticks -> ms without a 64-bit division (the time base is 25 MHz: the
 * result is off by less than 0.1 %) */
static unsigned long tk_ms(uint64 t, unsigned long hz)
{
    unsigned long per = (hz / 1000) >> 5;
    uint64 v = t >> 5;
    if (!per) per = 1;
    if (v > 0xFFFFFFFFull) v = 0xFFFFFFFFull;
    return (unsigned long)((uint32)v / per);
}

static unsigned long per_n(uint32 a, uint32 n)
{
    return n ? (unsigned long)(a / n) : 0;
}

void rchip_accel_stats(struct RChip *rc, BOOL force)
{
    static const char *const nm[6] = { "Fill", "Blit", "BlitNMC", "Invert", "Template", "Pattern" };
    unsigned long now = radeon_jiffies();
    uint32 tot = rc->nodraw + rc->cpu_calls, acc = 0;
    int i;
    if (!force && now - rc->stats_ms < 5000)
        return;
    rc->stats_ms = now;
    for (i = 0; i < 6; i++) tot += rc->fb_calls[i];
    tot += rc->comp_hw + rc->comp_sw;
    for (i = 0; i < 10; i++) acc += rc->accel_count[i];
    if (tot + acc == rc->stats_last)
        return;
    rc->stats_last = tot + acc;
    DCHIP("stats: accelerated %lu (DMA fill %lu copy %lu ovl %lu, 3D fill %lu copy %lu rop %lu "
          "ovl %lu tmpl %lu pat %lu, CP DMA copy %lu)", (unsigned long)acc,
          (unsigned long)rc->accel_count[0], (unsigned long)rc->accel_count[1],
          (unsigned long)rc->accel_count[2], (unsigned long)rc->accel_count[3],
          (unsigned long)rc->accel_count[4], (unsigned long)rc->accel_count[5],
          (unsigned long)rc->accel_count[6], (unsigned long)rc->accel_count[7],
          (unsigned long)rc->accel_count[8], (unsigned long)rc->accel_count[9]);
    if (rc->comp_hw + rc->comp_sw)
        DCHIP("stats: composite: %lu on the 3D engine (avg %lu px; %lu with alpha mask / solid "
              "colour / colour modulation / DestAlpha, %lu vertex arrays), %lu left to graphics.library",
              (unsigned long)rc->comp_hw, (unsigned long)(rc->comp_hw ? rc->comp_px / rc->comp_hw * 16 : 0),
              (unsigned long)rc->comp_mask, (unsigned long)rc->comp_vtx, (unsigned long)rc->comp_sw);
    if (rc->gart_calls)
        DCHIP("stats: main memory over the GART: %lu calls (composite and copies), %lu refused",
              (unsigned long)rc->gart_calls, (unsigned long)rc->gart_fails);
    for (i = 0; i < 6; i++)
        if (rc->fb_calls[i])
            DCHIP("stats: %s handed to graphics.library: %lu calls, avg %lu px",
                  nm[i], (unsigned long)rc->fb_calls[i],
                  (unsigned long)(rc->fb_px[i] / rc->fb_calls[i]) * 16);
    DCHIP("stats: 3D fills by pixels <=16 %lu, <=64 %lu, <=256 %lu, <=1024 %lu, <=4096 %lu, more %lu; 1 px high or wide %lu",
          (unsigned long)rc->size_hist[0][0], (unsigned long)rc->size_hist[0][1],
          (unsigned long)rc->size_hist[0][2], (unsigned long)rc->size_hist[0][3],
          (unsigned long)rc->size_hist[0][4], (unsigned long)rc->size_hist[0][5],
          (unsigned long)rc->fill_thin);
    DCHIP("stats: 3D copies by pixels <=16 %lu, <=64 %lu, <=256 %lu, <=1024 %lu, <=4096 %lu, more %lu",
          (unsigned long)rc->size_hist[1][0], (unsigned long)rc->size_hist[1][1],
          (unsigned long)rc->size_hist[1][2], (unsigned long)rc->size_hist[1][3],
          (unsigned long)rc->size_hist[1][4], (unsigned long)rc->size_hist[1][5]);
    {
        unsigned long hz = radeon_tick_hz();
        if (hz) {
            uint64 now = radeon_ticks();
            unsigned long wall_ms = rc->stats_t0 ? tk_ms(now - rc->stats_t0, hz) : 0;
            uint64 sum = 0;
            struct radeon_gfx_stats g;
            for (i = 0; i < 8; i++) sum += rc->slot_ticks[i];
            DCHIP("stats: time in the drawing slots %lu ms of %lu ms since the last line "
                  "(Fill %lu, Blit %lu, BlitNMC %lu, Invert %lu, Template %lu, Pattern %lu, Wait %lu, Composite %lu ms)",
                  tk_ms(sum, hz), wall_ms,
                  tk_ms(rc->slot_ticks[0], hz), tk_ms(rc->slot_ticks[1], hz),
                  tk_ms(rc->slot_ticks[2], hz), tk_ms(rc->slot_ticks[3], hz),
                  tk_ms(rc->slot_ticks[4], hz), tk_ms(rc->slot_ticks[5], hz),
                  tk_ms(rc->slot_ticks[6], hz), tk_ms(rc->slot_ticks[7], hz));
            for (i = 0; i < 8; i++) rc->slot_ticks[i] = 0;
            rc->stats_t0 = now;
            /* the 3D engine's steps, one by one (same interval) */
            radeon_si_gfx_get_stats(&rc->rs, &g, TRUE);
            if (g.ops || g.sync_calls) {
                DCHIP("step 1 draws: %lu; ring space: %lu from the cached pointer, %lu register reads",
                      (unsigned long)g.ops, (unsigned long)g.rptr_cached,
                      (unsigned long)g.rptr_reads);
                DCHIP("step 2 colour buffer state: %lu written, %lu skipped (unchanged); "
                      "pixel shader: %lu written, %lu skipped",
                      (unsigned long)g.cb_emit, (unsigned long)g.cb_skip,
                      (unsigned long)g.ps_emit, (unsigned long)g.ps_skip);
                DCHIP("step 3 barrier: %lu emitted, %lu skipped (by memory ranges); "
                      "compute fills/copies %lu",
                      (unsigned long)g.barrier_emit, (unsigned long)g.barrier_skip,
                      (unsigned long)g.cs_ops);
                DCHIP("step 4 fence: %lu (one per %lu draws); doorbell: %lu (one per %lu draws); "
                      "started by full ring %lu, by the trailing flush %lu",
                      (unsigned long)g.fences, per_n(g.ops, g.fences),
                      (unsigned long)g.doorbells, per_n(g.ops, g.doorbells),
                      (unsigned long)g.forced, (unsigned long)g.trailing);
                DCHIP("step 5 sync: %lu calls, %lu found nothing to do, %lu waited for the engine%s%s",
                      (unsigned long)g.sync_calls, (unsigned long)g.sync_idle,
                      (unsigned long)g.sync_waits,
                      g.fence_lost ? " -- fence in main memory lost, back in VRAM" : "",
                      g.fence_late ? " -- fence in main memory late (second read), kept" : "");
                DCHIP("step time (ms): ring space + barrier %lu, state + draw %lu, "
                      "fence + doorbell %lu, waiting %lu",
                      tk_ms(g.t_begin, hz), tk_ms(g.t_emit, hz),
                      tk_ms(g.t_finish, hz), tk_ms(g.t_wait, hz));
            }
        }
    }
    DCHIP("stats: not drawn %lu, CPU drawing in radeon.chip %lu",
          (unsigned long)rc->nodraw, (unsigned long)rc->cpu_calls);
}


/* ---------------------------------------------------------------------
 * Composite (BoardInfo slot 50, the slot RadeonHD.chip fills for every
 * chip it knows; graphics.library calls it for CompositeTagList on
 * bitmaps in card memory).
 *   ULONG hook(bi, operator, srcBitMap, dstBitMap, srcExtra, dstExtra,
 *              srcMaskExtra, dstMaskExtra, tags)
 * Returns COMPERR_Success (0) when done, COMPERR_SoftwareFallback (3)
 * when graphics.library has to do it.  The argument order is read from
 * the old driver's prologue (r3..r10 and the ninth argument on the
 * stack; r7/r8 are checked against 0 and read at +0x1c..+0x2a, the
 * BitMapExtra of source and destination).  Supported: the 15 Porter-Duff
 * operators, 32 bit formats with alpha on both sides, source/destination
 * rectangle, offset, scale, SrcAlpha (modulate or override), bilinear
 * filter; source alpha masks, solid colour and colour modulation (0.49);
 * 0.58: vertex arrays, DestAlpha (modulate / override) and filtered
 * scaling with mask / colour / SrcAlphaOverride through the general
 * shader.  Still a fallback: destination alpha masks, vertex arrays with
 * perspective (w != 1), a second set of texture coordinates, other formats.
 * --------------------------------------------------------------------- */
#define CT_BASE        0x80000000UL
#define CT_SRCX        (CT_BASE + 0)
#define CT_SRCY        (CT_BASE + 1)
#define CT_SRCW        (CT_BASE + 2)
#define CT_SRCH        (CT_BASE + 3)
#define CT_DESTX       (CT_BASE + 4)
#define CT_DESTY       (CT_BASE + 5)
#define CT_DESTW       (CT_BASE + 6)
#define CT_DESTH       (CT_BASE + 7)
#define CT_SRCALPHA    (CT_BASE + 8)
#define CT_DESTALPHA   (CT_BASE + 9)
#define CT_SCALEX      (CT_BASE + 10)
#define CT_SCALEY      (CT_BASE + 11)
#define CT_SRCMASK     (CT_BASE + 12)
#define CT_DESTMASK    (CT_BASE + 13)
#define CT_FLAGS       (CT_BASE + 18)
#define CT_OFFSETX     (CT_BASE + 20)
#define CT_OFFSETY     (CT_BASE + 21)
#define CT_VERTEXARRAY (CT_BASE + 30)
#define CF_SRCALPHAOVR (1UL << 0)
#define CF_DESTALPHAOVR (1UL << 1)
#define CF_FILTER      (1UL << 2)
#define CF_IGNOREDESTA (1UL << 4)
#define CF_COLOR1MOD   (1UL << 8)

static const struct TagItem *tag_find(const struct TagItem *t, ULONG id)
{
    while (t) {
        switch (t->ti_Tag) {
        case TAG_DONE:   return NULL;
        case TAG_IGNORE: t++; break;
        case TAG_MORE:   t = (const struct TagItem *)t->ti_Data; break;
        case TAG_SKIP:   t += t->ti_Data + 1; break;
        default:
            if (t->ti_Tag == id) return t;
            t++;
        }
    }
    return NULL;
}

static ULONG tag_val(const struct TagItem *t, ULONG id, ULONG def)
{
    const struct TagItem *f = tag_find(t, id);
    return f ? f->ti_Data : def;
}

/* byte index of R,G,B,A in card memory and COMP_SWAP of the colour buffer */
static BOOL comp_format(RGBFTYPE f, uint8 *sel, uint32 *swap)
{
    switch (f) {
    case RGBFB_A8R8G8B8: sel[0] = 1; sel[1] = 2; sel[2] = 3; sel[3] = 0; *swap = 3; return TRUE;  /* A,R,G,B */
    case RGBFB_A8B8G8R8: sel[0] = 3; sel[1] = 2; sel[2] = 1; sel[3] = 0; *swap = 2; return TRUE;  /* A,B,G,R */
    case RGBFB_R8G8B8A8: sel[0] = 0; sel[1] = 1; sel[2] = 2; sel[3] = 3; *swap = 0; return TRUE;  /* R,G,B,A */
    case RGBFB_B8G8R8A8: sel[0] = 2; sel[1] = 1; sel[2] = 0; sel[3] = 3; *swap = 1; return TRUE;  /* B,G,R,A */
    default: break;
    }
    return FALSE;
}

static ULONG comp_fallback(struct RChip *rc, const char *why)
{
    /* 0.60g: each reason goes to the log the first time it occurs, also
     * after the 24 lines of repeated ones are used up */
    static const char *seen[32];
    static uint32 n_seen;
    if (rc) {
        rc->comp_sw++;
        BOOL first = TRUE;
        for (uint32 k = 0; k < n_seen; k++)
            if (seen[k] == why) first = FALSE;
        if (first && n_seen < 32)
            seen[n_seen++] = why;
        if (first)
            DCHIP("composite: software fallback (%s) -- first time, %lu composite calls so far",
                  why, (unsigned long)(rc->comp_hw + rc->comp_sw));
        else if (rc->comp_logged < 24) {
            rc->comp_logged++;
            DCHIP("composite: software fallback (%s)", why);
        }
    }
    return 3;
}

/* 0.60g: every new kind of composite call goes to the log once: operator,
 * source/destination format and place (card or main memory), flags,
 * scaling, mask, vertex array, solid colour */
static void comp_note_kind(struct RChip *rc, ULONG op, BOOL solid, struct BitMapExtra *src,
                           struct BitMapExtra *dst, struct BitMapExtra *smask,
                           const struct TagItem *tags)
{
    static uint32 seen[64][2];
    static uint32 n_seen;
    uint32 tmp;
    ULONG flags = tag_val(tags, CT_FLAGS, 0);
    ULONG scx = tag_val(tags, CT_SCALEX, 0x10000), scy = tag_val(tags, CT_SCALEY, 0x10000);
    BOOL mask = smask != NULL || tag_find(tags, CT_SRCMASK) != NULL;
    BOOL va = tag_find(tags, CT_VERTEXARRAY) != NULL;
    BOOL scaled = scx != 0x10000 || scy != 0x10000;
    ULONG sf = (!solid && src) ? (ULONG)src->RenderInfo.RGBFormat : 0;
    ULONG df = dst ? (ULONG)dst->RenderInfo.RGBFormat : 0;
    ULONG mf = smask ? (ULONG)smask->RenderInfo.RGBFormat : 0;
    /* place: 0 none, 1 card memory, 2 main memory */
    uint32 sp = (solid || !src || !src->RenderInfo.Memory) ? 0
              : rchip_mem_offset(rc, src->RenderInfo.Memory, &tmp) ? 1 : 2;
    uint32 dp = (!dst || !dst->RenderInfo.Memory) ? 0
              : rchip_mem_offset(rc, dst->RenderInfo.Memory, &tmp) ? 1 : 2;
    uint32 k0 = (op & 15) | ((sf & 31) << 4) | ((df & 31) << 9) | ((mf & 31) << 14) |
                (sp << 19) | (dp << 21) | ((uint32)solid << 23) | ((uint32)mask << 24) |
                ((uint32)va << 25) | ((uint32)scaled << 26) | ((uint32)(smask == NULL && mask) << 27);
    uint32 k1 = (uint32)flags;
    for (uint32 k = 0; k < n_seen; k++)
        if (seen[k][0] == k0 && seen[k][1] == k1)
            return;
    if (n_seen >= 64)
        return;
    seen[n_seen][0] = k0;
    seen[n_seen][1] = k1;
    n_seen++;
    static const char *const place[3] = { "-", "card memory", "main memory" };
    DCHIP("composite: new kind #%lu: op %lu, source %s fmt %lu %lux%lu in %s, destination fmt %lu "
          "%lux%lu in %s, flags 0x%lx, scale %lu/65536 x %lu/65536, mask %s fmt %lu, vertex array %s",
          (unsigned long)n_seen, (unsigned long)op, solid ? "solid colour" : "bitmap", sf,
          (unsigned long)(src && !solid ? src->Width : 0), (unsigned long)(src && !solid ? src->Height : 0),
          place[sp], df, (unsigned long)(dst ? dst->Width : 0), (unsigned long)(dst ? dst->Height : 0),
          place[dp], flags, scx, scy,
          !mask ? "no" : smask ? "bitmap" : "tag without bitmap", mf, va ? "yes" : "no");
}

#define CT_SRCALPHAX   (CT_BASE + 14)
#define CT_SRCALPHAY   (CT_BASE + 15)
#define CT_COLOR0      (CT_BASE + 40)
#define CT_COLOR1      (CT_BASE + 41)
#define CT_COLOR0_R    (CT_BASE + 44)       /* +1 G, +2 B, +3 A; Color1 from +48 */
#define COMPSRC_SOLID  ((APTR)1)            /* COMPSRC_SOLIDCOLOR */
#define CT_PRIVATE2    (CT_BASE + 35)       /* graphics.library: the original source pointer */

/* colour n (0/1) as R,G,B,A floats: the ARGB tag; a fixpoint component tag
 * (16.16, 0..1) overrides its component (graphics/composite.h) */
static void comp_color(const struct TagItem *tags, int n, float *rgba)
{
    ULONG argb = tag_val(tags, n ? CT_COLOR1 : CT_COLOR0, 0xFFFFFFFFUL);
    rgba[0] = (float)((argb >> 16) & 0xFF) * (1.0f / 255.0f);
    rgba[1] = (float)((argb >> 8) & 0xFF) * (1.0f / 255.0f);
    rgba[2] = (float)(argb & 0xFF) * (1.0f / 255.0f);
    rgba[3] = (float)(argb >> 24) * (1.0f / 255.0f);
    for (int k = 0; k < 4; k++) {
        const struct TagItem *t = tag_find(tags, CT_COLOR0_R + 4 * n + k);
        if (t) {
            float v = (float)(LONG)t->ti_Data * (1.0f / 65536.0f);
            rgba[k] = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
        }
    }
}

static inline uint32 fbits(float f)
{
    union { float f; uint32 u; } c;
    c.f = f;
    return c.u;
}

#define CT_INDEXARRAY  (CT_BASE + 31)
#define CT_VERTEXFMT   (CT_BASE + 32)
#define CT_NUMTRIS     (CT_BASE + 33)
#define COMPVF_STW0    0x02
#define COMPVF_STW1    0x04

static ULONG comp_fallback(struct RChip *rc, const char *why);

/* 0.58: the fields of a composite_t block that do not depend on the
 * geometry (source, mask, destination, colours, alphas, filter) */
static void comp_t_setup(struct radeon_compt *c, ULONG op, BOOL solid, uint64 sg, uint32 spitch,
                         const uint8 *ssel, BOOL has_mask, uint64 mg, uint32 mpitch, uint32 mbpp,
                         const uint8 *msel, LONG mdx, LONG mdy, const struct BitMapExtra *smask,
                         uint64 dg, uint32 dpitch, uint32 dswap, BOOL dst_alpha,
                         uint32 sx0, uint32 sx1, uint32 sy0, uint32 sy1,
                         float ka, float kb, float kd, float kdb, BOOL mod,
                         const float *c0, const float *c1, BOOL bil)
{
    uint8 *p = (uint8 *)c;
    for (uint32 i = 0; i < sizeof(*c); i++) p[i] = 0;
    c->op = op;
    c->src_gpu = solid ? 0 : sg;
    c->src_pitch = solid ? 4 : spitch;
    for (int k = 0; k < 4; k++) c->src_sel[k] = ssel[k];
    c->src_none = solid;
    c->mask = has_mask;
    if (has_mask) {
        c->mask_gpu = mg;
        c->mask_pitch = mpitch;
        c->mask_bpp = mbpp;
        c->mask_w3 = mbpp == 4 ? (((uint32)(4 + msel[3]) << 9) | (10u << 15)) : ((4u << 9) | (1u << 15));
        c->mdx = mdx;
        c->mdy = mdy;
        c->mask_lc = smask->Width - 1;
        c->mask_lr = smask->Height - 1;
        c->km = 1.0f;
    }
    c->dst_gpu = dg;
    c->dst_pitch = dpitch;
    c->dst_swap = dswap;
    c->dst_alpha = dst_alpha;
    c->sx0 = sx0; c->sx1 = sx1; c->sy0 = sy0; c->sy1 = sy1;
    c->ka = ka; c->kb = kb; c->kd = kd; c->kdb = kdb;
    for (int k = 0; k < 4; k++) {
        c->mul[k] = solid ? 0.0f : mod ? c1[k] : 1.0f;
        c->add[k] = solid ? (mod ? c0[k] * c1[k] : c0[k]) : 0.0f;
    }
    c->bilinear = bil;
}

/* pixel index range [a, b) of the pixel centres in [lo, hi) (top-left rule) */
static BOOL px_span(double lo, double hi, LONG clo, LONG chi, LONG *a, LONG *b)
{
    if (!(lo <= hi))
        return FALSE;                       /* also NaN */
    if (lo < -65536.0) lo = -65536.0;
    if (hi > 65536.0) hi = 65536.0;
    double fa = lo - 0.5, fb = hi - 0.5;
    LONG ia = (LONG)fa, ib = (LONG)fb;
    if ((double)ia < fa) ia++;              /* ceil */
    if ((double)ib < fb) ib++;
    if (ia < clo) ia = clo;
    if (ib > chi) ib = chi;
    *a = ia; *b = ib;
    return ia < ib;
}

/* two triangles that are one axis-aligned rectangle with one mapping */
static BOOL quad_rect(const float *t0, const float *t1, double *r, struct radeon_compt *c)
{
    float ux[4], uy[4];
    int n = 0;
    for (int k = 0; k < 6; k++) {
        const float *v = k < 3 ? t0 + 4 * k : t1 + 4 * (k - 3);
        int j;
        for (j = 0; j < n; j++)
            if (ux[j] == v[0] && uy[j] == v[1]) break;
        if (j == n) {
            if (n == 4) return FALSE;
            ux[n] = v[0]; uy[n] = v[1]; n++;
        }
    }
    if (n != 4)
        return FALSE;
    float xa = ux[0], xb = ux[0], ya = uy[0], yb = uy[0];
    for (int j = 1; j < 4; j++) {
        if (ux[j] != xa) xb = ux[j];
        if (uy[j] != ya) yb = uy[j];
    }
    if (xa == xb || ya == yb)
        return FALSE;
    int corners = 0;
    for (int j = 0; j < 4; j++) {
        if ((ux[j] != xa && ux[j] != xb) || (uy[j] != ya && uy[j] != yb)) return FALSE;
        corners |= 1 << ((ux[j] == xb) | ((uy[j] == yb) << 1));
    }
    if (corners != 15)
        return FALSE;
    struct radeon_compt c2 = *c;
    if (!radeon_si_gfx_compt_tri(c, t0) || !radeon_si_gfx_compt_tri(&c2, t1))
        return FALSE;
    for (int k = 0; k < 6; k++) {
        float d = c->m[k] - c2.m[k], m = c->m[k] < 0 ? -c->m[k] : c->m[k];
        if (d < 0) d = -d;
        if (d > 1e-4f * (1.0f + m)) return FALSE;
    }
    r[0] = xa < xb ? xa : xb; r[2] = xa < xb ? xb : xa;
    r[1] = ya < yb ? ya : yb; r[3] = ya < yb ? yb : ya;
    c->edges = FALSE;
    c->incl = 0;
    return TRUE;
}

/* the three vertices (x, y, s, t) of triangle i; FALSE: w is not 1 */
static BOOL tri_get(const float *va, const UWORD *ia, ULONG i, float *v)
{
    for (int k = 0; k < 3; k++) {
        ULONG n = ia ? ia[3 * i + k] : 3 * i + k;
        const float *p = va + 5 * n;
        if (p[4] != 1.0f)
            return FALSE;
        v[4 * k] = p[0]; v[4 * k + 1] = p[1]; v[4 * k + 2] = p[2]; v[4 * k + 3] = p[3];
    }
    return TRUE;
}

/* CompositeTags with COMPTAG_VertexArray (0.58): textured triangles, the
 * texture coordinates in source pixels (SDL2's compositing renderer:
 * x, y, s, t, w per vertex, quads as two triangles, COMPVF_STW0_Present,
 * COMPFLAG_HardwareOnly -- a SoftwareFallback draws nothing there).  Two
 * triangles that make an axis-aligned rectangle with one mapping are drawn
 * as one rectangle; every other triangle is its bounding box with the
 * edge test.  Clipped to DestX/Y/Width/Height. */
static ULONG comp_vertices(struct RChip *rc, ULONG op, const struct TagItem *tags, ULONG flags, BOOL solid,
                           struct BitMapExtra *src, struct BitMapExtra *dst, struct BitMapExtra *smask,
                           BOOL has_mask, uint32 mbpp, const uint8 *msel, const uint8 *ssel, uint32 dswap,
                           BOOL s_vram, BOOL d_vram, BOOL m_vram, uint32 soff, uint32 doff, uint32 moff,
                           uint32 s_len, uint32 d_len, ULONG sx, ULONG sy, ULONG sw, ULONG sh,
                           ULONG cx, ULONG cy, ULONG cw, ULONG ch, float kd, float kdb)
{
    const float *va = (const float *)tag_val(tags, CT_VERTEXARRAY, 0);
    const UWORD *ia = (const UWORD *)tag_val(tags, CT_INDEXARRAY, 0);
    ULONG vf = tag_val(tags, CT_VERTEXFMT, 0);
    ULONG nt = tag_val(tags, CT_NUMTRIS, 0);
    float v0[12], v1[12];

    if (!va)
        return comp_fallback(rc, "vertex array without data");
    if (vf != COMPVF_STW0)
        return comp_fallback(rc, "vertex format other than x, y, s, t, w");
    if (tag_find(tags, CT_SCALEX) || tag_find(tags, CT_SCALEY) ||
        tag_find(tags, CT_OFFSETX) || tag_find(tags, CT_OFFSETY))
        return comp_fallback(rc, "vertex array with scale / offset");
    if (!nt)
        return 0;
    if (nt > 65536)
        return comp_fallback(rc, "vertex array too big");
    for (ULONG i = 0; i < nt; i++)
        if (!tri_get(va, ia, i, v0))
            return comp_fallback(rc, "vertex array with w other than 1 (perspective)");

    BOOL mod = (flags & CF_COLOR1MOD) != 0;
    /* 0.61: without COMPTAG_SrcAlpha the factor is 1.0, also for
     * SrcAlphaOverride (RadeonHD 3.7 composite: tag absent -> 1.0f).  Up to
     * 0.60 the override flag was ignored without the tag, so the alpha
     * byte of the source decided (Emotion: flags 0x1D, stripes). */
    float ka = 1.0f, kb = 0.0f, a = 1.0f;
    const struct TagItem *ta = tag_find(tags, CT_SRCALPHA);
    if (ta) {
        a = (float)ta->ti_Data * (1.0f / 65536.0f);
        if (a < 0.0f) a = 0.0f;
        if (a > 1.0f) a = 1.0f;
    }
    if (flags & CF_SRCALPHAOVR) { ka = 0.0f; kb = a; } else ka = a;
    /* destination alpha: not on the bitmap shown on the screen (its alpha
     * byte is not kept up), otherwise as graphics.library does it.  0.58b:
     * up to 0.58 every displayable bitmap counted as "no alpha"; SDL2
     * allocates its textures and render targets displayable
     * (BMATags_Displayable) and composites into them with alpha -- text
     * rendered into a cleared target came out as an opaque bar. */
    BOOL dst_alpha = !(flags & CF_IGNOREDESTA) && !(dst->Flags & BMEF_VISIBLE);
    LONG mdx = has_mask ? (LONG)tag_val(tags, CT_SRCALPHAX, sx) - (LONG)sx : 0;
    LONG mdy = has_mask ? (LONG)tag_val(tags, CT_SRCALPHAY, sy) - (LONG)sy : 0;
    float c0[4], c1[4];
    comp_color(tags, 0, c0);
    comp_color(tags, 1, c1);
    BOOL bil = (flags & CF_FILTER) != 0;
    LONG clx0 = (LONG)cx, cly0 = (LONG)cy, clx1 = (LONG)(cx + cw), cly1 = (LONG)(cy + ch);

    BOOL ok = TRUE, ram = !s_vram || !d_vram, ms = FALSE, md = FALSE;
    uint64 sg = solid ? 0 : rc->fb_gpu + soff, dg = rc->fb_gpu + doff;
    uint64 mg = has_mask ? rc->fb_gpu + moff : 0;
    uint32 mpitch = has_mask ? smask->RenderInfo.BytesPerRow : 0;
    uint32 drawn = 0, px = 0;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (rc->accel && rc->ring_busy)
        ring_kick_wait(rc);
    /* 0.59: IgnoreDestAlpha -- the destination alpha is not written */
    radeon_si_gfx_composite_keep_alpha(&rc->rs, (flags & CF_IGNOREDESTA) != 0);
    if (ram) {
        ok = radeon_si_gfx_sync(&rc->rs);
        if (ok) {
            rchip_gart_begin(rc);
            ms = s_vram || rchip_gart_map(rc, src->RenderInfo.Memory, s_len, TRUE, &sg);
            md = ms && (d_vram || rchip_gart_map(rc, dst->RenderInfo.Memory, d_len, FALSE, &dg));
            ok = ms && md;
            radeon_si_gfx_touch(&rc->rs);
        }
    }
    if (ok && has_mask && !m_vram) {
        uint32 at = 0;
        uint32 stride = stage_bits(rc, (const UBYTE *)smask->RenderInfo.Memory,
                                   (int32)smask->RenderInfo.BytesPerRow, smask->Width * mbpp,
                                   smask->Height, &at);
        ok = stride != 0;
        mg = rc->res_gpu + RCHIP_RES_STAGING + at;
        mpitch = stride;
    }

    struct radeon_compt base, c;
    comp_t_setup(&base, op, solid, sg, src ? src->RenderInfo.BytesPerRow : 4, ssel,
                 has_mask, mg, mpitch, mbpp, msel, mdx, mdy, smask,
                 dg, dst->RenderInfo.BytesPerRow, dswap, dst_alpha,
                 sx, sx + sw - 1, sy, sy + sh - 1, ka, kb, kd, kdb, mod, c0, c1, bil);

    /* in chunks of 32 draws: the blocks into the staging area, then the draws */
    ULONG i = 0;
    while (ok && i < nt) {
        uint32 at = 0, nd = 0;
        volatile uint32 *bc = staging_alloc(rc, 32 * 256, &at);
        struct { uint16 x, y, w, h; uint8 kill; } dr[32];
        uint32 blk[48];
        if (!bc) { ok = FALSE; break; }
        while (i < nt && nd < 32) {
            double r[4];
            LONG ax, bx, ay, by;
            BOOL kill;
            c = base;
            tri_get(va, ia, i, v0);
            if (i + 1 < nt && tri_get(va, ia, i + 1, v1) && quad_rect(v0, v1, r, &c)) {
                i += 2;
                if (!px_span(r[0], r[2], clx0, clx1, &ax, &bx) || !px_span(r[1], r[3], cly0, cly1, &ay, &by))
                    continue;
                kill = FALSE;
            } else {
                i++;
                c = base;
                if (!radeon_si_gfx_compt_tri(&c, v0))
                    continue;                   /* no area */
                double xmin = v0[0], xmax = v0[0], ymin = v0[1], ymax = v0[1];
                for (int k = 1; k < 3; k++) {
                    if (v0[4 * k] < xmin) xmin = v0[4 * k];
                    if (v0[4 * k] > xmax) xmax = v0[4 * k];
                    if (v0[4 * k + 1] < ymin) ymin = v0[4 * k + 1];
                    if (v0[4 * k + 1] > ymax) ymax = v0[4 * k + 1];
                }
                /* every pixel centre in the triangle lies in [min - 0.5, max + 0.5) */
                if (!px_span(xmin - 0.5, xmax + 0.5, clx0, clx1, &ax, &bx) ||
                    !px_span(ymin - 0.5, ymax + 0.5, cly0, cly1, &ay, &by))
                    continue;
                kill = TRUE;
            }
            radeon_si_gfx_compt_words(blk, &c);
            for (int k = 0; k < 48; k++) bc[nd * 64 + k] = bswap32(blk[k]);
            dr[nd].x = (uint16)ax; dr[nd].y = (uint16)ay;
            dr[nd].w = (uint16)(bx - ax); dr[nd].h = (uint16)(by - ay);
            dr[nd].kill = (uint8)kill;
            nd++;
        }
        if (!nd)
            continue;
        radeon_si_gfx_compt_written(&rc->rs, &bc[(nd - 1) * 64 + 47]);
        for (uint32 k = 0; ok && k < nd; k++) {
            ok = radeon_si_gfx_composite_t(&rc->rs, rc->res_gpu + RCHIP_RES_STAGING + at + k * 256,
                    dr[k].kill, dg, dst->RenderInfo.BytesPerRow, dswap,
                    dr[k].x, dr[k].y, dr[k].w, dr[k].h, sg, solid ? sg : sg + s_len);
            drawn++;
            px += (uint32)dr[k].w * dr[k].h;
        }
    }
    if (ram) {
        ok = ok && radeon_si_gfx_sync(&rc->rs);
        if (md && !d_vram) rchip_gart_unmap(rc, dst->RenderInfo.Memory, d_len, FALSE);
        if (ms && !s_vram) rchip_gart_unmap(rc, src->RenderInfo.Memory, s_len, TRUE);
        rc->gart_calls++;
        if (!ok) rc->gart_fails++;
    } else if (ok && drawn)
        gfx_arm(rc);
    radeon_si_gfx_composite_keep_alpha(&rc->rs, FALSE);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (!ok)
        return comp_fallback(rc, ram ? "vertex array: main memory over the GART refused"
                                     : "vertex array: engine refused (surface alignment, staging or a hang)");
    rc->comp_hw++;
    rc->comp_mask++;
    rc->comp_vtx++;
    rc->comp_px += px >> 4;
    return 0;
}

/* graphics.library CompositeTags on the 3D engine (BoardInfo slot 50).
 * Source: a 32-bit bitmap or COMPSRC_SOLIDCOLOR (Color0); optional source
 * alpha mask (8-bit CLUT/ALPHA8 or the alpha byte of a 32-bit bitmap, at
 * SrcAlphaX/Y, default SrcX/Y; it replaces the source alpha); optional
 * Color1Modulate (source times Color1).  Those three go through the
 * parameter-block shader (nearest), the plain case through the 16-SGPR
 * shaders (nearest / bilinear).  Bitmaps in main memory over the GART; a
 * mask in main memory is copied into the staging area by the CPU. */
static ULONG rchip_Composite_impl(struct BoardInfo *bi, ULONG op, APTR sbm, APTR dbm,
                                  struct BitMapExtra *src, struct BitMapExtra *dst,
                                  struct BitMapExtra *smask, struct BitMapExtra *dmask,
                                  const struct TagItem *tags)
{
    struct RChip *rc = g_rchip;
    uint8 ssel[4], dsel[4], msel[4] = { 0, 0, 0, 0 };
    uint32 sswap = 0, dswap = 0, mswap = 0, soff = 0, doff = 0, moff = 0;
    (void)bi; (void)dbm;

    if (!rc || !rc->gfx2d || !radeon_si_gfx_composite_ok(&rc->rs))
        return 3;
    if (op > 14)
        return 6;                                   /* COMPERR_UnknownOperator */
    /* graphics.library 54.256 replaces COMPSRC_SOLIDCOLOR by a 1x1 ARGB32
     * stand-in bitmap in main memory (no BitMapExtra for us) and puts the
     * original pointer into COMPTAG_Private2 in front of the caller's tags
     * (disassembly at 0x100c808); the colour comes from those tags */
    const struct TagItem *tp2 = tag_find(tags, CT_PRIVATE2);
    BOOL solid = sbm == COMPSRC_SOLID || (tp2 && tp2->ti_Data == (ULONG)COMPSRC_SOLID);
    if (rc->comp_hw + rc->comp_sw < 4)
        DCHIP("composite: call op %lu src %p%s dst %p smask %p dmask %p tags %p; src %ux%u fmt %lu "
              "pitch %u, dst %ux%u fmt %lu pitch %u",
              (unsigned long)op, (void *)src, solid ? " (solid colour)" : "", (void *)dst,
              (void *)smask, (void *)dmask, (void *)tags,
              src ? src->Width : 0, src ? src->Height : 0, src ? (unsigned long)src->RenderInfo.RGBFormat : 0,
              src ? src->RenderInfo.BytesPerRow : 0,
              dst ? dst->Width : 0, dst ? dst->Height : 0, dst ? (unsigned long)dst->RenderInfo.RGBFormat : 0,
              dst ? dst->RenderInfo.BytesPerRow : 0);
    comp_note_kind(rc, op, solid, src, dst, smask, tags);
    if (!dst || (!solid && (!src || src == dst)))
        return comp_fallback(rc, "no source or destination bitmap");
    if (dmask || tag_find(tags, CT_DESTMASK))
        return comp_fallback(rc, "destination alpha mask");
    ULONG flags = tag_val(tags, CT_FLAGS, 0);
    /* 0.58: vertex arrays, DestAlpha and filtered scaling with mask /
     * colour modulation go through the general shader (composite_t) */
    BOOL tok = radeon_si_gfx_compt_ok(&rc->rs);
    const struct TagItem *tva = tag_find(tags, CT_VERTEXARRAY);
    const struct TagItem *tda = tag_find(tags, CT_DESTALPHA);
    float kd = 1.0f, kdb = 0.0f;
    if (tda) {
        float k = (float)(LONG)tda->ti_Data * (1.0f / 65536.0f);
        if (k < 0.0f) k = 0.0f;
        if (k > 1.0f) k = 1.0f;
        if (flags & CF_DESTALPHAOVR) { kd = 0.0f; kdb = k; } else kd = k;
    } else if (flags & CF_DESTALPHAOVR)
        return comp_fallback(rc, "destination alpha override without a DestAlpha value");
    BOOL da_id = kd == 1.0f && kdb == 0.0f;   /* DestAlpha 1.0, modulating: no change */
    if ((tva || !da_id) && !tok)
        return comp_fallback(rc, tva ? "vertex array (general shader failed its self-test)"
                                     : "destination alpha (general shader failed its self-test)");
    BOOL has_mask = smask != NULL || tag_find(tags, CT_SRCMASK) != NULL;
    if (has_mask && (!smask || smask == dst))
        return comp_fallback(rc, "alpha mask without bitmap data");
    BOOL mod = (flags & CF_COLOR1MOD) != 0;
    BOOL ext = solid || has_mask || mod;
    if (ext && !radeon_si_gfx_composite_mask_ok(&rc->rs) && !tok)
        return comp_fallback(rc, "mask / colour shader failed its self-test");
    if (!comp_format(dst->RenderInfo.RGBFormat, dsel, &dswap))
        return comp_fallback(rc, "pixel format");
    if (solid) {
        for (int k = 0; k < 4; k++) ssel[k] = dsel[k];     /* not read: no source */
    } else if (!comp_format(src->RenderInfo.RGBFormat, ssel, &sswap))
        return comp_fallback(rc, "pixel format");
    uint32 mbpp = 0;
    if (has_mask) {
        RGBFTYPE mf = smask->RenderInfo.RGBFormat;
        if (mf == RGBFB_CLUT || mf == RGBFB_ALPHA8)
            mbpp = 1;
        else if (comp_format(mf, msel, &mswap))
            mbpp = 4;
        else
            return comp_fallback(rc, "alpha mask format");
        if (!smask->Width || !smask->Height || smask->Width > 16384 || smask->Height > 16384 ||
            !smask->RenderInfo.Memory || smask->RenderInfo.BytesPerRow < smask->Width * mbpp)
            return comp_fallback(rc, "alpha mask size");
    }
    ULONG dW = dst->Width, dH = dst->Height;
    ULONG sW = solid ? (has_mask ? smask->Width : dW) : src->Width;
    ULONG sH = solid ? (has_mask ? smask->Height : dH) : src->Height;
    if (!sW || !sH || !dW || !dH || sW > 16384 || sH > 16384 || dW > 16384 || dH > 16384 ||
        (!solid && src->RenderInfo.BytesPerRow < sW * 4) || dst->RenderInfo.BytesPerRow < dW * 4)
        return comp_fallback(rc, "bitmap sizes");
    /* bitmaps in main memory: over the GART (whole bitmap mapped for this
     * call, which then waits for the GPU); the destination must be
     * 256-byte aligned there (colour buffer) */
    BOOL s_vram = solid || rchip_mem_offset(rc, src->RenderInfo.Memory, &soff);
    BOOL d_vram = rchip_mem_offset(rc, dst->RenderInfo.Memory, &doff);
    BOOL m_vram = !has_mask || rchip_mem_offset(rc, smask->RenderInfo.Memory, &moff);
    uint32 s_len = solid ? 0 : (uint32)src->RenderInfo.BytesPerRow * sH;
    uint32 d_len = (uint32)dst->RenderInfo.BytesPerRow * dH;
    uint32 m_len = has_mask ? (uint32)smask->Width * mbpp * smask->Height : 0;
    if ((!s_vram || !d_vram) &&
        (!rc->gart || (!solid && !src->RenderInfo.Memory) || !dst->RenderInfo.Memory ||
         (!d_vram && ((uint32)dst->RenderInfo.Memory & 0xFF))))
        return comp_fallback(rc, rc->gart ? "bitmap in main memory not 256-byte aligned"
                                          : "bitmap not in card memory (no GART)");
    if (!m_vram && m_len > RCHIP_STAGING_BYTES / 2)
        return comp_fallback(rc, "alpha mask in main memory too big for the staging area");
    /* 0.51: a Picasso96 bitmap in main memory is first left to
     * graphics.library: after a SoftwareFallback it moves the bitmap into
     * card memory (RadeonHD.chip: composite main memory -> card as fast as
     * card -> card), and every later blit with it is a card blit.  Taken
     * over the GART at once (0.46..0.50), the bitmap stayed in main memory
     * and graphics.library's blits with it ran on the CPU (radeon_probe
     * 0.49: BltBitMap RAM->RTG 128x128 1229 us, 0.50 after the move: 23 us).
     * Comes the same bitmap back still in main memory, graphics.library
     * does not move it: from then on the GART is used directly. */
    if ((!s_vram || !d_vram) && !rc->comp_ram_direct) {
        APTR mem[2] = { s_vram ? NULL : src->RenderInfo.Memory, d_vram ? NULL : dst->RenderInfo.Memory };
        BOOL again = FALSE;
        for (int k = 0; k < 2; k++)
            for (int j = 0; mem[k] && j < 8; j++)
                if (rc->comp_ram_seen[j] == mem[k]) again = TRUE;
        if (again) {
            rc->comp_ram_direct = TRUE;
            DCHIP("composite: graphics.library keeps bitmaps in main memory -- from now on over the GART");
        } else {
            for (int k = 0; k < 2; k++)
                if (mem[k]) {
                    rc->comp_ram_seen[rc->comp_ram_pos & 7] = mem[k];
                    rc->comp_ram_pos++;
                }
            return comp_fallback(rc, "bitmap in main memory, left to graphics.library once "
                                     "(it can move it into card memory)");
        }
    }

    /* source rectangle, destination clip, scale, offset */
    ULONG sx = tag_val(tags, CT_SRCX, 0), sy = tag_val(tags, CT_SRCY, 0);
    ULONG sw = tag_val(tags, CT_SRCW, sW), sh = tag_val(tags, CT_SRCH, sH);
    ULONG cx = tag_val(tags, CT_DESTX, 0), cy = tag_val(tags, CT_DESTY, 0);
    ULONG cw = tag_val(tags, CT_DESTW, dW), ch = tag_val(tags, CT_DESTH, dH);
    ULONG scxf = tag_val(tags, CT_SCALEX, 0x10000), scyf = tag_val(tags, CT_SCALEY, 0x10000);
    LONG  ox = (LONG)tag_val(tags, CT_OFFSETX, 0), oy = (LONG)tag_val(tags, CT_OFFSETY, 0);
    if (!scxf || !scyf || scxf > 0x7FFFFFFFUL || scyf > 0x7FFFFFFFUL)
        return comp_fallback(rc, "scale");
    if (sx >= sW || sy >= sH || cx >= dW || cy >= dH)
        return 0;
    if (sx + sw > sW) sw = sW - sx;
    if (sy + sh > sH) sh = sH - sy;
    if (cx + cw > dW) cw = dW - cx;
    if (cy + ch > dH) ch = dH - cy;
    if (!sw || !sh || !cw || !ch)
        return 0;
    if (tva)
        return comp_vertices(rc, op, tags, flags, solid, src, dst, smask, has_mask, mbpp, msel,
                             ssel, dswap, s_vram, d_vram, m_vram, soff, doff, moff, s_len, d_len,
                             sx, sy, sw, sh, cx, cy, cw, ch, kd, kdb);
    float scx = (float)scxf * (1.0f / 65536.0f), scy = (float)scyf * (1.0f / 65536.0f);
    /* destination area covered by the scaled source, cut by the clip */
    LONG bw = (LONG)((float)sw * scx), bh = (LONG)((float)sh * scy);
    LONG x0 = ox > (LONG)cx ? ox : (LONG)cx, y0 = oy > (LONG)cy ? oy : (LONG)cy;
    LONG x1 = ox + bw < (LONG)(cx + cw) ? ox + bw : (LONG)(cx + cw);
    LONG y1 = oy + bh < (LONG)(cy + ch) ? oy + bh : (LONG)(cy + ch);
    if (x1 <= x0 || y1 <= y0)
        return 0;                                   /* nothing visible */
    float stepx = 1.0f / scx, stepy = 1.0f / scy;
    BOOL scaled = scxf != 0x10000 || scyf != 0x10000;
    BOOL bil = (flags & CF_FILTER) && scaled;
    /* 0.61: without COMPTAG_SrcAlpha the factor is 1.0, also for
     * SrcAlphaOverride (RadeonHD 3.7 composite: tag absent -> 1.0f).  Up to
     * 0.60 the override flag was ignored without the tag, so the alpha
     * byte of the source decided (Emotion: flags 0x1D, stripes). */
    float ka = 1.0f, kb = 0.0f, a = 1.0f;
    const struct TagItem *ta = tag_find(tags, CT_SRCALPHA);
    if (ta) {
        a = (float)ta->ti_Data * (1.0f / 65536.0f);
        if (a < 0.0f) a = 0.0f;
        if (a > 1.0f) a = 1.0f;
    }
    if (flags & CF_SRCALPHAOVR) { ka = 0.0f; kb = a; } else ka = a;
    /* destination alpha: not on the bitmap shown on the screen (its alpha
     * byte is not kept up), otherwise as graphics.library does it.  0.58b:
     * up to 0.58 every displayable bitmap counted as "no alpha"; SDL2
     * allocates its textures and render targets displayable
     * (BMATags_Displayable) and composites into them with alpha -- text
     * rendered into a cleared target came out as an opaque bar. */
    BOOL dst_alpha = !(flags & CF_IGNOREDESTA) && !(dst->Flags & BMEF_VISIBLE);
    if (op == 2 && !dst_alpha && da_id)
        return 0;           /* Dest on a destination without alpha: nothing changes
                               (with alpha the colour becomes D * Da, as in software) */
    /* 0.58: the general shader for what the others cannot do: DestAlpha,
     * filtered scaling with mask / colour modulation / solid colour, and
     * filtered scaling with SrcAlphaOverride (the plain bilinear shader
     * only modulates the alpha) */
    BOOL gen = !da_id || (bil && ext) || (bil && kb != 0.0f) ||
               (ext && !radeon_si_gfx_composite_mask_ok(&rc->rs));
    if (gen && !tok)
        return comp_fallback(rc, !da_id ? "destination alpha" : "filtered scaling with mask / colour modulation");
    LONG mdx = has_mask ? (LONG)tag_val(tags, CT_SRCALPHAX, sx) - (LONG)sx : 0;
    LONG mdy = has_mask ? (LONG)tag_val(tags, CT_SRCALPHAY, sy) - (LONG)sy : 0;
    float c0[4], c1[4];
    comp_color(tags, 0, c0);
    comp_color(tags, 1, c1);

    BOOL ok = TRUE, ram = !s_vram || !d_vram, ms = FALSE, md = FALSE;
    uint64 sg = solid ? 0 : rc->fb_gpu + soff, dg = rc->fb_gpu + doff;
    uint64 mg = has_mask ? rc->fb_gpu + moff : 0;
    uint32 mpitch = has_mask ? smask->RenderInfo.BytesPerRow : 0;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if (rc->accel && rc->ring_busy)
        ring_kick_wait(rc);
    /* 0.59: IgnoreDestAlpha -- the destination alpha is not written */
    radeon_si_gfx_composite_keep_alpha(&rc->rs, (flags & CF_IGNOREDESTA) != 0);
    if (ram) {
        ok = radeon_si_gfx_sync(&rc->rs);
        if (ok) {
            rchip_gart_begin(rc);
            ms = s_vram || rchip_gart_map(rc, src->RenderInfo.Memory, s_len, TRUE, &sg);
            md = ms && (d_vram || rchip_gart_map(rc, dst->RenderInfo.Memory, d_len, FALSE, &dg));
            ok = ms && md;
            radeon_si_gfx_touch(&rc->rs);
        }
    }
    if (ok && has_mask && !m_vram) {
        /* mask in main memory (usually a small glyph map): into the staging
         * area (at most half of it, so the block below cannot wrap onto it) */
        uint32 at = 0;
        uint32 stride = stage_bits(rc, (const UBYTE *)smask->RenderInfo.Memory,
                                   (int32)smask->RenderInfo.BytesPerRow, smask->Width * mbpp,
                                   smask->Height, &at);
        ok = stride != 0;
        mg = rc->res_gpu + RCHIP_RES_STAGING + at;
        mpitch = stride;
    }
    if (ok && gen) {
        struct radeon_compt c;
        uint32 blk[48], at = 0;
        volatile uint32 *bc = staging_alloc(rc, 256, &at);
        ok = bc != NULL;
        if (ok) {
            comp_t_setup(&c, op, solid, sg, src ? src->RenderInfo.BytesPerRow : 4, ssel,
                         has_mask, mg, mpitch, mbpp, msel, mdx, mdy, smask,
                         dg, dst->RenderInfo.BytesPerRow, dswap, dst_alpha,
                         sx, sx + sw - 1, sy, sy + sh - 1, ka, kb, kd, kdb, mod, c0, c1, bil);
            c.m[0] = stepx; c.m[1] = 0.0f; c.m[2] = (float)sx - (float)ox * stepx;
            c.m[3] = 0.0f;  c.m[4] = stepy; c.m[5] = (float)sy - (float)oy * stepy;
            radeon_si_gfx_compt_words(blk, &c);
            for (int k = 0; k < 48; k++) bc[k] = bswap32(blk[k]);
            radeon_si_gfx_compt_written(&rc->rs, &bc[47]);
            ok = radeon_si_gfx_composite_t(&rc->rs, rc->res_gpu + RCHIP_RES_STAGING + at, FALSE,
                    dg, dst->RenderInfo.BytesPerRow, dswap,
                    (uint32)x0, (uint32)y0, (uint32)(x1 - x0), (uint32)(y1 - y0),
                    sg, solid ? sg : sg + s_len);
        }
    } else if (ok && ext) {
        uint32 blk[36], at = 0;
        volatile uint32 *bc = staging_alloc(rc, 256, &at);
        ok = bc != NULL;
        if (ok) {
            radeon_si_gfx_composite_words(blk, op, sg, solid ? 4 : src->RenderInfo.BytesPerRow, ssel,
                    solid, dg, dst->RenderInfo.BytesPerRow, dswap,
                    stepx, stepy, (float)sx - (float)ox * stepx, (float)sy - (float)oy * stepy,
                    sx, sx + sw - 1, sy, sy + sh - 1, ka, kb, dst_alpha);
            blk[16] = (uint32)mg;
            blk[17] = (uint32)(mg >> 32) & 0xFFFF;
            blk[18] = has_mask ? 0xFFFFFFFFUL : 0;      /* no mask: its loads return 0 */
            blk[19] = mbpp == 4 ? ((uint32)(4 + msel[3]) << 9) | (10u << 15)
                                : (4u << 9) | (1u << 15);
            blk[20] = mpitch;
            blk[21] = mbpp ? mbpp : 1;
            blk[22] = (uint32)mdx;
            blk[23] = (uint32)mdy;
            blk[24] = has_mask ? smask->Width - 1 : 0;
            blk[25] = has_mask ? smask->Height - 1 : 0;
            for (int k = 0; k < 4; k++) {
                blk[26 + k] = fbits(solid ? 0.0f : mod ? c1[k] : 1.0f);
                blk[30 + k] = fbits(solid ? (mod ? c0[k] * c1[k] : c0[k]) : 0.0f);
            }
            blk[34] = fbits(has_mask ? 1.0f : 0.0f);
            blk[35] = 0;
            ok = radeon_si_gfx_composite_m(&rc->rs, op, blk, bc, rc->res_gpu + RCHIP_RES_STAGING + at,
                    dg, dst->RenderInfo.BytesPerRow, dswap,
                    (uint32)x0, (uint32)y0, (uint32)(x1 - x0), (uint32)(y1 - y0));
        }
    } else if (ok) {
        ok = radeon_si_gfx_composite(&rc->rs, op, sg, src->RenderInfo.BytesPerRow, ssel,
                dg, dst->RenderInfo.BytesPerRow, dswap,
                (uint32)x0, (uint32)y0, (uint32)(x1 - x0), (uint32)(y1 - y0),
                stepx, stepy, (float)sx - (float)ox * stepx, (float)sy - (float)oy * stepy,
                sx, sx + sw - 1, sy, sy + sh - 1, ka, kb, bil, dst_alpha);
    }
    if (ram) {
        ok = ok && radeon_si_gfx_sync(&rc->rs);
        if (md && !d_vram) rchip_gart_unmap(rc, dst->RenderInfo.Memory, d_len, FALSE);
        if (ms && !s_vram) rchip_gart_unmap(rc, src->RenderInfo.Memory, s_len, TRUE);
        rc->gart_calls++;
        if (!ok) rc->gart_fails++;
    } else if (ok)
        gfx_arm(rc);
    radeon_si_gfx_composite_keep_alpha(&rc->rs, FALSE);
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if (!ok)
        return comp_fallback(rc, ram ? "main memory over the GART refused (size, mapping or engine)"
                                     : "engine refused (surface alignment, staging or a hang)");
    rc->comp_hw++;
    if (ext || gen) rc->comp_mask++;
    rc->comp_px += (uint32)((x1 - x0) * (y1 - y0)) >> 4;
    return 0;
}

static ULONG rchip_Composite(struct BoardInfo *bi, ULONG op, APTR sbm, APTR dbm,
                             struct BitMapExtra *src, struct BitMapExtra *dst,
                             struct BitMapExtra *smask, struct BitMapExtra *dmask,
                             const struct TagItem *tags)
{
    uint64 t0 = radeon_ticks();
    ULONG r = rchip_Composite_impl(bi, op, sbm, dbm, src, dst, smask, dmask, tags);
    if (g_rchip) { g_rchip->slot_ticks[7] += radeon_ticks() - t0; g_rchip->slot_calls[7]++; }
    return r;
}

static void rchip_WaitBlitter(struct BoardInfo *bi)
{
    uint64 t0 = radeon_ticks();
    (void)bi;
    rchip_accel_sync(g_rchip);
    if (g_rchip) {
        g_rchip->slot_ticks[6] += radeon_ticks() - t0;
        g_rchip->slot_calls[6]++;
        rchip_accel_stats(g_rchip, FALSE);
    }
}

/* ---------------------------------------------------------------------
 * Start-up
 * --------------------------------------------------------------------- */
static BOOL dma_selftest(struct RChip *rc)
{
    volatile uint32 *t = (volatile uint32 *)(rc->vram_cpu + rc->res_off + RES_TEST);
    uint64 tg = rc->res_gpu + RES_TEST;

    for (int i = 0; i < 256; i++) t[i] = 0xDEADBEEFu;
    for (int i = 0; i < 16; i++) t[64 + i] = 0x01020304u * (uint32)(i + 1);

    /* fill 16 dwords at t[0] */
    if (!emit_fill(rc, tg, 64, 0x11223344u) || !ring_kick_wait(rc))
        return FALSE;
    uint32 v = t[0];
    if (v == 0x11223344u)      rc->fill_swap = FALSE;
    else if (v == 0x44332211u) rc->fill_swap = TRUE;
    else {
        DCHIP("accel: self-test fill wrote 0x%08lx (expected 0x11223344)", (unsigned long)v);
        return FALSE;
    }
    for (int i = 1; i < 16; i++)
        if (t[i] != v) {
            DCHIP("accel: self-test fill incomplete at dword %d", i);
            return FALSE;
        }
    if (t[16] != 0xDEADBEEFu) {
        DCHIP("accel: self-test fill overran");
        return FALSE;
    }
    /* copy 64 bytes t[64..79] -> t[128..143] */
    if (!emit_copy(rc, tg + 512, tg + 256, 64) || !ring_kick_wait(rc))
        return FALSE;
    for (int i = 0; i < 16; i++)
        if (t[128 + i] != 0x01020304u * (uint32)(i + 1)) {
            DCHIP("accel: self-test copy wrong at dword %d (0x%08lx)", i,
                  (unsigned long)t[128 + i]);
            return FALSE;
        }
    if (t[144] != 0xDEADBEEFu) {
        DCHIP("accel: self-test copy overran");
        return FALSE;
    }
    return TRUE;
}

/* ---------------------------------------------------------------------
 * Start-up diagnostics: what the CPU and the engines really do on this
 * card.  Everything is logged (DumpDebugBuffer, lines "diag: ...") so one
 * boot answers the open questions: cache behaviour of the VRAM mapping,
 * whether the engines deliver correct data to the CPU, engine speed and
 * the cost of one small operation.  Runs once at the end of accel init on
 * the top 4 MB of card memory (nothing is allocated yet) and on the
 * reserved block's scratch area; both are scribbled over.
 * --------------------------------------------------------------------- */
#define DIAG_AREA     0x400000u     /* 4 MB at the top of card memory */
#define DIAG_MIN_MS   50
#define DIAG_PAT_A    0xAAAAAAAAu
#define DIAG_PAT_B    0x55555555u

static uint32 diag_sink;

/* MB/s from KB moved in ms (no 64-bit division in this link) */
static unsigned long diag_mbs(uint32 kb, unsigned long ms)
{
    return ms ? (unsigned long)(kb * 125u / 128u / ms) : 0;
}

static unsigned long diag_read(const volatile uint32 *p, uint32 len)
{
    uint32 words = len / 4, s = 0, kb = 0;
    unsigned long t0, t1;
    for (uint32 i = 0; i < words; i += 8)                       /* warm-up pass */
        s += p[i] + p[i+1] + p[i+2] + p[i+3] + p[i+4] + p[i+5] + p[i+6] + p[i+7];
    t0 = radeon_jiffies();
    do {
        for (uint32 i = 0; i < words; i += 8)
            s += p[i] + p[i+1] + p[i+2] + p[i+3] + p[i+4] + p[i+5] + p[i+6] + p[i+7];
        kb += len / 1024;
        t1 = radeon_jiffies();
    } while (t1 - t0 < DIAG_MIN_MS);
    diag_sink += s;
    return diag_mbs(kb, t1 - t0);
}

static unsigned long diag_write(volatile uint32 *p, uint32 len)
{
    uint32 words = len / 4, kb = 0, v = 0x01234567u;
    unsigned long t0 = radeon_jiffies(), t1;
    do {
        for (uint32 i = 0; i < words; i += 8) {
            p[i] = v; p[i+1] = v; p[i+2] = v; p[i+3] = v;
            p[i+4] = v; p[i+5] = v; p[i+6] = v; p[i+7] = v;
        }
        v += 0x11111111u;
        kb += len / 1024;
        t1 = radeon_jiffies();
    } while (t1 - t0 < DIAG_MIN_MS);
    return diag_mbs(kb, t1 - t0);
}

static void diag_cpu_speed(struct RChip *rc, UBYTE *area, UBYTE *scratch)
{
    static const uint32 sz[3] = { 16 * 1024, 256 * 1024, 1024 * 1024 };
    static const char *const nm[3] = { "16 KB", "256 KB", "1 MB" };
    UBYTE *ram = (UBYTE *)rc->IExec->AllocVecTags(1024 * 1024, AVT_Type, MEMF_SHARED, TAG_DONE);

    if (ram)
        for (uint32 i = 0; i < 1024 * 1024 / 4; i++) ((uint32 *)ram)[i] = i;
    for (int k = 0; k < 3; k++)
        DCHIP("diag: CPU read %-6s  card memory %5lu MB/s | reserved block %5lu MB/s | system RAM %5lu MB/s",
              nm[k], diag_read((volatile uint32 *)area, sz[k]),
              diag_read((volatile uint32 *)scratch, sz[k]),
              ram ? diag_read((volatile uint32 *)ram, sz[k]) : 0UL);
    DCHIP("diag: CPU write 1 MB   card memory %5lu MB/s | reserved block %5lu MB/s | system RAM %5lu MB/s",
          diag_write((volatile uint32 *)area, 1024 * 1024),
          diag_write((volatile uint32 *)scratch, 1024 * 1024),
          ram ? diag_write((volatile uint32 *)ram, 1024 * 1024) : 0UL);
    if (ram) rc->IExec->FreeVec(ram);
}

static uint32 diag_count(const volatile uint32 *p, uint32 words, uint32 want)
{
    uint32 bad = 0;
    for (uint32 i = 0; i < words; i++)
        if (p[i] != want) bad++;
    return bad;
}

static uint32 diag_count_seq(const volatile uint32 *p, uint32 words, uint32 x)
{
    uint32 bad = 0;
    for (uint32 i = 0; i < words; i++)
        if (p[i] != (i ^ x)) bad++;
    return bad;
}

#define DIAG_BLOCK 0x10000u        /* 64 KB per consistency test */

/* GPU fill / copy, then the CPU reads the result back from card memory */
static void diag_report(const char *what, uint32 bad)
{
    DCHIP("diag: %s: %lu of %lu words wrong -> %s", what, (unsigned long)bad,
          (unsigned long)(DIAG_BLOCK / 4), bad ? "FAIL" : "PASS");
}

static void diag_consistency(struct RChip *rc, UBYTE *area, uint32 aoff)
{
    const uint32 words = DIAG_BLOCK / 4;
    volatile uint32 *a = (volatile uint32 *)area;                    /* block 0 */
    volatile uint32 *b = (volatile uint32 *)(area + DIAG_BLOCK);     /* block 1 */
    uint64 ag = rc->fb_gpu + aoff, bg = ag + DIAG_BLOCK;
    uint32 bad;

    /* DMA fill */
    for (uint32 i = 0; i < words; i++) a[i] = DIAG_PAT_A;
        if (!fill_rect(rc, ag, 4096, 4096, DIAG_BLOCK / 4096, DIAG_PAT_B) || !ring_kick_wait(rc)) {
        DCHIP("diag: DMA fill test: engine did not finish");
        return;
    }
    bad = diag_count(a, words, DIAG_PAT_B);
    diag_report("DMA fill", bad);

    /* DMA copy: CPU writes the source (write-through must reach the card) */
    for (uint32 i = 0; i < words; i++) { a[i] = i ^ 0x600DF00Du; b[i] = 0; }
    if (!copy_rect(rc, bg, 4096, ag, 4096, 4096, DIAG_BLOCK / 4096, FALSE) || !ring_kick_wait(rc)) {
        DCHIP("diag: DMA copy test: engine did not finish");
        return;
    }
    bad = diag_count_seq(b, words, 0x600DF00Du);
    diag_report("DMA copy (CPU -> GPU -> CPU)", bad);

    if (!rc->gfx2d) {
        DCHIP("diag: 3D engine not available -- 3D consistency tests skipped");
        return;
    }
    /* 3D fill: 256 x 64 pixels, 32 bit, pitch 1024 */
    for (uint32 i = 0; i < words; i++) a[i] = DIAG_PAT_A;
    if (!radeon_si_gfx_fill(&rc->rs, ag, 1024, 4, 0, 0, 256, 64, gfx_value(DIAG_PAT_B, 4), 0xCC) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("diag: 3D fill test: engine did not finish");
        return;
    }
    bad = diag_count(a, words, DIAG_PAT_B);
    diag_report("3D fill", bad);

    /* 3D copy */
    for (uint32 i = 0; i < words; i++) { a[i] = i ^ 0x600DF00Du; b[i] = 0; }
    if (!radeon_si_gfx_copy(&rc->rs, ag, 1024, bg, 1024, 4, 0, 0, 0, 0, 256, 64, 0xCC) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("diag: 3D copy test: engine did not finish");
        return;
    }
    bad = diag_count_seq(b, words, 0x600DF00Du);
    diag_report("3D copy (CPU -> GPU -> CPU)", bad);

    /* CP DMA copy: the whole block, a rectangle with offsets, and
     * overlapping moves in one surface (down and up) */
    for (uint32 i = 0; i < words; i++) { a[i] = i ^ 0x600DF00Du; b[i] = 0; }
    if (!radeon_si_gfx_cpcopy(&rc->rs, ag, 1024, bg, 1024, 4, 0, 0, 0, 0, 256, 64) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("diag: CP DMA copy test: engine did not finish");
        rc->cp_copy = FALSE;
        return;
    }
    bad = diag_count_seq(b, words, 0x600DF00Du);
    diag_report("CP DMA copy, whole block", bad);
    if (bad) rc->cp_copy = FALSE;

    for (uint32 i = 0; i < words; i++) b[i] = 0;
    if (!radeon_si_gfx_cpcopy(&rc->rs, ag, 1024, bg, 1024, 4, 3, 2, 7, 5, 100, 20) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("diag: CP DMA rectangle test: engine did not finish");
        rc->cp_copy = FALSE;
        return;
    }
    bad = 0;
    for (uint32 yy = 0; yy < 64; yy++)
        for (uint32 xx = 0; xx < 256; xx++) {
            uint32 want = 0;
            if (xx >= 7 && xx < 107 && yy >= 5 && yy < 25)
                want = ((yy - 3) * 256 + (xx - 4)) ^ 0x600DF00Du;
            if (b[yy * 256 + xx] != want) bad++;
        }
    diag_report("CP DMA copy, rectangle with offsets", bad);
    if (bad) rc->cp_copy = FALSE;

    for (uint32 i = 0; i < words; i++) a[i] = i ^ 0x600DF00Du;
    if (!radeon_si_gfx_cpcopy(&rc->rs, ag, 1024, ag, 1024, 4, 0, 0, 0, 7, 256, 40) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("diag: CP DMA overlap (down) test: engine did not finish");
        rc->cp_copy = FALSE;
        return;
    }
    bad = 0;
    for (uint32 yy = 7; yy < 47; yy++)
        for (uint32 xx = 0; xx < 256; xx++)
            if (a[yy * 256 + xx] != (((yy - 7) * 256 + xx) ^ 0x600DF00Du)) bad++;
    diag_report("CP DMA copy, overlapping, moving down", bad);
    if (bad) rc->cp_copy = FALSE;

    for (uint32 i = 0; i < words; i++) a[i] = i ^ 0x600DF00Du;
    if (!radeon_si_gfx_cpcopy(&rc->rs, ag, 1024, ag, 1024, 4, 0, 7, 0, 0, 256, 40) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("diag: CP DMA overlap (up) test: engine did not finish");
        rc->cp_copy = FALSE;
        return;
    }
    bad = 0;
    for (uint32 yy = 0; yy < 40; yy++)
        for (uint32 xx = 0; xx < 256; xx++)
            if (a[yy * 256 + xx] != (((yy + 7) * 256 + xx) ^ 0x600DF00Du)) bad++;
    diag_report("CP DMA copy, overlapping, moving up", bad);
    if (bad) rc->cp_copy = FALSE;
}

static void diag_throughput(struct RChip *rc, uint32 aoff)
{
    uint64 ag = rc->fb_gpu + aoff;
    unsigned long t0, ms;
    uint32 n;
    BOOL ok;

    t0 = radeon_jiffies();
    for (n = 0; n < 8; n++)
        if (!fill_rect(rc, ag, 4096, 4096, 1024, 0)) break;
    ok = n == 8 && ring_kick_wait(rc);
    ms = radeon_jiffies() - t0;
    if (ok) DCHIP("diag: DMA fill 32 MB: %lu ms = %lu MB/s", ms, diag_mbs(32 * 1024, ms));

    t0 = radeon_jiffies();
    for (n = 0; n < 16; n++)
        if (!copy_rect(rc, ag + 0x200000, 4096, ag, 4096, 4096, 512, FALSE)) break;
    ok = n == 16 && ring_kick_wait(rc);
    ms = radeon_jiffies() - t0;
    if (ok) DCHIP("diag: DMA copy 32 MB: %lu ms = %lu MB/s", ms, diag_mbs(32 * 1024, ms));

    /* one small DMA operation, waited for each time (what dma_fill costs) */
    t0 = radeon_jiffies();
    for (n = 0; n < 1000; n++)
        if (!fill_rect(rc, ag, 4096, 4096, 4, 0) || !ring_kick_wait(rc)) break;
    ms = radeon_jiffies() - t0;
    if (n == 1000) DCHIP("diag: DMA small fill (16 KB), waited: %lu us per operation", ms);

    if (!rc->gfx2d) return;

    t0 = radeon_jiffies();
    for (n = 0; n < 32; n++)
        if (!radeon_si_gfx_fill(&rc->rs, ag, 2048, 4, 0, 0, 512, 512, 0, 0xCC)) break;
    ok = n == 32 && radeon_si_gfx_sync(&rc->rs);
    ms = radeon_jiffies() - t0;
    if (ok) DCHIP("diag: 3D fill 32 x 512x512x32: %lu ms = %lu MB/s", ms, diag_mbs(32 * 1024, ms));

    /* 0.50: 3D engine against CP DMA for big plain copies, both layouts:
     * rows back to back (pitch = row, one DMA packet) and rows inside a
     * wider bitmap (pitch 4096, one packet per row -- a window on the
     * screen).  CP DMA is used later only for the layout it wins.
     * 0.51: the destination at four distances from the source (exactly
     * 1 or 2 MB and 256 / 1536 bytes more), 8 copies each: 0.50 measured
     * only "exactly 1 MB apart" (CP DMA 452 us), while radeon_probe 0.48/
     * 0.49 timed CP DMA between two real bitmaps at 108..111 us -- where
     * source and destination fall on the memory channels matters. */
    {
        static const char *const lay[2] = { "rows back to back", "rows in a 4096-byte pitch" };
        unsigned long hz = radeon_tick_hz();
        rc->cp_block_fast = rc->cp_rows_fast = FALSE;
        for (int l = 0; l < 2 && hz; l++) {
            static const uint32 extra[4] = { 0, 256, 1536, 0x100100 };
            uint32 pitch = l ? 4096 : 2048;
            uint64 t3 = 0, tc = 0, tt;
            BOOL ok3 = TRUE, okc = TRUE;
            for (int o = 0; o < 4; o++) {
                /* rows layout: source 2 MB + 2 KB high; the destination must
                 * stay inside the 4 MB area (the last distance is 1 MB there) */
                uint64 dg2 = ag + (l ? 0x200000 + (o == 3 ? 0x100 : extra[o])
                                     : 0x100000 + extra[o]);
                tt = radeon_ticks();
                for (n = 0; n < 8; n++)
                    if (!radeon_si_gfx_copy(&rc->rs, ag, pitch, dg2, pitch, 4, 0, 0, 0, 0, 512, 512, 0xCC)) break;
                ok3 = ok3 && n == 8 && radeon_si_gfx_sync(&rc->rs);
                t3 += radeon_ticks() - tt;
                tt = radeon_ticks();
                for (n = 0; n < 8; n++)
                    if (!radeon_si_gfx_cpcopy(&rc->rs, ag, pitch, dg2, pitch, 4, 0, 0, 0, 0, 512, 512)) break;
                okc = okc && n == 8 && radeon_si_gfx_sync(&rc->rs);
                tc += radeon_ticks() - tt;
            }
            unsigned long us3 = (unsigned long)(t3 * 1000000ULL / hz / 32);
            unsigned long usc = (unsigned long)(tc * 1000000ULL / hz / 32);
            BOOL fast = okc && (!ok3 || usc < us3);
            if (l) rc->cp_rows_fast = fast; else rc->cp_block_fast = fast;
            DCHIP("diag: copy 512x512x32, %s: 3D engine %lu us%s, CP DMA %lu us%s -> %s",
                  lay[l], us3, ok3 ? "" : " (failed)", usc, okc ? "" : " (failed)",
                  fast ? "CP DMA" : "3D engine");
        }
    }

    /* one small 3D operation: queued (submission cost) and waited for each time */
    t0 = radeon_jiffies();
    for (n = 0; n < 1000; n++)
        if (!radeon_si_gfx_fill(&rc->rs, ag, 2048, 4, 0, 0, 16, 16, 0, 0xCC)) break;
    ok = n == 1000 && radeon_si_gfx_sync(&rc->rs);
    ms = radeon_jiffies() - t0;
    if (ok) DCHIP("diag: 3D small fill 16x16, queued: %lu us per operation", ms);

    t0 = radeon_jiffies();
    for (n = 0; n < 1000; n++)
        if (!radeon_si_gfx_fill(&rc->rs, ag, 2048, 4, 0, 0, 16, 16, 0, 0xCC) ||
            !radeon_si_gfx_sync(&rc->rs)) break;
    ms = radeon_jiffies() - t0;
    if (n == 1000) DCHIP("diag: 3D small fill 16x16, waited: %lu us per operation", ms);
}

static void rchip_diag(struct RChip *rc)
{
    uint32 aoff;
    if (rc->res_off < 4 * DIAG_AREA || !radeon_jiffies()) {
        DCHIP("diag: skipped (card memory too small or no time base)");
        return;
    }
    aoff = rc->res_off - DIAG_AREA;
    DCHIP("diag: --- start (top 4 MB of card memory at VRAM +0x%08lx, reserved block at +0x%08lx) ---",
          (unsigned long)aoff, (unsigned long)rc->res_off);
    diag_cpu_speed(rc, rc->vram_cpu + aoff, rc->vram_cpu + rc->res_off + RES_SCRATCH);
    diag_consistency(rc, rc->vram_cpu + aoff, aoff);
    diag_throughput(rc, aoff);
    DCHIP("diag: --- end ---");
}

/* DMA0 ring set up and started: cayman_dma_stop(), then cayman_dma_resume()
 * (0.61: own function, also after a GPU reset) */
static void dma_resume(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    rc->ring_cpu = (volatile uint32 *)(rc->vram_cpu + rc->res_off + RES_RING);
    uint64 ring_gpu = rc->res_gpu + RES_RING;
    uint64 wb_gpu   = rc->res_gpu + RES_TEST + 0xff0;
    for (int i = 0; i < RING_DW; i++)
        rc->ring_cpu[i] = DMA_PACKET(DMA_PACKET_NOP, 0, 0, 0, 0);

    rad_wreg32(rs, DMA_RB_CNTL, rad_rreg32(rs, DMA_RB_CNTL) & ~DMA_RB_ENABLE);
    rad_wreg32(rs, DMA_SEM_INCOMPLETE_TIMER_CNTL, 0);
    rad_wreg32(rs, DMA_SEM_WAIT_FAIL_TIMER_CNTL, 0);
    uint32 rb_cntl = (12u << 1) /* log2(4096 dwords) */
                   | DMA_RB_SWAP_ENABLE | DMA_RPTR_WRITEBACK_SWAP_ENABLE;
    rad_wreg32(rs, DMA_RB_CNTL, rb_cntl);
    rad_wreg32(rs, DMA_RB_RPTR, 0);
    rad_wreg32(rs, DMA_RB_WPTR, 0);
    rad_wreg32(rs, DMA_RB_RPTR_ADDR_HI, (uint32)(wb_gpu >> 32) & 0xff);
    rad_wreg32(rs, DMA_RB_RPTR_ADDR_LO, (uint32)wb_gpu & 0xfffffffcu);
    rad_wreg32(rs, DMA_RB_BASE, (uint32)(ring_gpu >> 8));
    rad_wreg32(rs, DMA_IB_CNTL, DMA_IB_ENABLE | CMD_VMID_FORCE | DMA_IB_SWAP_ENABLE);
    rad_wreg32(rs, DMA_CNTL, rad_rreg32(rs, DMA_CNTL) & ~CTXEMPTY_INT_ENABLE);
    rc->ring_wptr = 0;
    rc->ring_pending = 0;
    rc->ring_busy = FALSE;
    rc->ring_rptr_seen = 0;
    rad_wreg32(rs, DMA_RB_WPTR, 0);
    rad_wreg32(rs, DMA_RB_CNTL, rb_cntl | DMA_RB_ENABLE);
    rc->accel = TRUE;
}

/* 0.61: after a GPU reset that included the DMA engine (SOFT_RESET_DMA);
 * the caller holds accel_mutex.  Linux radeon_gpu_reset -> radeon_resume
 * -> cayman_dma_resume, then the ring tests. */
void rchip_accel_dma_restart(struct RChip *rc)
{
    if (!rc->accel_mutex)                  /* DMA was never started */
        return;
    dma_resume(rc);
    if (!dma_selftest(rc)) {
        DCHIP("gfx reset: DMA engine self-test failed -- DMA engine off");
        dma_stop(rc);
        return;
    }
    DCHIP("gfx reset: DMA engine running again");
}

/* Called from HardwareInit after the BoardInfo vtable is filled.
 * res_off: offset of the reserved block in board memory. */
void rchip_accel_init(struct RChip *rc, struct BoardInfo *bi)
{
    struct RadeonState *rs = &rc->rs;

    /* the markers graphics.library has put into the fallback slots */
    mark_FillRectFB    = (APTR)bi->FillRectFB;
    mark_BlitRectFB    = (APTR)bi->BlitRectFB;
    mark_BlitRectNMCFB = (APTR)bi->BlitRectNoMaskCompleteFB;
    mark_InvertRectFB   = (APTR)bi->InvertRectFB;
    mark_BlitTemplateFB = (APTR)bi->BlitTemplateFB;
    mark_BlitPatternFB  = (APTR)bi->BlitPatternFB;
    rc->accel = FALSE;

    if (rs->chip < CHIP_TAHITI || rs->chip > CHIP_OLAND) {
        DCHIP("accel: DMA acceleration is implemented for Southern Islands only -- graphics.library draws");
        return;
    }
    if (!rc->res_off) {
        DCHIP("accel: no reserved VRAM -- graphics.library draws");
        return;
    }
    if (!radeon_jiffies()) {
        DCHIP("accel: no time base (needed for the engine timeout) -- graphics.library draws");
        return;
    }

    dma_resume(rc);

    if (!dma_selftest(rc)) {
        DCHIP("accel: DMA self-test failed -- graphics.library draws");
        dma_stop(rc);
        return;
    }
    rc->accel_mutex = rc->IExec->AllocSysObjectTags(ASOT_MUTEX,
        ASOMUTEX_Recursive, FALSE, TAG_END);
    if (!rc->accel_mutex) {
        DCHIP("accel: no mutex -- graphics.library draws");
        dma_stop(rc);
        return;
    }
    rchip_gfx_2d_init(rc);
    if (RCHIP_DMA_SLOTS) {
        /* only the main slots; the *FB (default) slots keep graphics.library's */
        bi->FillRect               = rchip_FillRect;
        bi->BlitRect               = rchip_BlitRect;
        bi->BlitRectNoMaskComplete = rchip_BlitRectNMC;
        bi->WaitBlitter            = rchip_WaitBlitter;
        if (rc->gfx2d) {
            if (radeon_si_gfx_composite_ok(rs))
                bi->_fp50 = (void (*)(void))rchip_Composite;
            bi->InvertRect   = rchip_InvertRect;
            bi->BlitTemplate = rchip_BlitTemplate;
            bi->BlitPattern  = rchip_BlitPattern;
        }
    }
    DCHIP("accel: DMA engine running (ring at VRAM +0x%08lx, fill value %s) -- %s%s",
          (unsigned long)(rc->res_off + RES_RING), rc->fill_swap ? "swapped" : "as is",
          RCHIP_DMA_SLOTS ? "FillRect, BlitRect, BlitRectNoMaskComplete accelerated in card memory"
                          : "not used for drawing, graphics.library draws",
          rc->gfx2d ? ", 3D engine first (all raster ops); InvertRect, BlitTemplate, "
                      "BlitPattern on the 3D engine" : "");
    if (bi->_fp50)
        DCHIP("accel: composite (BoardInfo slot 50) on the 3D engine: 15 Porter-Duff operators, 32 bit formats");
    else
        DCHIP("accel: composite stays with graphics.library");
    rchip_diag(rc);
}

/* cursor image location for rchip_cursor.c */
APTR rchip_cursor_cpu(struct RChip *rc)
{
    return rc->res_off ? (APTR)(rc->vram_cpu + rc->res_off + RES_CURSOR) : NULL;
}
uint64 rchip_cursor_gpu(struct RChip *rc)
{
    return rc->res_gpu + RES_CURSOR;
}
