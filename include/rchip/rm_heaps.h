/* SPDX-License-Identifier: MIT */
#ifndef MESA_OS4_RM_HEAPS_H
#define MESA_OS4_RM_HEAPS_H
#include <stdint.h>
#include <stddef.h>
/* Heap capacities of RadeonHD_RM.resource, as Linux DRM_RADEON_GEM_INFO /
 * AMDGPU_INFO_MEMORY report them: sizes, no test allocation. Optional and
 * separately versioned; an RM without this resource (RadeonHD.chip) keeps
 * the client's previous probing. Same header in radeon.chip and Mesa. */
#define RM_HEAPS_NAME "radeon.rm.heaps.resource"
#define RM_HEAPS_MAGIC UINT32_C(0x524d4831) /* RMH1 */
#define RM_HEAPS_VERSION 1u
#define RM_HEAPS_F_GTT 1u          /* heap 2: main memory through the flat GART */
#define RM_HEAPS_F_VRAM_HIDDEN 2u  /* heap 4: VRAM behind the CPU aperture */
#define RM_HEAPS_F_VRAM_VISIBLE 4u /* heap 3: CPU-visible VRAM shared with P96 */
#define RM_HEAPS_F_ALL 7u
/* PPC native endian, fixed 32-bit words. Capacities, not free bytes; they
 * are fixed after driver init. Flags give the current policy switches
 * (ENV:radeon.chip/rm_vram, rm_vram3), read at query time. */
struct RMHeapInfo {
    uint32_t version, size, flags, chipset;      /* chipset: RM ctx_chipset numbering */
    uint32_t vram_bytes, aperture_bytes;         /* board VRAM, CPU-visible BAR */
    uint32_t gtt_bytes;                          /* heap 2 capacity */
    uint32_t vram_hidden_bytes;                  /* heap 4 capacity */
    uint32_t vram_visible_bytes;                 /* heap 3 limit */
    uint32_t gart_hi, gart_lo, gart_bytes;       /* whole GART range (GPU address) */
    uint32_t reserved[4];
};
_Static_assert(sizeof(struct RMHeapInfo)==64,"heaps v1 payload");
_Static_assert(offsetof(struct RMHeapInfo,gart_hi)==36,"heaps v1 GART");
enum RMHeapStatus { RM_HEAPS_OK=0, RM_HEAPS_BAD_ARG=1, RM_HEAPS_UNAVAILABLE=2,
    RM_HEAPS_BAD_DATA=3, RM_HEAPS_BAD_ABI=4 };
/* Validate every field a client may consume. */
static inline enum RMHeapStatus rm_heaps_check(const struct RMHeapInfo *h) {
    uint64_t base;
    if(!h) return RM_HEAPS_BAD_ARG;
    if(h->version!=RM_HEAPS_VERSION || h->size!=sizeof(*h)) return RM_HEAPS_BAD_ABI;
    if((h->flags&~RM_HEAPS_F_ALL) || h->reserved[0]|h->reserved[1]|h->reserved[2]|h->reserved[3] ||
       !h->chipset || h->chipset>255 || !h->vram_bytes || !h->aperture_bytes ||
       h->aperture_bytes>h->vram_bytes ||
       ((h->gtt_bytes|h->vram_hidden_bytes|h->vram_visible_bytes|h->gart_lo|h->gart_bytes)&4095u) ||
       h->vram_hidden_bytes>h->vram_bytes-h->aperture_bytes ||
       h->vram_visible_bytes>h->aperture_bytes ||
       ((h->flags&RM_HEAPS_F_GTT) && (!h->gtt_bytes || !h->gart_bytes)) ||
       h->gtt_bytes>h->gart_bytes || h->gart_hi>255 ||
       ((h->flags&RM_HEAPS_F_VRAM_HIDDEN) && !h->vram_hidden_bytes) ||
       ((h->flags&RM_HEAPS_F_VRAM_VISIBLE) && !h->vram_visible_bytes)) return RM_HEAPS_BAD_DATA;
    base=((uint64_t)h->gart_hi<<32)|h->gart_lo;
    if(base+h->gart_bytes>(UINT64_C(1)<<40)) return RM_HEAPS_BAD_DATA;
    return RM_HEAPS_OK;
}
/* Generic client entry, callable with a mock or the native resource. The
 * RM identity (RadeonHD_RM.resource) must be supplied by the caller. */
typedef uint32_t (*RMHeapsQuery)(const void *self,const void *rm,uint32_t version,
                                 struct RMHeapInfo *out,uint32_t bytes);
static inline enum RMHeapStatus rm_heaps_fetch(const void *self,const void *rm,
    uint32_t magic,uint32_t version,uint32_t size,uint32_t expected_size,
    RMHeapsQuery query,struct RMHeapInfo *out) {
    struct RMHeapInfo h={0}; uint32_t status;
    if(!self || !rm || !out) return RM_HEAPS_BAD_ARG;
    if(magic!=RM_HEAPS_MAGIC || version!=RM_HEAPS_VERSION || size!=expected_size || !query)
        return RM_HEAPS_BAD_ABI;
    status=query(self,rm,RM_HEAPS_VERSION,&h,sizeof(h));
    if(status) return status<=RM_HEAPS_BAD_ABI?(enum RMHeapStatus)status:RM_HEAPS_BAD_DATA;
    status=rm_heaps_check(&h);
    if(status) return (enum RMHeapStatus)status;
    *out=h; return RM_HEAPS_OK;
}
#endif
