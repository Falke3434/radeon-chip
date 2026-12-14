/* SPDX-License-Identifier: MIT */
/*
 * radeon_si_gart.c -- GART (VM context 0) of Southern Islands: the GPU
 * reaches main memory through a page table in VRAM.
 *
 * Register sequence as Linux amdgpu gmc_v6_0_gart_enable() and
 * gmc_v6_0_mc_program() (system aperture = VRAM, so every address outside
 * the GART range passes untranslated); only context 0 is set up, the
 * per-process contexts 1..15 stay off.  Register offsets from radeon
 * sid.h.  The page table is a flat array of 64-bit little-endian entries
 * (PAGE_TABLE_DEPTH 0), one per 4 KB page:
 *   bits 39:12 physical (bus) address, VALID 1<<0, SYSTEM 1<<1,
 *   SNOOPED 1<<2, READABLE 1<<5, WRITEABLE 1<<6   (amdgpu AMDGPU_PTE_*).
 *
 * Everything this file changes is read first and put back by
 * radeon_si_gart_disable(), so a failed self-test leaves the card as the
 * firmware (or the previous driver) had it.
 */
#include "radeon/radeon_hw.h"
#include "radeon/radeon_gart_layout.h"

#define MC_VM_SYSTEM_APERTURE_LOW_ADDR      0x2034
#define MC_VM_SYSTEM_APERTURE_HIGH_ADDR     0x2038
#define MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR  0x203C
#define MC_VM_MX_L1_TLB_CNTL                0x2064
#define VM_L2_CNTL                          0x1400
#define VM_L2_CNTL2                         0x1404
#define VM_L2_CNTL3                         0x1408
#define VM_CONTEXT0_CNTL                    0x1410
#define VM_CONTEXT1_CNTL                    0x1414
#define VM_CONTEXT0_CNTL2                   0x1430
#define VM_INVALIDATE_REQUEST               0x1478
#define VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR 0x1518
#define VM_CONTEXT0_PAGE_TABLE_BASE_ADDR    0x153C
#define VM_CONTEXT0_PAGE_TABLE_START_ADDR   0x155C
#define VM_CONTEXT0_PAGE_TABLE_END_ADDR     0x157C
#define HDP_MEM_COHERENCY_FLUSH_CNTL        0x5480

#define PTE_FLAGS  (1u | 2u | 4u | 32u | 64u)   /* valid, system, snooped, read, write */

static struct {
    BOOL             on;
    BOOL             cayman;
    volatile uint32 *table;         /* CPU view of the page table (VRAM) */
    uint32           pages;
    uint64           start;         /* GPU (MC) address of GART page 0 */
    uint64           dummy;         /* where unmapped pages point */
    uint64           table_gpu;     /* 0.61: for radeon_si_gart_reprogram */
    uint32           save[16];
} G;

void radeon_si_gart_forget(void) { __builtin_memset(&G, 0, sizeof(G)); }

BOOL radeon_si_gart_range(uint64 addr,uint64 bytes)
{
    uint64 span=(uint64)G.pages*4096u;
    return G.on && bytes && addr>=G.start && addr-G.start<span && bytes<=span-(addr-G.start);
}

static const uint32 saved_regs[16] = {
    MC_VM_SYSTEM_APERTURE_LOW_ADDR, MC_VM_SYSTEM_APERTURE_HIGH_ADDR,
    MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR, MC_VM_MX_L1_TLB_CNTL,
    VM_L2_CNTL, VM_L2_CNTL3, VM_CONTEXT0_CNTL, VM_CONTEXT1_CNTL, VM_CONTEXT0_CNTL2,
    VM_CONTEXT0_PAGE_TABLE_BASE_ADDR, VM_CONTEXT0_PAGE_TABLE_START_ADDR,
    VM_CONTEXT0_PAGE_TABLE_END_ADDR, VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR,
    0x15D4, 0x15D8, 0x15DC
};

static inline uint32 le32(uint32 v)
{
    return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

static void put_pte(uint32 i, uint64 addr, BOOL system)
{
    uint64 e = (addr & 0xFFFFFFF000ULL) | (system ? PTE_FLAGS : (1u | 32u | 64u));
    G.table[2 * i]     = le32((uint32)e);
    G.table[2 * i + 1] = le32((uint32)(e >> 32));
}

/* Linux gmc_v6_0_flush_gpu_tlb: the page table is in VRAM, written by the
 * CPU through the aperture: HDP flush first, then invalidate context 0. */
void radeon_si_gart_flush(const struct RadeonState *rs)
{
    if (!G.on)
        return;
    (void)G.table[0];
    rad_wreg32(rs, HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)rad_rreg32(rs, HDP_MEM_COHERENCY_FLUSH_CNTL);
    rad_wreg32(rs, VM_INVALIDATE_REQUEST, 1);
    (void)rad_rreg32(rs, VM_INVALIDATE_REQUEST);
}

/* The registers of gmc_v6_0_mc_program / gmc_v6_0_gart_enable */
static void gart_regs(const struct RadeonState *rs, uint64 vram_start, uint64 vram_end,
                      uint64 start, uint64 end, uint64 table_gpu, uint64 dummy_gpu)
{
    /* gmc_v6_0_mc_program: system aperture = VRAM (untranslated) */
    rad_wreg32(rs, MC_VM_SYSTEM_APERTURE_LOW_ADDR, (uint32)(vram_start >> 12));
    rad_wreg32(rs, MC_VM_SYSTEM_APERTURE_HIGH_ADDR, (uint32)(vram_end >> 12));
    rad_wreg32(rs, MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR, (uint32)(dummy_gpu >> 12));
    /* gmc_v6_0_gart_enable */
    rad_wreg32(rs, VM_L2_CNTL, (1u << 0) | (1u << 1) | (1u << 9) | (1u << 10) |
                               (rs->chip == CHIP_CAYMAN ? ((7u << 14) | (1u << 18)) : ((7u << 15) | (1u << 19))));
    rad_wreg32(rs, VM_L2_CNTL2, (1u << 0) | (1u << 1));
    rad_wreg32(rs, VM_L2_CNTL3, (1u << 20) | (rs->chip == CHIP_CAYMAN ? (6u | (6u << 15)) : (4u | (4u << 15))));
    rad_wreg32(rs, VM_CONTEXT0_PAGE_TABLE_START_ADDR, (uint32)(start >> 12));
    rad_wreg32(rs, VM_CONTEXT0_PAGE_TABLE_END_ADDR, (uint32)(end >> 12));
    rad_wreg32(rs, VM_CONTEXT0_PAGE_TABLE_BASE_ADDR, (uint32)(table_gpu >> 12));
    rad_wreg32(rs, VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR, (uint32)(dummy_gpu >> 12));
    rad_wreg32(rs, VM_CONTEXT0_CNTL2, 0);
    rad_wreg32(rs, VM_CONTEXT0_CNTL, (1u << 0) | (0u << 1) | (1u << 4));
    rad_wreg32(rs, 0x15D4, 0);
    rad_wreg32(rs, 0x15D8, 0);
    rad_wreg32(rs, 0x15DC, 0);
    rad_wreg32(rs, VM_CONTEXT1_CNTL, 0);
    /* L1 TLB last: from here on addresses outside the system aperture go
     * through context 0 */
    rad_wreg32(rs, MC_VM_MX_L1_TLB_CNTL, (0xAu << 7) | (1u << 0) | (1u << 1) |
                                         (3u << 3) | (1u << 6));
}

BOOL radeon_si_gart_enable(const struct RadeonState *rs, volatile uint32 *table_cpu,
                           uint64 table_gpu, uint32 pages, uint64 dummy_gpu,
                           uint64 *start_out)
{
    if (!rs || !start_out || G.on || !table_cpu || (table_gpu & 0xFFF) || (dummy_gpu & 0xFFF) || !pages ||
        rs->shared || (rs->chip != CHIP_CAYMAN && (rs->chip < CHIP_TAHITI || rs->chip > CHIP_HAINAN)))
        return FALSE;
    uint32 fb = rad_rreg32(rs, 0x2024);               /* MC_VM_FB_LOCATION */
    uint64 vram_start = (uint64)(fb & 0xFFFF) << 24;
    uint64 vram_end   = ((uint64)(fb >> 16) << 24) | 0xFFFFFF;
    uint64 start;
    uint64 span=(uint64)pages*4096u;
    uint64 table_bytes=(uint64)pages*8u;
    if (fb==0xffffffffu || !radeon_gart_choose(vram_start,vram_end+1,pages,
                                               rs->chip!=CHIP_CAYMAN,&start) ||
        table_gpu<vram_start || table_gpu>vram_end || table_bytes>vram_end-table_gpu+1 ||
        dummy_gpu<vram_start || dummy_gpu>vram_end || 4096u>vram_end-dummy_gpu+1)
        return FALSE;
    uint64 end=start+span-1;

    if (rs->chip == CHIP_CAYMAN && ((rad_rreg32(rs, VM_CONTEXT0_CNTL) | rad_rreg32(rs, VM_CONTEXT1_CNTL)) & 1)) return FALSE;
    for (int i = 0; i < 16; i++)
        G.save[i] = rad_rreg32(rs, saved_regs[i]);
    G.cayman = rs->chip == CHIP_CAYMAN;
    G.table = table_cpu;
    G.pages = pages;
    G.start = start;
    G.dummy = dummy_gpu;
    for (uint32 i = 0; i < pages; i++)
        put_pte(i, dummy_gpu, FALSE); /* dummy is local VRAM, not a system-bus page */
    G.on = TRUE;

    G.table_gpu = table_gpu;
    gart_regs(rs, vram_start, vram_end, start, end, table_gpu, dummy_gpu);
    radeon_si_gart_flush(rs);
    *start_out = start;
    DRAD("gart: on, GPU 0x%02lx%08lx..0x%02lx%08lx (%lu MB), table at GPU 0x%02lx%08lx, "
         "system aperture = VRAM 0x%02lx%08lx..0x%02lx%08lx",
         (unsigned long)(start >> 32), (unsigned long)start,
         (unsigned long)(end >> 32), (unsigned long)end, (unsigned long)(pages / 256),
         (unsigned long)(table_gpu >> 32), (unsigned long)table_gpu,
         (unsigned long)(vram_start >> 32), (unsigned long)vram_start,
         (unsigned long)(vram_end >> 32), (unsigned long)vram_end);
    return TRUE;
}

void radeon_si_gart_disable(const struct RadeonState *rs)
{
    if (!G.on)
        return;
    /* L1 TLB first (back to what it was), then context 0, then the rest */
    rad_wreg32(rs, MC_VM_MX_L1_TLB_CNTL, G.save[3]);
    rad_wreg32(rs, VM_CONTEXT0_CNTL, G.save[6]);
    for (int i = 0; i < 16; i++)
        if (i != 3 && i != 6)
            rad_wreg32(rs, saved_regs[i], G.save[i]);
    rad_wreg32(rs, VM_L2_CNTL2, (1u << 0) | (1u << 1));
    G.on = FALSE;
    DRAD("gart: off, registers as before");
}

BOOL radeon_si_gart_on(void)
{
    return G.on;
}

/* page i of the GART -> bus address of a 4 KB page in main memory */
void radeon_si_gart_map(uint32 i, uint64 bus)
{
    if (G.on && i < G.pages)
        put_pte(i, bus, TRUE);
}

void radeon_si_gart_unmap(uint32 i)
{
    if (G.on && i < G.pages)
        put_pte(i, G.dummy, FALSE);
}

/* Quiesce at start: a GART that an earlier run of radeon.chip left on is
 * switched off (its pages in main memory are gone after a reboot).  Only
 * when context 0 points into the range this driver would use. */
void radeon_si_gart_quiesce(const struct RadeonState *rs, uint64 table_gpu)
{
    if ((rad_rreg32(rs, VM_CONTEXT0_CNTL) & 1) &&
        rad_rreg32(rs, VM_CONTEXT0_PAGE_TABLE_BASE_ADDR) == (uint32)(table_gpu >> 12)) {
        rad_wreg32(rs, MC_VM_MX_L1_TLB_CNTL, 0);
        rad_wreg32(rs, VM_CONTEXT0_CNTL, 0);
        DRAD("gart: switched off the GART a previous run left on");
    }
}

/* 0.61: after a GPU reset that included the VM block (SOFT_RESET_VMC):
 * the registers again, the page table in VRAM is unchanged (Linux
 * radeon_resume -> si_pcie_gart_enable). */
void radeon_si_gart_reprogram(const struct RadeonState *rs)
{
    if (!G.on)
        return;
    uint32 fb = rad_rreg32(rs, 0x2024);               /* MC_VM_FB_LOCATION */
    uint64 vram_start = (uint64)(fb & 0xFFFF) << 24;
    uint64 vram_end   = ((uint64)(fb >> 16) << 24) | 0xFFFFFF;
    gart_regs(rs, vram_start, vram_end, G.start, G.start + (uint64)G.pages * 4096 - 1,
              G.table_gpu, G.dummy);
    radeon_si_gart_flush(rs);
    DRAD("gart: registers written again after the GPU reset");
}
