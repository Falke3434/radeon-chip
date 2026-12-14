/* SPDX-License-Identifier: MIT */
#ifndef MESA_OS4_RM_TOPOLOGY_NATIVE_H
#define MESA_OS4_RM_TOPOLOGY_NATIVE_H
#include <exec/nodes.h>
#include "rm_topology.h"
/* Separate Exec resource; never extend the original RM v1 vector table. */
struct RMTopoResource {
    struct Node node;
    uint32_t magic, version, size;
    RMTopoQuery query;
};
#if __SIZEOF_POINTER__ == 4 /* PPC32 wire layout; host tests use native pointers */
_Static_assert(offsetof(struct RMTopoResource,magic)==16,"native Node ABI");
_Static_assert(offsetof(struct RMTopoResource,query)==28,"native query ABI");
_Static_assert(sizeof(struct RMTopoResource)==32,"native resource ABI");
#endif
#endif
