/* SPDX-License-Identifier: MIT */
#ifndef RADEON_DCE5_ROUTE_H
#define RADEON_DCE5_ROUTE_H
#include <exec/types.h>
/* Linux evergreen_reg.h, ni_reg.h; only direct DCE5 DIG0..5 registers. */
static inline uint32 radeon_dce5_dig_offset(unsigned n)
{
    static const uint32 o[6]={0,0xc00,0x9800,0xa400,0xb000,0xbc00};
    return n<6?o[n]:0xffffffffu;
}
/* Never disable an active, ambiguous, shared-PHY, DP or LVDS backend.
 * Only a confirmed single FE routed to another CRTC is a stale TMDS link.
 * Protect the selected backend's source mask even if the BIOS used an
 * unexpected mapping. Do not rely on ROM connector order. */
static inline BOOL radeon_dce5_stale_tmds(const uint32 fe[6],const uint32 be[6],const uint32 en[6],
                                         unsigned active,unsigned crtc,unsigned n)
{
    if(active>=6||n>=6||crtc>=4||n/2==active/2) return FALSE;
    if(fe[active]==0xffffffffu||be[active]==0xffffffffu||en[active]==0xffffffffu||
       be[n]==0xffffffffu||en[n]==0xffffffffu) return FALSE;
    unsigned mode=(be[n]>>16)&7u, src=(be[n]>>8)&0x3fu;
    unsigned keep=(be[active]>>8)&0x3fu;
    if ((be[n]|be[active])&(1u<<14)) return FALSE; /* unknown seventh source bit */
    if(!(fe[active]&(1u<<24))||(fe[active]&3u)!=crtc||!(en[active]&1u)||
       !(keep&(1u<<active))||!(en[n]&1u)||(mode!=2&&mode!=3)||
       !src||(src&(src-1))||(src&keep)) return FALSE;
    /* Both links of the selected UNIPHY are protected for dual link. */
    for(unsigned i=0;i<6;i++) if(src&(1u<<i)) {
        if(i/2==active/2||fe[i]==0xffffffffu||!(fe[i]&(1u<<24))||(fe[i]&3u)==crtc) return FALSE;
    }
    return TRUE;
}
#endif
