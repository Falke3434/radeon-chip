/*
 * radeon_mem.c -- memory helpers shared by radeon.chip and the shell tool,
 * plus the global exec interface pointer used by DRAD().
 * Only exec calls, no newlib.
 */
#include "radeon/radeon_hw.h"

struct ExecIFace *g_radeon_iexec = NULL;

void *radeon_kzalloc(size_t size)
{
    if (!g_radeon_iexec || !size)
        return NULL;
    return g_radeon_iexec->AllocVecTags((uint32)size,
        AVT_Type,           MEMF_SHARED,
        AVT_ClearWithValue, 0,
        TAG_DONE);
}

void radeon_kfree(void *p)
{
    if (p && g_radeon_iexec)
        g_radeon_iexec->FreeVec(p);
}
