/*
 * radeon_bios_file.c -- load a VBIOS image from a file (shell tool only;
 * uses newlib stdio, so it is not part of radeon.chip).
 */
#include <stdio.h>
#include "radeon/radeon_hw.h"

BOOL radeon_bios_load(struct RadeonState *rs, const char *path)
{
    rs->bios_kind = RADEON_BIOS_NONE;

    if (!path) {
        DRAD("no ROM file given; PCI expansion ROM path is not implemented");
        return FALSE;
    }

    FILE *f = fopen(path, "rb");
    if (!f) { DRAD("cannot open ROM file '%s'", path); return FALSE; }

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0x50 || len > 1024 * 1024) {
        DRAD("ROM file size %ld out of range", len);
        fclose(f);
        return FALSE;
    }

    uint8 *buf = (uint8 *)radeon_kzalloc((size_t)len);
    if (!buf) { fclose(f); return FALSE; }

    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) {
        DRAD("short read on ROM file");
        radeon_kfree(buf);
        return FALSE;
    }

    rs->rom = buf;
    rs->rom_size = (uint32)len;
    rs->rom_from_file = TRUE;
    rs->bios_kind = radeon_bios_validate(buf, (uint32)len);
    DRAD("ROM '%s': %lu bytes, kind=%s", path, (unsigned long)len,
         rs->bios_kind == RADEON_BIOS_ATOM ? "ATOM" :
         rs->bios_kind == RADEON_BIOS_NOT_ATOM ? "valid PC ROM, no ATOM" :
         rs->bios_kind == RADEON_BIOS_NOT_X86 ? "not an x86 image (e.g. Open Firmware/Mac)" :
         "invalid");
    return rs->bios_kind == RADEON_BIOS_ATOM || rs->bios_kind == RADEON_BIOS_NOT_ATOM;
}
