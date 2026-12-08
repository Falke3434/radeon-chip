/* SPDX-License-Identifier: MIT */
#ifndef RADEON_CAYMAN_BLEND_H
#define RADEON_CAYMAN_BLEND_H
#include "radeon/radeon_hw.h"
/* Cayman CB_BLEND0_CONTROL, 0x28780. See AMD Evergreen 3D Register
 * Reference rev 1.0, pp.180-182: source [4:0], combine [7:5],
 * destination [12:8], alpha source [20:16], combine [23:21],
 * destination [28:24], separate alpha [29], enable [30]. */
#define RADEON_NI_BLEND_WORD(s,d,c,as,ad,ac) \
    ((uint32)(s)|((uint32)(c)<<5)|((uint32)(d)<<8)|((uint32)(as)<<16)| \
     ((uint32)(ac)<<21)|((uint32)(ad)<<24)|(1u<<29)|(1u<<30))
#define RADEON_NI_PREMULT_BLEND RADEON_NI_BLEND_WORD(4,0,0,1,0,0)
#define RADEON_NI_COPY_BLEND RADEON_NI_BLEND_WORD(1,0,0,1,0,0)
static const uint8 radeon_ni_pd_factors[15][2] = {
    {0,0},{1,0},{0,1},{1,5},{7,1},{6,0},{0,4},{7,0},
    {0,5},{6,5},{7,4},{7,5},{1,1},{1,1},{1,1}
};
static inline BOOL radeon_ni_pd_blend(uint32 op, BOOL keep, uint32 *word)
{
    uint32 s,d,c;
    if(op>=15 || !word) return FALSE;
    s=radeon_ni_pd_factors[op][0]; d=radeon_ni_pd_factors[op][1];
    /* IgnoreDestAlpha: Da=1 for the equation, original alpha write masked. */
    if(keep) { if(s==6)s=1; if(s==7)s=0; if(d==6)d=1; if(d==7)d=0; }
    c=op==13?3:op==14?2:0;
    *word=RADEON_NI_BLEND_WORD(s,d,c,s,d,c);
    return TRUE;
}
/* Fold premultiplication into final blend when source factor is 0/1.
 * Eliminates one intermediate UNORM8 rounding. */
static inline BOOL radeon_ni_pd_fused_blend(uint32 op, BOOL keep, uint32 *word)
{
    uint32 s,d;
    if(op>12 || !word) return FALSE;
    s=radeon_ni_pd_factors[op][0]; d=radeon_ni_pd_factors[op][1];
    if(keep) { if(s==6)s=1; if(s==7)s=0; if(d==6)d=1; if(d==7)d=0; }
    if(s>1) return FALSE;
    *word=RADEON_NI_BLEND_WORD(s?4:0,d,0,s,d,0);
    return TRUE;
}
static inline unsigned radeon_ni_pd_factor(unsigned f,unsigned sa,unsigned da)
{
    switch(f) { case 1:return 255; case 4:return sa; case 5:return 255-sa;
                case 6:return da; case 7:return 255-da; default:return 0; }
}
/* Reference calculation for start tests: full precision until final UNORM
 * rounding. The hardware's intermediate 8-bit premultiply permits <=2 LSB. */
static inline unsigned radeon_ni_pd_channel(unsigned op, BOOL keep,
                                            const uint8 *s,const uint8 *d,unsigned k)
{
    unsigned sa=s[0], da=keep?255:d[0], a,b,v;
    if(op>=15 || k>3) return 0;
    if(!k && keep) return d[0];
    a=k?s[k]*sa:sa*255u;
    b=k?d[k]*da:da*255u;
    if(op==13) v=(a>b?a:b)*255u;
    else if(op==14) v=(a<b?a:b)*255u;
    else v=a*radeon_ni_pd_factor(radeon_ni_pd_factors[op][0],sa,da)+
           b*radeon_ni_pd_factor(radeon_ni_pd_factors[op][1],sa,da);
    v=(v+32512u)/65025u;
    return v>255?255:v;
}
#endif
