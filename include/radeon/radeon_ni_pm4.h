/* SPDX-License-Identifier: MIT */
#ifndef RADEON_NI_PM4_H
#define RADEON_NI_PM4_H
#include "radeon/radeon_hw.h"
/* evergreen_cs.c PACKET3_MEM_WRITE validates an aligned 8-byte destination
 * and clears every high-address control bit. evergreen_ring_ib_execute
 * uses bit 18 for its single 32-bit next-rptr save. Do not mix the forms. */
static inline BOOL radeon_ni_mem_write_pair(volatile uint32 *p, uint64 addr,
                                            uint32 lo, uint32 hi)
{
    if (!p || (addr & 7u) || addr > (1ULL<<40)-8) return FALSE;
    p[0]=0xc0033d00u; p[1]=(uint32)addr; p[2]=(uint32)(addr>>32);
    p[3]=lo; p[4]=hi;
    return TRUE;
}
#endif
