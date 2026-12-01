/*
 * test_probe_logic.c -- host-side test of the hardware-independent logic
 * in the radeon probe path: BIOS validation, ID table, "posted" detection,
 * VRAM size units per family, register access (direct and through
 * MM_INDEX/MM_DATA).  Uses a fake register block in host memory below
 * 4 GB, because the driver keeps addresses in uint32.
 *
 * With ATOM=1 it also runs Linux atom.c on a synthetic ATOM ROM: parse,
 * BIOS scratch setup and an ASIC_Init table that moves a parameter-space
 * value and an immediate into two registers and waits 10 us.  That checks
 * the KPI layer (allocation, byte order of the parameter space, delays,
 * "reg * 4" register scaling) against the real interpreter.
 *
 * Run:  make -f Makefile.radeon hostcheck-test [ATOM=1]
 * On a big-endian host (or under qemu-user with a big-endian cross gcc)
 * the same test checks the byte-order paths.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/mman.h>
#include "radeon/radeon_hw.h"
#include "radeon/radeon_golden.h"

/* ---- fake PCI device for radeon_pci_open() --------------------------- */
static uint32 fpci_cfg[64];             /* config space as dwords          */
static BOOL   fpci_lock_ok;             /* FALSE: another driver holds it  */
static int    fpci_cfg_writes, fpci_unlocks;
static struct PCIResourceRange fpci_bars[6];

static uint32 fpci_rl(uint32 off) { return fpci_cfg[off / 4]; }
static uint16 fpci_rw(uint32 off) { return (uint16)(fpci_cfg[off / 4] >> ((off & 2) * 8)); }
static uint8  fpci_rb(uint32 off) { return (uint8)(fpci_cfg[off / 4] >> ((off & 3) * 8)); }
static void   fpci_wl(uint32 off, uint32 v) { fpci_cfg_writes++; fpci_cfg[off / 4] = v; }
static void   fpci_ww(uint32 off, uint16 v)
{
    fpci_cfg_writes++;
    uint32 sh = (off & 2) * 8;
    fpci_cfg[off / 4] = (fpci_cfg[off / 4] & ~(0xFFFFu << sh)) | ((uint32)v << sh);
}
static BOOL   fpci_lock(uint32 mode) { (void)mode; return fpci_lock_ok; }
static void   fpci_unlock(void) { fpci_unlocks++; }
static struct PCIResourceRange *fpci_getrr(uint32 i)
{ return (i < 6 && fpci_bars[i].Size) ? &fpci_bars[i] : NULL; }
static void   fpci_freerr(struct PCIResourceRange *r) { (void)r; }
static struct PCIDevice fpci_dev = {
    fpci_rl, fpci_rw, fpci_rb, fpci_wl, fpci_ww, fpci_lock, fpci_unlock,
    fpci_getrr, fpci_freerr
};
static struct PCIDevice *fpci_find(uint32 tag1, ...) { (void)tag1; return &fpci_dev; }
static struct PCIIFace fpci_iface = { fpci_find };
static struct Library  fake_lib;
static struct Library *fake_openlib(const char *n, uint32 v) { (void)n; (void)v; return &fake_lib; }
static void fake_closelib(struct Library *l) { (void)l; }
static struct Interface *fake_getif(struct Library *l, const char *n, uint32 v, void *t)
{ (void)l; (void)n; (void)v; (void)t; return (struct Interface *)&fpci_iface; }
static void fake_dropif(struct Interface *i) { (void)i; }

/* Verde (R7 250X) config space: 64-bit VRAM BAR0 with the AmigaOne
 * high-dword bug, register BAR2, I/O BAR4. */
static void fpci_setup(BOOL lock_ok, BOOL mem_on)
{
    memset(fpci_cfg, 0, sizeof fpci_cfg);
    memset(fpci_bars, 0, sizeof fpci_bars);
    fpci_cfg[0x00 / 4] = 0x683d1002u;                       /* device:vendor */
    fpci_cfg[0x04 / 4] = mem_on ? 0x0007u : 0x0005u;        /* COMMAND       */
    fpci_cfg[0x08 / 4] = 0x03000000u;                       /* class display */
    fpci_cfg[0x10 / 4] = 0xC000000Cu;                       /* BAR0 64-bit pref */
    fpci_cfg[0x14 / 4] = 0xFFFFFFFFu;                       /* high dword bug */
    fpci_cfg[0x18 / 4] = 0xD0000000u;                       /* BAR2 regs     */
    fpci_cfg[0x20 / 4] = 0x00001001u;                       /* BAR4 I/O      */
    fpci_bars[0] = (struct PCIResourceRange){ 0xC0000000u, 0xC0000000u, 0x10000000u, PCI_RANGE_MEMORY | PCI_RANGE_PREFETCH };
    fpci_bars[2] = (struct PCIResourceRange){ 0xD0000000u, 0xD0000000u, 0x00040000u, PCI_RANGE_MEMORY };
    fpci_bars[4] = (struct PCIResourceRange){ 0x00001000u, 0x00001000u, 0x00000100u, PCI_RANGE_IO };
    fpci_lock_ok = lock_ok;
    fpci_cfg_writes = fpci_unlocks = 0;
}

static APTR fake_alloc(uint32 size, ...) { return calloc(1, size); }
static void fake_free(APTR p) { free(p); }
static struct ExecIFace fake_exec;
struct ExecIFace *IExec = &fake_exec;     /* normally from -lauto */

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* registers are little-endian on the card: store bytes LE */
static void put32(uint8 *base, uint32 off, uint32 v)
{ base[off] = v; base[off+1] = v >> 8; base[off+2] = v >> 16; base[off+3] = v >> 24; }
static uint32 get32(const uint8 *base, uint32 off)
{ return base[off] | (base[off+1] << 8) | (base[off+2] << 16) | ((uint32)base[off+3] << 24); }
static void put16(uint8 *b, uint32 off, uint16 v) { b[off] = v; b[off+1] = v >> 8; }

static void make_rom(uint8 *rom, int atom_magic, int ati_magic)
{
    memset(rom, 0, 512);
    rom[0] = 0x55; rom[1] = 0xAA;
    put16(rom, 0x18, 0x60);                             /* PCIR at 0x60, code type 0 = x86 */
    if (ati_magic) memcpy(rom + 0x30, " 761295520", 10);
    put16(rom, 0x48, 0x80);                             /* ROM header at 0x80 */
    if (atom_magic) memcpy(rom + 0x80 + 4, "ATOM", 4);
}

/* Register block on the host, below 4 GB */
static uint8 *alloc_regs(uint32 size)
{
#ifdef MAP_32BIT
    uint8 *r = mmap(NULL, size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
#else
    uint8 *r = mmap(NULL, size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (r == MAP_FAILED || (uint64)(uintptr_t)r + size > 0xFFFFFFFFull) return NULL;
    memset(r, 0, size);
    return r;
}

#ifdef RADEON_HAVE_ATOM
/* Synthetic ATOM ROM (layout from atom.h / atom.c):
 *   0x0080 ROM header: "ATOM" at +4, msg ptr +0x10, cmd table +0x1E,
 *          data table +0x20
 *   0x0100 data table: FWI ptr at +0x0C, IIO ptr at +0x32
 *   0x0200 firmware info: default SCLK at +8, default MCLK at +0x0C
 *   0x0300 command table list: ASIC_Init (index 0) at +4
 *   0x0400 ASIC_Init: header (len, ws=0, ps=0), code at +6
 *   0x0500 IIO area (empty), 0x0600 BIOS name */
#define SCLK 0x00013880u        /* 800.00 MHz in 10 kHz units */
#define MCLK 0x000124F8u
static void make_atom_rom(uint8 *rom, uint32 size)
{
    memset(rom, 0, size);
    make_rom(rom, 1, 1);
    put16(rom, 0x80 + 0x10, 0x600);
    put16(rom, 0x80 + 0x1E, 0x300);
    put16(rom, 0x80 + 0x20, 0x100);
    memcpy(rom + 0x600, "TESTBIOS", 9);

    put16(rom, 0x100 + 0x0C, 0x200);
    put16(rom, 0x100 + 0x32, 0x500);
    put32(rom, 0x200 + 0x08, SCLK);
    put32(rom, 0x200 + 0x0C, MCLK);

    put16(rom, 0x300 + 4, 0x400);

    uint8 *t = rom + 0x400, *c = t + 6;
    /* MOVE_REG (op 1), attr 0x01: dst REG dword, src PS dword
     *   REG[0x0100] <- PS[0] (default SCLK, stored LE by atom_asic_init) */
    *c++ = 1; *c++ = 0x01; *c++ = 0x00; *c++ = 0x01; *c++ = 0x00;
    /* MOVE_REG, attr 0x05: dst REG dword, src IMM dword
     *   REG[0x0101] <- 0x12345678 */
    *c++ = 1; *c++ = 0x05; *c++ = 0x01; *c++ = 0x01;
    *c++ = 0x78; *c++ = 0x56; *c++ = 0x34; *c++ = 0x12;
    /* DELAY_MICROSEC (op 81) 10 */
    *c++ = 81; *c++ = 10;
    /* EOT (op 91) */
    *c++ = 91;
    put16(t, 0, (uint16)(c - t));   /* table length */
    t[4] = 0;                       /* WS size */
    t[5] = 0;                       /* PS size */
}
#endif

int main(void)
{
    fake_exec.AllocVecTags = fake_alloc;
    fake_exec.FreeVec      = fake_free;
    fake_exec.OpenLibrary  = fake_openlib;
    fake_exec.CloseLibrary = fake_closelib;
    fake_exec.GetInterface = fake_getif;
    fake_exec.DropInterface = fake_dropif;
    g_radeon_iexec = IExec;
    g_radeon_log_stdout = TRUE;

    /* ---- BIOS validation */
    uint8 rom[512];
    make_rom(rom, 1, 1);  CHECK(radeon_bios_validate(rom, sizeof rom) == RADEON_BIOS_ATOM);
    make_rom(rom, 0, 1);  CHECK(radeon_bios_validate(rom, sizeof rom) == RADEON_BIOS_NOT_ATOM);
    make_rom(rom, 1, 0);  CHECK(radeon_bios_validate(rom, sizeof rom) == RADEON_BIOS_NOT_ATOM);
    make_rom(rom, 1, 1);  rom[0] = 0;
                          CHECK(radeon_bios_validate(rom, sizeof rom) == RADEON_BIOS_INVALID);
                          CHECK(radeon_bios_validate(NULL, 0) == RADEON_BIOS_INVALID);
                          CHECK(radeon_bios_validate(rom, 16) == RADEON_BIOS_INVALID);
    make_rom(rom, 1, 1);  rom[0x48] = 0xFF; rom[0x49] = 0xFF;   /* header pointer past end */
                          CHECK(radeon_bios_validate(rom, sizeof rom) == RADEON_BIOS_NOT_ATOM);
    make_rom(rom, 1, 1);  rom[0x60 + 0x14] = 0x01;              /* Open Firmware image */
                          CHECK(radeon_bios_validate(rom, sizeof rom) == RADEON_BIOS_NOT_X86);
    make_rom(rom, 1, 1);  put16(rom, 0x18, 0x1F0);              /* PCIR past end */
                          CHECK(radeon_bios_validate(rom, sizeof rom) == RADEON_BIOS_INVALID);

    /* ---- ID table and chip classes */
    const struct RadeonIdEntry *e;
    int n = 0;
    for (e = radeon_id_table; e->chip != CHIP_LAST; e++) {
        n++;
        CHECK(radeon_family_of_chip(e->chip) != RADEON_FAMILY_UNKNOWN);
        CHECK(!(e->flags & RADEON_IS_IGP));
        if (e != radeon_id_table) CHECK(e[-1].device < e->device);
    }
    CHECK(n == 422);
    CHECK((e = radeon_id_lookup(0x683d)) && e->chip == CHIP_VERDE);     /* HD 7770 / R7 250X */
    CHECK((e = radeon_id_lookup(0x6613)) && e->chip == CHIP_OLAND);     /* R7 240 */
    CHECK((e = radeon_id_lookup(0x6798)) && e->chip == CHIP_TAHITI);    /* HD 7970 / R9 280X */
    CHECK((e = radeon_id_lookup(0x665c)) && e->chip == CHIP_BONAIRE);   /* HD 7790 */
    CHECK(radeon_id_lookup(0x1304) == NULL);                            /* Kaveri APU (IGP) */
    CHECK(radeon_family_of_chip(CHIP_VERDE)   == RADEON_FAMILY_SI);
    CHECK(radeon_family_of_chip(CHIP_HAWAII)  == RADEON_FAMILY_CIK);
    CHECK(radeon_family_of_chip(CHIP_RV515)   == RADEON_FAMILY_R5XX);
    CHECK(radeon_family_of_chip(CHIP_SUMO)    == RADEON_FAMILY_UNKNOWN);
    CHECK(radeon_family_of_chip(CHIP_R420)    == RADEON_FAMILY_UNKNOWN);
    CHECK(!strcmp(radeon_chip_name(CHIP_VERDE), "verde"));
    CHECK(!strcmp(radeon_chip_name(CHIP_MULLINS), "mullins"));
    CHECK(radeon_reg_bar_index(CHIP_CEDAR)   == 2);
    CHECK(radeon_reg_bar_index(CHIP_HAINAN)  == 2);
    CHECK(radeon_reg_bar_index(CHIP_BONAIRE) == 5);
    CHECK(radeon_reg_bar_index(CHIP_HAWAII)  == 5);
    CHECK(radeon_reg_bar_index(CHIP_KAVERI)  == -1);

    /* ---- radeon_pci_open(): free card vs. card in use */
    {
        struct RadeonState ps;

        /* free card: exclusive, memory space switched on, BAR repaired */
        fpci_setup(TRUE, FALSE);
        memset(&ps, 0, sizeof ps); ps.IExec = IExec;
        CHECK(radeon_pci_open(&ps, 0));
        CHECK(ps.pci_locked && !ps.shared && !ps.mem_space_off);
        CHECK((fpci_cfg[0x04 / 4] & PCI_COMMAND_MEMORY) != 0);
        CHECK(fpci_cfg[0x14 / 4] == 0);
        CHECK(fpci_cfg_writes == 2);
        CHECK(ps.vram_bar == 0 && ps.vram_aperture == 0x10000000u);
        CHECK(ps.io_bar == 4 && ps.io_size == 0x100);
        radeon_pci_close(&ps);
        CHECK(fpci_unlocks == 1);

        /* card in use (RadeonHD.chip holds it): shared, not a single
         * config write, no unlock on close */
        fpci_setup(FALSE, TRUE);
        memset(&ps, 0, sizeof ps); ps.IExec = IExec;
        CHECK(radeon_pci_open(&ps, 0));
        CHECK(!ps.pci_locked && ps.shared && !ps.mem_space_off);
        CHECK(fpci_cfg_writes == 0);
        CHECK(fpci_cfg[0x14 / 4] == 0xFFFFFFFFu);
        CHECK(ps.vram_bar == 0 && ps.bars[2].valid);
        radeon_pci_close(&ps);
        CHECK(fpci_unlocks == 0);

        /* in use, memory space off: left off, still no writes */
        fpci_setup(FALSE, FALSE);
        memset(&ps, 0, sizeof ps); ps.IExec = IExec;
        CHECK(radeon_pci_open(&ps, 0));
        CHECK(ps.shared && ps.mem_space_off && fpci_cfg_writes == 0);
        radeon_pci_close(&ps);
    }

    /* ---- registers */
    uint8 *regs = alloc_regs(0x40000);       /* 256 KB like BAR2 on SI */
    if (!regs) { printf("no register block below 4 GB, skipping register tests\n"); return fails != 0; }

    struct RadeonState rs;
    memset(&rs, 0, sizeof rs);
    rs.IExec = IExec;
    rs.mmio_base = (uint32)(uintptr_t)regs;
    rs.mmio_size = 0x40000;

    /* direct access inside the BAR, LE byte order on the bus */
    rad_wreg32(&rs, 0x1234 & ~3u, 0xA1B2C3D4u);
    CHECK(get32(regs, 0x1234) == 0xA1B2C3D4u);
    CHECK(rad_rreg32(&rs, 0x1234) == 0xA1B2C3D4u);

    /* beyond the BAR: MM_INDEX/MM_DATA, like Linux r100_mm_rreg_slow */
    put32(regs, RAD_REG_MM_DATA, 0x55AA55AAu);
    CHECK(rad_rreg32(&rs, 0x50000) == 0x55AA55AAu);
    CHECK(get32(regs, RAD_REG_MM_INDEX) == 0x50000u);
    rad_wreg32(&rs, 0x60000, 0x01020304u);
    CHECK(get32(regs, RAD_REG_MM_INDEX) == 0x60000u);
    CHECK(get32(regs, RAD_REG_MM_DATA) == 0x01020304u);
    /* last dword of the BAR is still direct, the next one is not */
    put32(regs, 0x3FFFC, 0xCAFEBABEu);
    CHECK(rad_rreg32(&rs, 0x3FFFC) == 0xCAFEBABEu);
    put32(regs, RAD_REG_MM_INDEX, 0);
    (void)rad_rreg32(&rs, 0x3FFFE);
    CHECK(get32(regs, RAD_REG_MM_INDEX) == 0x3FFFEu);
    put32(regs, RAD_REG_MM_DATA, 0);
    put32(regs, RAD_REG_MM_INDEX, 0);

    /* shared mode: no writes at all, no MM_INDEX/MM_DATA, plain reads work */
    rs.shared = TRUE;
    put32(regs, 0x2000, 0x11111111u);
    rad_wreg32(&rs, 0x2000, 0x22222222u);
    CHECK(get32(regs, 0x2000) == 0x11111111u);
    rad_wreg8(&rs, RAD_REG_CLOCK_CNTL_INDEX, 0x3f);
    CHECK(regs[RAD_REG_CLOCK_CNTL_INDEX] == 0);
    put32(regs, RAD_REG_MM_INDEX, 0x1234u);
    put32(regs, RAD_REG_MM_DATA, 0x99999999u);
    CHECK(rad_rreg32(&rs, 0x50000) == 0xFFFFFFFFu);
    rad_wreg32(&rs, 0x60000, 1);
    CHECK(get32(regs, RAD_REG_MM_INDEX) == 0x1234u);
    CHECK(get32(regs, RAD_REG_MM_DATA) == 0x99999999u);
    CHECK(rad_rreg32(&rs, 0x2000) == 0x11111111u);
    rs.shared = FALSE;
    put32(regs, RAD_REG_MM_INDEX, 0);
    put32(regs, RAD_REG_MM_DATA, 0);
    put32(regs, 0x2000, 0);

    /* VBIOS from the card (ROM_INDEX/ROM_DATA at 0xA8/0xAC on SI).  The
     * fake register block does not auto-increment ROM_DATA, so every
     * dword reads the same value: put "55 AA 0E 00" there and check the
     * byte order of the stored header, and that the missing signature is
     * rejected.  Shared mode must not touch ROM_INDEX at all. */
    {
        rs.chip = CHIP_VERDE; rs.family = RADEON_FAMILY_SI;
        put32(regs, 0xA8, 0x12345678u);
        rs.shared = TRUE;
        CHECK(!radeon_bios_read_from_card(&rs));
        CHECK(get32(regs, 0xA8) == 0x12345678u);       /* index untouched */
        rs.shared = FALSE;
        put32(regs, 0xAC, 0x000EAA55u);                /* bytes 55 AA 0E 00 */
        CHECK(!radeon_bios_read_from_card(&rs));        /* no " 761295520" */
        CHECK(get32(regs, 0xA8) == 0);                  /* index was reset */
        CHECK(rs.rom == NULL);
        rs.chip = CHIP_RV770; rs.family = RADEON_FAMILY_R700;
        CHECK(!radeon_bios_read_from_card(&rs));        /* SI/CIK only */
        put32(regs, 0xA8, 0); put32(regs, 0xAC, 0);
    }

    /* nothing mapped: all-ones, writes dropped */
    { struct RadeonState none; memset(&none, 0, sizeof none);
      CHECK(rad_rreg32(&none, 0) == 0xFFFFFFFFu); rad_wreg32(&none, 0, 1); }

    /* unknown family: refuse */
    rs.chip = CHIP_LAST; rs.family = RADEON_FAMILY_UNKNOWN;
    CHECK(!radeon_card_posted(&rs));
    CHECK(!radeon_read_vram_size(&rs));

    /* R700 (AVIVO CRTCs): bytes */
    rs.chip = CHIP_RV770; rs.family = RADEON_FAMILY_R700;
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 0x40000000u);
    CHECK(radeon_card_posted(&rs) && !rs.posted_by_crtc);
    CHECK(radeon_read_vram_size(&rs) && rs.vram_size == 0x40000000u);
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 0);
    CHECK(!radeon_card_posted(&rs));
    put32(regs, RAD_REG_AVIVO_D2CRTC_CONTROL, RAD_AVIVO_CRTC_EN);
    CHECK(radeon_card_posted(&rs) && rs.posted_by_crtc);
    put32(regs, RAD_REG_AVIVO_D2CRTC_CONTROL, 0);

    /* Evergreen: megabytes, DCE4 CRTC registers */
    rs.chip = CHIP_CEDAR; rs.family = RADEON_FAMILY_EVERGREEN;
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 1024);
    CHECK(radeon_read_vram_size(&rs) && rs.vram_size == 0x40000000u);
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 0);
    put32(regs, RAD_REG_EG_CRTC_CONTROL + RAD_EG_CRTC1_OFFSET, RAD_EG_CRTC_MASTER_EN);
    CHECK(radeon_card_posted(&rs) && rs.posted_by_crtc);
    put32(regs, RAD_REG_EG_CRTC_CONTROL + RAD_EG_CRTC1_OFFSET, 0);

    /* SI: megabytes, garbage in the upper 16 bits (si_mc_init) */
    rs.chip = CHIP_VERDE; rs.family = RADEON_FAMILY_SI;
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 0xDEAD0800u);
    CHECK(radeon_read_vram_size(&rs) && rs.vram_size == 0x80000000u && rs.vram_size_suspect);
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 0x00100000u);   /* lower half 0: kept, saturates */
    CHECK(radeon_read_vram_size(&rs) && rs.vram_size == 0xFFFFFFFFu && rs.vram_size_suspect);
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 2048);
    CHECK(radeon_read_vram_size(&rs) && rs.vram_size == 0x80000000u && !rs.vram_size_suspect);

    /* Hainan: no display engine, CRTC registers must be ignored */
    rs.chip = CHIP_HAINAN;
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 0);
    put32(regs, RAD_REG_EG_CRTC_CONTROL, RAD_EG_CRTC_MASTER_EN);
    CHECK(!radeon_card_posted(&rs));
    rs.chip = CHIP_VERDE;
    CHECK(radeon_card_posted(&rs) && rs.posted_by_crtc);
    put32(regs, RAD_REG_EG_CRTC_CONTROL, 0);

    /* CRTC5 only (offset 0x129f0-0x6df0): seen on 6-CRTC chips, not on Oland */
    put32(regs, RAD_REG_EG_CRTC_CONTROL + (0x129f0 - 0x6df0), RAD_EG_CRTC_MASTER_EN);
    rs.chip = CHIP_PITCAIRN;
    CHECK(radeon_card_posted(&rs) && rs.posted_by_crtc);
    rs.chip = CHIP_OLAND;
    CHECK(!radeon_card_posted(&rs));
    put32(regs, RAD_REG_EG_CRTC_CONTROL + (0x129f0 - 0x6df0), 0);
    CHECK(radeon_num_crtc(CHIP_PITCAIRN) == 6 && radeon_num_crtc(CHIP_OLAND) == 2 &&
          radeon_num_crtc(CHIP_HAINAN) == 0 && radeon_num_crtc(CHIP_CEDAR) == 4 &&
          radeon_num_crtc(CHIP_CAICOS) == 4 && radeon_num_crtc(CHIP_RV770) == 2 &&
          radeon_num_crtc(CHIP_BONAIRE) == 6 && radeon_num_crtc(CHIP_KAVERI) == 0);

    /* State dump on a Pitcairn set up like a running desktop: VRAM at GPU
     * 0 (FB_LOCATION end 0x7F = 2 GB), 1920x1080 ARGB8888 linear on CRTC0
     * at VRAM +1 MB, swap 8in32, GART at 0x80000000 (512 MB), CP ring.
     * Expected lines are checked by eye in the test log; here only that
     * the dump reads and does not write. */
    {
        rs.chip = CHIP_PITCAIRN; rs.family = RADEON_FAMILY_SI;
        rs.vram_base = 0x90000000u; rs.vram_aperture = 0x10000000u;
        put32(regs, RAD_REG_CONFIG_MEMSIZE_R600, 2048);
        put32(regs, 0x2024, 0x007F0000u);                 /* FB_LOCATION     */
        put32(regs, RAD_REG_EG_CRTC_CONTROL, RAD_EG_CRTC_MASTER_EN);
        put32(regs, 0x6800, 1);                           /* GRPH_ENABLE     */
        put32(regs, 0x6804, 2 | (1u << 20));              /* 32bpp, ARGB8888, linear aligned */
        put32(regs, 0x680c, 2);                           /* swap 8in32      */
        put32(regs, 0x6810, 0x00100000u);                 /* surface addr    */
        put32(regs, 0x6818, 1920);                        /* pitch px        */
        put32(regs, 0x6834, 1920); put32(regs, 0x6838, 1080);
        put32(regs, 0x6d74, (1920u << 16) | 1080u);       /* viewport size   */
        put32(regs, 0x1400, 1);                           /* VM L2 on        */
        put32(regs, 0x1410, 1);                           /* context0 on     */
        put32(regs, 0x155c, 0x80000000u >> 12);
        put32(regs, 0x157c, (0x9FFFFFFFu) >> 12);
        put32(regs, 0x153c, 0x00700000u >> 12);
        put32(regs, 0xc100, 0x00200000u >> 8);            /* ring base       */
        put32(regs, 0xc104, 17 | (2u << 16));             /* 1 MB ring, swap */
        put32(regs, 0xd000, 1 | (14u << 1));              /* DMA0 64 KB      */
        uint8 *copy = malloc(0x40000);
        memcpy(copy, regs, 0x40000);
        radeon_dump_state(&rs);
        CHECK(memcmp(copy, regs, 0x40000) == 0);          /* nothing written */
        rs.shared = TRUE;
        radeon_dump_state(&rs);
        CHECK(memcmp(copy, regs, 0x40000) == 0);
        rs.shared = FALSE;
        free(copy);
        memset(regs, 0, 0x40000);
    }

    /* R5xx uses the other register */
    rs.chip = CHIP_RV515; rs.family = RADEON_FAMILY_R5XX;
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R5XX, 0x10000000u);
    CHECK(radeon_card_posted(&rs));
    CHECK(radeon_read_vram_size(&rs) && rs.vram_size == 0x10000000u);

    /* all-ones: dead register BAR, not posted */
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R5XX, 0xFFFFFFFFu);
    CHECK(!radeon_card_posted(&rs) && rs.regs_dead);
    CHECK(!radeon_read_vram_size(&rs) && rs.vram_size == 0);
    put32(regs, RAD_REG_CONFIG_MEMSIZE_R5XX, 0);

#ifdef RADEON_HAVE_ATOM
    /* ---- Linux atom.c on a synthetic ROM */
    {
        static uint8 arom[0x800];
        make_atom_rom(arom, sizeof arom);
        CHECK(radeon_bios_validate(arom, sizeof arom) == RADEON_BIOS_ATOM);

        memset(regs, 0, 0x40000);
        put32(regs, 0x172c, 0xFFFFFFFFu);       /* R600_BIOS_2_SCRATCH */
        put32(regs, 0x173c, 0x00000000u);       /* R600_BIOS_6_SCRATCH */

        rs.chip = CHIP_VERDE; rs.family = RADEON_FAMILY_SI;
        rs.rom = arom; rs.rom_size = sizeof arom; rs.bios_kind = RADEON_BIOS_ATOM;
        rs.io_base = 0; rs.io_size = 0;

        CHECK(radeon_atom_setup(&rs));
        CHECK(rs.atom != NULL);
        CHECK(get32(regs, 0x400) == 0);          /* setup is read-only */

        rs.shared = TRUE;                        /* card in use: refused */
        CHECK(!radeon_atom_asic_init(&rs));
        CHECK(get32(regs, 0x400) == 0 && get32(regs, 0x173c) == 0);
        rs.shared = FALSE;

        CHECK(radeon_atom_asic_init(&rs));
        CHECK(get32(regs, 0x400) == SCLK);       /* REG[0x100] <- PS[0]  */
        CHECK(get32(regs, 0x404) == 0x12345678u);/* REG[0x101] <- imm    */
        CHECK(rs.atom_unhandled_io == 0);
        /* BIOS scratch (radeon_atom_initialize_bios_scratch_regs) */
        CHECK((get32(regs, 0x172c) & 0x20000000u) == 0);   /* VRI_BRIGHT_ENABLE cleared */
        CHECK((get32(regs, 0x172c) & 0x00010000u) == 0);   /* DPMS state cleared (DCE4+) */
        CHECK((get32(regs, 0x173c) & 0x20000000u) != 0);   /* ACC_BLOCK_DISPLAY_SWITCH set */

        radeon_atom_teardown(&rs);
        CHECK(rs.atom == NULL);
        rs.rom = NULL;
    }
#endif


    /* ---- Linux golden registers and the hardware report (SI) ----------- */
    {
        struct RadeonState g;
        memset(&g, 0, sizeof g);
        g.IExec = IExec;
        g.mmio_base = (uint32)(uintptr_t)regs;
        g.mmio_size = 0x40000;
        g.chip = CHIP_PITCAIRN; g.family = RADEON_FAMILY_SI;

        /* SCLK decode: 27 MHz reference, ref_div 2, post_div 4, FB_DIV for ~1000 MHz */
        {
            uint32 f1 = (1u << 4) | (4u << 20);
            uint32 fb = (uint32)(((uint64_t)1000000 * 2 * 4 * 16384) / 27000);
            uint32 k = radeon_si_sclk_khz(27000, f1, fb);
            CHECK(k > 999990 && k < 1000010);
            CHECK(radeon_si_sclk_khz(27000, f1 | 1, fb) == 0);       /* PLL in reset */
            CHECK(radeon_si_sclk_khz(27000, 0, fb) == 0);            /* post divider 0 */
            CHECK(radeon_si_sclk_khz(27000, f1, 0) == 0);
        }

        /* shared mode: golden registers are never written */
        put32(regs, 0x9a10, 0x00000000u);
        g.shared = TRUE;
        CHECK(radeon_golden_apply_gfx(&g) > 0);
        CHECK(get32(regs, 0x9a10) == 0);
        /* exclusive: Linux rule, CB_HW_CONTROL = (old & ~0x10000) | 0x18208 */
        g.shared = FALSE;
        put32(regs, 0x9a10, 0x00010001u);
        radeon_golden_apply_gfx(&g);
        CHECK(get32(regs, 0x9a10) == 0x00018209u);
        /* mask 0xFFFFFFFF entry: DB_DEBUG written as is */
        put32(regs, 0x9830, 0x12345678u);
        radeon_golden_apply_gfx(&g);
        CHECK(get32(regs, 0x9830) == 0);
        /* display/memory entries are not written */
        put32(regs, 0x5ef0, 0xA5A5A5A5u);
        radeon_golden_apply_gfx(&g);
        CHECK(get32(regs, 0x5ef0) == 0xA5A5A5A5u);

        /* the reports must run on a fake register block and on all-ones */
        g.shared = TRUE;
        radeon_golden_report(&g);
        radeon_report_hw(&g);
        g.chip = CHIP_RV770; g.family = RADEON_FAMILY_R700;
        radeon_golden_report(&g);                  /* no table: a note, no crash */
    }

    printf(fails ? "test_probe_logic: %d FAILED\n" : "test_probe_logic: all passed\n", fails);
    return fails != 0;
}
