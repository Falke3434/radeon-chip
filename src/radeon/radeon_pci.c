/*
 * radeon_pci.c -- find the Radeon, lock it, enable memory space, scan the
 * BARs, pick the register / VRAM / IO BAR, set MMU attributes.
 *
 * Includes the AmigaOne 64-bit-BAR repair.  READ-ONLY toward the GPU.
 */
#include "radeon/radeon_hw.h"
#include "radeon/radeon_build_family.h"

/* ------------------------------------------------------------------------
 * Device ID -> chip.  The table itself is generated from Linux
 * drm_pciids.h into src/radeon/radeon_ids.c.
 * ---------------------------------------------------------------------- */
const struct RadeonIdEntry *radeon_id_lookup(uint16 device)
{
    for (const struct RadeonIdEntry *e = radeon_id_table; e->chip != CHIP_LAST; e++)
        if (e->device == device)
            return e;
    return NULL;
}

/* Names in Linux enum radeon_family order (radeon_family.h). */
static const char *const radeon_chip_names[] = {
    "r100", "rv100", "rs100", "rv200", "rs200", "r200", "rv250", "rs300",
    "rv280", "r300", "r350", "rv350", "rv380", "r420", "r423", "rv410",
    "rs400", "rs480", "rs600", "rs690", "rs740", "rv515", "r520", "rv530",
    "rv560", "rv570", "r580", "r600", "rv610", "rv630", "rv670", "rv620",
    "rv635", "rs780", "rs880", "rv770", "rv730", "rv710", "rv740", "cedar",
    "redwood", "juniper", "cypress", "hemlock", "palm", "sumo", "sumo2",
    "barts", "turks", "caicos", "cayman", "aruba", "tahiti", "pitcairn",
    "verde", "oland", "hainan", "bonaire", "kaveri", "kabini", "hawaii",
    "mullins"
};
typedef char radeon_chip_names_complete[
    (sizeof(radeon_chip_names) / sizeof(radeon_chip_names[0]) == CHIP_LAST) ? 1 : -1];

const char *radeon_chip_name(enum radeon_family chip)
{
    if ((unsigned)chip < CHIP_LAST)
        return radeon_chip_names[chip];
    return "unknown";
}

/* Discrete chips only.  Chipset/APU graphics (RS6xx/RS7xx/RS8xx, Palm,
 * Sumo, Aruba, Kaveri, Kabini, Mullins) map to UNKNOWN: they cannot be in
 * a slot, and some of them use other units for CONFIG_MEMSIZE (bytes on
 * Palm/Sumo, evergreen_mc_init()), so treating them like their discrete
 * siblings would give wrong results. */
enum RadeonFamily radeon_family_of_chip(enum radeon_family chip)
{
    switch (chip) {
    case CHIP_RV515: case CHIP_R520: case CHIP_RV530: case CHIP_RV560:
    case CHIP_RV570: case CHIP_R580:
        return RADEON_FAMILY_R5XX;
    case CHIP_R600: case CHIP_RV610: case CHIP_RV630: case CHIP_RV670:
    case CHIP_RV620: case CHIP_RV635:
        return RADEON_FAMILY_R600;
    case CHIP_RV770: case CHIP_RV730: case CHIP_RV710: case CHIP_RV740:
        return RADEON_FAMILY_R700;
    case CHIP_CEDAR: case CHIP_REDWOOD: case CHIP_JUNIPER: case CHIP_CYPRESS:
    case CHIP_HEMLOCK:
        return RADEON_FAMILY_EVERGREEN;
    case CHIP_BARTS: case CHIP_TURKS: case CHIP_CAICOS: case CHIP_CAYMAN:
        return RADEON_FAMILY_NI;
    case CHIP_TAHITI: case CHIP_PITCAIRN: case CHIP_VERDE: case CHIP_OLAND:
    case CHIP_HAINAN:
        return RADEON_FAMILY_SI;
    case CHIP_BONAIRE: case CHIP_HAWAII:
        return RADEON_FAMILY_CIK;
    default:
        return RADEON_FAMILY_UNKNOWN;
    }
}

/* Number of CRTCs, as radeon_asic_init() sets rdev->num_crtc for the
 * discrete chips handled here: 2 up to R700 (no RADEON_SINGLE_CRTC chip in
 * the table), Cedar/Caicos 4, Oland 2, Hainan 0, the rest 6. */
int radeon_num_crtc(enum radeon_family chip)
{
    switch (radeon_family_of_chip(chip)) {
    case RADEON_FAMILY_UNKNOWN:
        return 0;
    case RADEON_FAMILY_R5XX: case RADEON_FAMILY_R600: case RADEON_FAMILY_R700:
        return 2;
    default:
        break;
    }
    switch (chip) {
    case CHIP_CEDAR: case CHIP_CAICOS: return 4;
    case CHIP_OLAND:                   return 2;
    case CHIP_HAINAN:                  return 0;
    default:                           return 6;
    }
}

const char *radeon_family_name(enum RadeonFamily f)
{
    switch (f) {
    case RADEON_FAMILY_R5XX:      return "R5xx (X1000)";
    case RADEON_FAMILY_R600:      return "R600 (HD 2000/3000)";
    case RADEON_FAMILY_R700:      return "R700 (HD 4000)";
    case RADEON_FAMILY_EVERGREEN: return "Evergreen (HD 5000)";
    case RADEON_FAMILY_NI:        return "Northern Islands (HD 6000)";
    case RADEON_FAMILY_SI:        return "Southern Islands (GCN 1)";
    case RADEON_FAMILY_CIK:       return "Sea Islands (GCN 2)";
    default:                      return "unknown";
    }
}

/* Which BAR holds the registers.  Linux radeon_device_init():
 * BAR5 for family >= CHIP_BONAIRE, otherwise BAR2. */
int radeon_reg_bar_index(enum radeon_family chip)
{
    if (radeon_family_of_chip(chip) == RADEON_FAMILY_UNKNOWN) return -1;
    return (chip >= CHIP_BONAIRE) ? 5 : 2;
}

/* ------------------------------------------------------------------------
 * MMU attributes (copy of chip_immu_update, minus the DCHIP plumbing).
 * W/I and W/G are mutually exclusive on PPC, hence clear+set in one call.
 * ---------------------------------------------------------------------- */
BOOL radeon_mmu_set_attrs(struct ExecIFace *IExec, uint32 addr, uint32 size,
                          uint32 clear_mask, uint32 set_mask)
{
    struct ExecBase *SysBase = *(struct ExecBase **)4;
    struct MMUIFace *IMMU = (struct MMUIFace *)
        IExec->GetInterface((struct Library *)SysBase, "mmu", 1, NULL);
    if (!IMMU) {
        DRAD("MMU interface unavailable -- cache attributes NOT applied");
        return FALSE;
    }

    /* Only touch the mapping if something changes.  Matters in shared
     * mode, where the running driver has normally set these bits already. */
    IExec->Forbid();
    uint32 existing = IMMU->GetMemoryAttrs((APTR)addr, 0);
    uint32 newattrs = (existing & ~clear_mask) | set_mask;
    if (newattrs != existing)
        IMMU->SetMemoryAttrs((APTR)addr, size, newattrs);
    IExec->Permit();

    IExec->DropInterface((struct Interface *)IMMU);
    if (newattrs != existing)
        DRAD("MMU: 0x%08lx +0x%lx attrs 0x%lx -> 0x%lx",
             (unsigned long)addr, (unsigned long)size,
             (unsigned long)existing, (unsigned long)newattrs);
    else
        DRAD("MMU: 0x%08lx +0x%lx attrs 0x%lx already set",
             (unsigned long)addr, (unsigned long)size, (unsigned long)existing);
    return TRUE;
}

/* AmigaOne PCI probe bug: 64-bit BARs keep 0xFFFFFFFF in the high dword.
 * Cards with big VRAM apertures use
 * 64-bit prefetchable BARs, so this matters here.
 * Shared mode: the BARs belong to the running driver, so only report. */
static void radeon_repair_bar64(struct RadeonState *rs)
{
    struct PCIDevice *pci = rs->pci;
    for (int b = 0; b < 6; b++) {
        uint32 off = PCI_BASE_ADDRESS_0 + b * 4;
        uint32 lo  = pci->ReadConfigLong(off);
        if ((lo & 0x1u) == 0 && (lo & 0x6u) == 0x4u) {
            if (b == 5) break;
            uint32 hi = pci->ReadConfigLong(off + 4);
            if (hi == 0xFFFFFFFFu) {
                if (rs->shared) {
                    DRAD("BAR%d high dword is 0xFFFFFFFF (AmigaOne probe bug), "
                         "not repaired: card in use", b);
                } else {
                    DRAD("BAR%d high dword is 0xFFFFFFFF (AmigaOne probe bug), zeroing", b);
                    pci->WriteConfigLong(off + 4, 0);
                }
            }
            b++;
        }
    }
}

static void radeon_scan_bars(struct RadeonState *rs)
{
    for (int i = 0; i < 6; i++) {
        struct RadeonBar *b = &rs->bars[i];
        b->valid = FALSE; b->base = b->physical = b->size = b->flags = 0;

        struct PCIResourceRange *r = rs->pci->GetResourceRange(i);
        if (!r) { DRAD("BAR%d: not present", i); continue; }

        b->base     = r->BaseAddress;
        b->physical = r->Physical;
        b->size     = r->Size;
        b->flags    = r->Flags;
        b->valid    = TRUE;

        const char *type = "UNKNOWN";
        if (r->Flags & PCI_RANGE_IO) type = "I/O";
        else if (r->Flags & PCI_RANGE_MEMORY)
            type = (r->Flags & PCI_RANGE_PREFETCH) ? "MEM+PREFETCH" : "MEM";
        DRAD("BAR%d: %s base=0x%08lx phys=0x%08lx size=0x%lx",
             i, type, (unsigned long)r->BaseAddress,
             (unsigned long)r->Physical, (unsigned long)r->Size);

        rs->pci->FreeResourceRange(r);
    }
}

static BOOL radeon_pci_setup(struct RadeonState *rs);

/* expansion/pci.h offers FDT_Index to walk all matches; the header does
 * not say whether it counts from 0 or 1, so indices 0..31 are all tried
 * and an empty index does not end the scan.  Only display controllers
 * (class 03) count: a Radeon also has an HDMI audio function with the
 * ATI vendor ID. */
struct PCIDevice *radeon_pci_find_gpu(struct PCIIFace *IPCI, uint16 want_device)
{
    for (uint32 idx = 0; idx < 32; idx++) {
        struct PCIDevice *d = IPCI->FindDeviceTags(FDT_VendorID, RADEON_PCI_VENDOR_ATI,
                                                   FDT_Index, idx, TAG_DONE);
        if (!d) continue;
        if ((d->ReadConfigLong(RAD_PCI_REVISION_CLASS) >> 24) != RAD_PCI_CLASS_DISPLAY) {
            IPCI->FreeDevice(d);
            continue;
        }
        uint16 dev = d->ReadConfigWord(RAD_PCI_DEVICE_ID);
        if (want_device ? (dev == want_device) : (radeon_id_lookup(dev) != NULL))
            return d;
        IPCI->FreeDevice(d);
    }
    return NULL;
}

/* 0.62: the HDMI/DP audio function of the card (HD Audio controller,
 * class 04 subclass 03) -- read only, PCI configuration space.  On real
 * hardware it is function 1 of the GPU's slot; in QEMU a passed-through
 * function appears in a slot of its own unless it was given
 * multifunction=on, so any ATI HD Audio device counts, the same slot first. */
static const char *hda_name(uint16 dev)
{
    switch (dev) {
    case 0xaaa0: return "Tahiti HDMI Audio";
    case 0xaab0: return "Cape Verde/Pitcairn/Oland HDMI Audio";
    case 0xaac0: return "Bonaire HDMI Audio";
    case 0xaac8: return "Hawaii HDMI Audio";
    case 0xaad8: return "Tonga HDMI Audio";
    case 0xaae0: return "Baffin HDMI Audio";
    case 0xaaf0: return "Ellesmere HDMI Audio";
    case 0xaa98: return "Caicos HDMI Audio";
    case 0xaa90: return "Turks HDMI Audio";
    case 0xaa88: return "Barts HDMI Audio";
    case 0xaa80: return "Cayman HDMI Audio";
    case 0xaa68: return "Cedar HDMI Audio";
    case 0xaa60: return "Redwood HDMI Audio";
    case 0xaa58: return "Juniper HDMI Audio";
    case 0xaa50: return "Cypress HDMI Audio";
    default:     return "HD Audio";
    }
}

void radeon_pci_audio_report(struct RadeonState *rs, radeon_hda_hook hda)
{
    struct PCIIFace *IPCI = rs->IPCI;
    struct PCIDevice *best = NULL;
    UBYTE gb = 0, gd = 0, gf = 0;
    BOOL same = FALSE;
    int found = 0;

    if (!IPCI || !rs->pci)
        return;
    rs->pci->GetAddress(&gb, &gd, &gf);
    for (uint32 idx = 0; idx < 32; idx++) {
        struct PCIDevice *d = IPCI->FindDeviceTags(FDT_VendorID, RADEON_PCI_VENDOR_ATI,
                                                   FDT_Index, idx, TAG_DONE);
        if (!d || d == rs->pci)
            continue;
        if ((d->ReadConfigLong(RAD_PCI_REVISION_CLASS) >> 16) != 0x0403) {
            IPCI->FreeDevice(d);
            continue;
        }
        UBYTE b = 0, dv = 0, f = 0;
        d->GetAddress(&b, &dv, &f);
        found++;
        if (!best || (b == gb && dv == gd && !same)) {
            if (best) IPCI->FreeDevice(best);
            best = d;
            same = (b == gb && dv == gd);
        } else
            IPCI->FreeDevice(d);
    }
    if (!best) {
        DRAD("audio: no HD Audio function of the card visible on the PCI bus "
             "(HDMI/DP sound needs it; in QEMU pass function .1 of the card through as well)");
        return;
    }
    {
        UBYTE b = 0, dv = 0, f = 0;
        uint16 vid = best->ReadConfigWord(RAD_PCI_VENDOR_ID), did = best->ReadConfigWord(RAD_PCI_DEVICE_ID);
        uint16 cmd = best->ReadConfigWord(0x04), sts = best->ReadConfigWord(0x06);
        uint32 rc = best->ReadConfigLong(RAD_PCI_REVISION_CLASS);
        uint32 bar0 = best->ReadConfigLong(0x10), sub = best->ReadConfigLong(0x2C);
        uint8 line = best->ReadConfigByte(0x3C), pin = best->ReadConfigByte(0x3D);
        struct PCIResourceRange *r = best->GetResourceRange(0);
        best->GetAddress(&b, &dv, &f);
        DRAD("audio: %04x:%04x rev %02x (%s) at PCI %u:%u.%u%s",
             (unsigned)vid, (unsigned)did, (unsigned)(rc & 0xFF), hda_name(did),
             (unsigned)b, (unsigned)dv, (unsigned)f,
             same ? ", same slot as the GPU" : ", other slot than the GPU (QEMU without multifunction=on?)");
        DRAD("audio:   subsystem %04lx:%04lx, class %06lx, command 0x%04x (memory %s, bus master %s, INTx %s), status 0x%04x",
             (unsigned long)(sub & 0xFFFF), (unsigned long)(sub >> 16), (unsigned long)(rc >> 8),
             (unsigned)cmd, (cmd & 2) ? "on" : "off", (cmd & 4) ? "on" : "off",
             (cmd & 0x400) ? "disabled" : "enabled", (unsigned)sts);
        if (r)
            DRAD("audio:   BAR0 0x%08lx, %lu KB (register BAR of the HDA controller)%s",
                 (unsigned long)r->BaseAddress, (unsigned long)(r->Size >> 10),
                 (bar0 & 4) ? ", 64 bit" : "");
        else
            DRAD("audio:   BAR0 raw 0x%08lx (no resource range)", (unsigned long)bar0);
        DRAD("audio:   interrupt line %u, pin %c%s", (unsigned)line,
             pin >= 1 && pin <= 4 ? (char)('A' + pin - 1) : '-',
             line == 0xFF ? " -- not set up by the firmware" : "");
        if (found > 1)
            DRAD("audio:   %d ATI HD Audio functions found, the first is shown", found);
        if (hda && r && (r->Flags & PCI_RANGE_MEMORY))
            hda(rs, best, r->BaseAddress, r->Size);
        if (r)
            best->FreeResourceRange(r);
        IPCI->FreeDevice(best);
    }
}

BOOL radeon_pci_open(struct RadeonState *rs, uint16 want_device)
{
    struct ExecIFace *IExec = rs->IExec;

    rs->vram_bar = rs->reg_bar = rs->io_bar = -1;

    rs->ExpBase = IExec->OpenLibrary("expansion.library", 54);
    if (!rs->ExpBase) { DRAD("expansion.library 54 not available"); return FALSE; }

    rs->IPCI = (struct PCIIFace *)IExec->GetInterface(rs->ExpBase, "pci", 1, NULL);
    if (!rs->IPCI) { DRAD("no PCI interface"); goto fail; }

    rs->pci = radeon_pci_find_gpu(rs->IPCI, want_device);
    if (!rs->pci) {
        if (want_device)
            DRAD("no ATI/AMD display controller with device ID %04x", (unsigned)want_device);
        else
            DRAD("no supported Radeon display controller found");
        goto fail;
    }

    if (!radeon_pci_setup(rs))
        goto fail;
    return TRUE;

fail:
    radeon_pci_close(rs);
    return FALSE;
}

/* Driver path: PCIGraphics.card (through the board hook) already knows
 * the device.  The driver needs the card for itself, so it requires the
 * exclusive lock (rs->require_exclusive). */
BOOL radeon_pci_attach(struct RadeonState *rs, struct PCIDevice *dev)
{
    struct ExecIFace *IExec = rs->IExec;

    rs->vram_bar = rs->reg_bar = rs->io_bar = -1;
    if (!dev) { DRAD("no PCI device given"); return FALSE; }

    rs->ExpBase = IExec->OpenLibrary("expansion.library", 54);
    if (!rs->ExpBase) { DRAD("expansion.library 54 not available"); return FALSE; }
    rs->IPCI = (struct PCIIFace *)IExec->GetInterface(rs->ExpBase, "pci", 1, NULL);
    if (!rs->IPCI) { DRAD("no PCI interface"); goto fail; }

    rs->pci = dev;
    if (!radeon_pci_setup(rs))
        goto fail;
    return TRUE;

fail:
    radeon_pci_close(rs);
    return FALSE;
}

/* Common part after the device is known: IDs, lock, memory space, BARs. */
static BOOL radeon_pci_setup(struct RadeonState *rs)
{
    rs->vendor = rs->pci->ReadConfigWord(RAD_PCI_VENDOR_ID);
    rs->device = rs->pci->ReadConfigWord(RAD_PCI_DEVICE_ID);
    uint32 cr  = rs->pci->ReadConfigLong(RAD_PCI_REVISION_CLASS);
    rs->revision = (uint8)(cr & 0xFF);
    DRAD("PCI %04x:%04x rev %02x class %02x", (unsigned)rs->vendor,
         (unsigned)rs->device, (unsigned)rs->revision, (unsigned)(cr >> 24));

    if ((cr >> 24) != RAD_PCI_CLASS_DISPLAY) {
        DRAD("device is not a display controller -- pass a device ID");
        return FALSE;
    }

#if defined(RADEON_BUILD_NI) || defined(RADEON_BUILD_SI) || defined(RADEON_BUILD_CIK)
    const struct RadeonIdEntry *id = radeon_id_lookup(rs->device);
    if (rs->vendor != 0x1002 || !id || radeon_family_of_chip(id->chip) !=
#if defined(RADEON_BUILD_NI)
        RADEON_FAMILY_NI
#elif defined(RADEON_BUILD_SI)
        RADEON_FAMILY_SI
#else
        RADEON_FAMILY_CIK
#endif
        ) {
        DRAD("wrong driver build (%s); stopping before PCI lock or configuration writes", RAD_BUILD_NAME);
        return FALSE;
    }
#endif
    /* Free card: take it exclusively.  Card held by another driver
     * (RadeonHD.chip, RadeonRX.chip): do not lock, switch to shared mode,
     * which is strictly read-only (see radeon_hw.h).  The chip driver sets
     * require_exclusive and gives up instead. */
    if (rs->pci->Lock(PCI_LOCK_EXCLUSIVE)) {
        rs->pci_locked = TRUE;
        rs->shared = FALSE;
    } else if (rs->require_exclusive) {
        DRAD("card is in use by another driver -- cannot take it over");
        return FALSE;
    } else {
        rs->shared = TRUE;
        DRAD("card is in use by another driver: shared mode, read-only "
             "(no PCI config writes, no register writes)");
    }

    uint16 cmd = rs->pci->ReadConfigWord(PCI_COMMAND);
    rs->mem_space_off = !(cmd & PCI_COMMAND_MEMORY);
    if (rs->mem_space_off) {
        if (rs->shared) {
            DRAD("PCI COMMAND 0x%04x: memory space is off and the card is in use, "
                 "leaving it off -- registers will not be read", (unsigned)cmd);
        } else {
            rs->pci->WriteConfigWord(PCI_COMMAND, cmd | PCI_COMMAND_MEMORY);
            rs->mem_space_off = FALSE;
            DRAD("PCI COMMAND 0x%04x -> 0x%04x (memory space on)",
                 (unsigned)cmd, (unsigned)(cmd | PCI_COMMAND_MEMORY));
        }
    }

    radeon_repair_bar64(rs);
    radeon_scan_bars(rs);

    /* BAR0 = VRAM aperture (Linux *_mc_init(): aper_base =
     * pci_resource_start(pdev, 0)).  The register BAR depends on the chip,
     * so it is chosen later by radeon_hw_probe() once the chip is known. */
    if (rs->bars[0].valid && (rs->bars[0].flags & PCI_RANGE_MEMORY)) {
        rs->vram_bar      = 0;
        rs->vram_base     = rs->bars[0].base;
        rs->vram_aperture = rs->bars[0].size;
    }
    /* First I/O BAR, as Linux radeon_device_init() looks for it.  Only
     * reported: on AmigaOS its base is a PCI port number, not a CPU
     * address, so ATOM IIO goes over MMIO (radeon_atom_glue.c). */
    for (int i = 0; i < 6; i++)
        if (rs->bars[i].valid && (rs->bars[i].flags & PCI_RANGE_IO)) {
            rs->io_bar  = i;
            rs->io_base = rs->bars[i].base;
            rs->io_size = rs->bars[i].size;
            break;
        }
    return TRUE;
}

void radeon_pci_close(struct RadeonState *rs)
{
    struct ExecIFace *IExec = rs->IExec;
    if (rs->pci && rs->pci_locked) { rs->pci->Unlock(); rs->pci_locked = FALSE; }
    rs->pci = NULL;
    if (rs->IPCI) { IExec->DropInterface((struct Interface *)rs->IPCI); rs->IPCI = NULL; }
    if (rs->ExpBase) { IExec->CloseLibrary(rs->ExpBase); rs->ExpBase = NULL; }
}

/* ------------------------------------------------------------------------
 * Read-only MMU attribute query, used by radeon_probe to show how the
 * running driver (RadeonHD.chip / radeon.chip) mapped VRAM and registers.
 * Bits per <exec/memory.h>: WT = 1<<0, CI = 1<<1, M(coherent) = 1<<2,
 * G = 1<<3.
 * ---------------------------------------------------------------------- */
uint32 radeon_mmu_get_attrs(struct ExecIFace *IExec, uint32 addr)
{
    struct ExecBase *SysBase = *(struct ExecBase **)4;
    struct MMUIFace *IMMU = (struct MMUIFace *)
        IExec->GetInterface((struct Library *)SysBase, "mmu", 1, NULL);
    uint32 a;
    if (!IMMU) return 0xFFFFFFFFu;
    a = IMMU->GetMemoryAttrs((APTR)addr, 0);
    IExec->DropInterface((struct Interface *)IMMU);
    return a;
}

/* evergreen_fix_pci_max_read_req_size: PCIe capability, Device Control. */
int radeon_cayman_mrrs(struct RadeonState *rs)
{
    unsigned off, n;
    if (!rs || rs->chip != CHIP_CAYMAN || rs->shared || !rs->pci || !rs->pci_locked) return -1;
    if (!(rs->pci->ReadConfigWord(6) & 0x10)) return -1;
    off = rs->pci->ReadConfigByte(0x34) & 0xfc;
    for (n=0; n<48 && off>=0x40 && off<=0xfc; n++) {
        unsigned id=rs->pci->ReadConfigByte(off);
        if (id==0x10 && off<=0xf4) {
            uint16 ctl=rs->pci->ReadConfigWord(off+8), next;
            unsigned code=(ctl>>12)&7;
            if (ctl==0xffff) return -1;
            if (code!=0 && code<6) { DRAD("cayman: PCIe MRRS unchanged %u bytes",128u<<code); return 0; }
            next=(ctl & ~0x7000u)|0x2000u;
            rs->pci->WriteConfigWord(off+8,next);
            if (rs->pci->ReadConfigWord(off+8)!=next) return -1;
            DRAD("cayman: PCIe MRRS corrected to 512 bytes (old encoding %u)",code);
            return 1;
        }
        off=rs->pci->ReadConfigByte(off+1)&0xfc;
    }
    return -1;
}
