/* SPDX-License-Identifier: MIT */
#ifndef RADEON_MODULE_H
#define RADEON_MODULE_H
#include "radeon/radeon_hw.h"
#include "radeon/radeon_build_family.h"

/* The PCI scan is identical in each resident: first supported display GPU.
 * A specialised module has exclusive ownership of its family; an optional
 * ALL module may only claim it when the specialised resident is absent. */
static inline const char *radeon_family_module(enum RadeonFamily family)
{
    switch (family) {
    case RADEON_FAMILY_NI: return "radeon_ni.chip";
    case RADEON_FAMILY_SI: return "radeon_si.chip";
    case RADEON_FAMILY_CIK: return "radeon_cik.chip";
    default: return NULL;
    }
}
static inline BOOL radeon_module_claims(enum RadeonFamily family, BOOL specialised_present)
{
#if defined(RADEON_BUILD_NI)
    (void)specialised_present;
    return family == RADEON_FAMILY_NI;
#elif defined(RADEON_BUILD_SI)
    (void)specialised_present;
    return family == RADEON_FAMILY_SI;
#elif defined(RADEON_BUILD_CIK)
    (void)specialised_present;
    return family == RADEON_FAMILY_CIK;
#else
    return family != RADEON_FAMILY_UNKNOWN && !specialised_present;
#endif
}
#endif
