/* SPDX-License-Identifier: MIT */
/*
 * rchip_gart.c -- GART for radeon.chip (0.46): the GPU reaches main
 * memory.  Hardware side: src/radeon/radeon_si_gart.c (Linux amdgpu
 * gmc_v6_0 sequence).
 *
 * Layout: page table (0.56: 1 GB = 262144 pages, 2 MB; up to 0.55 64 MB)
 * and a dummy page in the reserved VRAM block.  GART page 0 = the fence page, page 1 = a test
 * page (both one locked, contiguous 8 KB block of main memory, allocated
 * here); pages 2.. = the window for one drawing call at a time (0.52: up
 * to RCHIP_GART_RM_FIRST; the pages above belong to the RM heap of
 * rchip_rm.c, mapped for as long as a buffer lives).
 *
 * Main memory and the caches: AmigaOS 4 StartDMA()/GetDMAList() give the
 * bus addresses of a buffer and make it ready for the device (cache
 * written back for DMA_ReadFromRAM); EndDMA() after the GPU is finished
 * (cache dropped where the device wrote).  The page table entries are
 * marked SNOOPED.  Every call that uses the window waits for the GPU before
 * it returns, so a window page is never changed under running work.
 *
 * Self-test before anything uses it (any failure: GART off again, every
 * register as before, drawing exactly as in 0.45):
 *   1. CP DMA main memory -> VRAM, CPU compares;
 *   2. CP DMA VRAM -> main memory, CPU compares;
 *   3. the 3D engine's fence written into main memory and read back.
 * Passed: the fence stays in main memory -- waiting no longer reads VRAM
 * (about 10 MB/s for the CPU) and needs no HDP invalidate.
 */
#include "rchip/rchip.h"

#define GART_PAGES      RCHIP_GART_PAGES        /* 0.56: 1 GB (was 64 MB) */
#define GART_WIN_FIRST  2
#define GART_WIN_END    RCHIP_GART_RM_FIRST     /* 0.52: above = the RM heap (rchip_rm.c) */
#define GART_MAX_BYTES  (16UL * 1024 * 1024)    /* one call maps at most this */

static void fence_inval(volatile void *p)
{
    if (g_rchip)
        g_rchip->IExec->CacheClearE((APTR)p, 32, CACRF_InvalidateD);
}

static void cache_flush(struct RChip *rc, APTR p, uint32 n)
{
    rc->IExec->CacheClearE(p, n, CACRF_ClearD);
}

static void cache_drop(struct RChip *rc, APTR p, uint32 n)
{
    rc->IExec->CacheClearE(p, n, CACRF_InvalidateD);
}

static uint32 reset_code(void)
{
    struct RChip *rc = g_rchip;
    if (rc && rc->gart)
        radeon_si_gart_disable(&rc->rs);
    return 0;
}

static BOOL gart_selftest(struct RChip *rc, UBYTE *test_ram, uint64 test_gart)
{
    volatile uint32 *v = (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_SCRATCH);
    uint64 vg = rc->res_gpu + RCHIP_RES_SCRATCH;
    uint32 *r = (uint32 *)test_ram;
    uint32 i, bad = 0;

    /* 1: main memory -> VRAM */
    for (i = 0; i < 256; i++) { r[i] = 0x5A000000u | (i * 0x01010101u >> 8); v[i] = 0; }
    cache_flush(rc, r, 1024);
    radeon_si_gfx_touch(&rc->rs);
    if (!radeon_si_gfx_cpcopy(&rc->rs, test_gart, 1024, vg, 1024, 4, 0, 0, 0, 0, 256, 1) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("gart: test 1 (main memory -> VRAM): CP DMA refused or engine hung");
        return FALSE;
    }
    for (i = 0; i < 256; i++)
        if (v[i] != r[i] && !bad++)
            DCHIP("gart: test 1 (main memory -> VRAM): word %lu is 0x%08lx, want 0x%08lx",
                  (unsigned long)i, (unsigned long)v[i], (unsigned long)r[i]);
    if (bad)
        return FALSE;

    /* 2: VRAM -> main memory (second KB of the test page) */
    for (i = 0; i < 256; i++) { v[i] = 0xC3000000u | i; r[256 + i] = 0; }
    cache_flush(rc, r + 256, 1024);
    radeon_si_gfx_touch(&rc->rs);
    if (!radeon_si_gfx_cpcopy(&rc->rs, vg, 1024, test_gart + 1024, 1024, 4, 0, 0, 0, 0, 256, 1) ||
        !radeon_si_gfx_sync(&rc->rs)) {
        DCHIP("gart: test 2 (VRAM -> main memory): CP DMA refused or engine hung");
        return FALSE;
    }
    cache_drop(rc, r + 256, 1024);
    for (i = 0; i < 256; i++)
        if (r[256 + i] != (0xC3000000u | i) && !bad++)
            DCHIP("gart: test 2 (VRAM -> main memory): word %lu is 0x%08lx, want 0x%08lx",
                  (unsigned long)i, (unsigned long)r[256 + i], (unsigned long)(0xC3000000u | i));
    return bad == 0;
}

void rchip_gart_init(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    struct ExecIFace *IExec = rc->IExec;
    struct DMAEntry e[4];
    uint64 start = 0;

    rc->gart = FALSE;
    if (!rc->gfx2d || !rc->res_off)
        return;
    volatile uint32 *table = (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_GART_TABLE);
    volatile uint32 *dummy = (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_GART_DUMMY);
    for (int i = 0; i < 1024; i++)
        dummy[i] = 0;

    /* fence page + test page: locked, contiguous, page aligned */
    rc->gart_ram = (UBYTE *)IExec->AllocVecTags(8192, AVT_Type, MEMF_SHARED,
        AVT_Contiguous, TRUE, AVT_Lock, TRUE, AVT_Alignment, 4096,
        AVT_PhysicalAlignment, 4096, AVT_ClearWithValue, 0, TAG_DONE);
    rc->gart_list = (struct DMAEntry *)IExec->AllocVecTags(
        (GART_MAX_BYTES / 4096 + 4) * sizeof(struct DMAEntry), AVT_Type, MEMF_SHARED, TAG_DONE);
    if (!rc->gart_ram || !rc->gart_list) {
        DCHIP("gart: no memory for the fence page / DMA list -- GART stays off");
        goto fail_mem;
    }
    uint32 n = IExec->StartDMA(rc->gart_ram, 8192, 0);
    if (n < 1 || n > 4) {
        DCHIP("gart: StartDMA for the fence page gave %lu blocks -- GART stays off", (unsigned long)n);
        if (n) IExec->EndDMA(rc->gart_ram, 8192, 0);
        goto fail_mem;
    }
    IExec->GetDMAList(rc->gart_ram, 8192, 0, e);
    uint32 p0 = (uint32)e[0].PhysicalAddress;
    uint32 p1 = n == 1 ? p0 + 4096 : (uint32)e[1].PhysicalAddress;
    if ((p0 & 0xFFF) || (p1 & 0xFFF) || (n == 1 && e[0].BlockLength < 8192)) {
        DCHIP("gart: fence page not page aligned in physical memory (0x%08lx) -- GART stays off",
              (unsigned long)p0);
        IExec->EndDMA(rc->gart_ram, 8192, 0);
        goto fail_mem;
    }

    if (!radeon_si_gart_enable(rs, table, rc->res_gpu + RCHIP_RES_GART_TABLE, GART_PAGES,
                               rc->res_gpu + RCHIP_RES_GART_DUMMY, &start)) {
        DCHIP("gart: could not be switched on -- stays off");
        IExec->EndDMA(rc->gart_ram, 8192, 0);
        goto fail_mem;
    }
    radeon_si_gart_map(0, p0);
    radeon_si_gart_map(1, p1);
    radeon_si_gart_flush(rs);
    rc->gart_start = start;
    DCHIP("gart: fence page at main memory %p (bus 0x%08lx), test page bus 0x%08lx",
          (void *)rc->gart_ram, (unsigned long)p0, (unsigned long)p1);

    BOOL was = TRUE;
    radeon_si_gfx_set_async(rs, FALSE);
    BOOL ok = gart_selftest(rc, rc->gart_ram + 4096, start + 4096);
    if (ok) {
        volatile uint32 *f = (volatile uint32 *)rc->gart_ram;
        *f = 0;
        cache_flush(rc, (APTR)f, 32);
        ok = radeon_si_gfx_move_fence(rs, f, start, TRUE, fence_inval);
        if (!ok)
            DCHIP("gart: test 3 (fence into main memory) failed");
    }
    radeon_si_gfx_set_async(rs, was);
    if (!ok) {
        radeon_si_gfx_sync(rs);
        radeon_si_gart_disable(rs);
        IExec->EndDMA(rc->gart_ram, 8192, 0);
        DCHIP("gart: self-test failed -- GART off again, drawing as before");
        goto fail_mem;
    }
    rc->gart = TRUE;
    rc->gart_reset.is_Node.ln_Type = NT_INTERRUPT;
    rc->gart_reset.is_Node.ln_Pri  = 0;
    rc->gart_reset.is_Node.ln_Name = (STRPTR)"radeon.chip GART";
    rc->gart_reset.is_Code = (void (*)())reset_code;
    rc->gart_reset.is_Data = rc;
    rc->gart_reset_on = IExec->AddResetCallback(&rc->gart_reset);
    DCHIP("gart: self-test passed (main memory <-> VRAM by CP DMA, fence in main memory); "
          "fence now in main memory, window %lu MB for drawing with bitmaps in main memory",
          (unsigned long)((GART_WIN_END - GART_WIN_FIRST) / 256));
    return;

fail_mem:
    if (rc->gart_list) IExec->FreeVec(rc->gart_list);
    if (rc->gart_ram) IExec->FreeVec(rc->gart_ram);
    rc->gart_list = NULL;
    rc->gart_ram = NULL;
}

/* Start of a call with bitmaps in main memory (caller holds the accel
 * mutex and has waited for the engine). */
void rchip_gart_begin(struct RChip *rc)
{
    rc->gart_next = GART_WIN_FIRST;
}

/* Map [addr, addr + len) into the window; *gpu = its GPU address.
 * gpu_reads: the GPU only reads it (cache written back now). */
BOOL rchip_gart_map(struct RChip *rc, const void *addr, uint32 len, BOOL gpu_reads, uint64 *gpu)
{
    struct ExecIFace *IExec = rc->IExec;
    if (!rc->gart || !addr || !len || len > GART_MAX_BYTES)
        return FALSE;
    uint32 a = (uint32)addr, first = a & ~0xFFFu;
    uint32 npages = ((a + len - 1) >> 12) - (first >> 12) + 1;
    if (rc->gart_next + npages > GART_WIN_END)
        return FALSE;
    uint32 flags = gpu_reads ? DMAF_ReadFromRAM : 0;
    uint32 n = IExec->StartDMA(addr, len, flags);
    if (!n || n > GART_MAX_BYTES / 4096 + 4) {
        if (n) IExec->EndDMA(addr, len, flags);
        return FALSE;
    }
    IExec->GetDMAList(addr, len, flags, rc->gart_list);
    uint32 v = a;
    for (uint32 i = 0; i < n; i++) {
        uint32 p = (uint32)rc->gart_list[i].PhysicalAddress, l = rc->gart_list[i].BlockLength;
        if (((p ^ v) & 0xFFF) != 0) {               /* page offsets must agree */
            IExec->EndDMA(addr, len, flags);
            return FALSE;
        }
        for (uint32 vp = v & ~0xFFFu; vp < v + l; vp += 4096)
            radeon_si_gart_map(rc->gart_next + ((vp - first) >> 12), (uint64)(p & ~0xFFFu) + (vp - (v & ~0xFFFu)));
        v += l;
    }
    *gpu = rc->gart_start + (uint64)rc->gart_next * 4096 + (a & 0xFFF);
    rc->gart_next += npages;
    radeon_si_gart_flush(&rc->rs);
    return TRUE;
}

void rchip_gart_unmap(struct RChip *rc, const void *addr, uint32 len, BOOL gpu_reads)
{
    rc->IExec->EndDMA(addr, len, gpu_reads ? DMAF_ReadFromRAM : 0);
}
