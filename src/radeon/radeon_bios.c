/*
 * radeon_bios.c -- get a video BIOS image and check that it has ATOM
 * tables.
 *
 * Source of the image, in this order:
 *   1. a ROM file (dump it under Linux:
 *        echo 1 > /sys/bus/pci/devices/<addr>/rom
 *        cat /sys/bus/pci/devices/<addr>/rom > card.rom
 *        echo 0 > /sys/bus/pci/devices/<addr>/rom )
 *   2. the card's expansion ROM through PCI (0.63, Evergreen and
 *      Northern Islands, which have no ROM_INDEX/ROM_DATA registers).
 *      Linux does this with pci_map_rom() (radeon_read_bios), and if that
 *      gives no image, again after enabling the ROM by registers
 *      (radeon_read_disabled_bios: r700_ / ni_read_disabled_bios).
 *      expansion.library has no call for a ROM window, so the ROM BAR is
 *      laid over the VRAM BAR for the copy, as RadeonHD.chip does
 *      (decompiled 0x0102B514): its CPU address is valid on every Amiga.
 *
 * Validation follows Linux, in this order:
 *   radeon_get_bios() (radeon_bios.c): 0x55 0xAA signature; the PCI data
 *     structure (pointer at 0x18) must say code type 0 = x86 image, other
 *     images are refused ("Not an x86 BIOS ROM");
 *   atom_parse() (atom.c): " 761295520" at 0x30, ROM header pointer at
 *     0x48, "ATOM" at header + 4.
 * Constants: atom.h (ATOM_BIOS_MAGIC, ATOM_ATI_MAGIC_PTR, ATOM_ATI_MAGIC,
 * ATOM_ROM_TABLE_PTR, ATOM_ROM_MAGIC, ATOM_ROM_MAGIC_PTR).
 * radeon_get_bios() also accepts "MOTA" as ATOM marker, but atom_parse()
 * only accepts "ATOM", so only "ATOM" counts here.
 */
#include "radeon/radeon_hw.h"

#define ATOM_BIOS_MAGIC       0xAA55
#define ATOM_ATI_MAGIC_PTR    0x30
#define ATOM_ATI_MAGIC        " 761295520"
#define ATOM_ROM_TABLE_PTR    0x48
#define ATOM_ROM_MAGIC        "ATOM"
#define ATOM_ROM_MAGIC_PTR    4
#define PCIR_PTR              0x18      /* pointer to the PCI data structure */
#define PCIR_CODE_TYPE        0x14      /* 0 = x86 PC-AT image                */

static uint16 rd16(const uint8 *p) { return (uint16)(p[0] | (p[1] << 8)); }

/* Byte compare without libc: this file is part of radeon.chip, which must
 * not pull in newlib. */
static BOOL bytes_equal(const uint8 *a, const char *b, uint32 n)
{
    for (uint32 i = 0; i < n; i++)
        if (a[i] != (uint8)b[i]) return FALSE;
    return TRUE;
}

enum RadeonBiosKind radeon_bios_validate(const uint8 *rom, uint32 size)
{
    if (!rom || size < 0x50)
        return RADEON_BIOS_INVALID;
    if (rd16(rom) != ATOM_BIOS_MAGIC)
        return RADEON_BIOS_INVALID;

    /* Linux radeon_get_bios(): only x86 images (code type 0).  A card
     * flashed for a PowerMac carries an Open Firmware image instead. */
    uint32 pcir = rd16(rom + PCIR_PTR);
    if (pcir + PCIR_CODE_TYPE >= size)
        return RADEON_BIOS_INVALID;
    if (rom[pcir + PCIR_CODE_TYPE] != 0x00)
        return RADEON_BIOS_NOT_X86;

    /* ATI signature string inside the legacy header */
    if (size < ATOM_ATI_MAGIC_PTR + sizeof(ATOM_ATI_MAGIC) - 1 ||
        !bytes_equal(rom + ATOM_ATI_MAGIC_PTR, ATOM_ATI_MAGIC,
                     sizeof(ATOM_ATI_MAGIC) - 1))
        return RADEON_BIOS_NOT_ATOM;

    uint32 hdr = rd16(rom + ATOM_ROM_TABLE_PTR);
    if (hdr == 0 || hdr + ATOM_ROM_MAGIC_PTR + 4 > size)
        return RADEON_BIOS_NOT_ATOM;
    if (!bytes_equal(rom + hdr + ATOM_ROM_MAGIC_PTR, ATOM_ROM_MAGIC, 4))
        return RADEON_BIOS_NOT_ATOM;

    return RADEON_BIOS_ATOM;
}

void radeon_bios_free(struct RadeonState *rs)
{
    if (rs->rom) { radeon_kfree(rs->rom); rs->rom = NULL; }
    rs->rom_size = 0;
    rs->bios_kind = RADEON_BIOS_NONE;
}

/* ------------------------------------------------------------------------
 * Video BIOS straight from the card, through MMIO -- amdgpu's
 * *_read_bios_from_rom() path (si.c, cik.c, amdgpu_bios.c):
 *   SI:  ROM_INDEX/ROM_DATA at dword index 0x2A/0x2B (si.c), i.e. byte
 *        offsets 0xA8/0xAC; write 0 to ROM_INDEX, then each read of
 *        ROM_DATA returns the next dword.
 *   CIK: the same through the SMC index pair SMC_IND_INDEX_0/_DATA_0
 *        (dword 0x80/0x81 -> bytes 0x200/0x204, smu_7_0_1_d.h):
 *        INDEX <- ixROM_INDEX (0xC0600010), DATA <- 0, then
 *        INDEX <- ixROM_DATA (0xC0600014) and read DATA repeatedly.
 * No PCI config write and no ROM BAR mapping is needed, so the CPU address
 * of the PCI ROM window (which differs between AmigaOne, X1000, X5000 and
 * Sam460) does not matter.  This WRITES the index register, so it is only
 * allowed with the card held exclusively.
 *
 * Byte order: ROM_DATA delivers four ROM bytes as one little-endian dword
 * (first byte in bits 0-7).  amdgpu stores the dword as a native u32, which
 * is only right on little-endian CPUs; here the bytes are stored one by one.
 *
 * Length as amdgpu_read_bios_from_rom(): read the header up to the end of
 * the " 761295520" signature, check 0x55 0xAA and the signature, length =
 * byte 2 * 512.
 * ---------------------------------------------------------------------- */
#define SI_ROM_INDEX            0x00A8
#define SI_ROM_DATA             0x00AC
#define CIK_SMC_IND_INDEX_0     0x0200
#define CIK_SMC_IND_DATA_0      0x0204
#define CIK_IX_ROM_INDEX        0xC0600010u
#define CIK_IX_ROM_DATA         0xC0600014u
#define VBIOS_SIG_OFFSET        0x30
#define VBIOS_SIG               " 761295520"
#define VBIOS_SIG_END           (VBIOS_SIG_OFFSET + sizeof(VBIOS_SIG))

static void rom_read_dwords(struct RadeonState *rs, uint8 *dst, uint32 len_bytes)
{
    uint32 ndw = (len_bytes + 3) / 4;

    if (rs->family == RADEON_FAMILY_CIK) {
        rad_wreg32(rs, CIK_SMC_IND_INDEX_0, CIK_IX_ROM_INDEX);
        rad_wreg32(rs, CIK_SMC_IND_DATA_0, 0);
        rad_wreg32(rs, CIK_SMC_IND_INDEX_0, CIK_IX_ROM_DATA);
    } else {
        rad_wreg32(rs, SI_ROM_INDEX, 0);
    }
    for (uint32 i = 0; i < ndw; i++) {
        uint32 v = rad_rreg32(rs, (rs->family == RADEON_FAMILY_CIK)
                                      ? CIK_SMC_IND_DATA_0 : SI_ROM_DATA);
        for (uint32 b = 0; b < 4 && i * 4 + b < len_bytes; b++)
            dst[i * 4 + b] = (uint8)(v >> (8 * b));
    }
}

/* ------------------------------------------------------------------------
 * 0.63: Evergreen / Northern Islands -- the PCI expansion ROM.
 *
 * Linux radeon_get_bios() for these chips: radeon_read_bios() (pci_map_rom,
 * 0x55 0xAA, copy), and if that fails radeon_read_disabled_bios():
 * r700_read_disabled_bios() for Evergreen, ni_read_disabled_bios() for
 * Barts and newer -- ROM enabled in BUS_CNTL, VGA mode off, ROM clock
 * (SCK_OVERWRITE), read, every register restored.
 *
 * The window: RadeonHD.chip (0x0102B514) sizes the ROM BAR (write
 * 0xFFFFF800 to config 0x30, read back, restore), then with memory decoding
 * off moves the VRAM BAR to 0, puts the ROM BAR at the old VRAM BAR
 * address, switches decoding on and the ROM enable bit, and reads the ROM
 * through the VRAM BAR's CPU address.  Afterwards decoding off, ROM BAR
 * restored, VRAM BAR restored, command register restored.  The display
 * keeps running: the CRTC reads VRAM through the memory controller, not
 * through the BAR.  Forbid() keeps other tasks off the VRAM window.
 * Only with the card held exclusively.
 * ---------------------------------------------------------------------- */
#define PCI_CFG_COMMAND             0x04
#define PCI_CFG_ROM                 0x30
#define   PCI_ROM_ENABLE            0x00000001u
#define   PCI_ROM_ADDR_MASK         0xFFFFF800u
#define PCI_CMD_MEMORY              0x0002

/* r600_reg.h, r500_reg.h, radeon_reg.h */
#define R600_BUS_CNTL               0x5420
#define   R600_BIOS_ROM_DIS         (1u << 1)
#define R600_ROM_CNTL               0x1600
#define   R600_SCK_OVERWRITE        (1u << 1)
#define AVIVO_VGA_RENDER_CONTROL    0x0300
#define   AVIVO_VGA_VSTATUS_CNTL_MASK (3u << 16)
#define AVIVO_D1VGA_CONTROL         0x0330
#define AVIVO_D2VGA_CONTROL         0x0338
#define   AVIVO_DVGA_CONTROL_MODE_ENABLE   (1u << 0)
#define   AVIVO_DVGA_CONTROL_TIMING_SELECT (1u << 8)
#define RADEON_VIPH_CONTROL         0x0c40
#define   RADEON_VIPH_EN            (1u << 21)

/* one copy through the window; *len = image length, 0 = no image */
static uint8 *rom_copy_over_bar(struct RadeonState *rs, uint32 rom_size, uint32 *len)
{
    struct ExecIFace *IExec = rs->IExec;
    struct PCIDevice *d = rs->pci;
    uint32 bar_off = 0x10 + 4u * (uint32)rs->vram_bar;
    uint32 bar_old = d->ReadConfigLong(bar_off);
    uint32 rom_old = d->ReadConfigLong(PCI_CFG_ROM);
    uint16 cmd_old = d->ReadConfigWord(PCI_CFG_COMMAND);
    const volatile uint32 *win = (const volatile uint32 *)(APTR)rs->vram_base;
    uint8 hdr[VBIOS_SIG_END + 3];
    uint8 *buf = NULL;
    uint32 n = 0;

    *len = 0;
    IExec->Forbid();
    d->WriteConfigWord(PCI_CFG_COMMAND, 0);
    d->WriteConfigLong(bar_off, 0);
    d->WriteConfigLong(PCI_CFG_ROM, bar_old & PCI_ROM_ADDR_MASK);
    d->WriteConfigWord(PCI_CFG_COMMAND, PCI_CMD_MEMORY);
    d->WriteConfigLong(PCI_CFG_ROM, (bar_old & PCI_ROM_ADDR_MASK) | PCI_ROM_ENABLE);
    #if defined(RADEON_HOSTCHECK) && !defined(__powerpc__) && !defined(__PPC__)
    __sync_synchronize(); /* host simulation only */
#else
    __asm__ volatile("sync" ::: "memory");
#endif

    /* header: 32-bit reads keep the byte order (big-endian load and store) */
    for (uint32 i = 0; i < sizeof(hdr) / 4; i++) {
        uint32 v = win[i];
        hdr[i * 4 + 0] = (uint8)(v >> 24); hdr[i * 4 + 1] = (uint8)(v >> 16);
        hdr[i * 4 + 2] = (uint8)(v >> 8);  hdr[i * 4 + 3] = (uint8)v;
    }
    if (hdr[0] == 0x55 && hdr[1] == 0xAA) {
        n = (uint32)hdr[2] << 9;
        if (n > rom_size)
            n = rom_size;
        n &= ~3u;
        if (n >= 0x50)
            buf = (uint8 *)radeon_kzalloc(n);
        if (buf) {
            uint32 *dst = (uint32 *)buf;
            for (uint32 i = 0; i < n / 4; i++)
                dst[i] = win[i];
        } else
            n = 0;
    }

    d->WriteConfigWord(PCI_CFG_COMMAND, 0);
    d->WriteConfigLong(PCI_CFG_ROM, rom_old & ~PCI_ROM_ENABLE);
    d->WriteConfigLong(bar_off, bar_old);
    d->WriteConfigWord(PCI_CFG_COMMAND, cmd_old);
    #if defined(RADEON_HOSTCHECK) && !defined(__powerpc__) && !defined(__PPC__)
    __sync_synchronize(); /* host simulation only */
#else
    __asm__ volatile("sync" ::: "memory");
#endif
    IExec->Permit();

    if (!buf)
        DRAD("VBIOS from card: ROM header %02x %02x (no 0x55 0xAA image)",
             (unsigned)hdr[0], (unsigned)hdr[1]);
    *len = n;
    return buf;
}

static BOOL bios_read_pci_rom(struct RadeonState *rs)
{
    struct PCIDevice *d = rs->pci;
    uint32 len = 0;
    uint8 *buf;

    if (!d || !rs->mmio_base || rs->vram_bar < 0 || !rs->vram_base) {
        DRAD("VBIOS from card: no VRAM BAR for the ROM window");
        return FALSE;
    }
    /* ROM BAR size, as pci_read_bases / RadeonHD.chip */
    uint32 rom_old = d->ReadConfigLong(PCI_CFG_ROM);
    d->WriteConfigLong(PCI_CFG_ROM, PCI_ROM_ADDR_MASK);
    uint32 mask = d->ReadConfigLong(PCI_CFG_ROM) & PCI_ROM_ADDR_MASK;
    d->WriteConfigLong(PCI_CFG_ROM, rom_old);
    if (!mask) {
        DRAD("VBIOS from card: the card has no expansion ROM BAR");
        return FALSE;
    }
    uint32 rom_size = ~mask + 1u;
    if (rom_size > rs->vram_aperture) {
        DRAD("VBIOS from card: ROM (%lu KB) larger than the VRAM window",
             (unsigned long)(rom_size >> 10));
        return FALSE;
    }
    DRAD("VBIOS from card: expansion ROM %lu KB, read through the VRAM window at 0x%08lx",
         (unsigned long)(rom_size >> 10), (unsigned long)rs->vram_base);
    radeon_mmu_set_attrs(rs->IExec, rs->vram_base, rom_size, 0, MEMATTRF_CACHEINHIBIT);

    /* radeon_read_bios() */
    buf = rom_copy_over_bar(rs, rom_size, &len);

    /* radeon_read_disabled_bios() */
    if (!buf) {
        BOOL ni = rs->family == RADEON_FAMILY_NI;
        uint32 viph = ni ? 0 : rad_rreg32(rs, RADEON_VIPH_CONTROL);
        uint32 bus  = rad_rreg32(rs, R600_BUS_CNTL);
        uint32 d1   = rad_rreg32(rs, AVIVO_D1VGA_CONTROL);
        uint32 d2   = rad_rreg32(rs, AVIVO_D2VGA_CONTROL);
        uint32 vga  = rad_rreg32(rs, AVIVO_VGA_RENDER_CONTROL);
        uint32 rom  = rad_rreg32(rs, R600_ROM_CNTL);

        DRAD("VBIOS from card: enabling the ROM by registers (%s)",
             ni ? "ni_read_disabled_bios" : "r700_read_disabled_bios");
        if (!ni)
            rad_wreg32(rs, RADEON_VIPH_CONTROL, viph & ~RADEON_VIPH_EN);
        rad_wreg32(rs, R600_BUS_CNTL, bus & ~R600_BIOS_ROM_DIS);
        rad_wreg32(rs, AVIVO_D1VGA_CONTROL, d1 & ~(AVIVO_DVGA_CONTROL_MODE_ENABLE |
                                                   AVIVO_DVGA_CONTROL_TIMING_SELECT));
        rad_wreg32(rs, AVIVO_D2VGA_CONTROL, d2 & ~(AVIVO_DVGA_CONTROL_MODE_ENABLE |
                                                   AVIVO_DVGA_CONTROL_TIMING_SELECT));
        rad_wreg32(rs, AVIVO_VGA_RENDER_CONTROL, vga & ~AVIVO_VGA_VSTATUS_CNTL_MASK);
        rad_wreg32(rs, R600_ROM_CNTL, rom | R600_SCK_OVERWRITE);

        buf = rom_copy_over_bar(rs, rom_size, &len);

        if (!ni)
            rad_wreg32(rs, RADEON_VIPH_CONTROL, viph);
        rad_wreg32(rs, R600_BUS_CNTL, bus);
        rad_wreg32(rs, AVIVO_D1VGA_CONTROL, d1);
        rad_wreg32(rs, AVIVO_D2VGA_CONTROL, d2);
        rad_wreg32(rs, AVIVO_VGA_RENDER_CONTROL, vga);
        rad_wreg32(rs, R600_ROM_CNTL, rom);
    }
    if (!buf)
        return FALSE;

    rs->rom = buf;
    rs->rom_size = len;
    rs->rom_from_file = FALSE;
    rs->bios_kind = radeon_bios_validate(buf, len);
    DRAD("VBIOS from card: %lu bytes, kind=%s", (unsigned long)len,
         rs->bios_kind == RADEON_BIOS_ATOM ? "ATOM" :
         rs->bios_kind == RADEON_BIOS_NOT_ATOM ? "valid PC ROM, no ATOM" :
         rs->bios_kind == RADEON_BIOS_NOT_X86 ? "not an x86 image" : "invalid");
    if (rs->bios_kind != RADEON_BIOS_ATOM) {
        radeon_bios_free(rs);
        return FALSE;
    }
    return TRUE;
}

BOOL radeon_bios_read_from_card(struct RadeonState *rs)
{
    uint8 hdr[VBIOS_SIG_END];
    uint32 len;

    rs->bios_kind = RADEON_BIOS_NONE;
    if (rs->shared) {
        DRAD("VBIOS from card: not while another driver holds the card");
        return FALSE;
    }
    if (rs->family == RADEON_FAMILY_EVERGREEN || rs->family == RADEON_FAMILY_NI)
        return bios_read_pci_rom(rs);
    if (rs->family != RADEON_FAMILY_SI && rs->family != RADEON_FAMILY_CIK) {
        DRAD("VBIOS from card: only HD 5000 and newer so far");
        return FALSE;
    }
    if (!rs->mmio_base) return FALSE;

    rom_read_dwords(rs, hdr, sizeof(hdr));
    if (hdr[0] != 0x55 || hdr[1] != 0xAA ||
        !bytes_equal(hdr + VBIOS_SIG_OFFSET, VBIOS_SIG, sizeof(VBIOS_SIG) - 1)) {
        DRAD("VBIOS from card: no valid header (%02x %02x)",
             (unsigned)hdr[0], (unsigned)hdr[1]);
        return FALSE;
    }
    len = ((uint32)hdr[2] << 9);
    len = (len + 3) & ~3u;
    if (len < 0x50) {
        DRAD("VBIOS from card: length byte %u too small", (unsigned)hdr[2]);
        return FALSE;
    }

    uint8 *buf = (uint8 *)radeon_kzalloc(len);
    if (!buf) return FALSE;
    rom_read_dwords(rs, buf, len);

    rs->rom = buf;
    rs->rom_size = len;
    rs->rom_from_file = FALSE;
    rs->bios_kind = radeon_bios_validate(buf, len);
    DRAD("VBIOS from card: %lu bytes, kind=%s", (unsigned long)len,
         rs->bios_kind == RADEON_BIOS_ATOM ? "ATOM" :
         rs->bios_kind == RADEON_BIOS_NOT_ATOM ? "valid PC ROM, no ATOM" :
         rs->bios_kind == RADEON_BIOS_NOT_X86 ? "not an x86 image" : "invalid");
    return rs->bios_kind == RADEON_BIOS_ATOM;
}
