/* Stand-in for Linux include/linux/math64.h: the 64-bit divisions
 * drm_fixed.h and si_dpm.c use, same semantics (libgcc does the work). */
#ifndef RADEON_DPM_SHIM_MATH64_H
#define RADEON_DPM_SHIM_MATH64_H
static inline u64 div_u64(u64 dividend, u32 divisor) { return dividend / divisor; }
static inline s64 div_s64(s64 dividend, s32 divisor) { return dividend / divisor; }
static inline u64 div64_u64(u64 dividend, u64 divisor) { return dividend / divisor; }
static inline s64 div64_s64(s64 dividend, s64 divisor) { return dividend / divisor; }
static inline u64 div64_u64_rem(u64 dividend, u64 divisor, u64 *remainder)
{ *remainder = dividend % divisor; return dividend / divisor; }
/* do_div(n, base): n = n / base, evaluates to the remainder (asm-generic/div64.h) */
#define do_div(n, base) ({ u32 __base = (base); u32 __rem; \
        __rem = (u32)((u64)(n) % __base); (n) = (u64)(n) / __base; __rem; })
#endif
