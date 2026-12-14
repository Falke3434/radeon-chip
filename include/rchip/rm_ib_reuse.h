/* SPDX-License-Identifier: MIT */
#ifndef RCHIP_RM_IB_REUSE_H
#define RCHIP_RM_IB_REUSE_H
#include <stdint.h>
/* RM v1 has no explicit retire-IB call. A completed token does not imply
 * that the client has retired its descriptor/address. Keep the three newest
 * accepted submissions out of the free pool, so a four-deep FIFO can obtain
 * a new IB even when the GPU completes before its client polls. A fence is
 * still mandatory for reuse. 64-bit unsigned age works across wrap. */
static inline int rchip_rm_ib_reusable(int busy,int submitted,int done,
                                      uint64_t latest,uint64_t serial,unsigned depth)
{
    return !busy && (!submitted || (done && depth && latest-serial >= depth-1u));
}
#endif
