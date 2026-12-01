/*
 * radeon_log.c -- logging sink of the shell tool (stdout, or DebugPrintF).
 *
 * Not part of radeon.chip: vsnprintf/fputs are newlib functions, and the
 * chip must not pull in newlib (see docs/RADEON_PORT.md, "Chip build").
 * In the chip, DRAD() prints through IExec->DebugPrintF directly
 * (RADEON_CHIP in radeon_hw.h).
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "radeon/radeon_hw.h"

BOOL g_radeon_log_stdout = FALSE;

void radeon_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    /* Linux log-level prefix (SOH + digit, KERN_DEBUG in atom.c): drop */
    if (buf[0] == '\001' && buf[1] != '\0')
        memmove(buf, buf + 2, strlen(buf + 2) + 1);
    if (buf[0] == '\0')
        return;

    if (g_radeon_log_stdout) {
        fputs(buf, stdout);
    } else if (g_radeon_iexec) {
        g_radeon_iexec->DebugPrintF("%s", buf);
    }
}
