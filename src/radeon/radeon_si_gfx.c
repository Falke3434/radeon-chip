/* SPDX-License-Identifier: MIT */
/*
 * radeon_si_gfx.c -- graphics engine (GFX / command processor) of
 * Southern Islands: Tahiti, Pitcairn, Cape Verde, Oland, Hainan.
 *
 * Start-up as Linux radeon does it in si_startup() for the GFX ring:
 *   si_gpu_init()          golden address config, tiling table, render
 *                          backends, SPI, 3D engine defaults
 *   si_cp_load_microcode() PFP, CE and ME microcode ("new" firmware
 *                          format with header, little-endian payload)
 *   si_cp_resume()         ring 0 (GFX) set up and started
 *   si_cp_start()          ME_INITIALIZE, CE partitions, default context
 *                          state (si_default_state), CLEAR_STATE
 *   r600_ring_test()       the CP writes 0xDEADBEEF into a scratch
 *                          register; read back by the CPU
 *
 * The functions between the two "Linux" markers below are taken
 * unchanged from Linux drivers/gpu/drm/radeon/si.c (MIT, AMD 2011; tree
 * noted in third_party/radeon/README.md), with two edits: si_cp_enable()
 * without the TTM and ring-state bookkeeping, and the PCIe read-request
 * fix-up done by si_fix_pci_max_read_req_size() below instead of
 * evergreen_fix_pci_max_read_req_size().  The rest follows the Linux
 * functions named in front of it.
 *
 * Differences from Linux, all because radeon.chip runs without the rest
 * of the kernel driver: no write-back page (RB_NO_UPDATE, the read
 * pointer is read from its register), only ring 0 (the compute rings 1
 * and 2 stay off), no RLC (that comes with the interrupt ring), the GUI
 * idle interrupt stays off, the ring lives in VRAM (HDP flush before
 * every write-pointer update, as Linux for rings in VRAM), and the ring
 * is fetched 32-bit swapped (BUF_SWAP_32BIT, Linux on big-endian).  MC
 * microcode is not loaded: on a posted card it is already running (Linux
 * si_mc_load_microcode() does not load it then either).
 *
 * The microcode files are linux-firmware's radeon/<chip>_{pfp,me,ce}.bin
 * (and, 0.60, <chip>[_k]_smc.bin for the DPM code),
 * unmodified, in firmware/radeon/ (AMD licence: LICENSE.radeon there);
 * .incbin puts them into the binary as they are.
 */

#include "radeon/radeon_hw.h"
#include <stdbool.h>

/* Linux helpers used by the code taken over */
typedef uint32 u32;
typedef uint16 u16;
typedef uint8  u8;
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a)        (sizeof(a) / sizeof((a)[0]))
#endif

#include "sid.h"
#include "radeon/radeon_golden.h"
#include "si_blit_shaders.h"    /* si_default_state[] */
#define RADEON_PACKET_TYPE3  3
#define PACKET3_SET_CONFIG_REG_OFFSET  PACKET3_SET_CONFIG_REG_START
#define udelay(us)           radeon_udelay(us)
#define DRM_ERROR(fmt, ...)  DRAD("gfx: " fmt, ##__VA_ARGS__)
#define RREG32(r)            rad_rreg32(rdev->rs, (r))
#define WREG32(r, v)         rad_wreg32(rdev->rs, (r), (v))

static inline u32 hweight32(u32 w)
{
    u32 n = 0;
    for (; w; w &= w - 1) n++;
    return n;
}

/* The part of Linux' struct radeon_device the taken-over code uses. */
struct radeon_device {
    struct RadeonState *rs;
    enum radeon_family  family;
    int                 usec_timeout;
    bool                has_uvd;
    struct {
        struct {
            u32 max_shader_engines, max_tile_pipes, max_cu_per_sh, max_sh_per_se;
            u32 max_backends_per_se, max_texture_channel_caches, max_gprs;
            u32 max_gs_threads, max_hw_contexts;
            u32 sc_prim_fifo_size_frontend, sc_prim_fifo_size_backend;
            u32 sc_hiz_tile_fifo_size, sc_earlyz_tile_fifo_size;
            u32 num_tile_pipes, backend_enable_mask, mem_max_burst_length_bytes;
            u32 mem_row_size_in_kb, shader_engine_tile_size, num_gpus;
            u32 multi_gpu_tile_size, tile_config, active_cus;
            u32 tile_mode_array[32];
        } si;
    } config;
};

/* Linux evergreen_fix_pci_max_read_req_size(): a PCIe Max_Read_Request_Size
 * of 128 bytes or a reserved value is set to 512 bytes. */
static void si_fix_pci_max_read_req_size(struct radeon_device *rdev)
{
    struct PCIDevice *pci = rdev->rs->pci;
    if (!pci)
        return;
    if (!(pci->ReadConfigWord(0x06) & 0x10))           /* no capability list */
        return;
    UBYTE cap = pci->ReadConfigByte(0x34) & 0xFC;
    for (int guard = 0; cap && guard < 48; guard++) {
        if (pci->ReadConfigByte(cap) == 0x10) {         /* PCI Express */
            UWORD ctl = pci->ReadConfigWord(cap + 8);   /* Device Control */
            UWORD v = (ctl >> 12) & 7;                  /* 128 << v bytes */
            if (v == 0 || v == 6 || v == 7) {
                pci->WriteConfigWord(cap + 8, (UWORD)((ctl & ~0x7000) | (2 << 12)));
                DRAD("gfx: PCIe max read request %u -> 512 bytes",
                     v < 6 ? 128u << v : 0u);
            }
            return;
        }
        cap = pci->ReadConfigByte(cap + 1) & 0xFC;
    }
}

/* ---- Linux drivers/gpu/drm/radeon/si.c ------------------------------- */
static u32 si_create_bitmask(u32 bit_width)
{
	u32 i, mask = 0;

	for (i = 0; i < bit_width; i++) {
		mask <<= 1;
		mask |= 1;
	}
	return mask;
}

static void si_tiling_mode_table_init(struct radeon_device *rdev)
{
	u32 *tile = rdev->config.si.tile_mode_array;
	const u32 num_tile_mode_states =
			ARRAY_SIZE(rdev->config.si.tile_mode_array);
	u32 reg_offset, split_equal_to_row_size;

	switch (rdev->config.si.mem_row_size_in_kb) {
	case 1:
		split_equal_to_row_size = ADDR_SURF_TILE_SPLIT_1KB;
		break;
	case 2:
	default:
		split_equal_to_row_size = ADDR_SURF_TILE_SPLIT_2KB;
		break;
	case 4:
		split_equal_to_row_size = ADDR_SURF_TILE_SPLIT_4KB;
		break;
	}

	for (reg_offset = 0; reg_offset < num_tile_mode_states; reg_offset++)
		tile[reg_offset] = 0;

	switch(rdev->family) {
	case CHIP_TAHITI:
	case CHIP_PITCAIRN:
		/* non-AA compressed depth or any compressed stencil */
		tile[0] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 2xAA/4xAA compressed depth only */
		tile[1] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_128B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 8xAA compressed depth only */
		tile[2] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 2xAA/4xAA compressed depth with stencil (for depth buffer) */
		tile[3] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_128B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Maps w/ a dimension less than the 2D macro-tile dimensions (for mipmapped depth textures) */
		tile[4] = (ARRAY_MODE(ARRAY_1D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Uncompressed 16bpp depth - and stencil buffer allocated with it */
		tile[5] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Uncompressed 32bpp depth - and stencil buffer allocated with it */
		tile[6] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));
		/* Uncompressed 8bpp stencil without depth (drivers typically do not use) */
		tile[7] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 1D and 1D Array Surfaces */
		tile[8] = (ARRAY_MODE(ARRAY_LINEAR_ALIGNED) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Displayable maps. */
		tile[9] = (ARRAY_MODE(ARRAY_1D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Display 8bpp. */
		tile[10] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Display 16bpp. */
		tile[11] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Display 32bpp. */
		tile[12] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_512B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));
		/* Thin. */
		tile[13] = (ARRAY_MODE(ARRAY_1D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Thin 8 bpp. */
		tile[14] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));
		/* Thin 16 bpp. */
		tile[15] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));
		/* Thin 32 bpp. */
		tile[16] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_512B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));
		/* Thin 64 bpp. */
		tile[17] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));
		/* 8 bpp PRT. */
		tile[21] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_2) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 16 bpp PRT */
		tile[22] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* 32 bpp PRT */
		tile[23] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 64 bpp PRT */
		tile[24] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_512B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 128 bpp PRT */
		tile[25] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_1KB) |
			   NUM_BANKS(ADDR_SURF_8_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));

		for (reg_offset = 0; reg_offset < num_tile_mode_states; reg_offset++)
			WREG32(GB_TILE_MODE0 + (reg_offset * 4), tile[reg_offset]);
		break;

	case CHIP_VERDE:
	case CHIP_OLAND:
	case CHIP_HAINAN:
		/* non-AA compressed depth or any compressed stencil */
		tile[0] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* 2xAA/4xAA compressed depth only */
		tile[1] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_128B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* 8xAA compressed depth only */
		tile[2] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* 2xAA/4xAA compressed depth with stencil (for depth buffer) */
		tile[3] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_128B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* Maps w/ a dimension less than the 2D macro-tile dimensions (for mipmapped depth textures) */
		tile[4] = (ARRAY_MODE(ARRAY_1D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Uncompressed 16bpp depth - and stencil buffer allocated with it */
		tile[5] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Uncompressed 32bpp depth - and stencil buffer allocated with it */
		tile[6] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Uncompressed 8bpp stencil without depth (drivers typically do not use) */
		tile[7] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DEPTH_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* 1D and 1D Array Surfaces */
		tile[8] = (ARRAY_MODE(ARRAY_LINEAR_ALIGNED) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Displayable maps. */
		tile[9] = (ARRAY_MODE(ARRAY_1D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Display 8bpp. */
		tile[10] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* Display 16bpp. */
		tile[11] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Display 32bpp. */
		tile[12] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_DISPLAY_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_512B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Thin. */
		tile[13] = (ARRAY_MODE(ARRAY_1D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_64B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Thin 8 bpp. */
		tile[14] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Thin 16 bpp. */
		tile[15] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Thin 32 bpp. */
		tile[16] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_512B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* Thin 64 bpp. */
		tile[17] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P4_8x16) |
			   TILE_SPLIT(split_equal_to_row_size) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 8 bpp PRT. */
		tile[21] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_2) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 16 bpp PRT */
		tile[22] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_4) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_4));
		/* 32 bpp PRT */
		tile[23] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_256B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_2) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 64 bpp PRT */
		tile[24] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_512B) |
			   NUM_BANKS(ADDR_SURF_16_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_2));
		/* 128 bpp PRT */
		tile[25] = (ARRAY_MODE(ARRAY_2D_TILED_THIN1) |
			   MICRO_TILE_MODE(ADDR_SURF_THIN_MICRO_TILING) |
			   PIPE_CONFIG(ADDR_SURF_P8_32x32_8x16) |
			   TILE_SPLIT(ADDR_SURF_TILE_SPLIT_1KB) |
			   NUM_BANKS(ADDR_SURF_8_BANK) |
			   BANK_WIDTH(ADDR_SURF_BANK_WIDTH_1) |
			   BANK_HEIGHT(ADDR_SURF_BANK_HEIGHT_1) |
			   MACRO_TILE_ASPECT(ADDR_SURF_MACRO_ASPECT_1));

		for (reg_offset = 0; reg_offset < num_tile_mode_states; reg_offset++)
			WREG32(GB_TILE_MODE0 + (reg_offset * 4), tile[reg_offset]);
		break;

	default:
		DRM_ERROR("unknown asic: 0x%x\n", rdev->family);
	}
}

static void si_select_se_sh(struct radeon_device *rdev,
			    u32 se_num, u32 sh_num)
{
	u32 data = INSTANCE_BROADCAST_WRITES;

	if ((se_num == 0xffffffff) && (sh_num == 0xffffffff))
		data |= SH_BROADCAST_WRITES | SE_BROADCAST_WRITES;
	else if (se_num == 0xffffffff)
		data |= SE_BROADCAST_WRITES | SH_INDEX(sh_num);
	else if (sh_num == 0xffffffff)
		data |= SH_BROADCAST_WRITES | SE_INDEX(se_num);
	else
		data |= SH_INDEX(sh_num) | SE_INDEX(se_num);
	WREG32(GRBM_GFX_INDEX, data);
}

static u32 si_get_cu_enabled(struct radeon_device *rdev, u32 cu_per_sh)
{
	u32 data, mask;

	data = RREG32(CC_GC_SHADER_ARRAY_CONFIG);
	if (data & 1)
		data &= INACTIVE_CUS_MASK;
	else
		data = 0;
	data |= RREG32(GC_USER_SHADER_ARRAY_CONFIG);

	data >>= INACTIVE_CUS_SHIFT;

	mask = si_create_bitmask(cu_per_sh);

	return ~data & mask;
}

static void si_setup_spi(struct radeon_device *rdev,
			 u32 se_num, u32 sh_per_se,
			 u32 cu_per_sh)
{
	int i, j, k;
	u32 data, mask, active_cu;

	for (i = 0; i < se_num; i++) {
		for (j = 0; j < sh_per_se; j++) {
			si_select_se_sh(rdev, i, j);
			data = RREG32(SPI_STATIC_THREAD_MGMT_3);
			active_cu = si_get_cu_enabled(rdev, cu_per_sh);

			mask = 1;
			for (k = 0; k < 16; k++) {
				mask <<= k;
				if (active_cu & mask) {
					data &= ~mask;
					WREG32(SPI_STATIC_THREAD_MGMT_3, data);
					break;
				}
			}
		}
	}
	si_select_se_sh(rdev, 0xffffffff, 0xffffffff);
}

static u32 si_get_rb_disabled(struct radeon_device *rdev,
			      u32 max_rb_num_per_se,
			      u32 sh_per_se)
{
	u32 data, mask;

	data = RREG32(CC_RB_BACKEND_DISABLE);
	if (data & 1)
		data &= BACKEND_DISABLE_MASK;
	else
		data = 0;
	data |= RREG32(GC_USER_RB_BACKEND_DISABLE);

	data >>= BACKEND_DISABLE_SHIFT;

	mask = si_create_bitmask(max_rb_num_per_se / sh_per_se);

	return data & mask;
}

static void si_setup_rb(struct radeon_device *rdev,
			u32 se_num, u32 sh_per_se,
			u32 max_rb_num_per_se)
{
	int i, j;
	u32 data, mask;
	u32 disabled_rbs = 0;
	u32 enabled_rbs = 0;

	for (i = 0; i < se_num; i++) {
		for (j = 0; j < sh_per_se; j++) {
			si_select_se_sh(rdev, i, j);
			data = si_get_rb_disabled(rdev, max_rb_num_per_se, sh_per_se);
			disabled_rbs |= data << ((i * sh_per_se + j) * TAHITI_RB_BITMAP_WIDTH_PER_SH);
		}
	}
	si_select_se_sh(rdev, 0xffffffff, 0xffffffff);

	mask = 1;
	for (i = 0; i < max_rb_num_per_se * se_num; i++) {
		if (!(disabled_rbs & mask))
			enabled_rbs |= mask;
		mask <<= 1;
	}

	rdev->config.si.backend_enable_mask = enabled_rbs;

	for (i = 0; i < se_num; i++) {
		si_select_se_sh(rdev, i, 0xffffffff);
		data = 0;
		for (j = 0; j < sh_per_se; j++) {
			switch (enabled_rbs & 3) {
			case 1:
				data |= (RASTER_CONFIG_RB_MAP_0 << (i * sh_per_se + j) * 2);
				break;
			case 2:
				data |= (RASTER_CONFIG_RB_MAP_3 << (i * sh_per_se + j) * 2);
				break;
			case 3:
			default:
				data |= (RASTER_CONFIG_RB_MAP_2 << (i * sh_per_se + j) * 2);
				break;
			}
			enabled_rbs >>= 2;
		}
		WREG32(PA_SC_RASTER_CONFIG, data);
	}
	si_select_se_sh(rdev, 0xffffffff, 0xffffffff);
}

static u32 si_get_cu_active_bitmap(struct radeon_device *rdev, u32 se, u32 sh)
{
	u32 mask = 0, tmp, tmp1;
	int i;

	si_select_se_sh(rdev, se, sh);
	tmp = RREG32(CC_GC_SHADER_ARRAY_CONFIG);
	tmp1 = RREG32(GC_USER_SHADER_ARRAY_CONFIG);
	si_select_se_sh(rdev, 0xffffffff, 0xffffffff);

	tmp &= 0xffff0000;

	tmp |= tmp1;
	tmp >>= 16;

	for (i = 0; i < rdev->config.si.max_cu_per_sh; i ++) {
		mask <<= 1;
		mask |= 1;
	}

	return (~tmp) & mask;
}

/* Golden registers of the Linux amdgpu driver (radeon_golden.c): the
 * graphics-block entries (CB_HW_CONTROL, DB_DEBUG, SPI/SX/TA/TCP ...) are
 * written before the engines start -- the card's BIOS does not do it.
 * radeon_probe --regs compares all entries with the live card. */
static void si_golden_gfx(struct radeon_device *rdev)
{
	unsigned n = radeon_golden_apply_gfx(rdev->rs);
	DRAD("gfx: golden registers of the Linux driver written (%u graphics-block entries)", (unsigned)n);
}

static void si_gpu_init(struct radeon_device *rdev)
{
	u32 gb_addr_config = 0;
	u32 mc_arb_ramcfg;
	u32 sx_debug_1;
	u32 hdp_host_path_cntl;
	u32 tmp;
	int i, j;

	switch (rdev->family) {
	case CHIP_TAHITI:
		rdev->config.si.max_shader_engines = 2;
		rdev->config.si.max_tile_pipes = 12;
		rdev->config.si.max_cu_per_sh = 8;
		rdev->config.si.max_sh_per_se = 2;
		rdev->config.si.max_backends_per_se = 4;
		rdev->config.si.max_texture_channel_caches = 12;
		rdev->config.si.max_gprs = 256;
		rdev->config.si.max_gs_threads = 32;
		rdev->config.si.max_hw_contexts = 8;

		rdev->config.si.sc_prim_fifo_size_frontend = 0x20;
		rdev->config.si.sc_prim_fifo_size_backend = 0x100;
		rdev->config.si.sc_hiz_tile_fifo_size = 0x30;
		rdev->config.si.sc_earlyz_tile_fifo_size = 0x130;
		gb_addr_config = TAHITI_GB_ADDR_CONFIG_GOLDEN;
		break;
	case CHIP_PITCAIRN:
		rdev->config.si.max_shader_engines = 2;
		rdev->config.si.max_tile_pipes = 8;
		rdev->config.si.max_cu_per_sh = 5;
		rdev->config.si.max_sh_per_se = 2;
		rdev->config.si.max_backends_per_se = 4;
		rdev->config.si.max_texture_channel_caches = 8;
		rdev->config.si.max_gprs = 256;
		rdev->config.si.max_gs_threads = 32;
		rdev->config.si.max_hw_contexts = 8;

		rdev->config.si.sc_prim_fifo_size_frontend = 0x20;
		rdev->config.si.sc_prim_fifo_size_backend = 0x100;
		rdev->config.si.sc_hiz_tile_fifo_size = 0x30;
		rdev->config.si.sc_earlyz_tile_fifo_size = 0x130;
		gb_addr_config = TAHITI_GB_ADDR_CONFIG_GOLDEN;
		break;
	case CHIP_VERDE:
	default:
		rdev->config.si.max_shader_engines = 1;
		rdev->config.si.max_tile_pipes = 4;
		rdev->config.si.max_cu_per_sh = 5;
		rdev->config.si.max_sh_per_se = 2;
		rdev->config.si.max_backends_per_se = 4;
		rdev->config.si.max_texture_channel_caches = 4;
		rdev->config.si.max_gprs = 256;
		rdev->config.si.max_gs_threads = 32;
		rdev->config.si.max_hw_contexts = 8;

		rdev->config.si.sc_prim_fifo_size_frontend = 0x20;
		rdev->config.si.sc_prim_fifo_size_backend = 0x40;
		rdev->config.si.sc_hiz_tile_fifo_size = 0x30;
		rdev->config.si.sc_earlyz_tile_fifo_size = 0x130;
		gb_addr_config = VERDE_GB_ADDR_CONFIG_GOLDEN;
		break;
	case CHIP_OLAND:
		rdev->config.si.max_shader_engines = 1;
		rdev->config.si.max_tile_pipes = 4;
		rdev->config.si.max_cu_per_sh = 6;
		rdev->config.si.max_sh_per_se = 1;
		rdev->config.si.max_backends_per_se = 2;
		rdev->config.si.max_texture_channel_caches = 4;
		rdev->config.si.max_gprs = 256;
		rdev->config.si.max_gs_threads = 16;
		rdev->config.si.max_hw_contexts = 8;

		rdev->config.si.sc_prim_fifo_size_frontend = 0x20;
		rdev->config.si.sc_prim_fifo_size_backend = 0x40;
		rdev->config.si.sc_hiz_tile_fifo_size = 0x30;
		rdev->config.si.sc_earlyz_tile_fifo_size = 0x130;
		gb_addr_config = VERDE_GB_ADDR_CONFIG_GOLDEN;
		break;
	case CHIP_HAINAN:
		rdev->config.si.max_shader_engines = 1;
		rdev->config.si.max_tile_pipes = 4;
		rdev->config.si.max_cu_per_sh = 5;
		rdev->config.si.max_sh_per_se = 1;
		rdev->config.si.max_backends_per_se = 1;
		rdev->config.si.max_texture_channel_caches = 2;
		rdev->config.si.max_gprs = 256;
		rdev->config.si.max_gs_threads = 16;
		rdev->config.si.max_hw_contexts = 8;

		rdev->config.si.sc_prim_fifo_size_frontend = 0x20;
		rdev->config.si.sc_prim_fifo_size_backend = 0x40;
		rdev->config.si.sc_hiz_tile_fifo_size = 0x30;
		rdev->config.si.sc_earlyz_tile_fifo_size = 0x130;
		gb_addr_config = HAINAN_GB_ADDR_CONFIG_GOLDEN;
		break;
	}

	/* Initialize HDP */
	for (i = 0, j = 0; i < 32; i++, j += 0x18) {
		WREG32((0x2c14 + j), 0x00000000);
		WREG32((0x2c18 + j), 0x00000000);
		WREG32((0x2c1c + j), 0x00000000);
		WREG32((0x2c20 + j), 0x00000000);
		WREG32((0x2c24 + j), 0x00000000);
	}

	WREG32(GRBM_CNTL, GRBM_READ_TIMEOUT(0xff));
	WREG32(SRBM_INT_CNTL, 1);
	WREG32(SRBM_INT_ACK, 1);

	si_fix_pci_max_read_req_size(rdev);

	WREG32(BIF_FB_EN, FB_READ_EN | FB_WRITE_EN);

	RREG32(MC_SHARED_CHMAP);
	mc_arb_ramcfg = RREG32(MC_ARB_RAMCFG);

	rdev->config.si.num_tile_pipes = rdev->config.si.max_tile_pipes;
	rdev->config.si.mem_max_burst_length_bytes = 256;
	tmp = (mc_arb_ramcfg & NOOFCOLS_MASK) >> NOOFCOLS_SHIFT;
	rdev->config.si.mem_row_size_in_kb = (4 * (1 << (8 + tmp))) / 1024;
	if (rdev->config.si.mem_row_size_in_kb > 4)
		rdev->config.si.mem_row_size_in_kb = 4;
	/* XXX use MC settings? */
	rdev->config.si.shader_engine_tile_size = 32;
	rdev->config.si.num_gpus = 1;
	rdev->config.si.multi_gpu_tile_size = 64;

	/* fix up row size */
	gb_addr_config &= ~ROW_SIZE_MASK;
	switch (rdev->config.si.mem_row_size_in_kb) {
	case 1:
	default:
		gb_addr_config |= ROW_SIZE(0);
		break;
	case 2:
		gb_addr_config |= ROW_SIZE(1);
		break;
	case 4:
		gb_addr_config |= ROW_SIZE(2);
		break;
	}

	/* setup tiling info dword.  gb_addr_config is not adequate since it does
	 * not have bank info, so create a custom tiling dword.
	 * bits 3:0   num_pipes
	 * bits 7:4   num_banks
	 * bits 11:8  group_size
	 * bits 15:12 row_size
	 */
	rdev->config.si.tile_config = 0;
	switch (rdev->config.si.num_tile_pipes) {
	case 1:
		rdev->config.si.tile_config |= (0 << 0);
		break;
	case 2:
		rdev->config.si.tile_config |= (1 << 0);
		break;
	case 4:
		rdev->config.si.tile_config |= (2 << 0);
		break;
	case 8:
	default:
		/* XXX what about 12? */
		rdev->config.si.tile_config |= (3 << 0);
		break;
	}
	switch ((mc_arb_ramcfg & NOOFBANK_MASK) >> NOOFBANK_SHIFT) {
	case 0: /* four banks */
		rdev->config.si.tile_config |= 0 << 4;
		break;
	case 1: /* eight banks */
		rdev->config.si.tile_config |= 1 << 4;
		break;
	case 2: /* sixteen banks */
	default:
		rdev->config.si.tile_config |= 2 << 4;
		break;
	}
	rdev->config.si.tile_config |=
		((gb_addr_config & PIPE_INTERLEAVE_SIZE_MASK) >> PIPE_INTERLEAVE_SIZE_SHIFT) << 8;
	rdev->config.si.tile_config |=
		((gb_addr_config & ROW_SIZE_MASK) >> ROW_SIZE_SHIFT) << 12;

	WREG32(GB_ADDR_CONFIG, gb_addr_config);
	WREG32(DMIF_ADDR_CONFIG, gb_addr_config);
	WREG32(DMIF_ADDR_CALC, gb_addr_config);
	WREG32(HDP_ADDR_CONFIG, gb_addr_config);
	WREG32(DMA_TILING_CONFIG + DMA0_REGISTER_OFFSET, gb_addr_config);
	WREG32(DMA_TILING_CONFIG + DMA1_REGISTER_OFFSET, gb_addr_config);
	if (rdev->has_uvd) {
		WREG32(UVD_UDEC_ADDR_CONFIG, gb_addr_config);
		WREG32(UVD_UDEC_DB_ADDR_CONFIG, gb_addr_config);
		WREG32(UVD_UDEC_DBW_ADDR_CONFIG, gb_addr_config);
	}

	si_tiling_mode_table_init(rdev);

	si_setup_rb(rdev, rdev->config.si.max_shader_engines,
		    rdev->config.si.max_sh_per_se,
		    rdev->config.si.max_backends_per_se);

	si_setup_spi(rdev, rdev->config.si.max_shader_engines,
		     rdev->config.si.max_sh_per_se,
		     rdev->config.si.max_cu_per_sh);

	rdev->config.si.active_cus = 0;
	for (i = 0; i < rdev->config.si.max_shader_engines; i++) {
		for (j = 0; j < rdev->config.si.max_sh_per_se; j++) {
			rdev->config.si.active_cus +=
				hweight32(si_get_cu_active_bitmap(rdev, i, j));
		}
	}

	si_golden_gfx(rdev);

	/* set HW defaults for 3D engine */
	WREG32(CP_QUEUE_THRESHOLDS, (ROQ_IB1_START(0x16) |
				     ROQ_IB2_START(0x2b)));
	WREG32(CP_MEQ_THRESHOLDS, MEQ1_START(0x30) | MEQ2_START(0x60));

	sx_debug_1 = RREG32(SX_DEBUG_1);
	WREG32(SX_DEBUG_1, sx_debug_1);

	WREG32(SPI_CONFIG_CNTL_1, VTX_DONE_DELAY(4));

	WREG32(PA_SC_FIFO_SIZE, (SC_FRONTEND_PRIM_FIFO_SIZE(rdev->config.si.sc_prim_fifo_size_frontend) |
				 SC_BACKEND_PRIM_FIFO_SIZE(rdev->config.si.sc_prim_fifo_size_backend) |
				 SC_HIZ_TILE_FIFO_SIZE(rdev->config.si.sc_hiz_tile_fifo_size) |
				 SC_EARLYZ_TILE_FIFO_SIZE(rdev->config.si.sc_earlyz_tile_fifo_size)));

	WREG32(VGT_NUM_INSTANCES, 1);

	WREG32(CP_PERFMON_CNTL, 0);

	WREG32(SQ_CONFIG, 0);

	WREG32(PA_SC_FORCE_EOV_MAX_CNTS, (FORCE_EOV_MAX_CLK_CNT(4095) |
					  FORCE_EOV_MAX_REZ_CNT(255)));

	WREG32(VGT_CACHE_INVALIDATION, CACHE_INVALIDATION(VC_AND_TC) |
	       AUTO_INVLD_EN(ES_AND_GS_AUTO));

	WREG32(VGT_GS_VERTEX_REUSE, 16);
	WREG32(PA_SC_LINE_STIPPLE_STATE, 0);

	WREG32(CB_PERFCOUNTER0_SELECT0, 0);
	WREG32(CB_PERFCOUNTER0_SELECT1, 0);
	WREG32(CB_PERFCOUNTER1_SELECT0, 0);
	WREG32(CB_PERFCOUNTER1_SELECT1, 0);
	WREG32(CB_PERFCOUNTER2_SELECT0, 0);
	WREG32(CB_PERFCOUNTER2_SELECT1, 0);
	WREG32(CB_PERFCOUNTER3_SELECT0, 0);
	WREG32(CB_PERFCOUNTER3_SELECT1, 0);

	tmp = RREG32(HDP_MISC_CNTL);
	tmp |= HDP_FLUSH_INVALIDATE_CACHE;
	WREG32(HDP_MISC_CNTL, tmp);

	hdp_host_path_cntl = RREG32(HDP_HOST_PATH_CNTL);
	WREG32(HDP_HOST_PATH_CNTL, hdp_host_path_cntl);

	WREG32(PA_CL_ENHANCE, CLIP_VTX_REORDER_ENA | NUM_CLIP_SEQ(3));

	udelay(50);
}

static void si_enable_gui_idle_interrupt(struct radeon_device *rdev,
					 bool enable)
{
	u32 tmp = RREG32(CP_INT_CNTL_RING0);
	u32 mask;
	int i;

	if (enable)
		tmp |= (CNTX_BUSY_INT_ENABLE | CNTX_EMPTY_INT_ENABLE);
	else
		tmp &= ~(CNTX_BUSY_INT_ENABLE | CNTX_EMPTY_INT_ENABLE);
	WREG32(CP_INT_CNTL_RING0, tmp);

	if (!enable) {
		/* read a gfx register */
		tmp = RREG32(DB_DEPTH_INFO);

		mask = RLC_BUSY_STATUS | GFX_POWER_STATUS | GFX_CLOCK_STATUS | GFX_LS_STATUS;
		for (i = 0; i < rdev->usec_timeout; i++) {
			if ((RREG32(RLC_STAT) & mask) == (GFX_CLOCK_STATUS | GFX_POWER_STATUS))
				break;
			udelay(1);
		}
	}
}

static void si_cp_enable(struct radeon_device *rdev, bool enable)
{
	if (enable)
		WREG32(CP_ME_CNTL, 0);
	else {
		WREG32(CP_ME_CNTL, (CP_ME_HALT | CP_PFP_HALT | CP_CE_HALT));
		WREG32(SCRATCH_UMSK, 0);
	}
	udelay(50);
}

/* ---- end of Linux si.c ------------------------------------------------ */

/* ---------------------------------------------------------------------
 * Leftovers of a previous driver
 *
 * A warm restart (and QEMU's reboot with a passed-through card) does not
 * reset the GPU: what RadeonHD.chip started keeps running -- interrupt
 * ring, RLC, interrupt sources, engines writing read pointers and fences
 * into system memory over the GART.  Linux si_irq_disable() /
 * si_rlc_stop() switch that off before anything else is started.
 * --------------------------------------------------------------------- */
#define DC_HPDx_INT_CONTROL(x)  (DC_HPD1_INT_CONTROL + (x) * 0xc)
static const u32 crtc_offsets[6] = {
    0x0000, 0x79f0 - 0x6df0, 0x105f0 - 0x6df0,
    0x111f0 - 0x6df0, 0x11df0 - 0x6df0, 0x129f0 - 0x6df0
};

/* Linux si_disable_interrupts() */
static void si_disable_interrupts(struct radeon_device *rdev)
{
    u32 ih_rb_cntl = RREG32(IH_RB_CNTL);
    u32 ih_cntl = RREG32(IH_CNTL);

    ih_rb_cntl &= ~IH_RB_ENABLE;
    ih_cntl &= ~ENABLE_INTR;
    WREG32(IH_RB_CNTL, ih_rb_cntl);
    WREG32(IH_CNTL, ih_cntl);
    /* set rptr, wptr to 0 */
    WREG32(IH_RB_RPTR, 0);
    WREG32(IH_RB_WPTR, 0);
}

/* Linux si_disable_interrupt_state() */
static void si_disable_interrupt_state(struct radeon_device *rdev, int num_crtc)
{
    int i;
    u32 tmp;

    tmp = RREG32(CP_INT_CNTL_RING0) &
        (CNTX_BUSY_INT_ENABLE | CNTX_EMPTY_INT_ENABLE);
    WREG32(CP_INT_CNTL_RING0, tmp);
    WREG32(CP_INT_CNTL_RING1, 0);
    WREG32(CP_INT_CNTL_RING2, 0);
    tmp = RREG32(DMA_CNTL + DMA0_REGISTER_OFFSET) & ~TRAP_ENABLE;
    WREG32(DMA_CNTL + DMA0_REGISTER_OFFSET, tmp);
    tmp = RREG32(DMA_CNTL + DMA1_REGISTER_OFFSET) & ~TRAP_ENABLE;
    WREG32(DMA_CNTL + DMA1_REGISTER_OFFSET, tmp);
    WREG32(GRBM_INT_CNTL, 0);
    WREG32(SRBM_INT_CNTL, 0);
    for (i = 0; i < num_crtc; i++)
        WREG32(INT_MASK + crtc_offsets[i], 0);
    for (i = 0; i < num_crtc; i++)
        WREG32(GRPH_INT_CONTROL + crtc_offsets[i], 0);

    if (num_crtc) {
        WREG32(DAC_AUTODETECT_INT_CONTROL, 0);

        for (i = 0; i < 6; i++)
            WREG32(DC_HPDx_INT_CONTROL(i),
                   RREG32(DC_HPDx_INT_CONTROL(i)) & DC_HPDx_INT_POLARITY);
    }
}

static void si_quiesce(struct radeon_device *rdev)
{
    u32 ih = RREG32(IH_RB_CNTL), rlc = RREG32(RLC_CNTL), me = RREG32(CP_ME_CNTL);
    int num_crtc = radeon_num_crtc(rdev->family);
    if (num_crtc > 6)
        num_crtc = 6;

    /* Linux si_irq_disable() */
    si_disable_interrupts(rdev);
    udelay(1000);
    si_disable_interrupt_state(rdev, num_crtc);
    /* Linux si_rlc_stop(), without the serdes wait (nothing is started yet) */
    WREG32(RLC_CNTL, 0);
    /* CP halted (si_cp_load_microcode halts it again), second DMA ring off */
    si_cp_enable(rdev, false);
    WREG32(DMA_RB_CNTL + DMA1_REGISTER_OFFSET,
           RREG32(DMA_RB_CNTL + DMA1_REGISTER_OFFSET) & ~DMA_RB_ENABLE);

    if ((ih & IH_RB_ENABLE) || rlc || !(me & CP_ME_HALT))
        DRAD("gfx: stopped what a previous driver left running:%s%s%s",
             (ih & IH_RB_ENABLE) ? " interrupt ring" : "",
             rlc ? " RLC" : "", !(me & CP_ME_HALT) ? " CP" : "");
}

/* ---------------------------------------------------------------------
 * Microcode
 * --------------------------------------------------------------------- */
#define FW(chip, part) \
    ".globl radeon_fw_" #chip "_" #part "\n" \
    "radeon_fw_" #chip "_" #part ":\n" \
    ".incbin \"firmware/radeon/" #chip "_" #part ".bin\"\n" \
    ".globl radeon_fw_" #chip "_" #part "_end\n" \
    "radeon_fw_" #chip "_" #part "_end:\n" \
    ".balign 4\n"
#define FW3(chip) FW(chip, pfp) FW(chip, me) FW(chip, ce)

__asm__(".pushsection .rodata\n"
        ".balign 4\n"
        FW3(tahiti) FW3(pitcairn) FW3(verde) FW3(oland) FW3(hainan)
        FW(tahiti, mc) FW(pitcairn, mc) FW(verde, mc) FW(oland, mc) FW(hainan, mc)
        FW(tahiti, smc) FW(pitcairn, smc) FW(pitcairn_k, smc) FW(verde, smc) FW(verde_k, smc)
        FW(oland, smc) FW(oland_k, smc) FW(hainan, smc) FW(hainan_k, smc) FW(banks_k_2, smc)
        FW(si58, mc)
        FW(tahiti, rlc) FW(pitcairn, rlc) FW(verde, rlc) FW(oland, rlc) FW(hainan, rlc)
        ".popsection\n");

#define FWDECL(chip, part) \
    extern const uint8 radeon_fw_##chip##_##part[], radeon_fw_##chip##_##part##_end[];
#define FWDECL3(chip) FWDECL(chip, pfp) FWDECL(chip, me) FWDECL(chip, ce)
FWDECL3(tahiti) FWDECL3(pitcairn) FWDECL3(verde) FWDECL3(oland) FWDECL3(hainan)
FWDECL(tahiti, mc) FWDECL(pitcairn, mc) FWDECL(verde, mc) FWDECL(oland, mc) FWDECL(hainan, mc)
FWDECL(tahiti, smc) FWDECL(pitcairn, smc) FWDECL(pitcairn_k, smc) FWDECL(verde, smc) FWDECL(verde_k, smc)
FWDECL(oland, smc) FWDECL(oland_k, smc) FWDECL(hainan, smc) FWDECL(hainan_k, smc) FWDECL(banks_k_2, smc)
FWDECL(si58, mc)
FWDECL(tahiti, rlc) FWDECL(pitcairn, rlc) FWDECL(verde, rlc) FWDECL(oland, rlc) FWDECL(hainan, rlc)

struct fw_blob { const uint8 *data, *end; };
#define FWB(chip, part) { radeon_fw_##chip##_##part, radeon_fw_##chip##_##part##_end }

/* 0.60: a microcode file by its linux-firmware name ("pitcairn_smc",
 * "pitcairn_mc", ...) for the DPM code (radeon_si_dpm_glue.c), which
 * picks the file the way Linux si_init_microcode() does */
const uint8 *radeon_si_fw_blob(const char *name, uint32 *size)
{
    static const struct { const char *name; struct fw_blob b; } tab[] = {
        { "tahiti_mc",    FWB(tahiti, mc) },    { "pitcairn_mc",   FWB(pitcairn, mc) },
        { "verde_mc",     FWB(verde, mc) },     { "oland_mc",      FWB(oland, mc) },
        { "hainan_mc",    FWB(hainan, mc) },    { "si58_mc",       FWB(si58, mc) },
        { "tahiti_smc",   FWB(tahiti, smc) },   { "pitcairn_smc",  FWB(pitcairn, smc) },
        { "pitcairn_k_smc", FWB(pitcairn_k, smc) }, { "verde_smc", FWB(verde, smc) },
        { "verde_k_smc",  FWB(verde_k, smc) },  { "oland_smc",     FWB(oland, smc) },
        { "oland_k_smc",  FWB(oland_k, smc) },  { "hainan_smc",    FWB(hainan, smc) },
        { "hainan_k_smc", FWB(hainan_k, smc) }, { "banks_k_2_smc", FWB(banks_k_2, smc) },
        { "tahiti_rlc",   FWB(tahiti, rlc) },   { "pitcairn_rlc",  FWB(pitcairn, rlc) },
        { "verde_rlc",    FWB(verde, rlc) },    { "oland_rlc",     FWB(oland, rlc) },
        { "hainan_rlc",   FWB(hainan, rlc) },
    };
    for (uint32 i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        const char *a = tab[i].name, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) {
            *size = (uint32)(tab[i].b.end - tab[i].b.data);
            return tab[i].b.data;
        }
    }
    *size = 0;
    return NULL;
}

/* Linux radeon_ucode.h: microcode sizes in dwords */
#define SI_PFP_UCODE_SIZE  2144
#define SI_PM4_UCODE_SIZE  2144
#define SI_CE_UCODE_SIZE   2144

static uint32 le32(const uint8 *p)
{
    return (uint32)p[0] | ((uint32)p[1] << 8) | ((uint32)p[2] << 16) | ((uint32)p[3] << 24);
}

/* gfx_firmware_header_v1_0 (radeon_ucode.h): the payload and its version;
 * NULL if the file does not look like one. */
static const uint8 *fw_payload(const struct fw_blob *b, uint32 dwords, const char *name,
                               uint32 *version)
{
    uint32 len = (uint32)(b->end - b->data);
    if (len < 44) goto bad;
    uint32 size = le32(b->data + 0), hdr = le32(b->data + 4);
    uint16 major = (uint16)(b->data[8] | (b->data[9] << 8));
    uint32 ucode_bytes = le32(b->data + 20), off = le32(b->data + 24);
    if (size != len || hdr < 44 || major != 1 || ucode_bytes != dwords * 4 ||
        off < hdr || off + ucode_bytes > len)
        goto bad;
    *version = le32(b->data + 16);
    return b->data + off;
bad:
    DRAD("gfx: microcode %s is not usable (%lu bytes)", name, (unsigned long)len);
    return NULL;
}

/* ---- memory controller sequencer microcode (0.54) ----------------------
 * Linux si_mc_load_microcode(), new_fw branch, with linux-firmware's
 * radeon/<chip>_mc.bin (mc_firmware_header_v1_0: I/O debug register pairs
 * and the sequencer program).  Loaded only when the sequencer is not
 * running (MC_SEQ_SUP_CNTL.RUN), as Linux and RadeonHD.chip do it
 * (RadeonHD.chip 3.7 carries the same program, 7775 dwords and 36 register
 * pairs for Pitcairn, and refuses to set clocks and voltages without it:
 * "Cannot set up default voltages and clocks because the MC microcode
 * hasn't been loaded").  The VBIOS POST of this card does not load it; the
 * memory then stays at its boot clock and the SetMemoryClock table changes
 * nothing.  Runs before the memory clock is set and before Picasso96 uses
 * card memory. */
#define MC_SEQ_SUP_CNTL_R          0x28c8
#define MC_SEQ_SUP_PGM_R           0x28cc
#define MC_SEQ_TRAIN_WAKEUP_CNTL_R 0x28e8
#define MC_SEQ_IO_DEBUG_INDEX_R    0x2a44
#define MC_SEQ_IO_DEBUG_DATA_R     0x2a48

int radeon_si_mc_load_microcode(struct RadeonState *rs)
{
    struct fw_blob b;
    switch (rs->chip) {
    case CHIP_TAHITI:   b = (struct fw_blob)FWB(tahiti, mc);   break;
    case CHIP_PITCAIRN: b = (struct fw_blob)FWB(pitcairn, mc); break;
    case CHIP_VERDE:    b = (struct fw_blob)FWB(verde, mc);    break;
    case CHIP_OLAND:    b = (struct fw_blob)FWB(oland, mc);    break;
    case CHIP_HAINAN:   b = (struct fw_blob)FWB(hainan, mc);   break;
    default:            return -1;
    }
    uint32 cntl = rad_rreg32(rs, MC_SEQ_SUP_CNTL_R);
    if (cntl == 0xFFFFFFFFu)
        return -1;
    if (cntl & 1) {
        DRAD("mc: memory controller sequencer running (MC_SEQ_SUP_CNTL 0x%08lx) -- microcode not loaded again",
             (unsigned long)cntl);
        return 0;
    }
    uint32 len = (uint32)(b.end - b.data);
    if (len < 40) goto bad;
    uint32 size = le32(b.data + 0), hdr = le32(b.data + 4);
    uint16 major = (uint16)(b.data[8] | (b.data[9] << 8));
    uint32 version = le32(b.data + 16);
    uint32 uc_bytes = le32(b.data + 20), uc_off = le32(b.data + 24);
    uint32 io_bytes = le32(b.data + 32), io_off = le32(b.data + 36);
    if (size != len || hdr < 40 || major != 1 || !uc_bytes || (uc_bytes & 3) || (io_bytes & 7) ||
        uc_off + uc_bytes > len || io_off + io_bytes > len)
        goto bad;

    /* reset the engine and set it writable */
    rad_wreg32(rs, MC_SEQ_SUP_CNTL_R, 0x00000008);
    rad_wreg32(rs, MC_SEQ_SUP_CNTL_R, 0x00000010);
    for (uint32 i = 0; i < io_bytes; i += 8) {
        rad_wreg32(rs, MC_SEQ_IO_DEBUG_INDEX_R, le32(b.data + io_off + i));
        rad_wreg32(rs, MC_SEQ_IO_DEBUG_DATA_R,  le32(b.data + io_off + i + 4));
    }
    for (uint32 i = 0; i < uc_bytes; i += 4)
        rad_wreg32(rs, MC_SEQ_SUP_PGM_R, le32(b.data + uc_off + i));
    /* engine back to active */
    rad_wreg32(rs, MC_SEQ_SUP_CNTL_R, 0x00000008);
    rad_wreg32(rs, MC_SEQ_SUP_CNTL_R, 0x00000004);
    rad_wreg32(rs, MC_SEQ_SUP_CNTL_R, 0x00000001);
    /* training: both channels (TRAIN_DONE_D0 bit 30, D1 bit 31), 100 ms each */
    uint32 t0 = 0, t1 = 0, w;
    for (t0 = 0; t0 < 100000; t0++) {
        if (rad_rreg32(rs, MC_SEQ_TRAIN_WAKEUP_CNTL_R) & (1u << 30)) break;
        radeon_udelay(1);
    }
    for (t1 = 0; t1 < 100000; t1++) {
        if (rad_rreg32(rs, MC_SEQ_TRAIN_WAKEUP_CNTL_R) & (1u << 31)) break;
        radeon_udelay(1);
    }
    w = rad_rreg32(rs, MC_SEQ_TRAIN_WAKEUP_CNTL_R);
    DRAD("mc: sequencer microcode %lu loaded (%lu dwords, %lu register pairs), training %s "
         "(MC_SEQ_TRAIN_WAKEUP_CNTL 0x%08lx, MC_SEQ_SUP_CNTL 0x%08lx)",
         (unsigned long)version, (unsigned long)(uc_bytes / 4), (unsigned long)(io_bytes / 8),
         (t0 < 100000 && t1 < 100000) ? "done" : "TIMED OUT",
         (unsigned long)w, (unsigned long)rad_rreg32(rs, MC_SEQ_SUP_CNTL_R));
    return (t0 < 100000 && t1 < 100000) ? 1 : -1;
bad:
    DRAD("mc: sequencer microcode not usable (%lu bytes)", (unsigned long)len);
    return -1;
}

/* Linux si_cp_load_microcode(), new_fw branch */
static bool si_cp_load_microcode(struct radeon_device *rdev, const struct fw_blob fw[3])
{
    uint32 vp, vm, vc;
    const uint8 *pfp = fw_payload(&fw[0], SI_PFP_UCODE_SIZE, "pfp", &vp);
    const uint8 *me  = fw_payload(&fw[1], SI_PM4_UCODE_SIZE, "me",  &vm);
    const uint8 *ce  = fw_payload(&fw[2], SI_CE_UCODE_SIZE,  "ce",  &vc);
    int i;

    if (!pfp || !me || !ce)
        return false;
    DRAD("gfx: microcode pfp %lu, me %lu, ce %lu", (unsigned long)vp,
         (unsigned long)vm, (unsigned long)vc);

    si_cp_enable(rdev, false);

    WREG32(CP_PFP_UCODE_ADDR, 0);
    for (i = 0; i < SI_PFP_UCODE_SIZE; i++)
        WREG32(CP_PFP_UCODE_DATA, le32(pfp + 4 * i));
    WREG32(CP_PFP_UCODE_ADDR, 0);

    WREG32(CP_CE_UCODE_ADDR, 0);
    for (i = 0; i < SI_CE_UCODE_SIZE; i++)
        WREG32(CP_CE_UCODE_DATA, le32(ce + 4 * i));
    WREG32(CP_CE_UCODE_ADDR, 0);

    WREG32(CP_ME_RAM_WADDR, 0);
    for (i = 0; i < SI_PM4_UCODE_SIZE; i++)
        WREG32(CP_ME_RAM_DATA, le32(me + 4 * i));
    WREG32(CP_ME_RAM_WADDR, 0);

    WREG32(CP_PFP_UCODE_ADDR, 0);
    WREG32(CP_CE_UCODE_ADDR, 0);
    WREG32(CP_ME_RAM_WADDR, 0);
    WREG32(CP_ME_RAM_RADDR, 0);
    return true;
}

/* ---------------------------------------------------------------------
 * Ring 0
 * --------------------------------------------------------------------- */
static struct radeon_device g_si;
static struct {
    volatile uint32 *cpu;
    uint64           gpu;
    uint32           dw;            /* size in dwords, power of two */
    uint32           wptr;
    bool             ready;
    /* 2D drawing (radeon_si_gfx_2d_init) */
    bool             draw;
    uint64           sh_gpu;        /* shaders, see SH_* offsets */
    volatile uint32 *fence_cpu;
    uint64           fence_gpu;
    uint32           seq;           /* last fence sequence number emitted */
    uint32           raster_config;
    bool             async;         /* do not wait after each operation */
    /* delayed start, state caches (see begin_op / draw_finish) */
    uint32           rptr_seen;     /* last read pointer read: the engine is at least there */
    uint32           pending;       /* draws written, doorbell not yet rung */
    uint32           unfenced;      /* draws without a fence behind them */
    uint32           done_seq;      /* newest fence seen */
    bool             need_barrier;  /* CPU/DMA changed memory: invalidate before the next draw */
    bool             last_reader;   /* the last draw read card memory in its shader */
    bool             dirty_writes;  /* draws since the last barrier */
    /* card memory written / read by the draws since the last barrier
     * (byte ranges of MC addresses, [lo, hi)); a draw needs a barrier only
     * if it reads what one of them wrote or writes what one of them read */
#define RANGES 8
    uint64           wr_lo[RANGES], wr_hi[RANGES], rd_lo[RANGES], rd_hi[RANGES];
    u32              n_wr, n_rd;
    /* compute (0.45): ranges written by dispatches since the last barrier,
     * compute used since the last barrier / fence, paths usable, and the
     * size classes (bit 0: up to 64x64 pixels, 1: up to 256x256, 2: more)
     * where compute measured faster than the pixel shader at start */
    uint64           cw_lo[RANGES], cw_hi[RANGES];
    u32              n_cw;
    bool             cs_since_barrier, cs_since_fence;
    bool             cs_fill_ok, cs_copy_ok;
    u32              cs_fill_cls, cs_copy_cls;
    u32              force_path;    /* measurement: 0 automatic, 1 pixel shader, 2 compute */
    u32              bad_bpp;       /* pitch series: bpp (bit 1/2/4) the pixel-shader path got wrong */
    /* 0.46: fence in main memory (over the GART): no HDP invalidate and no
     * VRAM read while waiting; the CPU's data cache line is dropped first */
    bool             fence_ram;
    void           (*fence_inval)(volatile void *p);
    volatile uint32 *vram_fence_cpu;    /* the VRAM fence, kept for a way back */
    uint64           vram_fence_gpu;
    bool             cb_ok;
    bool             comp_ok;       /* composite self-test passed */
    bool             comp_bil_ok;   /* ... and the bilinear shader */
    bool             comp_mask_ok;  /* ... and the mask/colour shader (0.49) */
    bool             comp_t_ok;     /* ... and the general shader (0.58) */
    bool             comp_keep_ok;  /* ... and keeping the destination alpha (0.59) */
    bool             comp_keep_a;   /* next composites: alpha channel not written (IgnoreDestAlpha) */
    uint64           cb_dst;
    u32              cb_pitch, cb_bpp, cb_rows, cb_rop;
    bool             cb_kill;
    u32              ps_code;       /* SH_* offset of the pixel shader set, 0 = none */
    u32              batch;         /* draws per doorbell + fence (1: after each draw) */
    bool             hung;          /* 0.61: a fence did not come (wait_seq timeout) */
    struct radeon_gfx_stats st;
} R;


static inline void ppc_sync(void)
{
#if defined(__powerpc__) || defined(__PPC__)
    __asm__ __volatile__ ("sync" ::: "memory");
#endif
}

static void ring_write(u32 v)
{
    R.cpu[R.wptr & (R.dw - 1)] = v;
    R.wptr++;
}

/* Linux radeon_ring_commit(): pad with type-2 NOPs to 8 dwords, HDP
 * flush (ring in VRAM), write pointer. */
static void ring_commit(struct radeon_device *rdev)
{
    while (R.wptr & 7)
        ring_write(CP_PACKET2);
    ppc_sync();
    WREG32(HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)RREG32(HDP_MEM_COHERENCY_FLUSH_CNTL);
    WREG32(CP_RB0_WPTR, R.wptr & (R.dw - 1));
    (void)RREG32(CP_RB0_WPTR);
}

static uint32 order_base_2(uint32 n)
{
    uint32 o = 0;
    while ((1u << o) < n) o++;
    return o;
}

/* Linux si_cp_start(), GFX ring part */
static void si_cp_start(struct radeon_device *rdev)
{
    u32 i;

    /* init the CP */
    ring_write(PACKET3(PACKET3_ME_INITIALIZE, 5));
    ring_write(0x1);
    ring_write(0x0);
    ring_write(rdev->config.si.max_hw_contexts - 1);
    ring_write(PACKET3_ME_INITIALIZE_DEVICE_ID(1));
    ring_write(0);
    ring_write(0);

    /* init the CE partitions */
    ring_write(PACKET3(PACKET3_SET_BASE, 2));
    ring_write(PACKET3_BASE_INDEX(CE_PARTITION_BASE));
    ring_write(0xc000);
    ring_write(0xe000);
    ring_commit(rdev);

    si_cp_enable(rdev, true);

    /* setup clear context state */
    ring_write(PACKET3(PACKET3_PREAMBLE_CNTL, 0));
    ring_write(PACKET3_PREAMBLE_BEGIN_CLEAR_STATE);

    for (i = 0; i < si_default_size; i++)
        ring_write(si_default_state[i]);

    ring_write(PACKET3(PACKET3_PREAMBLE_CNTL, 0));
    ring_write(PACKET3_PREAMBLE_END_CLEAR_STATE);

    /* set clear context state */
    ring_write(PACKET3(PACKET3_CLEAR_STATE, 0));
    ring_write(0);

    ring_write(PACKET3(PACKET3_SET_CONTEXT_REG, 2));
    ring_write(0x00000316);
    ring_write(0x0000000e); /* VGT_VERTEX_REUSE_BLOCK_CNTL */
    ring_write(0x00000010); /* VGT_OUT_DEALLOC_CNTL */
    ring_commit(rdev);

    /* clear the compute context state */
    ring_write(PACKET3_COMPUTE(PACKET3_CLEAR_STATE, 0));
    ring_write(0);
    ring_commit(rdev);
}

/* Linux r600_ring_test() */
static bool si_ring_test(struct radeon_device *rdev)
{
    u32 scratch = SCRATCH_REG0, tmp = 0;
    int i;

    WREG32(scratch, 0xCAFEDEAD);
    ring_write(PACKET3(PACKET3_SET_CONFIG_REG, 1));
    ring_write((scratch - PACKET3_SET_CONFIG_REG_OFFSET) >> 2);
    ring_write(0xDEADBEEF);
    ring_commit(rdev);
    for (i = 0; i < rdev->usec_timeout; i++) {
        tmp = RREG32(scratch);
        if (tmp == 0xDEADBEEF)
            break;
        udelay(1);
    }
    if (i < rdev->usec_timeout) {
        DRAD("gfx: ring test succeeded in %d usecs", i);
        return true;
    }
    DRAD("gfx: ring test failed (scratch 0x%04lX = 0x%08lX, rptr %lu, wptr %lu, "
         "GRBM_STATUS 0x%08lX, CP_ME_CNTL 0x%08lX)",
         (unsigned long)scratch, (unsigned long)tmp,
         (unsigned long)RREG32(CP_RB0_RPTR), (unsigned long)(R.wptr & (R.dw - 1)),
         (unsigned long)RREG32(GRBM_STATUS), (unsigned long)RREG32(CP_ME_CNTL));
    return false;
}

/* Linux si_cp_resume(), ring 0 only, no write-back */
static bool si_cp_resume(struct radeon_device *rdev, uint64 rptr_wb_gpu)
{
    u32 tmp, rb_bufsz;

    si_enable_gui_idle_interrupt(rdev, false);

    WREG32(CP_SEM_WAIT_TIMER, 0x0);
    WREG32(CP_SEM_INCOMPLETE_TIMER_CNTL, 0x0);

    /* Set the write pointer delay */
    WREG32(CP_RB_WPTR_DELAY, 0);

    WREG32(CP_DEBUG, 0);
    WREG32(SCRATCH_ADDR, (u32)((rptr_wb_gpu >> 8) & 0xFFFFFFFF));

    /* ring 0 - compute and gfx */
    rb_bufsz = order_base_2(R.dw * 4 / 8);
    tmp = (order_base_2(4096 / 8) << 8) | rb_bufsz;
    tmp |= BUF_SWAP_32BIT;                      /* big-endian host */
    WREG32(CP_RB0_CNTL, tmp);

    /* Initialize the ring buffer's read and write pointers */
    WREG32(CP_RB0_CNTL, tmp | RB_RPTR_WR_ENA);
    R.wptr = 0;
    WREG32(CP_RB0_WPTR, R.wptr);

    /* set the wb address whether it's enabled or not */
    WREG32(CP_RB0_RPTR_ADDR, (u32)rptr_wb_gpu & 0xFFFFFFFC);
    WREG32(CP_RB0_RPTR_ADDR_HI, (u32)(rptr_wb_gpu >> 32) & 0xFF);

    tmp |= RB_NO_UPDATE;                        /* no write-back */
    WREG32(SCRATCH_UMSK, 0);

    udelay(1000);
    WREG32(CP_RB0_CNTL, tmp);

    WREG32(CP_RB0_BASE, (u32)(R.gpu >> 8));

    /* start the ring */
    si_cp_start(rdev);
    return si_ring_test(rdev);
}

/* ---------------------------------------------------------------------
 * Entry points
 * --------------------------------------------------------------------- */
/* 0.60e: called between si_gpu_init and the CP start, where Linux
 * si_startup runs si_irq_init -> si_rlc_resume (rchip_gfx.c: the RLC) */
static void (*g_pre_cp)(void *ctx, uint32 se, uint32 sh_per_se, uint32 cu_per_sh);
static void *g_pre_cp_ctx;

void radeon_si_gfx_set_pre_cp(void (*fn)(void *ctx, uint32 se, uint32 sh_per_se, uint32 cu_per_sh),
                              void *ctx)
{
    g_pre_cp = fn;
    g_pre_cp_ctx = ctx;
}

/* 0.61: what the GPU reset needs to start the CP again */
static struct fw_blob g_fw[3];
static uint64 g_rptr_wb_gpu;

BOOL radeon_si_gfx_init(struct RadeonState *rs, volatile uint32 *ring_cpu,
                        uint64 ring_gpu, uint32 ring_bytes, uint64 rptr_wb_gpu)
{
    struct radeon_device *rdev = &g_si;
    struct fw_blob fw[3];

    R.ready = FALSE;
    switch (rs->chip) {
    case CHIP_TAHITI:   fw[0] = (struct fw_blob)FWB(tahiti, pfp);   fw[1] = (struct fw_blob)FWB(tahiti, me);   fw[2] = (struct fw_blob)FWB(tahiti, ce);   break;
    case CHIP_PITCAIRN: fw[0] = (struct fw_blob)FWB(pitcairn, pfp); fw[1] = (struct fw_blob)FWB(pitcairn, me); fw[2] = (struct fw_blob)FWB(pitcairn, ce); break;
    case CHIP_VERDE:    fw[0] = (struct fw_blob)FWB(verde, pfp);    fw[1] = (struct fw_blob)FWB(verde, me);    fw[2] = (struct fw_blob)FWB(verde, ce);    break;
    case CHIP_OLAND:    fw[0] = (struct fw_blob)FWB(oland, pfp);    fw[1] = (struct fw_blob)FWB(oland, me);    fw[2] = (struct fw_blob)FWB(oland, ce);    break;
    case CHIP_HAINAN:   fw[0] = (struct fw_blob)FWB(hainan, pfp);   fw[1] = (struct fw_blob)FWB(hainan, me);   fw[2] = (struct fw_blob)FWB(hainan, ce);   break;
    default:
        DRAD("gfx: graphics engine start is implemented for Southern Islands only");
        return FALSE;
    }
    if (!ring_cpu || ring_bytes < 4096 || (ring_bytes & (ring_bytes - 1)) || (ring_gpu & 0xFF)) {
        DRAD("gfx: no usable ring buffer");
        return FALSE;
    }
    if (!radeon_jiffies()) {
        DRAD("gfx: no time base");
        return FALSE;
    }

    for (unsigned i = 0; i < sizeof(*rdev); i++)
        ((uint8 *)rdev)[i] = 0;
    rdev->rs = rs;
    rdev->family = rs->chip;
    rdev->usec_timeout = 100000;                /* Linux RADEON_MAX_USEC_TIMEOUT */
    rdev->has_uvd = false;                      /* UVD is not started */
    R.cpu = ring_cpu;
    R.gpu = ring_gpu;
    R.dw  = ring_bytes / 4;
    for (uint32 i = 0; i < R.dw; i++)
        R.cpu[i] = CP_PACKET2;

    si_quiesce(rdev);
    si_gpu_init(rdev);
    DRAD("gfx: %lu shader engines, %lu CUs active, render backends 0x%02lx, tile config 0x%04lx",
         (unsigned long)rdev->config.si.max_shader_engines,
         (unsigned long)rdev->config.si.active_cus,
         (unsigned long)rdev->config.si.backend_enable_mask,
         (unsigned long)rdev->config.si.tile_config);
    if (g_pre_cp)
        g_pre_cp(g_pre_cp_ctx, rdev->config.si.max_shader_engines,
                 rdev->config.si.max_sh_per_se, rdev->config.si.max_cu_per_sh);

    for (int k = 0; k < 3; k++)
        g_fw[k] = fw[k];
    g_rptr_wb_gpu = rptr_wb_gpu;
    if (!si_cp_load_microcode(rdev, fw))
        return FALSE;
    if (!si_cp_resume(rdev, rptr_wb_gpu)) {
        si_cp_enable(rdev, false);
        return FALSE;
    }
    R.ready = TRUE;
    return TRUE;
}

void radeon_si_gfx_stop(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;
    if (!R.ready || rdev->rs != rs)
        return;
    si_cp_enable(rdev, false);
    R.ready = FALSE;
}

/* ---------------------------------------------------------------------
 * 0.61: GPU reset after a hang -- Linux si_asic_reset() (soft reset only;
 * radeon_hard_reset is 0 by default, so Linux does no PCI config reset
 * either) with si_gpu_check_soft_reset() / si_gpu_soft_reset() and the
 * evergreen_mc_stop() / evergreen_mc_resume() it calls.  What Linux
 * radeon_gpu_reset() does afterwards is done by radeon.chip's own start
 * code: radeon_si_gfx_restart() (si_gpu_init, RLC, CP, ring test),
 * radeon_si_gfx_2d_restart() (fences forced complete, 2D state again),
 * the DMA engine and the mode set in rchip_gfx.c.  Not done: Linux
 * radeon_resume() also runs atom_asic_init() and the power management
 * resume (si_resume); the SMC is not touched by the soft reset.
 * --------------------------------------------------------------------- */
static void emit_2d_state(struct radeon_device *rdev);
static void emit_fence(void);
static bool wait_seq(struct radeon_device *rdev, u32 seq, const char *what);

#define EG_CRTC_CONTROL               0x6e70
#define   EG_CRTC_MASTER_EN           (1u << 0)
#define EG_CRTC_BLANK_CONTROL         0x6e74
#define   EG_CRTC_BLANK_DATA_EN       (1u << 8)
#define EG_CRTC_STATUS                0x6e8c
#define   EG_CRTC_V_BLANK             (1u << 0)
#define EG_CRTC_STATUS_POSITION       0x6e90
#define EG_CRTC_STATUS_HV_COUNT       0x6ea0
#define EG_CRTC_UPDATE_LOCK           0x6ed4
#define EG_MASTER_UPDATE_LOCK         0x6ef4
#define EG_MASTER_UPDATE_MODE         0x6ef8
#define EG_GRPH_UPDATE                0x6844
#define   EG_GRPH_SURFACE_UPDATE_PENDING (1u << 2)
#define   EG_GRPH_UPDATE_LOCK         (1u << 16)
#define EG_GRPH_PRIMARY_SURFACE_ADDRESS        0x6810
#define EG_GRPH_SECONDARY_SURFACE_ADDRESS      0x6814
#define EG_GRPH_PRIMARY_SURFACE_ADDRESS_HIGH   0x681c
#define EG_GRPH_SECONDARY_SURFACE_ADDRESS_HIGH 0x6820
#define EG_VGA_MEMORY_BASE_ADDRESS    0x310
#define EG_VGA_MEMORY_BASE_ADDRESS_HIGH 0x324
#define EG_VGA_RENDER_CONTROL         0x300
#define EG_BLACKOUT_MODE_MASK         0x00000007
#define RST_CP_STALLED_STAT1          0x8674
#define RST_CP_STALLED_STAT2          0x8678
#define RST_CP_BUSY_STAT              0x867C
#define RST_CP_STAT                   0x8680
#define R600_BIOS_3_SCRATCH_REG       0x1730
#define S3_ASIC_GUI_ENGINE_HUNG       0x20000000u

#define RESET_GFX      (1u << 0)
#define RESET_COMPUTE  (1u << 1)
#define RESET_DMA      (1u << 2)
#define RESET_CP       (1u << 3)
#define RESET_GRBM     (1u << 4)
#define RESET_DMA1     (1u << 5)
#define RESET_RLC      (1u << 6)
#define RESET_SEM      (1u << 7)
#define RESET_IH       (1u << 8)
#define RESET_VMC      (1u << 9)
#define RESET_MC       (1u << 10)
#define RESET_DISPLAY  (1u << 11)

struct mc_save {                    /* Linux struct evergreen_mc_save */
    u32  vga_render_control;
    u32  vga_hdp_control;
    bool crtc_enabled[6];
};

static int reset_num_crtc(struct radeon_device *rdev)
{
    int n = radeon_num_crtc(rdev->family);
    return n > 6 ? 6 : n;
}

/* Linux evergreen_is_display_hung() */
static bool rst_display_hung(struct radeon_device *rdev)
{
    u32 crtc_hung = 0, crtc_status[6] = { 0 }, i, j, tmp;
    int n = reset_num_crtc(rdev);

    for (i = 0; i < (u32)n; i++) {
        if (RREG32(EG_CRTC_CONTROL + crtc_offsets[i]) & EG_CRTC_MASTER_EN) {
            crtc_status[i] = RREG32(EG_CRTC_STATUS_HV_COUNT + crtc_offsets[i]);
            crtc_hung |= (1u << i);
        }
    }
    for (j = 0; j < 10; j++) {
        for (i = 0; i < (u32)n; i++) {
            if (crtc_hung & (1u << i)) {
                tmp = RREG32(EG_CRTC_STATUS_HV_COUNT + crtc_offsets[i]);
                if (tmp != crtc_status[i])
                    crtc_hung &= ~(1u << i);
            }
        }
        if (crtc_hung == 0)
            return false;
        udelay(100);
    }
    return true;
}

/* Linux si_gpu_check_soft_reset() */
static u32 rst_check(struct radeon_device *rdev)
{
    u32 reset_mask = 0, tmp;

    tmp = RREG32(GRBM_STATUS);
    if (tmp & (PA_BUSY | SC_BUSY | BCI_BUSY | SX_BUSY | TA_BUSY | VGT_BUSY |
               DB_BUSY | CB_BUSY | GDS_BUSY | SPI_BUSY | IA_BUSY | IA_BUSY_NO_DMA))
        reset_mask |= RESET_GFX;
    if (tmp & (CF_RQ_PENDING | PF_RQ_PENDING | CP_BUSY | CP_COHERENCY_BUSY))
        reset_mask |= RESET_CP;
    if (tmp & GRBM_EE_BUSY)
        reset_mask |= RESET_GRBM | RESET_GFX | RESET_CP;

    tmp = RREG32(GRBM_STATUS2);
    if (tmp & (RLC_RQ_PENDING | RLC_BUSY))
        reset_mask |= RESET_RLC;

    tmp = RREG32(DMA_STATUS_REG + DMA0_REGISTER_OFFSET);
    if (!(tmp & DMA_IDLE))
        reset_mask |= RESET_DMA;
    tmp = RREG32(DMA_STATUS_REG + DMA1_REGISTER_OFFSET);
    if (!(tmp & DMA_IDLE))
        reset_mask |= RESET_DMA1;

    tmp = RREG32(SRBM_STATUS2);
    if (tmp & DMA_BUSY)
        reset_mask |= RESET_DMA;
    if (tmp & DMA1_BUSY)
        reset_mask |= RESET_DMA1;

    tmp = RREG32(SRBM_STATUS);
    if (tmp & IH_BUSY)
        reset_mask |= RESET_IH;
    if (tmp & SEM_BUSY)
        reset_mask |= RESET_SEM;
    if (tmp & GRBM_RQ_PENDING)
        reset_mask |= RESET_GRBM;
    if (tmp & VMC_BUSY)
        reset_mask |= RESET_VMC;
    if (tmp & (MCB_BUSY | MCB_NON_DISPLAY_BUSY | MCC_BUSY | MCD_BUSY))
        reset_mask |= RESET_MC;

    if (rst_display_hung(rdev))
        reset_mask |= RESET_DISPLAY;

    tmp = RREG32(VM_L2_STATUS);
    if (tmp & L2_BUSY)
        reset_mask |= RESET_VMC;

    /* Skip MC reset as it's mostly likely not hung, just busy */
    if (reset_mask & RESET_MC)
        reset_mask &= ~RESET_MC;
    return reset_mask;
}

/* Linux evergreen_print_gpu_status_regs() */
static void rst_print_status(struct radeon_device *rdev)
{
    DRAD("gfx reset:   GRBM_STATUS 0x%08lx, GRBM_STATUS_SE0 0x%08lx, GRBM_STATUS_SE1 0x%08lx",
         (unsigned long)RREG32(GRBM_STATUS), (unsigned long)RREG32(GRBM_STATUS_SE0),
         (unsigned long)RREG32(GRBM_STATUS_SE1));
    DRAD("gfx reset:   SRBM_STATUS 0x%08lx, SRBM_STATUS2 0x%08lx, CP_STALLED_STAT1 0x%08lx, "
         "CP_STALLED_STAT2 0x%08lx, CP_BUSY_STAT 0x%08lx, CP_STAT 0x%08lx",
         (unsigned long)RREG32(SRBM_STATUS), (unsigned long)RREG32(SRBM_STATUS2),
         (unsigned long)RREG32(RST_CP_STALLED_STAT1), (unsigned long)RREG32(RST_CP_STALLED_STAT2),
         (unsigned long)RREG32(RST_CP_BUSY_STAT), (unsigned long)RREG32(RST_CP_STAT));
    DRAD("gfx reset:   DMA_STATUS_REG 0x%08lx / 0x%08lx",
         (unsigned long)RREG32(DMA_STATUS_REG + DMA0_REGISTER_OFFSET),
         (unsigned long)RREG32(DMA_STATUS_REG + DMA1_REGISTER_OFFSET));
}

/* Linux dce4_is_in_vblank / dce4_is_counter_moving / dce4_wait_for_vblank */
static bool rst_in_vblank(struct radeon_device *rdev, int crtc)
{
    return (RREG32(EG_CRTC_STATUS + crtc_offsets[crtc]) & EG_CRTC_V_BLANK) != 0;
}

static bool rst_counter_moving(struct radeon_device *rdev, int crtc)
{
    u32 pos1 = RREG32(EG_CRTC_STATUS_POSITION + crtc_offsets[crtc]);
    u32 pos2 = RREG32(EG_CRTC_STATUS_POSITION + crtc_offsets[crtc]);
    return pos1 != pos2;
}

static void rst_wait_for_vblank(struct radeon_device *rdev, int crtc)
{
    unsigned i = 0;

    if (crtc >= reset_num_crtc(rdev))
        return;
    if (!(RREG32(EG_CRTC_CONTROL + crtc_offsets[crtc]) & EG_CRTC_MASTER_EN))
        return;
    while (rst_in_vblank(rdev, crtc)) {
        if (i++ % 100 == 0) {
            if (!rst_counter_moving(rdev, crtc))
                break;
        }
    }
    while (!rst_in_vblank(rdev, crtc)) {
        if (i++ % 100 == 0) {
            if (!rst_counter_moving(rdev, crtc))
                break;
        }
    }
}

/* Linux evergreen_mc_wait_for_idle() */
static int rst_mc_wait_for_idle(struct radeon_device *rdev)
{
    unsigned i;
    for (i = 0; i < rdev->usec_timeout; i++) {
        if (!(RREG32(SRBM_STATUS) & 0x1F00))
            return 0;
        udelay(1);
    }
    return -1;
}

/* Linux evergreen_mc_stop() (DCE6: no DP SST blanking, that is DCE5) */
static void rst_mc_stop(struct radeon_device *rdev, struct mc_save *save)
{
    u32 crtc_enabled, tmp, frame_count, blackout;
    int i, j, n = reset_num_crtc(rdev);

    save->vga_render_control = RREG32(EG_VGA_RENDER_CONTROL);
    save->vga_hdp_control = RREG32(VGA_HDP_CONTROL);
    /* disable VGA render */
    WREG32(EG_VGA_RENDER_CONTROL, 0);
    /* blank the display controllers */
    for (i = 0; i < n; i++) {
        crtc_enabled = RREG32(EG_CRTC_CONTROL + crtc_offsets[i]) & EG_CRTC_MASTER_EN;
        if (crtc_enabled) {
            save->crtc_enabled[i] = true;
            tmp = RREG32(EG_CRTC_BLANK_CONTROL + crtc_offsets[i]);
            if (!(tmp & EG_CRTC_BLANK_DATA_EN)) {
                rst_wait_for_vblank(rdev, i);
                WREG32(EG_CRTC_UPDATE_LOCK + crtc_offsets[i], 1);
                tmp |= EG_CRTC_BLANK_DATA_EN;
                WREG32(EG_CRTC_BLANK_CONTROL + crtc_offsets[i], tmp);
                WREG32(EG_CRTC_UPDATE_LOCK + crtc_offsets[i], 0);
            }
            /* wait for the next frame */
            frame_count = RREG32(CRTC_STATUS_FRAME_COUNT + crtc_offsets[i]);
            for (j = 0; j < (int)rdev->usec_timeout; j++) {
                if (RREG32(CRTC_STATUS_FRAME_COUNT + crtc_offsets[i]) != frame_count)
                    break;
                udelay(1);
            }
            /* XXX this is a hack to avoid strange behavior with EFI on certain systems */
            WREG32(EG_CRTC_UPDATE_LOCK + crtc_offsets[i], 1);
            tmp = RREG32(EG_CRTC_CONTROL + crtc_offsets[i]);
            tmp &= ~EG_CRTC_MASTER_EN;
            WREG32(EG_CRTC_CONTROL + crtc_offsets[i], tmp);
            WREG32(EG_CRTC_UPDATE_LOCK + crtc_offsets[i], 0);
            save->crtc_enabled[i] = false;
        } else {
            save->crtc_enabled[i] = false;
        }
    }

    rst_mc_wait_for_idle(rdev);

    blackout = RREG32(MC_SHARED_BLACKOUT_CNTL);
    if ((blackout & EG_BLACKOUT_MODE_MASK) != 1) {
        /* Block CPU access */
        WREG32(BIF_FB_EN, 0);
        /* blackout the MC */
        blackout &= ~EG_BLACKOUT_MODE_MASK;
        WREG32(MC_SHARED_BLACKOUT_CNTL, blackout | 1);
    }
    /* wait for the MC to settle */
    udelay(100);

    /* lock double buffered regs */
    for (i = 0; i < n; i++) {
        if (save->crtc_enabled[i]) {
            tmp = RREG32(EG_GRPH_UPDATE + crtc_offsets[i]);
            if (!(tmp & EG_GRPH_UPDATE_LOCK)) {
                tmp |= EG_GRPH_UPDATE_LOCK;
                WREG32(EG_GRPH_UPDATE + crtc_offsets[i], tmp);
            }
            tmp = RREG32(EG_MASTER_UPDATE_LOCK + crtc_offsets[i]);
            if (!(tmp & 1)) {
                tmp |= 1;
                WREG32(EG_MASTER_UPDATE_LOCK + crtc_offsets[i], tmp);
            }
        }
    }
}

/* Linux evergreen_mc_resume(); vram_start = MC_VM_FB_LOCATION start */
static void rst_mc_resume(struct radeon_device *rdev, struct mc_save *save)
{
    u32 tmp, frame_count;
    int i, j, n = reset_num_crtc(rdev);
    uint64 vram_start = (uint64)(RREG32(0x2024) & 0xFFFFu) << 24;

    /* update crtc base addresses */
    for (i = 0; i < n; i++) {
        WREG32(EG_GRPH_PRIMARY_SURFACE_ADDRESS_HIGH + crtc_offsets[i], (u32)(vram_start >> 32));
        WREG32(EG_GRPH_SECONDARY_SURFACE_ADDRESS_HIGH + crtc_offsets[i], (u32)(vram_start >> 32));
        WREG32(EG_GRPH_PRIMARY_SURFACE_ADDRESS + crtc_offsets[i], (u32)vram_start);
        WREG32(EG_GRPH_SECONDARY_SURFACE_ADDRESS + crtc_offsets[i], (u32)vram_start);
    }
    WREG32(EG_VGA_MEMORY_BASE_ADDRESS_HIGH, (u32)(vram_start >> 32));
    WREG32(EG_VGA_MEMORY_BASE_ADDRESS, (u32)vram_start);

    /* unlock regs and wait for update */
    for (i = 0; i < n; i++) {
        if (save->crtc_enabled[i]) {
            tmp = RREG32(EG_MASTER_UPDATE_MODE + crtc_offsets[i]);
            if ((tmp & 0x7) != 0) {
                tmp &= ~0x7u;
                WREG32(EG_MASTER_UPDATE_MODE + crtc_offsets[i], tmp);
            }
            tmp = RREG32(EG_GRPH_UPDATE + crtc_offsets[i]);
            if (tmp & EG_GRPH_UPDATE_LOCK) {
                tmp &= ~EG_GRPH_UPDATE_LOCK;
                WREG32(EG_GRPH_UPDATE + crtc_offsets[i], tmp);
            }
            tmp = RREG32(EG_MASTER_UPDATE_LOCK + crtc_offsets[i]);
            if (tmp & 1) {
                tmp &= ~1u;
                WREG32(EG_MASTER_UPDATE_LOCK + crtc_offsets[i], tmp);
            }
            for (j = 0; j < (int)rdev->usec_timeout; j++) {
                tmp = RREG32(EG_GRPH_UPDATE + crtc_offsets[i]);
                if ((tmp & EG_GRPH_SURFACE_UPDATE_PENDING) == 0)
                    break;
                udelay(1);
            }
        }
    }

    /* unblackout the MC */
    tmp = RREG32(MC_SHARED_BLACKOUT_CNTL);
    tmp &= ~EG_BLACKOUT_MODE_MASK;
    WREG32(MC_SHARED_BLACKOUT_CNTL, tmp);
    /* allow CPU access */
    WREG32(BIF_FB_EN, FB_READ_EN | FB_WRITE_EN);

    for (i = 0; i < n; i++) {
        if (save->crtc_enabled[i]) {
            tmp = RREG32(EG_CRTC_BLANK_CONTROL + crtc_offsets[i]);
            tmp &= ~EG_CRTC_BLANK_DATA_EN;
            WREG32(EG_CRTC_UPDATE_LOCK + crtc_offsets[i], 1);
            WREG32(EG_CRTC_BLANK_CONTROL + crtc_offsets[i], tmp);
            WREG32(EG_CRTC_UPDATE_LOCK + crtc_offsets[i], 0);
            /* wait for the next frame */
            frame_count = RREG32(CRTC_STATUS_FRAME_COUNT + crtc_offsets[i]);
            for (j = 0; j < (int)rdev->usec_timeout; j++) {
                if (RREG32(CRTC_STATUS_FRAME_COUNT + crtc_offsets[i]) != frame_count)
                    break;
                udelay(1);
            }
        }
    }
    /* Unlock vga access */
    WREG32(VGA_HDP_CONTROL, save->vga_hdp_control);
    udelay(1000);
    WREG32(EG_VGA_RENDER_CONTROL, save->vga_render_control);
}

/* Linux si_gpu_soft_reset(), from "Disable CP parsing/prefetching" on
 * (the PG/CG/RLC part before it: radeon_dpm_si_reset_prep) */
static void rst_soft_reset(struct radeon_device *rdev, u32 reset_mask)
{
    struct mc_save save;
    u32 grbm_soft_reset = 0, srbm_soft_reset = 0, tmp;

    /* Disable CP parsing/prefetching */
    WREG32(CP_ME_CNTL, CP_ME_HALT | CP_PFP_HALT | CP_CE_HALT);

    if (reset_mask & RESET_DMA) {
        tmp = RREG32(DMA_RB_CNTL + DMA0_REGISTER_OFFSET);
        tmp &= ~DMA_RB_ENABLE;
        WREG32(DMA_RB_CNTL + DMA0_REGISTER_OFFSET, tmp);
    }
    if (reset_mask & RESET_DMA1) {
        tmp = RREG32(DMA_RB_CNTL + DMA1_REGISTER_OFFSET);
        tmp &= ~DMA_RB_ENABLE;
        WREG32(DMA_RB_CNTL + DMA1_REGISTER_OFFSET, tmp);
    }

    udelay(50);

    rst_mc_stop(rdev, &save);
    if (rst_mc_wait_for_idle(rdev))
        DRAD("gfx reset: wait for MC idle timed out");

    if (reset_mask & (RESET_GFX | RESET_COMPUTE | RESET_CP))
        grbm_soft_reset = SOFT_RESET_CB | SOFT_RESET_DB | SOFT_RESET_GDS | SOFT_RESET_PA |
                          SOFT_RESET_SC | SOFT_RESET_BCI | SOFT_RESET_SPI | SOFT_RESET_SX |
                          SOFT_RESET_TC | SOFT_RESET_TA | SOFT_RESET_VGT | SOFT_RESET_IA;
    if (reset_mask & RESET_CP) {
        grbm_soft_reset |= SOFT_RESET_CP | SOFT_RESET_VGT;
        srbm_soft_reset |= SOFT_RESET_GRBM;
    }
    if (reset_mask & RESET_DMA)
        srbm_soft_reset |= SOFT_RESET_DMA;
    if (reset_mask & RESET_DMA1)
        srbm_soft_reset |= SOFT_RESET_DMA1;
    if (reset_mask & RESET_DISPLAY)
        srbm_soft_reset |= SOFT_RESET_DC;
    if (reset_mask & RESET_RLC)
        grbm_soft_reset |= SOFT_RESET_RLC;
    if (reset_mask & RESET_SEM)
        srbm_soft_reset |= SOFT_RESET_SEM;
    if (reset_mask & RESET_IH)
        srbm_soft_reset |= SOFT_RESET_IH;
    if (reset_mask & RESET_GRBM)
        srbm_soft_reset |= SOFT_RESET_GRBM;
    if (reset_mask & RESET_VMC)
        srbm_soft_reset |= SOFT_RESET_VMC;
    if (reset_mask & RESET_MC)
        srbm_soft_reset |= SOFT_RESET_MC;

    if (grbm_soft_reset) {
        tmp = RREG32(GRBM_SOFT_RESET);
        tmp |= grbm_soft_reset;
        DRAD("gfx reset: GRBM_SOFT_RESET=0x%08lx", (unsigned long)tmp);
        WREG32(GRBM_SOFT_RESET, tmp);
        tmp = RREG32(GRBM_SOFT_RESET);
        udelay(50);
        tmp &= ~grbm_soft_reset;
        WREG32(GRBM_SOFT_RESET, tmp);
        tmp = RREG32(GRBM_SOFT_RESET);
    }
    if (srbm_soft_reset) {
        tmp = RREG32(SRBM_SOFT_RESET);
        tmp |= srbm_soft_reset;
        DRAD("gfx reset: SRBM_SOFT_RESET=0x%08lx", (unsigned long)tmp);
        WREG32(SRBM_SOFT_RESET, tmp);
        tmp = RREG32(SRBM_SOFT_RESET);
        udelay(50);
        tmp &= ~srbm_soft_reset;
        WREG32(SRBM_SOFT_RESET, tmp);
        tmp = RREG32(SRBM_SOFT_RESET);
    }

    /* Wait a little for things to settle down */
    udelay(50);

    rst_mc_resume(rdev, &save);
    udelay(50);

    rst_print_status(rdev);
}

static void rst_bios_hung(struct radeon_device *rdev, bool hung)
{
    u32 tmp = RREG32(R600_BIOS_3_SCRATCH_REG);
    if (hung)
        tmp |= S3_ASIC_GUI_ENGINE_HUNG;
    else
        tmp &= ~S3_ASIC_GUI_ENGINE_HUNG;
    WREG32(R600_BIOS_3_SCRATCH_REG, tmp);
}

BOOL radeon_si_gfx_hung(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;
    return rdev->rs == rs && R.hung;
}

uint32 radeon_si_gfx_reset_check(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs != rs)
        return 0;
    return rst_check(rdev);
}

/* Linux si_asic_reset(rdev, false), without the PG/CG/RLC part (done by
 * the caller before, radeon_dpm_si_reset_prep).  Returns the mask that is
 * still busy afterwards. */
uint32 radeon_si_gfx_soft_reset(struct RadeonState *rs, uint32 reset_mask)
{
    struct radeon_device *rdev = &g_si;

    if (rdev->rs != rs)
        return 0;
    R.ready = FALSE;
    R.draw = false;
    if (reset_mask) {
        DRAD("gfx reset: GPU softreset: 0x%08lx", (unsigned long)reset_mask);
        rst_print_status(rdev);
        DRAD("gfx reset:   VM_CONTEXT1_PROTECTION_FAULT_ADDR 0x%08lx, STATUS 0x%08lx",
             (unsigned long)RREG32(VM_CONTEXT1_PROTECTION_FAULT_ADDR),
             (unsigned long)RREG32(VM_CONTEXT1_PROTECTION_FAULT_STATUS));
        rst_bios_hung(rdev, true);
        rst_soft_reset(rdev, reset_mask);
    }
    reset_mask = rst_check(rdev);
    if (!reset_mask)
        rst_bios_hung(rdev, false);
    return reset_mask;
}

/* After the soft reset: what si_startup does for the graphics ring --
 * si_gpu_init, the RLC (g_pre_cp), the CP microcode, si_cp_resume and the
 * ring test.  The ring state (g_si) is kept, so the 2D state can follow. */
BOOL radeon_si_gfx_restart(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;

    if (rdev->rs != rs || !g_fw[0].data)
        return FALSE;
    R.ready = FALSE;
    for (uint32 i = 0; i < R.dw; i++)
        R.cpu[i] = CP_PACKET2;
    si_gpu_init(rdev);
    if (g_pre_cp)
        g_pre_cp(g_pre_cp_ctx, rdev->config.si.max_shader_engines,
                 rdev->config.si.max_sh_per_se, rdev->config.si.max_cu_per_sh);
    if (!si_cp_load_microcode(rdev, g_fw))
        return FALSE;
    if (!si_cp_resume(rdev, g_rptr_wb_gpu)) {
        si_cp_enable(rdev, false);
        return FALSE;
    }
    R.ready = TRUE;
    return TRUE;
}

/* 2D drawing again after radeon_si_gfx_restart: the shaders are still in
 * VRAM; the GPU state is set again (emit_2d_state).  Fence numbers go on
 * from where they were: one new fence, written by the engine, completes
 * every older number (Linux radeon_fence_driver_force_completion after a
 * reset), so nobody keeps waiting for work the reset threw away. */
BOOL radeon_si_gfx_2d_restart(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;

    if (rdev->rs != rs || !R.ready || !R.sh_gpu || !R.fence_cpu)
        return FALSE;
    R.rptr_seen = RREG32(CP_RB0_RPTR);
    R.pending = R.unfenced = 0;
    R.need_barrier = true;
    R.last_reader = R.dirty_writes = false;
    R.n_wr = R.n_rd = R.n_cw = 0;
    R.cs_since_barrier = R.cs_since_fence = false;
    R.cb_ok = false;
    R.ps_code = 0;
    R.comp_keep_a = false;
    if (RREG32(0x90E0) != 0xFFFFFFFF)
        WREG32(0x90E0, 0xFFFFFFFF);         /* SPI_STATIC_THREAD_MGMT_1, as in 2d_init */
    emit_2d_state(rdev);
    R.hung = false;
    R.draw = true;
    emit_fence();
    ring_commit(rdev);
    if (!wait_seq(rdev, R.seq, "fence after the GPU reset"))
        return FALSE;
    R.done_seq = R.seq;
    return TRUE;
}

/* ---------------------------------------------------------------------
 * 2D drawing with the 3D engine
 *
 * One RECTLIST per rectangle, the way Mesa's radeonsi draws blits on
 * GFX6: the vertex shader builds the three corners from the vertex index
 * and four user SGPRs (pixel coordinates; viewport transform off,
 * VTX_XY_FMT = screen space), the pixel shader writes one 32-bit value
 * per pixel.  The colour buffer is linear-aligned (tile mode index 8 of
 * si_tiling_mode_table_init), single channel COLOR_8/16/32, UINT: pixels
 * go through as raw bits, in the byte order they have in memory.  The
 * colour block's ROP3 does the raster operation (CB_COLOR_CONTROL).
 *
 * Fill: the pixel shader exports a constant (user SGPR).
 * Copy: the pixel shader loads the source pixel with an untyped buffer
 * load (V# in user SGPRs) at (x + dx, y + dy) * bpp from the source base;
 * the source is never read through a colour/texture format, so no byte
 * order applies there either.
 *
 * Every operation ends with EVENT_WRITE_EOP (CACHE_FLUSH_AND_INV_TS:
 * colour caches flushed, then a sequence number written to VRAM) and
 * waits for it; then the HDP read cache is invalidated (as after DMA), so
 * the CPU may touch the pixels at once.  Before every draw the shader
 * and texture caches are invalidated (SURFACE_SYNC), since the CPU may
 * have written the source.
 *
 * Shaders: GCN1 machine code, assembled with LLVM (llvm-mc -arch=amdgcn
 * -mcpu=pitcairn); the source of each is in the comment above it.
 * --------------------------------------------------------------------- */

/* register offsets (Linux amdgpu gfx_6_0_d.h, dword addresses) */
#define CTX(dw)   ((dw) - 0xA000)           /* SET_CONTEXT_REG offset */
#define SHR(dw)   ((dw) - 0x2C00)           /* SET_SH_REG offset      */
#define mmPA_SC_SCREEN_SCISSOR_TL    0xA00C
#define mmDB_Z_INFO                  0xA010
#define mmDB_STENCIL_INFO            0xA011
#define mmDB_RENDER_CONTROL          0xA000
#define mmDB_RENDER_OVERRIDE         0xA003
#define mmPA_SC_WINDOW_OFFSET        0xA080   /* + WINDOW_SCISSOR_TL/BR, CLIPRECT_RULE */
#define mmPA_SC_EDGERULE             0xA08C
#define mmCB_TARGET_MASK             0xA08E   /* + CB_SHADER_MASK */
#define mmPA_SC_GENERIC_SCISSOR_TL   0xA090   /* + BR */
#define mmPA_SC_VPORT_SCISSOR_0_TL   0xA094   /* + BR */
#define mmPA_SC_VPORT_ZMIN_0         0xA0B4   /* + ZMAX */
#define mmPA_SC_RASTER_CONFIG        0xA0D4
#define mmVGT_INDX_OFFSET            0xA102
#define mmSPI_VS_OUT_CONFIG          0xA1B1
#define mmSPI_PS_INPUT_ENA           0xA1B3   /* + SPI_PS_INPUT_ADDR */
#define mmSPI_PS_IN_CONTROL          0xA1B6
#define mmSPI_BARYC_CNTL             0xA1B8
#define mmSPI_SHADER_POS_FORMAT      0xA1C3   /* + Z_FORMAT, COL_FORMAT */
#define mmCB_BLEND0_CONTROL          0xA1E0
#define mmSPI_SHADER_COL_FORMAT      0xA1C5
#define mmDB_DEPTH_CONTROL           0xA200
#define mmCB_COLOR_CONTROL           0xA202
#define mmDB_SHADER_CONTROL          0xA203
#define mmPA_CL_CLIP_CNTL            0xA204   /* + SU_SC_MODE_CNTL, CL_VTE_CNTL, CL_VS_OUT_CNTL */
#define mmPA_SU_PRIM_FILTER_CNTL     0xA20B
#define mmVGT_GS_MODE                0xA290
#define mmPA_SC_MODE_CNTL_0          0xA292   /* + MODE_CNTL_1 */
#define mmVGT_SHADER_STAGES_EN       0xA2D5
#define mmPA_SC_AA_CONFIG            0xA2F8
#define mmPA_SU_VTX_CNTL             0xA2F9
#define mmPA_CL_GB_VERT_CLIP_ADJ     0xA2FA   /* + VERT_DISC, HORZ_CLIP, HORZ_DISC */
#define mmPA_SC_AA_MASK_X0Y0_X1Y0    0xA30E   /* + X0Y1_X1Y1 */
#define mmCB_COLOR0_BASE             0xA318   /* + PITCH, SLICE, VIEW, INFO, ATTRIB */
#define mmCB_COLOR0_CMASK            0xA31F   /* + CMASK_SLICE, FMASK, FMASK_SLICE */
#define mmSPI_SHADER_PGM_LO_PS       0x2C08   /* + HI, RSRC1, RSRC2, USER_DATA_PS_0.. */
#define mmSPI_SHADER_PGM_LO_VS       0x2C48   /* + HI, RSRC1, RSRC2, USER_DATA_VS_0.. */
/* compute (AROS/amdgpu gfx_6_0_d.h) */
#define mmCOMPUTE_START_X            0x2E04   /* START_X/Y/Z, NUM_THREAD_X/Y/Z */
#define mmCOMPUTE_PGM_LO             0x2E0C   /* + HI */
#define mmCOMPUTE_PGM_RSRC1          0x2E12   /* + RSRC2 */
#define mmCOMPUTE_RESOURCE_LIMITS    0x2E15   /* STATIC_THREAD_MGMT_SE0/1, TMPRING_SIZE */
#define mmCOMPUTE_USER_DATA_0        0x2E40
#define VGT_PRIMITIVE_TYPE_REG       0x8958   /* config register (byte address) */
#define DI_PT_RECTLIST               0x11
#define DI_SRC_SEL_AUTO_INDEX        2
#define HDP_DEBUG0_REG               0x2F30
#define F32_ONE                      0x3F800000u

/* Shaders, each at a 256-byte boundary in the shader block */
#define SH_VS       0x000
#define SH_PS_FILL  0x100
#define SH_PS_COPY1 0x200
#define SH_PS_COPY2 0x300
#define SH_PS_COPY4 0x400
#define SH_PS_MONOK 0x500
#define SH_PS_MONOS 0x600
#define SH_PS_COMP  0x700
#define SH_PS_COMPB 0xA00
#define SH_CS_FILL  0xE00
#define SH_CS_COPY  0xF00
#define SH_PS_COMPM 0x1000
#define SH_PS_COMPT 0x1400              /* 0.58, 0x5D4 bytes */
#define SH_BYTES    0x2000              /* 0.58 (was 0x1400); the area has 16 KB */

/* VS, user SGPRs s0..s3 = x0, y0, x1, y1 (float), v0 = vertex index:
 *   v_mov_b32 v1, s2 ; v_mov_b32 v2, s0 ; v_cmp_eq_u32 vcc, 1, v0
 *   v_cndmask_b32 v1, v2, v1, vcc            ; x = vid == 1 ? x1 : x0
 *   v_mov_b32 v3, s3 ; v_mov_b32 v4, s1 ; v_cmp_eq_u32 vcc, 2, v0
 *   v_cndmask_b32 v3, v4, v3, vcc            ; y = vid == 2 ? y1 : y0
 *   v_mov_b32 v4, 0 ; v_mov_b32 v5, 1.0
 *   exp param0 v4, v4, v4, v4                ; one (unused) parameter
 *   exp pos0 v1, v3, v4, v5 done
 *   s_endpgm */
static const uint8 sh_vs[] = {
    0x02,0x02,0x02,0x7e, 0x00,0x02,0x04,0x7e, 0x81,0x00,0x84,0x7d, 0x02,0x03,0x02,0x00,
    0x03,0x02,0x06,0x7e, 0x01,0x02,0x08,0x7e, 0x82,0x00,0x84,0x7d, 0x04,0x07,0x06,0x00,
    0x80,0x02,0x08,0x7e, 0xf2,0x02,0x0a,0x7e,
    0x0f,0x02,0x00,0xf8,0x04,0x04,0x04,0x04, 0xcf,0x08,0x00,0xf8,0x01,0x03,0x04,0x05,
    0x00,0x00,0x81,0xbf,
};
/* PS fill, user SGPR s0 = pixel value:
 *   v_mov_b32 v0, s0 ; exp mrt0 v0, off, off, off done vm ; s_endpgm */
static const uint8 sh_ps_fill[] = {
    0x00,0x02,0x00,0x7e, 0x01,0x18,0x00,0xf8,0x00,0x00,0x00,0x00, 0x00,0x00,0x81,0xbf,
};
/* PS copy, user SGPRs s[0:3] = V# of the source, s4 = sx - dx,
 * s5 = sy - dy, s6 = source pitch in bytes; v2/v3 = pixel position:
 *   v_cvt_u32_f32 v2, v2 ; v_cvt_u32_f32 v3, v3
 *   v_add_i32 v2, vcc, s4, v2 ; v_add_i32 v3, vcc, s5, v3
 *   v_mul_u32_u24 v3, s6, v3 ; v_lshlrev_b32 v2, <0|1|2>, v2
 *   v_add_i32 v2, vcc, v2, v3
 *   buffer_load_<ubyte|ushort|dword> v0, v2, s[0:3], 0 offen
 *   s_waitcnt vmcnt(0) ; exp mrt0 v0, off, off, off done vm ; s_endpgm */
#define PS_COPY(shift, op) { \
    0x02,0x0f,0x04,0x7e, 0x03,0x0f,0x06,0x7e, 0x04,0x04,0x04,0x4a, 0x05,0x06,0x06,0x4a, \
    0x06,0x06,0x06,0x16, (uint8)(0x80 + (shift)),0x04,0x04,0x34, 0x02,0x07,0x04,0x4a, \
    0x00,0x10,(op),0xe0,0x02,0x00,0x00,0x80, 0x70,0x0f,0x8c,0xbf, \
    0x01,0x18,0x00,0xf8,0x00,0x00,0x00,0x00, 0x00,0x00,0x81,0xbf }
static const uint8 sh_ps_copy1[] = PS_COPY(0, 0x20);   /* buffer_load_ubyte  */
static const uint8 sh_ps_copy2[] = PS_COPY(1, 0x28);   /* buffer_load_ushort */
static const uint8 sh_ps_copy4[] = PS_COPY(2, 0x30);   /* buffer_load_dword  */

/* PS mono expand (BlitTemplate, BlitPattern): one bit per pixel from a
 * byte array, MSB first.  User SGPRs: s[0:3] V# of the bits, s4/s5 added
 * to the pixel position, s6/s7 masks (pattern wrap), s8 bytes per row,
 * s9 1 = invert the bits, s10 foreground, s11 background.
 *   v_cvt_u32_f32 v2, v2 ; v_cvt_u32_f32 v3, v3
 *   v_add_i32 v2, vcc, s4, v2 ; v_add_i32 v3, vcc, s5, v3
 *   v_and_b32 v2, s6, v2 ; v_and_b32 v3, s7, v3      ; tx, ty
 *   v_mul_u32_u24 v3, s8, v3 ; v_lshrrev_b32 v4, 3, v2
 *   v_add_i32 v3, vcc, v3, v4                        ; ty * stride + tx / 8
 *   buffer_load_ubyte v5, v3, s[0:3], 0 offen
 *   v_and_b32 v2, 7, v2 ; v_sub_i32 v2, vcc, 7, v2   ; 7 - tx % 8
 *   s_waitcnt vmcnt(0)
 *   v_lshrrev_b32 v5, v2, v5 ; v_and_b32 v5, 1, v5 ; v_xor_b32 v5, s9, v5
 * then, "kill" (JAM1, COMPLEMENT): pixels with bit 0 are not written
 *   v_cmpx_ne_u32 vcc, 0, v5 ; v_mov_b32 v0, s10
 * or "select" (JAM2): foreground or background
 *   v_mov_b32 v0, s11 ; v_mov_b32 v1, s10 ; v_cmp_ne_u32 vcc, 0, v5
 *   v_cndmask_b32 v0, v0, v1, vcc
 * and   exp mrt0 v0, off, off, off done vm ; s_endpgm */
static const uint8 sh_ps_monok[] = {
    0x02, 0x0f, 0x04, 0x7e, 0x03, 0x0f, 0x06, 0x7e, 0x04, 0x04, 0x04, 0x4a, 0x05, 0x06, 0x06, 0x4a,
    0x06, 0x04, 0x04, 0x36, 0x07, 0x06, 0x06, 0x36, 0x08, 0x06, 0x06, 0x16, 0x83, 0x04, 0x08, 0x2c,
    0x03, 0x09, 0x06, 0x4a, 0x00, 0x10, 0x20, 0xe0, 0x03, 0x05, 0x00, 0x80, 0x87, 0x04, 0x04, 0x36,
    0x87, 0x04, 0x04, 0x4c, 0x70, 0x0f, 0x8c, 0xbf, 0x02, 0x0b, 0x0a, 0x2c, 0x81, 0x0a, 0x0a, 0x36,
    0x09, 0x0a, 0x0a, 0x3a, 0x80, 0x0a, 0xaa, 0x7d, 0x0a, 0x02, 0x00, 0x7e, 0x01, 0x18, 0x00, 0xf8,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0xbf
};
static const uint8 sh_ps_monos[] = {
    0x02, 0x0f, 0x04, 0x7e, 0x03, 0x0f, 0x06, 0x7e, 0x04, 0x04, 0x04, 0x4a, 0x05, 0x06, 0x06, 0x4a,
    0x06, 0x04, 0x04, 0x36, 0x07, 0x06, 0x06, 0x36, 0x08, 0x06, 0x06, 0x16, 0x83, 0x04, 0x08, 0x2c,
    0x03, 0x09, 0x06, 0x4a, 0x00, 0x10, 0x20, 0xe0, 0x03, 0x05, 0x00, 0x80, 0x87, 0x04, 0x04, 0x36,
    0x87, 0x04, 0x04, 0x4c, 0x70, 0x0f, 0x8c, 0xbf, 0x02, 0x0b, 0x0a, 0x2c, 0x81, 0x0a, 0x0a, 0x36,
    0x09, 0x0a, 0x0a, 0x3a, 0x0b, 0x02, 0x00, 0x7e, 0x0a, 0x02, 0x02, 0x7e, 0x80, 0x0a, 0x8a, 0x7d,
    0x00, 0x03, 0x00, 0x00, 0x01, 0x18, 0x00, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0xbf
};


/* PS composite (Porter-Duff, graphics.library CompositeTags).  Source
 * texels are fetched with a typed buffer load (8_8_8_8 UNORM, the V#
 * swizzle puts the bytes of the source format into R,G,B,A), the
 * destination texel with a second typed load, and the whole operator is
 * computed in the shader on premultiplied colour, the way graphics.library
 * and RadeonHD.chip do it (0.43 `radeon_probe --gfx` stage 4: the software
 * result of `Dest` is D * Da, of `Src` S * Sa):
 *   S = (Sr Sa, Sg Sa, Sb Sa, Sa),  D = (Dr Da, Dg Da, Db Da, Da),
 *   out = comb(S * Fs, D * Fd),  Fs = k0 + kA * Sa + kD * Da (Fd alike),
 *   comb = add (clamped), min or max.
 * A destination without alpha reads A as 1 (V# DST_SEL_W = 1), so D stays
 * as it is there.  The colour block only writes (blend ONE, ZERO).
 * User SGPRs (16):
 *   s[0:3] V# of the source, s4 source pitch in bytes,
 *   s5/s6 source step per destination pixel (1/scale), s7/s8 offsets so that
 *   source = pixel position * step + offset (float, pixel centres),
 *   s9 = first | last source column << 16, s10 = first | last row << 16,
 *   s11/s12 alpha = a * s11 + s12,
 *   s13 destination base (low 32 bits),
 *   s14 = [7:0] base bits 39:32, [19:8] V# DST_SEL fields of the
 *         destination, [31:20] six 2 bit codes k0,kA,kD of Fs and Fd
 *         (0 = 0, 1 = +1, 2 = -1),
 *   s15 = [15:0] destination pitch in pixels, [17:16] comb (0 add, 2 min,
 *         3 max).
 *   v2/v3 = pixel position (x + 0.5, y + 0.5)
 * The scalar prologue unpacks these into s16..s32.  Sources:
 * tools/shaders/composite_n.s, composite_b.s (+ prologue.inc,
 * dest_and_blend.inc), assembled with llvm-mc -arch=amdgcn -mcpu=tahiti.
 * nearest: 1 load of each; bilinear: 4 loads, premultiplied lerp. */
static const uint8 sh_ps_comp[] = {
    0x0d, 0x03, 0x90, 0xbe, 0x0e, 0xff, 0x11, 0x87, 0xff, 0x00, 0x00, 0x00, 0xc1, 0x03, 0x92, 0xbe,
    0x0e, 0xff, 0x93, 0x93, 0x08, 0x00, 0x0c, 0x00, 0x13, 0xff, 0x13, 0x88, 0x00, 0x00, 0x05, 0x00,
    0x09, 0xff, 0x14, 0x87, 0xff, 0xff, 0x00, 0x00, 0x09, 0x90, 0x15, 0x90, 0x0a, 0xff, 0x16, 0x87,
    0xff, 0xff, 0x00, 0x00, 0x0a, 0x90, 0x17, 0x90, 0x0f, 0xff, 0x18, 0x87, 0xff, 0xff, 0x00, 0x00,
    0x0f, 0xff, 0x99, 0x93, 0x10, 0x00, 0x02, 0x00, 0x0e, 0xff, 0x9a, 0x93, 0x14, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1b, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1b, 0x1b, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x16, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1c, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1c, 0x1c, 0x85, 0x0e, 0xff, 0x9a, 0x93, 0x18, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1d, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1d, 0x1d, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x1a, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1e, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1e, 0x1e, 0x85, 0x0e, 0xff, 0x9a, 0x93, 0x1c, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1f, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1f, 0x1f, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x1e, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x20, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x20, 0x20, 0x85, 0x07, 0x02, 0x08, 0x7e, 0x05, 0x04, 0x08, 0x3e,
    0x08, 0x02, 0x0a, 0x7e, 0x06, 0x06, 0x0a, 0x3e, 0x04, 0x49, 0x08, 0x7e, 0x05, 0x49, 0x0a, 0x7e,
    0x04, 0x11, 0x08, 0x7e, 0x05, 0x11, 0x0a, 0x7e, 0x14, 0x08, 0x08, 0x24, 0x15, 0x08, 0x08, 0x22,
    0x16, 0x0a, 0x0a, 0x24, 0x17, 0x0a, 0x0a, 0x22, 0x82, 0x08, 0x08, 0x34, 0x06, 0x00, 0x86, 0xd2,
    0x05, 0x09, 0x10, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x06, 0x08, 0x00, 0x80, 0x70, 0x0f, 0x8c, 0xbf,
    0x0c, 0x02, 0x0e, 0x7e, 0x0b, 0x16, 0x0e, 0x3e, 0x07, 0x03, 0x16, 0x7e, 0x08, 0x17, 0x10, 0x10,
    0x09, 0x17, 0x12, 0x10, 0x0a, 0x17, 0x14, 0x10, 0x02, 0x0f, 0x18, 0x7e, 0x03, 0x0f, 0x1a, 0x7e,
    0x0c, 0x00, 0x86, 0xd2, 0x0d, 0x31, 0x30, 0x04, 0x82, 0x18, 0x18, 0x34, 0x00, 0x10, 0x0c, 0xe0,
    0x0c, 0x0c, 0x04, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x0c, 0x1f, 0x18, 0x10, 0x0d, 0x1f, 0x1a, 0x10,
    0x0e, 0x1f, 0x1c, 0x10, 0x1b, 0x02, 0x20, 0x7e, 0x1c, 0x16, 0x20, 0x3e, 0x1d, 0x1e, 0x20, 0x3e,
    0x1e, 0x02, 0x22, 0x7e, 0x1f, 0x16, 0x22, 0x3e, 0x20, 0x1e, 0x22, 0x3e, 0x08, 0x21, 0x10, 0x10,
    0x09, 0x21, 0x12, 0x10, 0x0a, 0x21, 0x14, 0x10, 0x0b, 0x21, 0x16, 0x10, 0x0c, 0x23, 0x18, 0x10,
    0x0d, 0x23, 0x1a, 0x10, 0x0e, 0x23, 0x1c, 0x10, 0x0f, 0x23, 0x1e, 0x10, 0x19, 0x82, 0x06, 0xbf,
    0x0b, 0x00, 0x85, 0xbf, 0x19, 0x83, 0x06, 0xbf, 0x0e, 0x00, 0x85, 0xbf, 0x08, 0x08, 0x06, 0xd2,
    0x08, 0x19, 0x02, 0x00, 0x09, 0x08, 0x06, 0xd2, 0x09, 0x1b, 0x02, 0x00, 0x0a, 0x08, 0x06, 0xd2,
    0x0a, 0x1d, 0x02, 0x00, 0x0b, 0x08, 0x06, 0xd2, 0x0b, 0x1f, 0x02, 0x00, 0x09, 0x00, 0x82, 0xbf,
    0x08, 0x19, 0x10, 0x1e, 0x09, 0x1b, 0x12, 0x1e, 0x0a, 0x1d, 0x14, 0x1e, 0x0b, 0x1f, 0x16, 0x1e,
    0x04, 0x00, 0x82, 0xbf, 0x08, 0x19, 0x10, 0x20, 0x09, 0x1b, 0x12, 0x20, 0x0a, 0x1d, 0x14, 0x20,
    0x0b, 0x1f, 0x16, 0x20, 0x0f, 0x18, 0x00, 0xf8, 0x08, 0x09, 0x0a, 0x0b, 0x00, 0x00, 0x81, 0xbf
};
static const uint8 sh_ps_compb[] = {
    0x0d, 0x03, 0x90, 0xbe, 0x0e, 0xff, 0x11, 0x87, 0xff, 0x00, 0x00, 0x00, 0xc1, 0x03, 0x92, 0xbe,
    0x0e, 0xff, 0x93, 0x93, 0x08, 0x00, 0x0c, 0x00, 0x13, 0xff, 0x13, 0x88, 0x00, 0x00, 0x05, 0x00,
    0x09, 0xff, 0x14, 0x87, 0xff, 0xff, 0x00, 0x00, 0x09, 0x90, 0x15, 0x90, 0x0a, 0xff, 0x16, 0x87,
    0xff, 0xff, 0x00, 0x00, 0x0a, 0x90, 0x17, 0x90, 0x0f, 0xff, 0x18, 0x87, 0xff, 0xff, 0x00, 0x00,
    0x0f, 0xff, 0x99, 0x93, 0x10, 0x00, 0x02, 0x00, 0x0e, 0xff, 0x9a, 0x93, 0x14, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1b, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1b, 0x1b, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x16, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1c, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1c, 0x1c, 0x85, 0x0e, 0xff, 0x9a, 0x93, 0x18, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1d, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1d, 0x1d, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x1a, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1e, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1e, 0x1e, 0x85, 0x0e, 0xff, 0x9a, 0x93, 0x1c, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1f, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1f, 0x1f, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x1e, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x20, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x20, 0x20, 0x85, 0x07, 0x02, 0x08, 0x7e, 0x05, 0x04, 0x08, 0x3e,
    0x08, 0x02, 0x0a, 0x7e, 0x06, 0x06, 0x0a, 0x3e, 0xf0, 0x08, 0x08, 0x0a, 0xf0, 0x0a, 0x0a, 0x0a,
    0x04, 0x49, 0x0c, 0x7e, 0x05, 0x49, 0x0e, 0x7e, 0x04, 0x0d, 0x08, 0x08, 0x05, 0x0f, 0x0a, 0x08,
    0x06, 0x11, 0x0c, 0x7e, 0x07, 0x11, 0x0e, 0x7e, 0x81, 0x0c, 0x24, 0x4a, 0x81, 0x0e, 0x26, 0x4a,
    0x14, 0x0c, 0x0c, 0x24, 0x15, 0x0c, 0x0c, 0x22, 0x14, 0x24, 0x24, 0x24, 0x15, 0x24, 0x24, 0x22,
    0x16, 0x0e, 0x0e, 0x24, 0x17, 0x0e, 0x0e, 0x22, 0x16, 0x26, 0x26, 0x24, 0x17, 0x26, 0x26, 0x22,
    0x82, 0x0c, 0x0c, 0x34, 0x82, 0x24, 0x24, 0x34, 0x14, 0x00, 0x86, 0xd2, 0x07, 0x09, 0x18, 0x04,
    0x15, 0x00, 0x86, 0xd2, 0x07, 0x09, 0x48, 0x04, 0x16, 0x00, 0x86, 0xd2, 0x13, 0x09, 0x18, 0x04,
    0x17, 0x00, 0x86, 0xd2, 0x13, 0x09, 0x48, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x14, 0x18, 0x00, 0x80,
    0x00, 0x10, 0x0c, 0xe0, 0x15, 0x1c, 0x00, 0x80, 0x00, 0x10, 0x0c, 0xe0, 0x16, 0x20, 0x00, 0x80,
    0x00, 0x10, 0x0c, 0xe0, 0x17, 0x24, 0x00, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x18, 0x37, 0x30, 0x10,
    0x19, 0x37, 0x32, 0x10, 0x1a, 0x37, 0x34, 0x10, 0x1c, 0x3f, 0x38, 0x10, 0x1d, 0x3f, 0x3a, 0x10,
    0x1e, 0x3f, 0x3c, 0x10, 0x20, 0x47, 0x40, 0x10, 0x21, 0x47, 0x42, 0x10, 0x22, 0x47, 0x44, 0x10,
    0x24, 0x4f, 0x48, 0x10, 0x25, 0x4f, 0x4a, 0x10, 0x26, 0x4f, 0x4c, 0x10, 0x1c, 0x31, 0x38, 0x08,
    0x1d, 0x33, 0x3a, 0x08, 0x1e, 0x35, 0x3c, 0x08, 0x1f, 0x37, 0x3e, 0x08, 0x1c, 0x09, 0x30, 0x3e,
    0x1d, 0x09, 0x32, 0x3e, 0x1e, 0x09, 0x34, 0x3e, 0x1f, 0x09, 0x36, 0x3e, 0x24, 0x41, 0x48, 0x08,
    0x25, 0x43, 0x4a, 0x08, 0x26, 0x45, 0x4c, 0x08, 0x27, 0x47, 0x4e, 0x08, 0x24, 0x09, 0x40, 0x3e,
    0x25, 0x09, 0x42, 0x3e, 0x26, 0x09, 0x44, 0x3e, 0x27, 0x09, 0x46, 0x3e, 0x20, 0x31, 0x40, 0x08,
    0x21, 0x33, 0x42, 0x08, 0x22, 0x35, 0x44, 0x08, 0x23, 0x37, 0x46, 0x08, 0x20, 0x0b, 0x30, 0x3e,
    0x21, 0x0b, 0x32, 0x3e, 0x22, 0x0b, 0x34, 0x3e, 0x23, 0x0b, 0x36, 0x3e, 0x0b, 0x30, 0x10, 0x10,
    0x0b, 0x32, 0x12, 0x10, 0x0b, 0x34, 0x14, 0x10, 0x0b, 0x36, 0x16, 0x10, 0x02, 0x0f, 0x18, 0x7e,
    0x03, 0x0f, 0x1a, 0x7e, 0x0c, 0x00, 0x86, 0xd2, 0x0d, 0x31, 0x30, 0x04, 0x82, 0x18, 0x18, 0x34,
    0x00, 0x10, 0x0c, 0xe0, 0x0c, 0x0c, 0x04, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x0c, 0x1f, 0x18, 0x10,
    0x0d, 0x1f, 0x1a, 0x10, 0x0e, 0x1f, 0x1c, 0x10, 0x1b, 0x02, 0x20, 0x7e, 0x1c, 0x16, 0x20, 0x3e,
    0x1d, 0x1e, 0x20, 0x3e, 0x1e, 0x02, 0x22, 0x7e, 0x1f, 0x16, 0x22, 0x3e, 0x20, 0x1e, 0x22, 0x3e,
    0x08, 0x21, 0x10, 0x10, 0x09, 0x21, 0x12, 0x10, 0x0a, 0x21, 0x14, 0x10, 0x0b, 0x21, 0x16, 0x10,
    0x0c, 0x23, 0x18, 0x10, 0x0d, 0x23, 0x1a, 0x10, 0x0e, 0x23, 0x1c, 0x10, 0x0f, 0x23, 0x1e, 0x10,
    0x19, 0x82, 0x06, 0xbf, 0x0b, 0x00, 0x85, 0xbf, 0x19, 0x83, 0x06, 0xbf, 0x0e, 0x00, 0x85, 0xbf,
    0x08, 0x08, 0x06, 0xd2, 0x08, 0x19, 0x02, 0x00, 0x09, 0x08, 0x06, 0xd2, 0x09, 0x1b, 0x02, 0x00,
    0x0a, 0x08, 0x06, 0xd2, 0x0a, 0x1d, 0x02, 0x00, 0x0b, 0x08, 0x06, 0xd2, 0x0b, 0x1f, 0x02, 0x00,
    0x09, 0x00, 0x82, 0xbf, 0x08, 0x19, 0x10, 0x1e, 0x09, 0x1b, 0x12, 0x1e, 0x0a, 0x1d, 0x14, 0x1e,
    0x0b, 0x1f, 0x16, 0x1e, 0x04, 0x00, 0x82, 0xbf, 0x08, 0x19, 0x10, 0x20, 0x09, 0x1b, 0x12, 0x20,
    0x0a, 0x1d, 0x14, 0x20, 0x0b, 0x1f, 0x16, 0x20, 0x0f, 0x18, 0x00, 0xf8, 0x08, 0x09, 0x0a, 0x0b,
    0x00, 0x00, 0x81, 0xbf
};
#define RSRC1_PSC  (4 | (5 << 6) | (0xC0 << 12) | (1 << 21))   /* 20 VGPRs, 48 SGPRs */
#define RSRC1_PSCB (9 | (5 << 6) | (0xC0 << 12) | (1 << 21))   /* 40 VGPRs, 48 SGPRs */

/* Compute fill and copy (0.45): one dword per thread, 64 threads per
 * group, group (x, y) = (block of 64 dwords of a row, row).  No colour
 * block, no rasteriser: the stores go through the texture caches.
 * Sources tools/shaders/cs_fill.s, cs_copy.s (llvm-mc -mcpu=tahiti).
 * fill: s[0:3] V# (raw dwords), s4 pitch, s5 byte offset of the first
 *       dword of row 0, s6 dwords per row, s7 the dword; s8/s9 group x/y.
 * copy: s[0:3] V# destination, s[4:7] V# source, s8/s9 pitches, s10/s11
 *       byte offsets of row 0, s12 dwords per row; s13/s14 group x/y. */
static const uint8 sh_cs_fill[] = {
    0x08, 0x86, 0x0a, 0x8f, 0x0a, 0x00, 0x02, 0x4a, 0x06, 0x02, 0x88, 0x7d, 0x6a, 0x24, 0x8c, 0xbe,
    0x07, 0x00, 0x88, 0xbf, 0x09, 0x04, 0x0b, 0x93, 0x0b, 0x05, 0x0b, 0x80, 0x82, 0x02, 0x04, 0x34,
    0x0b, 0x04, 0x04, 0x4a, 0x07, 0x02, 0x06, 0x7e, 0x00, 0x10, 0x70, 0xe0, 0x02, 0x03, 0x00, 0x80,
    0x00, 0x00, 0x81, 0xbf
};
static const uint8 sh_cs_copy[] = {
    0x0d, 0x86, 0x0f, 0x8f, 0x0f, 0x00, 0x02, 0x4a, 0x0c, 0x02, 0x88, 0x7d, 0x6a, 0x24, 0x92, 0xbe,
    0x0c, 0x00, 0x88, 0xbf, 0x82, 0x02, 0x02, 0x34, 0x0e, 0x09, 0x10, 0x93, 0x10, 0x0b, 0x10, 0x80,
    0x10, 0x02, 0x04, 0x4a, 0x0e, 0x08, 0x11, 0x93, 0x11, 0x0a, 0x11, 0x80, 0x11, 0x02, 0x06, 0x4a,
    0x00, 0x10, 0x30, 0xe0, 0x02, 0x04, 0x01, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x00, 0x10, 0x70, 0xe0,
    0x03, 0x04, 0x00, 0x80, 0x00, 0x00, 0x81, 0xbf
};
/* PS composite with source alpha mask / solid colour / colour-1
 * modulation (0.49), nearest; parameters in a block in memory (see
 * tools/shaders/composite_m.s).  24 VGPRs, 80 SGPRs. */
static const uint8 sh_ps_compm[] = {
    0x00, 0x01, 0x14, 0xc1, 0x10, 0x01, 0x1c, 0xc1, 0x20, 0x01, 0xa4, 0xc0, 0x7f, 0x00, 0x8c, 0xbf,
    0x28, 0x04, 0x80, 0xbe, 0x2a, 0x04, 0x82, 0xbe, 0x2c, 0x04, 0x84, 0xbe, 0x2e, 0x04, 0x86, 0xbe,
    0x30, 0x04, 0x88, 0xbe, 0x32, 0x04, 0x8a, 0xbe, 0x34, 0x04, 0x8c, 0xbe, 0x36, 0x04, 0x8e, 0xbe,
    0x0d, 0x03, 0x90, 0xbe, 0x0e, 0xff, 0x11, 0x87, 0xff, 0x00, 0x00, 0x00, 0xc1, 0x03, 0x92, 0xbe,
    0x0e, 0xff, 0x93, 0x93, 0x08, 0x00, 0x0c, 0x00, 0x13, 0xff, 0x13, 0x88, 0x00, 0x00, 0x05, 0x00,
    0x09, 0xff, 0x14, 0x87, 0xff, 0xff, 0x00, 0x00, 0x09, 0x90, 0x15, 0x90, 0x0a, 0xff, 0x16, 0x87,
    0xff, 0xff, 0x00, 0x00, 0x0a, 0x90, 0x17, 0x90, 0x0f, 0xff, 0x18, 0x87, 0xff, 0xff, 0x00, 0x00,
    0x0f, 0xff, 0x99, 0x93, 0x10, 0x00, 0x02, 0x00, 0x0e, 0xff, 0x9a, 0x93, 0x14, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1b, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1b, 0x1b, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x16, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1c, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1c, 0x1c, 0x85, 0x0e, 0xff, 0x9a, 0x93, 0x18, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1d, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1d, 0x1d, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x1a, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1e, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1e, 0x1e, 0x85, 0x0e, 0xff, 0x9a, 0x93, 0x1c, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1f, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1f, 0x1f, 0x85,
    0x0e, 0xff, 0x9a, 0x93, 0x1e, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x20, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x20, 0x20, 0x85, 0x07, 0x02, 0x08, 0x7e, 0x05, 0x04, 0x08, 0x3e,
    0x08, 0x02, 0x0a, 0x7e, 0x06, 0x06, 0x0a, 0x3e, 0x04, 0x49, 0x08, 0x7e, 0x05, 0x49, 0x0a, 0x7e,
    0x04, 0x11, 0x08, 0x7e, 0x05, 0x11, 0x0a, 0x7e, 0x14, 0x08, 0x08, 0x24, 0x15, 0x08, 0x08, 0x22,
    0x16, 0x0a, 0x0a, 0x24, 0x17, 0x0a, 0x0a, 0x22, 0x3e, 0x08, 0x0c, 0x4a, 0x3f, 0x0a, 0x0e, 0x4a,
    0x80, 0x0c, 0x0c, 0x24, 0x40, 0x0c, 0x0c, 0x22, 0x80, 0x0e, 0x0e, 0x24, 0x41, 0x0e, 0x0e, 0x22,
    0x3d, 0x0c, 0x0c, 0x16, 0x06, 0x00, 0x86, 0xd2, 0x07, 0x79, 0x18, 0x04, 0x00, 0x10, 0x0c, 0xe0,
    0x06, 0x14, 0x0e, 0x80, 0x82, 0x08, 0x08, 0x34, 0x06, 0x00, 0x86, 0xd2, 0x05, 0x09, 0x10, 0x04,
    0x00, 0x10, 0x0c, 0xe0, 0x06, 0x08, 0x00, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x46, 0x02, 0x18, 0x7e,
    0x42, 0x10, 0x18, 0x3e, 0x47, 0x02, 0x1a, 0x7e, 0x43, 0x12, 0x1a, 0x3e, 0x48, 0x02, 0x1c, 0x7e,
    0x44, 0x14, 0x1c, 0x3e, 0x49, 0x02, 0x1e, 0x7e, 0x45, 0x16, 0x1e, 0x3e, 0x17, 0x1f, 0x20, 0x08,
    0x4a, 0x20, 0x1e, 0x3e, 0x0c, 0x02, 0x20, 0x7e, 0x0b, 0x1e, 0x20, 0x3e, 0x0c, 0x21, 0x10, 0x10,
    0x0d, 0x21, 0x12, 0x10, 0x0e, 0x21, 0x14, 0x10, 0x10, 0x03, 0x16, 0x7e, 0x02, 0x0f, 0x18, 0x7e,
    0x03, 0x0f, 0x1a, 0x7e, 0x0c, 0x00, 0x86, 0xd2, 0x0d, 0x31, 0x30, 0x04, 0x82, 0x18, 0x18, 0x34,
    0x00, 0x10, 0x0c, 0xe0, 0x0c, 0x0c, 0x04, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x0c, 0x1f, 0x18, 0x10,
    0x0d, 0x1f, 0x1a, 0x10, 0x0e, 0x1f, 0x1c, 0x10, 0x1b, 0x02, 0x20, 0x7e, 0x1c, 0x16, 0x20, 0x3e,
    0x1d, 0x1e, 0x20, 0x3e, 0x1e, 0x02, 0x22, 0x7e, 0x1f, 0x16, 0x22, 0x3e, 0x20, 0x1e, 0x22, 0x3e,
    0x08, 0x21, 0x10, 0x10, 0x09, 0x21, 0x12, 0x10, 0x0a, 0x21, 0x14, 0x10, 0x0b, 0x21, 0x16, 0x10,
    0x0c, 0x23, 0x18, 0x10, 0x0d, 0x23, 0x1a, 0x10, 0x0e, 0x23, 0x1c, 0x10, 0x0f, 0x23, 0x1e, 0x10,
    0x19, 0x82, 0x06, 0xbf, 0x0b, 0x00, 0x85, 0xbf, 0x19, 0x83, 0x06, 0xbf, 0x0e, 0x00, 0x85, 0xbf,
    0x08, 0x08, 0x06, 0xd2, 0x08, 0x19, 0x02, 0x00, 0x09, 0x08, 0x06, 0xd2, 0x09, 0x1b, 0x02, 0x00,
    0x0a, 0x08, 0x06, 0xd2, 0x0a, 0x1d, 0x02, 0x00, 0x0b, 0x08, 0x06, 0xd2, 0x0b, 0x1f, 0x02, 0x00,
    0x09, 0x00, 0x82, 0xbf, 0x08, 0x19, 0x10, 0x1e, 0x09, 0x1b, 0x12, 0x1e, 0x0a, 0x1d, 0x14, 0x1e,
    0x0b, 0x1f, 0x16, 0x1e, 0x04, 0x00, 0x82, 0xbf, 0x08, 0x19, 0x10, 0x20, 0x09, 0x1b, 0x12, 0x20,
    0x0a, 0x1d, 0x14, 0x20, 0x0b, 0x1f, 0x16, 0x20, 0x0f, 0x18, 0x00, 0xf8, 0x08, 0x09, 0x0a, 0x0b,
    0x00, 0x00, 0x81, 0xbf
};
#define RSRC1_PSCM (5 | (9 << 6) | (0xC0 << 12) | (1 << 21))

/* 0.58: general composite (tools/shaders/gen_composite_t.py, composite_t.s,
 * checked by test/test_compt.py: 56320 pixels against the reference,
 * shared quad edge covered once).  48 VGPRs, 104 SGPRs. */
static const uint8 sh_ps_compt[] = {
    0x00, 0x01, 0x14, 0xc1, 0x10, 0x01, 0x1c, 0xc1, 0x20, 0x01, 0x24, 0xc1, 0x7f, 0x00, 0x8c, 0xbf,
    0x3b, 0x03, 0x90, 0xbe, 0x3c, 0xff, 0x11, 0x87, 0xff, 0x00, 0x00, 0x00, 0xc1, 0x03, 0x92, 0xbe,
    0x3c, 0xff, 0x93, 0x93, 0x08, 0x00, 0x0c, 0x00, 0x13, 0xff, 0x13, 0x88, 0x00, 0x00, 0x05, 0x00,
    0x37, 0xff, 0x14, 0x87, 0xff, 0xff, 0x00, 0x00, 0x37, 0x90, 0x15, 0x90, 0x38, 0xff, 0x16, 0x87,
    0xff, 0xff, 0x00, 0x00, 0x38, 0x90, 0x17, 0x90, 0x3d, 0xff, 0x18, 0x87, 0xff, 0xff, 0x00, 0x00,
    0x3d, 0xff, 0x99, 0x93, 0x10, 0x00, 0x02, 0x00, 0x3c, 0xff, 0x9a, 0x93, 0x14, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1b, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1b, 0x1b, 0x85,
    0x3c, 0xff, 0x9a, 0x93, 0x16, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1c, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1c, 0x1c, 0x85, 0x3c, 0xff, 0x9a, 0x93, 0x18, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1d, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1d, 0x1d, 0x85,
    0x3c, 0xff, 0x9a, 0x93, 0x1a, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1e, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1e, 0x1e, 0x85, 0x3c, 0xff, 0x9a, 0x93, 0x1c, 0x00, 0x02, 0x00,
    0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x1f, 0x85, 0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x1f, 0x1f, 0x85,
    0x3c, 0xff, 0x9a, 0x93, 0x1e, 0x00, 0x02, 0x00, 0x1a, 0x81, 0x06, 0xbf, 0xf2, 0x80, 0x20, 0x85,
    0x1a, 0x82, 0x06, 0xbf, 0xf3, 0x20, 0x20, 0x85, 0x3f, 0xff, 0x21, 0x87, 0xff, 0x00, 0x00, 0x00,
    0x3f, 0x89, 0x0d, 0xbf, 0x1e, 0x00, 0x84, 0xbf, 0x51, 0x02, 0x28, 0x7e, 0x4f, 0x04, 0x28, 0x3e,
    0x50, 0x06, 0x28, 0x3e, 0x58, 0x00, 0x0c, 0xd0, 0x14, 0x01, 0x01, 0x00, 0x5a, 0x00, 0x08, 0xd0,
    0x14, 0x01, 0x01, 0x00, 0x3f, 0x8a, 0x0d, 0xbf, 0x58, 0x5a, 0xdc, 0x85, 0x7e, 0x5c, 0xfe, 0x87,
    0x54, 0x02, 0x28, 0x7e, 0x52, 0x04, 0x28, 0x3e, 0x53, 0x06, 0x28, 0x3e, 0x58, 0x00, 0x0c, 0xd0,
    0x14, 0x01, 0x01, 0x00, 0x5a, 0x00, 0x08, 0xd0, 0x14, 0x01, 0x01, 0x00, 0x3f, 0x8b, 0x0d, 0xbf,
    0x58, 0x5a, 0xdc, 0x85, 0x7e, 0x5c, 0xfe, 0x87, 0x57, 0x02, 0x28, 0x7e, 0x55, 0x04, 0x28, 0x3e,
    0x56, 0x06, 0x28, 0x3e, 0x58, 0x00, 0x0c, 0xd0, 0x14, 0x01, 0x01, 0x00, 0x5a, 0x00, 0x08, 0xd0,
    0x14, 0x01, 0x01, 0x00, 0x3f, 0x8c, 0x0d, 0xbf, 0x58, 0x5a, 0xdc, 0x85, 0x7e, 0x5c, 0xfe, 0x87,
    0x33, 0x02, 0x08, 0x7e, 0x31, 0x04, 0x08, 0x3e, 0x32, 0x06, 0x08, 0x3e, 0x36, 0x02, 0x0a, 0x7e,
    0x34, 0x04, 0x0a, 0x3e, 0x35, 0x06, 0x0a, 0x3e, 0x3f, 0x88, 0x0d, 0xbf, 0x2a, 0x00, 0x85, 0xbf,
    0x04, 0x49, 0x0c, 0x7e, 0x05, 0x49, 0x0e, 0x7e, 0x06, 0x11, 0x0c, 0x7e, 0x07, 0x11, 0x0e, 0x7e,
    0x14, 0x0c, 0x0c, 0x24, 0x15, 0x0c, 0x0c, 0x22, 0x16, 0x0e, 0x0e, 0x24, 0x17, 0x0e, 0x0e, 0x22,
    0x40, 0x0c, 0x50, 0x4a, 0x41, 0x0e, 0x52, 0x4a, 0x80, 0x50, 0x50, 0x24, 0x42, 0x50, 0x50, 0x22,
    0x80, 0x52, 0x52, 0x24, 0x43, 0x52, 0x52, 0x22, 0x21, 0x50, 0x50, 0x16, 0x28, 0x00, 0x86, 0xd2,
    0x29, 0x7d, 0xa0, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x28, 0x2c, 0x0b, 0x80, 0x82, 0x0c, 0x54, 0x34,
    0x2a, 0x00, 0x86, 0xd2, 0x07, 0x61, 0xa8, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x2a, 0x08, 0x0a, 0x80,
    0x70, 0x0f, 0x8c, 0xbf, 0x48, 0x02, 0x50, 0x7e, 0x44, 0x10, 0x50, 0x3e, 0x49, 0x02, 0x52, 0x7e,
    0x45, 0x12, 0x52, 0x3e, 0x4a, 0x02, 0x54, 0x7e, 0x46, 0x14, 0x54, 0x3e, 0x4b, 0x02, 0x56, 0x7e,
    0x47, 0x16, 0x56, 0x3e, 0x2f, 0x57, 0x58, 0x08, 0x4c, 0x58, 0x56, 0x3e, 0x3a, 0x02, 0x58, 0x7e,
    0x39, 0x56, 0x58, 0x3e, 0x28, 0x59, 0x10, 0x10, 0x29, 0x59, 0x12, 0x10, 0x2a, 0x59, 0x14, 0x10,
    0x2c, 0x03, 0x16, 0x7e, 0xb2, 0x00, 0x82, 0xbf, 0xf0, 0x08, 0x08, 0x0a, 0xf0, 0x0a, 0x0a, 0x0a,
    0x04, 0x49, 0x0c, 0x7e, 0x05, 0x49, 0x0e, 0x7e, 0x04, 0x0d, 0x08, 0x08, 0x05, 0x0f, 0x0a, 0x08,
    0x06, 0x11, 0x0c, 0x7e, 0x07, 0x11, 0x0e, 0x7e, 0x81, 0x0c, 0x24, 0x4a, 0x81, 0x0e, 0x26, 0x4a,
    0x14, 0x0c, 0x0c, 0x24, 0x15, 0x0c, 0x0c, 0x22, 0x16, 0x0e, 0x0e, 0x24, 0x17, 0x0e, 0x0e, 0x22,
    0x14, 0x24, 0x24, 0x24, 0x15, 0x24, 0x24, 0x22, 0x16, 0x26, 0x26, 0x24, 0x17, 0x26, 0x26, 0x22,
    0x40, 0x0c, 0x50, 0x4a, 0x41, 0x0e, 0x52, 0x4a, 0x80, 0x50, 0x50, 0x24, 0x42, 0x50, 0x50, 0x22,
    0x80, 0x52, 0x52, 0x24, 0x43, 0x52, 0x52, 0x22, 0x21, 0x50, 0x50, 0x16, 0x28, 0x00, 0x86, 0xd2,
    0x29, 0x7d, 0xa0, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x28, 0x2c, 0x0b, 0x80, 0x82, 0x0c, 0x54, 0x34,
    0x2a, 0x00, 0x86, 0xd2, 0x07, 0x61, 0xa8, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x2a, 0x18, 0x0a, 0x80,
    0x70, 0x0f, 0x8c, 0xbf, 0x48, 0x02, 0x50, 0x7e, 0x44, 0x30, 0x50, 0x3e, 0x49, 0x02, 0x52, 0x7e,
    0x45, 0x32, 0x52, 0x3e, 0x4a, 0x02, 0x54, 0x7e, 0x46, 0x34, 0x54, 0x3e, 0x4b, 0x02, 0x56, 0x7e,
    0x47, 0x36, 0x56, 0x3e, 0x2f, 0x57, 0x58, 0x08, 0x4c, 0x58, 0x56, 0x3e, 0x3a, 0x02, 0x58, 0x7e,
    0x39, 0x56, 0x58, 0x3e, 0x28, 0x59, 0x30, 0x10, 0x29, 0x59, 0x32, 0x10, 0x2a, 0x59, 0x34, 0x10,
    0x2c, 0x03, 0x36, 0x7e, 0x40, 0x24, 0x50, 0x4a, 0x41, 0x0e, 0x52, 0x4a, 0x80, 0x50, 0x50, 0x24,
    0x42, 0x50, 0x50, 0x22, 0x80, 0x52, 0x52, 0x24, 0x43, 0x52, 0x52, 0x22, 0x21, 0x50, 0x50, 0x16,
    0x28, 0x00, 0x86, 0xd2, 0x29, 0x7d, 0xa0, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x28, 0x2c, 0x0b, 0x80,
    0x82, 0x24, 0x54, 0x34, 0x2a, 0x00, 0x86, 0xd2, 0x07, 0x61, 0xa8, 0x04, 0x00, 0x10, 0x0c, 0xe0,
    0x2a, 0x1c, 0x0a, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x48, 0x02, 0x50, 0x7e, 0x44, 0x38, 0x50, 0x3e,
    0x49, 0x02, 0x52, 0x7e, 0x45, 0x3a, 0x52, 0x3e, 0x4a, 0x02, 0x54, 0x7e, 0x46, 0x3c, 0x54, 0x3e,
    0x4b, 0x02, 0x56, 0x7e, 0x47, 0x3e, 0x56, 0x3e, 0x2f, 0x57, 0x58, 0x08, 0x4c, 0x58, 0x56, 0x3e,
    0x3a, 0x02, 0x58, 0x7e, 0x39, 0x56, 0x58, 0x3e, 0x28, 0x59, 0x38, 0x10, 0x29, 0x59, 0x3a, 0x10,
    0x2a, 0x59, 0x3c, 0x10, 0x2c, 0x03, 0x3e, 0x7e, 0x40, 0x0c, 0x50, 0x4a, 0x41, 0x26, 0x52, 0x4a,
    0x80, 0x50, 0x50, 0x24, 0x42, 0x50, 0x50, 0x22, 0x80, 0x52, 0x52, 0x24, 0x43, 0x52, 0x52, 0x22,
    0x21, 0x50, 0x50, 0x16, 0x28, 0x00, 0x86, 0xd2, 0x29, 0x7d, 0xa0, 0x04, 0x00, 0x10, 0x0c, 0xe0,
    0x28, 0x2c, 0x0b, 0x80, 0x82, 0x0c, 0x54, 0x34, 0x2a, 0x00, 0x86, 0xd2, 0x13, 0x61, 0xa8, 0x04,
    0x00, 0x10, 0x0c, 0xe0, 0x2a, 0x20, 0x0a, 0x80, 0x70, 0x0f, 0x8c, 0xbf, 0x48, 0x02, 0x50, 0x7e,
    0x44, 0x40, 0x50, 0x3e, 0x49, 0x02, 0x52, 0x7e, 0x45, 0x42, 0x52, 0x3e, 0x4a, 0x02, 0x54, 0x7e,
    0x46, 0x44, 0x54, 0x3e, 0x4b, 0x02, 0x56, 0x7e, 0x47, 0x46, 0x56, 0x3e, 0x2f, 0x57, 0x58, 0x08,
    0x4c, 0x58, 0x56, 0x3e, 0x3a, 0x02, 0x58, 0x7e, 0x39, 0x56, 0x58, 0x3e, 0x28, 0x59, 0x40, 0x10,
    0x29, 0x59, 0x42, 0x10, 0x2a, 0x59, 0x44, 0x10, 0x2c, 0x03, 0x46, 0x7e, 0x40, 0x24, 0x50, 0x4a,
    0x41, 0x26, 0x52, 0x4a, 0x80, 0x50, 0x50, 0x24, 0x42, 0x50, 0x50, 0x22, 0x80, 0x52, 0x52, 0x24,
    0x43, 0x52, 0x52, 0x22, 0x21, 0x50, 0x50, 0x16, 0x28, 0x00, 0x86, 0xd2, 0x29, 0x7d, 0xa0, 0x04,
    0x00, 0x10, 0x0c, 0xe0, 0x28, 0x2c, 0x0b, 0x80, 0x82, 0x24, 0x54, 0x34, 0x2a, 0x00, 0x86, 0xd2,
    0x13, 0x61, 0xa8, 0x04, 0x00, 0x10, 0x0c, 0xe0, 0x2a, 0x24, 0x0a, 0x80, 0x70, 0x0f, 0x8c, 0xbf,
    0x48, 0x02, 0x50, 0x7e, 0x44, 0x48, 0x50, 0x3e, 0x49, 0x02, 0x52, 0x7e, 0x45, 0x4a, 0x52, 0x3e,
    0x4a, 0x02, 0x54, 0x7e, 0x46, 0x4c, 0x54, 0x3e, 0x4b, 0x02, 0x56, 0x7e, 0x47, 0x4e, 0x56, 0x3e,
    0x2f, 0x57, 0x58, 0x08, 0x4c, 0x58, 0x56, 0x3e, 0x3a, 0x02, 0x58, 0x7e, 0x39, 0x56, 0x58, 0x3e,
    0x28, 0x59, 0x48, 0x10, 0x29, 0x59, 0x4a, 0x10, 0x2a, 0x59, 0x4c, 0x10, 0x2c, 0x03, 0x4e, 0x7e,
    0x1c, 0x31, 0x38, 0x08, 0x1c, 0x09, 0x30, 0x3e, 0x1d, 0x33, 0x3a, 0x08, 0x1d, 0x09, 0x32, 0x3e,
    0x1e, 0x35, 0x3c, 0x08, 0x1e, 0x09, 0x34, 0x3e, 0x1f, 0x37, 0x3e, 0x08, 0x1f, 0x09, 0x36, 0x3e,
    0x24, 0x41, 0x48, 0x08, 0x24, 0x09, 0x40, 0x3e, 0x25, 0x43, 0x4a, 0x08, 0x25, 0x09, 0x42, 0x3e,
    0x26, 0x45, 0x4c, 0x08, 0x26, 0x09, 0x44, 0x3e, 0x27, 0x47, 0x4e, 0x08, 0x27, 0x09, 0x46, 0x3e,
    0x20, 0x31, 0x40, 0x08, 0x20, 0x0b, 0x30, 0x3e, 0x21, 0x33, 0x42, 0x08, 0x21, 0x0b, 0x32, 0x3e,
    0x22, 0x35, 0x44, 0x08, 0x22, 0x0b, 0x34, 0x3e, 0x23, 0x37, 0x46, 0x08, 0x23, 0x0b, 0x36, 0x3e,
    0x18, 0x03, 0x10, 0x7e, 0x19, 0x03, 0x12, 0x7e, 0x1a, 0x03, 0x14, 0x7e, 0x1b, 0x03, 0x16, 0x7e,
    0x02, 0x0f, 0x18, 0x7e, 0x03, 0x0f, 0x1a, 0x7e, 0x0c, 0x00, 0x86, 0xd2, 0x0d, 0x31, 0x30, 0x04,
    0x82, 0x18, 0x18, 0x34, 0x00, 0x10, 0x0c, 0xe0, 0x0c, 0x0c, 0x04, 0x80, 0x70, 0x0f, 0x8c, 0xbf,
    0x4e, 0x02, 0x20, 0x7e, 0x4d, 0x1e, 0x20, 0x3e, 0x10, 0x03, 0x1e, 0x7e, 0x0c, 0x1f, 0x18, 0x10,
    0x0d, 0x1f, 0x1a, 0x10, 0x0e, 0x1f, 0x1c, 0x10, 0x1b, 0x02, 0x20, 0x7e, 0x1c, 0x16, 0x20, 0x3e,
    0x1d, 0x1e, 0x20, 0x3e, 0x1e, 0x02, 0x22, 0x7e, 0x1f, 0x16, 0x22, 0x3e, 0x20, 0x1e, 0x22, 0x3e,
    0x08, 0x21, 0x10, 0x10, 0x09, 0x21, 0x12, 0x10, 0x0a, 0x21, 0x14, 0x10, 0x0b, 0x21, 0x16, 0x10,
    0x0c, 0x23, 0x18, 0x10, 0x0d, 0x23, 0x1a, 0x10, 0x0e, 0x23, 0x1c, 0x10, 0x0f, 0x23, 0x1e, 0x10,
    0x19, 0x82, 0x06, 0xbf, 0x0b, 0x00, 0x85, 0xbf, 0x19, 0x83, 0x06, 0xbf, 0x0e, 0x00, 0x85, 0xbf,
    0x08, 0x08, 0x06, 0xd2, 0x08, 0x19, 0x02, 0x00, 0x09, 0x08, 0x06, 0xd2, 0x09, 0x1b, 0x02, 0x00,
    0x0a, 0x08, 0x06, 0xd2, 0x0a, 0x1d, 0x02, 0x00, 0x0b, 0x08, 0x06, 0xd2, 0x0b, 0x1f, 0x02, 0x00,
    0x09, 0x00, 0x82, 0xbf, 0x08, 0x19, 0x10, 0x1e, 0x09, 0x1b, 0x12, 0x1e, 0x0a, 0x1d, 0x14, 0x1e,
    0x0b, 0x1f, 0x16, 0x1e, 0x04, 0x00, 0x82, 0xbf, 0x08, 0x19, 0x10, 0x20, 0x09, 0x1b, 0x12, 0x20,
    0x0a, 0x1d, 0x14, 0x20, 0x0b, 0x1f, 0x16, 0x20, 0x0f, 0x18, 0x00, 0xf8, 0x08, 0x09, 0x0a, 0x0b,
    0x00, 0x00, 0x81, 0xbf
};
#define RSRC1_PSCT (11 | (12 << 6) | (0xC0 << 12) | (1 << 21))

/* COMPUTE_PGM_RSRC1/2: fill 4 VGPRs 24 SGPRs, copy 8 VGPRs 24 SGPRs;
 * RSRC2: USER_SGPR, TGID_X_EN, TGID_Y_EN */
#define RSRC1_CSF  (0 | (2 << 6) | (0xC0 << 12) | (1 << 21))
#define RSRC1_CSC  (1 | (2 << 6) | (0xC0 << 12) | (1 << 21))
#define RSRC2_CS(n) (((n) << 1) | (1 << 7) | (1 << 8))

/* SPI_SHADER_PGM_RSRC1: VGPRS (n/4 - 1), SGPRS (n/8 - 1), FLOAT_MODE 0xC0,
 * DX10_CLAMP; VS: 8 VGPRs, 16 SGPRs; PS: 4 VGPRs (inputs v0..v3),
 * 24 SGPRs (user SGPRs, PRIM_MASK, VCC). */
#define RSRC1_VS  (1 | (1 << 6) | (0xC0 << 12) | (1 << 21))
#define RSRC1_PS  (0 | (2 << 6) | (0xC0 << 12) | (1 << 21))
#define RSRC1_PS8 (1 | (2 << 6) | (0xC0 << 12) | (1 << 21))   /* 8 VGPRs */
#define mmDB_SHADER_CONTROL_KILL  (1 << 6)
#define RSRC2_USER_SGPR(n)  ((n) << 1)

static inline uint32 f32_bits(float f)
{
    union { float f; uint32 u; } c;
    c.f = f;
    return c.u;
}

static inline uint32 bswap32(uint32 v)
{
    return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);
}

static void set_ctx(u32 dw, u32 n)
{
    ring_write(PACKET3(PACKET3_SET_CONTEXT_REG, n));
    ring_write(CTX(dw));
}

static void set_sh(u32 dw, u32 n)
{
    ring_write(PACKET3(PACKET3_SET_SH_REG, n));
    ring_write(SHR(dw));
}

/* the state that stays the same for every 2D draw */
static void emit_2d_state(struct radeon_device *rdev)
{
    ring_write(PACKET3(PACKET3_SET_CONFIG_REG, 1));
    ring_write((CP_COHER_CNTL2 - PACKET3_SET_CONFIG_REG_START) >> 2);
    ring_write(0);
    ring_write(PACKET3(PACKET3_SET_CONFIG_REG, 1));
    ring_write((VGT_PRIMITIVE_TYPE_REG - PACKET3_SET_CONFIG_REG_START) >> 2);
    ring_write(DI_PT_RECTLIST);

    set_ctx(mmPA_SC_RASTER_CONFIG, 1);   ring_write(R.raster_config);
    set_ctx(mmDB_RENDER_CONTROL, 1);     ring_write(0);
    set_ctx(mmDB_RENDER_OVERRIDE, 1);    ring_write(0x2A); /* HIZ/HIS forced off */
    set_ctx(mmDB_Z_INFO, 2);             ring_write(0); ring_write(0); /* no depth/stencil */
    set_ctx(mmDB_DEPTH_CONTROL, 1);      ring_write(0);
    set_ctx(mmDB_SHADER_CONTROL, 1);     ring_write(0);
    set_ctx(mmPA_SC_SCREEN_SCISSOR_TL, 2);
    ring_write(0); ring_write(16384 | (16384 << 16));
    set_ctx(mmPA_SC_WINDOW_OFFSET, 4);
    ring_write(0);                                   /* window offset */
    ring_write(1u << 31);                            /* window scissor TL, offset off */
    ring_write(16384 | (16384 << 16));               /* window scissor BR */
    ring_write(0xFFFF);                              /* cliprect rule: all */
    set_ctx(mmPA_SC_EDGERULE, 1);        ring_write(0xAA99AAAA);
    set_ctx(mmCB_TARGET_MASK, 2);        ring_write(0xF); ring_write(0xF);
    set_ctx(mmPA_SC_GENERIC_SCISSOR_TL, 2);
    ring_write(1u << 31); ring_write(16384 | (16384 << 16));
    set_ctx(mmPA_SC_VPORT_SCISSOR_0_TL, 2);
    ring_write(1u << 31); ring_write(16384 | (16384 << 16));
    set_ctx(mmPA_SC_VPORT_ZMIN_0, 2);    ring_write(0); ring_write(F32_ONE);
    set_ctx(mmVGT_INDX_OFFSET, 1);       ring_write(0);
    set_ctx(mmSPI_VS_OUT_CONFIG, 1);     ring_write(0);     /* 1 parameter */
    set_ctx(mmSPI_PS_INPUT_ENA, 2);                         /* PERSP_CENTER, POS_X/Y */
    ring_write((1 << 1) | (1 << 8) | (1 << 9));
    ring_write((1 << 1) | (1 << 8) | (1 << 9));
    set_ctx(mmSPI_PS_IN_CONTROL, 1);     ring_write(0);     /* no interpolants */
    set_ctx(mmSPI_BARYC_CNTL, 1);        ring_write(0);
    set_ctx(mmSPI_SHADER_POS_FORMAT, 3);
    ring_write(4);                                   /* POS0 4COMP */
    ring_write(0);                                   /* Z format: none */
    ring_write(1);                                   /* COL0: 32_R */
    set_ctx(mmCB_BLEND0_CONTROL, 1);     ring_write(0);
    set_ctx(mmPA_CL_CLIP_CNTL, 4);
    ring_write(1 << 16);                             /* CLIP_DISABLE */
    ring_write(0);                                   /* SU_SC_MODE_CNTL: no culling */
    ring_write((1 << 8) | (1 << 9));                 /* VTE: XY/Z as given */
    ring_write(0);                                   /* VS_OUT_CNTL */
    set_ctx(mmPA_SU_PRIM_FILTER_CNTL, 1); ring_write(0);
    set_ctx(mmVGT_GS_MODE, 1);           ring_write(0);
    set_ctx(mmPA_SC_MODE_CNTL_0, 2);     ring_write(0); ring_write(0);
    set_ctx(mmVGT_SHADER_STAGES_EN, 1);  ring_write(0);     /* VS + PS only */
    set_ctx(mmPA_SC_AA_CONFIG, 1);       ring_write(0);
    set_ctx(mmPA_SU_VTX_CNTL, 1);                           /* centre .5, round even, 16.8 */
    ring_write(1 | (2 << 1) | (5 << 3));
    set_ctx(mmPA_CL_GB_VERT_CLIP_ADJ, 4);
    ring_write(F32_ONE); ring_write(F32_ONE); ring_write(F32_ONE); ring_write(F32_ONE);
    set_ctx(mmPA_SC_AA_MASK_X0Y0_X1Y0, 2); ring_write(0xFFFFFFFF); ring_write(0xFFFFFFFF);

    set_sh(mmSPI_SHADER_PGM_LO_VS, 4);
    ring_write((u32)((R.sh_gpu + SH_VS) >> 8));
    ring_write((u32)((R.sh_gpu + SH_VS) >> 40));
    ring_write(RSRC1_VS);                            /* VGPR_COMP_CNT 0: vertex index */
    ring_write(RSRC2_USER_SGPR(4));

    /* compute: all CUs, no limits, no scratch (Mesa si_init_cs_preamble_state) */
    set_sh(mmCOMPUTE_START_X, 6);
    ring_write(0); ring_write(0); ring_write(0);      /* start x, y, z */
    ring_write(64); ring_write(1); ring_write(1);     /* threads per group */
    set_sh(mmCOMPUTE_RESOURCE_LIMITS, 4);
    ring_write(0);                                   /* RESOURCE_LIMITS */
    ring_write(0xFFFFFFFF);                          /* STATIC_THREAD_MGMT_SE0 */
    ring_write(0xFFFFFFFF);                          /* STATIC_THREAD_MGMT_SE1 */
    ring_write(0);                                   /* TMPRING_SIZE */
}

/* Wait until fence seq has been written (sequence numbers only grow;
 * compared with wrap-around).  FALSE: the engine did not finish. */
static void emit_fence(void);

/* 0.48: the fence in main memory was not written once (0.47 log: engine
 * idle, ring empty, fence one behind) -- the GPU had finished, only the
 * write into main memory did not arrive.  Seen that way (no progress for
 * 20 ms, ring empty, GUI idle): back to the fence in VRAM for good, one
 * new fence there (it also flushes the caches again), and wait for that. */
static bool fence_lost(struct radeon_device *rdev, u32 f, u32 *seq)
{
    if (!R.fence_ram || !R.vram_fence_cpu)
        return false;
    if (RREG32(CP_RB0_RPTR) != (R.wptr & (R.dw - 1)) || (RREG32(GRBM_STATUS) & GUI_ACTIVE))
        return false;
    /* 0.60h: f was read before the ring and the engine were seen idle; if
     * the caller was held up in between (another task, an interrupt, the
     * host of a virtual machine), the engine may have finished and written
     * the fence after that read.  Read it again, for 2 ms (the end-of-pipe
     * write can still be on its way when GRBM_STATUS is already idle), and
     * only if it is still behind, give the fence in main memory up. */
    {
        unsigned long t1 = radeon_jiffies();
        do {
            if (R.fence_inval) R.fence_inval(R.fence_cpu);
            u32 f2 = bswap32(*R.fence_cpu);
            if ((int32)(f2 - *seq) >= 0) {
                static uint32 late_total;      /* R.st is reset with every stats line */
                R.st.fence_late++;
                if (++late_total <= 8 || !(late_total & 255))
                    DRAD("gfx: fence in main memory there on the second read (#%lu; read 0x%08lx "
                         "first, 0x%08lx now, want 0x%08lx) -- the waiting side was held up, fence "
                         "stays in main memory", (unsigned long)late_total, (unsigned long)f,
                         (unsigned long)f2, (unsigned long)*seq);
                return false;
            }
        } while (radeon_jiffies() - t1 <= 2);
    }
    DRAD("gfx: fence in main memory not written (reads 0x%08lx, want 0x%08lx; engine idle, "
         "ring empty) -- fence back in VRAM", (unsigned long)f, (unsigned long)*seq);
    R.fence_cpu = R.vram_fence_cpu;
    R.fence_gpu = R.vram_fence_gpu;
    R.fence_ram = false;
    R.fence_inval = NULL;
    R.st.fence_lost++;
    emit_fence();
    ring_commit(rdev);
    *seq = R.seq;
    return true;
}

static bool wait_seq(struct radeon_device *rdev, u32 seq, const char *what)
{
    unsigned long t0 = radeon_jiffies();
    uint64 tt = radeon_ticks();
    for (;;) {
        if (R.fence_ram) {
            if (R.fence_inval) R.fence_inval(R.fence_cpu);
        } else {
            WREG32(HDP_DEBUG0_REG, 1);               /* HDP read cache invalidate */
            (void)RREG32(HDP_DEBUG0_REG);
        }
        u32 f = bswap32(*R.fence_cpu);
        if ((int32)(f - seq) >= 0) {
            if ((int32)(f - R.done_seq) > 0)
                R.done_seq = f;
            R.st.t_wait += radeon_ticks() - tt;
            return true;
        }
        if (R.fence_ram && radeon_jiffies() - t0 > 20 && fence_lost(rdev, f, &seq)) {
            t0 = radeon_jiffies();
            continue;
        }
        if (radeon_jiffies() - t0 > 500) {
            DRAD("gfx: %s did not finish (fence 0x%08lx, want %lu, rptr %lu, wptr %lu, "
                 "GRBM_STATUS 0x%08lx) -- 2D drawing with the 3D engine off",
                 what, (unsigned long)f, (unsigned long)seq,
                 (unsigned long)RREG32(CP_RB0_RPTR), (unsigned long)(R.wptr & (R.dw - 1)),
                 (unsigned long)RREG32(GRBM_STATUS));
            R.draw = false;
            R.hung = true;
            return false;
        }
    }
}

static void emit_fence(void)
{
    u32 seq = ++R.seq;
    if (R.cs_since_fence) {
        /* dispatches store through the texture caches: finished, and the
         * caches written back before the fence says "done" (Linux
         * si_fence_ring_emit does the SURFACE_SYNC before every fence) */
        ring_write(PACKET3(PACKET3_EVENT_WRITE, 0));
        ring_write(EVENT_TYPE(CS_PARTIAL_FLUSH) | EVENT_INDEX(4));
        ring_write(PACKET3(PACKET3_SURFACE_SYNC, 3));
        ring_write(PACKET3_TCL1_ACTION_ENA | PACKET3_TC_ACTION_ENA);
        ring_write(0xFFFFFFFF);
        ring_write(0);
        ring_write(0x0000000A);
        R.cs_since_fence = false;
    }
    ring_write(PACKET3(PACKET3_EVENT_WRITE_EOP, 4));
    ring_write(CACHE_FLUSH_AND_INV_TS_EVENT | EVENT_INDEX(5));
    ring_write((u32)R.fence_gpu & 0xFFFFFFFC);
    ring_write(((u32)(R.fence_gpu >> 32) & 0xFF) | DATA_SEL(1) | INT_SEL(0));
    ring_write(seq);
    ring_write(0);
    R.unfenced = 0;
    R.st.fences++;
}

/* Start everything written so far: a fence behind the last draw (colour
 * caches written back, so the screen and the CPU see the pixels) and the
 * doorbell. */
static void flush_now(struct radeon_device *rdev)
{
    uint64 t0 = radeon_ticks();
    if (!R.unfenced && !R.pending)
        return;
    if (R.unfenced)
        emit_fence();
    ring_commit(rdev);
    R.pending = 0;
    R.st.doorbells++;
    R.st.t_finish += radeon_ticks() - t0;
}

/* Start of an operation: room in the ring (from the read pointer seen
 * last; the register is only read when that says "nearly full"), then a
 * barrier -- the previous operations' pixel shaders finished
 * (PS_PARTIAL_FLUSH) and colour caches written back, texture/shader
 * caches invalidated (SURFACE_SYNC) -- only where one is needed: the
 * draw reads card memory in its shader and something was drawn before, or
 * the draw before read memory (this one may overwrite it), or the CPU or
 * the DMA engine touched memory.  Two fills in a row need none.  Mesa's
 * GFX6 cache flush does the same where it is needed. */
static bool ring_room(struct radeon_device *rdev)
{
    unsigned long tj = 0;
    for (;;) {
        u32 used = ((R.wptr & (R.dw - 1)) - R.rptr_seen) & (R.dw - 1);
        if (used + 512 < R.dw) {
            R.st.rptr_cached++;
            return true;
        }
        R.rptr_seen = RREG32(CP_RB0_RPTR);
        R.st.rptr_reads++;
        used = ((R.wptr & (R.dw - 1)) - R.rptr_seen) & (R.dw - 1);
        if (used + 512 < R.dw)
            return true;
        if (R.pending || R.unfenced) {          /* the engine must have it all */
            flush_now(rdev);
            R.st.forced++;
        }
        if (!tj)
            tj = radeon_jiffies();
        else if (radeon_jiffies() - tj > 500)
            return wait_seq(rdev, R.seq, "ring") && false;
    }
}

static bool hits(const uint64 *lo, const uint64 *hi, u32 n, uint64 a, uint64 b)
{
    for (u32 i = 0; i < n; i++)
        if (a < hi[i] && lo[i] < b)
            return true;
    return false;
}

/* rlo/rhi: card memory the draw reads in its shader (rlo == rhi: none),
 * wlo/whi: what it writes.  ~0 as rhi: "anything". */
static bool begin_op_x(struct radeon_device *rdev, uint64 rlo, uint64 rhi, uint64 wlo, uint64 whi,
                       bool cs)
{
    uint64 t0 = radeon_ticks();
    if (!R.draw)
        return false;
    if (!ring_room(rdev))
        return false;
    bool reads = rlo < rhi;
    if (!R.async || R.need_barrier ||
        (reads && (rhi == ~0ULL ? R.n_wr != 0 : hits(R.wr_lo, R.wr_hi, R.n_wr, rlo, rhi))) ||
        hits(R.rd_lo, R.rd_hi, R.n_rd, wlo, whi) ||
        /* what a dispatch wrote must be finished before anything touches it;
         * a dispatch is not ordered against colour-block writes */
        (reads && (rhi == ~0ULL ? R.n_cw != 0 : hits(R.cw_lo, R.cw_hi, R.n_cw, rlo, rhi))) ||
        hits(R.cw_lo, R.cw_hi, R.n_cw, wlo, whi) ||
        (cs && hits(R.wr_lo, R.wr_hi, R.n_wr, wlo, whi)) ||
        R.n_wr >= RANGES || R.n_cw >= RANGES || (reads && R.n_rd >= RANGES)) {
        if (R.cs_since_barrier) {
            ring_write(PACKET3(PACKET3_EVENT_WRITE, 0));
            ring_write(EVENT_TYPE(CS_PARTIAL_FLUSH) | EVENT_INDEX(4));
        }
        ring_write(PACKET3(PACKET3_EVENT_WRITE, 0));
        ring_write(EVENT_TYPE(PS_PARTIAL_FLUSH) | EVENT_INDEX(4));
        ring_write(PACKET3(PACKET3_SURFACE_SYNC, 3));
        ring_write(PACKET3_CB_ACTION_ENA | PACKET3_CB0_DEST_BASE_ENA |
                   PACKET3_TCL1_ACTION_ENA | PACKET3_TC_ACTION_ENA |
                   PACKET3_SH_KCACHE_ACTION_ENA | PACKET3_SH_ICACHE_ACTION_ENA);
        ring_write(0xFFFFFFFF);
        ring_write(0);
        ring_write(0x0000000A);
        R.need_barrier = false;
        R.dirty_writes = false;
        R.n_wr = R.n_rd = R.n_cw = 0;
        R.cs_since_barrier = false;
        R.st.barrier_emit++;
    } else {
        R.st.barrier_skip++;
    }
    if (reads) {
        R.rd_lo[R.n_rd] = rlo; R.rd_hi[R.n_rd] = rhi; R.n_rd++;
    }
    if (cs) {
        R.cw_lo[R.n_cw] = wlo; R.cw_hi[R.n_cw] = whi; R.n_cw++;
        R.cs_since_barrier = R.cs_since_fence = true;
    } else {
        R.wr_lo[R.n_wr] = wlo; R.wr_hi[R.n_wr] = whi; R.n_wr++;
    }
    R.last_reader = reads;
    R.dirty_writes = true;
    R.st.t_begin += radeon_ticks() - t0;
    return true;
}

static bool begin_op_r(struct radeon_device *rdev, uint64 rlo, uint64 rhi, uint64 wlo, uint64 whi)
{
    return begin_op_x(rdev, rlo, rhi, wlo, whi, false);
}

/* bytes of a rectangle in a surface, [lo, hi) */
static void rect_range(uint64 base, u32 pitch, u32 bpp, u32 x, u32 y, u32 w, u32 h,
                       uint64 *lo, uint64 *hi)
{
    *lo = base + (uint64)y * pitch + (uint64)x * bpp;
    *hi = base + (uint64)(y + h - 1) * pitch + (uint64)(x + w) * bpp;
}

/* conservative form: a reader reads anything, every draw may write anything */
static bool begin_op(struct radeon_device *rdev, bool reader)
{
    return begin_op_r(rdev, 0, reader ? ~0ULL : 0, 0, ~0ULL);
}

/* After the draw: synchronous mode fences, starts and waits as before;
 * otherwise the draw stays in the ring until a batch is full, somebody
 * waits, or the trailing flush starts it. */
static bool draw_finish(struct radeon_device *rdev, const char *what)
{
    R.st.ops++;
    R.unfenced++;
    R.pending++;
    if (!R.async) {
        flush_now(rdev);
        return wait_seq(rdev, R.seq, what);
    }
    if (R.pending >= (R.batch ? R.batch : 1))
        flush_now(rdev);
    return true;
}

/* Everything drawn so far finished and visible to the CPU. */
static BOOL sync_all(struct radeon_device *rdev)
{
    R.st.sync_calls++;
    R.need_barrier = true;                  /* the CPU may write now */
    if (R.unfenced || R.pending)
        flush_now(rdev);
    if ((int32)(R.done_seq - R.seq) >= 0) {
        R.st.sync_idle++;
        return TRUE;
    }
    R.st.sync_waits++;
    return wait_seq(rdev, R.seq, "sync");
}

/* ---- 0.52: command buffers of a client (mesa.library through the
 * RadeonHD_RM.resource of radeon.chip) -------------------------------
 * The client's IB runs on the same ring as the 2D drawing.  Before it: a
 * full barrier (the client may read what 2D drew); the IB itself
 * (INDIRECT_BUFFER, swap bit 2: the client writes its commands in CPU byte
 * order, as for RadeonHD.chip); after it: the 2D context state again (the
 * client sets every context register it likes), every cached 2D state
 * dropped, the next 2D operation with a full barrier, and a fence. */
/* 0.53: 0x32, as Linux radeon (sid.h) and RadeonHD.chip on SI; 0.52 had
 * 0x3F (the CIK opcode): the SI microcode skipped the packet, the fence
 * behind it passed, the client's commands never ran (probe stage 0:
 * "NOTHING WRITTEN") */
#define PACKET3_INDIRECT_BUFFER_SI 0x32

BOOL radeon_si_gfx_client_ib(struct RadeonState *rs, uint64 ib_gpu, uint32 ndw, uint32 *seq)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs || !ndw || ndw > 0xFFFFF || (ib_gpu & 3))
        return FALSE;
    R.need_barrier = true;
    if (!begin_op(rdev, true))
        return FALSE;
    ring_write(PACKET3(PACKET3_INDIRECT_BUFFER_SI, 2));
    ring_write(((u32)ib_gpu & 0xFFFFFFFC) | 2);
    ring_write((u32)(ib_gpu >> 32) & 0xFFFF);
    ring_write(ndw);
    R.cs_since_fence = true;            /* the fence: CS flush + TC write-back too */
    R.cs_since_barrier = true;
    R.cb_ok = false;
    R.ps_code = 0;
    emit_2d_state(rdev);
    /* context registers the 2D state takes as reset-default but a 3D
     * client sets: stream-out, vertex counting, alpha-to-mask, EQAA,
     * NaN/Inf handling, primitive IDs -- back to 0 */
    set_ctx(0xA2E5, 2);  ring_write(0); ring_write(0);     /* VGT_STRMOUT_CONFIG, _BUFFER_CONFIG */
    set_ctx(0xA2AE, 1);  ring_write(0);                    /* VGT_VTX_CNT_EN */
    set_ctx(0xA2A1, 1);  ring_write(0);                    /* VGT_PRIMITIVEID_EN */
    set_ctx(0xA2DC, 1);  ring_write(0);                    /* DB_ALPHA_TO_MASK */
    set_ctx(0xA201, 1);  ring_write(0);                    /* DB_EQAA */
    set_ctx(0xA208, 1);  ring_write(0);                    /* PA_CL_NANINF_CNTL */
    R.need_barrier = true;
    R.st.client_ibs++;
    R.unfenced++;
    R.pending++;
    flush_now(rdev);
    *seq = R.seq;
    return TRUE;
}

/* has fence seq been reached? (no waiting) */
BOOL radeon_si_gfx_seq_done(struct RadeonState *rs, uint32 seq)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs != rs)
        return FALSE;
    if ((int32)(R.done_seq - seq) >= 0)
        return TRUE;
    if (R.fence_ram) {
        if (R.fence_inval) R.fence_inval(R.fence_cpu);
    } else {
        WREG32(HDP_DEBUG0_REG, 1);
        (void)RREG32(HDP_DEBUG0_REG);
    }
    u32 f = bswap32(*R.fence_cpu);
    if ((int32)(f - R.done_seq) > 0)
        R.done_seq = f;
    return (int32)(f - seq) >= 0;
}

/* wait for fence seq (FALSE: the engine did not get there) */
BOOL radeon_si_gfx_seq_wait(struct RadeonState *rs, uint32 seq)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs != rs || !R.draw)
        return FALSE;
    if ((int32)(R.done_seq - seq) >= 0)
        return TRUE;
    if (R.unfenced || R.pending)
        flush_now(rdev);
    return wait_seq(rdev, seq, "client command buffer");
}

BOOL radeon_si_gfx_sync(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs)
        return FALSE;
    return sync_all(rdev);
}

void radeon_si_gfx_set_async(struct RadeonState *rs, BOOL on)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs != rs)
        return;
    if (!on && R.draw)
        sync_all(rdev);
    R.async = on;
}

void radeon_si_gfx_set_batch(struct RadeonState *rs, uint32 n)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs == rs)
        R.batch = n ? n : 1;
}

BOOL radeon_si_gfx_flush(struct RadeonState *rs, BOOL trailing)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs)
        return FALSE;
    if (!R.pending && !R.unfenced)
        return FALSE;
    flush_now(rdev);
    if (trailing)
        R.st.trailing++;
    return TRUE;
}

uint32 radeon_si_gfx_pending(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs)
        return 0;
    return R.pending | R.unfenced;
}

void radeon_si_gfx_touch(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs == rs)
        R.need_barrier = true;
}

void radeon_si_gfx_get_stats(struct RadeonState *rs, struct radeon_gfx_stats *out, BOOL reset)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs != rs) {
        for (unsigned i = 0; i < sizeof(*out); i++) ((uint8 *)out)[i] = 0;
        return;
    }
    *out = R.st;
    if (reset)
        for (unsigned i = 0; i < sizeof(R.st); i++) ((uint8 *)&R.st)[i] = 0;
}

/* colour buffer = destination surface; rows = rows that may be written
 * (rounded up: a bigger slice does no harm and later draws at other rows
 * hit the cache).  Skipped when the colour buffer is already set so. */
static void emit_cb(uint64 dst_gpu, u32 pitch_bytes, u32 bpp, u32 rows, u8 rop3, bool kill)
{
    rows = (rows + 63) & ~63u;
    if (R.cb_ok && R.cb_dst == dst_gpu && R.cb_pitch == pitch_bytes && R.cb_bpp == bpp &&
        R.cb_rows >= rows && R.cb_rop == rop3 && R.cb_kill == kill) {
        R.st.cb_skip++;
        return;
    }
    R.st.cb_emit++;
    R.cb_ok = true; R.cb_dst = dst_gpu; R.cb_pitch = pitch_bytes; R.cb_bpp = bpp;
    R.cb_rows = rows; R.cb_rop = rop3; R.cb_kill = kill;
    set_ctx(mmDB_SHADER_CONTROL, 1);
    ring_write(kill ? mmDB_SHADER_CONTROL_KILL : 0);
    u32 pitch_px = pitch_bytes / bpp;
    u32 slice = (pitch_px * rows) / 64 - 1;
    u32 fmt = bpp == 4 ? 4 : bpp == 2 ? 2 : 1;       /* COLOR_32 / COLOR_16 / COLOR_8 */
    u32 base = (u32)(dst_gpu >> 8);

    set_ctx(mmCB_COLOR0_BASE, 6);
    ring_write(base);
    ring_write(pitch_px / 8 - 1);                    /* PITCH.TILE_MAX */
    ring_write(slice);                               /* SLICE.TILE_MAX */
    ring_write(0);                                   /* VIEW */
    ring_write((fmt << 2) | (4 << 8) | (1 << 16));   /* INFO: format, UINT, BLEND_BYPASS */
    ring_write(8 | (8 << 5));                        /* ATTRIB: tile mode index 8 = linear aligned */
    set_ctx(mmCB_COLOR0_CMASK, 4);
    ring_write(base); ring_write(0); ring_write(base); ring_write(slice);
    set_ctx(mmCB_COLOR_CONTROL, 1);
    ring_write((1 << 4) | ((u32)rop3 << 16));        /* MODE NORMAL, ROP3 */
}

/* pixel shader pointers and resources, only when another shader was set
 * last; the user data (set_sh(mmSPI_SHADER_PGM_LO_PS + 4, n)) follows
 * with every draw */
static void emit_ps(u32 code, u32 rsrc1, u32 n_user)
{
    if (R.ps_code == code) {
        R.st.ps_skip++;
        return;
    }
    R.st.ps_emit++;
    R.ps_code = code;
    set_sh(mmSPI_SHADER_PGM_LO_PS, 4);
    ring_write((u32)((R.sh_gpu + code) >> 8));
    ring_write((u32)((R.sh_gpu + code) >> 40));
    ring_write(rsrc1);
    ring_write(RSRC2_USER_SGPR(n_user));
}

static void emit_rect(u32 x, u32 y, u32 w, u32 h)
{
    set_sh(mmSPI_SHADER_PGM_LO_VS + 4, 4);           /* USER_DATA_VS_0..3 */
    ring_write(f32_bits((float)x));
    ring_write(f32_bits((float)y));
    ring_write(f32_bits((float)(x + w)));
    ring_write(f32_bits((float)(y + h)));
}

static void emit_draw(void)
{
    ring_write(PACKET3(PACKET3_NUM_INSTANCES, 0));
    ring_write(1);
    ring_write(PACKET3(PACKET3_DRAW_INDEX_AUTO, 1));
    ring_write(3);
    ring_write(DI_SRC_SEL_AUTO_INDEX);
}

static bool surface_ok(uint64 gpu, u32 pitch, u32 bpp)
{
    return !(gpu & 0xFF) && pitch && !(pitch % (8 * bpp)) && pitch / bpp <= 16384 &&
           (bpp == 1 || bpp == 2 || bpp == 4);
}

static BOOL fill_ps(struct radeon_device *rdev, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                    uint32 x, uint32 y, uint32 w, uint32 h, uint32 value, uint8 rop3)
{
    if (!R.draw || !w || !h || x + w > 16384 || y + h > 16384 ||
        !surface_ok(dst_gpu, pitch, bpp))
        return FALSE;
    uint64 wlo, whi;
    rect_range(dst_gpu, pitch, bpp, x, y, w, h, &wlo, &whi);
    if (!begin_op_r(rdev, 0, 0, wlo, whi))
        return FALSE;
    uint64 te = radeon_ticks();
    emit_cb(dst_gpu, pitch, bpp, y + h, rop3, false);
    emit_rect(x, y, w, h);
    emit_ps(SH_PS_FILL, RSRC1_PS, 1);
    set_sh(mmSPI_SHADER_PGM_LO_PS + 4, 1);
    ring_write(value);
    emit_draw();
    R.st.t_emit += radeon_ticks() - te;
    return draw_finish(rdev, "fill");
}

static BOOL copy_ps(struct radeon_device *rdev, uint64 src_gpu, uint32 src_pitch,
                    uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                    uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h,
                    uint8 rop3)
{
    if (!R.draw || !w || !h || dx + w > 16384 || dy + h > 16384 ||
        sx + w > 16384 || sy + h > 16384 || !surface_ok(dst_gpu, dst_pitch, bpp) ||
        !src_pitch || src_pitch > 0xFFFFF || (src_gpu & 3))
        return FALSE;
    {
        uint64 rlo, rhi, wlo, whi;
        rect_range(src_gpu, src_pitch, bpp, sx, sy, w, h, &rlo, &rhi);
        rect_range(dst_gpu, dst_pitch, bpp, dx, dy, w, h, &wlo, &whi);
        if (!begin_op_r(rdev, rlo, rhi, wlo, whi))
            return FALSE;
    }
    uint64 te = radeon_ticks();
    u32 code = bpp == 4 ? SH_PS_COPY4 : bpp == 2 ? SH_PS_COPY2 : SH_PS_COPY1;
    emit_cb(dst_gpu, dst_pitch, bpp, dy + h, rop3, false);
    emit_rect(dx, dy, w, h);
    emit_ps(code, RSRC1_PS, 7);
    set_sh(mmSPI_SHADER_PGM_LO_PS + 4, 7);
    /* V#: base, stride 0, all records, DST_SEL XYZW, NUM_FORMAT UINT,
     * DATA_FORMAT 32 (untyped loads need a valid data format) */
    ring_write((u32)src_gpu);
    ring_write((u32)(src_gpu >> 32) & 0xFFFF);
    ring_write(0xFFFFFFFF);
    ring_write(4 | (5 << 3) | (6 << 6) | (7 << 9) | (4 << 12) | (4 << 15));
    ring_write(sx - dx);
    ring_write(sy - dy);
    ring_write(src_pitch);
    emit_draw();
    R.st.t_emit += radeon_ticks() - te;
    return draw_finish(rdev, "copy");
}

/* ---- compute fill / copy (0.45) ----------------------------------- */
static void emit_dispatch(u32 code, u32 rsrc1, u32 n_user, u32 groups_x, u32 groups_y)
{
    set_sh(mmCOMPUTE_PGM_LO, 2);
    ring_write((u32)((R.sh_gpu + code) >> 8));
    ring_write((u32)((R.sh_gpu + code) >> 40));
    set_sh(mmCOMPUTE_PGM_RSRC1, 2);
    ring_write(rsrc1);
    ring_write(RSRC2_CS(n_user));
    (void)n_user;
    ring_write(PACKET3_COMPUTE(PACKET3_DISPATCH_DIRECT, 3));
    ring_write(groups_x);
    ring_write(groups_y);
    ring_write(1);
    ring_write(1 | (1 << 2));               /* COMPUTE_SHADER_EN, FORCE_START_AT_000 */
}

/* raw dword V#: stride 0, all records, NUM_FORMAT UINT, DATA_FORMAT 32 */
static void ring_vbuf(uint64 base)
{
    ring_write((u32)base);
    ring_write((u32)(base >> 32) & 0xFFFF);
    ring_write(0xFFFFFFFF);
    ring_write(4 | (5 << 3) | (6 << 6) | (7 << 9) | (4 << 12) | (4 << 15));
}

/* whole dwords only: row start and width multiples of 4 bytes */
static bool cs_fits(uint64 base, u32 pitch, u32 bpp, u32 x, u32 w)
{
    return !((base + (uint64)x * bpp) & 3) && !((w * bpp) & 3) && !(pitch & 3) &&
           (w * bpp) / 4 <= 0xFFFFFF;
}

static u32 size_class(u32 w, u32 h)
{
    u32 a = w * h;
    return a <= 64 * 64 ? 1 : a <= 256 * 256 ? 2 : 4;
}

static BOOL fill_cs(struct radeon_device *rdev, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                    uint32 x, uint32 y, uint32 w, uint32 h, uint32 value)
{
    uint64 wlo, whi;
    if (!R.draw || !w || !h || h > 0xFFFF || !pitch || pitch > 0xFFFFF ||
        !cs_fits(dst_gpu, pitch, bpp, x, w))
        return FALSE;
    rect_range(dst_gpu, pitch, bpp, x, y, w, h, &wlo, &whi);
    if (!begin_op_x(rdev, 0, 0, wlo, whi, true))
        return FALSE;
    uint64 te = radeon_ticks();
    u32 dwords = w * bpp / 4;
    u32 pat = bpp == 4 ? value : bpp == 2 ? (value & 0xFFFF) * 0x00010001u
                                          : (value & 0xFF) * 0x01010101u;
    set_sh(mmCOMPUTE_USER_DATA_0, 8);
    ring_vbuf(dst_gpu);
    ring_write(pitch);
    ring_write(y * pitch + x * bpp);
    ring_write(dwords);
    ring_write(pat);
    emit_dispatch(SH_CS_FILL, RSRC1_CSF, 8, (dwords + 63) / 64, h);
    R.st.t_emit += radeon_ticks() - te;
    R.st.cs_ops++;
    return draw_finish(rdev, "compute fill");
}

static BOOL copy_cs(struct radeon_device *rdev, uint64 src_gpu, uint32 src_pitch,
                    uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                    uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h)
{
    uint64 rlo, rhi, wlo, whi;
    if (!R.draw || !w || !h || h > 0xFFFF || !src_pitch || !dst_pitch ||
        src_pitch > 0xFFFFF || dst_pitch > 0xFFFFF ||
        !cs_fits(src_gpu, src_pitch, bpp, sx, w) || !cs_fits(dst_gpu, dst_pitch, bpp, dx, w))
        return FALSE;
    rect_range(src_gpu, src_pitch, bpp, sx, sy, w, h, &rlo, &rhi);
    rect_range(dst_gpu, dst_pitch, bpp, dx, dy, w, h, &wlo, &whi);
    if (rlo < whi && wlo < rhi)
        return FALSE;                       /* overlapping: no order inside a dispatch */
    if (!begin_op_x(rdev, rlo, rhi, wlo, whi, true))
        return FALSE;
    uint64 te = radeon_ticks();
    u32 dwords = w * bpp / 4;
    set_sh(mmCOMPUTE_USER_DATA_0, 13);
    ring_vbuf(dst_gpu);
    ring_vbuf(src_gpu);
    ring_write(dst_pitch);
    ring_write(src_pitch);
    ring_write(dy * dst_pitch + dx * bpp);
    ring_write(sy * src_pitch + sx * bpp);
    ring_write(dwords);
    emit_dispatch(SH_CS_COPY, RSRC1_CSC, 13, (dwords + 63) / 64, h);
    R.st.t_emit += radeon_ticks() - te;
    R.st.cs_ops++;
    return draw_finish(rdev, "compute copy");
}

/* Fill / copy: compute where it was verified and measured faster for this
 * size (plain copies of whole dwords), otherwise the pixel shader. */
BOOL radeon_si_gfx_fill(struct RadeonState *rs, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                        uint32 x, uint32 y, uint32 w, uint32 h, uint32 value, uint8 rop3)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs != rs || !w || !h || (R.bad_bpp & bpp))
        return FALSE;
    if (rop3 == 0xCC && R.cs_fill_ok &&
        (R.force_path == 2 || (R.force_path == 0 && (R.cs_fill_cls & size_class(w, h)))) &&
        fill_cs(rdev, dst_gpu, pitch, bpp, x, y, w, h, value))
        return TRUE;
    if (R.force_path == 2)
        return FALSE;
    return fill_ps(rdev, dst_gpu, pitch, bpp, x, y, w, h, value, rop3);
}

BOOL radeon_si_gfx_copy(struct RadeonState *rs, uint64 src_gpu, uint32 src_pitch,
                        uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                        uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h,
                        uint8 rop3)
{
    struct radeon_device *rdev = &g_si;
    if (rdev->rs != rs || !w || !h || (R.bad_bpp & bpp))
        return FALSE;
    if (rop3 == 0xCC && R.cs_copy_ok &&
        (R.force_path == 2 || (R.force_path == 0 && (R.cs_copy_cls & size_class(w, h)))) &&
        copy_cs(rdev, src_gpu, src_pitch, dst_gpu, dst_pitch, bpp, sx, sy, dx, dy, w, h))
        return TRUE;
    if (R.force_path == 2)
        return FALSE;
    return copy_ps(rdev, src_gpu, src_pitch, dst_gpu, dst_pitch, bpp, sx, sy, dx, dy, w, h, rop3);
}

/* Copy with the CP's DMA engine (PM4 CP_DMA, what RadeonHD.chip does for
 * BlitRect): one packet per row (one for the whole block when rows are
 * contiguous), the last with CP_SYNC so the command processor goes on
 * when the data has arrived.  Raw bytes, no swap.  Rows of overlapping
 * rectangles in one surface go in the order that never overwrites a
 * source row still to be read; a horizontal shift (same rows, so a row
 * overlaps itself) is refused. */
BOOL radeon_si_gfx_cpcopy(struct RadeonState *rs, uint64 src_gpu, uint32 src_pitch,
                          uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                          uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs || !w || !h || !src_pitch || !dst_pitch ||
        (bpp != 1 && bpp != 2 && bpp != 4) || dx + w > 16384 || dy + h > 16384 ||
        sx + w > 16384 || sy + h > 16384 || src_pitch > 0xFFFFF || dst_pitch > 0xFFFFF)
        return FALSE;
    u32 rb = w * bpp;
    bool same = src_gpu == dst_gpu && src_pitch == dst_pitch;
    bool overlap = same && sx < dx + w && dx < sx + w && sy < dy + h && dy < sy + h &&
                   !(sx == dx && sy == dy);
    if (overlap && dy == sy)
        return FALSE;
    if (same && sx == dx && sy == dy)
        return TRUE;                        /* nothing to move */
    bool down = overlap && dy > sy;
    bool block = !overlap && rb == src_pitch && rb == dst_pitch;
    u32 npk = block ? (rb * h + 0xFFFFF) / 0x100000 : h;
    uint64 s0 = src_gpu + (uint64)sy * src_pitch + (uint64)sx * bpp;
    uint64 d0 = dst_gpu + (uint64)dy * dst_pitch + (uint64)dx * bpp;
    u32 i;
    if ((s0 | d0 | rb | src_pitch | dst_pitch) & 3)
        return FALSE;                       /* whole dwords only (0.45: what the pitch series checks) */

    /* 0.49: range-based like the other paths.  The DMA engine writes past
     * the colour/texture caches, so its destination is kept like a
     * dispatch's (cw list): whatever touches it next gets a barrier with
     * the cache invalidate; a barrier is emitted here only when the source
     * was written or the destination is read/written by earlier draws. */
    uint64 rlo, rhi, wlo, whi;
    rect_range(src_gpu, src_pitch, bpp, sx, sy, w, h, &rlo, &rhi);
    rect_range(dst_gpu, dst_pitch, bpp, dx, dy, w, h, &wlo, &whi);
    bool csb = R.cs_since_barrier, csf = R.cs_since_fence;
    u32 nb = R.st.barrier_emit;
    if (!begin_op_x(rdev, rlo, rhi, wlo, whi, true))
        return FALSE;
    /* no shader ran: no CS_PARTIAL_FLUSH / TC writeback needed for it
     * (CP_SYNC on the last packet holds the CP until the data is there) */
    R.cs_since_barrier = R.st.barrier_emit != nb ? false : csb;
    R.cs_since_fence = csf;
    uint64 te = radeon_ticks();
    for (i = 0; i < npk; i++) {
        uint64 sa, da;
        u32 n, last = i + 1 == npk;
        if (i && !(i & 31) && !ring_room(rdev))
            return FALSE;
        if (block) {
            sa = s0 + (uint64)i * 0x100000;
            da = d0 + (uint64)i * 0x100000;
            n = rb * h - i * 0x100000;
            if (n > 0x100000) n = 0x100000;
        } else {
            u32 r = down ? h - 1 - i : i;
            sa = s0 + (uint64)r * src_pitch;
            da = d0 + (uint64)r * dst_pitch;
            n = rb;
        }
        ring_write(PACKET3(PACKET3_CP_DMA, 4));
        ring_write((u32)sa);
        ring_write(((u32)(sa >> 32) & 0xFF) | (last ? PACKET3_CP_DMA_CP_SYNC : 0));
        ring_write((u32)da);
        ring_write((u32)(da >> 32) & 0xFF);
        ring_write(n);
    }
    R.st.t_emit += radeon_ticks() - te;
    return draw_finish(rdev, "cpcopy");
}

BOOL radeon_si_gfx_mono(struct RadeonState *rs, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                        uint32 x, uint32 y, uint32 w, uint32 h,
                        uint64 bits_gpu, uint32 stride, int32 xoff, int32 yoff,
                        uint32 xmask, uint32 ymask, BOOL invert, BOOL jam2,
                        uint32 fg, uint32 bg, uint8 rop3)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs || !w || !h || x + w > 16384 || y + h > 16384 ||
        !surface_ok(dst_gpu, pitch, bpp) || !stride || stride > 0xFFFFF || !begin_op(rdev, true))
        return FALSE;
    uint64 te = radeon_ticks();
    u32 code = jam2 ? SH_PS_MONOS : SH_PS_MONOK;
    emit_cb(dst_gpu, pitch, bpp, y + h, rop3, !jam2);
    emit_rect(x, y, w, h);
    emit_ps(code, RSRC1_PS8, 12);
    set_sh(mmSPI_SHADER_PGM_LO_PS + 4, 12);
    ring_write((u32)bits_gpu);
    ring_write((u32)(bits_gpu >> 32) & 0xFFFF);
    ring_write(0xFFFFFFFF);
    ring_write(4 | (5 << 3) | (6 << 6) | (7 << 9) | (4 << 12) | (4 << 15));
    ring_write((u32)xoff);
    ring_write((u32)yoff);
    ring_write(xmask);
    ring_write(ymask);
    ring_write(stride);
    ring_write(invert ? 1 : 0);
    ring_write(fg);
    ring_write(bg);
    emit_draw();
    R.st.t_emit += radeon_ticks() - te;
    return draw_finish(rdev, "mono");
}


/* 0.59: COMPFLAG_IgnoreDestAlpha -- the destination alpha is neither read
 * (Da = 1) nor written.  MACE colours its text this way: Src with a solid
 * colour into the text bitmap, the coverage in the alpha channel stays.
 * Up to 0.58 the alpha was written (Src: 1.0) -- the text became opaque
 * bars.  CB_TARGET_MASK takes the components as the shader exports them
 * (R, G, B, A), independent of COMP_SWAP. */
static void keep_alpha_begin(void)
{
    if (R.comp_keep_a) {
        set_ctx(mmCB_TARGET_MASK, 1);
        ring_write(0x7);
    }
}

static void keep_alpha_end(void)
{
    if (R.comp_keep_a) {
        set_ctx(mmCB_TARGET_MASK, 1);
        ring_write(0xF);
    }
}

BOOL radeon_si_gfx_composite_keep_alpha(struct RadeonState *rs, BOOL keep)
{
    if (g_si.rs != rs)
        return FALSE;
    R.comp_keep_a = keep && R.comp_keep_ok;
    return !keep || R.comp_keep_ok;
}

BOOL radeon_si_gfx_composite_ok(struct RadeonState *rs)
{
    return R.draw && R.comp_ok && g_si.rs == rs;
}

BOOL radeon_si_gfx_composite_mask_ok(struct RadeonState *rs)
{
    return R.draw && R.comp_mask_ok && g_si.rs == rs;
}

BOOL radeon_si_gfx_compt_ok(struct RadeonState *rs)
{
    return R.draw && R.comp_t_ok && g_si.rs == rs;
}

/* Porter-Duff operators (enPDOperator) as blend factors of the colour block:
 * { source factor, destination factor }; BLEND_ZERO 0, ONE 1, SRC_ALPHA 4,
 * ONE_MINUS_SRC_ALPHA 5, DST_ALPHA 6, ONE_MINUS_DST_ALPHA 7, applied by
 * the shader to premultiplied source and destination colour. */
static const uint8 pd_factors[15][2] = {
    {0,0}, {1,0}, {0,1}, {1,5}, {7,1}, {6,0}, {0,4}, {7,0},
    {0,5}, {6,5}, {7,4}, {7,5}, {1,1}, {1,1}, {1,1}
};

/* factor type -> codes k0, kA, kD (0 = 0, 1 = +1, 2 = -1) of
 * factor = k0 + kA * Sa + kD * Da */
static u32 pd_factor_code(u32 t)
{
    switch (t) {
    case 1:  return 1;                      /* ONE */
    case 4:  return 1 << 2;                 /* SRC_ALPHA */
    case 5:  return 1 | (2 << 2);           /* ONE_MINUS_SRC_ALPHA */
    case 6:  return 1 << 4;                 /* DST_ALPHA */
    case 7:  return 1 | (2 << 4);           /* ONE_MINUS_DST_ALPHA */
    default: return 0;                      /* ZERO */
    }
}

/* destination formats: COMP_SWAP of the 8_8_8_8 colour buffer for the byte
 * order in card memory (0 R,G,B,A  1 B,G,R,A  2 A,B,G,R  3 A,R,G,B) */
BOOL radeon_si_gfx_composite(struct RadeonState *rs, uint32 op,
                             uint64 src_gpu, uint32 src_pitch, const uint8 *src_sel,
                             uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                             uint32 dx, uint32 dy, uint32 w, uint32 h,
                             float stepx, float stepy, float offx, float offy,
                             uint32 sx0, uint32 sx1, uint32 sy0, uint32 sy1,
                             float ka, float kb, BOOL bilinear, BOOL dst_alpha)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || !R.comp_ok || rdev->rs != rs || op > 14 || !w || !h || dx + w > 16384 || dy + h > 16384 ||
        !surface_ok(dst_gpu, dst_pitch, 4) || !src_pitch || src_pitch > 0xFFFFF ||
        (src_gpu & 3) || sx1 >= 16384 || sy1 >= 16384 || sx0 > sx1 || sy0 > sy1 ||
        (src_pitch & 3) || (dst_pitch & 3) || dst_pitch / 4 > 0xFFFF ||
        (bilinear && (kb != 0.0f || !R.comp_bil_ok)))
        return FALSE;
    {
        /* reads the source rectangle and the destination; the source
         * range is widened to cover the destination too (one read range) */
        uint64 slo, shi, dlo, dhi;
        rect_range(src_gpu, src_pitch, 4, sx0, sy0, sx1 - sx0 + 1, sy1 - sy0 + 1, &slo, &shi);
        rect_range(dst_gpu, dst_pitch, 4, dx, dy, w, h, &dlo, &dhi);
        if (!begin_op_r(rdev, slo < dlo ? slo : dlo, shi > dhi ? shi : dhi, dlo, dhi))
            return FALSE;
    }
    uint64 te = radeon_ticks();
    u32 rows = (dy + h + 63) & ~63u;
    u32 pitch_px = dst_pitch / 4;
    u32 slice = (pitch_px * rows) / 64 - 1;
    u32 base = (u32)(dst_gpu >> 8);

    R.cb_ok = false;                        /* the colour buffer differs from the plain 2D one */
    set_ctx(mmDB_SHADER_CONTROL, 1);
    ring_write(0);
    set_ctx(mmCB_COLOR0_BASE, 6);
    ring_write(base);
    ring_write(pitch_px / 8 - 1);
    ring_write(slice);
    ring_write(0);
    /* INFO: COLOR_8_8_8_8, UNORM, COMP_SWAP, BLEND_CLAMP, blending on */
    ring_write((10 << 2) | (0 << 8) | ((dst_swap & 3) << 11) | (1 << 15));
    ring_write(8 | (8 << 5));
    set_ctx(mmCB_COLOR0_CMASK, 4);
    ring_write(base); ring_write(0); ring_write(base); ring_write(slice);
    set_ctx(mmCB_COLOR_CONTROL, 1);
    ring_write((1 << 4) | (0xCCu << 16));
    set_ctx(mmSPI_SHADER_COL_FORMAT, 1);
    ring_write(9);                          /* SPI_SHADER_32_ABGR (4 would be FP16_ABGR): four floats */
    set_ctx(mmCB_BLEND0_CONTROL, 1);
    ring_write(1 | (1u << 29) | (1u << 30) | (1 << 16));  /* plain write: ONE, ZERO; the shader blends */
    keep_alpha_begin();

    /* the shader reads the destination through the texture cache: drop
     * whatever it cached for the surface (the barrier in begin_op came
     * before this colour buffer was programmed) */
    ring_write(PACKET3(PACKET3_SURFACE_SYNC, 3));
    ring_write(PACKET3_CB_ACTION_ENA | PACKET3_CB0_DEST_BASE_ENA | PACKET3_TCL1_ACTION_ENA | PACKET3_TC_ACTION_ENA);
    ring_write(0xFFFFFFFF);
    ring_write(0);
    ring_write(0x0000000A);
    emit_rect(dx, dy, w, h);
    emit_ps(bilinear ? SH_PS_COMPB : SH_PS_COMP, bilinear ? RSRC1_PSCB : RSRC1_PSC, 16);
    set_sh(mmSPI_SHADER_PGM_LO_PS + 4, 16);
    /* V#: 8_8_8_8 UNORM; DST_SEL picks the bytes holding R, G, B, A */
    ring_write((u32)src_gpu);
    ring_write((u32)(src_gpu >> 32) & 0xFFFF);
    ring_write(0xFFFFFFFF);
    ring_write((4 + src_sel[0]) | ((4 + src_sel[1]) << 3) | ((4 + src_sel[2]) << 6) |
               ((4 + src_sel[3]) << 9) | (0 << 12) | (10 << 15));
    ring_write(src_pitch);
    ring_write(f32_bits(stepx));
    ring_write(f32_bits(stepy));
    ring_write(f32_bits(offx));
    ring_write(f32_bits(offy));
    ring_write(sx0 | (sx1 << 16)); ring_write(sy0 | (sy1 << 16));
    ring_write(f32_bits(ka));
    ring_write(f32_bits(kb));
    {
        /* destination V# swizzle: byte index of R,G,B,A in card memory;
         * without destination alpha the A channel reads as constant 1 */
        static const uint8 dsel[4][4] = { {0,1,2,3}, {2,1,0,3}, {3,2,1,0}, {1,2,3,0} };
        const uint8 *ds = dsel[dst_swap & 3];
        u32 sel = (4 + ds[0]) | ((4 + ds[1]) << 3) | ((4 + ds[2]) << 6) |
                  ((dst_alpha ? 4 + ds[3] : 1) << 9);
        u32 codes = pd_factor_code(pd_factors[op][0]) | (pd_factor_code(pd_factors[op][1]) << 6);
        u32 comb = op == 13 ? 3 : op == 14 ? 2 : 0;
        ring_write((u32)dst_gpu);
        ring_write(((u32)(dst_gpu >> 32) & 0xFF) | (sel << 8) | (codes << 20));
        ring_write((dst_pitch / 4) | (comb << 16));
    }
    emit_draw();

    set_ctx(mmCB_BLEND0_CONTROL, 1);        /* back to the plain 2D state */
    ring_write(0);
    set_ctx(mmSPI_SHADER_COL_FORMAT, 1);
    ring_write(1);
    keep_alpha_end();
    R.st.t_emit += radeon_ticks() - te;
    return draw_finish(rdev, "composite");
}

/* Composite with the parameter block (0.49): source alpha mask, solid
 * source colour, colour-1 modulation.  blk: the 36 words (host order),
 * copied little-endian to blk_cpu (staging area, GPU address blk_gpu).
 * The block's destination words (13..15) and the colour-buffer state come
 * from the same values radeon_si_gfx_composite uses. */
BOOL radeon_si_gfx_composite_m(struct RadeonState *rs, uint32 op, const uint32 *blk,
                               volatile uint32 *blk_cpu, uint64 blk_gpu,
                               uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                               uint32 dx, uint32 dy, uint32 w, uint32 h)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || !R.comp_ok || rdev->rs != rs || op > 14 || !w || !h ||
        dx + w > 16384 || dy + h > 16384 || !surface_ok(dst_gpu, dst_pitch, 4) ||
        (dst_pitch & 3) || dst_pitch / 4 > 0xFFFF || (blk_gpu & 0xFF))
        return FALSE;
    for (int i = 0; i < 36; i++)
        blk_cpu[i] = bswap32(blk[i]);
    ppc_sync();
    (void)blk_cpu[35];                      /* posted writes: in VRAM before the GPU reads */
    R.need_barrier = true;                  /* the CPU wrote the block: scalar cache */
    if (!begin_op(rdev, true))
        return FALSE;
    uint64 te = radeon_ticks();
    u32 rows = (dy + h + 63) & ~63u;
    u32 pitch_px = dst_pitch / 4;
    u32 slice = (pitch_px * rows) / 64 - 1;
    u32 base = (u32)(dst_gpu >> 8);

    R.cb_ok = false;
    set_ctx(mmDB_SHADER_CONTROL, 1);
    ring_write(0);
    set_ctx(mmCB_COLOR0_BASE, 6);
    ring_write(base);
    ring_write(pitch_px / 8 - 1);
    ring_write(slice);
    ring_write(0);
    ring_write((10 << 2) | (0 << 8) | ((dst_swap & 3) << 11) | (1 << 15));
    ring_write(8 | (8 << 5));
    set_ctx(mmCB_COLOR0_CMASK, 4);
    ring_write(base); ring_write(0); ring_write(base); ring_write(slice);
    set_ctx(mmCB_COLOR_CONTROL, 1);
    ring_write((1 << 4) | (0xCCu << 16));
    set_ctx(mmSPI_SHADER_COL_FORMAT, 1);
    ring_write(9);
    set_ctx(mmCB_BLEND0_CONTROL, 1);
    ring_write(1 | (1u << 29) | (1u << 30) | (1 << 16));
    keep_alpha_begin();
    ring_write(PACKET3(PACKET3_SURFACE_SYNC, 3));
    ring_write(PACKET3_CB_ACTION_ENA | PACKET3_CB0_DEST_BASE_ENA | PACKET3_TCL1_ACTION_ENA | PACKET3_TC_ACTION_ENA);
    ring_write(0xFFFFFFFF);
    ring_write(0);
    ring_write(0x0000000A);
    emit_rect(dx, dy, w, h);
    emit_ps(SH_PS_COMPM, RSRC1_PSCM, 2);
    set_sh(mmSPI_SHADER_PGM_LO_PS + 4, 2);
    ring_write((u32)blk_gpu);
    ring_write((u32)(blk_gpu >> 32) & 0xFFFF);
    emit_draw();
    set_ctx(mmCB_BLEND0_CONTROL, 1);
    ring_write(0);
    set_ctx(mmSPI_SHADER_COL_FORMAT, 1);
    ring_write(1);
    keep_alpha_end();
    R.st.t_emit += radeon_ticks() - te;
    return draw_finish(rdev, "composite (mask/colour)");
}

/* 0.58: the 48 words of a composite_t parameter block (host order; see
 * tools/shaders/gen_composite_t.py for the layout) */
void radeon_si_gfx_compt_words(uint32 *wd, const struct radeon_compt *c)
{
    static const uint8 dsel[4][4] = { {0,1,2,3}, {2,1,0,3}, {3,2,1,0}, {1,2,3,0} };
    const uint8 *ds = dsel[c->dst_swap & 3];
    u32 op = c->op % 15;
    u32 sel = (4 + ds[0]) | ((4 + ds[1]) << 3) | ((4 + ds[2]) << 6) |
              ((c->dst_alpha ? 4 + ds[3] : 1) << 9);
    u32 codes = pd_factor_code(pd_factors[op][0]) | (pd_factor_code(pd_factors[op][1]) << 6);
    u32 comb = op == 13 ? 3 : op == 14 ? 2 : 0;
    int i;
    wd[0] = (u32)c->src_gpu;
    wd[1] = (u32)(c->src_gpu >> 32) & 0xFFFF;
    wd[2] = c->src_none ? 0 : 0xFFFFFFFF;
    wd[3] = (4 + c->src_sel[0]) | ((4 + c->src_sel[1]) << 3) | ((4 + c->src_sel[2]) << 6) |
            ((4 + c->src_sel[3]) << 9) | (10 << 15);
    wd[4] = (u32)c->mask_gpu;
    wd[5] = (u32)(c->mask_gpu >> 32) & 0xFFFF;
    wd[6] = c->mask ? 0xFFFFFFFF : 0;
    wd[7] = c->mask ? c->mask_w3 : ((4 << 9) | (1 << 15));
    wd[8] = c->src_pitch;
    for (i = 0; i < 6; i++)
        wd[9 + i] = f32_bits(c->m[i]);
    wd[15] = c->sx0 | (c->sx1 << 16);
    wd[16] = c->sy0 | (c->sy1 << 16);
    wd[17] = f32_bits(c->ka);
    wd[18] = f32_bits(c->kb);
    wd[19] = (u32)c->dst_gpu;
    wd[20] = ((u32)(c->dst_gpu >> 32) & 0xFF) | (sel << 8) | (codes << 20);
    wd[21] = (c->dst_pitch / 4) | (comb << 16);
    wd[22] = c->mask ? c->mask_pitch : 0;
    wd[23] = (c->mask ? (c->mask_bpp & 0xFF) : 1) | (c->bilinear ? 0x100 : 0) |
             (c->edges ? 0x200 : 0) | ((c->incl & 7) << 10);
    wd[24] = (u32)c->mdx;
    wd[25] = (u32)c->mdy;
    wd[26] = c->mask ? c->mask_lc : 0;
    wd[27] = c->mask ? c->mask_lr : 0;
    for (i = 0; i < 4; i++) {
        wd[28 + i] = f32_bits(c->mul[i]);
        wd[32 + i] = f32_bits(c->add[i]);
    }
    wd[36] = f32_bits(c->mask ? c->km : 0.0f);
    wd[37] = f32_bits(c->kd);
    wd[38] = f32_bits(c->kdb);
    for (i = 0; i < 9; i++)
        wd[39 + i] = f32_bits(c->edges ? c->e[i] : (i % 3 == 2 ? 1.0f : 0.0f));
}

/* Affine source mapping and edge functions of a triangle: v = 3 x (x, y,
 * s, t), destination pixels and source texels.  Inside: a * px + b * py +
 * c > 0 at the pixel centre, >= 0 on a left or top edge (top-left rule,
 * so two triangles sharing an edge cover each pixel once; edges of the
 * neighbour come out exactly negated).  FALSE: degenerate (no area). */
BOOL radeon_si_gfx_compt_tri(struct radeon_compt *c, const float *v)
{
    double x0 = v[0], y0 = v[1], s0 = v[2], t0 = v[3];
    double x1 = v[4], y1 = v[5], s1 = v[6], t1 = v[7];
    double x2 = v[8], y2 = v[9], s2 = v[10], t2 = v[11];
    double D = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (!(D > 1e-9 || D < -1e-9))
        return FALSE;
    double A = ((s1 - s0) * (y2 - y0) - (s2 - s0) * (y1 - y0)) / D;
    double B = ((s2 - s0) * (x1 - x0) - (s1 - s0) * (x2 - x0)) / D;
    c->m[0] = (float)A; c->m[1] = (float)B; c->m[2] = (float)(s0 - A * x0 - B * y0);
    A = ((t1 - t0) * (y2 - y0) - (t2 - t0) * (y1 - y0)) / D;
    B = ((t2 - t0) * (x1 - x0) - (t1 - t0) * (x2 - x0)) / D;
    c->m[3] = (float)A; c->m[4] = (float)B; c->m[5] = (float)(t0 - A * x0 - B * y0);
    {
        double sg = D > 0 ? 1.0 : -1.0;
        const double px[3] = { x0, x1, x2 }, py[3] = { y0, y1, y2 };
        c->incl = 0;
        for (int k = 0; k < 3; k++) {
            double ax = px[k], ay = py[k], bx = px[(k + 1) % 3], by = py[(k + 1) % 3];
            double a = sg * (ay - by), b = sg * (bx - ax), cc = sg * (ax * by - bx * ay);
            c->e[3 * k] = (float)a; c->e[3 * k + 1] = (float)b; c->e[3 * k + 2] = (float)cc;
            if (a > 0 || (a == 0 && b > 0))
                c->incl |= 1u << k;
        }
    }
    c->edges = TRUE;
    return TRUE;
}

/* the CPU has written parameter blocks into card memory: posted writes
 * done before the GPU reads them, scalar cache invalidated at the next draw */
void radeon_si_gfx_compt_written(struct RadeonState *rs, volatile uint32 *last_word)
{
    (void)rs;
    ppc_sync();
    if (last_word)
        (void)*last_word;
    R.need_barrier = true;
}

/* One composite_t draw: the block at blk_gpu (already written), the
 * destination rectangle (dx, dy, w, h); kill: the block has the edge test.
 * src_lo/src_hi: card memory the source (and mask) may be read from. */
BOOL radeon_si_gfx_composite_t(struct RadeonState *rs, uint64 blk_gpu, BOOL kill,
                               uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                               uint32 dx, uint32 dy, uint32 w, uint32 h,
                               uint64 src_lo, uint64 src_hi)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || !R.comp_t_ok || rdev->rs != rs || !w || !h ||
        dx + w > 16384 || dy + h > 16384 || !surface_ok(dst_gpu, dst_pitch, 4) ||
        (dst_pitch & 3) || dst_pitch / 4 > 0xFFFF || (blk_gpu & 0xFF))
        return FALSE;
    {
        uint64 dlo, dhi;
        rect_range(dst_gpu, dst_pitch, 4, dx, dy, w, h, &dlo, &dhi);
        if (src_hi <= src_lo) { src_lo = dlo; src_hi = dhi; }
        if (!begin_op_r(rdev, src_lo < dlo ? src_lo : dlo, src_hi > dhi ? src_hi : dhi, dlo, dhi))
            return FALSE;
    }
    uint64 te = radeon_ticks();
    u32 rows = (dy + h + 63) & ~63u;
    u32 pitch_px = dst_pitch / 4;
    u32 slice = (pitch_px * rows) / 64 - 1;
    u32 base = (u32)(dst_gpu >> 8);

    R.cb_ok = false;
    set_ctx(mmDB_SHADER_CONTROL, 1);
    ring_write(kill ? mmDB_SHADER_CONTROL_KILL : 0);
    set_ctx(mmCB_COLOR0_BASE, 6);
    ring_write(base);
    ring_write(pitch_px / 8 - 1);
    ring_write(slice);
    ring_write(0);
    ring_write((10 << 2) | (0 << 8) | ((dst_swap & 3) << 11) | (1 << 15));
    ring_write(8 | (8 << 5));
    set_ctx(mmCB_COLOR0_CMASK, 4);
    ring_write(base); ring_write(0); ring_write(base); ring_write(slice);
    set_ctx(mmCB_COLOR_CONTROL, 1);
    ring_write((1 << 4) | (0xCCu << 16));
    set_ctx(mmSPI_SHADER_COL_FORMAT, 1);
    ring_write(9);
    set_ctx(mmCB_BLEND0_CONTROL, 1);
    ring_write(1 | (1u << 29) | (1u << 30) | (1 << 16));
    keep_alpha_begin();
    ring_write(PACKET3(PACKET3_SURFACE_SYNC, 3));
    ring_write(PACKET3_CB_ACTION_ENA | PACKET3_CB0_DEST_BASE_ENA | PACKET3_TCL1_ACTION_ENA | PACKET3_TC_ACTION_ENA);
    ring_write(0xFFFFFFFF);
    ring_write(0);
    ring_write(0x0000000A);
    emit_rect(dx, dy, w, h);
    emit_ps(SH_PS_COMPT, RSRC1_PSCT, 2);
    set_sh(mmSPI_SHADER_PGM_LO_PS + 4, 2);
    ring_write((u32)blk_gpu);
    ring_write((u32)(blk_gpu >> 32) & 0xFFFF);
    emit_draw();
    set_ctx(mmCB_BLEND0_CONTROL, 1);
    ring_write(0);
    set_ctx(mmSPI_SHADER_COL_FORMAT, 1);
    ring_write(1);
    keep_alpha_end();
    if (kill) {
        set_ctx(mmDB_SHADER_CONTROL, 1);
        ring_write(0);
    }
    R.st.t_emit += radeon_ticks() - te;
    return draw_finish(rdev, "composite (general)");
}

/* the user-SGPR words 0..15 of radeon_si_gfx_composite for a parameter
 * block (same packing) */
void radeon_si_gfx_composite_words(uint32 *wd, uint32 op,
                                   uint64 src_gpu, uint32 src_pitch, const uint8 *src_sel,
                                   BOOL src_none,
                                   uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                                   float stepx, float stepy, float offx, float offy,
                                   uint32 sx0, uint32 sx1, uint32 sy0, uint32 sy1,
                                   float ka, float kb, BOOL dst_alpha)
{
    static const uint8 dsel[4][4] = { {0,1,2,3}, {2,1,0,3}, {3,2,1,0}, {1,2,3,0} };
    const uint8 *ds = dsel[dst_swap & 3];
    u32 sel = (4 + ds[0]) | ((4 + ds[1]) << 3) | ((4 + ds[2]) << 6) |
              ((dst_alpha ? 4 + ds[3] : 1) << 9);
    u32 codes = pd_factor_code(pd_factors[op % 15][0]) | (pd_factor_code(pd_factors[op % 15][1]) << 6);
    u32 comb = op == 13 ? 3 : op == 14 ? 2 : 0;
    wd[0] = (u32)src_gpu;
    wd[1] = (u32)(src_gpu >> 32) & 0xFFFF;
    wd[2] = src_none ? 0 : 0xFFFFFFFF;      /* no source: every load returns 0 */
    wd[3] = (4 + src_sel[0]) | ((4 + src_sel[1]) << 3) | ((4 + src_sel[2]) << 6) |
            ((4 + src_sel[3]) << 9) | (0 << 12) | (10 << 15);
    wd[4] = src_pitch;
    wd[5] = f32_bits(stepx);  wd[6] = f32_bits(stepy);
    wd[7] = f32_bits(offx);   wd[8] = f32_bits(offy);
    wd[9] = sx0 | (sx1 << 16); wd[10] = sy0 | (sy1 << 16);
    wd[11] = f32_bits(ka);    wd[12] = f32_bits(kb);
    wd[13] = (u32)dst_gpu;
    wd[14] = ((u32)(dst_gpu >> 32) & 0xFF) | (sel << 8) | (codes << 20);
    wd[15] = (dst_pitch / 4) | (comb << 16);
}

/* Self-test in the test block: fill, check every byte, copy, check. */

/* Composite self-test (non-fatal: a failure only switches composite off).
 * Source and destination 32 bit, bytes A,R,G,B in card memory. */
static u32 px_argb(u32 a, u32 r, u32 g, u32 b) { return (a << 24) | (r << 16) | (g << 8) | b; }

/* colour times alpha, rounded, alpha kept (what the composite writes for Src) */
static u32 px_premul(u32 p)
{
    u32 a = p >> 24, out = a << 24;
    for (int k = 0; k < 3; k++)
        out |= ((((p >> (8 * k)) & 0xFF) * a + 127) / 255) << (8 * k);
    return out;
}

static bool near8(u32 got, u32 want, u32 tol)
{
    for (int k = 0; k < 4; k++) {
        int d = (int)((got >> (8 * k)) & 0xFF) - (int)((want >> (8 * k)) & 0xFF);
        if (d < 0) d = -d;
        if ((u32)d > tol) return false;
    }
    return true;
}

/* The CPU writes through the PCI aperture (posted writes): read the words
 * back before the GPU may fetch them. */
static void comp_flush(struct radeon_device *rdev, volatile uint32 *s, int ns, volatile uint32 *d, int nd)
{
    u32 x = 0;
    int i;
    ppc_sync();
    for (i = 0; i < ns; i++) x += s[i];
    for (i = 0; i < nd; i++) x += d[i];
    ppc_sync();
    WREG32(HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)RREG32(HDP_MEM_COHERENCY_FLUSH_CNTL);
    (void)x;
}

static void comp_selftest(struct radeon_device *rdev, volatile uint32 *t_cpu, uint64 t_gpu)
{
    volatile uint32 *s = t_cpu + 1024, *d = t_cpu + 2048;
    uint64 sg = t_gpu + 0x1000, dg = t_gpu + 0x2000;
    static const uint8 sel[4] = { 1, 2, 3, 0 };          /* A8R8G8B8: R,G,B,A byte indexes */
    u32 sp[4] = { px_argb(0x80,0xFF,0x00,0x40), px_argb(0xFF,0x10,0x20,0x30),
                  px_argb(0x00,0xAA,0xBB,0xCC), px_argb(0x40,0x00,0xFF,0x00) };
    u32 dst0 = px_argb(0xFF,0x20,0x40,0x60);
    bool ok1 = false, ok2 = false, ok3 = false;
    int i, k;

    R.comp_ok = true;
    R.comp_bil_ok = true;

    /* 1: Src_Over, 4 pixels, 1:1, nearest */
    for (i = 0; i < 8; i++) { s[i] = i < 4 ? sp[i] : 0; d[i] = i < 4 ? dst0 : 0; }
    comp_flush(rdev, s, 8, d, 8);
    if (!radeon_si_gfx_composite(rdev->rs, 3, sg, 256, sel, dg, 256, 3, 0, 0, 4, 1,
                                 1.0f, 1.0f, 0.0f, 0.0f, 0, 3, 0, 0, 1.0f, 0.0f, FALSE, TRUE))
        DRAD("gfx: composite test 1 (Src_Over): draw refused");
    else {
        int bad = 0;
        for (i = 0; i < 4; i++) {
            u32 a = sp[i] >> 24, want = 0;
            for (k = 0; k < 4; k++) {
                u32 cs = (sp[i] >> (8 * k)) & 0xFF, cd = (dst0 >> (8 * k)) & 0xFF, c;
                c = k == 3 ? 255 : (cs * a + cd * (255 - a) + 127) / 255;
                want |= c << (8 * k);
            }
            if (!near8(d[i], want, 2)) {
                bad++;
                DRAD("gfx: composite test 1 (Src_Over) pixel %d: 0x%08lx, want 0x%08lx (source 0x%08lx, read back 0x%08lx)",
                     i, (unsigned long)d[i], (unsigned long)want, (unsigned long)sp[i], (unsigned long)s[i]);
            }
        }
        ok1 = bad == 0;
    }
    /* 1b: the destination is premultiplied too: Dest_Over onto a half
     * transparent destination, source alpha 0 -> D * Da (graphics.library
     * and RadeonHD.chip write that) */
    if (ok1) {
        u32 dh = px_argb(0x80,0x40,0x80,0xC0);
        s[0] = px_argb(0x00,0x55,0x66,0x77);
        d[0] = dh;
        comp_flush(rdev, s, 8, d, 8);
        ok1 = false;
        if (!radeon_si_gfx_composite(rdev->rs, 4, sg, 256, sel, dg, 256, 3, 0, 0, 1, 1,
                                     1.0f, 1.0f, 0.0f, 0.0f, 0, 0, 0, 0, 1.0f, 0.0f, FALSE, TRUE))
            DRAD("gfx: composite test 1b (premultiplied destination): draw refused");
        else if (!near8(d[0], px_premul(dh), 2))
            DRAD("gfx: composite test 1b (premultiplied destination): 0x%08lx, want 0x%08lx",
                 (unsigned long)d[0], (unsigned long)px_premul(dh));
        else
            ok1 = true;
    }
    /* 2: Src (colour times alpha), scale 2, nearest: pixels 0 0 1 1 */
    s[0] = px_argb(0x80,0x11,0x22,0x33); s[1] = px_argb(0xC0,0x44,0x55,0x66);
    for (i = 0; i < 4; i++) d[i] = dst0;
    comp_flush(rdev, s, 8, d, 8);
    if (!radeon_si_gfx_composite(rdev->rs, 1, sg, 256, sel, dg, 256, 3, 0, 0, 4, 1,
                                 0.5f, 0.5f, 0.0f, 0.0f, 0, 1, 0, 0, 1.0f, 0.0f, FALSE, TRUE))
        DRAD("gfx: composite test 2 (Src, scale 2): draw refused");
    else {
        int bad = 0;
        for (i = 0; i < 4; i++)
            if (!near8(d[i], px_premul(s[i / 2]), 1)) {
                bad++;
                DRAD("gfx: composite test 2 (Src, scale 2) pixel %d: 0x%08lx, want 0x%08lx",
                     i, (unsigned long)d[i], (unsigned long)px_premul(s[i / 2]));
            }
        ok2 = bad == 0;
    }
    /* 3: Src_Over, bilinear, half way between an R=0 and an R=255 texel */
    s[0] = px_argb(0xFF,0x00,0x00,0x00); s[1] = px_argb(0xFF,0xFF,0x00,0x80);
    d[0] = dst0;
    comp_flush(rdev, s, 8, d, 8);
    if (!radeon_si_gfx_composite(rdev->rs, 3, sg, 256, sel, dg, 256, 3, 0, 0, 1, 1,
                                 1.0f, 1.0f, 0.5f, 0.0f, 0, 1, 0, 0, 1.0f, 0.0f, TRUE, TRUE))
        DRAD("gfx: composite test 3 (bilinear): draw refused");
    else if (!near8(d[0], px_argb(0xFF,0x80,0x00,0x40), 2))
        DRAD("gfx: composite test 3 (bilinear): 0x%08lx, want about 0xff800040", (unsigned long)d[0]);
    else
        ok3 = true;

    /* 4: Src_Over, bilinear, two equal texels with alpha 0x80: the
     * destination must be blended (S + D * (1 - a)) */
    if (ok3) {
        s[0] = px_argb(0x80,0xFF,0x00,0x00); s[1] = s[0];
        d[0] = dst0;
        comp_flush(rdev, s, 8, d, 8);
        ok3 = false;
        if (!radeon_si_gfx_composite(rdev->rs, 3, sg, 256, sel, dg, 256, 3, 0, 0, 1, 1,
                                     1.0f, 1.0f, 0.5f, 0.0f, 0, 1, 0, 0, 1.0f, 0.0f, TRUE, TRUE))
            DRAD("gfx: composite test 4 (bilinear blend): draw refused");
        else if (!near8(d[0], px_argb(0xFF,0x90,0x20,0x30), 2))
            DRAD("gfx: composite test 4 (bilinear blend): 0x%08lx, want about 0xff902030", (unsigned long)d[0]);
        else
            ok3 = true;
    }

    R.comp_ok = ok1 && ok2;
    R.comp_bil_ok = R.comp_ok && ok3;

    /* 5 (0.49): solid colour through an 8-bit alpha mask, Src_Over onto an
     * opaque destination -- what anti-aliased text does */
    R.comp_mask_ok = false;
    if (R.comp_ok) {
        static const uint8 sel_argb[4] = { 1, 2, 3, 0 };
        static const uint8 mv[4] = { 0x00, 0x80, 0xFF, 0x40 };
        volatile uint8 *m = (volatile uint8 *)(t_cpu + 0x3000 / 4);
        volatile uint32 *blk_cpu = t_cpu + 0x3100 / 4;
        uint64 mg = t_gpu + 0x3000, bg = t_gpu + 0x3100;
        u32 blk[36], col = px_argb(0xFF, 0xF0, 0x10, 0x80);
        int bad = 0;
        for (i = 0; i < 4; i++) { m[i] = mv[i]; d[i] = dst0; }
        comp_flush(rdev, s, 0, d, 8);
        (void)m[3];
        radeon_si_gfx_composite_words(blk, 3, 0, 4, sel_argb, TRUE, dg, 256, 3,
                                      1.0f, 1.0f, 0.0f, 0.0f, 0, 3, 0, 0, 1.0f, 0.0f, TRUE);
        blk[16] = (u32)mg; blk[17] = (u32)(mg >> 32) & 0xFFFF; blk[18] = 0xFFFFFFFF;
        blk[19] = (4 << 9) | (1 << 15);               /* DATA_FORMAT 8, W = the byte */
        blk[20] = 256; blk[21] = 1; blk[22] = 0; blk[23] = 0; blk[24] = 3; blk[25] = 0;
        blk[26] = blk[27] = blk[28] = blk[29] = 0;
        blk[30] = f32_bits(0xF0 / 255.0f); blk[31] = f32_bits(0x10 / 255.0f);
        blk[32] = f32_bits(0x80 / 255.0f); blk[33] = f32_bits(1.0f);
        blk[34] = f32_bits(1.0f); blk[35] = 0;
        if (!radeon_si_gfx_composite_m(rdev->rs, 3, blk, blk_cpu, bg, dg, 256, 3, 0, 0, 4, 1) ||
            !sync_all(rdev))
            DRAD("gfx: composite test 5 (solid colour through alpha mask): draw refused");
        else {
            for (i = 0; i < 4; i++) {
                u32 a = mv[i], want = 0xFF000000u;
                for (k = 0; k < 3; k++) {
                    u32 cs = (col >> (8 * k)) & 0xFF, cd = (dst0 >> (8 * k)) & 0xFF;
                    want |= ((cs * a + cd * (255 - a) + 127) / 255) << (8 * k);
                }
                if (!near8(d[i], want, 2)) {
                    bad++;
                    DRAD("gfx: composite test 5 (alpha mask) pixel %d: 0x%08lx, want 0x%08lx",
                         i, (unsigned long)d[i], (unsigned long)want);
                }
            }
            R.comp_mask_ok = bad == 0;
        }
    }

    /* 6/7 (0.58): the general shader -- Src_Over 1:1 through the affine
     * mapping (as test 1), then a solid colour into a triangle: exactly the
     * pixels whose centre is inside (top-left rule) change */
    R.comp_t_ok = false;
    if (R.comp_ok) {
        static const uint8 sel_argb[4] = { 1, 2, 3, 0 };
        volatile uint32 *blk_cpu = t_cpu + 0x3200 / 4;
        uint64 bg = t_gpu + 0x3200;
        struct radeon_compt c;
        u32 blk[48];
        int bad6 = 0, bad7 = 0;
        R.comp_t_ok = true;                 /* radeon_si_gfx_composite_t refuses otherwise */
        for (i = 0; i < 8; i++) { s[i] = i < 4 ? sp[i] : 0; d[i] = i < 4 ? dst0 : 0; }
        comp_flush(rdev, s, 8, d, 8);
        for (i = 0; i < (int)sizeof(c); i++) ((uint8 *)&c)[i] = 0;
        c.op = 3; c.src_gpu = sg; c.src_pitch = 256;
        for (k = 0; k < 4; k++) { c.src_sel[k] = sel_argb[k]; c.mul[k] = 1.0f; c.add[k] = 0.0f; }
        c.dst_gpu = dg; c.dst_pitch = 256; c.dst_swap = 3; c.dst_alpha = TRUE;
        c.m[0] = 1.0f; c.m[4] = 1.0f;       /* sx = px, sy = py */
        c.sx0 = 0; c.sx1 = 3; c.sy0 = 0; c.sy1 = 0;
        c.ka = 1.0f; c.kd = 1.0f;
        radeon_si_gfx_compt_words(blk, &c);
        for (i = 0; i < 48; i++) blk_cpu[i] = bswap32(blk[i]);
        radeon_si_gfx_compt_written(rdev->rs, &blk_cpu[47]);
        if (!radeon_si_gfx_composite_t(rdev->rs, bg, FALSE, dg, 256, 3, 0, 0, 4, 1, sg, sg + 16) ||
            !sync_all(rdev)) {
            DRAD("gfx: composite test 6 (general shader, Src_Over): draw refused");
            bad6 = 1;
        } else
            for (i = 0; i < 4; i++) {
                u32 a = sp[i] >> 24, want = 0;
                for (k = 0; k < 4; k++) {
                    u32 cs = (sp[i] >> (8 * k)) & 0xFF, cd = (dst0 >> (8 * k)) & 0xFF;
                    want |= (k == 3 ? 255 : (cs * a + cd * (255 - a) + 127) / 255) << (8 * k);
                }
                if (!near8(d[i], want, 2)) {
                    bad6++;
                    DRAD("gfx: composite test 6 (general shader) pixel %d: 0x%08lx, want 0x%08lx",
                         i, (unsigned long)d[i], (unsigned long)want);
                }
            }
        if (!bad6) {
            /* 8x4 destination (pitch 256), triangle (0.5,0) (8,0) (0.5,4),
             * solid colour, Src */
            static const float tri[12] = { 0.5f, 0.0f, 0, 0,  8.0f, 0.0f, 0, 0,  0.5f, 4.0f, 0, 0 };
            u32 col = px_argb(0xFF, 0x11, 0xEE, 0x77);
            int x, y;
            for (y = 0; y < 4; y++) for (x = 0; x < 8; x++) d[y * 64 + x] = dst0;
            comp_flush(rdev, s, 0, d, 4 * 64);
            c.op = 1; c.src_none = TRUE;
            for (k = 0; k < 4; k++) c.mul[k] = 0.0f;
            c.add[0] = 0x11 / 255.0f; c.add[1] = 0xEE / 255.0f; c.add[2] = 0x77 / 255.0f; c.add[3] = 1.0f;
            if (!radeon_si_gfx_compt_tri(&c, tri))
                bad7 = 1;
            radeon_si_gfx_compt_words(blk, &c);
            for (i = 0; i < 48; i++) blk_cpu[i] = bswap32(blk[i]);
            radeon_si_gfx_compt_written(rdev->rs, &blk_cpu[47]);
            if (bad7 || !radeon_si_gfx_composite_t(rdev->rs, bg, TRUE, dg, 256, 3, 0, 0, 8, 4, 0, 0) ||
                !sync_all(rdev)) {
                DRAD("gfx: composite test 7 (general shader, triangle): draw refused");
                bad7 = 1;
            } else
                for (y = 0; y < 4; y++)
                    for (x = 0; x < 8; x++) {
                        float px = x + 0.5f, py = y + 0.5f;
                        bool in = true;
                        for (k = 0; k < 3; k++) {
                            float E = c.e[3 * k + 2];
                            E += c.e[3 * k] * px;
                            E += c.e[3 * k + 1] * py;
                            if (!((c.incl >> k) & 1 ? E >= 0.0f : E > 0.0f)) in = false;
                        }
                        u32 want = in ? col : dst0, got = d[y * 64 + x];
                        if (!near8(got, want, 1)) {
                            if (bad7 < 4)
                                DRAD("gfx: composite test 7 (triangle) pixel %d,%d: 0x%08lx, want 0x%08lx",
                                     x, y, (unsigned long)got, (unsigned long)want);
                            bad7++;
                        }
                    }
        }
        /* 8 (0.59): IgnoreDestAlpha -- Src with a solid colour into four
         * pixels of different alpha: the colour changes, the alpha stays */
        int bad8 = 0;
        R.comp_keep_ok = false;
        if (!bad6 && !bad7) {
            static const u32 a8[4] = { 0x00, 0x40, 0x91, 0xFF };
            u32 col = px_argb(0xFF, 0x00, 0xCC, 0xFF);
            for (i = 0; i < 4; i++) d[i] = px_argb(a8[i], 0x20, 0x40, 0x60);
            comp_flush(rdev, s, 0, d, 4);
            for (i = 0; i < (int)sizeof(c); i++) ((uint8 *)&c)[i] = 0;
            c.op = 1; c.src_none = TRUE; c.src_pitch = 4;
            for (k = 0; k < 4; k++) c.src_sel[k] = sel_argb[k];
            c.add[0] = 0.0f; c.add[1] = 0xCC / 255.0f; c.add[2] = 1.0f; c.add[3] = 1.0f;
            c.dst_gpu = dg; c.dst_pitch = 256; c.dst_swap = 3; c.dst_alpha = FALSE;
            c.m[0] = 1.0f; c.m[4] = 1.0f;
            c.ka = 1.0f; c.kd = 1.0f;
            radeon_si_gfx_compt_words(blk, &c);
            for (i = 0; i < 48; i++) blk_cpu[i] = bswap32(blk[i]);
            radeon_si_gfx_compt_written(rdev->rs, &blk_cpu[47]);
            R.comp_keep_ok = true;
            R.comp_keep_a = true;
            if (!radeon_si_gfx_composite_t(rdev->rs, bg, FALSE, dg, 256, 3, 0, 0, 4, 1, 0, 0) ||
                !sync_all(rdev)) {
                DRAD("gfx: composite test 8 (keep destination alpha): draw refused");
                bad8 = 1;
            } else
                for (i = 0; i < 4; i++) {
                    u32 want = (a8[i] << 24) | (col & 0x00FFFFFFu);
                    if (!near8(d[i], want, 1)) {
                        bad8++;
                        DRAD("gfx: composite test 8 (keep destination alpha) pixel %d: 0x%08lx, want 0x%08lx",
                             i, (unsigned long)d[i], (unsigned long)want);
                    }
                }
            R.comp_keep_a = false;
            R.comp_keep_ok = !bad8;
        }
        R.comp_t_ok = !bad6 && !bad7;
        DRAD("gfx: composite self-test (general shader: vertex arrays, DestAlpha, filtered with mask): "
             "Src_Over %s, triangle %s, keep destination alpha %s",
             bad6 ? "FAILED" : "ok", bad6 ? "not run" : bad7 ? "FAILED" : "ok",
             (bad6 || bad7) ? "not run" : bad8 ? "FAILED" : "ok");
    }
    DRAD("gfx: composite self-test: Src_Over %s, Src with scale %s, bilinear %s, alpha mask %s -- %s",
         ok1 ? "ok" : "FAILED", ok2 ? "ok" : "FAILED", ok3 ? "ok" : "FAILED",
         R.comp_mask_ok ? "ok" : "FAILED",
         R.comp_ok ? (R.comp_bil_ok ? "composite on the 3D engine" :
                      "composite on the 3D engine, filtered scaling stays with graphics.library")
                   : "composite stays with graphics.library");
}

static bool draw_selftest(struct radeon_device *rdev, volatile uint32 *t_cpu, uint64 t_gpu)
{
    /* surface A: 64x4 at 32 bpp (pitch 256), B right behind it */
    volatile uint32 *a = t_cpu, *b = t_cpu + 256;
    uint64 ag = t_gpu, bg = t_gpu + 1024;
    int i;

    for (i = 0; i < 512; i++)
        t_cpu[i] = 0;
    WREG32(HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)RREG32(HDP_MEM_COHERENCY_FLUSH_CNTL);

    /* fill rows 1..2, columns 8..55 with bytes 11 22 33 44 */
    if (!radeon_si_gfx_fill(rdev->rs, ag, 256, 4, 8, 1, 48, 2, bswap32(0x11223344), 0xCC))
        return false;
    for (i = 0; i < 256; i++) {
        u32 want = (i / 64 >= 1 && i / 64 <= 2 && i % 64 >= 8 && i % 64 < 56) ? 0x11223344 : 0;
        if (a[i] != want) {
            DRAD("gfx: fill test failed at pixel %d: 0x%08lx, want 0x%08lx",
                 i, (unsigned long)a[i], (unsigned long)want);
            R.draw = false;
            return false;
        }
    }
    /* copy A (8,1) 48x2 to B (0,2) */
    if (!radeon_si_gfx_copy(rdev->rs, ag, 256, bg, 256, 4, 8, 1, 0, 2, 48, 2, 0xCC))
        return false;
    for (i = 0; i < 256; i++) {
        u32 want = (i / 64 >= 2 && i / 64 <= 3 && i % 64 < 48) ? 0x11223344 : 0;
        if (b[i] != want) {
            DRAD("gfx: copy test failed at pixel %d: 0x%08lx, want 0x%08lx",
                 i, (unsigned long)b[i], (unsigned long)want);
            R.draw = false;
            return false;
        }
    }
    /* XOR with itself through ROP3 0x66 (S xor D): B rows 2..3 become 0 */
    if (!radeon_si_gfx_copy(rdev->rs, bg, 256, bg, 256, 4, 0, 2, 0, 2, 48, 2, 0x66))
        return false;
    for (i = 0; i < 256; i++)
        if (b[i] != 0) {
            DRAD("gfx: ROP test failed at pixel %d: 0x%08lx", i, (unsigned long)b[i]);
            R.draw = false;
            return false;
        }

    /* 8 and 16 bpp: the value is the pixel's bytes as a little-endian
     * number of the pixel's size (1 or 2 bytes) */
    {
        volatile uint8 *c = (volatile uint8 *)t_cpu;
        for (i = 0; i < 256; i++)
            t_cpu[i] = 0;
        WREG32(HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
        (void)RREG32(HDP_MEM_COHERENCY_FLUSH_CNTL);
        /* 8 bpp, pitch 256: row 1, columns 8..23 = 0x5A */
        if (!radeon_si_gfx_fill(rdev->rs, ag, 256, 1, 8, 1, 16, 1, 0x5A, 0xCC))
            return false;
        /* 16 bpp, pitch 256: row 2, columns 4..11 = bytes 12 34 */
        if (!radeon_si_gfx_fill(rdev->rs, ag, 256, 2, 4, 2, 8, 1, 0x3412, 0xCC))
            return false;
        for (i = 0; i < 1024; i++) {
            u32 want = 0;
            if (i >= 256 + 8 && i < 256 + 24) want = 0x5A;
            if (i >= 512 + 8 && i < 512 + 24) want = (i & 1) ? 0x34 : 0x12;
            if (c[i] != want) {
                DRAD("gfx: 8/16-bit fill test failed at byte %d: 0x%02lx, want 0x%02lx",
                     i, (unsigned long)c[i], (unsigned long)want);
                R.draw = false;
                return false;
            }
        }
    }

    /* template: 2 rows of 2 bytes behind B (bits 0xA5 0x0F / 0x3C 0xF0),
     * bit offset 4, 12 pixels wide, JAM2 into A row 0 and JAM1 into row 3 */
    volatile uint8 *bits = (volatile uint8 *)(t_cpu + 448);
    uint64 bits_gpu = t_gpu + 448 * 4;
    static const uint8 tb[4] = { 0xA5, 0x0F, 0x3C, 0xF0 };
    for (i = 0; i < 4; i++)
        bits[i] = tb[i];
    for (i = 0; i < 256; i++)
        t_cpu[i] = 0;
    WREG32(HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)RREG32(HDP_MEM_COHERENCY_FLUSH_CNTL);
    if (!radeon_si_gfx_mono(rdev->rs, ag, 256, 4, 10, 0, 12, 1, bits_gpu, 2, 4 - 10, 0,
                            0xFFFFFFFF, 0xFFFFFFFF, FALSE, TRUE,
                            bswap32(0x11111111), bswap32(0x22222222), 0xCC) ||
        !radeon_si_gfx_mono(rdev->rs, ag, 256, 4, 10, 3, 12, 1, bits_gpu, 2, 4 - 10, -2,
                            0xFFFFFFFF, 0xFFFFFFFF, FALSE, FALSE,
                            bswap32(0x33333333), 0, 0xCC))
        return false;
    for (i = 0; i < 256; i++) {
        int row = i / 64, col = i % 64, k = col - 10 + 4;
        u32 want = 0;
        if (col >= 10 && col < 22) {
            const uint8 *r = row == 0 ? &tb[0] : &tb[2];
            int bit = (r[k >> 3] >> (7 - (k & 7))) & 1;
            if (row == 0)      want = bit ? 0x11111111 : 0x22222222;
            else if (row == 3) want = bit ? 0x33333333 : 0;
        }
        if (a[i] != want) {
            DRAD("gfx: template test failed at pixel %d: 0x%08lx, want 0x%08lx",
                 i, (unsigned long)a[i], (unsigned long)want);
            R.draw = false;
            return false;
        }
    }
    comp_selftest(rdev, t_cpu, t_gpu);
    return true;
}

/* ---- pitch series (0.45) ---------------------------------------------
 * Fill and copy, each path on its own (pixel shader, compute, CP DMA),
 * over a series of pitches, pixel sizes, widths and start columns, two
 * rows; the CPU checks four rows byte by byte (a margin left and right
 * included: nothing outside the rectangle may change).  Runs synchronously
 * at start in the scratch area.  Result: bit 0 pixel-shader fill/copy
 * wrong for some bpp (that bpp then goes to the DMA engine / CPU), bit 1
 * compute wrong (compute off), bit 2 CP DMA copy wrong. */
static u8 bg_byte(u32 i)  { return (u8)(i * 13 + 7); }
static u8 src_byte(u32 i) { return (u8)(i * 29 + 3); }

static void series_prep(volatile uint32 *d, volatile uint32 *sr, u32 pitch, u32 span)
{
    u32 n = (3 * pitch + span + 3) / 4, i;
    for (i = 0; i < n; i++) {
        u32 b = i * 4;
        d[i]  = ((u32)bg_byte(b) << 24) | ((u32)bg_byte(b + 1) << 16) |
                ((u32)bg_byte(b + 2) << 8) | bg_byte(b + 3);
        sr[i] = ((u32)src_byte(b) << 24) | ((u32)src_byte(b + 1) << 16) |
                ((u32)src_byte(b + 2) << 8) | src_byte(b + 3);
    }
}

/* kind 0 fill, 1 copy; path 1 pixel shader, 2 compute, 3 CP DMA.
 * Returns 1 = wrong, 0 = right, -1 = not done (path refused the case). */
static int series_case(struct radeon_device *rdev, volatile uint32 *cpu, uint64 gpu,
                       int kind, int path, u32 pitch, u32 bpp, u32 x, u32 sx, u32 w)
{
    volatile uint32 *d = cpu, *sr = cpu + 0x40000 / 4;
    uint64 dg = gpu, sg = gpu + 0x40000;
    u32 span = (x + w) * bpp + 64, value = 0;
    BOOL ok;
    u32 i;
    if (span > pitch) span = pitch;
    series_prep(d, sr, pitch, span);
    ppc_sync();
    (void)d[0];
    WREG32(HDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)RREG32(HDP_MEM_COHERENCY_FLUSH_CNTL);
    R.need_barrier = true;
    for (i = 0; i < bpp; i++)
        value |= (u32)(0xA0 + 0x11 * i) << (8 * i);
    if (path == 3)
        ok = kind == 1 && radeon_si_gfx_cpcopy(rdev->rs, sg, pitch, dg, pitch, bpp, sx, 1, x, 1, w, 2);
    else if (path == 2)
        ok = kind == 0 ? fill_cs(rdev, dg, pitch, bpp, x, 1, w, 2, value)
                       : copy_cs(rdev, sg, pitch, dg, pitch, bpp, sx, 1, x, 1, w, 2);
    else
        ok = kind == 0 ? fill_ps(rdev, dg, pitch, bpp, x, 1, w, 2, value, 0xCC)
                       : copy_ps(rdev, sg, pitch, dg, pitch, bpp, sx, 1, x, 1, w, 2, 0xCC);
    if (!ok)
        return R.draw ? -1 : 1;
    if (!sync_all(rdev))
        return 1;
    volatile uint8 *b = (volatile uint8 *)d;
    for (u32 row = 0; row < 4; row++)
        for (i = 0; i < span; i++) {
            u32 o = row * pitch + i;
            u8 want = bg_byte(o);
            if (row >= 1 && row <= 2 && i >= x * bpp && i < (x + w) * bpp)
                want = kind == 0 ? (u8)(value >> (8 * ((i - x * bpp) % bpp)))
                                 : src_byte(row * pitch + sx * bpp + (i - x * bpp));
            if (b[o] != want) {
                DRAD("gfx: pitch series: %s %s pitch %lu bpp %lu x %lu w %lu%s: byte %lu of row %lu "
                     "is 0x%02lx, want 0x%02lx",
                     path == 1 ? "pixel shader" : path == 2 ? "compute" : "CP DMA",
                     kind ? "copy" : "fill", (unsigned long)pitch, (unsigned long)bpp,
                     (unsigned long)x, (unsigned long)w, kind ? " (source x differs)" : "",
                     (unsigned long)i, (unsigned long)row, (unsigned long)b[o], (unsigned long)want);
                return 1;
            }
        }
    return 0;
}

u32 radeon_si_gfx_series(struct RadeonState *rs, volatile uint32 *cpu, uint64 gpu)
{
    struct radeon_device *rdev = &g_si;
    static const u32 pitches[3] = { 256, 2048, 7680 }, bpps[3] = { 1, 2, 4 };
    static const u32 widths[6] = { 1, 3, 16, 17, 64, 65 }, xs[3] = { 0, 1, 3 };
    u32 result = 0, done[4] = { 0, 0, 0, 0 }, bad[4] = { 0, 0, 0, 0 };
    if (!R.draw || rdev->rs != rs || (gpu & 0xFF))
        return 7;
    bool was = R.async;
    R.async = false;
    for (int pi = 0; pi < 3; pi++)
        for (int bi = 0; bi < 3; bi++)
            for (int wi = 0; wi < 6; wi++)
                for (int xi = 0; xi < 3; xi++) {
                    u32 pitch = pitches[pi], bpp = bpps[bi], w = widths[wi], x = xs[xi];
                    u32 sx = x ^ 1;
                    if ((x + w + 2) * bpp > pitch)
                        continue;           /* rectangle must stay inside a row */
                    for (int path = 1; path <= 3 && R.draw; path++)
                        for (int kind = 0; kind < 2; kind++) {
                            if (path == 3 && kind == 0)
                                continue;
                            if (path == 1 && (R.bad_bpp & bpp))
                                continue;
                            if (path == 2 && bad[2] >= 1)
                                continue;
                            if (path == 3 && bad[3] >= 1)
                                continue;
                            /* compute and CP DMA take whole dwords: same alignment on both sides */
                            u32 csx = path == 1 ? sx : x;
                            int r = series_case(rdev, cpu, gpu, kind, path, pitch, bpp, x, csx, w);
                            if (r < 0)
                                continue;
                            done[path]++;
                            if (r) {
                                bad[path]++;
                                if (path == 1)
                                    R.bad_bpp |= bpp;
                            }
                        }
                }
    if (R.bad_bpp) result |= 1;
    if (bad[2])    result |= 2;
    if (bad[3])    result |= 4;
    R.cs_fill_ok = R.cs_copy_ok = R.draw && !bad[2] && done[2] > 0;
    R.async = was;
    DRAD("gfx: pitch series (pitch 256/2048/7680, 8/16/32 bit, widths 1..65, start 0/1/3): "
         "pixel shader %lu cases %s, compute %lu cases %s, CP DMA %lu cases %s",
         (unsigned long)done[1], bad[1] ? "WRONG" : "ok",
         (unsigned long)done[2], bad[2] ? "WRONG (compute off)" : "ok",
         (unsigned long)done[3], bad[3] ? "WRONG (CP DMA copies off)" : "ok");
    if (R.bad_bpp)
        DRAD("gfx: pitch series: pixel-shader fill/copy off for%s%s%s bit -- DMA engine/CPU there",
             (R.bad_bpp & 1) ? " 8" : "", (R.bad_bpp & 2) ? " 16" : "", (R.bad_bpp & 4) ? " 32" : "");
    return result;
}

/* Pixel shader against compute, 32 bit, asynchronous like the Workbench:
 * n operations, then wait.  Compute is used for a size class where it was
 * at least 10 % quicker. */
static uint64 time_path(struct radeon_device *rdev, uint64 gpu, int path, int kind, u32 w, u32 h, u32 n)
{
    R.force_path = (u32)path;
    if (!sync_all(rdev))
        return 0;
    uint64 t0 = radeon_ticks();
    for (u32 i = 0; i < n; i++) {
        BOOL ok = kind == 0 ? radeon_si_gfx_fill(rdev->rs, gpu, 2048, 4, 0, 0, w, h, i, 0xCC)
                            : radeon_si_gfx_copy(rdev->rs, gpu, 2048, gpu, 2048, 4, 0, 0, 0, 256, w, h, 0xCC);
        if (!ok) { R.force_path = 0; return 0; }
    }
    if (!sync_all(rdev)) { R.force_path = 0; return 0; }
    R.force_path = 0;
    return radeon_ticks() - t0;
}

void radeon_si_gfx_choose_paths(struct RadeonState *rs, uint64 area_gpu)
{
    struct radeon_device *rdev = &g_si;
    static const u32 sz[3][3] = { { 16, 16, 256 }, { 128, 128, 64 }, { 512, 256, 8 } };
    unsigned long hz = radeon_tick_hz();
    R.cs_fill_cls = R.cs_copy_cls = 0;
    if (!R.draw || rdev->rs != rs || !hz || (area_gpu & 0xFF) || !R.cs_fill_ok)
        return;
    bool was = R.async;
    R.async = true;
    for (int kind = 0; kind < 2; kind++)
        for (int c = 0; c < 3; c++) {
            uint64 tp = time_path(rdev, area_gpu, 1, kind, sz[c][0], sz[c][1], sz[c][2]);
            uint64 tc = time_path(rdev, area_gpu, 2, kind, sz[c][0], sz[c][1], sz[c][2]);
            unsigned long up = (unsigned long)(tp * 1000000ULL / hz / sz[c][2]);
            unsigned long uc = (unsigned long)(tc * 1000000ULL / hz / sz[c][2]);
            bool use = tp && tc && tc * 10 < tp * 9;
            if (use) {
                if (kind == 0) R.cs_fill_cls |= 1u << c;
                else           R.cs_copy_cls |= 1u << c;
            }
            DRAD("gfx: %s %lux%lu: pixel shader %lu us, compute %lu us -> %s",
                 kind ? "copy" : "fill", (unsigned long)sz[c][0], (unsigned long)sz[c][1],
                 up, uc, use ? "compute" : "pixel shader");
        }
    R.async = was;
}

/* 0.46: move the fence.  Everything so far is waited for with the old
 * one; then one fence is written to the new place and polled (100 ms, no
 * switching off on failure).  FALSE: the new place did not work, the old
 * one stays. */
BOOL radeon_si_gfx_move_fence(struct RadeonState *rs, volatile uint32 *cpu, uint64 gpu,
                              BOOL in_ram, void (*inval)(volatile void *p))
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs || (gpu & 3) || !sync_all(rdev))
        return FALSE;
    volatile uint32 *old_cpu = R.fence_cpu;
    uint64 old_gpu = R.fence_gpu;
    bool old_ram = R.fence_ram;
    void (*old_inval)(volatile void *) = R.fence_inval;
    R.fence_cpu = cpu; R.fence_gpu = gpu; R.fence_ram = in_ram; R.fence_inval = inval;
    if (!ring_room(rdev))
        goto back;
    emit_fence();
    ring_commit(rdev);
    {
        u32 want = R.seq;
        unsigned long t0 = radeon_jiffies();
        for (;;) {
            if (in_ram) { if (inval) inval(cpu); }
            else { WREG32(HDP_DEBUG0_REG, 1); (void)RREG32(HDP_DEBUG0_REG); }
            u32 f = bswap32(*cpu);
            if (f == want) {
                R.done_seq = want;
                R.vram_fence_cpu = old_ram ? R.vram_fence_cpu : old_cpu;
                R.vram_fence_gpu = old_ram ? R.vram_fence_gpu : old_gpu;
                return TRUE;
            }
            if (radeon_jiffies() - t0 > 100) {
                DRAD("gfx: fence at GPU 0x%02lx%08lx not written (reads 0x%08lx, want 0x%08lx)",
                     (unsigned long)(gpu >> 32), (unsigned long)gpu, (unsigned long)f,
                     (unsigned long)want);
                break;
            }
        }
    }
back:
    R.fence_cpu = old_cpu; R.fence_gpu = old_gpu; R.fence_ram = old_ram; R.fence_inval = old_inval;
    /* the old place must catch up: one more fence there */
    if (ring_room(rdev)) {
        emit_fence();
        ring_commit(rdev);
        wait_seq(rdev, R.seq, "fence back");
    }
    return FALSE;
}

/* Fill rate on a scratch area (log only): 512x512 at 32 bpp, 8 times. */
void radeon_si_gfx_measure(struct RadeonState *rs, uint64 area_gpu)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs || (area_gpu & 0xFF))
        return;
    bool was = R.async;
    int n;
    R.async = true;
    unsigned long t0 = radeon_jiffies();
    for (n = 0; n < 64; n++)
        if (!radeon_si_gfx_fill(rs, area_gpu, 2048, 4, 0, 0, 512, 512, 0, 0xCC))
            break;
    bool ok = n == 64 && sync_all(rdev);
    unsigned long ms = radeon_jiffies() - t0;
    R.async = was;
    if (ok)
        DRAD("gfx: fill rate 64 x 512x512 in %lu ms = %lu MPixel/s",
             ms, ms ? (unsigned long)(64UL * 512 * 512 / 1000 / ms) : 0UL);
}

BOOL radeon_si_gfx_2d_init(struct RadeonState *rs, volatile uint8 *sh_cpu, uint64 sh_gpu,
                           volatile uint32 *fence_cpu, uint64 fence_gpu,
                           volatile uint32 *test_cpu, uint64 test_gpu)
{
    struct radeon_device *rdev = &g_si;
    static const struct { u32 off; const uint8 *code; u32 len; } sh[] = {
        { SH_VS,       sh_vs,       sizeof(sh_vs) },
        { SH_PS_FILL,  sh_ps_fill,  sizeof(sh_ps_fill) },
        { SH_PS_COPY1, sh_ps_copy1, sizeof(sh_ps_copy1) },
        { SH_PS_COPY2, sh_ps_copy2, sizeof(sh_ps_copy2) },
        { SH_PS_COPY4, sh_ps_copy4, sizeof(sh_ps_copy4) },
        { SH_PS_MONOK, sh_ps_monok, sizeof(sh_ps_monok) },
        { SH_PS_MONOS, sh_ps_monos, sizeof(sh_ps_monos) },
        { SH_PS_COMP,  sh_ps_comp,  sizeof(sh_ps_comp) },
        { SH_PS_COMPB, sh_ps_compb, sizeof(sh_ps_compb) },
        { SH_CS_FILL,  sh_cs_fill,  sizeof(sh_cs_fill) },
        { SH_CS_COPY,  sh_cs_copy,  sizeof(sh_cs_copy) },
        { SH_PS_COMPM, sh_ps_compm, sizeof(sh_ps_compm) },
        { SH_PS_COMPT, sh_ps_compt, sizeof(sh_ps_compt) },
    };

    R.draw = false;
    R.hung = false;
    R.comp_ok = false;
    R.comp_bil_ok = false;
    R.comp_t_ok = false;
    if (!R.ready || rdev->rs != rs || (sh_gpu & 0xFF) || (fence_gpu & 3) || (test_gpu & 0xFF))
        return FALSE;

    /* PA_SC_RASTER_CONFIG as Mesa sets it for the full set of render
     * backends (ac_get_raster_config); a harvested chip needs per-SE
     * values: no 2D drawing there for now. */
    u32 full = (1u << (rdev->config.si.max_shader_engines *
                       rdev->config.si.max_backends_per_se)) - 1;
    if (rdev->config.si.backend_enable_mask != full) {
        DRAD("gfx: render backends 0x%02lx of 0x%02lx (harvested) -- no 2D drawing",
             (unsigned long)rdev->config.si.backend_enable_mask, (unsigned long)full);
        return FALSE;
    }
    switch (rdev->family) {
    case CHIP_TAHITI: case CHIP_PITCAIRN: R.raster_config = 0x2a00126a; break;
    case CHIP_VERDE:                      R.raster_config = 0x0000124a; break;
    case CHIP_OLAND:                      R.raster_config = 0x00000082; break;
    default:                              R.raster_config = 0x00000000; break;
    }

    /* shaders: machine code is little-endian bytes, copied as bytes */
    for (u32 i = 0; i < SH_BYTES; i++)
        sh_cpu[i] = 0;
    for (unsigned k = 0; k < sizeof(sh) / sizeof(sh[0]); k++)
        for (u32 i = 0; i < sh[k].len; i++)
            sh_cpu[sh[k].off + i] = sh[k].code[i];
    R.sh_gpu    = sh_gpu;
    R.fence_cpu = fence_cpu;
    R.fence_gpu = fence_gpu;
    R.seq       = 0x10000;
    R.done_seq  = R.seq;                /* no fence outstanding */
    R.rptr_seen = RREG32(CP_RB0_RPTR);  /* the ring is idle here */
    R.pending = R.unfenced = 0;
    R.need_barrier = true;
    R.last_reader = R.dirty_writes = false;
    R.cb_ok = false;
    R.ps_code = 0;
    *fence_cpu  = 0;

    /* CUs the pixel and vertex shaders may run on (Mesa sets all of them
     * on GFX6: SPI_STATIC_THREAD_MGMT_1 PS_CU_EN | VS_CU_EN) */
    {
        u32 m1 = RREG32(0x90E0), m2 = RREG32(0x90E4), m3 = RREG32(0x90E8);
        DRAD("gfx: SPI_STATIC_THREAD_MGMT 0x%08lx 0x%08lx 0x%08lx%s",
             (unsigned long)m1, (unsigned long)m2, (unsigned long)m3,
             m1 != 0xFFFFFFFF ? " -- PS/VS on all CUs" : "");
        if (m1 != 0xFFFFFFFF)
            WREG32(0x90E0, 0xFFFFFFFF);
    }

    emit_2d_state(rdev);
    R.draw = true;
    if (!draw_selftest(rdev, test_cpu, test_gpu)) {
        R.draw = false;
        return FALSE;
    }
    DRAD("gfx: 2D drawing with the 3D engine: fill (8/16/32 bpp), copy, ROP3 and template test passed");
    return TRUE;
}
