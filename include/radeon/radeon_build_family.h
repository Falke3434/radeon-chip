/* Compile-time family selection for the chip only; probe stays universal. */
#ifndef RADEON_BUILD_FAMILY_H
#define RADEON_BUILD_FAMILY_H
#if defined(RADEON_BUILD_NI)
#define RAD_BUILD_NI 1
#define RAD_BUILD_SI 0
#define RAD_BUILD_NAME "NI"
#define RAD_BUILD_MODULE "radeon_ni.chip"
#define RAD_BUILD_BOARD "RadeonBoard_ni"
#elif defined(RADEON_BUILD_SI)
#define RAD_BUILD_NI 0
#define RAD_BUILD_SI 1
#define RAD_BUILD_NAME "SI"
#define RAD_BUILD_MODULE "radeon_si.chip"
#define RAD_BUILD_BOARD "RadeonBoard_si"
#elif defined(RADEON_BUILD_CIK)
#define RAD_BUILD_NI 0
#define RAD_BUILD_SI 0
#define RAD_BUILD_NAME "CIK"
#define RAD_BUILD_MODULE "radeon_cik.chip"
#define RAD_BUILD_BOARD "RadeonBoard_cik"
#else
#define RAD_BUILD_NI 1
#define RAD_BUILD_SI 1
#define RAD_BUILD_NAME "ALL"
#define RAD_BUILD_MODULE "radeon.chip"
#define RAD_BUILD_BOARD "RadeonBoard"
#endif
#endif
