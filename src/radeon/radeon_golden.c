/*
 * radeon_golden.c -- the "golden registers" of the Linux amdgpu driver for
 * Southern Islands (drivers/gpu/drm/amd/amdgpu/si.c, tables
 * <chip>_golden_registers / _registers2), complete, with the register names.
 * Source: linux_amdgpu_referenz_fuer_amigaos4_radeon.txt, section 4.
 *
 * Linux writes them before it starts the engines; the card's BIOS does not.
 * Rule (amdgpu_device_program_register_sequence): mask 0xFFFFFFFF writes
 * the value, otherwise read, clear the mask bits, or in the value.
 *
 * 0.61: radeon.chip writes every entry at the start, before DPM, the memory
 * controller and the engines, as Linux si_init_golden_registers() does
 * (radeon_golden_apply_all).  apply = 1 marks the graphics block (CB, DB,
 * PA, SPI, SQ, SX, TA, TCP, VGT): those entries are written once more in
 * si_gpu_init (radeon_golden_apply_gfx), after the engine setup.  Up to 0.60
 * the apply = 0 entries (display, memory controller, VM, clock, audio) were
 * only compared (radeon_probe --regs), never written.
 * The clock-gating tables (*_mgcg_cgcg_init) and the power-gating table are
 * not included: they depend on GRBM_GFX_INDEX.
 *
 * The AMD sources carry an MIT licence header (Permission is hereby granted,
 * free of charge ...); the register values are facts of the hardware.
 */
#include <proto/exec.h>
#include "radeon/radeon_hw.h"
#include "radeon/radeon_golden.h"
#include "radeon/radeon_si_audio.h"

static const struct radeon_golden tahiti_golden[] = {
    { SI_AZALIA_SCLK_CONTROL, SI_AZALIA_CLOCK_MASK, SI_AZALIA_CLOCK_VALUE, 0, "AZALIA_SCLK_CONTROL" },
    { 0x09A10, 0x00010000, 0x00018208, 1, "CB_HW_CONTROL" },
    { 0x09830, 0xFFFFFFFF, 0x00000000, 1, "DB_DEBUG" },
    { 0x09834, 0xF00FFFFF, 0x00000400, 1, "DB_DEBUG2" },
    { 0x09838, 0x0002021C, 0x00020200, 1, "DB_DEBUG3" },
    { 0x00C78, 0x00000080, 0x00000000, 0, "DCI_CLK_CNTL" },
    { 0x0D030, 0x000000C0, 0x00800040, 0, "?" },
    { 0x0D830, 0x000000C0, 0x00800040, 0, "?" },
    { 0x05BB0, 0x000000F0, 0x00000070, 0, "FBC_DEBUG_COMP" },
    { 0x05BC0, 0x00200000, 0x50100000, 0, "FBC_MISC" },
    { 0x07030, 0x31000311, 0x00000011, 0, "DIG0_HDMI_CONTROL" },
    { 0x0277C, 0x00000003, 0x000007FF, 0, "MC_ARB_WTM_CNTL_RD" },
    { 0x0240C, 0x000007FF, 0x00000000, 0, "MC_XPB_P2P_BAR_CFG" },
    { 0x08A14, 0xF000001F, 0x00000007, 0, "PA_CL_ENHANCE" },
    { 0x08B24, 0xFFFFFFFF, 0x00FFFFFF, 0, "PA_SC_FORCE_EOV_MAX_CNTS" },
    { 0x08B10, 0x0000FF0F, 0x00000000, 0, "PA_SC_LINE_STIPPLE_STATE" },
    { 0x28A4C, 0x07FFFFFF, 0x4E000000, 1, "PA_SC_MODE_CNTL_1" },
    { 0x28350, 0x3F3F3FFF, 0x2A00126A, 0, "PA_SC_RASTER_CONFIG" },
    { 0x00030, 0xFFFFFFFF, 0x00000040, 0, "PCIE_INDEX (index, changes)" },
    { 0x00034, 0x00000040, 0x00004040, 0, "PCIE_DATA (of the index)" },
    { 0x09100, 0x07FFFFFF, 0x03000000, 1, "SPI_CONFIG_CNTL" },
    { 0x08E88, 0x01FF1F3F, 0x00000000, 1, "SQ_DED_CNT" },
    { 0x08E84, 0x01FF1F3F, 0x00000000, 1, "SQ_SEC_CNT" },
    { 0x09060, 0x0000007F, 0x00000020, 1, "SX_DEBUG_1" },
    { 0x09508, 0x00010000, 0x00010000, 1, "TA_CNTL_AUX" },
    { 0x0AC14, 0x00000200, 0x000002FB, 1, "TCP_ADDR_CONFIG" },
    { 0x0AC10, 0xFFFFFFFF, 0x0000543B, 1, "TCP_CHAN_STEER_HI" },
    { 0x0AC0C, 0xFFFFFFFF, 0xA9210876, 1, "TCP_CHAN_STEER_LO" },
    { 0x088D0, 0xFFFFFFFF, 0x000FFF40, 1, "VGT_FIFO_DEPTHS" },
    { 0x088D4, 0x0000001F, 0x00000010, 0, "VGT_GS_VERTEX_REUSE" },
    { 0x01410, 0x20000000, 0x20FFFED8, 0, "VM_CONTEXT0_CNTL" },
    { 0x015C0, 0x000C0FC0, 0x000C0400, 0, "VM_L2_CG" },
    { 0x014B0, 0x0FFFFFFF, 0xFFFFFFFF, 0, "VM_PRT_APERTURE0_LOW_ADDR" },
    { 0x014B4, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE1_LOW_ADDR" },
    { 0x014B8, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE2_LOW_ADDR" },
    { 0x014BC, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE3_LOW_ADDR" },
    { 0x00C64, 0x00000001, 0x00000001, 0, "MCIF_MEM_CONTROL" },
};

static const struct radeon_golden pitcairn_golden[] = {
    { SI_AZALIA_SCLK_CONTROL, SI_AZALIA_CLOCK_MASK, SI_AZALIA_CLOCK_VALUE, 0, "AZALIA_SCLK_CONTROL" },
    { 0x09A10, 0x00010000, 0x00018208, 1, "CB_HW_CONTROL" },
    { 0x09830, 0xFFFFFFFF, 0x00000000, 1, "DB_DEBUG" },
    { 0x09834, 0xF00FFFFF, 0x00000400, 1, "DB_DEBUG2" },
    { 0x09838, 0x0002021C, 0x00020200, 1, "DB_DEBUG3" },
    { 0x00C78, 0x00000080, 0x00000000, 0, "DCI_CLK_CNTL" },
    { 0x0D030, 0x000300C0, 0x00800040, 0, "?" },
    { 0x0D830, 0x000300C0, 0x00800040, 0, "?" },
    { 0x05BB0, 0x000000F0, 0x00000070, 0, "FBC_DEBUG_COMP" },
    { 0x05BC0, 0x00200000, 0x50100000, 0, "FBC_MISC" },
    { 0x07030, 0x31000311, 0x00000011, 0, "DIG0_HDMI_CONTROL" },
    { 0x02AE4, 0x00073FFE, 0x000022A2, 0, "MC_SEQ_PMG_PG_HWCNTL" },
    { 0x0240C, 0x000007FF, 0x00000000, 0, "MC_XPB_P2P_BAR_CFG" },
    { 0x08A14, 0xF000001F, 0x00000007, 0, "PA_CL_ENHANCE" },
    { 0x08B24, 0xFFFFFFFF, 0x00FFFFFF, 0, "PA_SC_FORCE_EOV_MAX_CNTS" },
    { 0x08B10, 0x0000FF0F, 0x00000000, 0, "PA_SC_LINE_STIPPLE_STATE" },
    { 0x28A4C, 0x07FFFFFF, 0x4E000000, 1, "PA_SC_MODE_CNTL_1" },
    { 0x28350, 0x3F3F3FFF, 0x2A00126A, 0, "PA_SC_RASTER_CONFIG" },
    { 0x00030, 0xFFFFFFFF, 0x00000040, 0, "PCIE_INDEX (index, changes)" },
    { 0x00034, 0x00000040, 0x00004040, 0, "PCIE_DATA (of the index)" },
    { 0x09100, 0x07FFFFFF, 0x03000000, 1, "SPI_CONFIG_CNTL" },
    { 0x09060, 0x0000007F, 0x00000020, 1, "SX_DEBUG_1" },
    { 0x09508, 0x00010000, 0x00010000, 1, "TA_CNTL_AUX" },
    { 0x0AC14, 0x000003FF, 0x000000F7, 1, "TCP_ADDR_CONFIG" },
    { 0x0AC10, 0xFFFFFFFF, 0x00000000, 1, "TCP_CHAN_STEER_HI" },
    { 0x0AC0C, 0xFFFFFFFF, 0x32761054, 1, "TCP_CHAN_STEER_LO" },
    { 0x088D4, 0x0000001F, 0x00000010, 0, "VGT_GS_VERTEX_REUSE" },
    { 0x015C0, 0x000C0FC0, 0x000C0400, 0, "VM_L2_CG" },
    { 0x014B0, 0x0FFFFFFF, 0xFFFFFFFF, 0, "VM_PRT_APERTURE0_LOW_ADDR" },
    { 0x014B4, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE1_LOW_ADDR" },
    { 0x014B8, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE2_LOW_ADDR" },
    { 0x014BC, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE3_LOW_ADDR" },
};

static const struct radeon_golden verde_golden[] = {
    { SI_AZALIA_SCLK_CONTROL, SI_AZALIA_CLOCK_MASK, SI_AZALIA_CLOCK_VALUE, 0, "AZALIA_SCLK_CONTROL" },
    { 0x09A10, 0x00010000, 0x00018208, 1, "CB_HW_CONTROL" },
    { 0x09830, 0xFFFFFFFF, 0x00000000, 1, "DB_DEBUG" },
    { 0x09834, 0xF00FFFFF, 0x00000400, 1, "DB_DEBUG2" },
    { 0x09838, 0x0002021C, 0x00020200, 1, "DB_DEBUG3" },
    { 0x00C78, 0x00000080, 0x00000000, 0, "DCI_CLK_CNTL" },
    { 0x0D030, 0x000300C0, 0x00800040, 0, "?" },
    { 0x0D830, 0x000300C0, 0x00800040, 0, "?" },
    { 0x05BB0, 0x000000F0, 0x00000070, 0, "FBC_DEBUG_COMP" },
    { 0x05BC0, 0x00200000, 0x50100000, 0, "FBC_MISC" },
    { 0x07030, 0x31000311, 0x00000011, 0, "DIG0_HDMI_CONTROL" },
    { 0x02AE4, 0x00073FFE, 0x000022A2, 0, "MC_SEQ_PMG_PG_HWCNTL" },
    { 0x0240C, 0x000007FF, 0x00000000, 0, "MC_XPB_P2P_BAR_CFG" },
    { 0x08A14, 0xF000001F, 0x00000007, 0, "PA_CL_ENHANCE" },
    { 0x08B24, 0xFFFFFFFF, 0x00FFFFFF, 0, "PA_SC_FORCE_EOV_MAX_CNTS" },
    { 0x08B10, 0x0000FF0F, 0x00000000, 0, "PA_SC_LINE_STIPPLE_STATE" },
    { 0x28A4C, 0x07FFFFFF, 0x4E000000, 1, "PA_SC_MODE_CNTL_1" },
    { 0x28350, 0x3F3F3FFF, 0x0000124A, 0, "PA_SC_RASTER_CONFIG" },
    { 0x00030, 0xFFFFFFFF, 0x00000040, 0, "PCIE_INDEX (index, changes)" },
    { 0x00034, 0x00000040, 0x00004040, 0, "PCIE_DATA (of the index)" },
    { 0x09100, 0x07FFFFFF, 0x03000000, 1, "SPI_CONFIG_CNTL" },
    { 0x08E88, 0x01FF1F3F, 0x00000000, 1, "SQ_DED_CNT" },
    { 0x08E84, 0x01FF1F3F, 0x00000000, 1, "SQ_SEC_CNT" },
    { 0x09060, 0x0000007F, 0x00000020, 1, "SX_DEBUG_1" },
    { 0x09508, 0x00010000, 0x00010000, 1, "TA_CNTL_AUX" },
    { 0x0AC14, 0x000003FF, 0x00000003, 1, "TCP_ADDR_CONFIG" },
    { 0x0AC10, 0xFFFFFFFF, 0x00000000, 1, "TCP_CHAN_STEER_HI" },
    { 0x0AC0C, 0xFFFFFFFF, 0x00001032, 1, "TCP_CHAN_STEER_LO" },
    { 0x088D4, 0x0000001F, 0x00000010, 0, "VGT_GS_VERTEX_REUSE" },
    { 0x015C0, 0x000C0FC0, 0x000C0400, 0, "VM_L2_CG" },
    { 0x014B0, 0x0FFFFFFF, 0xFFFFFFFF, 0, "VM_PRT_APERTURE0_LOW_ADDR" },
    { 0x014B4, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE1_LOW_ADDR" },
    { 0x014B8, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE2_LOW_ADDR" },
    { 0x014BC, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE3_LOW_ADDR" },
};

static const struct radeon_golden oland_golden[] = {
    { SI_AZALIA_SCLK_CONTROL, SI_AZALIA_CLOCK_MASK, SI_AZALIA_CLOCK_VALUE, 0, "AZALIA_SCLK_CONTROL" },
    { 0x09A10, 0x00010000, 0x00018208, 1, "CB_HW_CONTROL" },
    { 0x09830, 0xFFFFFFFF, 0x00000000, 1, "DB_DEBUG" },
    { 0x09834, 0xF00FFFFF, 0x00000400, 1, "DB_DEBUG2" },
    { 0x09838, 0x0002021C, 0x00020200, 1, "DB_DEBUG3" },
    { 0x00C78, 0x00000080, 0x00000000, 0, "DCI_CLK_CNTL" },
    { 0x0D030, 0x000300C0, 0x00800040, 0, "?" },
    { 0x0D830, 0x000300C0, 0x00800040, 0, "?" },
    { 0x05BB0, 0x000000F0, 0x00000070, 0, "FBC_DEBUG_COMP" },
    { 0x05BC0, 0x00200000, 0x50100000, 0, "FBC_MISC" },
    { 0x07030, 0x31000311, 0x00000011, 0, "DIG0_HDMI_CONTROL" },
    { 0x02AE4, 0x00073FFE, 0x000022A2, 0, "MC_SEQ_PMG_PG_HWCNTL" },
    { 0x0240C, 0x000007FF, 0x00000000, 0, "MC_XPB_P2P_BAR_CFG" },
    { 0x08A14, 0xF000001F, 0x00000007, 0, "PA_CL_ENHANCE" },
    { 0x08B24, 0xFFFFFFFF, 0x00FFFFFF, 0, "PA_SC_FORCE_EOV_MAX_CNTS" },
    { 0x08B10, 0x0000FF0F, 0x00000000, 0, "PA_SC_LINE_STIPPLE_STATE" },
    { 0x28A4C, 0x07FFFFFF, 0x4E000000, 1, "PA_SC_MODE_CNTL_1" },
    { 0x28350, 0x3F3F3FFF, 0x00000082, 0, "PA_SC_RASTER_CONFIG" },
    { 0x00030, 0xFFFFFFFF, 0x00000040, 0, "PCIE_INDEX (index, changes)" },
    { 0x00034, 0x00000040, 0x00004040, 0, "PCIE_DATA (of the index)" },
    { 0x09100, 0x07FFFFFF, 0x03000000, 1, "SPI_CONFIG_CNTL" },
    { 0x09060, 0x0000007F, 0x00000020, 1, "SX_DEBUG_1" },
    { 0x09508, 0x00010000, 0x00010000, 1, "TA_CNTL_AUX" },
    { 0x0AC14, 0x000003FF, 0x000000F3, 1, "TCP_ADDR_CONFIG" },
    { 0x0AC10, 0xFFFFFFFF, 0x00000000, 1, "TCP_CHAN_STEER_HI" },
    { 0x0AC0C, 0xFFFFFFFF, 0x00003210, 1, "TCP_CHAN_STEER_LO" },
    { 0x088D4, 0x0000001F, 0x00000010, 0, "VGT_GS_VERTEX_REUSE" },
    { 0x015C0, 0x000C0FC0, 0x000C0400, 0, "VM_L2_CG" },
    { 0x014B0, 0x0FFFFFFF, 0xFFFFFFFF, 0, "VM_PRT_APERTURE0_LOW_ADDR" },
    { 0x014B4, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE1_LOW_ADDR" },
    { 0x014B8, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE2_LOW_ADDR" },
    { 0x014BC, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE3_LOW_ADDR" },
};

static const struct radeon_golden hainan_golden[] = {
    { 0x05EF0, 0x00000030, 0x00000011, 0, "?" },
    { 0x09A10, 0x00010000, 0x00018208, 1, "CB_HW_CONTROL" },
    { 0x09830, 0xFFFFFFFF, 0x00000000, 1, "DB_DEBUG" },
    { 0x09834, 0xF00FFFFF, 0x00000400, 1, "DB_DEBUG2" },
    { 0x09838, 0x0002021C, 0x00020200, 1, "DB_DEBUG3" },
    { 0x00C78, 0x00000080, 0x00000000, 0, "?" },
    { 0x0D0C0, 0xFF000FFF, 0x00000100, 0, "?" },
    { 0x0D030, 0x000300C0, 0x00800040, 0, "?" },
    { 0x0D8C0, 0xFF000FFF, 0x00000100, 0, "?" },
    { 0x0D830, 0x000300C0, 0x00800040, 0, "?" },
    { 0x05BB0, 0x000000F0, 0x00000070, 0, "?" },
    { 0x05BC0, 0x00200000, 0x50100000, 0, "?" },
    { 0x07030, 0x31000311, 0x00000011, 0, "?" },
    { 0x02AE4, 0x00073FFE, 0x000022A2, 0, "MC_SEQ_PMG_PG_HWCNTL" },
    { 0x0240C, 0x000007FF, 0x00000000, 0, "MC_XPB_P2P_BAR_CFG" },
    { 0x08A14, 0xF000001F, 0x00000007, 0, "PA_CL_ENHANCE" },
    { 0x08B24, 0xFFFFFFFF, 0x00FFFFFF, 0, "PA_SC_FORCE_EOV_MAX_CNTS" },
    { 0x08B10, 0x0000FF0F, 0x00000000, 0, "PA_SC_LINE_STIPPLE_STATE" },
    { 0x28A4C, 0x07FFFFFF, 0x4E000000, 1, "PA_SC_MODE_CNTL_1" },
    { 0x28350, 0x3F3F3FFF, 0x00000000, 0, "PA_SC_RASTER_CONFIG" },
    { 0x00030, 0xFFFFFFFF, 0x00000040, 0, "PCIE_INDEX (index, changes)" },
    { 0x00034, 0x00000040, 0x00004040, 0, "PCIE_DATA (of the index)" },
    { 0x09100, 0x03E00000, 0x03600000, 1, "SPI_CONFIG_CNTL" },
    { 0x09060, 0x0000007F, 0x00000020, 1, "SX_DEBUG_1" },
    { 0x09508, 0x00010000, 0x00010000, 1, "TA_CNTL_AUX" },
    { 0x0AC14, 0x000003FF, 0x000000F1, 1, "TCP_ADDR_CONFIG" },
    { 0x0AC10, 0xFFFFFFFF, 0x00000000, 1, "TCP_CHAN_STEER_HI" },
    { 0x0AC0C, 0xFFFFFFFF, 0x00003210, 1, "TCP_CHAN_STEER_LO" },
    { 0x088D4, 0x0000001F, 0x00000010, 0, "VGT_GS_VERTEX_REUSE" },
    { 0x015C0, 0x000C0FC0, 0x000C0400, 0, "VM_L2_CG" },
    { 0x014B0, 0x0FFFFFFF, 0xFFFFFFFF, 0, "VM_PRT_APERTURE0_LOW_ADDR" },
    { 0x014B4, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE1_LOW_ADDR" },
    { 0x014B8, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE2_LOW_ADDR" },
    { 0x014BC, 0x0FFFFFFF, 0x0FFFFFFF, 0, "VM_PRT_APERTURE3_LOW_ADDR" },
    { 0x098F8, 0xFFFFFFFF, 0x02011003, 0, "GB_ADDR_CONFIG" },
};

/* Linux radeon/ni.c, Cayman tables in ni_init_golden_registers order.
 * No graphics reapply until a native Cayman CP startup exists. */
static const struct radeon_golden cayman_golden[] = {
    { 0x05EB4, 0xFFFFFFFF, 0x00000002, 0, "?" },
    { 0x05E78, 0x8F311FF1, 0x001000F0, 0, "AZ_HOT_PLUG_CONTROL" },
    { 0x03F90, 0xFFFF0000, 0xFF000000, 0, "CGTS_SYS_TCC_DISABLE" },
    { 0x09148, 0xFFFF0000, 0xFF000000, 0, "CGTS_TCC_DISABLE" },
    { 0x03F94, 0xFFFF0000, 0xFF000000, 0, "CGTS_USER_SYS_TCC_DISABLE" },
    { 0x0914C, 0xFFFF0000, 0xFF000000, 0, "CGTS_USER_TCC_DISABLE" },
    { 0x00C78, 0x00000080, 0x00000080, 0, "?" },
    { 0x00BD4, 0x70073777, 0x00011003, 0, "DMIF_ADDR_CONFIG" },
    { 0x0D02C, 0xBFFFFF1F, 0x08421000, 0, "DMA_CNTL" },
    { 0x0D0B8, 0x73773777, 0x02011003, 0, "DMA_TILING_CONFIG" },
    { 0x05BC0, 0x00200000, 0x50100000, 0, "?" },
    { 0x098F8, 0x33773777, 0x02011003, 0, "GB_ADDR_CONFIG" },
    { 0x098FC, 0xFFFFFFFF, 0x76541032, 0, "GB_BACKEND_MAP" },
    { 0x07030, 0x31000311, 0x00000011, 0, "HDMI_CONTROL" },
    { 0x02F48, 0x33773777, 0x42010001, 0, "HDP_ADDR_CONFIG" },
    { 0x06B28, 0x00000010, 0x00000012, 0, "LB_SYNC_RESET_SEL" },
    { 0x07728, 0x00000010, 0x00000012, 0, "?" },
    { 0x10328, 0x00000010, 0x00000012, 0, "?" },
    { 0x10F28, 0x00000010, 0x00000012, 0, "?" },
    { 0x11B28, 0x00000010, 0x00000012, 0, "?" },
    { 0x12728, 0x00000010, 0x00000012, 0, "?" },
    { 0x0240C, 0x000007FF, 0x00000000, 0, "?" },
    { 0x08A14, 0xF000001F, 0x00000007, 0, "PA_CL_ENHANCE" },
    { 0x08B24, 0x3FFF3FFF, 0x00FF0FFF, 0, "PA_SC_FORCE_EOV_MAX_CNTS" },
    { 0x08B10, 0x0000FF0F, 0x00000000, 0, "PA_SC_LINE_STIPPLE_STATE" },
    { 0x28A4C, 0x07FFFFFF, 0x06000000, 0, "?" },
    { 0x0010C, 0x00000001, 0x00010003, 0, "?" },
    { 0x0A02C, 0xFFFFFFFF, 0x0000009B, 0, "SMX_EVENT_CTL" },
    { 0x0913C, 0x0000010F, 0x01000100, 0, "SPI_CONFIG_CNTL_1" },
    { 0x08C04, 0xF8FF00FF, 0x40600060, 0, "SQ_GPR_RESOURCE_MGMT_1" },
    { 0x28350, 0x00000F01, 0x00000000, 0, "SX_MISC" },
    { 0x09508, 0x3700001F, 0x00000002, 0, "TA_CNTL_AUX" },
    { 0x0960C, 0xFFFFFFFF, 0x54763210, 0, "TCP_CHAN_STEER_LO" },
    { 0x088C4, 0x001F3AE3, 0x00000082, 0, "VGT_CACHE_INVALIDATION" },
    { 0x088D0, 0xFFFFFFFF, 0x0F40DF40, 0, "?" },
    { 0x088D4, 0x0000001F, 0x00000010, 0, "VGT_GS_VERTEX_REUSE" },
    { 0x08974, 0xFFFFFFFF, 0x00000000, 0, "VGT_NUM_INSTANCES" },
    { 0x03E5C, 0xFFFFFFFF, 0x00000000, 0, "?" },
    { 0x03E48, 0xFFFFFFFF, 0x00000000, 0, "?" },
    { 0x03E4C, 0xFFFFFFFF, 0x00000000, 0, "?" },
    { 0x03E64, 0xFFFFFFFF, 0x00000000, 0, "?" },
    { 0x03E50, 0xFFFFFFFF, 0x00000000, 0, "?" },
    { 0x03E60, 0xFFFFFFFF, 0x00000000, 0, "?" },
};

const struct radeon_golden *radeon_golden_table(enum radeon_family chip, unsigned *n)
{
#define T(name) *n = sizeof(name) / sizeof(name[0]); return name
    switch (chip) {
    case CHIP_CAYMAN:   T(cayman_golden);
    case CHIP_TAHITI:   T(tahiti_golden);
    case CHIP_PITCAIRN: T(pitcairn_golden);
    case CHIP_VERDE:    T(verde_golden);
    case CHIP_OLAND:    T(oland_golden);
    case CHIP_HAINAN:   T(hainan_golden);
    default: break;
    }
#undef T
    *n = 0;
    return 0;
}

/* The value an entry leaves in the register, given what it holds now */
static uint32 golden_result(const struct radeon_golden *g, uint32 now)
{
    return g->mask == 0xFFFFFFFFu ? g->val : ((now & ~g->mask) | g->val);
}

/* 0.61: every entry, in table order (Linux si_init_golden_registers ->
 * amdgpu_device_program_register_sequence).  Returns how many. */
unsigned radeon_golden_apply_all(struct RadeonState *rs)
{
    unsigned n, i;
    const struct radeon_golden *g = radeon_golden_table(rs->chip, &n);
    if (!g)
        return 0;
    unsigned done=0;
    for (i = 0; i < n; i++) {
        /* Cayman address clients and backend map are programmed together
         * by radeon_cayman_gpu_init after stopping the display. */
        if (rs->chip == CHIP_CAYMAN && (g[i].reg==0x0bd4 || g[i].reg==0xd0b8 ||
            g[i].reg==0x98f8 || g[i].reg==0x98fc || g[i].reg==0x2f48)) continue;
        rad_wreg32(rs, g[i].reg, golden_result(&g[i], rad_rreg32(rs, g[i].reg)));
        done++;
    }
    return done;
}

/* Write the graphics-block entries (radeon.chip).  Returns how many. */
unsigned radeon_golden_apply_gfx(struct RadeonState *rs)
{
    unsigned n, i, done = 0;
    const struct radeon_golden *g = radeon_golden_table(rs->chip, &n);
    for (i = 0; g && i < n; i++) {
        if (!g[i].apply)
            continue;
        rad_wreg32(rs, g[i].reg, golden_result(&g[i], rad_rreg32(rs, g[i].reg)));
        done++;
    }
    return done;
}

/* radeon_probe --regs: compare the live registers with the Linux table
 * (read-only, also in shared mode). */
void radeon_golden_report(struct RadeonState *rs)
{
    unsigned n, i, same = 0, diff = 0, gsame = 0, gdiff = 0, unavailable = 0;
    const struct radeon_golden *g = radeon_golden_table(rs->chip, &n);
    if (!g) {
        DRAD("regs: no Linux golden table for chip %s", radeon_chip_name(rs->chip));
        return;
    }
    DRAD("regs: Linux golden registers for %s, compared bit by bit under the mask "
         "(golden settings written at start; G = graphics block, written again in si_gpu_init; values set by si_gpu_init itself may differ):",
         radeon_chip_name(rs->chip));
    for (i = 0; i < n; i++) {
        if (!rs->mmio_base || rs->mmio_size < 8 || (rs->shared && (g[i].reg > rs->mmio_size - 4))) {
            DRAD("regs: 0x%05lX %s unavailable (no direct MMIO access)", (unsigned long)g[i].reg, g[i].name);
            unavailable++;
            continue;
        }
        uint32 now = rad_rreg32(rs, g[i].reg);
        uint32 want = golden_result(&g[i], now);      /* what Linux leaves in the register */
        /* 0.61: only the bits under the mask -- Linux ORs the value in
         * unmasked, but bits a register does not have (VM_PRT_APERTURE0:
         * 28 bits, value 0xFFFFFFFF) read back as 0 under Linux too */
        uint32 bits = g[i].mask;
        int ok = ((now ^ want) & bits) == 0;
        DRAD("regs: %c 0x%05lX %-28s now 0x%08lX  Linux 0x%08lX (mask 0x%08lX)  %s",
             g[i].apply ? 'G' : '-', (unsigned long)g[i].reg, g[i].name,
             (unsigned long)now, (unsigned long)want, (unsigned long)g[i].mask,
             ok ? "same" : "DIFFERENT");
        if (ok) { same++; if (g[i].apply) gsame++; }
        else    { diff++; if (g[i].apply) gdiff++; }
    }
    DRAD("regs: %u of %u entries as in Linux, %u different, %u unavailable (graphics block: %u same, %u different)",
         same, n, diff, unavailable, gsame, gdiff);
}

/* Engine clock in kHz from the SPLL registers (CG_SPLL_FUNC_CNTL = f1,
 * CG_SPLL_FUNC_CNTL_3 = f3) and the reference clock in kHz; 0 when the PLL
 * is in reset or a divider is 0.  si_dpm.c si_calculate_sclk_params():
 *   fbdiv = engine_clock * ref_divider * post_div * 16384 / reference_clock
 * solved for engine_clock, in 32 bit (integer and fraction part apart). */
/* 0.54: one entry of the table, written (Linux si_init_golden_registers
 * writes all of them; radeon.chip writes the graphics block and, before the
 * memory clock is changed, MC_SEQ_PMG_PG_HWCNTL).  FALSE: no such entry. */
BOOL radeon_golden_apply_reg(struct RadeonState *rs, uint32 reg)
{
    unsigned n, i;
    const struct radeon_golden *g = radeon_golden_table(rs->chip, &n);
    for (i = 0; g && i < n; i++)
        if (g[i].reg == reg) {
            rad_wreg32(rs, reg, golden_result(&g[i], rad_rreg32(rs, reg)));
            return TRUE;
        }
    return FALSE;
}

/* Memory clock from the MPLL (0.54): reference x (CLKF + CLKFRAC/2048) /
 * (8 x YCLK_POST_DIV).  Gives the VBIOS boot value 150 MHz from the boot
 * registers (CLKF 88, CLKFRAC 1820, post 2), the same registers Windows
 * shows at its idle 150 MHz (AIDA64 register dump). */
uint32 radeon_si_mclk_khz(uint32 ref_khz, uint32 mpll_func_cntl_1, uint32 mpll_ad_func_cntl)
{
    uint32 clkf = (mpll_func_cntl_1 >> 16) & 0xfff, frac = (mpll_func_cntl_1 >> 4) & 0xfff;
    uint32 post = mpll_ad_func_cntl & 0x7;
    if (!clkf || !post || !ref_khz)
        return 0;
    return (ref_khz * clkf + (ref_khz * frac) / 2048) / (8 * post);
}

uint32 radeon_si_sclk_khz(uint32 ref_khz, uint32 f1, uint32 f3)
{
    uint32 refdiv = ((f1 >> 4) & 0x3f) + 1, pdiv = (f1 >> 20) & 0x7f, fb = f3 & 0x03ffffffu;
    uint32 whole, frac;
    if (f1==0xffffffffu || f3==0xffffffffu || pdiv == 0 || (f1 & 1u) || fb == 0 || ref_khz == 0)
        return 0;
    whole = fb >> 14;
    frac = fb & 0x3fff;
    return (ref_khz * whole + (ref_khz * frac) / 16384) / (refdiv * pdiv);
}


/* 0.60d: live values, direct registers only (see radeon_hw.h).  Same
 * formulas as the probe report: si_get_temperature(), Linux
 * si_fan_ctrl_get_fan_speed_percent(), the SPLL/MPLL decoding above. */
void radeon_si_live_read(struct RadeonState *rs, uint32 ref_khz, struct radeon_si_live *o)
{
    if (rs->chip==CHIP_CAYMAN) {
        uint32 pi=rad_rreg32(rs,0x66c), t=(rad_rreg32(rs,0x740)>>16)&0x7ffu;
        o->cur_level=(pi>>4)&15; o->target_level=pi&15;
        o->sclk_khz=radeon_si_sclk_khz(ref_khz,rad_rreg32(rs,0x600),rad_rreg32(rs,0x608));
        o->mclk_khz=0; /* NI MPLL decode is not the SI formula */
        o->temp_c=(t&0x700)?-1:(int32)(t/2);
        o->fan_pct=-1; /* NI fan tach/PWM decode not validated */
        uint32 g=rad_rreg32(rs,0x8010);
        o->gui_busy=g!=0xffffffffu&&(g&0x80000000u)!=0;
        return;
    }
    uint32 pi = rad_rreg32(rs, 0x798);                  /* TARGET_AND_CURRENT_PROFILE_INDEX */
    uint32 t = rad_rreg32(rs, 0x714);                   /* CG_MULT_THERMAL_STATUS */
    uint32 ts = rad_rreg32(rs, 0x704);                  /* CG_THERMAL_STATUS */
    uint32 f1 = rad_rreg32(rs, 0x758);                  /* CG_FDO_CTRL1 */
    uint32 c, duty100 = f1 & 0xff;

    o->cur_level = (pi >> 4) & 0xf;
    o->target_level = pi & 0xf;
    o->sclk_khz = radeon_si_sclk_khz(ref_khz, rad_rreg32(rs, 0x600), rad_rreg32(rs, 0x608));
    o->mclk_khz = radeon_si_mclk_khz(ref_khz, rad_rreg32(rs, 0x2bb8), rad_rreg32(rs, 0x2bc0));
    c = (t & 0x0003fe00u) >> 9;
    o->temp_c = (c & 0x200) ? -1 : (int32)(c & 0x1ff);
    o->fan_pct = duty100 ? (int32)((((ts >> 9) & 0xff) * 100) / duty100) : -1;
    o->gui_busy = (rad_rreg32(rs, 0x8010) & 0x80000000u) != 0;
}
