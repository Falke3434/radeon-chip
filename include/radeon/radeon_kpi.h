/*
 * radeon_kpi.h -- minimal "Linux kernel interface" surface for Linux's
 * AtomBIOS interpreter (third_party/atom/atom.c, from
 * drivers/gpu/drm/radeon/).
 *
 * The Makefile force-includes this header in front of atom.c, so the
 * Linux headers atom.c asks for (linux/..., drm/..., radeon.h) can stay
 * empty stand-ins under third_party/atom/shim/.  The symbol list below is
 * exactly what atom.c, atom.h, atom-types.h, atombios.h, ObjectID.h and
 * pptable.h use (checked by grep and by compiling atom.c with
 * `make -f Makefile.radeon hostcheck ATOM=1`).
 */
#ifndef RADEON_KPI_H
#define RADEON_KPI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include "radeon/radeon_hw.h"

/* ---- Name clash with the AmigaOS SDK ---------------------------------
 * Linux atom-types.h declares   typedef uint32_t ULONG;   (and USHORT,
 * UCHAR).  The SDK's exec/types.h (pulled in through radeon_hw.h above)
 * already has ULONG as uint32 = unsigned long, a different type than
 * uint32_t = unsigned int, so the second typedef is an error.  Both are 32
 * bits wide.  The macros below give the AtomBIOS headers their own names
 * for these three types; everything from atom.c, atombios.h, ObjectID.h
 * and pptable.h then uses atom_ULONG etc., the SDK keeps its ULONG.
 * Consequence: no AmigaOS header may be included after this file in the
 * same translation unit (atom.c and radeon_atom_glue.c respect that). */
#define ULONG  atom_ULONG
#define USHORT atom_USHORT
#define UCHAR  atom_UCHAR

typedef uint8_t  u8;   typedef uint16_t u16;
typedef uint32_t u32;  typedef uint64_t u64;
typedef int8_t   s8;   typedef int16_t  s16;
typedef int32_t  s32;  typedef int64_t  s64;
typedef uint16_t __le16;  typedef uint32_t __le32;

/* ---- Byte order -------------------------------------------------------
 * atom-types.h decides ATOM_BIG_ENDIAN from the kernel macro __BIG_ENDIAN.
 * Outside the kernel that macro is unreliable: glibc defines __BIG_ENDIAN
 * as the constant 4321 on every target (it is a byte-order *name* there,
 * not a "this target is big-endian" flag), which would select the
 * big-endian bitfield layouts of atombios.h on a little-endian host.  The
 * AmigaOS newlib headers were not checked, so they are not relied on
 * either.
 * Decide it here from the compiler instead; atom-types.h keeps a value
 * that is already set. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define ATOM_BIG_ENDIAN 1
#define cpu_to_le16(x) ((__le16)__builtin_bswap16((uint16_t)(x)))
#define cpu_to_le32(x) ((__le32)__builtin_bswap32((uint32_t)(x)))
#define le16_to_cpu(x) ((u16)__builtin_bswap16((uint16_t)(x)))
#define le32_to_cpu(x) ((u32)__builtin_bswap32((uint32_t)(x)))
#elif defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define ATOM_BIG_ENDIAN 0
#define cpu_to_le16(x) ((__le16)(x))
#define cpu_to_le32(x) ((__le32)(x))
#define le16_to_cpu(x) ((u16)(x))
#define le32_to_cpu(x) ((u32)(x))
#else
#error "radeon_kpi.h: compiler does not report the byte order"
#endif

/* atom.c reads PS (parameter space) dwords that it stored with
 * cpu_to_le32(); the ROM itself is read byte-wise (CU8/CU16/CU32). */
static inline u32 get_unaligned_le32(const void *p)
{ const u8 *b = (const u8 *)p;
  return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24); }

/* pptable.h marks flexible arrays with the kernel's bounds annotation;
 * it has no effect on layout. */
#ifndef __counted_by
#define __counted_by(member)
#endif

/* ---- Logging ---------------------------------------------------------- */
/* As in Linux (include/linux/kern_levels.h): SOH + level digit.  atom.c
 * prints it alone as printk(KERN_DEBUG) (only with atom_debug set);
 * radeon_log() drops the prefix. */
#define KERN_DEBUG "\0017"
#ifdef RADEON_CHIP
#define RADEON_ATOM_LOG(...) do { if (g_radeon_iexec) \
        g_radeon_iexec->DebugPrintF(__VA_ARGS__); } while (0)
#else
#define RADEON_ATOM_LOG(...) radeon_log(__VA_ARGS__)
#endif
#ifdef RADEON_CHIP
#define RADEON_ATOM_PREFIX "[" RAD_BUILD_MODULE "] [atom] "
#else
#define RADEON_ATOM_PREFIX "[atom] "
#endif
#define DRM_ERROR(fmt, ...)  RADEON_ATOM_LOG(RADEON_ATOM_PREFIX "ERROR " fmt, ##__VA_ARGS__)
#define DRM_INFO(fmt, ...)   RADEON_ATOM_LOG(RADEON_ATOM_PREFIX fmt, ##__VA_ARGS__)
#define DRM_DEBUG(fmt, ...)  do {} while (0)
#define pr_info(fmt, ...)    RADEON_ATOM_LOG(RADEON_ATOM_PREFIX fmt, ##__VA_ARGS__)
#define printk(...)          RADEON_ATOM_LOG(__VA_ARGS__)

/* atom.c: SDEBUG(..."taken: %s", str_yes_no(execute)) */
static inline const char *str_yes_no(bool v) { return v ? "yes" : "no"; }

/* ---- Allocation (zeroed, MEMF_SHARED like the rest of the chip) ------- */
#define GFP_KERNEL 0
/* Linux errno values used by atom.c (returned negated).  Kept if the C
 * library already defines them. */
#ifndef EINVAL
#define EINVAL     22
#endif
#ifndef ENOMEM
#define ENOMEM     12
#endif
/* Linux include/linux/slab.h: kzalloc(0) returns ZERO_SIZE_PTR, a non-NULL
 * pointer that is never dereferenced, and kfree() ignores it.
 * radeon_kzalloc(0) returns NULL, which the Linux code reads as -ENOMEM
 * (0.60: r600_parse_extended_power_table() failed on a PowerPlay table
 * with 0 entries, si_dpm_init() stopped without a boot state and
 * si_dpm_enable() crashed on it).  So the Linux code gets the Linux rule. */
#define ZERO_SIZE_PTR            ((void *)16)
#define ZERO_OR_NULL_PTR(x)      ((unsigned long)(x) <= (unsigned long)ZERO_SIZE_PTR)
void *radeon_kzalloc(size_t size);
void  radeon_kfree(void *p);
static inline void *radeon_kzalloc_lx(size_t size)
{ return size ? radeon_kzalloc(size) : ZERO_SIZE_PTR; }
static inline void radeon_kfree_lx(const void *p)
{ if (!ZERO_OR_NULL_PTR(p)) radeon_kfree((void *)p); }
#define kzalloc(size, gfp)       radeon_kzalloc_lx(size)
#define kzalloc_obj(type)        ((type *)radeon_kzalloc_lx(sizeof(type)))
#define kcalloc(n, size, gfp)    radeon_kzalloc_lx((size_t)(n) * (size_t)(size))
#define kfree(p)                 radeon_kfree_lx(p)

/* ---- Locking -----------------------------------------------------------
 * Bring-up is single-threaded (ATOM runs from the init path / the probe
 * tool only), so these are no-ops.  Before atom_execute_table() is called
 * from more than one task (mode switch vs. flush task in the chip), turn
 * them into ASOT_MUTEX objects. */
struct mutex { int dummy; };
#define mutex_init(m)    do { (void)(m); } while (0)
#define mutex_lock(m)    do { (void)(m); } while (0)
#define mutex_unlock(m)  do { (void)(m); } while (0)

/* ---- Time (src/radeon/radeon_time.c) -----------------------------------
 * jiffies run at HZ = 1000, so jiffies_to_msecs() is the identity.  atom.c
 * uses them only for its "stuck in a loop for more than 5 s" guard. */
unsigned long radeon_jiffies(void);
void radeon_udelay(unsigned long us);
void radeon_mdelay(unsigned long ms);
void radeon_msleep(unsigned long ms);
#define jiffies               radeon_jiffies()
#define jiffies_to_msecs(j)   ((unsigned int)(j))
#define time_after(a, b)      ((long)((b) - (a)) < 0)
#define udelay(us)            radeon_udelay(us)
#define mdelay(ms)            radeon_mdelay(ms)
#define msleep(ms)            radeon_msleep(ms)
/* TRUE: delays in ms may sleep (msleep) instead of spinning (mdelay). */
static inline bool drm_can_sleep(void) { return true; }

/* ---- Device ---------------------------------------------------------- */
/* card_info->dev->dev_private points at a struct radeon_device (shim
 * radeon.h); atom.c only reads ->family from it. */
struct drm_device { void *dev_private; };

#endif /* RADEON_KPI_H */
