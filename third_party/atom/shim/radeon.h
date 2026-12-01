/*
 * Stand-in for Linux drivers/gpu/drm/radeon/radeon.h.
 *
 * atom.c needs exactly one thing from it: struct radeon_device with a
 * "family" member (Linux CHIP_*), reached through
 * card_info->dev->dev_private.  It compares family against CHIP_RV515
 * (extra IIO read before each IIO write) and CHIP_R600 (fan-control table
 * after ASIC_Init on older chips).  radeon_atom_glue.c fills it in.
 */
#ifndef RADEON_SHIM_RADEON_H
#define RADEON_SHIM_RADEON_H

#include "radeon_family.h"

struct RadeonState;

struct radeon_device {
    enum radeon_family  family;
    struct RadeonState *rs;
};

#endif
