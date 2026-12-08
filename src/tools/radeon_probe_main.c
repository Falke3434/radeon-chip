/*
 * radeon_probe -- shell tool for bring-up stage 0 of the Radeon chip
 * driver.  Finds the first ATI/AMD display device, prints BARs, reads the
 * VRAM size and posted state, loads a ROM dump and parses it.
 *
 * Usage:
 *   radeon_probe [-d <hex device id>] [-c <chip>] [-r <rom file>]
 *                [--post] [--force-post]
 *
 *   -d  pick the ATI device with this PCI device ID (default: first one)
 *   -c  Linux chip name (verde, oland, tahiti, bonaire, ...) for an ID
 *       that is not in the table
 *   --post        run the ATOM ASIC_Init table if the card is NOT posted.
 *                 THIS WRITES TO THE GPU.  Needs a build with atom.c
 *                 (make -f Makefile.radeon ATOM=1).
 *   --watch [s]   sample GPU busy state and the CP/DMA ring pointers once
 *                 per second for s seconds (default 10), while you use the
 *                 Workbench: shows how much the running driver uses the GPU
 *   --bench       measure how fast the CPU reads VRAM (and, for comparison,
 *                 system RAM); read-only, also in shared mode.  Run it under
 *                 each driver: it shows what the cache mapping is worth.
 *   --gfx         report what graphics.library does on the board and who
 *                 does the work (driver or CPU): board data, composite
 *                 capability per operator (COMPFLAG_HardwareOnly), composite
 *                 and 2D speeds.  Touches neither the card nor PCI, so it
 *                 runs under any driver: run it once per driver and compare.
 *                 Needs a running RTG Workbench (src/tools/radeon_gfx.c).
 *   --regs        compare the GPU registers with the Linux amdgpu "golden
 *                 registers" (CB_HW_CONTROL, DB_DEBUG, TCP_CHAN_STEER ...)
 *                 and print same/DIFFERENT per register.  Read-only, also
 *                 in shared mode: run it under each driver.
 *   --hw          hardware report, read-only: engine clock (decoded from the
 *                 SPLL registers), memory-PLL fields, power state, GPU
 *                 temperature, fan, memory type/bus width, the tiling table
 *                 against Linux, the PCI Express link.  Only direct register
 *                 reads: no indirect access, no ATOM execution, no waiting.
 *   --all         everything at once: --regs --hw --bench --watch 5, and
 *                 then --gfx (needs a running RTG Workbench; skipped with a
 *                 note otherwise).  One run, one output file.
 *   --force-post  run ASIC_Init even if the card looks posted.  Linux does
 *                 this for Bonaire and newer inside a virtual machine
 *                 (radeon_card_posted()), i.e. for PCI passthrough.
 *
 * A free card is taken exclusively.  A card that another driver (a loaded
 * RadeonHD.chip / RadeonRX.chip) already holds is probed in shared mode:
 * same report, but strictly read-only -- no lock, no PCI config writes, no
 * register writes, no indirect register accesses; --post is refused.
 *
 * Exit codes: 0 ok, 5 probe failed, 10 bad arguments.
 */
#include <proto/exec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "radeon/radeon_hw.h"
#include "radeon/radeon_version.h"

static const char vers[] __attribute__((used)) =
    "$VER: radeon_probe " RADEON_RELEASE_TEXT " (" RADEON_RELEASE_DATE ")";

#ifndef RADEON_HOSTCHECK
int radeon_gfx_report(void);
#endif

static enum radeon_family parse_chip(const char *s)
{
    for (int c = 0; c < CHIP_LAST; c++)
        if (!strcmp(s, radeon_chip_name((enum radeon_family)c)))
            return (enum radeon_family)c;
    return CHIP_LAST;
}

static void usage(void)
{
    printf("usage: radeon_probe [-d hexid] [-c chip] [-r romfile] "
           "[--post] [--force-post] [--bench] [--watch [seconds]] [--gfx] [--regs] [--hw] [--all]\n");
}

int main(int argc, char **argv)
{
    uint16 want = 0;
    const char *rom = NULL;
    enum radeon_family chip = CHIP_LAST;
    BOOL do_post = FALSE, force_post = FALSE, bench = FALSE, gfx = FALSE, regs = FALSE, hw = FALSE, all = FALSE;
    unsigned watch = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc)      want = (uint16)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "-r") && i + 1 < argc) rom = argv[++i];
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
            chip = parse_chip(argv[++i]);
            if (chip == CHIP_LAST || radeon_family_of_chip(chip) == RADEON_FAMILY_UNKNOWN) {
                printf("unknown or unsupported chip '%s'\n", argv[i]);
                return 10;
            }
        }
        else if (!strcmp(argv[i], "--bench"))      bench = TRUE;
        else if (!strcmp(argv[i], "--gfx"))        gfx = TRUE;
        else if (!strcmp(argv[i], "--regs"))       regs = TRUE;
        else if (!strcmp(argv[i], "--hw"))         hw = TRUE;
        else if (!strcmp(argv[i], "--all"))        all = TRUE;
        else if (!strcmp(argv[i], "--watch")) {
            watch = 10;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                watch = (unsigned)strtoul(argv[++i], NULL, 10);
            if (watch > 600) watch = 600;
        }
        else if (!strcmp(argv[i], "--post"))       do_post = TRUE;
        else if (!strcmp(argv[i], "--force-post")) do_post = force_post = TRUE;
        else { usage(); return 10; }
    }

    if (all) {
        regs = hw = bench = TRUE;
        if (!watch) watch = 5;
    }
#ifndef RADEON_HOSTCHECK
    if (gfx)
        return radeon_gfx_report();     /* graphics.library only, no card access */
#else
    (void)gfx;
#endif

    struct RadeonState rs;
    memset(&rs, 0, sizeof(rs));
    rs.IExec = IExec;
    rs.force_post = force_post;
    rs.bench = bench;
    rs.watch_s = watch;
    rs.regs_check = regs;
    rs.report_hw = hw;
    g_radeon_iexec = IExec;
    g_radeon_log_stdout = TRUE;

    if (!radeon_hw_probe(&rs, want, rom, chip)) {
        printf("probe failed\n");
        radeon_atom_teardown(&rs);
        radeon_bios_free(&rs);
        radeon_pci_close(&rs);
        return 5;
    }

    if (rs.shared)
        printf("mode: shared (card in use by another driver), read-only\n");
    else
        printf("mode: exclusive\n");
    radeon_pci_audio_report(&rs, NULL);       /* 0.62: HD Audio function, read only */

    if (do_post) {
        if (rs.shared)
            printf("--post: card is in use by another driver, not running ASIC_Init\n");
        else if (!rs.atom)
            printf("--post: no parsed ATOM context (ROM file given? ATOM=1 build?)\n");
        else if (rs.regs_dead)
            printf("--post: register BAR does not answer, not running ASIC_Init\n");
        else if (rs.posted && !rs.force_post)
            printf("--post: card already looks posted, not running ASIC_Init "
                   "(use --force-post to run it anyway)\n");
        else if (radeon_atom_asic_init(&rs)) {
            radeon_card_posted(&rs);
            radeon_read_vram_size(&rs);
            printf("after ASIC_Init: posted=%s, VRAM %lu MB\n",
                   rs.posted ? "yes" : "NO",
                   (unsigned long)(rs.vram_size / (1024 * 1024)));
        }
    }

    radeon_atom_teardown(&rs);
    radeon_bios_free(&rs);
    radeon_pci_close(&rs);
#ifndef RADEON_HOSTCHECK
    if (all) {                          /* last part of --all: graphics.library, no card access */
        printf("\n==== --all: graphics.library report (what the driver does for Workbench) ====\n");
        return radeon_gfx_report();
    }
#endif
    return 0;
}
