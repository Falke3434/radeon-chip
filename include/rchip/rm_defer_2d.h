/* SPDX-License-Identifier: MIT */
#ifndef RCHIP_RM_DEFER_2D_H
#define RCHIP_RM_DEFER_2D_H
#include <stdint.h>
#include <stdbool.h>
/* Must match Mesa's si_hd_gfx6_epilogue.h. Native HD RM DWORD order.
 * Only a client explicitly ending its complete CS in the NOP contract
 * may opt out of the legacy full native state restore. */
static inline bool rchip_rm_defer_2d(const volatile uint32_t *p,unsigned n){
    static const uint32_t tail[]={0xc0016900,0x292,0,0xc0016900,0x8d,0,
        0xc0026900,0x191,0x100,0x101,0xc0016900,0x207,0,0xc0001000,0x4d533265};
    if(!p||n<16u||(n&7u))return false;
    unsigned pad=0;
    while(n&&pad<7u&&(p[n-1]==0x80000000u||p[n-1]==0xffff1000u)){--n;++pad;}
    if(n<=sizeof(tail)/sizeof(tail[0]))return false; /* nonempty client payload */
    for(unsigned i=0;i<sizeof(tail)/sizeof(tail[0]);++i)
        if(p[n-sizeof(tail)/sizeof(tail[0])+i]!=tail[i])return false;
    return true;
}
#endif
