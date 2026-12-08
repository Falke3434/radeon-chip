#ifndef RADEON_NI_CLOCK_H
#define RADEON_NI_CLOCK_H
#include <stdint.h>
/* NI SPLL feedback divider: unsigned 26-bit field, 14 fractional bits.
 * Clock and reference use the same units. Floor, never round upward. */
static inline int radeon_ni_fbdiv(uint32_t clock, uint32_t ref,
                                  uint32_t refdiv, uint32_t post, uint32_t *out)
{
    uint64_t v;
    if (!out || !ref || !refdiv || refdiv > 64 || post > 127 || (clock && !post)) return 0;
    v = (uint64_t)clock * refdiv * post * 16384u / ref;
    if (v > 0x03ffffffu) return 0;
    *out = (uint32_t)v;
    return 1;
}
/* The legacy rv740 DLL table already saturates at code 15 for >=320
 * (data rate in units of 10 MHz). This is not the BIOS MC timing table. */
static inline int radeon_ni_gddr5_dll_saturated(uint32_t clock_10khz)
{
    return clock_10khz >= 80000u;
}
#endif
