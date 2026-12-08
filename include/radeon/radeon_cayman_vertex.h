/* SPDX-License-Identifier: MIT */
#ifndef RADEON_CAYMAN_VERTEX_H
#define RADEON_CAYMAN_VERTEX_H
#include "radeon/radeon_hw.h"
/* Same x,y,s,t affine coordinates as the SI tri_get path. Reject NaNs,
 * infinities and unbounded values before submitting any part of a list. */
static inline BOOL radeon_ni_vertex_valid(const float *v)
{
    for(unsigned i=0;i<12;i++) if(!(v[i]>=-8192.0f && v[i]<=8192.0f)) return FALSE;
    return TRUE;
}
/* At pixel centres, unit axis permutations with integral translations
 * sample exactly one texel. This preserves filtered premultiplied semantics
 * without a preparation pass (including reflected/90-degree rotated quads).
 * Require exact equality, not a tolerance that changes the filter. */
static inline BOOL radeon_ni_vertex_point(const float *v)
{
    if(!radeon_ni_vertex_valid(v)) return FALSE;
    for(unsigned swap=0;swap<2;swap++) for(int a=-1;a<=1;a+=2) for(int b=-1;b<=1;b+=2) {
        float x=v[2]-a*v[swap], y=v[3]-b*v[1-swap];
        if(x!=(float)(int)x || y!=(float)(int)y) continue;
        if(v[6]==a*v[4+swap]+x && v[10]==a*v[8+swap]+x &&
           v[7]==b*v[5-swap]+y && v[11]==b*v[9-swap]+y) return TRUE;
    }
    return FALSE;
}
/* A filter of straight-alpha texels is not equivalent to a filter of
 * premultiplied texels. Override-to-one is the sole general exception. */
static inline BOOL radeon_ni_vertex_premult(const struct RadeonNIVertexDraw *p)
{ return p->bil && (!p->override_alpha || p->alpha!=1.0f); }
static inline unsigned radeon_ni_vertex_temp_planes(const struct RadeonNIVertexDraw *p)
{ return (p->alpha!=1.0f?1u:0u)+(radeon_ni_vertex_premult(p)?1u:0u); }
static inline BOOL radeon_ni_vertex_needs_temp(const struct RadeonNIVertexDraw *p)
{ return radeon_ni_vertex_temp_planes(p)!=0; }
/* Preserve legacy bits 0..7, append the other Porter-Duff operators. */
static inline unsigned radeon_ni_vertex_op(unsigned group)
{
    static const uint8 ops[13]={3,12,0,1,2,4,5,6,7,8,9,10,11};
    return group<13?ops[group]:15;
}
static inline uint64 radeon_ni_vertex_mode(const struct RadeonNIVertexDraw *p)
{
    for(unsigned group=0;group<13;group++)
        if(radeon_ni_vertex_op(group)==p->op)
            return 1ULL<<(group*4+(p->bil?2u:0u)+(p->override_alpha?1u:0u));
    return 0;
}
#endif
