/* SPDX-License-Identifier: MIT */
/*
 * rchip_board.c -- RadeonBoard resident and PCIGraphics.card hooks.
 *
 * The RadeonBoard NT_RESOURCE resident (pri 65) runs before
 * graphics.library (pri 63).  It looks for a Radeon display controller
 * listed in radeon_id_table, then hooks PCIGraphics.card's FindCard and
 * InitBoard methods via SetMethod so that device is handed to
 * radeon.chip when graphics.library asks PCIGraphics.card to enumerate
 * boards.  RadeonHD.chip (CardPatch) and RadeonRX.chip (RXCardPatch) use
 * the same approach, which is why radeon.chip can have its own name.
 */

#include "rchip/rchip.h"
#include "radeon/radeon_module.h"

/* -----------------------------------------------------------------------
 * ROM tag names
 * ----------------------------------------------------------------------- */
static const char board_name[]  __attribute__((used)) = RAD_BUILD_BOARD;
static const char board_idstr[] __attribute__((used)) =
    "$VER: " RAD_BUILD_BOARD " " RCHIP_VERSION " (" RADEON_RELEASE_DATE ")\r\n";

/* -----------------------------------------------------------------------
 * Boot-local structure -- keeps the current PCI device pointer between the
 * board_init resident and the SetMethod hook callbacks.
 * ----------------------------------------------------------------------- */
struct RadeonPatch {
    struct PCIDevice *pciDev;         /* Radeon display controller handle */
    struct Library   *ExpBase;        /* kept open for the PCI interface */
    struct PCIIFace  *IPCI;           /* owns pciDev for this OS instance */
    struct Library   *chipLib;        /* one pinned reference for BoardInfo callbacks */
    APTR              orig_FindCard;  /* saved original FindCard method */
    APTR              orig_InitBoard; /* saved original InitBoard method */
};

/* Global pointer -- set during board_init, used by hook functions */
static struct RadeonPatch patch_storage;
static struct RadeonPatch *g_patch = NULL;
static ULONG boot_entries;

BOOL rchip_boot_after_reset(void) { return boot_entries > 1; }

/* Forward declaration */
static APTR board_init(void);

/* -----------------------------------------------------------------------
 * board_romtag -- RadeonBoard resident.
 * ----------------------------------------------------------------------- */
static const struct Resident board_romtag __attribute__((used, section(".rodata"))) = {
    RTC_MATCHWORD,
    (struct Resident *)&board_romtag,
    (APTR)(&board_romtag + 1),
    RTF_NATIVE | RTF_COLDSTART,
    RCHIP_VER_MAJOR,
    NT_RESOURCE,
    65,
    (CONST_STRPTR)board_name,
    (CONST_STRPTR)board_idstr,
    (APTR)board_init,
};

/* -----------------------------------------------------------------------
 * hook_FindCard -- SetMethod replacement for PCIGraphics.card offset 76.
 *
 * PCIGraphics.card's FindCard scans its hardcoded PCI device table.
 * Our hook runs first: if the BoardInfo doesn't already have a PCI device,
 * inject our Radeon device at bi+1630, then call the original.
 *
 * The original FindCard signature (from PCIGraphics.card disassembly):
 *   BOOL FindCard(struct Interface *Self, struct BoardInfo *bi)
 * ----------------------------------------------------------------------- */
static BOOL hook_FindCard(struct Interface *Self, struct BoardInfo *bi)
{
    typedef BOOL (*FindCardFunc)(struct Interface *, struct BoardInfo *);
    if (!g_patch || !g_patch->orig_FindCard || !bi) return FALSE;
    FindCardFunc origFunc = (FindCardFunc)g_patch->orig_FindCard;

    /* First call the original -- let PCIGraphics.card do its normal scan */
    BOOL result = origFunc(Self, bi);

    DBOARD_V("hook_FindCard: original returned %ld", (LONG)result);

    /* Inject our Radeon PCI device into the BoardInfo.  PCIGraphics.card
     * reads this field from its private extended area during InitBoard to
     * locate the PCI device passed to the .chip's FindCard vector (slot[4]).
     *
     * Unconditional injection -- even if the original FindCard found some
     * other device, we want our Radeon to be the one processed.
     *
     * Uses the boardinfo_set_pcidevice() accessor so the magic offset
     * (1630) is documented in one place (p96/boardinfo.h). */
    if (g_patch && g_patch->pciDev) {
        boardinfo_set_pcidevice(bi, g_patch->pciDev);
        DBOARD_V("hook_FindCard: injected pciDev=%p into BoardInfo", g_patch->pciDev);

        /* BoardName is displayed in screen-mode preferences and the mode
         * database.  This is a well-documented BoardInfo field (offset 16)
         * so we use the struct member directly. */
        bi->BoardName = (STRPTR)"Radeon";

        result = TRUE;
    }

    return result;
}

/* -----------------------------------------------------------------------
 * hook_InitBoard -- SetMethod replacement for PCIGraphics.card offset 80.
 *
 * After FindCard succeeds, PCIGraphics.card calls InitBoard to load the
 * .chip driver and call HardwareInit.  Our hook checks if the PCI device
 * at bi+1630 is our Radeon -- if so, we redirect to radeon.chip.
 *
 * The original InitBoard signature:
 *   BOOL InitBoard(struct Interface *Self, struct BoardInfo *bi)
 * ----------------------------------------------------------------------- */
static BOOL hook_InitBoard(struct Interface *Self, struct BoardInfo *bi)
{
    struct ExecBase *SysBase = *(struct ExecBase **)4;
    struct ExecIFace *IExec  = (struct ExecIFace *)SysBase->MainInterface;

    if (!g_patch || !g_patch->orig_InitBoard || !bi || !Self) return FALSE;
    DBOARD_V("hook_InitBoard: bi=%p", bi);

    /* Check whether this BoardInfo has our Radeon as its PCI device --
     * the hook_FindCard injection above should have set it. */
    struct PCIDevice *pciDev = boardinfo_get_pcidevice(bi);

    if (pciDev && g_patch && pciDev == g_patch->pciDev) {
        DBOARD("hook_InitBoard: activating %s", RCHIP_LIB_NAME);

        /* Keep exactly one open reference to radeon.chip while BoardInfo
         * callbacks point into it.  Reuse that reference within this OS instance
         * instead of incrementing lib_OpenCnt on every HardwareInit. */
        BOOL openedChipLib = FALSE;
        struct Library *chipLib = g_patch ? g_patch->chipLib : NULL;
        if (!chipLib) {
            chipLib = IExec->OpenLibrary(RCHIP_LIB_NAME, 0);
            openedChipLib = chipLib != NULL;
        }
        if (!chipLib) {
            DBOARD_V("hook_InitBoard: OpenLibrary failed, trying FindResident");
            struct Resident *chipRes = IExec->FindResident(RCHIP_LIB_NAME);
            if (chipRes) {
                DBOARD_V("hook_InitBoard: FindResident(%s) = %p", RCHIP_LIB_NAME, chipRes);
                IExec->InitResident(chipRes, 0);
                chipLib = IExec->OpenLibrary(RCHIP_LIB_NAME, 0);
                openedChipLib = chipLib != NULL;
            } else {
                DBOARD("hook_InitBoard: FindResident(%s) FAILED", RCHIP_LIB_NAME);
            }
        }
        if (!chipLib) {
            DBOARD("hook_InitBoard: FAILED to open %s", RCHIP_LIB_NAME);
            return FALSE;
        }

        /* Set bi->CardBase and bi->ChipBase before calling HardwareInit.
         * graphics.library dereferences these via ->lib_Node.ln_Name
         * (offset 10) to display the card/chip driver names.
         * In normal PCIGraphics.card flow, InitBoard sets these automatically.
         * Since we bypass that flow, we must set them ourselves.
         * CardBase = PCIGraphics.card library, ChipBase = chip library. */
        bi->CardBase = (APTR)Self->Data.LibBase;
        bi->ChipBase = (APTR)chipLib;
        DBOARD_V("hook_InitBoard: CardBase=%p ChipBase=%p", bi->CardBase, chipLib);

        struct Interface *chipIFace = IExec->GetInterface(chipLib, "main", 1, NULL);
        if (!chipIFace) {
            DBOARD("hook_InitBoard: FAILED to get chip interface");
            bi->ChipBase = NULL;
            if (openedChipLib) IExec->CloseLibrary(chipLib);
            return FALSE;
        }

        /* Call HardwareInit = first user method of the "main" interface.
         * InterfaceData = 60 bytes, then Obtain/Release/Expunge/Clone = 16 bytes.
         * First user method at offset 76 = array index 19.
         * Signature: BOOL HardwareInit(struct Interface *Self,
         *                              struct BoardInfo *bi,
         *                              APTR cardDesc)
         * cardDesc = NULL since we're bypassing PCIGraphics.card's loader. */
        typedef BOOL (*HardwareInitFunc)(struct Interface *, struct BoardInfo *, APTR);
        APTR *vtable = (APTR *)chipIFace;
        HardwareInitFunc hwInit = (HardwareInitFunc)vtable[76 / 4];

        DBOARD_V("hook_InitBoard: calling HardwareInit (slot[4]=%p)", hwInit);
        BOOL ok = hwInit(chipIFace, bi, NULL);
        DBOARD("hook_InitBoard: %s %s HardwareInit returned %ld", RCHIP_LIB_NAME, RCHIP_VERSION, (LONG)ok);

        IExec->DropInterface(chipIFace);
        if (ok) {
            if (g_patch) g_patch->chipLib = chipLib;
        } else {
            bi->ChipBase = NULL;
            if (openedChipLib) IExec->CloseLibrary(chipLib);
        }
        return ok;
    }

    /* Not our board -- call original InitBoard */
    DBOARD_V("hook_InitBoard: not our board, calling original");
    typedef BOOL (*InitBoardFunc)(struct Interface *, struct BoardInfo *);
    InitBoardFunc origFunc = (InitBoardFunc)g_patch->orig_InitBoard;
    return origFunc(Self, bi);
}

/* -----------------------------------------------------------------------
 * board_init -- RadeonBoard resident init function.
 *
 * Runs at pri 65 (before graphics.library at 63).
 * 1. Scan PCI for a Radeon display controller (radeon_pci_find_gpu)
 * 2. Store the current PCI device in boot-local state
 * 3. Open PCIGraphics.card, get its "main" interface
 * 4. Hook FindCard (offset 76) and InitBoard (offset 80) via SetMethod
 * ----------------------------------------------------------------------- */
static APTR board_init(void)
{
    struct ExecBase *SysBase = *(struct ExecBase **)4;
    struct ExecIFace *IExec  = (struct ExecIFace *)SysBase->MainInterface;
    struct Library *pcigfxLib;
    struct Interface *pcigfx_iface;
    APTR *iface_vtable;
    struct Library *ExpBase;
    struct PCIIFace *IPCI;
    struct PCIDevice *pciDev;
    const struct RadeonIdEntry *id;
    enum RadeonFamily family;
    const char *specialised;
    BOOL present;

    g_IExec_early = IExec;
    g_radeon_iexec = IExec;
    DCHIP("=== %s init (pri 65, SetMethod approach) ===", RAD_BUILD_BOARD);
    /* FAST retains the resident image, NOT the validity of heap objects.
     * serial(2).log: old pciDev=6FF7C39C, CTR/PC=6FF7C3E0 (ISI).
     * Never call, free, unlock, DropInterface or CloseLibrary using any
     * pointer retained from the previous Exec instance. */
    ++boot_entries;
    DCHIP("boot: resident entry %lu; discarding previous OS object references", (unsigned long)boot_entries);
    g_patch = NULL;
    patch_storage = (struct RadeonPatch){0};
    rchip_new_boot();

    DCHIP("boot: acquiring current expansion.library and PCI interface");
    ExpBase = IExec->OpenLibrary("expansion.library", 50);
    if (!ExpBase) { DCHIP("Board: failed to open expansion.library"); return NULL; }
    IPCI = (struct PCIIFace *)IExec->GetInterface(ExpBase, "pci", 1, NULL);
    if (!IPCI) { DCHIP("Board: failed to get PCI interface"); IExec->CloseLibrary(ExpBase); return NULL; }
    pciDev = radeon_pci_find_gpu(IPCI, 0);
    if (!pciDev) {
        DCHIP("Board: no supported Radeon display controller -- no-op");
        IExec->DropInterface((struct Interface *)IPCI);
        IExec->CloseLibrary(ExpBase);
        return NULL;
    }
    id = radeon_id_lookup(pciDev->ReadConfigWord(RAD_PCI_DEVICE_ID));
    family = id ? radeon_family_of_chip(id->chip) : RADEON_FAMILY_UNKNOWN;
    specialised = radeon_family_module(family);
    present = specialised && IExec->FindResident(specialised) != NULL;
    if (!radeon_module_claims(family, present)) {
        DCHIP("Board: %s not selected for PCI 1002:%04lx (%s) -- no hooks, no hardware writes",
              RAD_BUILD_BOARD, (unsigned long)pciDev->ReadConfigWord(RAD_PCI_DEVICE_ID), radeon_family_name(family));
        IPCI->FreeDevice(pciDev);
        IExec->DropInterface((struct Interface *)IPCI);
        IExec->CloseLibrary(ExpBase);
        return NULL;
    }
    DCHIP("boot: fresh PCI object %p, interface %p", pciDev, IPCI);
    DCHIP("Board: selected %s %s for PCI 1002:%04lx (%s)", RCHIP_LIB_NAME, RCHIP_VERSION,
          (unsigned long)pciDev->ReadConfigWord(RAD_PCI_DEVICE_ID), radeon_family_name(family));

    /* Resolve PCIGraphics in the new OS, not the previous boot's vtable.
     * The old unconditional InitResident path worked on cold boot. */
    pcigfxLib = IExec->OpenLibrary("PCIGraphics.card", 0);
    if (!pcigfxLib) {
        struct Resident *res = IExec->FindResident("PCIGraphics.card");
        if (res) IExec->InitResident(res, 0);
        pcigfxLib = IExec->OpenLibrary("PCIGraphics.card", 0);
    }
    if (!pcigfxLib) { DCHIP("Board: failed to open PCIGraphics.card"); goto fail_pci; }
    pcigfx_iface = IExec->GetInterface(pcigfxLib, "main", 1, NULL);
    if (!pcigfx_iface) { DCHIP("Board: failed to get PCIGraphics.card main interface"); goto fail_lib; }
    iface_vtable = (APTR *)pcigfx_iface;
    /* No original callback can be recovered safely by calling a retained
     * interface. Refuse an unexpected already-patched current interface. */
    if (!iface_vtable[76 / 4] || !iface_vtable[80 / 4] ||
        iface_vtable[76 / 4] == (APTR)hook_FindCard ||
        iface_vtable[80 / 4] == (APTR)hook_InitBoard) {
        DCHIP("Board: unexpected current PCIGraphics methods; no hooks installed");
        goto fail_iface;
    }
    patch_storage.pciDev = pciDev;
    patch_storage.ExpBase = ExpBase;
    patch_storage.IPCI = IPCI;
    patch_storage.orig_FindCard = iface_vtable[76 / 4];
    patch_storage.orig_InitBoard = iface_vtable[80 / 4];
    g_patch = &patch_storage;
    IExec->SetMethod(pcigfx_iface, 76, (APTR)hook_FindCard);
    IExec->SetMethod(pcigfx_iface, 80, (APTR)hook_InitBoard);
    if (iface_vtable[76 / 4] != (APTR)hook_FindCard ||
        iface_vtable[80 / 4] != (APTR)hook_InitBoard) {
        DCHIP("Board: hook verification failed; restoring current original methods");
        if (iface_vtable[76 / 4] == (APTR)hook_FindCard)
            IExec->SetMethod(pcigfx_iface, 76, patch_storage.orig_FindCard);
        if (iface_vtable[80 / 4] == (APTR)hook_InitBoard)
            IExec->SetMethod(pcigfx_iface, 80, patch_storage.orig_InitBoard);
        /* If restoration failed, keep the current objects pinned rather
         * than leave a live callback with NULL/stale state. */
        if (iface_vtable[76 / 4] == (APTR)hook_FindCard ||
            iface_vtable[80 / 4] == (APTR)hook_InitBoard) {
            DCHIP("Board: rollback incomplete; current callback objects retained");
            IExec->DropInterface(pcigfx_iface);
            return NULL;
        }
        g_patch = NULL;
        patch_storage = (struct RadeonPatch){0};
        goto fail_iface;
    }
    DCHIP("Board: FindCard hook installed");
    DCHIP("Board: InitBoard hook installed");
    IExec->DropInterface(pcigfx_iface);
    /* Pin current PCIGraphics.card while hooks exist. */
    DCHIP("=== RadeonBoard init SUCCESS -- fresh hooks verified ===");
    return (APTR)1;

fail_iface:
    IExec->DropInterface(pcigfx_iface);
fail_lib:
    IExec->CloseLibrary(pcigfxLib);
fail_pci:
    IPCI->FreeDevice(pciDev);
    IExec->DropInterface((struct Interface *)IPCI);
    IExec->CloseLibrary(ExpBase);
    return NULL;
}
