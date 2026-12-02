/* SPDX-License-Identifier: MIT */
/*
 * rchip_bridge.c -- 0.61: blind prefetch on a PLX PEX 8111 / 8112
 * PCI-to-PCIe bridge above the card, as RadeonHD.chip 3.7 does it
 * (FUN_010a397c of the binary, log "Enabling blind prefetch on the PEX
 * 811x bridge"): such a bridge connects a PCIe card to a classic PCI bus
 * (adapter boards).  Without blind prefetch it fetches only what the CPU
 * asks for at that moment, so every read from the card crosses the bridge
 * on its own -- with it, reads from card memory are much faster.
 *
 * What RadeonHD.chip does, step by step (PCIDevice methods from the
 * decompilation):
 *   the bridges are found by walking up from the card: the bridge whose
 *   secondary bus (config 0x19) is the card's bus, then its own bus, ...;
 *   the first PLX bridge on that way gets:
 *   PEX 8112 (ID 0x811210B5): config 0x48 |= 1; indirect register 0x0C
 *     (index 0x84, data 0x88) |= 0x40000000;
 *   PEX 8111 (ID 0x811110B5): config 0x48 |= 1; indirect register 0x0C:
 *     bits 27..28 = 1 (pex8112SetPPS(1), prefetch size); latency timer
 *     (config 0x0D) = 0xFF.
 * Not taken over: RadeonHD.chip also clears the ISA and VGA enable bits of
 * every bridge's control register (config 0x3E &= 0xFFF3) on the way up;
 * that has nothing to do with prefetching.
 * No PLX bridge (X1000, X5000, QEMU): nothing is changed.
 */
#include "rchip/rchip.h"
#include <proto/expansion.h>
#include <expansion/pci.h>

#define PLX_PEX8111   0x811110B5u
#define PLX_PEX8112   0x811210B5u

static uint32 pex_indirect_read(struct PCIDevice *d, uint32 reg)
{
    d->WriteConfigLong(0x84, reg);
    return d->ReadConfigLong(0x88);
}

static void pex_indirect_write(struct PCIDevice *d, uint32 reg, uint32 v)
{
    d->WriteConfigLong(0x84, reg);
    d->WriteConfigLong(0x88, v);
}

/* the bridge whose secondary bus is bus, or NULL */
static struct PCIDevice *bridge_above(struct PCIIFace *IPCI, UBYTE bus)
{
    for (uint32 i = 0; i < 256; i++) {
        struct PCIDevice *d = IPCI->FindDeviceTags(FDT_Index, i, TAG_DONE);
        if (!d)
            return NULL;
        if ((d->ReadConfigByte(0x0E) & 0x7F) == 1 && d->ReadConfigByte(0x19) == bus)
            return d;
        IPCI->FreeDevice(d);
    }
    return NULL;
}

void rchip_bridge_prefetch(struct RChip *rc)
{
    struct ExecIFace *IExec = rc->IExec;
    struct RadeonState *rs = &rc->rs;
    struct Library *ExpBase;
    struct PCIIFace *IPCI;
    UBYTE bus = 0, dev = 0, fn = 0;

    if (!rs->pci || rs->shared)
        return;
    ExpBase = IExec->OpenLibrary("expansion.library", 50);
    if (!ExpBase)
        return;
    IPCI = (struct PCIIFace *)IExec->GetInterface(ExpBase, "pci", 1, NULL);
    if (!IPCI) {
        IExec->CloseLibrary(ExpBase);
        return;
    }
    rs->pci->GetAddress(&bus, &dev, &fn);
    for (int depth = 0; depth < 8; depth++) {
        struct PCIDevice *br = bridge_above(IPCI, bus);
        if (!br)
            break;
        uint32 id = br->ReadConfigLong(0x00);
        UBYTE bb = 0, bd = 0, bf = 0;
        br->GetAddress(&bb, &bd, &bf);
        if (id == PLX_PEX8112) {
            DCHIP("pci: enabling blind prefetch on the PEX 8112 bridge (PCI %u:%u.%u)",
                  (unsigned)bb, (unsigned)bd, (unsigned)bf);
            br->WriteConfigLong(0x48, br->ReadConfigLong(0x48) | 1);
            pex_indirect_write(br, 0x0C, pex_indirect_read(br, 0x0C) | 0x40000000u);
            IPCI->FreeDevice(br);
            break;
        }
        if (id == PLX_PEX8111) {
            DCHIP("pci: enabling blind prefetch on the PEX 8111 bridge (PCI %u:%u.%u)",
                  (unsigned)bb, (unsigned)bd, (unsigned)bf);
            br->WriteConfigLong(0x48, br->ReadConfigLong(0x48) | 1);
            pex_indirect_write(br, 0x0C, (pex_indirect_read(br, 0x0C) & 0xE7FFFFFFu) | (1u << 27));
            br->WriteConfigByte(0x0D, 0xFF);
            IPCI->FreeDevice(br);
            break;
        }
        DCHIP_V("pci: bridge %u:%u.%u (ID 0x%08lx) above the card: no PLX PEX 811x",
                (unsigned)bb, (unsigned)bd, (unsigned)bf, (unsigned long)id);
        bus = bb;
        IPCI->FreeDevice(br);
    }
    IExec->DropInterface((struct Interface *)IPCI);
    IExec->CloseLibrary(ExpBase);
}
