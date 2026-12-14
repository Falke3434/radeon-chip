/* SPDX-License-Identifier: MIT */
#ifndef MESA_OS4_RM_HEAPS_NATIVE_H
#define MESA_OS4_RM_HEAPS_NATIVE_H
#include <exec/nodes.h>
#include "rm_heaps.h"
/* Separate Exec resource; never extend the original RM v1 vector table. */
struct RMHeapResource {
    struct Node node;
    uint32_t magic, version, size;
    RMHeapsQuery query;
};
#if __SIZEOF_POINTER__ == 4 /* PPC32 wire layout; host tests use native pointers */
_Static_assert(offsetof(struct RMHeapResource,magic)==16,"native Node ABI");
_Static_assert(offsetof(struct RMHeapResource,query)==28,"native query ABI");
_Static_assert(sizeof(struct RMHeapResource)==32,"native resource ABI");
#endif
#endif
