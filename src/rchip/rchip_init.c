/* SPDX-License-Identifier: MIT */
/*
 * rchip_init.c -- radeon.chip HardwareInit.
 *
 * Called from chip_FindCard (rchip_lib.c) after the RadeonBoard hook has
 * put our PCI device into the BoardInfo.  Order:
 *
 *   1. driver state (struct RChip)
 *   2. take the PCI device exclusively, BARs, register BAR, chip
 *   3. posted?  VRAM size.  Report of the current card state (serial)
 *   4. video BIOS from the card (ROM_INDEX/ROM_DATA), parse AtomBIOS
 *   5. card memory = CPU-visible VRAM aperture (BAR0) minus the block
 *      radeon.chip reserves at its top (DMA ring, cursor, scratch)
 *   6. BoardInfo: identification, memory, mode classes, formats, flags,
 *      function table, acceleration, cursor, modes
 *
 * A card that the firmware (U-Boot, or the host BIOS under QEMU
 * passthrough) did not post is reported and refused: ASIC_Init needs
 * timer.device (delays, the 5 s loop guard of atom.c), which is not open
 * yet when HardwareInit runs during boot.
 *
 * The BoardInfo layout (p96/boardinfo.h) is the AmigaOS 4 one as found
 * by inspection of graphics.library and PCIGraphics.card.
 */

#include "rchip/rchip.h"
#include "radeon/radeon_golden.h"

static void rchip_free(struct ExecIFace *IExec)
{
    if (g_rchip) {
        radeon_si_gfx_stop(&g_rchip->rs);
        radeon_atom_teardown(&g_rchip->rs);
        radeon_bios_free(&g_rchip->rs);
        radeon_pci_close(&g_rchip->rs);
    }
    if (g_rchip) {
        rchip_mem_exit(g_rchip);
        IExec->FreeVec(g_rchip);
        g_rchip = NULL;
    }
}

BOOL rchip_InitCard(struct BoardInfo *bi, APTR cardDesc)
{
    struct ExecBase  *SysBase = *(struct ExecBase **)4;
    struct ExecIFace *IExec   = (struct ExecIFace *)SysBase->MainInterface;
    BOOL unsupported;
    (void)cardDesc;

    g_IExec_early  = IExec;
    g_radeon_iexec = IExec;
    DCHIP("=== radeon.chip " RCHIP_VERSION " HardwareInit ===");

    if (g_rchip) {
        DCHIP("already initialised -- only one Radeon board is supported");
        return FALSE;
    }

    /* --- 1. driver state --- */
    g_rchip = (struct RChip *)IExec->AllocVecTags(sizeof(struct RChip),
        AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (!g_rchip) {
        DCHIP("out of memory for driver state");
        rchip_free(IExec);
        return FALSE;
    }
    struct RChip       *rc = g_rchip;
    struct RadeonState *rs = &rc->rs;
    rc->IExec = IExec;
    rc->bi    = bi;

    /* --- 2. PCI device, registers, chip --- */
    rs->IExec = IExec;
    rs->require_exclusive = TRUE;
    if (!radeon_pci_attach(rs, boardinfo_get_pcidevice(bi))) {
        rchip_free(IExec);
        return FALSE;
    }
    if (!radeon_hw_setup_regs(rs, CHIP_LAST, &unsupported)) {
        rchip_free(IExec);
        return FALSE;
    }
    /* 0.61: PLX PCI-to-PCIe bridge above the card: blind prefetch, as
     * RadeonHD.chip does after identifying the chip (rchip_bridge.c) */
    rchip_bridge_prefetch(rc);

    /* --- 3. state of the card --- */
    radeon_card_posted(rs);
    radeon_read_vram_size(rs);
    if (rs->regs_dead) {
        DCHIP("register BAR does not answer (CONFIG_MEMSIZE = 0xFFFFFFFF)");
        rchip_free(IExec);
        return FALSE;
    }
    DCHIP("posted: %s%s, VRAM %lu MB, CPU-visible %lu MB at 0x%08lx",
          rs->posted ? "yes" : "NO", rs->posted_by_crtc ? " (CRTC running)" : "",
          (unsigned long)(rs->vram_size >> 20),
          (unsigned long)(rs->vram_aperture >> 20), (unsigned long)rs->vram_base);
    radeon_dump_state(rs);
    rc->crtc = rchip_scanout_find_crtc(rs);
    if (rc->crtc >= 0)
        DCHIP("CRTC%d is running: the Workbench will be shown with its timing", rc->crtc);
    else
        DCHIP("no CRTC running: no picture (mode setting needs a running CRTC)");

    /* --- 4. video BIOS --- */
    if (radeon_bios_read_from_card(rs))
        radeon_atom_setup(rs);
    else
        DCHIP("no usable video BIOS from the card (modesetting will need it)");

    if (!rs->posted) {
        DCHIP("card is not posted; running ASIC_Init needs timer.device, "
              "which is not available at this point of the boot -- giving up");
        rchip_free(IExec);
        return FALSE;
    }

    /* --- 5. card memory = VRAM aperture --- */
    if (rs->vram_bar < 0 || rs->vram_aperture < 16 * 1024 * 1024) {
        DCHIP("VRAM aperture (BAR0) missing or smaller than 16 MB");
        rchip_free(IExec);
        return FALSE;
    }
    /* The top RCHIP_RESERVED_VRAM of the aperture is kept from Picasso96:
     * DMA ring, cursor image, scratch (rchip_accel.c).  MC address of
     * VRAM offset 0: MC_VM_FB_LOCATION bits 15:0 << 24. */
    /* Uncached for the CPU: the GPU reads this memory (scanout, DMA)
     * and must see every CPU write.  Not guarded: it is memory, not
     * registers, so speculative reads do no harm.  (A write-through
     * mapping was tried in 0.22/0.23 and dropped: RadeonHD.chip also
     * leaves the VRAM cache-inhibited, see RADEON_PORT.md.) */
    radeon_mmu_set_attrs(IExec, rs->vram_base, rs->vram_aperture,
                         0, MEMATTRF_CACHEINHIBIT);
    /* Clocks and voltages from the VBIOS (0.54: here, with the aperture
     * mapped: the memory clock change is checked with a write/read test
     * in card memory).  The card boots in its lowest state (150/150 MHz).
     * 0.60: Southern Islands get Linux DPM here (rchip_dpm.c): the SMC
     * starts in that boot state and changes the clocks by load after the
     * first mode set.  Only if DPM cannot be started are the clocks
     * raised statically as in 0.54..0.59. */
    /* 0.61: all Linux golden registers first, as si_init() does with
     * si_init_golden_registers() before radeon_pm_init() and si_startup()
     * (display, memory controller, VM, audio and graphics block) */
    if (!rs->shared) {
        unsigned ng = radeon_golden_apply_all(rs);
        if (ng)
            DCHIP("golden registers of the Linux driver written (%u entries, all of the table)", ng);
    }
    if (rs->atom && !rs->shared && !rchip_dpm_init(rc))
        radeon_atom_raise_clocks(rs);
    rc->fb_gpu  = (uint64)(rad_rreg32(rs, 0x2024) & 0xFFFFu) << 24;
    rc->res_off = rs->vram_aperture - RCHIP_RESERVED_VRAM;
    rc->res_gpu = rc->fb_gpu + rc->res_off;
    rc->vram_cpu = (UBYTE *)rs->vram_base;
    rc->mem_size = rc->res_off;
    if (!rchip_mem_init(rc)) {
        rchip_free(IExec);
        return FALSE;
    }

    /* --- 6. BoardInfo --- */
    /* bi->CardBase / bi->ChipBase are set by hook_InitBoard
     * (rchip_board.c); bi->ExecBase / bi->UtilBase by PCIGraphics.card. */
    bi->BoardName              = (STRPTR)"Radeon";
    bi->BoardType              = BT_RADEONCHIP;
    bi->PaletteChipType        = 0;             /* PCT_Unknown */
    bi->GraphicsControllerType = 0;             /* GCT_Unknown */
    bi->MoniSwitch             = 1;
    bi->MemoryClock            = 0;
    {
        const char *vbi = "Radeon.vbi";
        char *dst = bi->VBIName;
        ULONG i;
        for (i = 0; i < sizeof(bi->VBIName) - 1 && vbi[i]; i++) dst[i] = vbi[i];
        for (; i < sizeof(bi->VBIName); i++) dst[i] = '\0';
    }

    bi->MemoryBase   = (APTR)rc->vram_cpu;
    bi->MemorySize   = rc->mem_size;
    bi->MemoryIOBase = NULL;
    boardinfo_set_memory_space(bi, (APTR)rc->vram_cpu, rc->mem_size);

    /* Mode classes: 1 = CHUNKY (8 bit), 2 = HICOLOR (16 bit),
     * 4 = TRUEALPHA (32 bit).  4096 x 4096 is within the DCE limits of
     * every family handled here (DCE4 and newer: 16384 / 8192 max).
     * PixelClockCount is set with the mode list (rchip_modes.c). */
    for (int c = 1; c <= 4; c++) {
        if (c == 3) continue;               /* no 24 bit packed formats */
        bi->MaxHorValue[c]      = 4096;
        bi->MaxVerValue[c]      = 4096;
        bi->MaxHorResolution[c] = 4096;
        bi->MaxVerResolution[c] = 4096;
    }

    /* Card memory is directly accessible VRAM.  BIF_HARDWARESPRITE is
     * added by rchip_cursor.c.  BIF_BLITTER: RadeonHD.chip sets it once
     * its blitter setup has succeeded (bit 15 of the Flags, in
     * FUN_010039b0 of the binary), so every bitmap lives in card memory
     * and the engines can blit between them (rchip_accel.c). */
    /* The Flags are what RadeonHD.chip leaves in the BoardInfo (from its
     * HardwareInit): low half NOMEMORYMODEMIX | HARDWARESPRITE | BLITTER
     * (| VBLANKINTERRUPT, not implemented here), high half untouched, so
     * NOT GRANTDIRECTACCESS, NOMASKBLITS, NOC2PBLITS or INDISPLAYCHAIN
     * (radeon.chip 0.0 to 0.26 set those); SoftSpriteFlags 0. */
    bi->Flags           = BIF_NOMEMORYMODEMIX | BIF_BLITTER;
    bi->SoftSpriteFlags = 0;
    bi->ChipFlags       = 0;
    bi->CardFlags       = 0;

    /* Formats the display engine can scan out from big-endian memory:
     * CLUT through the LUT, R5G6B5 with ENDIAN_8IN16, A8R8G8B8 with
     * ENDIAN_8IN32 (atombios_crtc.c on big-endian hosts). */
    bi->RGBFormats    = (UWORD)(RGBFF_CLUT | RGBFF_R5G6B5 | RGBFF_A8R8G8B8);
    bi->BitsPerCannon = 8;
    bi->RGBFormat     = RGBFB_A8R8G8B8;
    bi->Depth         = 32;
    bi->Mask          = 0xFFFFFFFFUL;
    bi->Border        = FALSE;

    boardinfo_set_pci_id(bi, rs->vendor, rs->device);
    boardinfo_set_sync_time(bi, 0, 0);

    rchip_fill_vtable(bi);
    rchip_gfx_init(rc);
    rchip_accel_init(rc, bi);
    rchip_cursor_init(rc, bi);
    /* 0.61: VBlank interrupt (after the engine start: si_quiesce in
     * rchip_gfx_init switches off what a previous driver left on) */
    rchip_irq_init(rc, bi);

    DCHIP("InitCard OK: %s, MemBase=%p MemSize=%lu Flags=0x%lx",
          radeon_chip_name(rs->chip), bi->MemoryBase,
          (unsigned long)bi->MemorySize, (unsigned long)bi->Flags);

    rchip_modes_init(rc, bi);
    rchip_info_publish(rc);
    /* 0.62: audio diagnosis (PCI function, HDA controller + codec,
     * display side), after the output is known (rchip_audio.c) */
    rchip_audio_report(rc);
    /* 0.60b: as at the end of Linux radeon_modeset_init(): DPM late init
     * and first power state before any mode set */
    rchip_dpm_late(rc);
    /* 0.60: without mode setting the firmware mode stays: tell DPM now
     * (with mode setting this comes with the first mode set) */
    if (!rc->kms && rc->crtc >= 0)
        rchip_dpm_display(rc, &rc->fw_mode);
    return TRUE;
}
