/* SPDX-License-Identifier: MIT */
/*
 * rchip_rm.c -- "RadeonHD_RM.resource" for radeon.chip (0.52): the 3D
 * interface kas1e's mesa.library (radeonsi + ACO) uses on AmigaOS 4.
 *
 * mesa.library does not go through Warp3D Nova: it opens this Exec
 * resource, checks its version (1) and opens a context with the API
 * version 1 of RadeonHD.chip 3.7.  The layout and the calls are taken from
 * the binaries (docs/RM_API.md): mesa.library's v1 path and RadeonHD.chip
 * 3.7's implementation, confirmed by radeon_probe stage 0 under
 * RadeonHD.chip.
 *
 * What this implements, as mesa.library calls it:
 *   context +16 GetAPIVersion(ctx) = 1
 *           +20 GetChipSetType(ctx)            (RadeonHD numbering, 64 = pitcairn)
 *           +28 GetIB(ctx, bytes)              32 KB command buffers in the GTT heap
 *           +32 GetIBGPUAddress(ctx, ib)       u64 in r3:r4
 *           +36 SubmitIB(ctx, ib, ndw)         -> fence sequence
 *           +40 FreeIB(ctx, ib, 0)             an IB that was not submitted
 *           +44 IsIdle, +48 WaitIdle, +52 IsDone(ctx, seq), +56 WaitDone(ctx, seq, 0)
 *           +60 LockCP(ctx, 0), +64 UnlockCP(ctx)
 *           +68 AllocBuffer(ctx, size, log2 align, flags), +72 FreeBuffer(ctx, buf)
 *           +76 LockView(ctx, buf, 3 = CPU / 12 = GPU), +80 UnlockView(ctx, view, 0)
 *           +92 TrackBitMap(ctx, bitmap, flags), +96 UntrackBitMap(ctx, obj, 0)
 *           +120 GetCardName(ctx)
 *   the copies (+104, +108) and the rest answer "failed" -- mesa.library's
 *   v1 path was not seen calling them.
 *
 * Memory ("heaps", RadeonHD's numbering, mesa.library reads buffer +52):
 *   1 main memory, CPU only
 *   2 GTT: locked main memory mapped into the GART pages above
 *     RCHIP_GART_RM_FIRST, CPU and GPU (0.56: 991 MB address space as with
 *     Linux radeon's 1 GB GART, up to 0.55 only 31 MB; what is really
 *     available is the free main memory, AmigaOS cannot page it out)
 *   4 VRAM behind the CPU aperture (BAR0, 256 MB: about 1.75 GB on a 2 GB card),
 *     GPU only -- Picasso96 never uses it, so 2D is not affected
 *   (3, CPU-visible VRAM, is not offered: it would come out of Picasso96's
 *   memory; RadeonHD's preference lists fall through to 2 or 4)
 * Heap choice by the flags exactly as RadeonHD.chip 3.7 does it.
 *
 * Everything runs only when mesa.library opens the resource; the 2D
 * drawing does not change.  A client command buffer goes through the same
 * ring (radeon_si_gfx_client_ib: barrier, INDIRECT_BUFFER, 2D state again).
 */
#include "rchip/rchip.h"
#include <proto/exec.h>
#include <proto/graphics.h>
#include <graphics/gfx.h>
#include <exec/resident.h>
#include <exec/exectags.h>
#include <interfaces/expansion.h>

#define RM_MAGIC_CTX   0x524D4358UL     /* 'RMCX' */
#define RM_MAGIC_DEFER 0x524D4446UL     /* pending free, not a live client buffer */
#define RM_MAGIC_BUF   0x524D4246UL     /* 'RMBF' */
#define RM_IB_BYTES    0x8000
#define RM_VRAM_FIRST  0x10000000UL     /* heap 4 starts above the CPU-visible 256 MB */
#define RM_RANGES      2048

struct rm_buf {                 /* mesa.library reads +52 (heap) */
    uint32  w0, w1;             /* +0  */
    APTR    cpu;                /* +8  CPU address (heaps 1, 2) */
    uint32  w3;                 /* +12 */
    uint32  gpu_hi, gpu_lo;     /* +16 GPU address (heaps 2, 4) */
    uint32  size;               /* +24 size asked for */
    uint32  w7;                 /* +28 */
    uint32  alloc;              /* +32 bytes taken */
    uint32  w9[4];              /* +36 */
    uint32  heap;               /* +52 */
    /* private */
    uint32  magic;
    APTR    mem;                /* main memory block (heaps 1, 2) */
    uint32  gart_first, gart_pages;
    uint32  vram_off;
    uint32  free_seq;           /* deferred free: after this fence */
    uint32  views;              /* outstanding LockView handles */
    struct rm_buf *next;
};

struct rm_view {                /* 8 words, as mesa.library checks them */
    uint32  cpu;                /* CPU view: address; GPU view: 0 */
    uint32  w1;
    uint32  gpu_hi, gpu_lo;     /* GPU view: address; CPU view: 0 */
    uint32  size;               /* = the size given to AllocBuffer */
    uint32  w5;
    APTR    buf;
    uint32  flags;              /* 3 or 12 */
};

struct rm_ib {                  /* mesa.library reads words 0, 1, 4, 5 */
    APTR    cpu;
    uint32  size;
    uint32  w2, w3;
    uint32  gpu_hi, gpu_lo;
    /* private */
    struct rm_buf *buf;
    uint32  seq;                /* submitted: free again once this fence is passed */
    BOOL    busy;               /* handed to the client */
    BOOL    submitted;
    struct rm_ib *next;
};

struct rm_track {               /* TrackBitMap: mesa.library reads +8/+12, +24, +28 */
    uint32  cpu, w1;
    uint32  gpu_hi, gpu_lo;
    uint32  w4, w5;
    APTR    bm;
    uint32  flags;
    uint32  w8;
};

struct rm_ctx {
    uint32  w[4];               /* +0 */
    APTR    fn[27];             /* +16 .. +120 */
    struct RChip *board;        /* +124 */
    uint32  api;                /* +128 = 1 */
    uint32  last_seq;           /* +132 */
    /* private */
    uint32  magic;
    struct rm_ib *ibs;
    char card_name[64]; /* shared allocation, lifetime of this context */
};

struct rm_res {
    struct Node node;           /* +0, name "RadeonHD_RM.resource" */
    APTR    fn[6];              /* +16 .. +36 */
    uint32  version;            /* +40 = 1 */
    struct MinList boards;      /* +44 */
    struct RChip *rc;           /* +56 */
    char resource_name[32];     /* actual Exec-owned resource name */
};

/* free ranges of a heap, sorted by start (0.56: one allocator for VRAM in
 * bytes and the GART in pages).  "base" is added before aligning, so the
 * alignment holds for the GPU address and not only for the offset. */
struct rm_pool {
    uint32  start[RM_RANGES], len[RM_RANGES];
    int     n;
    uint32  base;
    uint32  total;
};

/* one RM per system (one board) */
static struct {
    struct RChip *rc;
    struct rm_res *res;
    struct SignalSemaphore sem;     /* RM data */
    struct SignalSemaphore cp;      /* LockCP */
    struct GraphicsIFace *IGfx;
    struct rm_pool gtt;             /* heap 2: GART pages above RCHIP_GART_RM_FIRST */
    struct rm_pool vram;            /* heap 4: VRAM behind the CPU aperture, bytes */
    struct rm_buf *deferred;
    uint32  last_seq;
    const char *why;                /* why the last heap_alloc failed */
    uint32  fails_logged;
    uint32  client_ibs;             /* command buffers run (0.57, for the info block) */
} M;
static BOOL rm_usable(struct RChip *rc)
{
    return rc && !rc->resetting && rc->gart && (rc->rs.chip==CHIP_CAYMAN ? (rc->ni_rm_ready && radeon_cayman_render_ok(&rc->rs)) : rc->gfx2d);
}
static BOOL rm_seq_done(struct RadeonState *rs,uint32 seq)
{
    return rs->chip==CHIP_CAYMAN ? (rm_usable(M.rc) && radeon_cayman_seq_done(rs,seq)) : radeon_si_gfx_seq_done(rs,seq);
}
static BOOL rm_seq_wait(struct RadeonState *rs,uint32 seq)
{
    return rs->chip==CHIP_CAYMAN ? rm_seq_done(rs,seq) : radeon_si_gfx_seq_wait(rs,seq);
}
static BOOL rm_sync(struct RadeonState *rs)
{
    return rs->chip==CHIP_CAYMAN ? (rm_usable(M.rc) && radeon_cayman_raster_sync(rs)) : radeon_si_gfx_sync(rs);
}
static BOOL rm_submit(struct RChip *rc,uint64 addr,uint32 ndw,uint32 *seq)
{
    if (!rm_usable(rc)) return FALSE;
    if (rc->rs.chip!=CHIP_CAYMAN) return radeon_si_gfx_client_ib(&rc->rs,addr,ndw,seq);
    if (!rc->ni_rm_ready || !rc->gart) return FALSE;
    if (!rchip_accel_idle_checked_locked(rc) || rc->ring_busy || !rc->accel || !radeon_cayman_client_ib(&rc->rs,addr,ndw,seq)) {
        rc->ni_rm_ready=FALSE;
        DCHIP("cayman: RM submission failed; new submissions disabled, mapped buffers retained until reset");
        return FALSE;
    }
    return TRUE;
}


#define IEXEC (M.rc->IExec)

static void pool_init(struct rm_pool *p, uint32 start, uint32 len, uint32 base)
{
    p->n = len ? 1 : 0;
    p->start[0] = start;
    p->len[0] = len;
    p->base = base;
    p->total = len;
}

static BOOL pool_alloc(struct rm_pool *p, uint32 size, uint32 align, uint32 *off)
{
    for (int i = 0; i < p->n; i++) {
        uint32 s = ((p->base + p->start[i] + align - 1) & ~(align - 1)) - p->base;
        uint32 lost = s - p->start[i];
        if (p->len[i] < lost || p->len[i] - lost < size)
            continue;
        uint32 rest = p->len[i] - lost - size;
        if (lost && rest) {
            if (p->n >= RM_RANGES) return FALSE;
            for (int k = p->n; k > i + 1; k--) { p->start[k] = p->start[k - 1]; p->len[k] = p->len[k - 1]; }
            p->n++;
            p->start[i + 1] = s + size; p->len[i + 1] = rest;
            p->len[i] = lost;
        } else if (lost) {
            p->len[i] = lost;
        } else if (rest) {
            p->start[i] = s + size; p->len[i] = rest;
        } else {
            for (int k = i; k < p->n - 1; k++) { p->start[k] = p->start[k + 1]; p->len[k] = p->len[k + 1]; }
            p->n--;
        }
        *off = s;
        return TRUE;
    }
    return FALSE;
}

static void pool_release(struct rm_pool *p, uint32 off, uint32 size)
{
    int i = 0;
    while (i < p->n && p->start[i] < off) i++;
    BOOL left = i > 0 && p->start[i - 1] + p->len[i - 1] == off;
    BOOL right = i < p->n && off + size == p->start[i];
    if (left && right) {
        p->len[i - 1] += size + p->len[i];
        for (int k = i; k < p->n - 1; k++) { p->start[k] = p->start[k + 1]; p->len[k] = p->len[k + 1]; }
        p->n--;
    } else if (left) {
        p->len[i - 1] += size;
    } else if (right) {
        p->start[i] = off; p->len[i] += size;
    } else if (p->n < RM_RANGES) {
        for (int k = p->n; k > i; k--) { p->start[k] = p->start[k - 1]; p->len[k] = p->len[k - 1]; }
        p->start[i] = off; p->len[i] = size;
        p->n++;
    }                                   /* else: the range is lost (cannot happen in practice) */
}

static uint32 pool_free(const struct rm_pool *p, uint32 *largest)
{
    uint32 sum = 0, big = 0;
    for (int i = 0; i < p->n; i++) {
        sum += p->len[i];
        if (p->len[i] > big) big = p->len[i];
    }
    if (largest) *largest = big;
    return sum;
}

/* 0.57: RM counters into the info block (rchip_info.c); RM semaphore held */
void rchip_rm_info(void)
{
    if (!M.rc)
        return;
    uint32 gfree = pool_free(&M.gtt, NULL), vfree = pool_free(&M.vram, NULL);
    rchip_info_rm(M.rc->rm_ctx_open, M.rc->rm_bufs, M.rc->rm_fails,
                  (M.gtt.total - gfree) * 4, (M.vram.total - vfree) >> 10, M.client_ibs);
}

uint32 rchip_rm_vram_mb(void)
{
    return M.vram.total >> 20;
}

/* ---- heap 2: GART pages ------------------------------------------------ */
static int gart_alloc(uint32 n, uint32 align)
{
    uint32 first;
    uint32 ap = align >> 12;
    if (!pool_alloc(&M.gtt, n, ap ? ap : 1, &first))
        return -1;
    return (int)first;
}

static void gart_release(uint32 first, uint32 n)
{
    for (uint32 k = first; k < first + n; k++)
        radeon_si_gart_unmap(RCHIP_GART_RM_FIRST + k);
    radeon_si_gart_flush(&M.rc->rs);
    pool_release(&M.gtt, first, n);
}

/* ---- heap 4: VRAM above 256 MB ---------------------------------------- */
static BOOL vram_alloc(uint32 size, uint32 align, uint32 *off)
{
    return pool_alloc(&M.vram, size, align, off);
}

static void vram_release(uint32 off, uint32 size)
{
    pool_release(&M.vram, off, size);
}

/* ---- buffers ------------------------------------------------------------ */
static BOOL heap_alloc(struct rm_buf *b, uint32 heap, uint32 size, uint32 align)
{
    struct RChip *rc = M.rc;
    uint32 bytes = (size + 4095) & ~4095u;
    if (align < 4096) align = 4096;
    switch (heap) {
    case 1:
        b->mem = IEXEC->AllocVecTags(bytes, AVT_Type, MEMF_SHARED, AVT_Alignment, align, TAG_DONE);
        if (!b->mem) { M.why = "main memory: AllocVecTags failed"; return FALSE; }
        b->cpu = b->mem;
        b->gpu_hi = b->gpu_lo = 0;
        break;
    case 2: {
        if (!rc->gart) { M.why = "GTT: no GART"; return FALSE; }
        /* 0.56: any alignment (up to 0.55 more than 64 KB was refused):
         * it applies to the GPU address, the GART pages are aligned */
        uint32 n = bytes >> 12;
        int first = gart_alloc(n, align);
        if (first < 0) { M.why = "GTT: no free GART range of that size"; return FALSE; }
        b->mem = IEXEC->AllocVecTags(bytes, AVT_Type, MEMF_SHARED, AVT_Alignment, 4096,
                                     AVT_Lock, TRUE, AVT_ClearWithValue, 0, TAG_DONE);
        if (!b->mem) { gart_release(first, n); M.why = "GTT: no main memory to lock"; return FALSE; }
        uint32 ne = IEXEC->StartDMA(b->mem, bytes, 0);
        struct DMAEntry *e = ne && ne<=n ? (struct DMAEntry *)IEXEC->AllocVecTags(ne * sizeof(*e),
                                    AVT_Type, MEMF_SHARED, TAG_DONE) : NULL;
        if (!e) {
            if (ne) IEXEC->EndDMA(b->mem, bytes, 0);
            IEXEC->FreeVec(b->mem); b->mem = NULL;
            gart_release(first, n);
            M.why = "GTT: StartDMA / DMA list failed";
            return FALSE;
        }
        IEXEC->GetDMAList(b->mem, bytes, 0, e);
        uint32 covered=0,page=0;
        BOOL ok=TRUE;
        for(uint32 i=0;i<ne;i++) {
            uint32 p=(uint32)e[i].PhysicalAddress,l=e[i].BlockLength;
            if(!l || ((p|l)&4095u) || l>bytes-covered || l-1>0xffffffffu-p) { ok=FALSE; break; }
            covered+=l;
        }
        if(!ok || covered!=bytes) {
            IEXEC->FreeVec(e);
            gart_release(first,n);
            IEXEC->EndDMA(b->mem,bytes,0);
            IEXEC->FreeVec(b->mem); b->mem=NULL;
            M.why="GTT: invalid DMA page coverage";
            return FALSE;
        }
        for(uint32 i=0;i<ne;i++) {
            uint32 p=(uint32)e[i].PhysicalAddress,l=e[i].BlockLength;
            for(uint32 o=0;o<l;o+=4096,page++)
                radeon_si_gart_map(RCHIP_GART_RM_FIRST+first+page,(uint64)p+o);
        }
        IEXEC->FreeVec(e);
        radeon_si_gart_flush(&rc->rs);
        b->gart_first = (uint32)first;
        b->gart_pages = n;
        b->cpu = b->mem;
        uint64 g = rc->gart_start + (uint64)(RCHIP_GART_RM_FIRST + first) * 4096;
        b->gpu_hi = (uint32)(g >> 32);
        b->gpu_lo = (uint32)g;
        break;
    }
    case 4: {
        uint32 off;
        if (!vram_alloc(bytes, align, &off)) { M.why = "VRAM: no free range of that size"; return FALSE; }
        b->vram_off = off;
        b->cpu = NULL;
        uint64 g = rc->fb_gpu + off;
        b->gpu_hi = (uint32)(g >> 32);
        b->gpu_lo = (uint32)g;
        break;
    }
    default:
        M.why = "unknown heap";
        return FALSE;
    }
    b->heap = heap;
    b->alloc = bytes;
    return TRUE;
}

static void heap_free(struct rm_buf *b)
{
    switch (b->heap) {
    case 1:
        if (b->mem) IEXEC->FreeVec(b->mem);
        break;
    case 2:
        gart_release(b->gart_first, b->gart_pages);
        IEXEC->EndDMA(b->mem, b->alloc, 0);
        IEXEC->FreeVec(b->mem);
        break;
    case 4:
        vram_release(b->vram_off, b->alloc);
        break;
    }
    b->magic = 0;
    IEXEC->FreeVec(b);
    M.rc->rm_bufs--;
}

/* free what the GPU is done with (RM semaphore held) */
static void reap(void)
{
    if(M.rc && M.rc->rs.chip==CHIP_CAYMAN && !rm_usable(M.rc)) return;
    struct rm_buf **pp = &M.deferred;
    while (*pp) {
        struct rm_buf *b = *pp;
        if (!b->views && rm_seq_done(&M.rc->rs, b->free_seq)) {
            *pp = b->next;
            heap_free(b);
        } else
            pp = &b->next;
    }
}

/* 0.60h test switch (ENV:radeon.chip/rm_vram = off): heap 4 is not used,
 * those buffers go to the GTT (heap 2) -- RadeonHD.chip gives mesa.library
 * every buffer CPU-visible in main memory (radeon_probe stage 0 under it) */
static volatile BOOL g_rm_vram = TRUE;

void rchip_rm_forget(void)
{
    __builtin_memset(&M, 0, sizeof(M));
    g_rm_vram = TRUE;
}

void rchip_rm_set_vram(BOOL on)
{
    g_rm_vram = on;
}

static struct rm_buf *buf_new(uint32 size, uint32 log2_align, uint32 flags)
{
    /* RadeonHD.chip 3.7 (0x0109EBE8): preference lists by the flags */
    static const uint8 l128[] = { 4, 3, 0 }, lgpu[] = { 4, 3, 2, 0 }, lcpu[] = { 2, 3, 1, 0 },
                       lno16[] = { 2, 3, 0 }, lboth[] = { 3, 2, 0 };
    const uint8 *l = (flags & 128) ? l128 : !(flags & 3) ? lgpu : !(flags & 12) ? lcpu
                   : !(flags & 16) ? lno16 : lboth;
    uint32 align = log2_align < 31 ? 1u << log2_align : 0;
    if (!size || !align || size > 0x40000000)
        return NULL;
    struct rm_buf *b = (struct rm_buf *)IEXEC->AllocVecTags(sizeof(*b), AVT_Type, MEMF_SHARED,
                                                           AVT_ClearWithValue, 0, TAG_DONE);
    if (!b) return NULL;
    b->magic = RM_MAGIC_BUF;
    b->size = size;
    for (; *l; l++)
        if (*l != 3 && heap_alloc(b, (*l == 4 && !g_rm_vram) ? 2 : *l, size, align)) {
            M.rc->rm_bufs++;
            return b;
        }
    IEXEC->FreeVec(b);
    return NULL;
}

/* ---- context methods ---------------------------------------------------- */
#define CTX_OK(c) ((c) && ((struct rm_ctx *)(c))->magic == RM_MAGIC_CTX)

static ULONG ctx_api(struct rm_ctx *c)               { return CTX_OK(c) ? c->api : 0; }

static ULONG ctx_chipset(struct rm_ctx *c)
{
    if (!CTX_OK(c)) return 0;
    switch (M.rc->rs.chip) {                         /* RadeonHD.chip 3.7 numbering */
    case CHIP_CAYMAN:   return 61;
    case CHIP_TAHITI:   return 63;
    case CHIP_PITCAIRN: return 64;
    case CHIP_VERDE:    return 65;
    case CHIP_OLAND:    return 66;
    case CHIP_HAINAN:   return 67;
    default:            return 0;
    }
}

static CONST_STRPTR ctx_cardname(struct rm_ctx *c)
{
    return CTX_OK(c) ? (CONST_STRPTR)c->card_name : NULL;
}

static struct rm_ib *ctx_getib(struct rm_ctx *c, uint32 bytes)
{
    if (!CTX_OK(c) || (M.rc->rs.chip==CHIP_CAYMAN && !M.rc->ni_rm_ready) || !bytes || bytes > 0x100000) return NULL;
    IEXEC->ObtainSemaphore(&M.sem);
    reap();
    struct rm_ib *ib;
    for (ib = c->ibs; ib; ib = ib->next)        /* a free one of that size */
        if (!ib->busy && ib->size == bytes &&
            (!ib->submitted || rm_seq_done(&M.rc->rs, ib->seq)))
            break;
    if (!ib) {
        ib = (struct rm_ib *)IEXEC->AllocVecTags(sizeof(*ib), AVT_Type, MEMF_SHARED,
                                                AVT_ClearWithValue, 0, TAG_DONE);
        if (ib) {
            ib->buf = buf_new(bytes, 12, 2 | 4);  /* GTT: CPU writes, GPU reads */
            if (!ib->buf || ib->buf->heap != 2) {
                if (ib->buf) heap_free(ib->buf);
                IEXEC->FreeVec(ib);
                ib = NULL;
            } else {
                ib->cpu = ib->buf->cpu;
                ib->size = bytes;
                ib->gpu_hi = ib->buf->gpu_hi;
                ib->gpu_lo = ib->buf->gpu_lo;
                ib->next = c->ibs;
                c->ibs = ib;
                M.rc->rm_ibs++;
            }
        }
    }
    if (ib) {
        ib->busy = TRUE;
        ib->submitted = FALSE;
    } else
        M.rc->rm_fails++;
    IEXEC->ReleaseSemaphore(&M.sem);
    return ib;
}

static uint64 ctx_ibaddr(struct rm_ctx *c, struct rm_ib *ib)
{
    if (!CTX_OK(c) || !ib) return 0;
    return ((uint64)ib->gpu_hi << 32) | ib->gpu_lo;
}

static ULONG ctx_submit(struct rm_ctx *c, struct rm_ib *ib, uint32 ndw)
{
    struct RChip *rc = M.rc;
    if (!CTX_OK(c) || !ib || !ndw) return 0;
    if(rc->accel_mutex) IEXEC->MutexObtain(rc->accel_mutex);
    IEXEC->ObtainSemaphore(&M.sem);
    struct rm_ib *owned=NULL;
    for(struct rm_ib *q=c->ibs;q;q=q->next) if(q==ib) { owned=q; break; }
    if(!CTX_OK(c) || !owned || !ib->busy || ndw>ib->size/4 || (rc->rs.chip==CHIP_CAYMAN && !rc->ni_rm_ready)) {
        IEXEC->ReleaseSemaphore(&M.sem);
        if(rc->accel_mutex) IEXEC->MutexRelease(rc->accel_mutex);
        return 0;
    }
    volatile uint32 *p = (volatile uint32 *)ib->cpu;
    while ((ndw & 15) && (ndw + 1) * 4 <= ib->size)  /* type-2 NOPs to 16 dwords */
        p[ndw++] = 0x80000000;
    IEXEC->CacheClearE(ib->cpu, ndw * 4, CACRF_ClearD);
    uint32 seq = 0;
    BOOL ok;
    /* Keep the buffer list locked until the sequence is published.
     * FreeBuffer/reap must not see the previous sequence in this window. */
    ok = rm_submit(rc, ((uint64)ib->gpu_hi << 32) | ib->gpu_lo, ndw, &seq);
    ib->busy = FALSE;
    ib->submitted = ok;
    ib->seq = seq;
    if (ok) {
        c->last_seq = seq;
        M.last_seq = seq;
        M.client_ibs++;
    } else
        rc->rm_fails++;
    rchip_rm_info();
    IEXEC->ReleaseSemaphore(&M.sem);
    if(rc->accel_mutex) IEXEC->MutexRelease(rc->accel_mutex);
    return ok ? seq : 0;
}

static void ctx_freeib(struct rm_ctx *c, struct rm_ib *ib, ULONG x)
{
    (void)x;
    if (!CTX_OK(c) || !ib) return;
    IEXEC->ObtainSemaphore(&M.sem);
    for(struct rm_ib *q=c->ibs;q;q=q->next) if(q==ib) { q->busy=FALSE; break; }
    IEXEC->ReleaseSemaphore(&M.sem);
}

static ULONG ctx_isdone(struct rm_ctx *c, uint32 seq)
{
    return CTX_OK(c) && rm_seq_done(&M.rc->rs, seq);
}

static ULONG ctx_waitdone(struct rm_ctx *c, uint32 seq, ULONG x)
{
    (void)x;
    if (!CTX_OK(c)) return 0;
    if (rm_seq_done(&M.rc->rs, seq)) return 1;
    struct RChip *rc = M.rc;
    BOOL ok;
    if (rc->accel_mutex) IEXEC->MutexObtain(rc->accel_mutex);
    ok = rm_seq_wait(&rc->rs, seq);
    if (rc->accel_mutex) IEXEC->MutexRelease(rc->accel_mutex);
    return ok ? 1 : 0;
}

static ULONG ctx_isidle(struct rm_ctx *c)
{
    return CTX_OK(c) && (M.rc->rs.chip==CHIP_CAYMAN?
        (rm_usable(M.rc) && radeon_cayman_cp_idle(&M.rc->rs)):
        rm_seq_done(&M.rc->rs, M.last_seq));
}

static ULONG ctx_waitidle(struct rm_ctx *c, ULONG x)
{
    (void)x;
    if (!CTX_OK(c)) return 0;
    struct RChip *rc = M.rc;
    BOOL ok;
    if (rc->accel_mutex) IEXEC->MutexObtain(rc->accel_mutex);
    ok = rm_sync(&rc->rs);
    if (rc->accel_mutex) IEXEC->MutexRelease(rc->accel_mutex);
    return ok ? 1 : 0;
}

static ULONG ctx_lockcp(struct rm_ctx *c, ULONG x)
{
    (void)x;
    if (!CTX_OK(c)) return 0;
    IEXEC->ObtainSemaphore(&M.cp);
    return 1;
}

static void ctx_unlockcp(struct rm_ctx *c)
{
    if (CTX_OK(c)) IEXEC->ReleaseSemaphore(&M.cp);
}

/* 0.56: a refused AllocBuffer goes to the log (the first 16, then every
 * 256th): what was asked for and what is left */
static void log_alloc_fail(uint32 size, uint32 log2_align, uint32 flags)
{
    uint32 n = ++M.fails_logged;
    if (n > 16 && (n & 255))
        return;
    uint32 gbig, vbig;
    uint32 gfree = pool_free(&M.gtt, &gbig), vfree = pool_free(&M.vram, &vbig);
    DCHIP("rm: AllocBuffer %lu bytes, align 2^%lu, flags 0x%lx refused (#%lu): %s; "
          "GTT %lu of %lu MB free (largest %lu KB), VRAM %lu of %lu MB free (largest %lu KB), "
          "%lu buffers, main memory free %lu MB",
          (unsigned long)size, (unsigned long)log2_align, (unsigned long)flags, (unsigned long)n,
          M.why ? M.why : "bad arguments",
          (unsigned long)(gfree >> 8), (unsigned long)(M.gtt.total >> 8), (unsigned long)(gbig * 4),
          (unsigned long)(vfree >> 20), (unsigned long)(M.vram.total >> 20), (unsigned long)(vbig >> 10),
          (unsigned long)M.rc->rm_bufs,
          (unsigned long)(IEXEC->AvailMem(MEMF_SHARED) >> 20));
}

/* 0.60g: each new pair (flags, heap the buffer got) goes to the log once */
static void log_alloc_kind(uint32 size, uint32 flags, uint32 heap)
{
    static uint32 seen[64];
    static uint32 n_seen;
    uint32 key = (flags << 4) | (heap & 15);
    for (uint32 k = 0; k < n_seen; k++)
        if (seen[k] == key)
            return;
    if (n_seen >= 64)
        return;
    seen[n_seen++] = key;
    DCHIP("rm: AllocBuffer flags 0x%lx (first one %lu bytes) -> heap %lu (%s)", (unsigned long)flags,
          (unsigned long)size, (unsigned long)heap,
          heap == 1 ? "main memory, CPU only" : heap == 2 ? "GTT, CPU and GPU"
          : heap == 4 ? "card memory behind the CPU aperture, GPU only" : "?");
}

static struct rm_buf *ctx_alloc(struct rm_ctx *c, uint32 size, uint32 log2_align, uint32 flags)
{
    if (!CTX_OK(c) || (M.rc->rs.chip==CHIP_CAYMAN && !M.rc->ni_rm_ready)) return NULL;
    IEXEC->ObtainSemaphore(&M.sem);
    reap();
    M.why = NULL;
    struct rm_buf *b = buf_new(size, log2_align, flags);
    if (!b && M.deferred) {
        /* 0.56: buffers freed while the GPU still used them hold memory:
         * wait for the GPU, give them back, try once more */
        uint32 seq = M.last_seq;
        struct RChip *rc = M.rc;
        IEXEC->ReleaseSemaphore(&M.sem);
        if (rc->accel_mutex) IEXEC->MutexObtain(rc->accel_mutex);
        rm_seq_wait(&rc->rs, seq);
        if (rc->accel_mutex) IEXEC->MutexRelease(rc->accel_mutex);
        IEXEC->ObtainSemaphore(&M.sem);
        reap();
        M.why = NULL;
        b = buf_new(size, log2_align, flags);
    }
    if (!b) {
        M.rc->rm_fails++;
        log_alloc_fail(size, log2_align, flags);
    } else
        log_alloc_kind(size, flags, b->heap);
    rchip_rm_info();
    IEXEC->ReleaseSemaphore(&M.sem);
    return b;
}

static void ctx_free(struct rm_ctx *c, struct rm_buf *b)
{
    if (!CTX_OK(c) || !b) return;
    IEXEC->ObtainSemaphore(&M.sem);
    if(b->magic!=RM_MAGIC_BUF) { IEXEC->ReleaseSemaphore(&M.sem); return; }
    b->magic=RM_MAGIC_DEFER;
    b->free_seq = M.last_seq;           /* the GPU may still use it */
    b->next = M.deferred;
    M.deferred = b;
    reap();
    rchip_rm_info();
    IEXEC->ReleaseSemaphore(&M.sem);
}

static struct rm_view *ctx_lockview(struct rm_ctx *c, struct rm_buf *b, uint32 flags)
{
    if (!CTX_OK(c) || !b) return NULL;
    IEXEC->ObtainSemaphore(&M.sem);
    if(b->magic!=RM_MAGIC_BUF) { IEXEC->ReleaseSemaphore(&M.sem); return NULL; }
    BOOL cpu = (flags & 3) != 0, gpu = (flags & 12) != 0;
    const char *why = cpu == gpu ? "flags ask for neither or both views"
                    : (cpu && !b->cpu) ? "CPU view of a buffer the CPU cannot reach"
                    : (gpu && !b->gpu_hi && !b->gpu_lo) ? "GPU view of a buffer without GPU address"
                    : NULL;
    if (why) {
        /* 0.60g: each refused combination once, then every 256th */
        static uint32 seen[16], n_seen, n_refused;
        uint32 key = (flags << 8) | (b->heap & 255);
        BOOL first = TRUE;
        n_refused++;
        for (uint32 k = 0; k < n_seen; k++)
            if (seen[k] == key) first = FALSE;
        if (first && n_seen < 16)
            seen[n_seen++] = key;
        if (first || !(n_refused & 255))
            DCHIP("rm: LockView flags %lu refused for a buffer in heap %lu (%lu bytes): %s "
                  "(%lu refused so far)", (unsigned long)flags, (unsigned long)b->heap,
                  (unsigned long)b->size, why, (unsigned long)n_refused);
        IEXEC->ReleaseSemaphore(&M.sem);
        return NULL;
    }
    struct rm_view *v = (struct rm_view *)IEXEC->AllocVecTags(sizeof(*v), AVT_Type, MEMF_SHARED,
                                                            AVT_ClearWithValue, 0, TAG_DONE);
    if (!v) { IEXEC->ReleaseSemaphore(&M.sem); return NULL; }
    b->views++;
    if (cpu) {
        v->cpu = (uint32)b->cpu;
        if (b->heap == 2)               /* the GPU may have written it (queries, readback) */
            IEXEC->CacheClearE(b->cpu, b->alloc, CACRF_InvalidateD);
    }
    else {
        v->gpu_hi = b->gpu_hi;
        v->gpu_lo = b->gpu_lo;
    }
    v->size = b->size;
    v->buf = b;
    v->flags = flags;
    IEXEC->ReleaseSemaphore(&M.sem);
    return v;
}

static void ctx_unlockview(struct rm_ctx *c, struct rm_view *v, ULONG x)
{
    (void)x;
    if (!CTX_OK(c) || !v) return;
    IEXEC->ObtainSemaphore(&M.sem);
    struct rm_buf *b=(struct rm_buf *)v->buf;
    if(b && (b->magic==RM_MAGIC_BUF || b->magic==RM_MAGIC_DEFER)) {
        if(v->cpu && b->heap==2) IEXEC->CacheClearE(b->cpu,b->alloc,CACRF_ClearD);
        if(b->views) b->views--;
    }
    IEXEC->FreeVec(v);
    reap();
    IEXEC->ReleaseSemaphore(&M.sem);
}

/* a Picasso96 bitmap in card memory as a GPU buffer (render target) */
static struct rm_track *ctx_track(struct rm_ctx *c, struct BitMap *bm, uint32 flags)
{
    struct RChip *rc = M.rc;
    APTR base = NULL;
    if (!CTX_OK(c) || !bm || !M.IGfx) return NULL;
    APTR lk = M.IGfx->LockBitMapTags(bm, LBM_BaseAddress, &base, TAG_DONE);
    if (!lk) return NULL;
    M.IGfx->UnlockBitMap(lk);
    uint32 a = (uint32)base, v = (uint32)rc->vram_cpu;
    if (a < v || a - v >= rc->mem_size || ((a - v) & 0xFF))
        return NULL;                    /* not in card memory (or not 256-byte aligned) */
    struct rm_track *t = (struct rm_track *)IEXEC->AllocVecTags(sizeof(*t), AVT_Type, MEMF_SHARED,
                                                              AVT_ClearWithValue, 0, TAG_DONE);
    if (!t) return NULL;
    uint64 g = rc->fb_gpu + (a - v);
    t->cpu = a;
    t->gpu_hi = (uint32)(g >> 32);
    t->gpu_lo = (uint32)g;
    t->bm = bm;
    t->flags = flags;
    return t;
}

static void ctx_untrack(struct rm_ctx *c, struct rm_track *t, ULONG x)
{
    (void)x;
    if (CTX_OK(c) && t) IEXEC->FreeVec(t);
}

/* 0.60g: the methods radeon.chip does not implement report their calls
 * (the first 8 of each, then every 256th) with the first eight arguments
 * (r3..r10); they return what they returned before (0, the copies -1) */
static uint32 g_stub_calls[8];

static void stub_log(uint32 k, const char *what, LONG ret, ULONG a0, ULONG a1, ULONG a2, ULONG a3,
                     ULONG a4, ULONG a5, ULONG a6, ULONG a7)
{
    uint32 n = ++g_stub_calls[k];
    if (n > 8 && (n & 255))
        return;
    DCHIP("rm: %s called (#%lu): 0x%08lx 0x%08lx 0x%08lx 0x%08lx 0x%08lx 0x%08lx 0x%08lx 0x%08lx "
          "-- not implemented, returns %ld", what, (unsigned long)n, a0, a1, a2, a3, a4, a5, a6, a7,
          (long)ret);
}

#define RM_STUB(fn, k, what, ret)                                                         \
    static LONG fn(ULONG a0, ULONG a1, ULONG a2, ULONG a3, ULONG a4, ULONG a5, ULONG a6,  \
                   ULONG a7)                                                              \
    {                                                                                     \
        stub_log(k, what, ret, a0, a1, a2, a3, a4, a5, a6, a7);                           \
        return ret;                                                                       \
    }
RM_STUB(ctx_stub24,  0, "+24 SubmitBufferDirect", 0)
RM_STUB(ctx_stub84,  1, "+84", 0)
RM_STUB(ctx_stub88,  2, "+88", 0)
RM_STUB(ctx_stub100, 3, "+100", 0)
RM_STUB(ctx_copy_to, 4, "+104 copy to VRAM", -1)
RM_STUB(ctx_copy_from, 5, "+108 copy from VRAM", -1)
RM_STUB(ctx_stub112, 6, "+112", 0)
RM_STUB(ctx_stub116, 7, "+116", 0)

/* ---- resource methods --------------------------------------------------- */
static ULONG res_version(struct rm_res *r) { return r ? r->version : 0; }

static struct rm_ctx *res_open(struct rm_res *r, APTR bm_or_name, ULONG flags)
{
    (void)bm_or_name; (void)flags;
    if (!r || !rm_usable(M.rc)) return NULL;
    struct rm_ctx *c = (struct rm_ctx *)IEXEC->AllocVecTags(sizeof(*c), AVT_Type, MEMF_SHARED,
                                                          AVT_ClearWithValue, 0, TAG_DONE);
    if (!c) return NULL;
    APTR *f = c->fn;                   /* index = (offset - 16) / 4 */
    f[0]  = (APTR)ctx_api;             /* +16 */
    f[1]  = (APTR)ctx_chipset;         /* +20 */
    f[2]  = (APTR)ctx_stub24;            /* +24 SubmitBufferDirect */
    f[3]  = (APTR)ctx_getib;           /* +28 */
    f[4]  = (APTR)ctx_ibaddr;          /* +32 */
    f[5]  = (APTR)ctx_submit;          /* +36 */
    f[6]  = (APTR)ctx_freeib;          /* +40 */
    f[7]  = (APTR)ctx_isidle;          /* +44 */
    f[8]  = (APTR)ctx_waitidle;        /* +48 */
    f[9]  = (APTR)ctx_isdone;          /* +52 */
    f[10] = (APTR)ctx_waitdone;        /* +56 */
    f[11] = (APTR)ctx_lockcp;          /* +60 */
    f[12] = (APTR)ctx_unlockcp;        /* +64 */
    f[13] = (APTR)ctx_alloc;           /* +68 */
    f[14] = (APTR)ctx_free;            /* +72 */
    f[15] = (APTR)ctx_lockview;        /* +76 */
    f[16] = (APTR)ctx_unlockview;      /* +80 */
    f[17] = (APTR)ctx_stub84;            /* +84 */
    f[18] = (APTR)ctx_stub88;            /* +88 */
    f[19] = (APTR)ctx_track;           /* +92 */
    f[20] = (APTR)ctx_untrack;         /* +96 */
    f[21] = (APTR)ctx_stub100;            /* +100 */
    f[22] = (APTR)ctx_copy_to;           /* +104 copy to VRAM */
    f[23] = (APTR)ctx_copy_from;           /* +108 copy from VRAM */
    f[24] = (APTR)ctx_stub112;            /* +112 */
    f[25] = (APTR)ctx_stub116;            /* +116 */
    f[26] = (APTR)ctx_cardname;        /* +120 */
    c->board = M.rc;
    c->api = 1;
    c->magic = RM_MAGIC_CTX;
    {
        const char *name = M.rc->rs.chip==CHIP_CAYMAN ? "AMD Radeon CAYMAN (" RCHIP_LIB_NAME ")" : "Radeon (" RCHIP_LIB_NAME ")";
        unsigned i=0;
        while(name[i] && i+1<sizeof(c->card_name)) { c->card_name[i]=name[i]; i++; }
        c->card_name[i]=0;
    }
    if (M.rc->rs.chip==CHIP_CAYMAN)
        DCHIP("rm: CAYMAN VLIW4 context (chipset 61); client must implement Gallium r600, not RadeonSI/GCN");
    IEXEC->ObtainSemaphore(&M.sem);
    M.rc->rm_ctx_open++;
    rchip_rm_info();
    IEXEC->ReleaseSemaphore(&M.sem);
    DCHIP("rm: context opened (%lu open)", (unsigned long)M.rc->rm_ctx_open);
    return c;
}

static void res_close(struct rm_res *r, struct rm_ctx *c)
{
    (void)r;
    if (!CTX_OK(c)) return;
    if (M.rc->rs.chip==CHIP_CAYMAN && !rm_usable(M.rc)) return;
    struct RChip *rc = M.rc;
    if(rc->accel_mutex) IEXEC->MutexObtain(rc->accel_mutex);
    IEXEC->ObtainSemaphore(&M.sem);
    if(!CTX_OK(c) || (c->last_seq && !rm_seq_wait(&rc->rs,c->last_seq)) ||
       (rc->rs.chip==CHIP_CAYMAN && !rchip_accel_idle_checked_locked(rc))) {
        IEXEC->ReleaseSemaphore(&M.sem);
        if(rc->accel_mutex) IEXEC->MutexRelease(rc->accel_mutex);
        DCHIP("rm: context retained: last GPU sequence not confirmed");
        return;
    }
    while (c->ibs) {
        struct rm_ib *ib = c->ibs;
        c->ibs = ib->next;
        heap_free(ib->buf);
        IEXEC->FreeVec(ib);
        rc->rm_ibs--;
    }
    reap();
    c->magic = 0;
    IEXEC->FreeVec(c);
    rc->rm_ctx_open--;
    uint32 gfree = pool_free(&M.gtt, NULL), vfree = pool_free(&M.vram, NULL);
    rchip_rm_info();
    IEXEC->ReleaseSemaphore(&M.sem);
    if(rc->accel_mutex) IEXEC->MutexRelease(rc->accel_mutex);
    DCHIP("rm: context closed (%lu open, %lu buffers left, GTT %lu MB / VRAM %lu MB in use, "
          "%lu buffer requests refused so far)", (unsigned long)rc->rm_ctx_open,
          (unsigned long)rc->rm_bufs, (unsigned long)((M.gtt.total - gfree) >> 8),
          (unsigned long)((M.vram.total - vfree) >> 20), (unsigned long)rc->rm_fails);
}

static APTR res_none(void) { return NULL; }

/* ---- the card's AtomBIOS as named memory (0.55) ------------------------
 * mesa.library reads the VBIOS itself, not through the resource: it takes
 * Exec named memory "AtomBIOS:<bus>.<dev>,<fn>" in the name space
 * "resident" (AttemptNamedMemory/UnlockNamedMemory) and checks it against
 * the card (ULONG length, then the ROM image: 55 AA, PCIR vendor/device/
 * class, image length, ATOM header, subsystem ids).  Missing, it stops with
 * status 29 "named-memory-unavailable" (radeon_gpu_info: "device-facts
 * status=NAMED_MEMORY_UNAVAILABLE").  RadeonHD.chip 3.7 creates exactly
 * this block (decompiled 0x0102D898: PCIDevice->GetAddress, "AtomBIOS:%ld.
 * %ld,%ld", FindNamedMemory, else AllocNamedMemoryTags(length + 4,
 * "resident", name, ANMT_CheckSum, TRUE), length, image, UpdateNamedMemory). */
static char *put_u(char *d, uint32 v)
{
    char t[12];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *d++ = t[--n];
    return d;
}

static void rm_publish_atombios(struct RChip *rc)
{
    struct ExecIFace *IExec = rc->IExec;
    struct RadeonState *rs = &rc->rs;
    const uint8 *rom = rs->rom;
    UBYTE bus = 0, dev = 0, fn = 0;
    char name[40], *d = name;

    if (!rom || !rs->pci || rs->rom_size < 512 || rom[0] != 0x55 || rom[1] != 0xAA) {
        DCHIP("rm: no VBIOS image to publish for mesa.library");
        return;
    }
    uint32 len = (uint32)rom[2] * 512;
    if (!len || len > rs->rom_size) {
        DCHIP("rm: VBIOS image length %lu does not fit the %lu bytes read -- not published",
              (unsigned long)len, (unsigned long)rs->rom_size);
        return;
    }
    rs->pci->GetAddress(&bus, &dev, &fn);
    const char *pre = "AtomBIOS:";
    while (*pre) *d++ = *pre++;
    d = put_u(d, bus); *d++ = '.';
    d = put_u(d, dev); *d++ = ',';
    d = put_u(d, fn);  *d = 0;

    const uint32 *old = (const uint32 *)IExec->FindNamedMemory("resident", name);
    if (old) {
        BOOL same = old[0] == len;
        for (uint32 i = 0; same && i < len; i++)
            same = ((const uint8 *)(old + 1))[i] == rom[i];
        if (same) {
            DCHIP("rm: named memory resident/%s holds this VBIOS already (%lu bytes)", name,
                  (unsigned long)len);
            return;
        }
        if (!IExec->FreeNamedMemory("resident", name)) {
            DCHIP("rm: named memory resident/%s exists with other contents and is in use -- left as it is",
                  name);
            return;
        }
    }
    uint32 *m = (uint32 *)IExec->AllocNamedMemoryTags(len + 4, "resident", name,
                                                       ANMT_CheckSum, TRUE, TAG_DONE);
    if (!m) {
        DCHIP("rm: named memory resident/%s could not be allocated", name);
        return;
    }
    m[0] = len;
    for (uint32 i = 0; i < len; i++)
        ((uint8 *)(m + 1))[i] = rom[i];
    IExec->UpdateNamedMemory("resident", name);
    DCHIP("rm: VBIOS published for mesa.library as named memory resident/%s (%lu bytes)", name,
          (unsigned long)len);
}

/* ---- setup -------------------------------------------------------------- */
void rchip_rm_init(struct RChip *rc)
{
    struct ExecIFace *IExec = rc->IExec;
    rc->rm = NULL;
    rm_publish_atombios(rc);
    if (!rm_usable(rc)) {
        DCHIP("rm: no RadeonHD_RM.resource (needs the 3D engine and the GART)");
        return;
    }
    IExec->Forbid();
    APTR old = IExec->OpenResource("RadeonHD_RM.resource");
    IExec->Permit();
    if (old) {
        DCHIP("rm: RadeonHD_RM.resource exists already -- not added");
        return;
    }
    M.rc = rc;
    IExec->InitSemaphore(&M.sem);
    IExec->InitSemaphore(&M.cp);
    struct Library *gb = IExec->OpenLibrary("graphics.library", 54);
    M.IGfx = gb ? (struct GraphicsIFace *)IExec->GetInterface(gb, "main", 1, NULL) : NULL;
    pool_init(&M.vram, 0, 0, 0);
    {   /* heap 4: card memory behind the CPU aperture (Picasso96 and the
         * reserved block live inside the aperture) */
        uint64 first = rc->rs.vram_aperture > RM_VRAM_FIRST ? rc->rs.vram_aperture : RM_VRAM_FIRST;
        first = (first + 0xFFFF) & ~(uint64)0xFFFF;
        if ((uint64)rc->rs.vram_size > first + 0x100000 && rc->rs.vram_size <= 0xFFFFFFFFull)
            pool_init(&M.vram, (uint32)first, (uint32)(rc->rs.vram_size - first), (uint32)rc->fb_gpu);
    }
    /* heap 2: GART pages, aligned by their GPU address */
    pool_init(&M.gtt, 0, RCHIP_GART_PAGES - RCHIP_GART_RM_FIRST,
              (uint32)(rc->gart_start >> 12) + RCHIP_GART_RM_FIRST);
    struct rm_res *r = (struct rm_res *)IExec->AllocVecTags(sizeof(*r), AVT_Type, MEMF_SHARED,
                                                          AVT_ClearWithValue, 0, TAG_DONE);
    if (!r) return;
    r->node.ln_Type = NT_RESOURCE;
    {
        const char *name="RadeonHD_RM.resource";
        unsigned i=0;
        while(name[i]) { r->resource_name[i]=name[i]; i++; }
        r->resource_name[i]=0;
        r->node.ln_Name=(STRPTR)r->resource_name;
    }
    r->fn[0] = (APTR)res_version;       /* +16 */
    r->fn[1] = (APTR)res_open;          /* +20 open by board name */
    r->fn[2] = (APTR)res_open;          /* +24 open on a bitmap */
    r->fn[3] = (APTR)res_close;         /* +28 */
    r->fn[4] = (APTR)res_none;          /* +32 */
    r->fn[5] = (APTR)res_none;          /* +36 */
    r->version = 1;
    r->boards.mlh_Head = (struct MinNode *)&r->boards.mlh_Tail;
    r->boards.mlh_Tail = NULL;
    r->boards.mlh_TailPred = (struct MinNode *)&r->boards.mlh_Head;
    r->rc = rc;
    M.res = r;
    IExec->AddResource(r);
    rc->rm = r;
    DCHIP("rm: RadeonHD_RM.resource added (API v1 for mesa.library): GTT heap %lu MB, "
          "VRAM heap %lu MB behind the CPU aperture, chipset %lu",
          (unsigned long)(M.gtt.total >> 8),
          (unsigned long)(M.vram.total >> 20),
          (unsigned long)ctx_chipset(&(struct rm_ctx){ .magic = RM_MAGIC_CTX }));
}

/* layout checks (mesa.library reads these offsets) */
typedef char rm_chk_res[(__builtin_offsetof(struct rm_res, fn) == 16 &&
                         __builtin_offsetof(struct rm_res, version) == 40) ? 1 : -1];
typedef char rm_chk_ctx[(__builtin_offsetof(struct rm_ctx, fn) == 16 &&
                         __builtin_offsetof(struct rm_ctx, board) == 124 &&
                         __builtin_offsetof(struct rm_ctx, api) == 128) ? 1 : -1];
typedef char rm_chk_buf[(__builtin_offsetof(struct rm_buf, heap) == 52) ? 1 : -1];
typedef char rm_chk_view[(sizeof(struct rm_view) == 32) ? 1 : -1];
typedef char rm_chk_ib[(__builtin_offsetof(struct rm_ib, gpu_hi) == 16) ? 1 : -1];
typedef char rm_chk_trk[(__builtin_offsetof(struct rm_track, gpu_hi) == 8 &&
                         __builtin_offsetof(struct rm_track, bm) == 24 &&
                         __builtin_offsetof(struct rm_track, flags) == 28) ? 1 : -1];
