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
#include "radeon/radeon_dpm.h"
#include "radeon/radeon_build_family.h"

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


/* Fill a new BoardInfo belonging to the current graphics.library. */
static void rchip_boardinfo_setup(struct RChip *rc, struct BoardInfo *bi)
{
    struct RadeonState *rs = &rc->rs;
    bi->BoardName              = (STRPTR)"Radeon";
    bi->BoardType              = BT_RADEONCHIP;
    bi->PaletteChipType        = 0;
    bi->GraphicsControllerType = 0;
    bi->MoniSwitch             = 1;
    /* memory clock in Hz for tools (Ranger, GfxBench): the highest
     * PowerPlay level when DPM runs, else the clock set or the boot one */
    {
        uint32 mk = rs->clk.pp_mclk ? rs->clk.pp_mclk :
                    rs->clk.mclk    ? rs->clk.mclk    : rs->clk.boot_mclk;
        bi->MemoryClock = mk * 1000u;
    }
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

    for (int c = 1; c <= 4; c++) {
        if (c == 3) continue;
        bi->MaxHorValue[c]      = 4096;
        bi->MaxVerValue[c]      = 4096;
        bi->MaxHorResolution[c] = 4096;
        bi->MaxVerResolution[c] = 4096;
    }

    bi->Flags           = BIF_NOMEMORYMODEMIX | BIF_BLITTER;
    bi->SoftSpriteFlags = 0;
    bi->ChipFlags       = 0;
    bi->CardFlags       = 0;

    bi->RGBFormats    = (UWORD)(RGBFF_CLUT | RGBFF_R5G6B5 | RGBFF_A8R8G8B8);
    bi->BitsPerCannon = 8;
    bi->RGBFormat     = RGBFB_A8R8G8B8;
    bi->Depth         = 32;
    bi->Mask          = 0xFFFFFFFFUL;
    bi->Border        = FALSE;

    boardinfo_set_pci_id(bi, rs->vendor, rs->device);
    boardinfo_set_sync_time(bi, 0, 0);
}

/* Only called from the resident entry before acquiring any new OS objects.
 * Do not release old heap objects here; the new Exec owns its own allocator. */
void rchip_new_boot(void)
{
    g_rchip = NULL;
    rchip_mem_forget();
    rchip_info_forget();
    rchip_rm_forget();
    rchip_dpm_forget();
    radeon_atom_forget();
    radeon_kms_forget();
    radeon_si_gfx_forget();
    radeon_si_gart_forget();
}

BOOL rchip_InitCard(struct BoardInfo *bi, APTR cardDesc)
{
    struct ExecBase  *SysBase = *(struct ExecBase **)4;
    struct ExecIFace *IExec   = (struct ExecIFace *)SysBase->MainInterface;
    BOOL unsupported;
    (void)cardDesc;

    g_IExec_early  = IExec;
    g_radeon_iexec = IExec;
    DCHIP("=== " RCHIP_LIB_NAME " " RCHIP_VERSION " HardwareInit ===");

    if (g_rchip) {
        DCHIP("HardwareInit: duplicate call in current boot refused");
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

    DCHIP("build GPU family: %s", RAD_BUILD_NAME);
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

    if (!rchip_reset_boot_check(rc)) {
        DCHIP("boot: previous GPU runtime not safely stopped; refusing new initialization");
        rchip_free(IExec);
        return FALSE;
    }

    rchip_audio_si_checkpoint(rc, "before VBIOS/golden", TRUE, FALSE);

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
            DCHIP("golden registers of the Linux driver written (%u entries%s)", ng,
                  rs->chip==CHIP_CAYMAN?"; Cayman address geometry deferred":"; all of the table");
    }
    rchip_audio_si_checkpoint(rc, "after golden", FALSE, FALSE);
    struct RadeonCaymanDisplaySave ds;
    BOOL stopped = FALSE;
    if (rs->chip == CHIP_CAYMAN && !rs->shared)
        stopped = radeon_cayman_display_stop(rs, &ds) == 0;
    BOOL thermal_ready = TRUE;
    if (rs->chip == CHIP_CAYMAN && !rs->shared) {
        uint32 smc_size = 0;
        const uint8 *smc = radeon_si_fw_blob("CAYMAN_smc", &smc_size);
        DCHIP("cayman: SMC firmware layout %s (%lu bytes)",
              radeon_cayman_smc_validate(smc, smc_size) ? "PASS" : "INVALID",
              (unsigned long)smc_size);
        DCHIP("cayman: NI fixed PowerPlay records %s (read-only structural check)",
              radeon_atom_cayman_dpm_preflight(rs) ? "PASS" : "not validated");
        thermal_ready = radeon_cayman_thermal_enable(rs) == 0;
    }
    BOOL dpm_started = FALSE;
    if (rs->atom && !rs->shared && (rs->chip != CHIP_CAYMAN || (stopped && thermal_ready)))
        dpm_started = rchip_dpm_init(rc);
    if (rs->clk.flags & RADEON_CLK_NI_DPM_UNSAFE) {
        DCHIP("cayman: incomplete NI DPM start, aborting board initialization without further clock writes");
        rchip_free(IExec);
        return FALSE;
    }
    if (rs->atom && !rs->shared && !dpm_started) {
        if (rs->chip != CHIP_CAYMAN || (stopped && thermal_ready)) radeon_atom_raise_clocks(rs);
        else DCHIP("cayman: clock initialization deferred: display or thermal precondition failed");
    }
    if (rs->clk.flags & RADEON_CLK_MCLK_UNSAFE) {
        DCHIP("cayman: memory clock recovery failed; aborting board initialization");
        if (stopped) radeon_cayman_display_resume(rs, &ds);
        rchip_free(IExec);
        return FALSE;
    }
    if (rs->chip == CHIP_CAYMAN && !rs->shared) {
        int mrrs = radeon_cayman_mrrs(rs);
        uint64 base = (uint64)(rad_rreg32(rs, 0x2024) & 0xffffu) << 24;
        uint64 scratch = base + rs->vram_aperture - RCHIP_RESERVED_VRAM + RCHIP_RES_GART_DUMMY;
        int mc = -1;
        if (rs->vram_aperture >= RCHIP_RESERVED_VRAM) {
            volatile uint32 *dummy = (volatile uint32 *)(rs->vram_base + rs->vram_aperture - RCHIP_RESERVED_VRAM + RCHIP_RES_GART_DUMMY);
            for (unsigned i=0;i<1024;i++) dummy[i]=0;
            mc = radeon_cayman_mc_aperture(rs, scratch);
        }
        DCHIP("cayman: MRRS result %d, MC aperture result %d", mrrs, mc);
        if (mc == -2) {
            DCHIP("cayman: MC aperture rollback failed; aborting board initialization");
            if (stopped) radeon_cayman_display_resume(rs, &ds);
            rchip_free(IExec);
            return FALSE;
        }
        int result = radeon_cayman_gpu_init(rs);
        DCHIP("cayman: GPU init result %d", result);
        if (result == -2) {
            DCHIP("cayman: address geometry rollback failed; aborting board initialization");
            rchip_free(IExec);
            return FALSE;
        }
        /* ATOM clock commands may touch the power-management registers. */
        if (thermal_ready && radeon_cayman_thermal_enable(rs) != 0) {
            DCHIP("cayman: thermal setup not verified after clock/GPU initialization");
            if (dpm_started) {
                DCHIP("cayman: active DPM thermal recheck failed; aborting board initialization");
                rchip_free(IExec);
                return FALSE;
            }
            if (stopped && (rs->clk.flags & RADEON_CLK_VALID) &&
                !radeon_atom_cayman_restore_sclk(rs)) {
                DCHIP("cayman: boot SCLK recovery failed; aborting board initialization");
                radeon_cayman_display_resume(rs, &ds);
                rchip_free(IExec);
                return FALSE;
            }
        }
    }
    if (stopped) radeon_cayman_display_resume(rs, &ds);
    rchip_audio_si_checkpoint(rc, "after DPM/clock init", FALSE, TRUE);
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
    rchip_boardinfo_setup(rc, bi);

    rchip_fill_vtable(bi);
    rchip_gfx_init(rc);
    rchip_audio_si_checkpoint(rc, "after graphics/RLC init", FALSE, TRUE);
    rchip_accel_init(rc, bi);
    rchip_reset_install(rc);
    if (!rs->shared) rchip_rm_init(rc);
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
    rchip_audio_si_checkpoint(rc, "after DPM late init", FALSE, TRUE);
    /* 0.60: without mode setting the firmware mode stays: tell DPM now
     * (with mode setting this comes with the first mode set) */
    if (!rc->kms && rc->crtc >= 0)
        rchip_dpm_display(rc, &rc->fw_mode);
    return TRUE;
}
