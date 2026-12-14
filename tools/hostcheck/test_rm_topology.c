#include "rchip/rm_topology.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static struct RMTopology valid(void) {
    struct RMTopology t={0};
    t.version=1; t.size=sizeof(t); t.flags=15; t.family=61;
    t.vendor=0x1002; t.device=0x6719; t.revision=0;
    t.vram_bytes=0x80000000u; t.aperture_bytes=0x10000000u; t.rm_vram_bytes=0x70000000u;
    t.gart_lo=0x80000000u; t.gart_bytes=0x40000000u; t.rm_gtt_bytes=991u<<20;
    t.gb_addr_config=0x02011003u; t.mc_arb_ramcfg=1; t.tile_config=0x13;
    t.backend_map=0x76543210u; t.simd_mask[0]=0x7ff; t.simd_mask[1]=0x7ff;
    t.rb_mask[0]=15; t.rb_mask[1]=15; return t;
}
static int self,rm,other,calls;
static uint32_t query(const void *s,const void *r,uint32_t ver,struct RMTopology *o,uint32_t n) {
    ++calls;
    if(s!=&self || r!=&rm || ver!=1 || n!=sizeof(*o)) return RM_TOPO_UNAVAILABLE;
    *o=valid(); return RM_TOPO_OK;
}
#define BAD(field,value) do { t=valid(); t.field=(value); assert(rm_topo_decode(&t,&d)!=RM_TOPO_OK); assert(d.active_simds==22); } while(0)
int main(void) {
    struct RMTopology t=valid(),out={0}; struct RMTopoDecoded d={0};
    assert(rm_topo_decode(&t,&d)==RM_TOPO_OK);
    assert(d.active_simds==22 && d.active_backends==8 && d.shader_engines==2 && d.tile_pipes==8 && d.banks==8 && d.interleave_bytes==256 && d.row_bytes==1024);
    BAD(version,2); BAD(size,92); BAD(flags,3); BAD(flags,31); BAD(vendor,0); BAD(family,63);
    BAD(vram_bytes,0); BAD(rm_vram_bytes,0x70000001u); BAD(aperture_bytes,0x90000000u);
    BAD(gart_hi,256); BAD(gart_lo,1); BAD(rm_gtt_bytes,0x40001000u);
    t=valid(); t.gart_hi=255; t.gart_lo=0xc0001000u; assert(rm_topo_decode(&t,&d)==RM_TOPO_BAD_DATA);
    BAD(gb_addr_config,UINT32_MAX); BAD(mc_arb_ramcfg,UINT32_MAX); BAD(tile_config,0x12);
    BAD(simd_mask[0],0); BAD(simd_mask[1],0x1000); BAD(rb_mask[0],16); BAD(backend_map,0x86543210u);
    BAD(backend_map,0x06543210u); BAD(reserved,1);
    /* The reference clock is data for the screen winsys, not a decode input. */
    t=valid(); t.crystal_khz=27000; assert(rm_topo_decode(&t,&d)==RM_TOPO_OK);
    t=valid(); t.rb_mask[0]=7; t.rb_mask[1]=7; t.backend_map=0x66542110u;
    assert(rm_topo_decode(&t,&d)==RM_TOPO_OK && d.active_backends==6 && d.backend_mask==0x77);
    assert(rm_topo_fetch(&self,&rm,RM_TOPO_MAGIC,1,32,32,query,&out,&d)==RM_TOPO_OK && calls==1);
    assert(out.device==0x6719 && d.active_simds==22);
    assert(rm_topo_fetch(&self,&rm,0,1,32,32,query,&out,&d)==RM_TOPO_BAD_ABI && calls==1);
    assert(rm_topo_fetch(&self,&rm,RM_TOPO_MAGIC,2,32,32,query,&out,&d)==RM_TOPO_BAD_ABI && calls==1);
    assert(rm_topo_fetch(&self,&rm,RM_TOPO_MAGIC,1,28,32,query,&out,&d)==RM_TOPO_BAD_ABI && calls==1);
    assert(rm_topo_fetch(&self,&other,RM_TOPO_MAGIC,1,32,32,query,&out,&d)==RM_TOPO_UNAVAILABLE && calls==2);
    assert(out.device==0x6719 && d.active_backends==8);
    /* Geometry, memory capacities and GART base from serial(20261208-124554).log.
     * RB mask follows the reported identity backend map; reference clock not
     * captured in this fixture (zero means unknown). */
    t=valid(); t.vram_bytes=0x40000000u; t.rm_vram_bytes=0x30000000u;
    t.gart_hi=0xf8; t.gart_lo=0x40000000u;
    t.gb_addr_config=0x12011013u; t.mc_arb_ramcfg=0x252u; t.tile_config=0x1123u;
    t.simd_mask[0]=t.simd_mask[1]=0xfdfu;
    assert(rm_topo_decode(&t,&d)==RM_TOPO_OK);
    assert(d.active_simds==22 && d.active_backends==8 && d.tile_pipes==8 &&
           d.banks==16 && d.interleave_bytes==512 && d.row_bytes==2048);
    puts("PASS: 1 GiB HD 6950 serial log topology fixture");
    puts("PASS: topology ABI, partial SIMD/RB masks, geometry, address limits and identity rejection");
    return 0;
}
