/* SPDX-License-Identifier: MIT */
#ifndef RADEON_TELEMETRY_H
#define RADEON_TELEMETRY_H
#include <exec/types.h>
/* Linux nid.h GRBM_STATUS, CP_RB0_WPTR. A sampled busy bit is not an
 * exact hardware utilization counter. CP pointer movement is separately
 * reported as activity, never converted into busy percentage. */
struct radeon_load_sample { uint32 valid,busy,movement,intervals,last; BOOL have_last; };
static inline void radeon_load_add(struct radeon_load_sample *s,uint32 g,uint32 w)
{
    if(g!=0xffffffffu) { s->valid++; if(g&0x80000000u) s->busy++; }
    if(w!=0xffffffffu) {
        if(s->have_last) { s->intervals++; if(w!=s->last) s->movement++; }
        s->last=w; s->have_last=TRUE;
    } else s->have_last=FALSE;
}
static inline void radeon_load_clear(struct radeon_load_sample *s)
{ s->valid=s->busy=s->movement=s->intervals=0; }
static inline uint32 radeon_load_percent(const struct radeon_load_sample *s)
{ return s->valid?(s->busy*100u+s->valid/2u)/s->valid:0; }
/* Nominal VBIOS fan curve (display only, never actual PWM/RPM or control).
 * All values in centi-degree Celsius/centi-percent. Invalid table => -1. */
static inline int radeon_fan_curve(int t,uint32 a,uint32 b,uint32 c,uint32 x,uint32 y,uint32 z)
{
    if(t<0||a>=b||b>=c||x>y||y>z||z>10000u) return -1;
    uint32 v=(uint32)t;
    if(v<=a) return (int)x;
    if(v>=c) return (int)z;
    if(v<=b) return (int)(x+(v-a)*(y-x)/(b-a));
    return (int)(y+(v-b)*(z-y)/(c-b));
}
#endif
