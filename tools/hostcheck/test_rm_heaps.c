#include "rchip/rm_heaps.h"
#include <assert.h>
#include <stdio.h>
/* Values of the R9 270 (Pitcairn) log, radeon.chip 0.65. */
static struct RMHeapInfo valid(void) {
    struct RMHeapInfo h={0};
    h.version=1; h.size=sizeof(h); h.flags=RM_HEAPS_F_ALL; h.chipset=64;
    h.vram_bytes=0x80000000u; h.aperture_bytes=0x10000000u;
    h.gtt_bytes=991u<<20; h.vram_hidden_bytes=1792u<<20; h.vram_visible_bytes=62u<<20;
    h.gart_hi=0xf4; h.gart_lo=0x80000000u; h.gart_bytes=0x40000000u; return h;
}
static int self,rm,other,calls;
static uint32_t query(const void *s,const void *r,uint32_t ver,struct RMHeapInfo *o,uint32_t n) {
    ++calls;
    if(s!=&self || r!=&rm || ver!=1 || n!=sizeof(*o)) return RM_HEAPS_UNAVAILABLE;
    *o=valid(); return RM_HEAPS_OK;
}
static uint32_t bad_query(const void *s,const void *r,uint32_t ver,struct RMHeapInfo *o,uint32_t n) {
    (void)s;(void)r;(void)ver;(void)n; *o=valid(); o->gtt_bytes=o->gart_bytes+4096u; return RM_HEAPS_OK;
}
int main(void) {
    struct RMHeapInfo h=valid(),out={0};
    assert(rm_heaps_check(&h)==RM_HEAPS_OK);
    h.version=2; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_ABI); h=valid();
    h.size=60; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_ABI); h=valid();
    h.flags=8; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA); h=valid();
    h.reserved[2]=1; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA); h=valid();
    h.gtt_bytes+=1; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA); h=valid();
    h.aperture_bytes=h.vram_bytes+4096u; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA); h=valid();
    h.vram_hidden_bytes=h.vram_bytes; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA); h=valid();
    h.vram_visible_bytes=h.aperture_bytes+4096u; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA); h=valid();
    h.gtt_bytes=0; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA);
    h.flags&=~RM_HEAPS_F_GTT; assert(rm_heaps_check(&h)==RM_HEAPS_OK); h=valid();
    h.gart_hi=0xff; h.gart_lo=0xfffff000u; assert(rm_heaps_check(&h)==RM_HEAPS_BAD_DATA); h=valid();
    /* switches off: capacities stay, flags say what the RM uses */
    h.flags=RM_HEAPS_F_GTT; assert(rm_heaps_check(&h)==RM_HEAPS_OK);
    /* NI/Cayman: no heap 3 */
    h=valid(); h.chipset=61; h.vram_visible_bytes=0; h.flags&=~RM_HEAPS_F_VRAM_VISIBLE; assert(rm_heaps_check(&h)==RM_HEAPS_OK);
    assert(rm_heaps_fetch(&self,&rm,RM_HEAPS_MAGIC,1,32,32,query,&out)==RM_HEAPS_OK && calls==1);
    assert(out.gtt_bytes==991u<<20 && out.chipset==64);
    assert(rm_heaps_fetch(&self,&rm,0,1,32,32,query,&out)==RM_HEAPS_BAD_ABI && calls==1);
    assert(rm_heaps_fetch(&self,&rm,RM_HEAPS_MAGIC,2,32,32,query,&out)==RM_HEAPS_BAD_ABI && calls==1);
    assert(rm_heaps_fetch(&self,&rm,RM_HEAPS_MAGIC,1,28,32,query,&out)==RM_HEAPS_BAD_ABI && calls==1);
    assert(rm_heaps_fetch(&self,&other,RM_HEAPS_MAGIC,1,32,32,query,&out)==RM_HEAPS_UNAVAILABLE && calls==2);
    assert(rm_heaps_fetch(&self,&rm,RM_HEAPS_MAGIC,1,32,32,bad_query,&out)==RM_HEAPS_BAD_DATA);
    assert(rm_heaps_fetch(NULL,&rm,RM_HEAPS_MAGIC,1,32,32,query,&out)==RM_HEAPS_BAD_ARG);
    puts("RM heap resource v1: ABI, capacities, flags, identity PASS");
    return 0;
}
