/* SPDX-License-Identifier: MIT */
#ifndef MESA_OS4_RM_TOPOLOGY_H
#define MESA_OS4_RM_TOPOLOGY_H
#include <stdint.h>
#include <stddef.h>
#define RM_TOPO_NAME "radeon.cayman.topology.resource"
#define RM_TOPO_MAGIC UINT32_C(0x524d5431) /* RMT1 */
#define RM_TOPO_VERSION 1u
#define RM_TOPO_F_GEOMETRY 1u
#define RM_TOPO_F_RM_READY 2u
#define RM_TOPO_F_GART_READY 4u
#define RM_TOPO_F_VRAM_HEAP 8u /* enabled policy, not availability */
#define RM_TOPO_REQUIRED 7u
/* PPC native endian, fixed 32-bit words. GPU addresses split high/low.
 * Capacities are not free bytes; topology is init/readback-derived, not live
 * fuse sampling. No implication of full Gallium or shader support. */
struct RMTopology {
    uint32_t version, size, flags, family;
    uint32_t vendor, device, revision;
    uint32_t vram_bytes, aperture_bytes, rm_vram_bytes;
    uint32_t gart_hi, gart_lo, gart_bytes, rm_gtt_bytes;
    uint32_t gb_addr_config, mc_arb_ramcfg, tile_config, backend_map;
    uint32_t simd_mask[2], rb_mask[2]; /* per SE, 12 and 4 bits */
    uint32_t crystal_khz; /* GPU counter clock (Linux get_xclk), 0 = unknown */
    uint32_t reserved;
};
_Static_assert(sizeof(struct RMTopology)==96,"topology v1 payload");
_Static_assert(offsetof(struct RMTopology,simd_mask)==72,"topology v1 masks");
_Static_assert(offsetof(struct RMTopology,crystal_khz)==88,"topology v1 clock");
enum RMTopoStatus { RM_TOPO_OK=0, RM_TOPO_BAD_ARG=1, RM_TOPO_UNAVAILABLE=2,
    RM_TOPO_BAD_DATA=3, RM_TOPO_BAD_ABI=4 };
struct RMTopoDecoded {
    uint32_t shader_engines, active_simds, active_backends, backend_mask;
    uint32_t tile_pipes, banks, interleave_bytes, row_bytes;
};
static inline unsigned rm_topo_popcount(uint32_t x) {
    unsigned n=0; while(x) { x &= x-1; ++n; } return n;
}
/* Validate every consumed field before exposing derived topology. */
static inline enum RMTopoStatus rm_topo_decode(const struct RMTopology *t,
                                                struct RMTopoDecoded *out) {
    uint32_t p,b,g,r,mask,seen=0; uint64_t base;
    struct RMTopoDecoded d={0};
    if(!t || !out) return RM_TOPO_BAD_ARG;
    if(t->version!=RM_TOPO_VERSION || t->size!=sizeof(*t)) return RM_TOPO_BAD_ABI;
    if((t->flags&RM_TOPO_REQUIRED)!=RM_TOPO_REQUIRED) return RM_TOPO_UNAVAILABLE;
    if(t->flags&~15u || t->family!=61 || t->vendor!=0x1002 ||
       t->device>0xffff || !t->device || t->device==0xffff || t->revision>255 ||
       !t->vram_bytes || !t->aperture_bytes || t->aperture_bytes>t->vram_bytes ||
       t->rm_vram_bytes>t->vram_bytes-t->aperture_bytes ||
       ((t->flags&RM_TOPO_F_VRAM_HEAP) && !t->rm_vram_bytes) ||
       !t->gart_bytes || !t->rm_gtt_bytes || t->rm_gtt_bytes>t->gart_bytes ||
       ((t->gart_lo|t->gart_bytes|t->rm_gtt_bytes)&4095u) || t->gart_hi>255 ||
       t->reserved) return RM_TOPO_BAD_DATA;
    base=((uint64_t)t->gart_hi<<32)|t->gart_lo;
    if(base+t->gart_bytes>(UINT64_C(1)<<40)) return RM_TOPO_BAD_DATA;
    if(t->gb_addr_config==UINT32_MAX || t->mc_arb_ramcfg==UINT32_MAX) return RM_TOPO_BAD_DATA;
    p=t->gb_addr_config&7u; b=t->mc_arb_ramcfg&3u;
    g=(t->gb_addr_config>>4)&7u; r=(t->gb_addr_config>>28)&3u;
    if(p>3 || b>2 || g>1 || r>2 || ((t->gb_addr_config>>12)&3u)!=1 ||
       ((t->gb_addr_config>>20)&7u)!=0 ||
       t->tile_config!=(p|(b<<4)|(g<<8)|(r<<12))) return RM_TOPO_BAD_DATA;
    for(unsigned i=0;i<2;++i) {
        if(!t->simd_mask[i] || (t->simd_mask[i]&~0xfffu) ||
           !t->rb_mask[i] || (t->rb_mask[i]&~15u)) return RM_TOPO_BAD_DATA;
        d.active_simds+=rm_topo_popcount(t->simd_mask[i]);
    }
    mask=t->rb_mask[0]|(t->rb_mask[1]<<4);
    for(unsigned i=0;i<8;++i) {
        unsigned rb=(t->backend_map>>(4*i))&15u;
        if(rb>7 || !(mask&(1u<<rb))) return RM_TOPO_BAD_DATA;
        seen|=1u<<rb;
    }
    if(seen!=mask) return RM_TOPO_BAD_DATA;
    d.shader_engines=2; d.backend_mask=mask; d.active_backends=rm_topo_popcount(mask);
    d.tile_pipes=1u<<p; d.banks=4u<<b; d.interleave_bytes=256u<<g; d.row_bytes=1024u<<r;
    *out=d; return RM_TOPO_OK;
}
/* Generic client callable with mock or native resource. The driver's RM
 * identity must be supplied, not inferred from PCI ID alone. */
typedef uint32_t (*RMTopoQuery)(const void *self,const void *rm,uint32_t version,
                                struct RMTopology *out,uint32_t bytes);
static inline enum RMTopoStatus rm_topo_fetch(const void *self, const void *rm,
    uint32_t magic,uint32_t version,uint32_t size,uint32_t expected_size,
    RMTopoQuery query,struct RMTopology *out,struct RMTopoDecoded *decoded) {
    struct RMTopology t={0}; struct RMTopoDecoded d={0}; uint32_t status;
    if(!self || !rm || !out || !decoded) return RM_TOPO_BAD_ARG;
    if(magic!=RM_TOPO_MAGIC || version!=RM_TOPO_VERSION || size!=expected_size || !query)
        return RM_TOPO_BAD_ABI;
    status=query(self,rm,RM_TOPO_VERSION,&t,sizeof(t));
    if(status) return status<=RM_TOPO_BAD_ABI?(enum RMTopoStatus)status:RM_TOPO_BAD_DATA;
    status=rm_topo_decode(&t,&d);
    if(status) return (enum RMTopoStatus)status;
    *out=t; *decoded=d; return RM_TOPO_OK;
}
#endif
