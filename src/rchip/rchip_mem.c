/* SPDX-License-Identifier: MIT */
/*
 * rchip_mem.c -- radeon.chip card memory (BoardInfo AllocCardMem /
 * FreeCardMem).
 *
 * Card memory is the CPU-visible part of VRAM from offset 0 up to the
 * reserved block (rchip_init.c).  What the Radeon needs from it:
 *
 *   - Every block may become a scanout surface or a cursor/DMA target,
 *     and the display engine takes surface addresses in 256-byte units:
 *     blocks start and end on RCHIP_MEM_ALIGN (256) boundaries.  Row
 *     pitches are 256-byte multiples too (rchip_p96.c), so a screen
 *     bitmap is always scanned out without offset tricks.
 *   - The DMA engine works on dword-aligned addresses: covered.
 *   - The engine may still be working on a block when Picasso96 frees
 *     it: FreeCardMem waits for the engine first.
 *
 * The heap is one sorted table of blocks that together cover the whole
 * card memory (used and free); allocation is first fit, a freed block
 * merges with free neighbours.  The table is protected by a mutex:
 * graphics.library calls in from several tasks.
 *
 * Later, VRAM beyond the 256 MB aperture (not CPU-visible) becomes a
 * second heap for AllocCardMem(visible = FALSE); until then every block
 * is CPU-visible.
 */

#include "rchip/rchip.h"

#define MEM_MAX_BLOCKS  2048
#ifndef CAYMAN_MEM_TRACE
#define CAYMAN_MEM_TRACE 0
#endif

struct mem_block {
    uint32 off;
    uint32 size;
    uint32 used;
};

static struct mem_block blocks[MEM_MAX_BLOCKS];
static int    n_blocks;
static uint32 mem_used;
static APTR   mem_mutex;

void rchip_mem_forget(void)
{
    mem_mutex = NULL;
    n_blocks = 0;
    mem_used = 0;
}

static void mem_lock(struct RChip *rc)
{
    if (mem_mutex) rc->IExec->MutexObtain(mem_mutex);
}

static void mem_unlock(struct RChip *rc)
{
    if (mem_mutex) rc->IExec->MutexRelease(mem_mutex);
}

static void block_remove(int i)
{
    for (int j = i; j < n_blocks - 1; j++)
        blocks[j] = blocks[j + 1];
    n_blocks--;
}

static BOOL block_insert(int i, uint32 off, uint32 size, uint32 used)
{
    if (n_blocks >= MEM_MAX_BLOCKS)
        return FALSE;
    for (int j = n_blocks; j > i; j--)
        blocks[j] = blocks[j - 1];
    blocks[i].off  = off;
    blocks[i].size = size;
    blocks[i].used = used;
    n_blocks++;
    return TRUE;
}

static uint32 largest_free(void)
{
    uint32 m = 0;
    for (int i = 0; i < n_blocks; i++)
        if (!blocks[i].used && blocks[i].size > m)
            m = blocks[i].size;
    return m;
}

BOOL rchip_mem_init(struct RChip *rc)
{
    n_blocks = 0;
    mem_used = 0;
    if (rc->mem_size < RCHIP_MEM_ALIGN)
        return FALSE;
    rc->mem_size &= ~(uint32)(RCHIP_MEM_ALIGN - 1);
    block_insert(0, 0, rc->mem_size, FALSE);
    mem_mutex = rc->IExec->AllocSysObjectTags(ASOT_MUTEX,
        ASOMUTEX_Recursive, FALSE, TAG_END);
    if (!mem_mutex) {
        n_blocks=0;
        DCHIP("mem: no mutex -- refusing unprotected card memory allocator");
        return FALSE;
    }
    DCHIP("mem: %lu KB card memory, blocks aligned to %u bytes",
          (unsigned long)(rc->mem_size >> 10), (unsigned)RCHIP_MEM_ALIGN);
    return TRUE;
}

void rchip_mem_exit(struct RChip *rc)
{
    if (mem_mutex) {
        rc->IExec->FreeSysObject(ASOT_MUTEX, mem_mutex);
        mem_mutex = NULL;
    }
    n_blocks = 0;
}

BOOL rchip_mem_offset(const struct RChip *rc, const void *mem, uint32 *off)
{
    const UBYTE *p = (const UBYTE *)mem;
    if (!rc || !rc->vram_cpu || p < rc->vram_cpu || p >= rc->vram_cpu + rc->mem_size)
        return FALSE;
    *off = (uint32)(p - rc->vram_cpu);
    return TRUE;
}

/* Search the live allocation, not just the PCI aperture. Interior
 * RenderInfo addresses are legitimate, crossing a block boundary is not. */
BOOL rchip_mem_contains(struct RChip *rc,uint64 off,uint64 bytes)
{
    BOOL ok=FALSE;
    if(!rc || !bytes || off>=rc->mem_size || bytes>rc->mem_size-off) return FALSE;
    mem_lock(rc);
    int lo=0, hi=n_blocks-1;
    while(lo<=hi) {
        int i=(lo+hi)/2;
        const struct mem_block *b=&blocks[i];
        if(off<b->off) hi=i-1;
        else if(off>=(uint64)b->off+b->size) lo=i+1;
        else { ok=b->used && bytes<=(uint64)b->off+b->size-off; break; }
    }
    mem_unlock(rc);
    return ok;
}
static APTR rchip_AllocCardMem(struct BoardInfo *bi, ULONG size, BOOL visible, BOOL display)
{
    struct RChip *rc = g_rchip;
    APTR result = NULL;
    (void)bi; (void)visible; (void)display;

    if (!rc || !n_blocks || size>rc->mem_size || (uint32)size>0xffffffffu-(RCHIP_MEM_ALIGN-1))
        return NULL;
    uint32 need = ((uint32)size + RCHIP_MEM_ALIGN - 1) & ~(uint32)(RCHIP_MEM_ALIGN - 1);
    if (need == 0)
        need = RCHIP_MEM_ALIGN;

    mem_lock(rc);
    for (int i = 0; i < n_blocks; i++) {
        struct mem_block *b = &blocks[i];
        if (b->used || b->size < need)
            continue;
        if (b->size > need) {
            /* split: the used part first, the rest stays free */
            if (!block_insert(i + 1, b->off + need, b->size - need, FALSE)) {
                /* table full: hand out the whole block */
                need = b->size;
            } else {
                b = &blocks[i];
                b->size = need;
            }
        }
        b->used = TRUE;
        mem_used += b->size;
        result = (APTR)(rc->vram_cpu + b->off);
        break;
    }
    uint32 lf = result ? 0 : largest_free();
    int nb = n_blocks;
    uint32 used=mem_used;
    mem_unlock(rc);
    if(CAYMAN_MEM_TRACE && rc->rs.chip==CHIP_CAYMAN && result)
        DCHIP("memtrace: alloc %p requested %lu reserved %lu used %lu blocks %d visible %u display %u",result,
              (unsigned long)size,(unsigned long)need,(unsigned long)used,nb,(unsigned)visible,(unsigned)display);

    if (!result)
        DCHIP("mem: AllocCardMem(%lu) failed -- %lu KB used, largest free block %lu KB, %d blocks",
              (unsigned long)size, (unsigned long)(mem_used >> 10),
              (unsigned long)(lf >> 10), nb);
    return result;
}

static BOOL rchip_FreeCardMem(struct BoardInfo *bi, APTR mem)
{
    struct RChip *rc = g_rchip;
    uint32 off;
    BOOL found = FALSE;
    (void)bi;

    if (!rc || !rchip_mem_offset(rc, mem, &off))
        return FALSE;
    /* Lock order is accel -> allocator. Do not return the block to
     * the free list on a failed fence, or let another submit intervene. */
    if(rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    if(!rchip_accel_idle_checked_locked(rc)) {
        if(rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        DCHIP("mem: FreeCardMem(%p) retained (GPU completion not confirmed)",mem);
        return FALSE;
    }
    mem_lock(rc);
    /* blocks are sorted by offset: binary search */
    int lo = 0, hi = n_blocks - 1;
    while (lo <= hi) {
        int i = (lo + hi) / 2;
        if (blocks[i].off < off)      lo = i + 1;
        else if (blocks[i].off > off) hi = i - 1;
        else {
            if (blocks[i].used) {
                blocks[i].used = FALSE;
                mem_used -= blocks[i].size;
                if (i + 1 < n_blocks && !blocks[i + 1].used) {
                    blocks[i].size += blocks[i + 1].size;
                    block_remove(i + 1);
                }
                if (i > 0 && !blocks[i - 1].used) {
                    blocks[i - 1].size += blocks[i].size;
                    block_remove(i);
                }
                found = TRUE;
            }
            break;
        }
    }
    uint32 used=mem_used; int nb=n_blocks;
    mem_unlock(rc);
    if(rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    if(CAYMAN_MEM_TRACE && rc->rs.chip==CHIP_CAYMAN)
        DCHIP("memtrace: free %p result %u used %lu blocks %d",mem,(unsigned)found,(unsigned long)used,nb);

    if (!found)
        DCHIP("mem: FreeCardMem(%p): not an allocated block", mem);
    return found;
}

/* AllocBitMap / FreeBitMap / GetBitMapAttr stay NULL: graphics.library
 * manages the bitmaps itself and takes their memory from AllocCardMem. */
void rchip_mem_fill_vtable(struct BoardInfo *bi)
{
    bi->AllocCardMem = rchip_AllocCardMem;
    bi->FreeCardMem  = rchip_FreeCardMem;
}
