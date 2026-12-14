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
#include "radeon/radeon_gart_layout.h"
#include "radeon/radeon_cayman_blend.h"
#include "radeon/radeon_cayman_tiling.h"
#include "radeon/radeon_ni_pm4.h"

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

/* Reset callbacks run before the OS heap/PCI objects are discarded.
 * FAST keeps the module, not the old Exec object ownership. Never free or
 * wait for a task/mutex in this callback. */
static uint32 reset_code(void)
{
    struct RChip *rc = g_rchip;
    BOOL idle, pm;
    if (!rc || rc->resetting || rc->rs.shared) return 0;
    rc->resetting = TRUE;
    DCHIP("reboot: reset callback entered");
    rchip_irq_reset_quiesce(rc);
    idle = rchip_accel_reset_quiesce(rc);
    DCHIP("reboot: CP/DMA stop %s", idle ? "PASS" : "not confirmed");
    /* Existing GART callback behaviour, now after engine stop. Retain the
     * old pages until Exec restarts; never free them in reset context. */
    if (radeon_si_gart_on()) radeon_si_gart_disable(&rc->rs);
    pm = idle && rchip_dpm_reset_stop(rc);
    DCHIP("reboot: DPM stop %s", pm ? "PASS" : "not confirmed");
    DCHIP("reboot: hardware preparation %s; next boot will acquire new OS objects", idle && pm ? "PASS" : "incomplete");
    return 0;
}

void rchip_reset_install(struct RChip *rc)
{
    if (rc->reset_callback_on || rc->rs.shared) return;
    rc->reset_callback.is_Node.ln_Type = NT_INTERRUPT;
    rc->reset_callback.is_Node.ln_Pri = 0;
    rc->reset_callback.is_Node.ln_Name = (STRPTR)RCHIP_LIB_NAME " reset";
    rc->reset_callback.is_Code = (void (*)())reset_code;
    rc->reset_callback.is_Data = rc;
    rc->reset_callback_on = rc->IExec->AddResetCallback(&rc->reset_callback);
    DCHIP("reboot: Exec reset callback %s", rc->reset_callback_on ? "installed" : "FAILED");
}

/* Check current register state, not the old RChip. A still-running DPM
 * cannot be initialized a second time with newly parsed state tables. */
BOOL rchip_reset_boot_check(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    uint32 pm, reg;
    if (!rchip_boot_after_reset()) return TRUE;
    if (rs->chip == CHIP_CAYMAN) reg = 0x63c;
    else if (rs->chip >= CHIP_TAHITI && rs->chip <= CHIP_HAINAN) reg = 0x780;
    else return TRUE;
    pm = rad_rreg32(rs, reg);
    if (pm==0xffffffffu) return FALSE;
    /* SI has a legacy previous-driver quiesce path. Preserve normal boot
     * behaviour; on a known FAST restart require a stopped DPM. Cayman
     * already requires an idle/disabled CP/DMA/GART for its native init. */
    if (rc->rs.chip == CHIP_CAYMAN) {
        uint32 cp=rad_rreg32(rs,0x86d8), dma0=rad_rreg32(rs,0xd000), dma1=rad_rreg32(rs,0xd800);
        uint32 vm=rad_rreg32(rs,0x1410), vm1=rad_rreg32(rs,0x1414), busy=rad_rreg32(rs,0x8010);
        DCHIP("boot: Cayman previous state CP %08lx DMA %08lx/%08lx VM %08lx/%08lx PM %08lx GRBM %08lx",
              (unsigned long)cp,(unsigned long)dma0,(unsigned long)dma1,(unsigned long)vm,(unsigned long)vm1,(unsigned long)pm,(unsigned long)busy);
        if (cp==0xffffffffu || dma0==0xffffffffu || dma1==0xffffffffu || vm==0xffffffffu || vm1==0xffffffffu || busy==0xffffffffu ||
            (cp&0x14000000u)!=0x14000000u || ((dma0|dma1|vm|vm1|pm)&1u) || (busy&0x80000000u)) return FALSE;
    } else if (rchip_boot_after_reset() && (pm&1u)) {
        DCHIP("boot: SI DPM still enabled after reset; not safe to start DPM again");
        return FALSE;
    }
    return TRUE;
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

/* Native Cayman context 0: exact byte transfers and an IB fetched
 * from mapped host RAM. The IB changes only one saved scratch register. */
static BOOL ni_gart_selftest(struct RChip *rc, UBYTE *test_ram, uint64 test_gart)
{
    struct RadeonState *rs=&rc->rs;
    volatile uint32 *v=(volatile uint32 *)(rc->vram_cpu+rc->res_off+RCHIP_RES_SCRATCH);
    uint64 vg=rc->res_gpu+RCHIP_RES_SCRATCH;
    uint32 *r=(uint32 *)test_ram, i, saved, seq=0;
    for(i=0;i<256;i++) { r[i]=0x5a123456u^(i*0x01020304u); v[i]=0; }
    cache_flush(rc,r,1024);
    if(!radeon_cayman_cp_copy(rs,test_gart,vg,1024)) return FALSE;
    for(i=0;i<256;i++) if(v[i]!=r[i]) {
        DCHIP("cayman: GART RAM->VRAM mismatch at word %lu",(unsigned long)i); return FALSE;
    }
    for(i=0;i<256;i++) { v[i]=0xc3123456u^i; r[i+256]=0; }
    cache_flush(rc,r+256,1024);
    if(!radeon_cayman_cp_copy(rs,vg,test_gart+1024,1024)) return FALSE;
    cache_drop(rc,r+256,1024);
    for(i=0;i<256;i++) if(r[i+256]!=(0xc3123456u^i)) {
        DCHIP("cayman: GART VRAM->RAM mismatch at word %lu",(unsigned long)i); return FALSE;
    }
    saved=rad_rreg32(rs,0x8500);
    r[512]=0xc0016800u; r[513]=0x140u; r[514]=0x5ac17b42u;
    for(i=515;i<528;i++) r[i]=0x80000000u;
    cache_flush(rc,r+512,64);
    if(!radeon_cayman_client_ib(rs,test_gart+2048,16,&seq)) return FALSE;
    BOOL ok=rad_rreg32(rs,0x8500)==0x5ac17b42u && radeon_cayman_seq_done(rs,seq);
    rad_wreg32(rs,0x8500,saved);
    DCHIP("cayman: GART RAM<->VRAM PASS; native IB %s",ok?"PASS":"FAIL");
    if (!ok) return FALSE;
    /* Linux evergreen_cs.c validates MEM_WRITE as a qword packet. The
     * rptr save in evergreen.c sets bit18 and is a one-word variant.
     * Exercise both destinations with guards using the actual mapped IB. */
    for (i=0;i<4;i++) { r[768+i]=0x5a5a5a5au; v[768+i]=0x5a5a5a5au; }
    if(!radeon_ni_mem_write_pair(r+512,test_gart+3072,0x12345678,0x11223344) ||
       !radeon_ni_mem_write_pair(r+517,vg+3072,0x3456789a,0x55667788)) return FALSE;
    for(i=522;i<528;i++) r[i]=0x80000000u;
    cache_flush(rc,r+768,16); cache_flush(rc,r+512,64);
    if(!radeon_cayman_client_ib(rs,test_gart+2048,16,&seq)) return FALSE;
    cache_drop(rc,r+768,16);
    const volatile uint8 *a=(const volatile uint8 *)(r+768), *b=(const volatile uint8 *)(v+768);
    static const uint8 ea[]={0x78,0x56,0x34,0x12,0x44,0x33,0x22,0x11}, eb[]={0x9a,0x78,0x56,0x34,0x88,0x77,0x66,0x55};
    unsigned ga=0,gb=0;
    for(i=0;i<16;i++) { if(a[i]!=(i<8?ea[i]:0x5a)) ga++; if(b[i]!=(i<8?eb[i]:0x5a)) gb++; }
    DCHIP("cayman: native qword MEM_WRITE GTT %s (%u byte/guard differences), VRAM %s (%u differences)",ga?"FAIL":"PASS",ga,gb?"FAIL":"PASS",gb);
    /* A packet-format mismatch must not regress the already proven CP_DMA
     * and IB transport. Report it independently, but stop on a CP hang. */
    return radeon_cayman_seq_done(rs,seq);
}

/* Actual composite through the NI GART, not only a CP DMA test. The
 * permanently locked boot test page is divided into two 1-KiB bitmaps. */
static BOOL ni_gart_composite_selftest(struct RChip *rc,UBYTE *ram,uint64 gpu)
{
    const uint32 w=32,h=8,sp=128,pitch=radeon_cayman_packed_pitch(w);
    struct RadeonState *rs=&rc->rs;
    uint64 out=rc->res_gpu+RCHIP_RES_SCRATCH;
    unsigned bad=0;
    for(unsigned i=0;i<4096;i++) ram[i]=0x5a;
    for(unsigned i=0;i<1024;i++) { ram[i]=(uint8)(i*13u+5u); ram[1024+i]=(uint8)(i*29u+9u); }
    cache_flush(rc,ram,4096);
    if(!radeon_cayman_composite_argb(rs,3,FALSE,gpu,gpu+1024,out,
          rc->res_gpu+RCHIP_RES_STAGING,RCHIP_STAGING_BYTES,sp,sp,w,h) ||
       !radeon_cayman_cp_copy_rows(rs,out,pitch,gpu+1024,sp,sp,h)) return FALSE;
    cache_drop(rc,ram,4096);
    for(unsigned i=0;i<1024;i+=4) {
        uint8 a[4],b[4]; for(unsigned k=0;k<4;k++) { a[k]=(uint8)((i+k)*13u+5u); b[k]=(uint8)((i+k)*29u+9u); }
        for(unsigned k=0;k<4;k++) {
            int diff=(int)ram[1024+i+k]-(int)radeon_ni_pd_channel(3,FALSE,a,b,k);
            if(diff < -2 || diff > 2 || ram[i+k]!=a[k]) bad++;
        }
    }
    for(unsigned i=2048;i<4096;i++) if(ram[i]!=0x5a) bad++;
    DCHIP("cayman: translated Src_Over_Dest RAM->RAM with guards %s (%lu differences)",bad?"FAIL":"PASS",(unsigned long)bad);
    return bad==0;
}

void rchip_gart_init(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    struct ExecIFace *IExec = rc->IExec;
    struct DMAEntry e[4];
    uint64 start = 0;

    BOOL ni = rs->chip==CHIP_CAYMAN;
    if (rc->gart || rc->gart_quarantined) return;
    rc->gart = FALSE; rc->ni_rm_ready=FALSE; rc->ni_gart_comp_ready=FALSE;
    if ((!rc->gfx2d && !(ni && rc->gfx && radeon_cayman_cp_idle(rs))) || !rc->res_off)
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
    if ((p0 & 0xFFF) || (p1 & 0xFFF) ||
        (n==1 && (e[0].BlockLength!=8192 || p0>0xffffe000u)) ||
        (n!=1 && (n!=2 || e[0].BlockLength!=4096 || e[1].BlockLength!=4096))) {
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
    if (!ni) radeon_si_gfx_set_async(rs, FALSE);
    BOOL ok = ni ? ni_gart_selftest(rc,rc->gart_ram+4096,start+4096) :
        gart_selftest(rc, rc->gart_ram + 4096, start + 4096);
    if (ok && !ni) {
        volatile uint32 *f = (volatile uint32 *)rc->gart_ram;
        *f = 0;
        cache_flush(rc, (APTR)f, 32);
        ok = radeon_si_gfx_move_fence(rs, f, start, TRUE, fence_inval);
        if (!ok)
            DCHIP("gart: test 3 (fence into main memory) failed");
    }
    if (!ni) radeon_si_gfx_set_async(rs, was);
    if (!ok) {
        /* If a translated job did not finish, do not release its pages. */
        if (ni && !radeon_cayman_cp_idle(rs)) {
            DCHIP("cayman: GART test did not drain; mapped pages retained until reset, RM disabled");
            rc->gfx=FALSE; return;
        }
        if (!ni && !radeon_si_gfx_sync(rs)) {
            rc->gart_quarantined=TRUE;
            DCHIP("gart: test did not drain; DMA pages retained until reset, GART/RM disabled");
            return;
        }
        radeon_si_gart_disable(rs);
        IExec->EndDMA(rc->gart_ram, 8192, 0);
        DCHIP("gart: self-test failed -- GART off again, drawing as before");
        goto fail_mem;
    }
    rc->gart = TRUE;
    if(ni) {
        rc->ni_gart_comp_ready=ni_gart_composite_selftest(rc,rc->gart_ram+4096,start+4096);
        rc->ni_rm_ready=radeon_cayman_render_ok(rs);
        DCHIP("cayman: direct RAM composite %s",rc->ni_gart_comp_ready?"enabled":"disabled (test did not pass)");
    }
    if(ni) { DCHIP("cayman: GART and IB verified; RM %s, fence in VRAM",rc->ni_rm_ready?"eligible":"disabled (raw render test)"); return; }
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
    if(!rc->gart_quarantined) rc->gart_next = GART_WIN_FIRST;
}

/* Only after all translated packets have completed. Unpublish temporary
 * translations before EndDMA releases the corresponding physical pages. */
void rchip_gart_finish(struct RChip *rc)
{
    if(rc->gart_quarantined) return;
    for(uint32 i=GART_WIN_FIRST;i<rc->gart_next;i++) radeon_si_gart_unmap(i);
    radeon_si_gart_flush(&rc->rs);
    rc->gart_next=GART_WIN_FIRST;
}

/* Map [addr, addr + len) into the window; *gpu = its GPU address.
 * gpu_reads: the GPU only reads it (cache written back now). */
BOOL rchip_gart_map(struct RChip *rc, const void *addr, uint32 len, BOOL gpu_reads, uint64 *gpu)
{
    struct ExecIFace *IExec = rc->IExec;
    if (!rc->gart || rc->gart_quarantined || !addr || !len || len > GART_MAX_BYTES)
        return FALSE;
    uint32 a = (uint32)addr, first = a & ~0xFFFu;
    if (len-1 > 0xffffffffu-a || a+len==0) return FALSE;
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
    /* Verify every segment before publishing PTEs; a mid-page discontinuity
     * cannot be represented in a 4-KiB GPU page table. */
    for (uint32 i=0;i<n;i++) {
        uint32 p=(uint32)rc->gart_list[i].PhysicalAddress,l=rc->gart_list[i].BlockLength;
        if (!radeon_gart_segment_valid(v,p,l,len-(v-a),i+1==n)) { IExec->EndDMA(addr,len,flags); return FALSE; }
        v+=l;
    }
    if(v-a!=len) { IExec->EndDMA(addr,len,flags); return FALSE; }
    v=a;
    for (uint32 i = 0; i < n; i++) {
        uint32 p = (uint32)rc->gart_list[i].PhysicalAddress, l = rc->gart_list[i].BlockLength;
        if (((p ^ v) & 0xFFF) != 0) {               /* page offsets must agree */
            IExec->EndDMA(addr, len, flags);
            return FALSE;
        }
        for (uint64 vp = v & ~0xFFFu; vp < (uint64)v+l; vp += 4096)
            radeon_si_gart_map(rc->gart_next + (uint32)((vp - first) >> 12), (uint64)(p & ~0xFFFu) + (vp - (v & ~0xFFFu)));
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
