/* SPDX-License-Identifier: MIT */
#ifndef RADEON_CAYMAN_MASK_H
#define RADEON_CAYMAN_MASK_H
#include "radeon/radeon_hw.h"
#include "radeon/radeon_cayman_tiling.h"
static inline BOOL radeon_ni_mask_crop_geometry(const struct RadeonNIComposite *p,uint32 *pitch,uint64 *addr,uint32 *left,uint32 *row)
{
    uint32 bpp=p->mask_bpp;
    if(!p->mask_gpu || (bpp!=1 && bpp!=4) || p->mask_x<0 || p->mask_y<0 ||
       (uint32)p->mask_x>=p->mask_width || (uint32)p->mask_y>=p->mask_height ||
       p->sw>p->mask_width-(uint32)p->mask_x || p->sh>p->mask_height-(uint32)p->mask_y ||
       (p->mask_pitch&3u)) return FALSE;
    uint64 a=p->mask_gpu+(uint64)p->mask_y*p->mask_pitch+(uint64)p->mask_x*bpp;
    *left=bpp==1?(uint32)(a&3u):0;
    if((bpp==4 && (a&3u)) || *left>(uint32)p->mask_x) return FALSE;
    *row=((*left+p->sw)*bpp+3u)&~3u;
    if(*row>(p->mask_width-(uint32)p->mask_x+*left)*bpp) return FALSE;
    *pitch=bpp==1?((*left+p->sw+511u)&~511u):radeon_cayman_packed_pitch(p->sw);
    *addr=a-*left;
    return *pitch && *row<=*pitch && *pitch/bpp<=2048;
}
#endif
