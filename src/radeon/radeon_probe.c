/*
 * radeon_probe.c -- card state checks shared by radeon.chip and the shell
 * tool: posted detection, VRAM size, chip identification and register
 * BAR setup (radeon_hw_setup_regs).  Read-only towards the GPU.
 * The tool's report (radeon_hw_probe) lives in radeon_hwprobe.c.
 */
#include "radeon/radeon_hw.h"
#include "radeon/radeon_build_family.h"

/* Linux radeon_card_posted() (radeon_device.c), minus the two cases that
 * cannot happen here (EFI boot on an Apple MacBook2,1; and "virtual
 * machine + Bonaire or newer", which Linux detects through the x86
 * hypervisor CPU flag -- see the note on passthrough in RADEON_PORT.md):
 *   1. any CRTC running            -> posted
 *      DCE4 and newer: CRTC_CONTROL of CRTC0/CRTC1, MASTER_EN
 *      AVIVO (RS600..RV740): D1/D2CRTC_CONTROL, CRTC_EN
 *      Hainan has no display engine: skip straight to 2.
 *   2. CONFIG_MEMSIZE non-zero     -> posted
 * CRTC2..5 are read when the chip has 4 or 6 CRTCs (radeon_num_crtc,
 * as rdev->num_crtc in Linux).
 * One deliberate difference: Linux counts CONFIG_MEMSIZE == 0xFFFFFFFF as
 * "posted"; here it means the register BAR does not answer (dead PCI
 * read), reported as regs_dead and not posted. */
/* evergreen_reg.h EVERGREEN_CRTC0..5_REGISTER_OFFSET (DCE4 and newer) */
uint32 radeon_eg_crtc_offset(int crtc)
{
    static const uint32 off[6] = {
        0x6df0 - 0x6df0, 0x79f0 - 0x6df0, 0x105f0 - 0x6df0,
        0x111f0 - 0x6df0, 0x11df0 - 0x6df0, 0x129f0 - 0x6df0 };
    return (crtc >= 0 && crtc < 6) ? off[crtc] : 0;
}

BOOL radeon_card_posted(struct RadeonState *rs)
{
    uint32 reg;

    rs->posted = rs->posted_by_crtc = rs->regs_dead = FALSE;
    if (rs->family == RADEON_FAMILY_UNKNOWN) return FALSE;

    if (rs->chip != CHIP_HAINAN) {
        if (rs->chip >= CHIP_CEDAR) {
            int n = radeon_num_crtc(rs->chip);
            reg = 0;
            for (int i = 0; i < n; i++) {
                uint32 v = rad_rreg32(rs, RAD_REG_EG_CRTC_CONTROL + radeon_eg_crtc_offset(i));
                if (v != 0xFFFFFFFFu) reg |= v;
            }
            if (reg & RAD_EG_CRTC_MASTER_EN)
                rs->posted_by_crtc = TRUE;
        } else {
            reg = rad_rreg32(rs, RAD_REG_AVIVO_D1CRTC_CONTROL) |
                  rad_rreg32(rs, RAD_REG_AVIVO_D2CRTC_CONTROL);
            if (reg != 0xFFFFFFFFu && (reg & RAD_AVIVO_CRTC_EN))
                rs->posted_by_crtc = TRUE;
        }
    }

    reg = rad_rreg32(rs, (rs->family == RADEON_FAMILY_R5XX)
                             ? RAD_REG_CONFIG_MEMSIZE_R5XX
                             : RAD_REG_CONFIG_MEMSIZE_R600);
    if (reg == 0xFFFFFFFFu) {
        rs->regs_dead = TRUE;
        return FALSE;
    }
    rs->posted = rs->posted_by_crtc || reg != 0;
    return rs->posted;
}

/* VRAM size as the Linux *_mc_init() functions compute it:
 *   R5xx  r100_vram_init_sizes():  CONFIG_MEMSIZE (0x00F8) in bytes
 *   R600  r600_mc_init():          CONFIG_MEMSIZE in bytes
 *   R700  rv770_mc_init():         CONFIG_MEMSIZE in bytes
 *   EG/NI evergreen_mc_init():     megabytes (bytes only on the Palm/Sumo
 *                                  APUs, which are not handled here)
 *   SI    si_mc_init():            megabytes; "some boards may have garbage
 *                                  in the upper 16 bits": if the upper half
 *                                  is set and the lower half is not zero,
 *                                  the lower half is used
 *   CIK   cik_mc_init():           megabytes
 * Saturates at 4 GB - 1 because the rest of the driver is 32-bit. */
BOOL radeon_read_vram_size(struct RadeonState *rs)
{
    uint32 v;
    uint64 bytes;

    rs->vram_size = 0;
    rs->vram_size_suspect = FALSE;
    if (rs->family == RADEON_FAMILY_UNKNOWN) return FALSE;

    v = rad_rreg32(rs, (rs->family == RADEON_FAMILY_R5XX)
                           ? RAD_REG_CONFIG_MEMSIZE_R5XX
                           : RAD_REG_CONFIG_MEMSIZE_R600);
    if (v == 0 || v == 0xFFFFFFFFu) return FALSE;

    if (rs->family == RADEON_FAMILY_SI && (v & 0xFFFF0000u)) {
        rs->vram_size_suspect = TRUE;
        DRAD("probable bad VRAM size register: 0x%08lx", (unsigned long)v);
        if (v & 0xFFFFu)
            v &= 0xFFFFu;
    }

    if (rs->family >= RADEON_FAMILY_EVERGREEN)
        bytes = (uint64)v * 1024ULL * 1024ULL;
    else
        bytes = v;

    rs->vram_size = (bytes > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32)bytes;
    return TRUE;
}

/* Chip identification and register BAR, shared by radeon_probe and the
 * chip driver.  Returns FALSE for an unknown/unsupported chip or a missing
 * register BAR; *unsupported tells the two apart. */
BOOL radeon_hw_setup_regs(struct RadeonState *rs, enum radeon_family chip_override,
                          BOOL *unsupported)
{
    const struct RadeonIdEntry *id;

    *unsupported = FALSE;
    rs->chip = CHIP_LAST;
    if (chip_override != CHIP_LAST) {
        rs->chip = chip_override;
        DRAD("chip: %s (override)", radeon_chip_name(rs->chip));
    } else if ((id = radeon_id_lookup(rs->device)) != NULL) {
        rs->chip = id->chip;
        rs->chip_flags = id->flags;
        DRAD("chip: %s%s", radeon_chip_name(rs->chip),
             (id->flags & RADEON_IS_MOBILITY) ? " (mobility)" : "");
    } else {
        DRAD("device ID %04x is not in radeon_id_table", (unsigned)rs->device);
    }
    rs->family = radeon_family_of_chip(rs->chip);
    DRAD("family: %s", radeon_family_name(rs->family));

    if (rs->family == RADEON_FAMILY_UNKNOWN) {
        DRAD("unsupported or unknown chip: stopping before any register access");
        DRAD("(chips newer than Hawaii belong to amdgpu and are not handled yet)");
        *unsupported = TRUE;
        return FALSE;
    }
#if defined(RADEON_BUILD_NI) || defined(RADEON_BUILD_SI) || defined(RADEON_BUILD_CIK)
    if (rs->family !=
#if defined(RADEON_BUILD_NI)
        RADEON_FAMILY_NI
#elif defined(RADEON_BUILD_SI)
        RADEON_FAMILY_SI
#else
        RADEON_FAMILY_CIK
#endif
        ) {
        DRAD("wrong driver build (%s); stopping before GPU register access", RAD_BUILD_NAME);
        *unsupported = TRUE;
        return FALSE;
    }
#endif
    if (rs->mem_space_off) {
        DRAD("memory space off: registers not accessible");
        return FALSE;
    }

    rs->reg_bar = radeon_reg_bar_index(rs->chip);
    if (rs->reg_bar < 0 || !rs->bars[rs->reg_bar].valid ||
        !(rs->bars[rs->reg_bar].flags & PCI_RANGE_MEMORY) ||
        rs->bars[rs->reg_bar].size < 0x10000) {
        DRAD("register BAR%d missing or too small", rs->reg_bar);
        return FALSE;
    }
    rs->mmio_base = rs->bars[rs->reg_bar].base;
    rs->mmio_size = rs->bars[rs->reg_bar].size;

    /* Registers: cache-inhibited + guarded, otherwise the PPC may reorder
     * or gather MMIO accesses (same as chip_immu_setup_bar). */
    radeon_mmu_set_attrs(rs->IExec, rs->mmio_base, rs->mmio_size,
                         0, MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED);
    DRAD("registers: BAR%d @0x%08lx size 0x%lx",
         rs->reg_bar, (unsigned long)rs->mmio_base, (unsigned long)rs->mmio_size);
    return TRUE;
}
