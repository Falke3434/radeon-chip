/* SPDX-License-Identifier: MIT */
#ifndef RCHIP_RM_GTT_POOL_H
#define RCHIP_RM_GTT_POOL_H
#include <stdint.h>
#include <stdbool.h>
/* Pool of freed GTT (heap 2) blocks, after Linux ttm_pool: a block the GPU
 * is done with keeps its locked memory and its started DMA and is handed
 * out again for the next buffer of the same size.  Only the GART entries
 * are given back.  Bounded; the oldest blocks leave first. */
#define RM_GTT_POOL_MAX_BYTES  (64u << 20)
#define RM_GTT_POOL_MAX_BLOCKS 64u

/* a block of this size may enter the pool at all */
static inline bool rm_gtt_pool_eligible(uint32_t bytes)
{
    return bytes && !(bytes & 4095u) && bytes <= RM_GTT_POOL_MAX_BYTES;
}

/* the oldest block must leave before a block of "bytes" can enter */
static inline bool rm_gtt_pool_must_evict(uint32_t bytes, uint32_t pooled_bytes, uint32_t pooled_blocks)
{
    return pooled_blocks && (pooled_blocks >= RM_GTT_POOL_MAX_BLOCKS ||
                             pooled_bytes > RM_GTT_POOL_MAX_BYTES - bytes);
}

/* a pooled block serves a request: same page count only, so the buffer's
 * size, its GART range and the DMA range given back stay identical */
static inline bool rm_gtt_pool_fits(uint32_t block_bytes, uint32_t want_bytes)
{
    return block_bytes == want_bytes;
}
#endif
