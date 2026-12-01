/* Stand-in for Linux include/linux/wordpart.h */
#ifndef RADEON_DPM_SHIM_WORDPART_H
#define RADEON_DPM_SHIM_WORDPART_H
#define upper_32_bits(n) ((u32)(((n) >> 16) >> 16))
#define lower_32_bits(n) ((u32)((n) & 0xffffffff))
#endif
