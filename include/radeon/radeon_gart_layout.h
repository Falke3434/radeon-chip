/* SPDX-License-Identifier: MIT */
#ifndef RADEON_GART_LAYOUT_H
#define RADEON_GART_LAYOUT_H
#include <stdint.h>
/* All intervals half-open. Prefer GTT in the same 4-GiB address window
 * as the start of VRAM (SI address32 descriptors), without moving VRAM.
 * Preserve the old after-VRAM layout for NI, and as a safe fallback. */
static inline int radeon_gart_choose(uint64_t fb, uint64_t end, uint32_t pages,
                                     int same_hi, uint64_t *out)
{
    const uint64_t limit=UINT64_C(1)<<40, align=UINT64_C(1)<<22;
    if(!out||!pages||fb>=end||end>limit||((fb|end)&(align-1))) return 0;
    uint64_t span=(uint64_t)pages*4096u;
    if(span>limit) return 0;
    uint64_t after=(end+align-1)&~(align-1);
    uint64_t window=(fb>>32)<<32, win_end=window+(UINT64_C(1)<<32);
    if(same_hi && span<=(UINT64_C(1)<<32)) {
        if(after<win_end && span<=win_end-after) { *out=after; return 1; }
        if(fb>=span) {
            uint64_t before=(fb-span)&~(align-1);
            if(before>=window && before && span<=fb-before) { *out=before; return 1; }
        }
    }
    if(after<limit && span<=limit-after) { *out=after; return 1; }
    /* Old layout cannot fit at the top of the 40-bit aperture. */
    if(same_hi && fb>=span) {
        uint64_t before=(fb-span)&~(align-1);
        if(before && span<=fb-before) { *out=before; return 1; }
    }
    return 0;
}
/* Check a complete DMA segment sequence before publishing any page.
 * No mid-page discontinuity, wrap, gap or out-of-range segment. */
static inline int radeon_gart_segment_valid(uint32_t v,uint32_t p,uint32_t n,
                                           uint32_t remain,int last)
{
    return n && n<=remain && !((p^v)&4095u) && n-1<=UINT32_MAX-p &&
           (last || !((v+n)&4095u));
}
#endif
