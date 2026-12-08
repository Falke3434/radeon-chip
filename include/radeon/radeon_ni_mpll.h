/* SPDX-License-Identifier: MIT */
#ifndef RADEON_NI_MPLL_H
#define RADEON_NI_MPLL_H
#include <exec/types.h>
#define RADEON_NI_MPLL_MAX 4
/* nid.h: CLKF[6:0], CLKR[11:7], CLKFRAC[16:12], YCLK_POST_DIV[18:17],
 * RESET[30], PDNB[31]; FUNC_CNTL_2 BYPASS[19], VCO_MODE[29]. Ignore IBIAS,
 * which does not set the frequency. Match both PLLs, not the DPM index. */
#define NI_MPLL_CLOCK_MASK 0xc007ffffu
#define NI_MPLL_MODE_MASK  0x20080000u
struct radeon_ni_mpll_entry { uint32 khz, ad, ad2, dq, dq2; };
static inline uint32 radeon_ni_mpll_match(const struct radeon_ni_mpll_entry *e,
    uint32 count,uint32 ad,uint32 ad2,uint32 dq,uint32 dq2)
{
    uint32 found=0;
    if(count>RADEON_NI_MPLL_MAX || ad==0xffffffffu || ad2==0xffffffffu ||
       dq==0xffffffffu || dq2==0xffffffffu || (ad&0xc0000000u)!=0x80000000u ||
       (ad2&0x80000u)) return 0;
    for(uint32 i=0;i<count;i++) {
        if(!e[i].khz || ((ad^e[i].ad)&NI_MPLL_CLOCK_MASK) ||
           ((ad2^e[i].ad2)&NI_MPLL_MODE_MASK) ||
           ((dq^e[i].dq)&NI_MPLL_CLOCK_MASK) || ((dq2^e[i].dq2)&NI_MPLL_MODE_MASK)) continue;
        if(found && found!=e[i].khz) return 0;
        found=e[i].khz;
    }
    return found;
}
/* rv740_dpm.c: encoded CLKR lookup, and ni_populate_mclk_value:
 * 0x4000*CLKF+0x800*CLKFRAC. The latter establishes 1/8 FB units.
 * The YCLK -> memory clock divisor is not documented by that code.
 * Calibrate it only from an uploaded ATOM/SMC record of the same YCLK
 * encoding and VCO mode, rather than assuming it is a linear divider.
 * All calculations are read-only; there is no clock programming here. */
static inline uint32 radeon_ni_mpll_refdiv(uint32 code)
{
    switch(code) { case 0:return 1; case 16:case 18:return 2;
      case 17:case 19:return 3; case 20:return 4; case 21:return 5; default:return 0; }
}
static inline uint32 radeon_ni_mpll_vco_khz(uint32 ref,uint32 ad,uint32 ad2)
{
    uint32 div=radeon_ni_mpll_refdiv((ad>>7)&31u), frac=(ad>>12)&31u;
    if (!ref || ref>200000u || !div || !(ad&127u) || frac>7 ||
        ad==0xffffffffu || ad2==0xffffffffu || (ad&0xc0000000u)!=0x80000000u ||
        (ad2&0x80000u)) return 0;
    return (uint32)(((unsigned long long)ref*((ad&127u)*8u+frac))/(8u*div));
}
static inline uint32 radeon_ni_mpll_calculate(const struct radeon_ni_mpll_entry *e,
    uint32 count,uint32 ref,uint32 ad,uint32 ad2,uint32 dq,uint32 dq2)
{
    uint32 vco=radeon_ni_mpll_vco_khz(ref,ad,ad2), divisor=0;
    if(!vco || !count || count>RADEON_NI_MPLL_MAX || dq==0xffffffffu || dq2==0xffffffffu) return 0;
    /* DQ can be bypassed or powered down in strobe mode. When active,
     * reject a mixed snapshot with unequal divider fields. */
    if((dq&0xc0000000u)==0x80000000u && !(dq2&0x80000u) && ((ad^dq)&0x7ffffu)) return 0;
    for(uint32 i=0;i<count;i++) {
        uint32 evco, d, f, delta;
        if(!e[i].khz || ((ad^e[i].ad)&0x60000u) || ((ad2^e[i].ad2)&0x20000000u)) continue;
        evco=radeon_ni_mpll_vco_khz(ref,e[i].ad,e[i].ad2);
        if(!evco) continue;
        /* Allow one feedback-divider quantization step. */
        for(d=1;d<=16;d*=2) {
            f=evco/d; delta=f>e[i].khz?f-e[i].khz:e[i].khz-f;
            if(delta<=ref/(8u*radeon_ni_mpll_refdiv((e[i].ad>>7)&31u)*d)+1u) break;
        }
        if(d>16) continue;
        if(divisor && divisor!=d) return 0;
        divisor=d;
    }
    return divisor?vco/divisor:0;
}
#endif
