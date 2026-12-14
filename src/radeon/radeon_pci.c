/*
 * radeon_pci.c -- find the Radeon, lock it, enable memory space, scan the
 * BARs, pick the register / VRAM / IO BAR, set MMU attributes.
 *
 * Includes the AmigaOne 64-bit-BAR repair.  READ-ONLY toward the GPU.
 */
#include "radeon/radeon_hw.h"
#include "radeon/radeon_build_family.h"
#include "radeon/radeon_cache_attrs.h"
#include "radeon/radeon_si_audio.h"
#ifndef RADEON_HOSTCHECK
#include <exec/exectags.h>
#endif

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
 * explicitly assigned a shared slot, so prefer the matching family and slot. */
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
    unsigned found = 0, same_count = 0, gpu_count = 0;
    uint32 seen[32]; unsigned nseen = 0;
    uint16 expected = radeon_hda_expected_id(rs->chip);

    if (!IPCI || !rs->pci || !expected)
        return;
    rs->pci->GetAddress(&gb, &gd, &gf);
    for (uint32 idx = 0; idx < 32; idx++) {
        struct PCIDevice *d = IPCI->FindDeviceTags(FDT_VendorID, RADEON_PCI_VENDOR_ATI,
                                                   FDT_Index, idx, TAG_DONE);
        if (!d) continue;
        UBYTE b = 0, dv = 0, f = 0;
        d->GetAddress(&b, &dv, &f);
        uint32 key = ((uint32)b << 16) | ((uint32)dv << 8) | f;
        BOOL duplicate = FALSE;
        for (unsigned j = 0; j < nseen; j++) if (seen[j] == key) duplicate = TRUE;
        if (duplicate) {
            if (d != rs->pci && d != best) IPCI->FreeDevice(d);
            continue;
        }
        seen[nseen++] = key;
        uint32 cls = d->ReadConfigLong(RAD_PCI_REVISION_CLASS) >> 8;
        if ((cls >> 16) == RAD_PCI_CLASS_DISPLAY) gpu_count++;
        if (d == rs->pci) continue;
        if (cls != 0x040300u || d->ReadConfigWord(RAD_PCI_VENDOR_ID) != RADEON_PCI_VENDOR_ATI ||
            d->ReadConfigWord(RAD_PCI_DEVICE_ID) != expected) {
            IPCI->FreeDevice(d);
            continue;
        }
        BOOL local = b == gb && dv == gd;
        found++;
        if (local) same_count++;
        if (!best || (local && !same)) {
            if (best) IPCI->FreeDevice(best);
            best = d;
            same = local;
        } else IPCI->FreeDevice(d);
    }
    if (best && (same_count > 1 || (!same && (found != 1 || gpu_count != 1)))) {
        DRAD("audio: ambiguous HDMI companion (GPU %u, HDA %u, same slot %u); skipped",
             gpu_count, found, same_count);
        IPCI->FreeDevice(best);
        return;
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
        uint32 bar0 = best->ReadConfigLong(0x10), bar1 = best->ReadConfigLong(0x14), sub = best->ReadConfigLong(0x2C);
        uint8 line = best->ReadConfigByte(0x3C), pin = best->ReadConfigByte(0x3D);
        struct PCIResourceRange *r = best->GetResourceRange(0);
        best->GetAddress(&b, &dv, &f);
        DRAD("audio: %04x:%04x rev %02x (%s) at PCI %u:%u.%u%s",
             (unsigned)vid, (unsigned)did, (unsigned)(rc & 0xFF), hda_name(did),
             (unsigned)b, (unsigned)dv, (unsigned)f,
             same ? ", same slot as the GPU" : ", unique matching companion in a separate PCI slot");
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
        DRAD("audio:   BAR raw %08lx:%08lx", (unsigned long)bar1, (unsigned long)bar0);
        BOOL memory = r && (r->Flags & PCI_RANGE_MEMORY);
        uint32 base = r ? r->BaseAddress : 0, phys = r ? r->Physical : 0, size = r ? r->Size : 0;
        if (r) best->FreeResourceRange(r);
        if (hda && memory) hda(rs, best, base, phys, size);
        IPCI->FreeDevice(best);
    }
}

/* PCI PM state is diagnostic only. Never wake a separate PCI function here. */
static int hda_pci_state(struct PCIDevice *d)
{
    if (!(d->ReadConfigWord(6) & 0x10u)) return -1;
    unsigned cap = d->ReadConfigByte(0x34) & 0xfcu;
    for (unsigned n = 0; n < 48 && cap >= 0x40 && cap <= 0xf8; n++) {
        unsigned hdr = d->ReadConfigWord(cap);
        if ((hdr & 0xffu) == 1u) return d->ReadConfigWord(cap + 4) & 3u;
        cap = (hdr >> 8) & 0xfcu;
    }
    return -1;
}

/* Same BAR repair policy as radeon.audio r14, only during SI HardwareInit.
 * On any unverified repair, do not access MMIO; leave decode and BME off.
 * The ordinary diagnostics and later mode sets never write PCI config. */
static BOOL hda_bar_repair(struct PCIDevice *d, uint32 lo, uint32 base,
                           uint32 phys, uint32 size, uint16 command)
{
    d->WriteConfigWord(4, command & ~6u);
    if (d->ReadConfigWord(4) & 6u) {
        DRAD("audio: BAR64 repair refused: cannot disable decode/BME");
        return FALSE;
    }
    d->WriteConfigLong(0x14, 0);
    struct PCIResourceRange *r = d->GetResourceRange(0);
    BOOL match = r && (r->Flags & PCI_RANGE_MEMORY) && r->BaseAddress == base &&
                 r->Physical == phys && r->Size == size;
    if (r) d->FreeResourceRange(r);
    if (!match || d->ReadConfigLong(0x14) != 0 || d->ReadConfigLong(0x10) != lo) {
        DRAD("audio: BAR64 repair FAILED; decode/BME left off, no MMIO");
        return FALSE;
    }
    d->WriteConfigWord(4, command);
    if (d->ReadConfigWord(4) != command) {
        d->WriteConfigWord(4, command & ~6u);
        DRAD("audio: BAR64 command restore FAILED; no MMIO");
        return FALSE;
    }
    DRAD("audio: SI boot BAR64 repair PASS; original PCI command restored");
    return TRUE;
}

/* Caller owns the selected HDA PCI function exclusively. */
BOOL radeon_hda_prepare_bar(struct PCIDevice *d, uint32 base, uint32 phys,
                            uint32 size, BOOL early)
{
    uint16 cmd = d->ReadConfigWord(4);
    uint32 lo = d->ReadConfigLong(0x10), hi = d->ReadConfigLong(0x14);
    int pm = hda_pci_state(d);
    DRAD("audio: HDA PCI snapshot PM D%d (-1=no PM capability), BAR %08lx:%08lx",
         pm, (unsigned long)hi, (unsigned long)lo);
    if (!(cmd & 2u) || pm > 0 || !radeon_hda_bar_matches(lo, phys, base, size)) {
        DRAD("audio: HDA MMIO skipped: disabled decode, power state or BAR mismatch");
        return FALSE;
    }
    if (hi != 0 && (!early || pm != 0 || hi != 0xffffffffu ||
                    !hda_bar_repair(d, lo, base, phys, size, cmd))) {
        DRAD("audio: HDA MMIO skipped: invalid/unsupported BAR64 high dword");
        return FALSE;
    }
    return TRUE;
}

void radeon_hda_snapshot(struct RadeonState *rs, struct PCIDevice *d,
                         uint32 base, uint32 phys, uint32 size, BOOL early)
{
    if (rs->shared || !rs->pci_locked) return;
    if (!d->Lock(PCI_LOCK_EXCLUSIVE)) {
        DRAD("audio: HDA snapshot skipped (controller owned by another driver)");
        return;
    }
    if (d->ReadConfigWord(RAD_PCI_VENDOR_ID) != RADEON_PCI_VENDOR_ATI ||
        d->ReadConfigWord(RAD_PCI_DEVICE_ID) != radeon_hda_expected_id(rs->chip) ||
        (d->ReadConfigLong(RAD_PCI_REVISION_CLASS) >> 8) != 0x040300u) {
        DRAD("audio: HDA identity changed; no MMIO");
        goto out;
    }
    struct PCIResourceRange *range = d->GetResourceRange(0);
    BOOL same = range && (range->Flags & PCI_RANGE_MEMORY) && range->BaseAddress == base &&
                range->Physical == phys && range->Size == size;
    if (range) d->FreeResourceRange(range);
    if (!same) {
        DRAD("audio: HDA resource changed; no MMIO");
        goto out;
    }
    if (!radeon_hda_prepare_bar(d, base, phys, size,
        early && radeon_family_of_chip(rs->chip) == RADEON_FAMILY_SI)) goto out;
    if (!radeon_mmu_set_attrs(rs->IExec, base, size, MEMATTRF_WRITETHROUGH,
                             MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED)) goto out;
    /* Verify every page before using the CPU mapping. No HDA writes. */
    struct ExecBase *sys = *(struct ExecBase **)4;
    struct MMUIFace *mmu = (struct MMUIFace *)rs->IExec->GetInterface((struct Library *)sys, "mmu", 1, NULL);
    if (!mmu) goto out;
    BOOL mapped = TRUE;
    for (uint32 off = 0; off < size; ) {
        uint32 attrs = mmu->GetMemoryAttrs((APTR)(base + off), 0);
        if ((attrs & (MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED | MEMATTRF_WRITETHROUGH)) !=
            (MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED)) mapped = FALSE;
        uint32 step = 4096u - ((base + off) & 4095u);
        if (step >= size - off) break;
        off += step;
    }
    rs->IExec->DropInterface((struct Interface *)mmu);
    if (!mapped) {
        DRAD("audio: HDA MMU attributes not verified; no MMIO");
        goto out;
    }
    uint32 cap = rad_mmio_read32(base), pay = rad_mmio_read32(base + 4);
    uint32 ctl = rad_mmio_read32(base + 8), sts = rad_mmio_read32(base + 12);
    DRAD("audio: HDA snapshot raw %08lx %08lx %08lx %08lx; version %u.%u GCAP %04x %s (read only)",
         (unsigned long)cap, (unsigned long)pay, (unsigned long)ctl, (unsigned long)sts,
         (unsigned)(cap >> 24), (unsigned)((cap >> 16) & 255u), (unsigned)(cap & 65535u),
         radeon_hda_caps_valid(cap) ? "PASS" : "INVALID");
out:
    d->Unlock();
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

#ifndef RADEON_HOSTCHECK
static uint32_t radeon_page_attrs(void *opaque,uintptr_t address)
{
    struct MMUIFace *mmu=opaque;
    return mmu->GetMemoryAttrs((APTR)address,0);
}
#endif
/* A positive result applies only to the immutable, driver-owned BAR mapping.
 * Do not change GTT/system RAM attributes, nor guess from a heap number. */
BOOL radeon_mmu_ci_range(struct ExecIFace *IExec,uint32 addr,uint32 size)
{
#ifdef RADEON_HOSTCHECK
    (void)IExec;(void)addr;(void)size;return FALSE;
#else
    uint32 page=0;
    if(!IExec->GetCPUInfoTags||!IExec->SuperState||!IExec->UserState)return FALSE;
    IExec->GetCPUInfoTags(GCIT_ExecPageSize,&page,TAG_DONE);
    struct MMUIFace *mmu=(struct MMUIFace *)IExec->GetInterface((struct Library *)IExec->Data.LibBase,"mmu",1,NULL);
    if(!mmu)return FALSE;
    BOOL ok=FALSE;
    if(mmu->GetMemoryAttrs){
        APTR stack=IExec->SuperState();
        ok=radeon_ci_range(addr,size,page,radeon_page_attrs,mmu);
        if(stack)IExec->UserState(stack);
    }
    IExec->DropInterface((struct Interface *)mmu);
    return ok;
#endif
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
