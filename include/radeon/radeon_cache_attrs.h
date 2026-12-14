/* SPDX-License-Identifier: MIT */
#ifndef RADEON_CACHE_ATTRS_H
#define RADEON_CACHE_ATTRS_H
#include <stdint.h>
typedef uint32_t (*RadeonPageAttrs)(void *,uintptr_t);
static inline int radeon_ci_range(uintptr_t start,uint32_t bytes,uint32_t page,RadeonPageAttrs attrs,void *opaque)
{
    if(!start||!bytes||!attrs||page<=255||(page&(page-1))||bytes-1>UINTPTR_MAX-start)return 0;
    uintptr_t last=start+bytes-1,p=start;
    for(;;){
        if((attrs(opaque,p)&UINT32_C(0x4c2))!=UINT32_C(0x82))return 0;
        uintptr_t end=p|((uintptr_t)page-1);
        if(last<=end)return 1;
        p=end+1;
    }
}
#endif
