/* Exercise the actual SI GART programming with a mock BAR. */
#include "radeon/radeon_hw.h"
#include "radeon/radeon_gart_layout.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static uint32 mmio[0x6000/4], table[262144*2];
void radeon_log(const char *fmt,...) {(void)fmt;}
int main(void) {
    uint64_t out;
    assert(radeon_gart_choose(0xc0000000,0x140000000ULL,262144,1,&out)&&out==0x80000000);
    assert(radeon_gart_choose(0xc0000000,0x140000000ULL,262144,0,&out)&&out==0x140000000ULL);
    assert(radeon_gart_choose(0x10000000,0x90000000,262144,1,&out)&&out==0x90000000);
    assert(!radeon_gart_choose(0x10000001,0x20000000,262144,1,&out));
    assert(!radeon_gart_choose(0x10000000,0x20000000,0,1,&out));
    for(unsigned i=1;i<1020;i++) {
        uint64_t base=(uint64_t)i<<24, end=base+((uint64_t)(i%127+1)<<24);
        assert(radeon_gart_choose(base,end,262144,1,&out));
        assert(!(out&0x3fffff) && (out+0x40000000<=base || out>=end));
    }
    assert(radeon_gart_segment_valid(0x1010,0x3010,0xff0,0x2000,0));
    assert(!radeon_gart_segment_valid(0x1010,0x3011,0xff0,0x2000,0));
    assert(!radeon_gart_segment_valid(0x1010,0x3010,8,0x2000,0));
    assert(!radeon_gart_segment_valid(0x1000,0xfffff000,8192,8192,1));
    struct RadeonState rs={0};rs.chip=CHIP_PITCAIRN;rs.mmio_base=(uint32)(uintptr_t)mmio;rs.mmio_size=sizeof(mmio);
    rad_wreg32(&rs,0x2024,0x013f00c0); /* 2 GiB at 0xc0000000 */
    uint64 start=0;
    assert(!radeon_si_gart_enable(&rs,table,0x80000000,262144,0xc0220000,&start));
    assert(radeon_si_gart_enable(&rs,table,0xc0300000,262144,0xc0220000,&start));
    assert(start==0x80000000 && rad_rreg32(&rs,0x155c)==0x80000 && rad_rreg32(&rs,0x157c)==0xbffff && rad_rreg32(&rs,0x153c)==0xc0300);
    assert(table[0]==__builtin_bswap32(0xc0220061));
    assert(radeon_si_gart_range(start,0x40000000));assert(!radeon_si_gart_range(start,0x40000001));
    radeon_si_gart_map(7,0x12345000);assert(table[14]==__builtin_bswap32(0x12345067));
    radeon_si_gart_unmap(7);assert(table[14]==table[0]);
    radeon_si_gart_disable(&rs);assert(rad_rreg32(&rs,0x1410)==0 && rad_rreg32(&rs,0x155c)==0);
    assert(!radeon_si_gart_range(start,4096));
    rs.chip=CHIP_CAYMAN;
    assert(radeon_si_gart_enable(&rs,table,0xc0300000,262144,0xc0220000,&start));
    assert(start==0x140000000ULL);radeon_si_gart_disable(&rs);
    puts("PASS: GART layout, DMA segments, actual SI/NI register/PTE programming and restore");return 0;
}
