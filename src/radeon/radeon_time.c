/*
 * radeon_time.c -- delays and a millisecond counter for atom.c and the
 * mode setting code (udelay/mdelay/msleep/jiffies, see
 * include/radeon/radeon_kpi.h).
 *
 * AmigaOS: the PowerPC time base (mftbu/mftb), its rate from
 * IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed).  No device has to be open,
 * so delays work everywhere: in HardwareInit (before timer.device exists)
 * and in any task that calls SetGC.  All waits are busy waits; the
 * longest ones (DP link training, panel power) are a few milliseconds.
 * radeon_time_open() must have succeeded before ATOM tables run: atom.c
 * aborts a table that loops for more than 5 s by watching jiffies, and
 * without a clock that guard would never fire.
 *
 * Host check build (RADEON_HOSTCHECK): clock_gettime/nanosleep.
 */
#include "radeon/radeon_hw.h"

BOOL radeon_time_open(struct ExecIFace *IExec);
void radeon_time_close(void);
unsigned long radeon_jiffies(void);
void radeon_udelay(unsigned long us);
uint64 radeon_ticks(void);                  /* free-running counter */
unsigned long radeon_tick_hz(void);         /* its frequency; 0 = none */
void radeon_mdelay(unsigned long ms);
void radeon_msleep(unsigned long ms);

#ifdef RADEON_HOSTCHECK

#include <time.h>

BOOL radeon_time_open(struct ExecIFace *IExec) { (void)IExec; return TRUE; }
void radeon_time_close(void) {}

static uint64 host_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64)ts.tv_sec * 1000000ULL + (uint64)ts.tv_nsec / 1000ULL;
}
unsigned long radeon_jiffies(void) { return (unsigned long)(host_us() / 1000ULL); }
void radeon_udelay(unsigned long us)
{
    uint64 end = host_us() + us;
    while (host_us() < end) { }
}
void radeon_mdelay(unsigned long ms) { radeon_udelay(ms * 1000UL); }
uint64 radeon_ticks(void) { return host_us(); }
unsigned long radeon_tick_hz(void) { return 1000000UL; }
void radeon_msleep(unsigned long ms)
{
    struct timespec ts = { (time_t)(ms / 1000UL), (long)(ms % 1000UL) * 1000000L };
    nanosleep(&ts, NULL);
}

#else /* AmigaOS */

#include <exec/exectags.h>

static uint64 t_freq;       /* time base ticks per second */

static inline uint64 tb_now(void)
{
    uint32 hi, lo, hi2;
    do {
        __asm__ __volatile__ ("mftbu %0" : "=r" (hi));
        __asm__ __volatile__ ("mftb %0"  : "=r" (lo));
        __asm__ __volatile__ ("mftbu %0" : "=r" (hi2));
    } while (hi != hi2);
    return ((uint64)hi << 32) | lo;
}

BOOL radeon_time_open(struct ExecIFace *IExec)
{
    if (t_freq) return TRUE;
    if (!IExec) return FALSE;

    uint64 speed = 0;
    IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, TAG_DONE);
    /* The autodoc gives a uint64 *.  Should an exec version store only 32
     * bits, they land in the upper half of the big-endian uint64. */
    if (speed > 0xFFFFFFFFULL && (speed & 0xFFFFFFFFULL) == 0)
        speed >>= 32;
    if (speed < 1000000ULL || speed > 4000000000ULL) {
        DRAD("time base rate %lu Hz not usable", (unsigned long)speed);
        return FALSE;
    }
    t_freq = speed;
    DRAD("time base: %lu Hz", (unsigned long)speed);
    return TRUE;
}

void radeon_time_close(void) {}

unsigned long radeon_jiffies(void)
{
    if (!t_freq) return 0;
    return (unsigned long)(tb_now() / (t_freq / 1000ULL));
}

uint64 radeon_ticks(void) { return tb_now(); }
unsigned long radeon_tick_hz(void) { return (unsigned long)t_freq; }

void radeon_udelay(unsigned long us)
{
    if (!t_freq) return;        /* not reached: ATOM needs radeon_time_open() */
    uint64 end = tb_now() + ((uint64)us * t_freq + 999999ULL) / 1000000ULL;
    while (tb_now() < end) { }
}

void radeon_mdelay(unsigned long ms)
{
    radeon_udelay(ms * 1000UL);
}

void radeon_msleep(unsigned long ms)
{
    radeon_udelay(ms * 1000UL);
}

#endif
