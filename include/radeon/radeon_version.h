/* SPDX-License-Identifier: MIT */
/* Public release version shared by all chip modules and tools.
 * Info block and RM API versions are separate compatibility numbers. */
#ifndef RADEON_VERSION_H
#define RADEON_VERSION_H
#define RADEON_RELEASE_MAJOR 0
#define RADEON_RELEASE_MINOR 64
#define RADEON_VERSION_STR_INNER(n) #n
#define RADEON_VERSION_STR(n) RADEON_VERSION_STR_INNER(n)
#define RADEON_RELEASE_TEXT  RADEON_VERSION_STR(RADEON_RELEASE_MAJOR) "." RADEON_VERSION_STR(RADEON_RELEASE_MINOR)
#define RADEON_RELEASE_DATE  "04.12.2026"
#endif
