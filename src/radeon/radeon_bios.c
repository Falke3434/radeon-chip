/*
 * radeon_bios.c -- get a video BIOS image and check that it has ATOM
 * tables.
 *
 * Source of the image, in this order:
 *   1. a ROM file (dump it under Linux:
 *        echo 1 > /sys/bus/pci/devices/<addr>/rom
 *        cat /sys/bus/pci/devices/<addr>/rom > card.rom
 *        echo 0 > /sys/bus/pci/devices/<addr>/rom )
 *   2. TODO: the card's expansion ROM through PCI.  Linux does this with
 *      pci_map_rom(); it needs a free PCI memory window for the ROM BAR
 *      (config offset 0x30), and for some chips an extra register dance
 *      to make the ROM readable (radeon_read_disabled_bios).  Not done:
 *      no verified way yet to get such a window from expansion.library.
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

BOOL radeon_bios_read_from_card(struct RadeonState *rs)
{
    uint8 hdr[VBIOS_SIG_END];
    uint32 len;

    rs->bios_kind = RADEON_BIOS_NONE;
    if (rs->shared) {
        DRAD("VBIOS from card: not while another driver holds the card");
        return FALSE;
    }
    if (rs->family != RADEON_FAMILY_SI && rs->family != RADEON_FAMILY_CIK) {
        DRAD("VBIOS from card: only Southern/Sea Islands so far");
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
