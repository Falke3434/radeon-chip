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
 * .incbin embeds losslessly compressed images; the original byte stream
 * (including all headers) is restored before the existing loaders run.
 */

#include "radeon/radeon_hw.h"
#include "radeon/radeon_fw_inflate.h"
#include "radeon/radeon_fw_packed.h"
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
#include "radeon/radeon_build_family.h"
#if RAD_BUILD_NI
#include "cayman_blit_shaders.h"
#include "radeon/radeon_cayman_tiling.h"
#include "radeon/radeon_cayman_raster.h"
#include "radeon/radeon_cayman_blend.h"
#include "radeon/radeon_cayman_vertex.h"
#endif
#if RAD_BUILD_SI
#include "si_blit_shaders.h"    /* si_default_state[] */
#endif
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
#if RAD_BUILD_SI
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

#else

#endif
/* ---------------------------------------------------------------------
 * Microcode
 * --------------------------------------------------------------------- */
#define FW(chip, part) \
    ".globl radeon_fw_" #chip "_" #part "\n" \
    "radeon_fw_" #chip "_" #part ":\n" \
    ".incbin \"firmware/packed/" #chip "_" #part ".deflate\"\n" \
    ".globl radeon_fw_" #chip "_" #part "_end\n" \
    "radeon_fw_" #chip "_" #part "_end:\n" \
    ".balign 4\n"
/* Share only byte-identical firmware images. Keep every public
 * compressed start/end symbol; consumers receive only verified raw bytes. */
#define FW_ALIAS(chip, part, original) \
    ".globl radeon_fw_" #chip "_" #part "\n" \
    ".set radeon_fw_" #chip "_" #part ",radeon_fw_" #original "_" #part "\n" \
    ".globl radeon_fw_" #chip "_" #part "_end\n" \
    ".set radeon_fw_" #chip "_" #part "_end,radeon_fw_" #original "_" #part "_end\n"

__asm__(".pushsection .rodata\n"
        ".balign 4\n"
#if RAD_BUILD_SI
        FW(tahiti, pfp) FW(tahiti, me) FW(tahiti, ce)
        FW_ALIAS(pitcairn, pfp, tahiti) FW_ALIAS(pitcairn, me, tahiti) FW_ALIAS(pitcairn, ce, tahiti)
        FW(verde, pfp) FW(verde, me) FW_ALIAS(verde, ce, tahiti)
        FW(oland, pfp) FW_ALIAS(oland, me, tahiti) FW_ALIAS(oland, ce, tahiti)
        FW(hainan, pfp) FW_ALIAS(hainan, me, tahiti) FW_ALIAS(hainan, ce, tahiti)
        FW(tahiti, mc) FW(pitcairn, mc) FW(verde, mc) FW(oland, mc) FW(hainan, mc)
        FW(tahiti, smc) FW(pitcairn, smc) FW(pitcairn_k, smc) FW(verde, smc) FW(verde_k, smc)
        FW(oland, smc) FW(oland_k, smc) FW(hainan, smc) FW(hainan_k, smc) FW(banks_k_2, smc)
#endif
#if RAD_BUILD_NI
        FW(CAYMAN, mc) FW(CAYMAN, me) FW(CAYMAN, pfp) FW(CAYMAN, rlc) FW(CAYMAN, smc)
#endif
#if RAD_BUILD_SI
        FW(si58, mc)
        FW(tahiti, rlc) FW(pitcairn, rlc) FW(verde, rlc) FW(oland, rlc) FW(hainan, rlc)
#endif
        ".popsection\n");

#define FWDECL(chip, part) \
    extern const uint8 radeon_fw_##chip##_##part[], radeon_fw_##chip##_##part##_end[];
#define FWDECL3(chip) FWDECL(chip, pfp) FWDECL(chip, me) FWDECL(chip, ce)
#if RAD_BUILD_SI
FWDECL3(tahiti) FWDECL3(pitcairn) FWDECL3(verde) FWDECL3(oland) FWDECL3(hainan)
FWDECL(tahiti, mc) FWDECL(pitcairn, mc) FWDECL(verde, mc) FWDECL(oland, mc) FWDECL(hainan, mc)
FWDECL(tahiti, smc) FWDECL(pitcairn, smc) FWDECL(pitcairn_k, smc) FWDECL(verde, smc) FWDECL(verde_k, smc)
FWDECL(oland, smc) FWDECL(oland_k, smc) FWDECL(hainan, smc) FWDECL(hainan_k, smc) FWDECL(banks_k_2, smc)
#endif
#if RAD_BUILD_NI
FWDECL(CAYMAN, mc) FWDECL(CAYMAN, me) FWDECL(CAYMAN, pfp) FWDECL(CAYMAN, rlc) FWDECL(CAYMAN, smc)
#endif
#if RAD_BUILD_SI
FWDECL(si58, mc)
FWDECL(tahiti, rlc) FWDECL(pitcairn, rlc) FWDECL(verde, rlc) FWDECL(oland, rlc) FWDECL(hainan, rlc)

#endif
struct fw_blob { const uint8 *data, *end; };
struct fw_pack { const uint8 *data, *end; uint32 size, crc; };
#define FWB(chip, part) { radeon_fw_##chip##_##part, radeon_fw_##chip##_##part##_end, FW_SIZE_##chip##_##part, FW_CRC_##chip##_##part }
#if RAD_BUILD_NI || RAD_BUILD_SI
/* The Linux DPM and CP-restart paths retain pointers. Keep only the
 * images actually used in this boot; aliases share a decoded allocation.
 * Firmware loading is serialised by the existing board-init/engine locks.
 * Never release old Exec pointers at FAST reboot. */
static struct { const uint8 *key; struct fw_blob raw; } fw_cache[41];
static struct fw_blob fw_unpack(struct fw_pack p)
{
    unsigned i;
    for (i=0;i<ARRAY_SIZE(fw_cache);i++) {
        if (fw_cache[i].key==p.data) return fw_cache[i].raw;
        if (!fw_cache[i].key) break;
    }
    if (i<ARRAY_SIZE(fw_cache) && p.size && p.size<=0x100000u) {
        uint8 *raw=radeon_kzalloc(p.size);
        if (raw && radeon_fw_inflate(p.data,(size_t)(p.end-p.data),raw,p.size,p.crc)) {
            fw_cache[i].raw=(struct fw_blob){raw,raw+p.size};
            fw_cache[i].key=p.data;
            return fw_cache[i].raw;
        }
        radeon_kfree(raw);
    }
    DRAD("firmware: decompression/allocation failed (%lu bytes)",(unsigned long)p.size);
    return (struct fw_blob){NULL,NULL};
}
#define FW_LOAD(chip, part) fw_unpack((struct fw_pack)FWB(chip, part))
#endif

/* 0.60: a microcode file by its linux-firmware name ("pitcairn_smc",
 * "pitcairn_mc", ...) for the DPM code (radeon_si_dpm_glue.c), which
 * picks the file the way Linux si_init_microcode() does */
const uint8 *radeon_si_fw_blob(const char *name, uint32 *size)
{
    static const struct { const char *name; struct fw_pack b; } tab[] = {
#if RAD_BUILD_NI
        { "CAYMAN_mc", FWB(CAYMAN, mc) },
        { "CAYMAN_me", FWB(CAYMAN, me) },
        { "CAYMAN_pfp", FWB(CAYMAN, pfp) },
        { "CAYMAN_rlc", FWB(CAYMAN, rlc) },
        { "CAYMAN_smc", FWB(CAYMAN, smc) },
#endif
#if RAD_BUILD_SI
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
#endif
        { NULL, { NULL, NULL, 0, 0 } },
    };
    for (uint32 i = 0; tab[i].name; i++) {
        const char *a = tab[i].name, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) {
#if RAD_BUILD_NI || RAD_BUILD_SI
            struct fw_blob b=fw_unpack(tab[i].b);
            *size=b.data ? (uint32)(b.end-b.data) : 0;
            return b.data;
#else
            break;
#endif
        }
    }
    *size = 0;
    return NULL;
}

/*
 * Copyright 2010 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Alex Deucher
 */

/* Experimental NI helpers, based on Linux ni.c (MIT). Not called by startup.
 * Caller must own the GPU, quiesce all engines and disable scanout before MC.
 * Raw legacy firmware words are big endian, unlike SI firmware headers. */
#if RAD_BUILD_NI
static uint32 cayman_be_word(const uint8 *p)
{
    return ((uint32)p[0] << 24) | ((uint32)p[1] << 16) | ((uint32)p[2] << 8) | p[3];
}
static const uint32 cayman_mc_io[][2] = {
	{0x00000077, 0xff010100},
	{0x00000078, 0x00000000},
	{0x00000079, 0x00001434},
	{0x0000007a, 0xcc08ec08},
	{0x0000007b, 0x00040000},
	{0x0000007c, 0x000080c0},
	{0x0000007d, 0x09000000},
	{0x0000007e, 0x00210404},
	{0x00000081, 0x08a8e800},
	{0x00000082, 0x00030444},
	{0x00000083, 0x00000000},
	{0x00000085, 0x00000001},
	{0x00000086, 0x00000002},
	{0x00000087, 0x48490000},
	{0x00000088, 0x20244647},
	{0x00000089, 0x00000005},
	{0x0000008b, 0x66030000},
	{0x0000008c, 0x00006603},
	{0x0000008d, 0x00000100},
	{0x0000008f, 0x00001c0a},
	{0x00000090, 0xff000001},
	{0x00000094, 0x00101101},
	{0x00000095, 0x00000fff},
	{0x00000096, 0x00116fff},
	{0x00000097, 0x60010000},
	{0x00000098, 0x10010000},
	{0x00000099, 0x00006000},
	{0x0000009a, 0x00001000},
	{0x0000009f, 0x00976b00}
};
int radeon_cayman_mc_load(struct RadeonState *rs)
{
    uint32 len, v;
    const uint8 *fw;
    if (rs->chip != CHIP_CAYMAN || rs->shared || rs->mmio_size < 0x20000 || !rs->mmio_base) return -1;
    v = rad_rreg32(rs, 0x28c8);
    if (v == 0xffffffffu) return -1;
    if (v & 1) { DRAD("cayman: MC sequencer already running"); return 0; }
    if ((rad_rreg32(rs, 0x2a00) >> 28) != 5) return -1;
    for (int i = 0; i < radeon_num_crtc(rs->chip); i++)
        if (rad_rreg32(rs, 0x6e70 + radeon_eg_crtc_offset(i)) & 1) { DRAD("cayman: MC upload deferred: active CRTC"); return -1; }
    if (rad_rreg32(rs, 0x8010) & 0x80000000u) return -1;
    if ((rad_rreg32(rs, 0xd000) | rad_rreg32(rs, 0xd800)) & 1) return -1;
    if ((rad_rreg32(rs, 0x86d8) & 0x14000000u) != 0x14000000u) return -1;
    fw = radeon_si_fw_blob("CAYMAN_mc", &len);
    if (!fw || len != 6037u * 4) return -1;
    rad_wreg32(rs, 0x28c8, 8); rad_wreg32(rs, 0x28c8, 16);
    for (unsigned i = 0; i < sizeof(cayman_mc_io)/sizeof(cayman_mc_io[0]); i++) {
        rad_wreg32(rs, 0x2a44, cayman_mc_io[i][0]);
        rad_wreg32(rs, 0x2a48, cayman_mc_io[i][1]);
    }
    for (uint32 i = 0; i < len; i += 4) rad_wreg32(rs, 0x28cc, cayman_be_word(fw+i));
    rad_wreg32(rs, 0x28c8, 8); rad_wreg32(rs, 0x28c8, 4); rad_wreg32(rs, 0x28c8, 1);
    for (unsigned i = 0; i < 100000; i++) {
        v = rad_rreg32(rs, 0x29d0);
        if (v != 0xffffffffu && (v & 0x100) && (rad_rreg32(rs, 0x28c8) & 1)) return 1;
        radeon_udelay(1);
    }
    return -1;
}
/* Upload only: leaves CP halted. Ring setup/start and validation are separate. */
int radeon_cayman_cp_upload(struct RadeonState *rs)
{
    uint32 pn, mn;
    const uint8 *pfp, *me;
    if (rs->chip != CHIP_CAYMAN || rs->shared || !rs->mmio_base || rs->mmio_size < 0x20000) return -1;
    if (rad_rreg32(rs, 0x8010) & 0x80000000u) return -1;
    pfp = radeon_si_fw_blob("CAYMAN_pfp", &pn); me = radeon_si_fw_blob("CAYMAN_me", &mn);
    if (!pfp || !me || pn != 8704 || mn != 8704) return -1;
    rad_wreg32(rs, 0x86d8, 0x14000000u);
    rad_wreg32(rs, 0xc150, 0);
    for (uint32 i = 0; i < pn; i += 4) rad_wreg32(rs, 0xc154, cayman_be_word(pfp+i));
    rad_wreg32(rs, 0xc150, 0); rad_wreg32(rs, 0xc15c, 0);
    for (uint32 i = 0; i < mn; i += 4) rad_wreg32(rs, 0xc160, cayman_be_word(me+i));
    rad_wreg32(rs, 0xc150, 0); rad_wreg32(rs, 0xc15c, 0); rad_wreg32(rs, 0xc158, 0);
    return 0;
}

#else
int radeon_cayman_mc_load(struct RadeonState *rs)
{ return -1; }

int radeon_cayman_cp_upload(struct RadeonState *rs)
{ return -1; }

#endif
#if RAD_BUILD_SI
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
    uint32 len = b->data ? (uint32)(b->end - b->data) : 0;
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
    case CHIP_TAHITI:   b = FW_LOAD(tahiti, mc);   break;
    case CHIP_PITCAIRN: b = FW_LOAD(pitcairn, mc); break;
    case CHIP_VERDE:    b = FW_LOAD(verde, mc);    break;
    case CHIP_OLAND:    b = FW_LOAD(oland, mc);    break;
    case CHIP_HAINAN:   b = FW_LOAD(hainan, mc);   break;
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
    uint32 len = b.data ? (uint32)(b.end - b.data) : 0;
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
#else
int radeon_si_mc_load_microcode(struct RadeonState *rs)
{ return -1; }

#endif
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
    bool             client_state;  /* restore the native 2D context at the next native draw */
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


#if RAD_BUILD_NI || RAD_BUILD_SI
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

#if RAD_BUILD_SI
static uint32 order_base_2(uint32 n)
{
    uint32 o = 0;
    while ((1u << o) < n) o++;
    return o;
}
#endif

#endif
#if RAD_BUILD_SI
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

#else

#endif
#if RAD_BUILD_NI || RAD_BUILD_SI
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

#endif
#if RAD_BUILD_SI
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
    case CHIP_TAHITI:   fw[0] = FW_LOAD(tahiti, pfp);   fw[1] = FW_LOAD(tahiti, me);   fw[2] = FW_LOAD(tahiti, ce);   break;
    case CHIP_PITCAIRN: fw[0] = FW_LOAD(pitcairn, pfp); fw[1] = FW_LOAD(pitcairn, me); fw[2] = FW_LOAD(pitcairn, ce); break;
    case CHIP_VERDE:    fw[0] = FW_LOAD(verde, pfp);    fw[1] = FW_LOAD(verde, me);    fw[2] = FW_LOAD(verde, ce);    break;
    case CHIP_OLAND:    fw[0] = FW_LOAD(oland, pfp);    fw[1] = FW_LOAD(oland, me);    fw[2] = FW_LOAD(oland, ce);    break;
    case CHIP_HAINAN:   fw[0] = FW_LOAD(hainan, pfp);   fw[1] = FW_LOAD(hainan, me);   fw[2] = FW_LOAD(hainan, ce);   break;
    default:
        DRAD("gfx: graphics engine start is implemented for Southern Islands only");
        return FALSE;
    }
    if (!fw[0].data || !fw[1].data || !fw[2].data) return FALSE;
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

#else
void radeon_si_gfx_set_pre_cp(void (*fn)(void *ctx, uint32 se, uint32 sh_per_se, uint32 cu_per_sh),
                              void *ctx)
{  }

BOOL radeon_si_gfx_init(struct RadeonState *rs, volatile uint32 *ring_cpu,
                        uint64 ring_gpu, uint32 ring_bytes, uint64 rptr_wb_gpu)
{ return FALSE; }

#endif
/* Northern Islands CP: separate from SI shader and submission paths.
 * AMD MIT ni.c cayman_cp_resume/start; three ring bases must be valid
 * before resetting pointers. CP1/2 are empty 4 KiB rings, never submitted. */
#if RAD_BUILD_NI
BOOL radeon_cayman_cp_init(struct RadeonState *rs, volatile uint32 *cpu,
                          uint64 gpu, uint32 bytes, uint64 wb)
{
    static const uint32 base[3]={0xc100,0xc180,0xc194};
    static const uint32 ctl[3]={0xc104,0xc184,0xc198};
    static const uint32 addr[3]={0xc10c,0xc188,0xc19c};
    static const uint32 rp[3]={0x8700,0x86fc,0x86f8};
    static const uint32 wp[3]={0xc114,0xc190,0xc1a4};
    struct radeon_device *rdev=&g_si;
    uint32 saved, i, j, reset=0x4721;
    if (!rs || rs->chip!=CHIP_CAYMAN || rs->shared || !cpu ||
        bytes!=65536 || (gpu&255) || (wb&3) || gpu+bytes>(1ULL<<40) || wb>=(1ULL<<40) ||
        !rs->mmio_base || rs->mmio_size<0x20000 || (rad_rreg32(rs,0x1410)&1) || (rad_rreg32(rs,0x1414)&1) || (rad_rreg32(rs,0x8010)&0x80000000u) ||
        (rad_rreg32(rs,0xd000)&1) || (rad_rreg32(rs,0xd800)&1)) return FALSE;
    R.ready=FALSE;
    rad_wreg32(rs,0x86d8,0x14000000); rad_wreg32(rs,0x8540,0);
    rad_wreg32(rs,0x8020,reset); (void)rad_rreg32(rs,0x8020);
    radeon_udelay(15000); rad_wreg32(rs,0x8020,0); (void)rad_rreg32(rs,0x8020);
    if (radeon_cayman_cp_upload(rs)!=0) return FALSE;
    for(i=0;i<sizeof(*rdev);i++) ((uint8 *)rdev)[i]=0;
    rdev->rs=rs; rdev->family=rs->chip; rdev->usec_timeout=100000;
    R.cpu=cpu; R.gpu=gpu; R.dw=8192; R.wptr=0;
    for(i=0;i<bytes/4;i++) cpu[i]=CP_PACKET2;
    ppc_sync();
    rad_wreg32(rs,0x85bc,0); rad_wreg32(rs,0x85c8,0);
    rad_wreg32(rs,0x8704,0); rad_wreg32(rs,0xc1fc,1u<<27);
    for(i=0;i<3;i++) {
        uint32 c=(i?9:12)|(9<<8)|(2<<16)|(1u<<27);
        rad_wreg32(rs,ctl[i],c);
        rad_wreg32(rs,addr[i],(uint32)wb); rad_wreg32(rs,addr[i]+4,(uint32)(wb>>32));
    }
    for(i=0;i<3;i++) rad_wreg32(rs,base[i],(uint32)((gpu+(i?0x8000+(i-1)*0x1000:0))>>8));
    for(i=0;i<3;i++) {
        uint32 c=rad_rreg32(rs,ctl[i]);
        rad_wreg32(rs,ctl[i],c|(1u<<31)); rad_wreg32(rs,rp[i],0); rad_wreg32(rs,wp[i],0);
        radeon_udelay(1000); rad_wreg32(rs,ctl[i],c);
    }
    ring_write(PACKET3(PACKET3_ME_INITIALIZE,5));
    ring_write(1); ring_write(0); ring_write(7); ring_write(PACKET3_ME_INITIALIZE_DEVICE_ID(1)); ring_write(0); ring_write(0);
    ring_commit(rdev); rad_wreg32(rs,0x86d8,0);
    ring_write(PACKET3(PACKET3_PREAMBLE_CNTL,0)); ring_write(PACKET3_PREAMBLE_BEGIN_CLEAR_STATE);
    for(i=0;i<cayman_default_size;i++) ring_write(cayman_default_state[i]);
    ring_write(PACKET3(PACKET3_PREAMBLE_CNTL,0)); ring_write(PACKET3_PREAMBLE_END_CLEAR_STATE);
    ring_write(PACKET3(PACKET3_CLEAR_STATE,0)); ring_write(0);
    { static const uint32 tail[]={0xc0026f00,0,0,0,0xc0036f00,0xbc4,0xffffffff,0xffffffff,0xffffffff,0xc0026900,0x316,0xe,0x10};
      for(j=0;j<ARRAY_SIZE(tail);j++) ring_write(tail[j]); }
    ring_commit(rdev);
    saved=rad_rreg32(rs,0x8500);
    if (!si_ring_test(rdev)) goto fail;
    for(i=0;i<100000;i++) {
        if(rad_rreg32(rs,0x8700)==(R.wptr&(R.dw-1))) break;
        radeon_udelay(1);
    }
    if(i==100000) goto fail;
    rad_wreg32(rs,0x8500,saved);
    R.ready=TRUE; DRAD("cayman: native CP0 scratch and ring drain PASS"); return TRUE;
fail:
    rad_wreg32(rs,0x86d8,0x14000000); (void)rad_rreg32(rs,0x86d8);
    rad_wreg32(rs,0x8500,saved); DRAD("cayman: CP0 test FAIL, CP halted"); return FALSE;
}

/* Native VLIW4 copy shaders from Linux v3.2 cayman_blit_shaders.c,
 * AMD 2010 MIT (license in cayman_blit_shaders.h).  These are NOT GCN ISA.
 * Shader and vertex bytes use the little-endian variant explicitly,
 * independently of the host and the CP ring swap. */
static const uint32 ni_vs[] = {
    0x00000004,0x80400400,0x0000a03c,0x95000688,
    0x00004000,0x15000688,0x00000000,0x88000000,
    0x04000000,0x67961001,0x00000000,0x00000000,
    0x04000000,0x67961000,0x00000008,0x00000000
};
static const uint32 ni_ps[] = {
    0x00000004,0xa00c0000,0x00000008,0x80400000,
    0x00000000,0x95000688,0x00000000,0x88000000,
    0x00380400,0x00146b10,0x00380000,0x20146b10,
    0x00380400,0x40146b00,0x80380000,0x60146b00,
    0x00000010,0x000d1000,0xb0800000,0x00000000
};
/* Independent experimental point-sampled source/mask PS. Based on the
 * MIT Linux Cayman interpolation and TEX sequence above; two separate
 * TEX clauses preserve the coordinate GPR0. Sample source to GPR1, then
 * replace only its W component from resource 1, using sampler 0.
 * SRC_ALPHA colour blend folds premultiplication into the final draw.
 * R600InstrFormats.td: RESOURCE_ID[15:8], DST_GPR[6:0],
 * DST_SEL_{X,Y,Z,W}[11:9,14:12,17:15,20:18], mask=7;
 * CF export RW_GPR[21:15]. No proprietary shader bytes used. */
#ifndef CAYMAN_MASK_SHADER
#define CAYMAN_MASK_SHADER 1
#endif
#define NI_MASK_PS_OFFSET 8192u
static const uint32 ni_ps_mask[] = {
    0x00000006,0xa00c0000, /* ALU interpolation: 4 slots at word 12 */
    0x0000000a,0x80400000, /* TEX source at word 20 */
    0x0000000c,0x80400000, /* TEX mask at word 24 */
    0x00008000,0x95000688, /* export GPR1 XYZW */
    0x00000000,0x88000000,0,0,
    0x00380400,0x00146b10,0x00380000,0x20146b10,
    0x00380400,0x40146b00,0x80380000,0x60146b00,
    0x00000010,0x000d1001,0xb0800000,0,
    0x00000110,(1u|(7u<<9)|(7u<<12)|(7u<<15)|(3u<<18)),0xb0800000,0
};
static uint32 ni_mask2_modes,ni_mask2_direct_modes,ni_mask2_draws,ni_mask2_direct_draws,ni_mask2_format,ni_mask2_pitch,ni_mask2_height;
static uint32 ni_mask2_width,ni_mask2_logical_height;
static uint64 ni_mask2_gpu;
static BOOL ni_state_mask2, ni_optional95_blacklisted;
static volatile uint32 *ni_shader_cpu;
static uint64 ni_shader_gpu;
static uint32 ni_comp_modes, ni_rm_seq, ni_ext_modes, ni_direct_modes, ni_raster_modes;
static uint32 ni_dest_modes[6];
static BOOL ni_direct_testing;
static BOOL ni_fast_raster;
static uint32 ni_fast_comp_modes;
static BOOL ni_fast_ext, ni_queue_private, ni_batch_bilinear;
/* Keep only the invariant native draw state across completed batches.
 * External IBs can change it; every non-batched draw restores it. */
static BOOL ni_cache_state, ni_state_valid, ni_state_vertex_be;
static uint32 ni_visible_modes, ni_visible_ext_modes, ni_state_loads, ni_visible_draws;
static uint64 ni_vertex_modes,ni_vertex_alpha_modes;
static uint32 ni_direct_draws, ni_direct_batches, ni_comp_fast_strips;
static uint32 ni_batch_count, ni_batch_limit=1;
/* The 16 KB shader reservation contains the legacy 1 KB region plus
 * eight independent vertex slots. No CPU overwrite before a batch fence. */
#define NI_BATCH_VERTEX_OFFSET 1024u
#define NI_BATCH_VERTEX_STRIDE 512u
struct ni_tri_list { const float *v; uint32 n,x0,y0,x1,y1; };
struct ni_draw_rect { uint32 x,w,h; };
/* ni_raw_ok specifically authorizes Mesa: independent linear and tiled
 * conversion tests passed. Pointwise compositing has a separate mask. */
static BOOL ni_raw_ok;
static uint32 ni_linear_mode=1;
static BOOL ni_swap32, ni_vertex_be, ni_native_copy;
static uint32 ni_target_mode;
#ifndef CAYMAN_PIXEL_SHADER
#define CAYMAN_PIXEL_SHADER 1
#endif
static unsigned ni_pixel_src,ni_pixel_dst;
static uint32 ni_pixel_raw_modes,ni_pixel_pairs[NI_PIX_COUNT],ni_pixel_override_pairs[NI_PIX_COUNT],ni_pixel_mask_pairs[NI_PIX_COUNT],ni_pixel_raster_draws,ni_pixel_composite_draws;
static BOOL ni_pixel_blacklisted;

static void ni_ctx(uint32 reg, uint32 count)
{
    ring_write(PACKET3(0x69,count)); ring_write((reg-0x28000)/4);
}
static void ni_cfg(uint32 reg, uint32 value)
{
    ring_write(PACKET3(0x68,1)); ring_write((reg-0x8000)/4); ring_write(value);
}
/* Linux evergreen_blit_kms.c: direct-RB SURFACE_SYNC on Cayman requires
 * CP_COHER_CNTL2 to be set explicitly. NI action bits differ from SI. */
static void ni_surface_sync(uint32 flags, uint64 addr, uint32 bytes)
{
    ni_cfg(0x85e8,0);
    ring_write(PACKET3(0x43,3)); ring_write(flags);
    ring_write(bytes==0xffffffffu?0xffffffffu:(bytes+255)/256); ring_write((uint32)(addr>>8)); ring_write(10);
}
static uint32 ni_float(float f)
{
    union { float f; uint32 u; } v; v.f=f; return v.u;
}
static void ni_le_word(volatile uint32 *dst, uint32 v)
{
    volatile uint8 *p=(volatile uint8 *)dst;
    p[0]=(uint8)v; p[1]=(uint8)(v>>8); p[2]=(uint8)(v>>16); p[3]=(uint8)(v>>24);
}
/* Linux cayman_fence_ring_emit: full surface sync, then EOP cache flush
 * and a 32-bit memory write. No interrupt until NI IH is implemented. */
#define NI_FENCE_WORD 192u
#define NI_SHADER_PRIVATE_BYTES (NI_MASK_PS_OFFSET+256u)
#define NI_FENCE_COOKIE 0x13579bdfu
static uint32 ni_read_le_word(volatile uint32 *src)
{
    volatile uint8 *p=(volatile uint8 *)src;
    return (uint32)p[0] | ((uint32)p[1]<<8) | ((uint32)p[2]<<16) | ((uint32)p[3]<<24);
}
static void ni_emit_draw_fence(void)
{
    uint64 addr=ni_shader_gpu+NI_FENCE_WORD*4u;
    ni_surface_sync((1u<<31)|(1u<<20)|(1u<<23)|(1u<<27),0,0xffffffffu);
    ring_write(PACKET3(0x47,4)); ring_write(0x14|(5u<<8));
    ring_write((uint32)addr); ring_write(((uint32)(addr>>32)&255u)|(1u<<29));
    ring_write(NI_FENCE_COOKIE); ring_write(0);
}
static BOOL ni_wait_draw(struct RadeonState *rs)
{
    for (unsigned i=0;i<100000;i++) {
        if (rad_rreg32(rs,0x8700)==(R.wptr&(R.dw-1)) &&
            !(rad_rreg32(rs,0x8010)&0x80000000u)) {
            /* nid.h / radeon_ring_commit: HDP memory coherency, not 0x2f30. */
            rad_wreg32(rs,HDP_MEM_COHERENCY_FLUSH_CNTL,1);
            (void)rad_rreg32(rs,HDP_MEM_COHERENCY_FLUSH_CNTL);
            ppc_sync();
            if(ni_read_le_word(ni_shader_cpu+NI_FENCE_WORD)==NI_FENCE_COOKIE) return TRUE;
        }
        radeon_udelay(1);
    }
    DRAD("cayman: VLIW4 draw fence timeout (read 0x%08lx, expected 0x%08lx), CP halted (DMA unchanged)",
         (unsigned long)ni_read_le_word(ni_shader_cpu+NI_FENCE_WORD), (unsigned long)NI_FENCE_COOKIE);
    rad_wreg32(rs,0x86d8,0x14000000); (void)rad_rreg32(rs,0x86d8);
    R.ready=FALSE; ni_comp_modes=0; ni_raster_modes=0; ni_state_valid=FALSE; return FALSE;
}

/* Native synchronous NI CP operations, with a VRAM EOP fence. */
BOOL radeon_cayman_cp_idle(struct RadeonState *rs)
{
    return rs && rs->chip==CHIP_CAYMAN && !rs->shared && g_si.rs==rs && R.ready &&
        ni_shader_cpu && !ni_batch_count && rad_rreg32(rs,0x8700)==(R.wptr&(R.dw-1)) &&
        !(rad_rreg32(rs,0x8010)&0x80000000u);
}
static void ni_begin_work(void)
{
    ni_le_word(ni_shader_cpu+NI_FENCE_WORD,0); ppc_sync();
}
BOOL radeon_cayman_cp_copy(struct RadeonState *rs,uint64 src,uint64 dst,uint32 bytes)
{
    if (!radeon_cayman_cp_idle(rs) || !bytes || bytes>0x1fffffu ||
        ((src|dst|bytes)&3u) || src+bytes>(1ULL<<40) || dst+bytes>(1ULL<<40) ||
        (src<dst+bytes && dst<src+bytes)) return FALSE;
    ni_begin_work();
    ni_surface_sync((1u<<31)|(1u<<20)|(1u<<23)|(1u<<27),0,0xffffffffu);
    ring_write(PACKET3(0x41,4)); ring_write((uint32)src);
    ring_write((uint32)(src>>32)|(1u<<31)); ring_write((uint32)dst);
    ring_write((uint32)(dst>>32)); ring_write(bytes);
    ni_emit_draw_fence(); ring_commit(&g_si); return ni_wait_draw(rs);
}
/* Gather/scatter rows without one fence per row. The individual packets
 * are the same as the verified native CP DMA; wait before rendering.
 * At most 512*6 dwords plus fences fit in the 8192-dword ring. */
BOOL radeon_cayman_cp_copy_rows(struct RadeonState *rs,uint64 src,uint32 sp,uint64 dst,uint32 dp,
                         uint32 row,uint32 h)
{
    uint64 sl,dl;
    if(!radeon_cayman_cp_idle(rs) || !row || !h || row>0x1fffffu || sp<row || dp<row ||
       ((src|dst|sp|dp|row)&3u) || src>=(1ULL<<40) || dst>=(1ULL<<40)) return FALSE;
    sl=(uint64)(h-1)*sp+row; dl=(uint64)(h-1)*dp+row;
    if(sl>(1ULL<<40)-src || dl>(1ULL<<40)-dst || (src<dst+dl && dst<src+sl)) return FALSE;
    if(sp==row && dp==row && sl<=0x1fffffu) return radeon_cayman_cp_copy(rs,src,dst,(uint32)sl);
    while(h) {
        unsigned n=h>512?512:h;
        ni_begin_work();
        ni_surface_sync((1u<<31)|(1u<<20)|(1u<<23)|(1u<<27),0,0xffffffffu);
        for(unsigned i=0;i<n;i++) {
            ring_write(PACKET3(0x41,4)); ring_write((uint32)src);
            ring_write((uint32)(src>>32)|(1u<<31)); ring_write((uint32)dst);
            ring_write((uint32)(dst>>32)); ring_write(row);
            src+=sp; dst+=dp;
        }
        ni_emit_draw_fence(); ring_commit(&g_si);
        if(!ni_wait_draw(rs)) return FALSE;
        h-=n;
    }
    return TRUE;
}
BOOL radeon_cayman_client_ib(struct RadeonState *rs,uint64 addr,uint32 ndw,uint32 *seq)
{
    if (!seq || !radeon_cayman_cp_idle(rs) || !ndw || ndw>0x40000u ||
        (addr&3u) || addr+(uint64)ndw*4>(1ULL<<40)) return FALSE;
    ni_begin_work();
    ni_surface_sync((1u<<31)|(1u<<20)|(1u<<23)|(1u<<27),0,0xffffffffu);
    ring_write(PACKET3(0x18,0)); ring_write(1);
    ni_state_valid=FALSE; /* a client may modify every graphics register */
    ring_write(PACKET3(0x32,2)); ring_write((uint32)addr|2u); /* PPC BE IB */
    ring_write((uint32)(addr>>32)&255u); ring_write(ndw); /* VMID 0 */
    ni_emit_draw_fence(); ring_commit(&g_si);
    if (!ni_wait_draw(rs)) return FALSE;
    if (++ni_rm_seq==0) ++ni_rm_seq;
    *seq=ni_rm_seq; return TRUE;
}
BOOL radeon_cayman_seq_done(struct RadeonState *rs,uint32 seq)
{
    return radeon_cayman_render_ok(rs) && (!seq || (int32)(ni_rm_seq-seq)>=0);
}
BOOL radeon_cayman_render_ok(struct RadeonState *rs)
{
    /* Readiness, not transient idle status: callers serialize actual IBs. */
    return rs && rs->chip==CHIP_CAYMAN && !rs->shared && g_si.rs==rs && R.ready && ni_raw_ok;
}

/* Straight or premultiplied ARGB8888 texture, validated linear surfaces.
 * Blend factors and write mask are selected by the staged compositor.
 * Source and target must not alias. Caller serializes DMA. */
static BOOL ni_draw_tex_geom(struct RadeonState *rs, uint64 src, uint64 dst,
                       uint32 w, uint32 h, uint32 blend, uint32 mask,
                       uint32 sw, uint32 sh, uint32 pw, uint32 ph,
                       float sx, float sy, float ex, float ey, BOOL bil,
                       BOOL force_alpha, const float *color, unsigned mask_format, uint32 raster,
                       const struct ni_draw_rect *rect, const struct ni_tri_list *tri)
{
    struct radeon_device *rdev=&g_si;
    uint32 bytes, sbytes, br, tl, i, banks, texsel;
    uint32 nv=tri?tri->n*3u:3u;
    BOOL batch=rect!=NULL, in_batch=batch && ni_batch_count!=0;
    BOOL mask2=ni_mask2_format!=0;
    BOOL reuse=(in_batch || ((batch || mask2) && ni_cache_state && ni_state_valid && ni_state_vertex_be==ni_vertex_be)) && ni_state_mask2==mask2;
    if(in_batch && ni_state_mask2!=mask2) return FALSE;
    uint32 vx=rect?rect->x:0, vw0=rect?rect->w:w, vh0=rect?rect->h:h;
    uint32 vo=rect?NI_BATCH_VERTEX_OFFSET+ni_batch_count*NI_BATCH_VERTEX_STRIDE:512u;
    uint64 base, end;
    if (!rs || rs->chip!=CHIP_CAYMAN || rs->shared || rdev->rs!=rs || !R.ready ||
        !ni_shader_cpu || !rs->cayman_tiling_valid || !w || !h || w>2048 || h>2048 || (w&(batch?7u:63u)) || (h&7) ||
        (batch && (!vw0 || !vh0 || vx>w || vw0>w-vx || vh0>h || ni_batch_count>=NI_RASTER_BATCH)) ||
        (!batch && ni_batch_count) ||
        (tri && (!batch || !tri->v || !tri->n || tri->n>NI_VERTEX_CHUNK ||
         tri->x0>=tri->x1 || tri->y0>=tri->y1 || tri->x1>w || tri->y1>h)) ||
        !sw || !sh || sw>pw || sh>ph || pw>2048 || ph>2048 ||
        !radeon_cayman_surface_valid(rs->cayman_tile_config,ni_linear_mode,src,pw,ph) ||
        !radeon_cayman_surface_valid(rs->cayman_tile_config,ni_target_mode,dst,w,h) ||
        (ni_swap32 && ni_target_mode==0)) return FALSE;
    banks=((rs->cayman_tile_config>>4)&15u)+1u; /* MC 4/8/16 banks -> descriptor 1/2/3 */
    if (banks>3) return FALSE;
    if(mask_format && (ni_linear_mode!=0 || ni_swap32 || ni_native_copy || mask_format>5)) return FALSE;
    if((ni_pixel_src || ni_pixel_dst) && (ni_linear_mode || ni_target_mode || ni_swap32 || ni_native_copy || mask_format)) return FALSE;
    bytes=w*h*radeon_ni_pixel_bytes(ni_pixel_dst);
    sbytes=pw*ph*(mask_format==1?1u:radeon_ni_pixel_bytes(ni_pixel_src));
    if ((!batch && (bytes>0x100000 || sbytes>0x100000)) || src+sbytes<src || dst+bytes<dst ||
        (src<dst+bytes && dst<src+sbytes)) return FALSE;
    base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24;
    end=base+rs->vram_aperture;
    if(mask2) {
        uint64 mb=(uint64)ni_mask2_pitch*ni_mask2_height*(ni_mask2_format==1?1u:4u);
        if(bil || force_alpha || color || mask_format || ni_mask2_format>5 ||
           ni_mask2_width!=sw || ni_mask2_logical_height!=sh || !mb || mb>0x100000u ||
           ni_mask2_gpu<base || ni_mask2_gpu>=end || mb>end-ni_mask2_gpu ||
           !radeon_cayman_surface_valid(rs->cayman_tile_config,0,ni_mask2_gpu,ni_mask2_pitch,ni_mask2_height) ||
           (ni_mask2_gpu<dst+bytes && dst<ni_mask2_gpu+mb) ||
           (ni_mask2_gpu<ni_shader_gpu+NI_SHADER_PRIVATE_BYTES && ni_shader_gpu<ni_mask2_gpu+mb)) return FALSE;
    }
    if (src<base || dst<base || src+sbytes>end || dst+bytes>end ||
        ni_shader_gpu<base || ni_shader_gpu+NI_SHADER_PRIVATE_BYTES>end ||
        (src<ni_shader_gpu+NI_SHADER_PRIVATE_BYTES && ni_shader_gpu<src+sbytes) ||
        (dst<ni_shader_gpu+NI_SHADER_PRIVATE_BYTES && ni_shader_gpu<dst+bytes) ||
        (!in_batch && (rad_rreg32(rs,0x8700)!=(R.wptr&(R.dw-1)) ||
        (rad_rreg32(rs,0x8010)&0x80000000u)))) return FALSE;
    /* Three vertices (x,y,s,t), RECTLIST as in the Linux blit path. */
    volatile uint32 *v=ni_shader_cpu+vo/4;
    uint32 vh=ni_float((float)vh0), vw=ni_float((float)(vx+vw0)), vx0=ni_float((float)vx);
    const uint32 vertices[12]={vx0,0,ni_float(sx),ni_float(sy),vx0,vh,ni_float(sx),ni_float(ey),vw,vh,ni_float(ex),ni_float(ey)};
    /* Linux v3.2 cayman_blit_shaders.c uses endian=8in32 in each
     * VTX instruction on PPC, paired with SQ_VTXC_ENDIAN_SWAP(2).
     * The fetch instructions remain little-endian machine code. */
    if(!reuse) {
        ni_le_word(ni_shader_cpu+10,ni_vertex_be?0x00020000u:0u);
        ni_le_word(ni_shader_cpu+14,ni_vertex_be?0x00020008u:8u);
    }
    for(i=0;i<nv*4;i++) {
        uint32 word=tri?ni_float(tri->v[i]):vertices[i];
        if(batch && ni_vertex_be) radeon_ni_store_be(v+i,word);
        else if(ni_vertex_be) {
            volatile uint8 *p=(volatile uint8 *)(v+i); uint32 q=word;
            p[0]=(uint8)(q>>24); p[1]=(uint8)(q>>16); p[2]=(uint8)(q>>8); p[3]=(uint8)q;
        } else ni_le_word(v+i,word);
    }
    if(!in_batch) ni_le_word(ni_shader_cpu+NI_FENCE_WORD,0);
    ppc_sync();
    if(!reuse) {
    ++ni_state_loads;
    ring_write(PACKET3(0x12,0)); ring_write(0); /* CLEAR_STATE */
    ring_write(0xc0012800); ring_write(0x80000000); ring_write(0x80000000);
    ring_write(0xc0026f00); ring_write(0); ring_write(0); ring_write(0);
    ring_write(0xc0036e00); ring_write(0); ring_write(0x12|(bil?((1u<<9)|(1u<<11)):0)); ring_write(0); ring_write(0);
    ring_write(PACKET3(0x18,0)); ring_write(1);
    for(i=0;i<cayman_default_size;i++) ring_write(cayman_default_state[i]);
    ni_ctx(0x2885c,3); ring_write((uint32)(ni_shader_gpu>>8)); ring_write(2); ring_write(0);
    ni_ctx(0x28840,4); ring_write((uint32)((ni_shader_gpu+(mask2?NI_MASK_PS_OFFSET:256))>>8)); ring_write(mask2?2:1); ring_write(0); ring_write(2);
    ni_surface_sync(1u<<27,ni_shader_gpu,512);
    if(mask2) ni_surface_sync(1u<<27,ni_shader_gpu+NI_MASK_PS_OFFSET,256);
    } else if(ni_batch_bilinear!=bil) {
        ring_write(0xc0036e00); ring_write(0);
        ring_write(0x12|(bil?((1u<<9)|(1u<<11)):0)); ring_write(0); ring_write(0);
    }
    ni_batch_bilinear=bil;
    ni_state_valid=(batch || mask2) && ni_cache_state;
    ni_state_vertex_be=ni_vertex_be; ni_state_mask2=mask2;
    ring_write(PACKET3(0x6d,8)); ring_write(0x580);
    ring_write((uint32)(ni_shader_gpu+vo)); ring_write(nv*16u-1);
    ring_write((uint32)((ni_shader_gpu+vo)>>32)|(16u<<8)|(ni_vertex_be?(2u<<30):0));
    ring_write((1u<<6)|(2u<<9)|(3u<<12)); ring_write(0); ring_write(0); ring_write(0); ring_write(3u<<30);
    ni_surface_sync((1u<<24)|(1u<<23),ni_shader_gpu+(vo&~255u),tri?NI_BATCH_VERTEX_STRIDE:256);
    ni_surface_sync(1u<<23,src,sbytes);
    ring_write(PACKET3(0x6d,8)); ring_write(0);
    ring_write(1|((ni_linear_mode!=2?1u:0u)<<5)|((pw/8-1)<<6)|((sw-1)<<18));
    ring_write((sh-1)|(ni_linear_mode<<28));
    ring_write((uint32)(src>>8)); ring_write((uint32)(src>>8));
    /* ARGB bytes: texture returns R,G,B,A through Y,Z,W,X. */
    /* Explicit byte-order pairs: ARGB bytes unswapped -> YZWX, or
     * reversed by 8-in-32 -> ZYXW. Both represent RGBA to the shader. */
    texsel=ni_native_copy?((1u<<19)|(2u<<22)|(3u<<25)):
        ni_swap32?((2u<<12)|(2u<<16)|(1u<<19)|(3u<<25)):((1u<<16)|(2u<<19)|(3u<<22));
    /* Native mask textures: scalar A8, or any byte of an unswapped 32-bit
     * mask. RGB=1 and A=mask channel. No host ARGB expansion. */
    if(mask_format) texsel=(5u<<16)|(5u<<19)|(5u<<22)|((mask_format==1?0u:mask_format-2u)<<25);
    if(ni_pixel_src) texsel=radeon_ni_pixel_texsel(ni_pixel_src);
    if(force_alpha) texsel=(texsel&~(7u<<25))|(5u<<25); /* SQ_SEL_1 */
    ring_write(texsel);
    ring_write(0); ring_write(2u<<29); /* 256 B tile split */
    ring_write((ni_pixel_src?radeon_ni_pixel_hwformat(ni_pixel_src):mask_format==1?1u:0x1au)|(banks<<16)|(2u<<30));
    if(mask2) {
        uint32 mb=ni_mask2_pitch*ni_mask2_height*(ni_mask2_format==1?1u:4u);
        ni_surface_sync(1u<<23,ni_mask2_gpu,mb);
        ring_write(PACKET3(0x6d,8)); ring_write(8); /* texture resource 1 */
        ring_write(1|(1u<<5)|((ni_mask2_pitch/8-1)<<6)|((sw-1)<<18));
        ring_write(sh-1); ring_write((uint32)(ni_mask2_gpu>>8)); ring_write((uint32)(ni_mask2_gpu>>8));
        ring_write((5u<<16)|(5u<<19)|(5u<<22)|((ni_mask2_format==1?0u:ni_mask2_format-2u)<<25));
        ring_write(0); ring_write(2u<<29);
        ring_write((ni_mask2_format==1?1u:0x1au)|(banks<<16)|(2u<<30));
    }
    ni_ctx(0x28c60,15); ring_write((uint32)(dst>>8)); ring_write(w/8-1);
    ring_write(w*h/64-1); ring_write(0);
    /* NI: format 0x1a, selected linear layout, ALT_REV, 16bpc export. */
    ring_write(ni_pixel_dst?radeon_ni_pixel_cbinfo(ni_pixel_dst):
        ((ni_swap32?2u:0)|(0x1au<<2)|(ni_target_mode<<8)|
        ((ni_native_copy?0u:ni_swap32?1u:3u)<<15)|(1u<<19)|(1u<<24)));
    /* Mesa evergreen_set_color_surface_common: linear surfaces use
     * non-displayable order, and CB/texture descriptors use actual banks. */
    ring_write((ni_target_mode!=2?1u<<4:0u)|(2u<<5)|(banks<<10));
    ring_write((w-1)|((h-1)<<16));
    /* CMASK disabled; point unused FMASK at the surface itself. */
    ring_write(0); ring_write(0); ring_write((uint32)(dst>>8)); ring_write(w*h/64-1);
    for(i=0;i<4;i++) ring_write(0);
    ni_ctx(0x28238,1); ring_write(mask);
    if(color) { ni_ctx(0x28414,4); for(i=0;i<4;i++) ring_write(ni_float(color[i])); }
    if(raster || batch || mask2) {
        /* NI CB_COLOR_CONTROL: MODE_NORMAL and ROP3, as in the Linux
         * Cayman clear state (0x00cc0010) and the existing SI ROP path. */
        ni_ctx(0x28808,1); ring_write(0x10u|((raster?raster&255u:0xccu)<<16));
    }
    ni_ctx(0x28780,1);
    ring_write(blend);
    tl=tri?tri->x0|(tri->y0<<16):vx;
    br=tri?tri->x1|(tri->y1<<16):(vx+vw0)|(vh0<<16);
    ni_ctx(0x28030,2); ring_write(tl); ring_write(br);
    ni_ctx(0x28240,2); ring_write(0x80000000|tl); ring_write(br);
    ni_ctx(0x28204,2); ring_write(0x80000000|tl); ring_write(br);
    ni_surface_sync((1u<<25)|(1u<<6),dst,bytes);
    ni_cfg(0x8958,tri?4u:0x11u); /* DI_PT_TRILIST / DI_PT_RECTLIST */
    ring_write(PACKET3(0x2a,0)); ring_write(ni_vertex_be?8:0);
    ring_write(PACKET3(0x2f,0)); ring_write(1);
    ring_write(PACKET3(0x2d,1)); ring_write(nv); ring_write(2);
    ni_surface_sync((1u<<25)|(1u<<6),dst,bytes);
    ni_ctx(0x28238,1); ring_write(15);
    if(batch) { ++ni_batch_count; return TRUE; }
    ni_emit_draw_fence();
    ring_commit(rdev);
    return ni_wait_draw(rs);
}

/* Keep all established rectangle users on the identical path. */
static BOOL ni_draw_tex_rect(struct RadeonState *rs,uint64 src,uint64 dst,
                       uint32 w,uint32 h,uint32 blend,uint32 mask,
                       uint32 sw,uint32 sh,uint32 pw,uint32 ph,
                       float sx,float sy,float ex,float ey,BOOL bil,
                       BOOL force_alpha,const float *color,unsigned mask_format,uint32 raster,
                       const struct ni_draw_rect *rect)
{
    return ni_draw_tex_geom(rs,src,dst,w,h,blend,mask,sw,sh,pw,ph,sx,sy,ex,ey,bil,
                           force_alpha,color,mask_format,raster,rect,NULL);
}

static BOOL ni_draw_tex(struct RadeonState *rs,uint64 src,uint64 dst,
                       uint32 w,uint32 h,uint32 blend,uint32 mask,
                       uint32 sw,uint32 sh,uint32 pw,uint32 ph,
                       float sx,float sy,float ex,float ey,BOOL bil,BOOL force_alpha,
                       const float *color,unsigned mask_format,uint32 raster)
{
    struct ni_draw_rect r={0,w,h};
    return ni_draw_tex_rect(rs,src,dst,w,h,blend,mask,sw,sh,pw,ph,sx,sy,ex,ey,bil,force_alpha,color,mask_format,raster,
                            ni_queue_private?&r:NULL);
}
BOOL radeon_cayman_raster_fast(struct RadeonState *rs)
{
    return ni_fast_raster && radeon_cayman_render_ok(rs);
}
uint32 radeon_cayman_raster_pending(struct RadeonState *rs)
{
    return rs && g_si.rs==rs && rs->chip==CHIP_CAYMAN?ni_batch_count:0;
}
void radeon_cayman_raster_stats(struct RadeonState *rs,uint32 *draws,uint32 *batches,uint32 *strips)
{
    *draws=*batches=*strips=0;
    if(rs && g_si.rs==rs && rs->chip==CHIP_CAYMAN) {
        *draws=ni_direct_draws; *batches=ni_direct_batches; *strips=ni_comp_fast_strips;
    }
}
void radeon_cayman_visible_stats(struct RadeonState *rs,uint32 *draws,uint32 *loads)
{
    *draws=*loads=0;
    if(rs && g_si.rs==rs && rs->chip==CHIP_CAYMAN) { *draws=ni_visible_draws; *loads=ni_state_loads; }
}
void radeon_cayman_raster_batch(struct RadeonState *rs,uint32 n)
{
    if(rs && g_si.rs==rs && rs->chip==CHIP_CAYMAN)
        ni_batch_limit=n>NI_RASTER_BATCH?NI_RASTER_BATCH:n?n:1;
}
BOOL radeon_cayman_raster_sync(struct RadeonState *rs)
{
    if(!rs || g_si.rs!=rs || rs->chip!=CHIP_CAYMAN || rs->shared) return FALSE;
    if(!ni_batch_count) return radeon_cayman_cp_idle(rs);
    ni_emit_draw_fence(); ring_commit(&g_si);
    ++ni_direct_batches;
    BOOL ok=ni_wait_draw(rs);
    ni_batch_count=0;
    if(!ok) ni_fast_raster=FALSE;
    return ok;
}
/* Caller holds accel_mutex. Private constant textures are disjoint until
 * the shared batch fence. For VRAM source copies use the bitmap itself. */
static BOOL ni_raster_direct_impl(struct RadeonState *rs,uint64 src,uint32 sp,uint64 dst,uint32 dp,
                       uint32 w,uint32 h,uint8 rop,volatile uint8 *constant_cpu,uint64 constant_gpu,
                       uint32 value,uint64 limit)
{
    struct RadeonNIRasterView dv,sv;
    uint64 base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24;
    if((dp&255u) || (src && (sp&255u)) ||
       !radeon_ni_raster_view(dst,dp,w,h,base,limit,&dv)) return FALSE;
    if(src && !radeon_ni_raster_view(src,sp,w,h,base,limit,&sv)) return FALSE;
    if(!src && !constant_cpu) return FALSE;
    if(ni_batch_count>=ni_batch_limit && !radeon_cayman_raster_sync(rs)) return FALSE;
    if(!src) {
        uint32 at=ni_batch_count*4096u;
        volatile uint8 *c=constant_cpu+at;
        radeon_ni_store_be((volatile uint32 *)c,value);
        sv.base=constant_gpu+at; sv.pitch=128; sv.height=8; sv.x=0;
    }
    struct ni_draw_rect r={dv.x,w,h};
    if(!ni_draw_tex_rect(rs,sv.base,dv.base,dv.pitch,dv.height,0,15,
                         src?sv.pitch:1,src?sv.height:1,sv.pitch,sv.height,
                         (float)sv.x,0,src?(float)(sv.x+w):1.0f,src?(float)h:1.0f,
                         FALSE,FALSE,NULL,0,0x100u|rop,&r)) return FALSE;
    /* Once queued, never replay a potentially committed ROP on failure. */
    ++ni_direct_draws;
    if(ni_batch_count>=ni_batch_limit) (void)radeon_cayman_raster_sync(rs);
    return TRUE;
}
BOOL radeon_cayman_raster_direct(struct RadeonState *rs,uint64 src,uint32 sp,uint64 dst,uint32 dp,
                       uint32 w,uint32 h,uint8 rop,volatile uint8 *constant_cpu,uint64 constant_gpu,
                       uint32 value,uint64 limit)
{
    if(!radeon_cayman_raster_fast(rs) || !(ni_raster_modes&(1u<<(rop&15))) || (rop&15)!=(rop>>4)) return FALSE;
    return ni_raster_direct_impl(rs,src,sp,dst,dp,w,h,rop,constant_cpu,constant_gpu,value,limit);
}

/* Use existing VLIW4 PS/VS and persistent state. Texture and CB descriptors
 * are still emitted for every draw, so changing pixel format does not
 * change the cached shader. No GCN packets or shaders are used here. */
static int ni_pixel_draw_impl(struct RadeonState *rs,uint64 src,uint32 sp,unsigned sf,
        uint64 dst,uint32 dp,unsigned df,uint32 w,uint32 h,uint8 rop,uint32 blend,
        uint32 mask,volatile uint8 *constant_cpu,uint64 constant_gpu,uint32 value,uint64 limit,BOOL override,
        uint64 mg,uint32 mp,unsigned mf)
{
    struct RadeonNIRasterView sv={0},dv={0},mv={0};
    uint64 lo=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24;
    unsigned sb=radeon_ni_pixel_bytes(sf),db=radeon_ni_pixel_bytes(df);
    if(!sb || !db || !radeon_ni_pixel_view(dst,dp,w,h,db,lo,limit,&dv) ||
       (src && !radeon_ni_pixel_view(src,sp,w,h,sb,lo,limit,&sv)) || (!src && !constant_cpu)) return 0;
    if(mg && (!src || override || (mf!=1 && mf!=2) ||
       !radeon_ni_pixel_view(mg,mp,w,h,mf==1?1:4,lo,limit,&mv) || mv.x!=sv.x)) return 0;
    if(ni_batch_count>=ni_batch_limit && !radeon_cayman_raster_sync(rs)) return -1;
    /* The two-texture PS has a different cached state. Complete it before
     * switching back to this single-texture draw. */
    if(ni_batch_count && ni_state_mask2!=(mg!=0) && !radeon_cayman_raster_sync(rs)) return -1;
    if(!src) {
        uint32 at=ni_batch_count*4096u;
        radeon_ni_store_be((volatile uint32 *)(constant_cpu+at),value);
        sv.base=constant_gpu+at; sv.pitch=256/sb; sv.height=8; sv.x=0;
    }
    struct ni_draw_rect r={dv.x,w,h};
    ni_pixel_src=sf; ni_pixel_dst=df;
    if(mg) {
        ni_mask2_gpu=mv.base; ni_mask2_format=mf; ni_mask2_pitch=mv.pitch;
        ni_mask2_height=mv.height; ni_mask2_width=sv.x+w; ni_mask2_logical_height=h;
    }
    BOOL ok=ni_draw_tex_rect(rs,sv.base,dv.base,dv.pitch,dv.height,blend,mask,
        src?sv.x+w:1,src?h:1,sv.pitch,sv.height,
        (float)sv.x,0,src?(float)(sv.x+w):1.0f,src?(float)h:1.0f,FALSE,override,NULL,0,0x100u|rop,&r);
    ni_pixel_src=ni_pixel_dst=ni_mask2_format=0;
    if(!ok) return R.ready?0:-1;
    if(ni_batch_count>=ni_batch_limit && !radeon_cayman_raster_sync(rs)) return -1;
    return 1;
}
uint32 radeon_cayman_pixel_raster_modes(struct RadeonState *rs)
{ return radeon_cayman_raster_fast(rs)?ni_pixel_raw_modes:0; }
int radeon_cayman_pixel_raster(struct RadeonState *rs,uint64 src,uint32 sp,uint64 dst,uint32 dp,
        uint32 w,uint32 h,unsigned bpp,uint8 rop,volatile uint8 *cpu,uint64 cg,uint32 value,uint64 limit)
{
    unsigned f=bpp==1?NI_PIX_RAW8:bpp==2?NI_PIX_RAW16:NI_PIX_COUNT;
    if(f==NI_PIX_COUNT || !(radeon_cayman_pixel_raster_modes(rs)&(1u<<bpp)) ||
       (rop&15)!=(rop>>4) || !(ni_raster_modes&(1u<<(rop&15)))) return 0;
    int result=ni_pixel_draw_impl(rs,src,sp,f,dst,dp,f,w,h,rop,0,radeon_ni_pixel_mask(f),cpu,cg,value,limit,FALSE,0,0,0);
    if(result==1) ++ni_pixel_raster_draws;
    return result;
}
BOOL radeon_cayman_pixel_composite_ok(struct RadeonState *rs,unsigned sf,unsigned df,unsigned op,BOOL override,unsigned mf)
{
    if(!radeon_cayman_raster_fast(rs) || sf>=NI_PIX_COUNT || df>=NI_PIX_COUNT || (op!=1 && op!=3)) return FALSE;
    if(mf) return op==3 && !override && mf<=2 && (ni_pixel_mask_pairs[sf]&(1u<<(df*2+(mf==2))));
    return ((override?ni_pixel_override_pairs[sf]:ni_pixel_pairs[sf])&(1u<<(df*2+(op==3))))!=0;
}
int radeon_cayman_pixel_composite(struct RadeonState *rs,uint64 src,uint32 sp,unsigned sf,
        uint64 dst,uint32 dp,unsigned df,uint32 w,uint32 h,unsigned op,uint64 limit,BOOL override,uint64 mg,uint32 mp,unsigned mf)
{
    if(!radeon_cayman_pixel_composite_ok(rs,sf,df,op,override,mf) || (!!mg != !!mf)) return 0;
    /* Destination is opaque (or IgnoreDestAlpha). Straight SrcOver uses
     * SRC_ALPHA / INV_SRC_ALPHA, with RGB write mask preserving X/alpha. */
    uint32 blend=op==3?RADEON_NI_BLEND_WORD(4,5,0,1,5,0):RADEON_NI_PREMULT_BLEND;
    int result=ni_pixel_draw_impl(rs,src,sp,sf,dst,dp,df,w,h,0xcc,blend,7,NULL,0,0,limit,override,mg,mp,mf);
    if(result==1) ++ni_pixel_composite_draws;
    return result;
}
void radeon_cayman_pixel_stats(struct RadeonState *rs,uint32 *raster,uint32 *comp,uint32 *modes)
{
    *raster=*comp=*modes=0;
    if(rs && rs->chip==CHIP_CAYMAN && g_si.rs==rs) {
        *raster=ni_pixel_raster_draws; *comp=ni_pixel_composite_draws; *modes=ni_pixel_raw_modes;
    }
}
static BOOL ni_draw_ex(struct RadeonState *rs,uint64 src,uint64 dst,
                       uint32 w,uint32 h,uint32 blend,uint32 mask,
                       uint32 sw,uint32 sh,uint32 pw,uint32 ph,
                       float sx,float sy,float ex,float ey,BOOL bil,
                       BOOL force_alpha,const float *color)
{
    return ni_draw_tex(rs,src,dst,w,h,blend,mask,sw,sh,pw,ph,sx,sy,ex,ey,bil,force_alpha,color,0,0);
}

/* Keep the verified register values for the identity/pointwise path. */
static BOOL ni_draw_argb(struct RadeonState *rs,uint64 src,uint64 dst,uint32 w,uint32 h,uint32 blend,BOOL keep_alpha)
{
    return ni_draw_ex(rs,src,dst,w,h,blend,keep_alpha?7:15,w,h,w,h,0,0,(float)w,(float)h,FALSE,FALSE,NULL);
}

/* Native raster operations use the same verified raw ARGB texture/CB
 * pairing. The four channels are storage bytes, not premultiplied colours.
 * For 8/16-bit pixels a dword contains four/two independent pixels. */
static BOOL ni_raster_draw(struct RadeonState *rs,uint64 src,uint64 dst,
                           uint32 w,uint32 h,uint8 rop,BOOL constant)
{
    if(!ni_raw_ok || ni_linear_mode!=0 || ni_target_mode!=0 || ni_swap32 || ni_native_copy ||
       (rop&15)!=(rop>>4)) return FALSE;
    return ni_draw_tex(rs,src,dst,w,h,0,15,constant?1:w,constant?1:h,
                       constant?128:w,constant?8:h,0,0,constant?1.0f:(float)w,
                       constant?1.0f:(float)h,FALSE,FALSE,NULL,0,0x100u|rop);
}
uint32 radeon_cayman_raster_modes(struct RadeonState *rs)
{
    return rs && rs->chip==CHIP_CAYMAN && !rs->shared && g_si.rs==rs && R.ready?ni_raster_modes:0;
}
BOOL radeon_cayman_raster_draw(struct RadeonState *rs,uint64 src,uint64 dst,
                              uint32 w,uint32 h,uint8 rop,BOOL constant)
{
    uint32 modes=radeon_cayman_raster_modes(rs);
    if(!(modes&(1u<<(rop&15))) || (constant && !(modes&NI_RASTER_CONSTANT))) return FALSE;
    return ni_raster_draw(rs,src,dst,w,h,rop,constant);
}

/* Multipass Porter-Duff. Hardware blend cannot multiply both an alpha and
 * an independent Porter-Duff factor in one pass. Premultiply source and
 * destination separately, then blend the two premultiplied surfaces.
 * The result lives in private VRAM until the caller commits it with DMA.
 * No GCN instructions or CPU pixel loops are used in the render path.
 */
#include "radeon/radeon_cayman_mask.h"

/* A native direct-input strip uses the same RECTLIST geometry as the
 * fast raster path, and the same established premultiplied blend. Only
 * private targets are touched until the caller commits the final result.
 * Return -1 for unsupported geometry, 0 for failed rendering, 1 for OK. */
/* Visible ARGB destination (IgnoreDestAlpha): its RGB is already treated
 * as opaque by graphics.library. Straight source-over needs exactly one
 * hardware blend, not a read/copy/premultiply/writeback of the destination.
 * A premultiplied prepared source uses ONE, INV_SRC_ALPHA. For point-filtered
 * straight source use SRC_ALPHA, INV_SRC_ALPHA. The alpha byte is preserved.
 * Return 0 if unsupported BEFORE drawing, 1 if complete, -1 if a submitted
 * write failed. The caller must never replay the latter on the CPU. */
static int ni_visible_draw(struct RadeonState *rs,uint64 src,uint32 sp,uint32 sw,uint32 sh,
                          uint64 dst,uint32 dp,uint32 w,uint32 h,
                          float sx,float sy,float stepx,float stepy,BOOL override,BOOL premult,BOOL defer)
{
    struct RadeonNIRasterView sv,dv;
    uint64 base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24, end=base+rs->vram_aperture;
    if(!radeon_cayman_render_ok(rs) || (!ni_batch_count && !radeon_cayman_cp_idle(rs)) ||
       (!defer && ni_batch_count) || ni_linear_mode!=0 || ni_target_mode!=0 || ni_swap32 || ni_native_copy ||
       ((sp|dp)&255u) || !radeon_ni_raster_view(src,sp,sw,sh,base,end,&sv) ||
       !radeon_ni_raster_view(dst,dp,w,h,base,end,&dv) ||
       !(sx>=0 && sy>=0 && stepx>0 && stepy>0 && stepx<32768 && stepy<32768 &&
         sx+(w-0.5f)*stepx<sw && sy+(h-0.5f)*stepy<sh)) return 0;
    if(ni_batch_count>=ni_batch_limit && !radeon_cayman_raster_sync(rs)) return -1;
    struct ni_draw_rect r={dv.x,w,h};
    uint32 blend=RADEON_NI_BLEND_WORD(premult?1:4,5,0,1,5,0);
    if(!ni_draw_tex_rect(rs,sv.base,dv.base,dv.pitch,dv.height,blend,7,
                       sv.x+sw,sh,sv.pitch,sv.height,
                       sv.x+sx,sy,sv.x+sx+w*stepx,sy+h*stepy,
                       FALSE,override,NULL,0,0,&r)) return 0;
    if((!defer || ni_batch_count>=ni_batch_limit) && !radeon_cayman_raster_sync(rs)) return -1;
    ++ni_visible_draws;
    return 1;
}
int radeon_cayman_composite_visible(struct RadeonState *rs,uint64 src,uint32 sp,uint32 sw,uint32 sh,
                          uint64 dst,uint32 dp,uint32 w,uint32 h,
                          float sx,float sy,float stepx,float stepy,BOOL override)
{
    unsigned mode=(stepx!=1.0f || stepy!=1.0f || sx!=0.0f || sy!=0.0f?1u:0u)|(override?2u:0u);
    if(!radeon_cayman_render_ok(rs) || !(ni_visible_modes&(1u<<mode))) return 0;
    return ni_visible_draw(rs,src,sp,sw,sh,dst,dp,w,h,sx,sy,stepx,stepy,override,FALSE,TRUE);
}

/* Linux Cayman texture/CB descriptors and the existing VLIW4 copy VS/PS.
 * Native triangle coverage replaces the SI general shader edge tests; the
 * source alpha and blend equations remain those of comp_vertices(). */
static BOOL ni_vertex_layout(struct RadeonState *rs,const struct RadeonNIVertexDraw *p)
{
    if(!p || !radeon_cayman_render_ok(rs) || ni_linear_mode || ni_target_mode || ni_swap32 || ni_native_copy ||
       p->op>12 || !(p->alpha>=0.0f && p->alpha<=1.0f) || !p->sw || !p->sh || !p->dw || !p->dh ||
       p->sw>2048 || p->sh>2048 || p->dw>2048 || p->dh>2048 ||
       p->sp<p->sw*4 || p->dp<p->dw*4 || p->sp>8192 || p->dp>8192 ||
       ((p->sp|p->dp|p->src|p->dst)&255u) ||
       p->x0>=p->x1 || p->y0>=p->y1 || p->x1>p->dw || p->y1>p->dh) return FALSE;
    uint64 lo=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24,hi=lo+rs->vram_aperture;
    uint64 sb=(uint64)p->sp*((p->sh+7u)&~7u), db=(uint64)p->dp*((p->dh+7u)&~7u);
    if(p->src<lo || p->src>=hi || sb>hi-p->src || p->dst<lo || p->dst>=hi || db>hi-p->dst ||
       (p->src<p->dst+db && p->dst<p->src+sb)) return FALSE;
    uint64 temp_size=sb*radeon_ni_vertex_temp_planes(p);
    if(temp_size &&
       (!p->temp || (p->temp&255u) || temp_size>p->temp_bytes || p->temp<lo || p->temp>=hi || temp_size>hi-p->temp ||
        (p->temp<p->src+sb && p->src<p->temp+temp_size) || (p->temp<p->dst+db && p->dst<p->temp+temp_size))) return FALSE;
    return TRUE;
}
static BOOL ni_vertex_prepare(struct RadeonState *rs,struct RadeonNIVertexDraw *p)
{
    if(!ni_vertex_layout(rs,p)) return FALSE;
    if(!radeon_ni_vertex_needs_temp(p)) return TRUE;
    /* Filter premultiplied RGBA, never interpolate straight RGB first.
     * Private surface is read by subsequent ordered CP draws in this batch.
     * Finish before reusing shared staging/scratch for other operations. */
    if(!radeon_cayman_raster_sync(rs)) return FALSE;
    struct ni_draw_rect r={0,p->sw,p->sh};
    uint64 at=p->temp;
    if(p->alpha!=1.0f) {
        const float color[4]={1.0f,1.0f,1.0f,p->alpha};
        if(!ni_draw_tex_rect(rs,p->src,at,p->sp/4,(p->sh+7u)&~7u,
                             RADEON_NI_BLEND_WORD(13,0,0,19,0,0),15,
                             p->sw,p->sh,p->sp/4,(p->sh+7u)&~7u,0,0,(float)p->sw,(float)p->sh,
                             FALSE,p->override_alpha,color,0,0,&r)) return FALSE;
        p->src=at;
        at+=(uint64)p->sp*((p->sh+7u)&~7u);
    }
    if(radeon_ni_vertex_premult(p)) {
        if(!ni_draw_tex_rect(rs,p->src,at,p->sp/4,(p->sh+7u)&~7u,RADEON_NI_PREMULT_BLEND,15,
                             p->sw,p->sh,p->sp/4,(p->sh+7u)&~7u,0,0,(float)p->sw,(float)p->sh,
                             FALSE,FALSE,NULL,0,0,&r)) return FALSE;
        p->src=at;
    }
    return TRUE;
}
static int ni_vertex_draw(struct RadeonState *rs,const struct RadeonNIVertexDraw *p,const float *v,uint32 n)
{
    if(!p || !v || !n || n>NI_VERTEX_CHUNK || !radeon_cayman_render_ok(rs)) return 0;
    if(ni_batch_count>=ni_batch_limit && !radeon_cayman_raster_sync(rs)) return -1;
    struct ni_draw_rect r={0,p->dw,p->dh};
    const struct ni_tri_list tri={v,n,p->x0,p->y0,p->x1,p->y1};
    uint32 blend;
    if (!(radeon_ni_vertex_premult(p)?radeon_ni_pd_blend(p->op,TRUE,&blend):
                                       radeon_ni_pd_fused_blend(p->op,TRUE,&blend))) return 0;
    if(!ni_draw_tex_geom(rs,p->src,p->dst,p->dp/4,(p->dh+7u)&~7u,blend,7,
                         p->sw,p->sh,p->sp/4,(p->sh+7u)&~7u,0,0,0,0,p->bil,p->override_alpha && p->alpha==1.0f,NULL,0,0,&r,&tri)) return 0;
    if(ni_batch_count>=ni_batch_limit && !radeon_cayman_raster_sync(rs)) return -1;
    return 1;
}
uint64 radeon_cayman_vertex_modes(struct RadeonState *rs)
{ return radeon_cayman_render_ok(rs)?ni_vertex_modes:0; }
BOOL radeon_cayman_vertex_mode_ok(struct RadeonState *rs,const struct RadeonNIVertexDraw *p)
{
    return p && radeon_cayman_render_ok(rs) &&
        ((p->alpha==1.0f?ni_vertex_modes:ni_vertex_alpha_modes)&radeon_ni_vertex_mode(p))!=0;
}
BOOL radeon_cayman_vertex_prepare(struct RadeonState *rs,struct RadeonNIVertexDraw *p)
{ return radeon_cayman_vertex_mode_ok(rs,p) && ni_vertex_prepare(rs,p); }
int radeon_cayman_vertex_draw(struct RadeonState *rs,const struct RadeonNIVertexDraw *p,const float *v,uint32 n)
{ return radeon_cayman_vertex_mode_ok(rs,p)?ni_vertex_draw(rs,p,v,n):0; }

static BOOL ni_comp_view_draw(struct RadeonState *rs,const struct RadeonNIRasterView *v,
                              uint64 dst,uint32 pitch,uint32 rows,uint32 w,uint32 h,
                              uint32 blend,BOOL keep)
{
    const struct ni_draw_rect rect={0,w,h};
    return ni_draw_tex_rect(rs,v->base,dst,pitch,rows,blend,keep?7:15,
                            v->pitch,v->height,v->pitch,v->height,(float)v->x,0,
                            (float)(v->x+w),(float)h,FALSE,FALSE,NULL,0,0,&rect);
}
static int ni_comp_fast_strip(struct RadeonState *rs,uint32 op,BOOL keep,uint64 src,uint32 sp,
                              uint64 dst,uint32 dp,uint64 out,uint64 premult,
                              uint32 pw,uint32 rows,uint32 w,uint32 h,uint32 blend)
{
    struct RadeonNIRasterView sv,dv,pm={premult,pw,rows,0};
    uint64 base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24, end=base+rs->vram_aperture;
    uint32 fused;
    if(!ni_raw_ok || ni_linear_mode!=0 || ni_target_mode!=0 || ni_swap32 || ni_native_copy || ni_batch_count ||
       ((sp|dp)&255u) || !radeon_ni_raster_view(src,sp,w,h,base,end,&sv) ||
       !radeon_ni_raster_view(dst,dp,w,h,base,end,&dv)) return -1;
    BOOL ok;
    if(radeon_ni_pd_fused_blend(op,keep,&fused))
        ok=ni_comp_view_draw(rs,&dv,out,pw,rows,w,h,keep?RADEON_NI_COPY_BLEND:RADEON_NI_PREMULT_BLEND,FALSE) &&
           ni_comp_view_draw(rs,&sv,out,pw,rows,w,h,fused,keep);
    else
        ok=ni_comp_view_draw(rs,&sv,premult,pw,rows,w,h,RADEON_NI_PREMULT_BLEND,FALSE) &&
           ni_comp_view_draw(rs,&dv,out,pw,rows,w,h,keep?RADEON_NI_COPY_BLEND:RADEON_NI_PREMULT_BLEND,FALSE) &&
           ni_comp_view_draw(rs,&pm,out,pw,rows,w,h,blend,keep);
    BOOL done=radeon_cayman_raster_sync(rs);
    if(ok && done) { ++ni_comp_fast_strips; return 1; }
    return 0;
}

static BOOL ni_composite_render(struct RadeonState *rs, uint32 op, BOOL keep,
                                uint64 src, uint64 dst, uint64 out,
                                uint64 temp, uint32 temp_bytes, uint32 sp, uint32 dp,
                                uint32 w, uint32 h)
{
    uint32 blend, rowbytes, rows, y, plane, bytes, ph, pw;
    uint64 base,end,sl,dl;
    rowbytes=radeon_cayman_packed_pitch(w); ph=radeon_cayman_packed_height(h);
    if(!radeon_ni_pd_blend(op,keep,&blend) || !rowbytes || !ph || !rs->cayman_tiling_valid ||
        ni_linear_mode!=ni_target_mode || ni_native_copy || sp<w*4 || dp<w*4 ||
        ((src|dst|sp|dp)&3u) || ((out|temp)&511u)) return FALSE;
    pw=rowbytes/4; bytes=rowbytes*ph;
    if(bytes>0x100000u) return FALSE;
    base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24;
    end=base+rs->vram_aperture;
    sl=(uint64)(h-1)*sp+w*4; dl=(uint64)(h-1)*dp+w*4;
    /* Validate every original and private range before queuing writes. */
    if((!(src>=base && src<end && sl<=end-src) && !radeon_si_gart_range(src,sl)) ||
       (!(dst>=base && dst<end && dl<=end-dst) && !radeon_si_gart_range(dst,dl)) ||
       out<base || temp<base || out>=end || temp>=end || bytes>end-out || temp_bytes>end-temp ||
       (src<dst+dl && dst<src+sl) || (src<out+bytes && out<src+sl) ||
       (dst<out+bytes && out<dst+dl) || (temp<src+sl && src<temp+temp_bytes) ||
       (temp<dst+dl && dst<temp+temp_bytes) || (temp<out+bytes && out<temp+temp_bytes)) return FALSE;
    /* GPU-only staging: arbitrary P96 pitches / dword-aligned positions
     * become three aligned private strips. The third is premultiplied S.
     * For the 1D fallback the same tile permutation is applied to every
     * strip, so only pointwise operators are allowed, not scaling/rotation
     * or coordinate-dependent rendering. Mesa requires direct linear tests. */
    plane=(temp_bytes/3)&~511u;
    rows=(plane/rowbytes)&~7u;
    if (!rows) return FALSE;
    if (rows>ph) rows=ph;
    if(!radeon_cayman_surface_valid(rs->cayman_tile_config,ni_target_mode,out,pw,ph) ||
       !radeon_cayman_surface_valid(rs->cayman_tile_config,ni_target_mode,temp,pw,rows)) return FALSE;
    for (y=0;y<ph;y+=rows) {
        uint32 n=ph-y<rows?ph-y:rows;
        uint32 valid=h-y<n?h-y:n;
        uint64 off=(uint64)y*rowbytes, ss=temp, dd=temp+plane, premult=temp+2u*plane;
        uint64 sg=src+(uint64)y*sp,dg=dst+(uint64)y*dp;
        if(ni_fast_comp_modes&(1u<<(2*op+(keep?1u:0u)))) {
            int fast=ni_comp_fast_strip(rs,op,keep,sg,sp,dg,dp,out+off,premult,pw,n,w,valid,blend);
            if(fast>0) continue;
            if(fast==0 && !R.ready) return FALSE;
            /* Private output only: unsupported direct geometry is safe to
             * render using the existing staged path. */
        }
        /* Linear, complete, aligned VRAM strips do not need a staging
         * copy. Never bypass it for GART, a tiled permutation, or padding. */
        BOOL direct_s=(ni_direct_testing || (ni_direct_modes&(1u<<(2*op+(keep?1u:0u))))) && ni_raw_ok && ni_linear_mode==0 && !ni_swap32 && valid==n && w==pw && sp==rowbytes &&
            sg>=base && sg<end && (uint64)rowbytes*n<=end-sg && !(sg&255u);
        BOOL direct_d=(ni_direct_testing || (ni_direct_modes&(1u<<(2*op+(keep?1u:0u))))) && ni_raw_ok && ni_linear_mode==0 && !ni_swap32 && valid==n && w==pw && dp==rowbytes &&
            dg>=base && dg<end && (uint64)rowbytes*n<=end-dg && !(dg&255u);
        if(direct_s) ss=sg;
        else if(!radeon_cayman_cp_copy_rows(rs,sg,sp,ss,rowbytes,w*4,valid)) return FALSE;
        if(direct_d) dd=dg;
        else if(!radeon_cayman_cp_copy_rows(rs,dg,dp,dd,rowbytes,w*4,valid)) return FALSE;
        uint32 fused;
        if(direct_s && direct_d && radeon_ni_pd_fused_blend(op,keep,&fused)) {
            if(!ni_draw_argb(rs,dd,out+off,pw,n,keep?RADEON_NI_COPY_BLEND:RADEON_NI_PREMULT_BLEND,FALSE) ||
               !ni_draw_argb(rs,ss,out+off,pw,n,fused,keep)) return FALSE;
        } else if(!ni_draw_argb(rs,ss,premult,pw,n,RADEON_NI_PREMULT_BLEND,FALSE) ||
           !ni_draw_argb(rs,dd,out+off,pw,n,
                          keep?RADEON_NI_COPY_BLEND:RADEON_NI_PREMULT_BLEND,FALSE) ||
           !ni_draw_argb(rs,premult,out+off,pw,n,blend,keep)) return FALSE;
    }
    return TRUE;
}

/* Independent physical-layout test, not merely a tiled identity copy.
 * Four private 16-KiB planes in the 1-MiB reserved scratch region. */
#define NI_TEST_PLANE 0x4000u
/* Independent GPU-only alpha upload. The source may be translated RAM.
 * For arbitrary unaligned or clamped masks keep the proven CPU staging
 * path; never read padding beyond the declared source. */
static uint32 ni_mask_native_modes,ni_mask_crop_modes;
uint32 radeon_cayman_native_mask_modes(struct RadeonState *rs)
{
    return radeon_cayman_render_ok(rs)?ni_mask_native_modes:0;
}
static BOOL ni_mask_geometry(const struct RadeonNIComposite *p,uint32 *pitch,uint64 *addr)
{
    uint32 bpp=p->mask_bpp, row=p->sw*bpp;
    if(!p->mask_gpu || (bpp!=1 && bpp!=4) || p->mask_x<0 || p->mask_y<0 ||
       (uint32)p->mask_x>=p->mask_width || (uint32)p->mask_y>=p->mask_height ||
       p->sw>p->mask_width-(uint32)p->mask_x || p->sh>p->mask_height-(uint32)p->mask_y ||
       (row&3u) || (p->mask_pitch&3u)) return FALSE;
    *addr=p->mask_gpu+(uint64)p->mask_y*p->mask_pitch+(uint64)p->mask_x*bpp;
    *pitch=bpp==1?((p->sw+511u)&~511u):radeon_cayman_packed_pitch(p->sw);
    return *pitch && !(*addr&3u);
}
static BOOL ni_mask_crop(const struct RadeonNIComposite *p,uint32 *pitch,uint64 *addr,uint32 *left,uint32 *row)
{
    *left=0; *row=p->sw*p->mask_bpp;
    if(ni_mask_geometry(p,pitch,addr)) return TRUE;
    return (ni_mask_crop_modes&p->mask_bpp) && radeon_ni_mask_crop_geometry(p,pitch,addr,left,row);
}
static BOOL ni_native_mask(struct RadeonState *rs,const struct RadeonNIComposite *p,
                           uint64 ss,uint64 dd,uint32 plane,uint32 pw,uint32 ph)
{
    uint32 pitch,left,row; uint64 addr;
    if(!ni_mask_crop(p,&pitch,&addr,&left,&row) || (uint64)pitch*ph>plane) return FALSE;
    uint32 tw=pitch/p->mask_bpp;
    if(!radeon_cayman_cp_copy_rows(rs,addr,p->mask_pitch,dd,pitch,row,p->sh)) return FALSE;
    return ni_draw_tex(rs,dd,ss,pw,ph,RADEON_NI_COPY_BLEND,8,left+p->sw,p->sh,tw,ph,
                       (float)left,0,(float)(left+pw),(float)ph,FALSE,FALSE,NULL,p->mask_bpp==1?1:p->mask_alpha+2,0);
}

/* Pointwise SrcOver: two textures, one final colour blend. No CPU
 * expansion; GART inputs use the already verified CP row gather. The
 * original multi-pass implementation remains the fallback. Private
 * preparation may fail without touching dst; submitted visible draws
 * must never be replayed. Caller has validated the full ext geometry. */
/* Both input gathers share the same CP submission/fence. The command
 * encoding is the existing verified CP_DMA row copy. All writes are
 * private; reject every overlap before emitting the first packet. */
static BOOL ni_mask2_gather(struct RadeonState *rs,uint64 src,uint32 sp,uint64 ss,uint32 pp,uint32 sr,
                            uint64 mask,uint32 mp,uint64 mm,uint32 pm,uint32 mr,uint32 h)
{
    const uint64 from[2]={src,mask},to[2]={ss,mm};
    const uint32 ip[2]={sp,mp},op[2]={pp,pm},row[2]={sr,mr};
    uint64 il[2],ol[2];
    if(!h || h>512 || R.dw<8192 || !radeon_cayman_cp_idle(rs)) return FALSE;
    for(unsigned i=0;i<2;i++) {
        if(!row[i] || row[i]>0x1fffffu || ip[i]<row[i] || op[i]<row[i] ||
           ((from[i]|to[i]|ip[i]|op[i]|row[i])&3u) || from[i]>=(1ULL<<40) || to[i]>=(1ULL<<40)) return FALSE;
        il[i]=(uint64)(h-1)*ip[i]+row[i]; ol[i]=(uint64)(h-1)*op[i]+row[i];
        if(il[i]>(1ULL<<40)-from[i] || ol[i]>(1ULL<<40)-to[i]) return FALSE;
    }
    for(unsigned i=0;i<2;i++) for(unsigned j=0;j<2;j++)
        if(from[i]<to[j]+ol[j] && to[j]<from[i]+il[i]) return FALSE;
    if(to[0]<to[1]+ol[1] && to[1]<to[0]+ol[0]) return FALSE;
    ni_begin_work();
    ni_surface_sync((1u<<31)|(1u<<20)|(1u<<23)|(1u<<27),0,0xffffffffu);
    for(unsigned i=0;i<2;i++) {
        uint32 n=h,bytes=row[i];
        if(ip[i]==row[i] && op[i]==row[i] && il[i]<=0x1fffffu) { n=1; bytes=(uint32)il[i]; }
        for(unsigned y=0;y<n;y++) {
            uint64 a=from[i]+(uint64)y*ip[i],b=to[i]+(uint64)y*op[i];
            ring_write(PACKET3(0x41,4)); ring_write((uint32)a); ring_write((uint32)(a>>32)|(1u<<31));
            ring_write((uint32)b); ring_write((uint32)(b>>32)); ring_write(bytes);
        }
    }
    ni_emit_draw_fence(); ring_commit(&g_si); return ni_wait_draw(rs);
}
static int ni_mask2_render(struct RadeonState *rs,const struct RadeonNIComposite *p,
                           uint32 ppitch,uint32 ph,uint32 dpitch,uint32 dh,uint32 plane,BOOL direct)
{
    uint32 mp; uint64 ma;
    if(!p->mask || p->solid || p->dest_mode || p->override_alpha || p->bil || p->op!=3 ||
       p->sx!=0 || p->sy!=0 || p->stepx!=1 || p->stepy!=1 || p->sw!=p->w || p->sh!=p->h ||
       p->color[0]!=1 || p->color[1]!=1 || p->color[2]!=1 || p->color[3]!=1 ||
       !ni_mask_geometry(p,&mp,&ma) || (uint64)mp*ph>plane ||
       !(ni_mask_native_modes&p->mask_bpp)) return 0;
    uint64 ss=p->temp, dd=ss+plane, mm=dd+plane;
    /* Both input snapshots are complete before modifying any output. */
    if(!ni_mask2_gather(rs,p->src,p->sp,ss,ppitch,p->sw*4,ma,p->mask_pitch,mm,mp,p->sw*p->mask_bpp,p->sh)) {
        if(!R.ready || !radeon_cayman_cp_copy_rows(rs,p->src,p->sp,ss,ppitch,p->sw*4,p->sh) ||
           !radeon_cayman_cp_copy_rows(rs,ma,p->mask_pitch,mm,mp,p->sw*p->mask_bpp,p->sh)) return 0;
    }
    if(!direct) {
        if(!radeon_cayman_cp_copy_rows(rs,p->dst,p->dp,dd,dpitch,p->w*4,p->h) ||
           !ni_draw_argb(rs,dd,p->out,dpitch/4,dh,p->keep?RADEON_NI_COPY_BLEND:RADEON_NI_PREMULT_BLEND,FALSE)) return 0;
    }
    ni_mask2_gpu=mm; ni_mask2_pitch=mp/p->mask_bpp; ni_mask2_height=ph;
    ni_mask2_width=p->sw; ni_mask2_logical_height=p->sh;
    ni_mask2_format=p->mask_bpp==1?1:p->mask_alpha+2;
    int result;
    if(direct) result=ni_visible_draw(rs,ss,ppitch,p->sw,p->sh,p->dst,p->dp,p->w,p->h,0,0,1,1,FALSE,FALSE,FALSE);
    else result=ni_draw_ex(rs,ss,p->out,dpitch/4,dh,RADEON_NI_BLEND_WORD(4,5,0,1,5,0),p->keep?7:15,
                           p->sw,p->sh,ppitch/4,ph,0,0,(float)(dpitch/4),(float)dh,FALSE,FALSE,NULL)?1:0;
    ni_mask2_format=0;
    if(result==1) ++ni_mask2_draws;
    return result;
}

static int ni_mask2_direct_impl(struct RadeonState *rs,const struct RadeonNIComposite *p)
{
    uint32 mp; uint64 ma;
    if(!p || !p->keep || !p->mask || p->mask_alpha>=p->mask_bpp || p->solid || p->dest_mode || p->override_alpha || p->bil || p->op!=3 ||
       p->sx!=0 || p->sy!=0 || p->stepx!=1 || p->stepy!=1 || p->sw!=p->w || p->sh!=p->h ||
       p->color[0]!=1 || p->color[1]!=1 || p->color[2]!=1 || p->color[3]!=1 ||
       (!ni_batch_count && !radeon_cayman_cp_idle(rs)) || (ni_batch_count && !ni_state_mask2) || !p->sw || p->sw>2048 || !p->sh || p->sh>2048 || (p->sh&7u) ||
       p->sp<p->sw*4 || (p->sp&255u) || (p->src&255u) || p->mask_x!=0 ||
       !ni_mask_geometry(p,&mp,&ma) || (ma&255u) || p->mask_pitch!=p->mask_width*p->mask_bpp ||
       p->mask_width>2048 || (p->mask_width&7u)) return 0;
    uint64 base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24, end=base+rs->vram_aperture;
    if(ma<base || ma>=end || (uint64)p->mask_pitch*p->sh>end-ma) return 0;
    ni_mask2_gpu=ma; ni_mask2_pitch=p->mask_width; ni_mask2_height=p->sh;
    ni_mask2_width=p->sw; ni_mask2_logical_height=p->sh;
    ni_mask2_format=p->mask_bpp==1?1:p->mask_alpha+2;
    int result=ni_visible_draw(rs,p->src,p->sp,p->sw,p->sh,p->dst,p->dp,p->w,p->h,0,0,1,1,FALSE,FALSE,TRUE);
    ni_mask2_format=0;
    if(result==1) ++ni_mask2_direct_draws;
    return result;
}
int radeon_cayman_composite_mask_direct(struct RadeonState *rs,const struct RadeonNIComposite *p)
{
    return p && (ni_mask2_direct_modes&p->mask_bpp)?ni_mask2_direct_impl(rs,p):0;
}
void radeon_cayman_mask_stats(struct RadeonState *rs,uint32 *staged,uint32 *direct,uint32 *modes)
{
    *staged=*direct=*modes=0;
    if(rs && g_si.rs==rs && rs->chip==CHIP_CAYMAN) {
        *staged=ni_mask2_draws; *direct=ni_mask2_direct_draws;
        *modes=ni_mask2_modes|(ni_mask2_direct_modes<<8)|(ni_mask_crop_modes<<16);
    }
}

/* Native source preparation for the optional SI-style parameters. All
 * scaling, colour multiplication, alpha replacement and blending run on
 * the VLIW4 texture/colour units. CPU uploads constant colour; native
 * verified A8/32-bit mask textures need no CPU expansion when aligned.
 * Unaligned/clamped masks retain the older CPU staging path.
 * Premultiply BEFORE filtering, matching the SI general shader. */
static BOOL ni_extended_render_target(struct RadeonState *rs,const struct RadeonNIComposite *p,BOOL direct,BOOL *committed)
{
    uint32 ppitch=radeon_cayman_packed_pitch(p->sw), ph=radeon_cayman_packed_height(p->sh);
    uint32 dpitch=radeon_cayman_packed_pitch(p->w), dh=radeon_cayman_packed_height(p->h);
    uint32 plane=(p->temp_bytes/3)&~511u, blend, pw=ppitch/4, dw=dpitch/4;
    uint64 base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24, end=base+rs->vram_aperture;
    uint64 sl,dl,ss=p->temp,dd=ss+plane,pm=dd+plane;
    if(!radeon_cayman_cp_idle(rs) || !ni_raw_ok || ni_linear_mode!=0 || ni_target_mode!=0 || ni_swap32 || ni_native_copy ||
       !ppitch || !ph || !dpitch || !dh || !plane || !p->temp_cpu ||
       (uint64)ppitch*ph>plane || (uint64)dpitch*dh>plane ||
       p->dp<p->w*4 || (!p->solid && p->sp<p->sw*4) ||
       !radeon_ni_pd_blend(p->op,p->keep,&blend) || p->op>12 ||
       ((p->src|p->dst|p->sp|p->dp)&3u) || ((p->out|p->temp)&511u) ||
       p->temp<base || p->temp>=end || p->temp_bytes>end-p->temp ||
       p->out<base || p->out>=end || (uint64)dpitch*dh>end-p->out ||
       (p->out<p->temp+p->temp_bytes && p->temp<p->out+(uint64)dpitch*dh) ||
       !(p->stepx>0 && p->stepy>0 && p->sx>=0 && p->sy>=0 &&
         p->sx<p->sw && p->sy<p->sh && p->stepx<32768 && p->stepy<32768)) return FALSE;
    sl=(uint64)(p->sh-1)*p->sp+p->sw*4; dl=(uint64)(p->h-1)*p->dp+p->w*4;
    if(!(p->dst>=base && p->dst<end && dl<=end-p->dst) && !radeon_si_gart_range(p->dst,dl)) return FALSE;
    if(!p->solid && !(p->src>=base && p->src<end && sl<=end-p->src) && !radeon_si_gart_range(p->src,sl)) return FALSE;
    if((p->dst<p->temp+p->temp_bytes && p->temp<p->dst+dl) ||
       (p->dst<p->out+(uint64)dpitch*dh && p->out<p->dst+dl) ||
       (!p->solid && ((p->src<p->temp+p->temp_bytes && p->temp<p->src+sl) ||
                       (p->src<p->out+(uint64)dpitch*dh && p->out<p->src+sl)))) return FALSE;
    if(p->mask && (!p->mask_width || !p->mask_height || p->mask_width>16384 || p->mask_height>16384 ||
       (p->mask_bpp!=1 && p->mask_bpp!=4) || p->mask_alpha>=p->mask_bpp ||
       p->mask_pitch<p->mask_width*p->mask_bpp ||
       (uint64)p->mask_pitch*p->mask_height>0xffffffffu)) return FALSE;
    if(ni_mask2_modes&p->mask_bpp) {
        int fast=ni_mask2_render(rs,p,ppitch,ph,dpitch,dh,plane,direct);
        if(fast) { if(direct) *committed=TRUE; return fast==1; }
        if(!R.ready) return FALSE;
    }
    /* One CPU-uploaded constant texel, expanded by the GPU. */
    if(p->solid) {
        volatile uint8 *d=p->temp_cpu+plane;
        for(unsigned k=0;k<4;k++) d[k]=(uint8)(p->solid_argb>>(24-8*k));
        ppc_sync();
        if(!ni_draw_ex(rs,dd,ss,pw,ph,RADEON_NI_COPY_BLEND,15,1,1,128,8,
                       0,0,1.0f,1.0f,FALSE,FALSE,NULL)) return FALSE;
    } else if(!radeon_cayman_cp_copy_rows(rs,p->src,p->sp,ss,ppitch,p->sw*4,p->sh)) return FALSE;
    if(p->mask && !p->override_alpha) {
        uint32 mp=0,ml=0,mr=0; uint64 ma=0;
        if ((ni_mask_native_modes & p->mask_bpp) && ni_mask_crop(p,&mp,&ma,&ml,&mr) && (uint64)mp*ph<=plane) {
            if(!ni_native_mask(rs,p,ss,dd,plane,pw,ph)) return FALSE;
        } else {
        volatile uint8 *d=p->temp_cpu+plane;
        for(uint32 y=0;y<p->sh;y++) for(uint32 x=0;x<p->sw;x++) {
            int32 mx=(int32)x+p->mask_x,my=(int32)y+p->mask_y;
            if(mx<0) mx=0;
            if(my<0) my=0;
            if(mx>=(int32)p->mask_width) mx=p->mask_width-1;
            if(my>=(int32)p->mask_height) my=p->mask_height-1;
            uint32 i=y*ppitch+x*4;
            uint32 alpha=p->mask[(uint32)my*p->mask_pitch+(uint32)mx*p->mask_bpp+p->mask_alpha];
            /* One aligned BE aperture store, not four uncached byte stores. */
            radeon_ni_store_be((volatile uint32 *)(d+i),alpha<<24);
        }
        ppc_sync();
        /* Replace alpha without changing the source RGB bytes. */
        if(!ni_draw_ex(rs,dd,ss,pw,ph,RADEON_NI_COPY_BLEND,8,p->sw,p->sh,pw,ph,
                       0,0,(float)pw,(float)ph,FALSE,FALSE,NULL)) return FALSE;
        }
    }
    /* CONSTANT_COLOR (13), CONSTANT_ALPHA (19) from Evergreen CB_BLEND.
     * Colour constants are independent of alpha; force_alpha swizzles A=1. */
    ni_queue_private=ni_fast_ext;
    BOOL prepared=ni_draw_ex(rs,ss,dd,pw,ph,RADEON_NI_BLEND_WORD(13,0,0,19,0,0),15,
                   p->sw,p->sh,pw,ph,0,0,(float)pw,(float)ph,FALSE,p->override_alpha,p->color) &&
       ni_draw_ex(rs,dd,pm,pw,ph,RADEON_NI_PREMULT_BLEND,15,
                   p->sw,p->sh,pw,ph,0,0,(float)pw,(float)ph,FALSE,FALSE,NULL);
    /* Filter the premultiplied texture, including its alpha. Logical size
     * clamps the filter to the selected source rectangle, not its padding. */
    BOOL identity=!p->bil && p->stepx==1.0f && p->stepy==1.0f && p->sx==0.0f && p->sy==0.0f && p->sw==p->w && p->sh==p->h;
    if(prepared && !identity) prepared=ni_draw_ex(rs,pm,ss,dw,dh,RADEON_NI_COPY_BLEND,15,p->sw,p->sh,pw,ph,
                   p->sx,p->sy,p->sx+dw*p->stepx,p->sy+dh*p->stepy,p->bil,FALSE,NULL);
    ni_queue_private=FALSE;
    if(ni_batch_count && !radeon_cayman_raster_sync(rs)) return FALSE;
    if(!prepared) return FALSE;
    if(direct) {
        /* Source preparation is identical to the validated staged path.
         * Its result is premultiplied, so only ONE / INV_SRC_ALPHA is
         * required on the visible target. No destination gather/scatter. */
        int result=ni_visible_draw(rs,identity?pm:ss,dpitch,p->w,p->h,
                         p->dst,p->dp,p->w,p->h,0,0,1.0f,1.0f,FALSE,TRUE,FALSE);
        if(result) *committed=TRUE;
        return result==1;
    }
    if(!radeon_cayman_cp_copy_rows(rs,p->dst,p->dp,dd,dpitch,p->w*4,p->h)) return FALSE;
    uint64 prepared_dest=dd;
    if(p->dest_mode) {
        /* Source preparation is finished. Reuse its unused plane, never
         * the live source or the application's destination. */
        uint64 spare=identity?ss:pm;
        volatile uint8 *upload=p->temp_cpu+(identity?0:2*plane);
        if(p->keep || p->dest_mode>6 || !(p->dest_alpha>=0.0f && p->dest_alpha<=1.0f)) return FALSE;
        if(p->dest_mode>=3) {
            uint32 bpp=p->dest_mode>=5?4:1;
            if(!p->dest_mask || p->dest_mask_bpp!=bpp || p->dest_mask_alpha>=bpp ||
               p->dest_mask_pitch<p->w*bpp) return FALSE;
            for(uint32 y=0;y<p->h;y++) for(uint32 x=0;x<p->w;x++) {
                uint32 a=p->dest_mask[(uint64)y*p->dest_mask_pitch+x*bpp+p->dest_mask_alpha];
                radeon_ni_store_be((volatile uint32 *)(upload+y*dpitch+x*4),a<<24);
            }
            ppc_sync();
            if(!ni_draw_ex(rs,spare,dd,dw,dh,RADEON_NI_COPY_BLEND,8,p->w,p->h,dw,dh,
                           0,0,(float)dw,(float)dh,FALSE,FALSE,NULL)) return FALSE;
        }
        if(p->dest_mode==1 || p->dest_mode==2 || p->dest_mode==4 || p->dest_mode==6) {
            const float color[4]={1.0f,1.0f,1.0f,p->dest_alpha};
            if(!ni_draw_ex(rs,dd,spare,dw,dh,RADEON_NI_BLEND_WORD(13,0,0,19,0,0),15,
                           p->w,p->h,dw,dh,0,0,(float)dw,(float)dh,FALSE,p->dest_mode==2,color)) return FALSE;
            prepared_dest=spare;
        }
    }
    ni_queue_private=ni_fast_ext;
    BOOL rendered=ni_draw_argb(rs,prepared_dest,p->out,dw,dh,p->keep?RADEON_NI_COPY_BLEND:RADEON_NI_PREMULT_BLEND,FALSE) &&
       ni_draw_argb(rs,identity?pm:ss,p->out,dw,dh,blend,p->keep);
    ni_queue_private=FALSE;
    if(ni_batch_count && !radeon_cayman_raster_sync(rs)) return FALSE;
    return rendered;
}
static BOOL ni_extended_render(struct RadeonState *rs,const struct RadeonNIComposite *p)
{
    BOOL unused=FALSE;
    return ni_extended_render_target(rs,p,FALSE,&unused);
}
/* exact extended feature combinations independently tested on the real CB */
static const uint32 ni_ext_cases[]={NI_EXT_COLOR,NI_EXT_COLOR|NI_EXT_ALPHA_OVERRIDE,
    NI_EXT_COLOR|NI_EXT_MASK,NI_EXT_COLOR|NI_EXT_SCALE,
    NI_EXT_COLOR|NI_EXT_SCALE|NI_EXT_FILTER,
    NI_EXT_COLOR|NI_EXT_MASK|NI_EXT_SCALE|NI_EXT_MASK_SCALE,
    NI_EXT_COLOR|NI_EXT_MASK|NI_EXT_SCALE|NI_EXT_FILTER|NI_EXT_MASK_SCALE|NI_EXT_MASK_FILTER,
    NI_EXT_COLOR|NI_EXT_SOLID, NI_EXT_COLOR|NI_EXT_SOLID|NI_EXT_MASK|NI_EXT_SOLID_MASK};
int radeon_cayman_composite_visible_extended(struct RadeonState *rs,const struct RadeonNIComposite *p)
{
    if(!p || p->dest_mode || !radeon_cayman_render_ok(rs) || !p->keep || p->op!=3 ||
       (p->features & ~ni_ext_modes)) return 0;
    unsigned n;
    for(n=0;n<ARRAY_SIZE(ni_ext_cases);n++) if(p->features==ni_ext_cases[n]) break;
    if(n==ARRAY_SIZE(ni_ext_cases) || !(ni_visible_ext_modes&(1u<<n))) return 0;
    /* Do not prepare source if the actual destination cannot be rendered. */
    struct RadeonNIRasterView dv;
    uint64 base=(uint64)(rad_rreg32(rs,0x2024)&0xffffu)<<24;
    uint32 pitch=radeon_cayman_packed_pitch(p->w), ph=radeon_cayman_packed_height(p->h);
    if((p->dp&255u) || !radeon_ni_raster_view(p->dst,p->dp,p->w,p->h,base,base+rs->vram_aperture,&dv) ||
       !pitch || !ph || (uint64)pitch*ph>((p->temp_bytes/3)&~511u)) return 0;
    BOOL committed=FALSE;
    BOOL ok=ni_extended_render_target(rs,p,TRUE,&committed);
    return ok?1:committed?-1:0;
}
uint32 radeon_cayman_extended_modes(struct RadeonState *rs)
{
    return radeon_cayman_render_ok(rs)?ni_ext_modes:0;
}
BOOL radeon_cayman_dest_alpha_ok(struct RadeonState *rs,uint32 op,uint32 mode)
{
    return mode==0 || (radeon_cayman_render_ok(rs) && op<13 && mode<=6 &&
                       (ni_dest_modes[mode-1]&(1u<<op)));
}
BOOL radeon_cayman_composite_extended(struct RadeonState *rs,const struct RadeonNIComposite *p)
{
    if(!p || p->op>12 || !radeon_cayman_composite_modes(rs) ||
       !(radeon_cayman_composite_modes(rs)&(1u<<(2*p->op+(p->keep?1u:0u)))) ||
       !p->features || (p->features & ~radeon_cayman_extended_modes(rs)) ||
       !radeon_cayman_dest_alpha_ok(rs,p->op,p->dest_mode)) return FALSE;
    uint32 pitch=radeon_cayman_packed_pitch(p->w), ph=radeon_cayman_packed_height(p->h);
    uint32 plane=(p->temp_bytes/3)&~511u;
    if(!pitch || !ph || (uint64)pitch*ph>0x100000u) return FALSE;
    /* Large unscaled requests are processed in aligned bands, but committed
     * to the application's bitmap only after every band is complete. */
    if(p->stepx==1.0f && p->stepy==1.0f && p->sx==0.0f && p->sy==0.0f &&
       p->sw==p->w && p->sh==p->h && (uint64)pitch*ph>plane) {
        uint32 rows=(plane/pitch)&~7u;
        if(!rows) return FALSE;
        for(uint32 y=0;y<p->h;y+=rows) {
            struct RadeonNIComposite band=*p;
            band.h=band.sh=p->h-y<rows?p->h-y:rows;
            band.src=p->solid?0:p->src+(uint64)y*p->sp;
            band.dst=p->dst+(uint64)y*p->dp; band.out=p->out+(uint64)y*pitch;
            band.mask_y=p->mask_y+(int32)y;
            if(band.dest_mask) band.dest_mask+=(uint64)y*p->dest_mask_pitch;
            if(!ni_extended_render(rs,&band)) return FALSE;
        }
        return TRUE;
    }
    return ni_extended_render(rs,p);
}

/* Independent destination alpha/mask GPU oracle. Check source and
 * destination preservation, row padding and all four result channels. */
static void ni_dest_selftest(struct RadeonState *rs,volatile uint8 *mem,uint64 gpu)
{
    uint8 mask[8*8*4];
    for(unsigned m=0;m<6;m++) ni_dest_modes[m]=0;
    for(unsigned mode=1;mode<=6 && R.ready;mode++) {
        for(unsigned op=0;op<13 && R.ready;op++) {
            unsigned all_bad=0;
            for(unsigned variant=0;variant<2 && R.ready;variant++) {
            struct RadeonNIComposite p={0}; unsigned bad=0;
            p.src=gpu; p.dst=gpu+NI_TEST_PLANE; p.out=gpu+2*NI_TEST_PLANE;
            p.temp=gpu+3*NI_TEST_PLANE; p.temp_cpu=mem+3*NI_TEST_PLANE; p.temp_bytes=3*NI_TEST_PLANE;
            p.features=NI_EXT_COLOR; p.sw=p.w=8; p.sh=p.h=8; p.sp=p.dp=256;
            p.stepx=p.stepy=1.0f; p.op=op; p.dest_mode=mode; p.dest_alpha=variant?0.25f:0.5f;
            p.solid=variant!=0; p.solid_argb=0x9a6b45e0u;
            for(unsigned k=0;k<4;k++) p.color[k]=1.0f;
            if(mode>=3) { p.dest_mask=mask; p.dest_mask_bpp=mode>=5?4:1;
                p.dest_mask_pitch=8*p.dest_mask_bpp; p.dest_mask_alpha=mode>=5 && variant?3:0; }
            for(unsigned j=0;j<sizeof(mask);j++) mask[j]=(uint8)(j*31+17);
            for(unsigned j=0;j<6*NI_TEST_PLANE;j++) mem[j]=0x5a;
            for(unsigned y=0;y<8;y++) for(unsigned x=0;x<8;x++) for(unsigned k=0;k<4;k++) {
                mem[y*256+x*4+k]=(uint8)(x*17+y*9+k*31+5);
                mem[NI_TEST_PLANE+y*256+x*4+k]=(uint8)(x*9+y*21+k*13+71);
            }
            ppc_sync();
            BOOL ok=ni_extended_render(rs,&p);
            if(!ok) bad++;
            if(ok) for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                unsigned y=j/256,x=(j%256)/4,k=j&3;
                BOOL pixel=x<8 && y<8; uint8 s[4],d[4];
                for(unsigned c=0;c<4;c++) { s[c]=(uint8)(x*17+y*9+c*31+5); d[c]=(uint8)(x*9+y*21+c*13+71); }
                if(mem[j]!=(pixel?s[k]:0x5a) || mem[NI_TEST_PLANE+j]!=(pixel?d[k]:0x5a)) bad++;
                if(pixel) {
                    if(mode>=3) d[0]=mask[y*p.dest_mask_pitch+x*p.dest_mask_bpp+p.dest_mask_alpha];
                    if(mode==2) d[0]=(uint8)(255.0f*p.dest_alpha+0.5f);
                    if(mode==1 || mode==4 || mode==6) d[0]=(uint8)(d[0]*p.dest_alpha+0.5f);
                    if(p.solid) for(unsigned c=0;c<4;c++) s[c]=(uint8)(p.solid_argb>>(24-8*c));
                    int diff=(int)mem[2*NI_TEST_PLANE+y*radeon_cayman_packed_pitch(p.w)+x*4+k]-(int)radeon_ni_pd_channel(op,FALSE,s,d,k);
                    if(diff < -3 || diff > 3) bad++;
                }
                if(j>=radeon_cayman_packed_pitch(p.w)*radeon_cayman_packed_height(p.h) && mem[2*NI_TEST_PLANE+j]!=0x5a) bad++;
            }
            all_bad+=bad;
            DRAD("cayman: destination alpha mode %u op %u solid %u %s (%u differences)",mode,op,variant,bad?"FAIL":"PASS",bad);
            }
            if(!all_bad && R.ready) ni_dest_modes[mode-1]|=1u<<op;
        }
        DRAD("cayman: destination alpha mode %u verified ops %04lx",mode,(unsigned long)ni_dest_modes[mode-1]);
    }
}
static void ni_native_mask_selftest(struct RadeonState *rs,volatile uint8 *mem,uint64 gpu)
{
    ni_mask_native_modes=0;
    if(!ni_raw_ok || ni_linear_mode!=0 || ni_swap32) return;
    for(unsigned bpp=1;bpp<=4 && R.ready;bpp+=3) {
        unsigned bad=0;
        for(unsigned alpha=0;alpha<bpp && R.ready;alpha++) {
            struct RadeonNIComposite p={0};
            p.sw=64; p.sh=7; p.mask_bpp=bpp; p.mask_alpha=alpha;
            p.mask_width=80; p.mask_height=9; p.mask_pitch=80*bpp;
            p.mask_x=4; p.mask_y=1; p.mask_gpu=gpu+6*NI_TEST_PLANE;
            for(unsigned i=0;i<7*NI_TEST_PLANE;i++) mem[i]=0x5a;
            for(unsigned y=0;y<9;y++) for(unsigned x=0;x<80;x++) for(unsigned k=0;k<bpp;k++)
                mem[6*NI_TEST_PLANE+y*p.mask_pitch+x*bpp+k]=(uint8)(x*17+y*31+k*53);
            ppc_sync();
            if(!ni_native_mask(rs,&p,gpu,gpu+NI_TEST_PLANE,NI_TEST_PLANE,128,8)) { bad++; break; }
            for(unsigned y=0;y<8;y++) for(unsigned x=0;x<128;x++) {
                unsigned xx=x<64?x:63, yy=y<7?y:6;
                uint8 a=(uint8)((xx+4)*17+(yy+1)*31+alpha*53);
                unsigned i=(y*128+x)*4;
                if(mem[i]!=a || mem[i+1]!=0x5a || mem[i+2]!=0x5a || mem[i+3]!=0x5a) bad++;
            }
            for(unsigned i=4096;i<NI_TEST_PLANE;i++) if(mem[i]!=0x5a) bad++;
            for(unsigned i=0;i<NI_TEST_PLANE;i++) {
                unsigned y=i/p.mask_pitch,x=(i%p.mask_pitch)/bpp,k=i%bpp;
                uint8 expected=y<9?(uint8)(x*17+y*31+k*53):0x5a;
                if(mem[6*NI_TEST_PLANE+i]!=expected) bad++;
            }
        }
        if(!bad && R.ready) ni_mask_native_modes|=bpp;
        DRAD("cayman: native %u-bit mask texture (GPU upload, alpha swizzle and guards) %s (%u differences)",bpp*8,bad?"FAIL":"PASS",bad);
    }
}
static void ni_mask_crop_selftest(struct RadeonState *rs,volatile uint8 *mem,uint64 gpu)
{
    ni_mask_crop_modes=0;
    if(CAYMAN_MASK_SHADER && !ni_optional95_blacklisted && R.ready && (ni_mask_native_modes&1)) {
        struct RadeonNIComposite p={0}; unsigned bad=0;
        p.sw=63; p.sh=7; p.mask_bpp=1; p.mask_width=80; p.mask_height=9; p.mask_pitch=80;
        p.mask_x=1; p.mask_y=1; p.mask_gpu=gpu+6*NI_TEST_PLANE;
        for(unsigned i=0;i<7*NI_TEST_PLANE;i++) mem[i]=0x5a;
        for(unsigned y=0;y<9;y++) for(unsigned x=0;x<80;x++)
            mem[6*NI_TEST_PLANE+y*80+x]=(uint8)(x*17+y*31);
        ppc_sync(); ni_mask_crop_modes=1;
        if(!ni_native_mask(rs,&p,gpu,gpu+NI_TEST_PLANE,NI_TEST_PLANE,128,8)) bad++;
        else for(unsigned y=0;y<8;y++) for(unsigned x=0;x<128;x++) {
            unsigned xx=x<63?x:62, yy=y<7?y:6, i=(y*128+x)*4;
            if(mem[i]!=(uint8)((xx+1)*17+(yy+1)*31) || mem[i+1]!=0x5a || mem[i+2]!=0x5a || mem[i+3]!=0x5a) bad++;
        }
        for(unsigned i=4096;i<NI_TEST_PLANE;i++) if(mem[i]!=0x5a) bad++;
        for(unsigned i=0;i<NI_TEST_PLANE;i++) if(mem[6*NI_TEST_PLANE+i]!=(i<720?(uint8)((i%80)*17+(i/80)*31):0x5a)) bad++;
        if(bad || !R.ready) ni_mask_crop_modes=0;
        DRAD("cayman: unaligned A8 GPU mask crop %s (%u differences)",ni_mask_crop_modes?"PASS":"FAIL",bad);
    }
}

/* Compare the complete extended render path against an independent
 * scalar reference. No feature is exposed until its real GPU test passes. */
static void ni_extended_selftest_impl(struct RadeonState *rs,volatile uint8 *test,uint64 gpu,BOOL visible)
{
    uint8 mask[64*4];
    if(visible) ni_visible_ext_modes=0; else ni_ext_modes=0;
    if(!ni_raw_ok || ni_linear_mode!=0 || ni_swap32) return;
    for(unsigned n=0;n<ARRAY_SIZE(ni_ext_cases) && R.ready;n++) {
        unsigned variants=visible && (ni_ext_cases[n]&NI_EXT_MASK)?3u:1u;
        BOOL passed=TRUE;
        for(unsigned variant=0;variant<variants && R.ready;variant++) {
        unsigned maskbpp=variant==1?1u:4u;
        if(variant && !(ni_mask_native_modes&maskbpp)) continue;
        struct RadeonNIComposite p={0}; unsigned bad=0;
        p.src=gpu; p.dst=gpu+NI_TEST_PLANE; p.out=gpu+2*NI_TEST_PLANE;
        p.temp=gpu+3*NI_TEST_PLANE; p.temp_cpu=test+3*NI_TEST_PLANE; p.temp_bytes=3*NI_TEST_PLANE;
        p.features=ni_ext_cases[n]; p.sw=64; p.sh=4; p.w=(p.features&NI_EXT_SCALE)?128:64;
        p.h=(p.features&NI_EXT_SCALE)?8:4; p.sp=256; p.dp=p.w*4;
        p.stepx=(p.features&NI_EXT_SCALE)?0.5f:1.0f; p.stepy=p.stepx;
        p.bil=(p.features&NI_EXT_FILTER)!=0; p.override_alpha=(p.features&NI_EXT_ALPHA_OVERRIDE)!=0;
        p.color[0]=0.5f; p.color[1]=0.75f; p.color[2]=1.0f; p.color[3]=0.5f;
        p.op=visible?3:1; p.keep=visible;
        /* Exercise real pitched destination with non-zero offset. */
        if(visible) { p.dst+=268; p.dp=1024; }
        p.solid=(p.features&NI_EXT_SOLID)!=0; p.solid_argb=0x9a6b45e0u;
        if(p.features&NI_EXT_MASK) { p.mask=mask; p.mask_pitch=64; p.mask_width=64; p.mask_height=4; p.mask_bpp=1; }
        for(unsigned j=0;j<6*NI_TEST_PLANE;j++) test[j]=0x5a;
        for(unsigned y=0;y<4;y++) for(unsigned x=0;x<64;x++) {
            unsigned j=y*64+x;
            mask[j]=(uint8)(32+(x&15)*12); test[j*4]=(uint8)(64+(x&15)*8);
            test[j*4+1]=(uint8)(16+x*3); test[j*4+2]=(uint8)(24+y*48); test[j*4+3]=128;
        }
        BOOL committed=FALSE;
        if(variant) {
            p.mask_gpu=gpu+6*NI_TEST_PLANE; p.mask_bpp=maskbpp; p.mask_pitch=64*maskbpp;
            p.mask_alpha=variant==2?2:0;
            /* p.mask points at the mapped VRAM mask, so fallback would also
             * read the correct bytes. The oracle uses the independent mask[]. */
            p.mask=(const uint8 *)(test+6*NI_TEST_PLANE);
            for(unsigned j=0;j<NI_TEST_PLANE;j++) test[6*NI_TEST_PLANE+j]=0x5a;
            for(unsigned j=0;j<64*4;j++) for(unsigned k=0;k<maskbpp;k++)
                test[6*NI_TEST_PLANE+j*maskbpp+k]=k==p.mask_alpha?mask[j]:(uint8)(k*31+j*11);
        }
        if(visible) {
            for(unsigned y=0;y<p.h;y++) for(unsigned x=0;x<p.w;x++) {
                unsigned at=NI_TEST_PLANE+268+y*p.dp+x*4;
                test[at]=(uint8)(17+x*3+y*5); test[at+1]=(uint8)(90+x*7); test[at+2]=(uint8)(19+y*13); test[at+3]=201;
            }
        }
        if(!ni_extended_render_target(rs,&p,visible,&committed)) {
            DRAD("cayman: %s extended mode %02lx render refused",visible?"visible":"staged",(unsigned long)p.features); passed=FALSE; continue;
        }
        for(unsigned y=0;y<p.h;y++) for(unsigned x=0;x<p.w;x++) {
            float fx=(x+0.5f)*p.stepx-(p.bil?0.5f:0),fy=(y+0.5f)*p.stepy-(p.bil?0.5f:0);
            int ix=(int)fx,iy=(int)fy; if(fx<ix) ix--; if(fy<iy) iy--;
            float ax=p.bil?fx-ix:0,ay=p.bil?fy-iy:0, ref[4]={0};
            for(unsigned yy=0;yy<2;yy++) for(unsigned xx=0;xx<2;xx++) {
                int sx=ix+xx,sy=iy+yy; if(sx<0)sx=0; if(sx>63)sx=63; if(sy<0)sy=0; if(sy>3)sy=3;
                unsigned j=sy*64+sx; float f=(xx?ax:1-ax)*(yy?ay:1-ay);
                uint8 srcpix[4]={(uint8)(64+(sx&15)*8),(uint8)(16+sx*3),(uint8)(24+sy*48),128};
                if(p.solid) for(unsigned k=0;k<4;k++) srcpix[k]=(uint8)(p.solid_argb>>(24-8*k));
                float a=(p.override_alpha?255.0f:p.mask?mask[j]:srcpix[0])*p.color[3];
                ref[0]+=f*a;
                for(unsigned k=1;k<4;k++) ref[k]+=f*srcpix[k]*p.color[k-1]*a/255.0f;
            }
            for(unsigned k=0;k<4;k++) {
                unsigned at=2*NI_TEST_PLANE+y*radeon_cayman_packed_pitch(p.w)+x*4+k;
                float expected=ref[k];
                if(visible) {
                    const uint8 dest[4]={(uint8)(17+x*3+y*5),(uint8)(90+x*7),(uint8)(19+y*13),201};
                    at=NI_TEST_PLANE+268+y*p.dp+x*4+k;
                    expected=k?ref[k]+dest[k]*(1.0f-ref[0]/255.0f):dest[0];
                }
                int diff=(int)test[at]-(int)(expected+0.5f);
                if(diff < -2 || diff > 2 || (visible && !k && diff)) bad++;
            }
        }
        for(unsigned y=0;y<4;y++) for(unsigned x=0;x<64;x++) {
            unsigned j=(y*64+x)*4;
            if(test[j]!=(uint8)(64+(x&15)*8) || test[j+1]!=(uint8)(16+x*3) ||
               test[j+2]!=(uint8)(24+y*48) || test[j+3]!=128) bad++;
        }
        for(unsigned j=0;j<NI_TEST_PLANE;j++) {
            if(j>=p.sp*p.sh && test[j]!=0x5a) bad++;
            unsigned dj=j>=268?j-268:0;
            if((!visible || j<268 || dj/p.dp>=p.h || dj%p.dp>=p.w*4) && test[NI_TEST_PLANE+j]!=0x5a) bad++;
            if((visible || j>=radeon_cayman_packed_pitch(p.w)*radeon_cayman_packed_height(p.h)) && test[2*NI_TEST_PLANE+j]!=0x5a) bad++;
        }
        DRAD("cayman: %s extended feature mask %02lx %s (%u byte/guard differences)",visible?"direct visible":"native",(unsigned long)p.features,bad?"FAIL":"PASS",bad);
        if(bad) passed=FALSE;
        if(!bad && !visible) {
            /* Require prerequisite tests, not just a successful combined case. */
            static const uint32 bit[]={NI_EXT_COLOR,NI_EXT_ALPHA_OVERRIDE,NI_EXT_MASK,
                NI_EXT_SCALE,NI_EXT_FILTER,NI_EXT_MASK_SCALE,NI_EXT_MASK_FILTER,NI_EXT_SOLID,NI_EXT_SOLID_MASK};
            if(!(p.features&~(ni_ext_modes|bit[n]))) ni_ext_modes|=bit[n];
        }
        }
        if(visible && passed && R.ready) ni_visible_ext_modes|=1u<<n;
    }
    if(!R.ready) { if(visible) ni_visible_ext_modes=0; else ni_ext_modes=0; }
    DRAD("cayman: verified %s extended mask %03lx",visible?"visible":"native",(unsigned long)(visible?ni_visible_ext_modes:ni_ext_modes));
}
/* Compare two-texture output to independent Porter-Duff math, all
 * mask lanes, visible and staged targets, including source/dest guards.
 * Test is last, so baseline capability masks are already established. */
static void ni_mask2_selftest(struct RadeonState *rs,volatile uint8 *mem,uint64 gpu)
{
    ni_mask2_modes=ni_mask2_direct_modes=0;
    if(!CAYMAN_MASK_SHADER || ni_optional95_blacklisted || !ni_raw_ok || !ni_fast_raster || ni_linear_mode || ni_swap32) return;
    for(unsigned bpp=1;bpp<=4 && R.ready;bpp+=3) {
        unsigned bad=0,direct_bad=0;
        if(!(ni_mask_native_modes&bpp)) continue;
        for(unsigned alpha=0;alpha<bpp && R.ready;alpha++) for(unsigned mode=0;mode<4 && R.ready;mode++) {
            unsigned err=0;
            struct RadeonNIComposite p={0};
            p.src=gpu; p.dst=gpu+NI_TEST_PLANE; p.out=gpu+2*NI_TEST_PLANE;
            p.temp=gpu+3*NI_TEST_PLANE; p.temp_cpu=mem+3*NI_TEST_PLANE; p.temp_bytes=3*NI_TEST_PLANE;
            p.w=p.sw=64; p.h=p.sh=8; p.sp=256; p.dp=512;
            p.stepx=p.stepy=1; p.op=3; p.keep=mode!=0;
            for(unsigned k=0;k<4;k++) p.color[k]=1;
            p.mask_gpu=gpu+6*NI_TEST_PLANE; p.mask=(const uint8 *)(mem+6*NI_TEST_PLANE);
            p.mask_bpp=bpp; p.mask_alpha=alpha; p.mask_pitch=80*bpp; p.mask_width=80; p.mask_height=9;
            p.mask_x=4; p.mask_y=1;
            if(mode==3) { p.mask_x=p.mask_y=0; p.mask_width=128; p.mask_height=8; p.mask_pitch=128*bpp; }
            for(unsigned i=0;i<7*NI_TEST_PLANE;i++) mem[i]=0x5a;
            for(unsigned y=0;y<8;y++) for(unsigned x=0;x<64;x++) for(unsigned k=0;k<4;k++) {
                mem[y*p.sp+x*4+k]=(uint8)(x*17+y*9+k*31+5);
                mem[NI_TEST_PLANE+y*p.dp+x*4+k]=(uint8)(x*9+y*21+k*13+71);
            }
            for(unsigned y=0;y<p.mask_height;y++) for(unsigned x=0;x<p.mask_width;x++) for(unsigned k=0;k<bpp;k++)
                mem[6*NI_TEST_PLANE+y*p.mask_pitch+x*bpp+k]=(uint8)(x*17+y*31+k*53);
            ppc_sync();
            int ok=mode==3?ni_mask2_direct_impl(rs,&p):ni_mask2_render(rs,&p,512,8,512,8,NI_TEST_PLANE,mode==2);
            if(mode==3) {
                if(ok==1) ok=ni_mask2_direct_impl(rs,&p);
                if(!radeon_cayman_raster_sync(rs)) ok=-1;
            }
            if(ok!=1) { if(mode==3) direct_bad++; else bad++; continue; }
            for(unsigned y=0;y<8;y++) for(unsigned x=0;x<64;x++) {
                uint8 a[4],d[4];
                for(unsigned k=0;k<4;k++) { a[k]=(uint8)(x*17+y*9+k*31+5); d[k]=(uint8)(x*9+y*21+k*13+71); }
                a[0]=(uint8)((x+p.mask_x)*17+(y+p.mask_y)*31+alpha*53);
                for(unsigned k=0;k<4;k++) {
                    unsigned off=(mode>=2?NI_TEST_PLANE:2*NI_TEST_PLANE)+y*512+x*4+k;
                    unsigned expected=radeon_ni_pd_channel(3,p.keep,a,d,k);
                    if(mode==3 && k) { uint8 once[4]={d[0],d[1],d[2],d[3]}; once[k]=(uint8)expected; expected=radeon_ni_pd_channel(3,TRUE,a,once,k); }
                    int diff=(int)mem[off]-(int)expected;
                    if(diff < -2 || diff > 2 || (p.keep && !k && diff)) err++;
                }
            }
            for(unsigned i=0;i<NI_TEST_PLANE;i++) {
                unsigned y=i/256,x=(i%256)/4,k=i&3;
                if(mem[i]!=(y<8?(uint8)(x*17+y*9+k*31+5):0x5a)) err++;
                y=i/512; x=(i%512)/4;
                if(mode<2 || y>=8 || x>=64) {
                    uint8 expect=y<8 && x<64?(uint8)(x*9+y*21+k*13+71):0x5a;
                    if(mem[NI_TEST_PLANE+i]!=expect) err++;
                }
                if((mode>=2 || i>=4096) && mem[2*NI_TEST_PLANE+i]!=0x5a) err++;
                y=i/p.mask_pitch; x=(i%p.mask_pitch)/bpp; k=i%bpp;
                if(mem[6*NI_TEST_PLANE+i]!=(y<p.mask_height?(uint8)(x*17+y*31+k*53):0x5a)) err++;
            }
            if(mode==3) direct_bad+=err; else bad+=err;
        }
        if(!bad && R.ready) ni_mask2_modes|=bpp;
        if(!direct_bad && R.ready) ni_mask2_direct_modes|=bpp;
        DRAD("cayman: fused two-texture SrcOver %u-bit %s (%u differences)",bpp*8,(bad || !R.ready)?"FAIL":"PASS",bad);
        DRAD("cayman: direct two-texture SrcOver %u-bit %s (%u differences)",bpp*8,(direct_bad || !R.ready)?"FAIL":"PASS",direct_bad);
    }
    ni_mask2_format=0; ni_state_valid=FALSE; ni_mask2_draws=ni_mask2_direct_draws=0;
    DRAD("cayman: verified fused mask modes %lx direct %lx",(unsigned long)ni_mask2_modes,(unsigned long)ni_mask2_direct_modes);
}
static void ni_extended_selftest(struct RadeonState *rs,volatile uint8 *test,uint64 gpu)
{ ni_extended_selftest_impl(rs,test,gpu,FALSE); }

static uint8 ni_test_pixel(unsigned x,unsigned y,unsigned pass,unsigned k)
{
    switch(k) {
    case 0: return (uint8)(x*17+y*31+pass);
    case 1: return (uint8)(x*3+y*29+17);
    case 2: return (uint8)(x*7+y*41+31);
    default:return (uint8)(x*11+y*13+59);
    }
}
static BOOL ni_test_layout(struct RadeonState *rs,volatile uint8 *s,uint64 gpu,
                           unsigned src_mode,unsigned dst_mode,unsigned w,unsigned h,unsigned pass)
{
    volatile uint8 *d=s+NI_TEST_PLANE,*o=d+NI_TEST_PLANE,*t=o+NI_TEST_PLANE;
    unsigned used=w*h*4,bad=0;
    if (used>=NI_TEST_PLANE) return FALSE;
    ni_linear_mode=src_mode; ni_target_mode=dst_mode;
    for(unsigned i=0;i<4*NI_TEST_PLANE;i++) s[i]=0x5a;
    for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
        unsigned j=radeon_cayman_pixel_index(src_mode,w,x,y)*4;
        for(unsigned k=0;k<4;k++) s[j+k]=ni_test_pixel(x,y,pass,k);
    }
    if(!ni_draw_argb(rs,gpu,gpu+2*NI_TEST_PLANE,w,h,0,FALSE)) return FALSE;
    for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
        unsigned si=radeon_cayman_pixel_index(src_mode,w,x,y)*4;
        unsigned di=radeon_cayman_pixel_index(dst_mode,w,x,y)*4;
        for(unsigned k=0;k<4;k++) {
            uint8 e=ni_test_pixel(x,y,pass,k);
            if(s[si+k]!=e || o[di+k]!=e) {
                if(!bad) DRAD("cayman: layout %u->%u mismatch (%u,%u) channel %u got %u expected %u",src_mode,dst_mode,x,y,k,(unsigned)o[di+k],(unsigned)e);
                bad++;
            }
        }
    }
    for(unsigned i=used;i<NI_TEST_PLANE;i++) if(s[i]!=0x5a || o[i]!=0x5a) bad++;
    for(unsigned i=0;i<NI_TEST_PLANE;i++) if(d[i]!=0x5a || t[i]!=0x5a) bad++;
    DRAD("cayman: VLIW4 independent layout %u->%u swap32 %u vertex %s %ux%u %s (%u byte/guard differences)",
         src_mode,dst_mode,(unsigned)ni_swap32,ni_vertex_be?"BE":"LE",w,h,bad?"FAIL":"PASS",bad);
    return !bad;
}
/* Runs before DMA setup. Only pixel/guard-verified operators are enabled. */
/* Byte-exact hardware tests, including non-premultiplied values and
 * alpha bytes. Independent truth-table reference, no blend tolerance. */
static void ni_raster_selftest(struct RadeonState *rs,volatile uint8 *s,uint64 gpu)
{
    volatile uint8 *d=s+NI_TEST_PLANE, *m=d+NI_TEST_PLANE;
    const unsigned w=128,h=8,n=w*h*4;
    if(!ni_raw_ok || ni_linear_mode!=0 || ni_target_mode!=0 || ni_swap32 || ni_native_copy) return;
    for(unsigned op=0;op<16 && R.ready;op++) {
        unsigned bad=0;
        for(unsigned i=0;i<3*NI_TEST_PLANE;i++) s[i]=0x5a;
        for(unsigned i=0;i<n;i++) { s[i]=(uint8)(i*29+17); d[i]=(uint8)((i>>3)*71+i*13+3); }
        if(!ni_raster_draw(rs,gpu,gpu+NI_TEST_PLANE,w,h,(uint8)(op*17),FALSE)) bad++;
        else {
            for(unsigned i=0;i<n;i++) {
                uint8 a=(uint8)(i*29+17),b=(uint8)((i>>3)*71+i*13+3);
                if(s[i]!=a || d[i]!=radeon_ni_rop_byte(op,a,b)) bad++;
            }
            for(unsigned i=n;i<NI_TEST_PLANE;i++) if(s[i]!=0x5a || d[i]!=0x5a) bad++;
            for(unsigned i=0;i<NI_TEST_PLANE;i++) if(m[i]!=0x5a) bad++;
        }
        if(!bad) ni_raster_modes|=1u<<op;
        DRAD("cayman: native ROP3 %02x %s (%u byte/guard differences)",op*17,bad?"FAIL":"PASS",bad);
    }
    if(R.ready && (ni_raster_modes&0xffffu)==0xffffu) {
        unsigned bad=0;
        for(unsigned op=0;op<16 && R.ready;op++) {
            for(unsigned i=0;i<2*NI_TEST_PLANE;i++) s[i]=0x5a;
            for(unsigned i=0;i<4;i++) s[i]=(uint8)(0x12+i*57);
            for(unsigned i=0;i<n;i++) d[i]=(uint8)(i*71+3);
            if(!ni_raster_draw(rs,gpu,gpu+NI_TEST_PLANE,w,h,(uint8)(op*17),TRUE)) { bad++; break; }
            for(unsigned i=0;i<n;i++) if(d[i]!=radeon_ni_rop_byte(op,(uint8)(0x12+(i&3)*57),(uint8)(i*71+3))) bad++;
            for(unsigned i=n;i<NI_TEST_PLANE;i++) if(d[i]!=0x5a) bad++;
        }
        if(!bad && R.ready) ni_raster_modes|=NI_RASTER_CONSTANT;
        DRAD("cayman: native constant fill/invert ROP %s (%u differences)",bad?"FAIL":"PASS",bad);
        bad=0;
        for(unsigned bpp=1;bpp<=4 && R.ready;bpp*=2) for(unsigned dm=0;dm<4 && R.ready;dm++) {
            BOOL jam2=(dm&1)!=0,comp=(dm&2)!=0;
            uint32 fg=0x9a12b345u,bg=0x32d4e678u;
            for(unsigned i=0;i<3*NI_TEST_PLANE;i++) s[i]=0x5a;
            for(unsigned i=0;i<n;i+=bpp) {
                BOOL set=((i/bpp*7+i/64)&7)<3;
                radeon_ni_mono_pixel(s+i,m+i,bpp,set,jam2,comp,fg,bg);
                for(unsigned k=0;k<bpp;k++) d[i+k]=(uint8)((i+k)*23+5);
            }
            if((!jam2 && !comp && !ni_raster_draw(rs,gpu+2*NI_TEST_PLANE,gpu+NI_TEST_PLANE,w,h,0x88,FALSE)) ||
               !ni_raster_draw(rs,gpu,gpu+NI_TEST_PLANE,w,h,comp?0x66:jam2?0xcc:0xee,FALSE)) { bad++; break; }
            for(unsigned i=0;i<n;i+=bpp) {
                BOOL set=((i/bpp*7+i/64)&7)<3;
                for(unsigned k=0;k<bpp;k++) {
                    uint8 old=(uint8)((i+k)*23+5),pen=(uint8)((set?fg:jam2?bg:0)>>(8*(bpp-1-k)));
                    uint8 expected=comp?(uint8)(old^pen):(set||jam2)?pen:old;
                    if(d[i+k]!=expected) bad++;
                }
            }
            for(unsigned i=n;i<NI_TEST_PLANE;i++) if(d[i]!=0x5a) bad++;
        }
        if(!bad && R.ready) ni_raster_modes|=NI_RASTER_MONO;
        DRAD("cayman: native template/pattern JAM1 JAM2 complement 8/16/32bpp %s (%u differences)",bad?"FAIL":"PASS",bad);
    }
    if(R.ready && (ni_raster_modes&0xffffu)==0xffffu) {
        /* Overlap and strided partial rows: snapshot S and D first, then
         * commit only the requested bytes. Check every byte of the bitmap. */
        unsigned bad=0;
        for(unsigned pass=0;pass<2 && R.ready;pass++) {
            const unsigned row=60, stride=256, rows=7, src_off=4, dst_off=12;
            const unsigned op=pass?6:12;
            for(unsigned j=0;j<NI_TEST_PLANE;j++) s[j]=(uint8)(j*31+(j>>8)*19+7);
            for(unsigned j=NI_TEST_PLANE;j<3*NI_TEST_PLANE;j++) s[j]=0x5a;
            if(!radeon_cayman_cp_copy_rows(rs,gpu+src_off,stride,gpu+NI_TEST_PLANE,512,row,rows) ||
               !radeon_cayman_cp_copy_rows(rs,gpu+dst_off,stride,gpu+2*NI_TEST_PLANE,512,row,rows) ||
               !ni_raster_draw(rs,gpu+NI_TEST_PLANE,gpu+2*NI_TEST_PLANE,w,h,(uint8)(op*17),FALSE) ||
               !radeon_cayman_cp_copy_rows(rs,gpu+2*NI_TEST_PLANE,512,gpu+dst_off,stride,row,rows)) { bad++; break; }
            for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                uint8 old=(uint8)(j*31+(j>>8)*19+7), expected=old;
                if(j/stride<rows && j%stride>=dst_off && j%stride<dst_off+row) {
                    unsigned k=j-dst_off+src_off;
                    expected=radeon_ni_rop_byte(op,(uint8)(k*31+(k>>8)*19+7),old);
                }
                if(s[j]!=expected) bad++;
            }
            for(unsigned j=n;j<NI_TEST_PLANE;j++) if(d[j]!=0x5a || m[j]!=0x5a) bad++;
        }
        if(!bad && R.ready) ni_raster_modes|=NI_RASTER_STAGED;
        DRAD("cayman: native staged strided/overlapping COPY and XOR %s (%u byte/guard differences)",bad?"FAIL":"PASS",bad);
    }
    DRAD("cayman: native raster capability mask %05lx",(unsigned long)ni_raster_modes);
}

/* Test direct rendering separately from the already working staged path.
 * All 16 minterms, 8 queued draws, constant and texture sources, padded
 * pitches, non-zero X, odd rectangle sizes and untouched guard bytes. */
static void ni_fast_raster_selftest(struct RadeonState *rs,volatile uint8 *s,uint64 gpu)
{
    unsigned bad=0;
    uint64 limit=gpu+4*NI_TEST_PLANE;
    volatile uint8 *d=s+NI_TEST_PLANE;
    if((ni_raster_modes&NI_RASTER_ALL)!=NI_RASTER_ALL || ni_linear_mode!=0 || ni_target_mode!=0 || ni_swap32 || ni_native_copy) return;
    ni_batch_limit=NI_RASTER_BATCH;
    for(unsigned group=0;group<2 && R.ready;group++) {
        for(unsigned i=0;i<2*NI_TEST_PLANE;i++) s[i]=0x5a;
        for(unsigned i=0;i<NI_TEST_PLANE;i++) s[i]=(uint8)(i*17+(i>>7));
        for(unsigned op=0;op<8;op++) {
            uint32 y=op, rop=(group*8+op)*17;
            /* Separate small rectangles on each row; CB ROP uses the
             * destination's original contents. Last two use constant. */
            uint64 sg=gpu+y*512+12, dg=gpu+NI_TEST_PLANE+y*1024+20;
            if(!ni_raster_direct_impl(rs,op<6?sg:0,512,dg,1024,11,1,(uint8)rop,
                       s+2*NI_TEST_PLANE,gpu+2*NI_TEST_PLANE,0x17395b7du,limit)) { bad++; break; }
        }
        if(!radeon_cayman_raster_sync(rs)) { bad++; break; }
        for(unsigned j=0;j<NI_TEST_PLANE;j++) {
            unsigned y=j/1024,x=j%1024;
            uint8 e=0x5a;
            if(y<8 && x>=20 && x<64) {
                unsigned k=x-20;
                uint8 a=y<6?(uint8)((y*512+12+k)*17+((y*512+12+k)>>7)):
                              (uint8)(0x17395b7du>>(24-8*(k&3)));
                e=radeon_ni_rop_byte(group*8+y,a,e);
            }
            if(d[j]!=e) bad++;
            if(s[j]!=(uint8)(j*17+(j>>7))) bad++;
        }
    }
    if(!bad && R.ready) {
        const uint32 stride=768,so=268,doff=284,w=17,h=3;
        for(unsigned j=0;j<2*NI_TEST_PLANE;j++) s[j]=0x5a;
        if(!ni_raster_direct_impl(rs,0,0,gpu+so,stride,w,h,0xcc,s+2*NI_TEST_PLANE,gpu+2*NI_TEST_PLANE,0x11223344u,limit) ||
           !ni_raster_direct_impl(rs,gpu+so,stride,gpu+NI_TEST_PLANE+doff,stride,w,h,0xcc,NULL,0,0,limit) ||
           !ni_raster_direct_impl(rs,0,0,gpu+NI_TEST_PLANE+doff,stride,w,h,0x66,s+2*NI_TEST_PLANE,gpu+2*NI_TEST_PLANE,0xaabbccddu,limit) ||
           !ni_raster_direct_impl(rs,0,0,gpu+so+4,stride,w-1,h,0xcc,s+2*NI_TEST_PLANE,gpu+2*NI_TEST_PLANE,0x98765432u,limit)) bad++;
        if(!radeon_cayman_raster_sync(rs)) bad++;
        for(unsigned j=0;j<NI_TEST_PLANE;j++) {
            uint32 a=j>=so?j-so:0,b=j>=doff?j-doff:0;
            uint8 se=0x5a,de=0x5a;
            if(j>=so && a/stride<h && a%stride<w*4)
                se=(uint8)(((a%stride>=4)?0x98765432u:0x11223344u)>>(24-8*(a&3)));
            if(j>=doff && b/stride<h && b%stride<w*4)
                de=(uint8)((0x11223344u^0xaabbccddu)>>(24-8*(b&3)));
            if(s[j]!=se || d[j]!=de) bad++;
        }
    }
    ni_batch_limit=1;
    ni_fast_raster=!bad && R.ready;
    DRAD("cayman: direct raster + batched ROP guard test %s (%u differences)",ni_fast_raster?"PASS":"FAIL",bad);
}
/* Candidate 8/16-bit paths are independent of verified 32-bit modes.
 * Check all minterms, odd X/width, independent pitches, constant inputs,
 * and every byte outside the destination. */
static void ni_pixel_raster_selftest(struct RadeonState *rs,volatile uint8 *mem,uint64 gpu)
{
    ni_pixel_raw_modes=0;
    if(!CAYMAN_PIXEL_SHADER || ni_pixel_blacklisted || !ni_fast_raster || !R.ready) return;
    for(unsigned b=1;b<=2 && R.ready;b++) {
        unsigned f=b==1?NI_PIX_RAW8:NI_PIX_RAW16,bad=0;
        ni_batch_limit=NI_RASTER_BATCH;
        for(unsigned group=0;group<2 && R.ready;group++) {
            for(unsigned j=0;j<2*NI_TEST_PLANE;j++) mem[j]=j<NI_TEST_PLANE?(uint8)(j*31+(j>>5)):0x5a;
            ppc_sync();
            for(unsigned i=0;i<8;i++) {
                unsigned op=group*8+i;
                uint64 src=i<6?gpu+i*256+b:0;
                if(ni_pixel_draw_impl(rs,src,256,f,gpu+NI_TEST_PLANE+i*512+3*b,512,f,17,1,
                    (uint8)(op*17),0,radeon_ni_pixel_mask(f),mem+2*NI_TEST_PLANE,gpu+2*NI_TEST_PLANE,0x172b172bu,gpu+4*NI_TEST_PLANE,FALSE,0,0,0)!=1) { bad++; break; }
            }
            if(!radeon_cayman_raster_sync(rs)) { bad++; break; }
            for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                unsigned y=j/512,x=j%512;
                uint8 expected=0x5a;
                if(y<8 && x>=3*b && x<20*b) {
                    unsigned k=x-3*b, si=y*256+b+k;
                    uint8 a=y<6?(uint8)(si*31+(si>>5)):b==1?0x17:(k&1)?0x2b:0x17;
                    expected=radeon_ni_rop_byte(group*8+y,a,expected);
                }
                if(mem[NI_TEST_PLANE+j]!=expected || mem[j]!=(uint8)(j*31+(j>>5))) bad++;
            }
        }
        ni_batch_limit=1;
        if(!bad && R.ready) ni_pixel_raw_modes|=1u<<b;
        DRAD("cayman: native raw %u-bit odd raster/ROP guards %s (%u differences)",b*8,bad?"FAIL":"PASS",bad);
    }
}
/* Color oracle operates on explicit framebuffer bytes, never host casts.
 * Use exact component endpoints and partial alpha for blend checks. */
static void ni_pixel_store(volatile uint8 *p,unsigned f,unsigned r,unsigned g,unsigned b,unsigned a)
{
    if(!f) {p[0]=a;p[1]=r;p[2]=g;p[3]=b;return;}
    BOOL bgr=f==NI_PIX_BGR565LE||f==NI_PIX_BGR555LE;
    if(bgr) {unsigned t=r;r=b;b=t;}
    BOOL is565=radeon_ni_pixel_hwformat(f)==8;
    unsigned word=((r*31+127)/255)<<(is565?11:10);
    word|=((g*(is565?63:31)+127)/255)<<5; word|=(b*31+127)/255;
    if(!is565 && a>=128) word|=0x8000;
    if(radeon_ni_pixel_endian(f)) {p[0]=word>>8;p[1]=word;} else {p[0]=word;p[1]=word>>8;}
}
static void ni_pixel_read(const volatile uint8 *p,unsigned f,unsigned *v)
{
    if(!f) {v[0]=p[1];v[1]=p[2];v[2]=p[3];v[3]=p[0];return;}
    unsigned word=radeon_ni_pixel_endian(f)?((unsigned)p[0]<<8)|p[1]:((unsigned)p[1]<<8)|p[0];
    BOOL is565=radeon_ni_pixel_hwformat(f)==8;
    unsigned gmax=is565?63:31;
    v[0]=(((word>>(is565?11:10))&31)*255+15)/31;
    v[1]=(((word>>5)&gmax)*255+gmax/2)/gmax;
    v[2]=((word&31)*255+15)/31;
    if(f==NI_PIX_BGR565LE||f==NI_PIX_BGR555LE) {unsigned t=v[0];v[0]=v[2];v[2]=t;}
    v[3]=255;
}
static void ni_pixel_color_selftest(struct RadeonState *rs,volatile uint8 *mem,uint64 gpu)
{
    for(unsigned i=0;i<NI_PIX_COUNT;i++) ni_pixel_pairs[i]=ni_pixel_override_pairs[i]=ni_pixel_mask_pairs[i]=0;
    if(!CAYMAN_PIXEL_SHADER || ni_pixel_blacklisted || !ni_fast_raster || !R.ready) return;
    /* ARGB -> each packed format, packed -> ARGB, and same packed format.
     * Cross-packed conversions are deliberately left on the old fallback. */
    for(unsigned sf=0;sf<NI_PIX_COUNT && R.ready;sf++) {
        if(sf==NI_PIX_RAW8||sf==NI_PIX_RAW16) continue;
        for(unsigned df=0;df<NI_PIX_COUNT && R.ready;df++) {
            if(df==NI_PIX_RAW8||df==NI_PIX_RAW16||(!sf&&!df)||(sf&&df&&sf!=df)) continue;
            unsigned sb=radeon_ni_pixel_bytes(sf),db=radeon_ni_pixel_bytes(df);
            for(unsigned variant=0;variant<6 && R.ready;variant++) {
                unsigned op=(variant&1)?3:1;
                BOOL override=variant==2||variant==3;
                unsigned mf=variant>=4?variant-3:0;
                if(mf) { op=3; if(!(ni_mask2_modes&(mf==1?1u:4u))) continue; }
                unsigned mb=mf==1?1:4,bad=0;
                for(unsigned j=0;j<3*NI_TEST_PLANE;j++) mem[j]=0x5a;
                for(unsigned y=0;y<3;y++) for(unsigned x=0;x<17;x++) {
                    unsigned a=(x%3)*127+(x%3==2), rr=(x&1)*255,gg=((x>>1)&1)*255,bb=((x>>2)&1)*255;
                    ni_pixel_store(mem+y*256+(x+1)*sb,sf,rr,gg,bb,a);
                    ni_pixel_store(mem+NI_TEST_PLANE+y*512+(x+3)*db,df,255-rr,255-gg,255-bb,(x&1)?255:55);
                    if(mf) mem[2*NI_TEST_PLANE+y*256+(x+1)*mb]=(uint8)((x%3)*127+(x%3==2));
                }
                ppc_sync();
                int result=ni_pixel_draw_impl(rs,gpu+sb,256,sf,gpu+NI_TEST_PLANE+3*db,512,df,17,3,0xcc,
                     op==3?RADEON_NI_BLEND_WORD(4,5,0,1,5,0):RADEON_NI_PREMULT_BLEND,7,NULL,0,0,gpu+3*NI_TEST_PLANE,
                     override,mf?gpu+2*NI_TEST_PLANE+mb:0,256,mf);
                if(result!=1 || !radeon_cayman_raster_sync(rs)) bad++;
                if(R.ready) for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                    unsigned y=j/512,x=j%512;
                    if(y>=3||x<3*db||x>=20*db) { if(mem[NI_TEST_PLANE+j]!=0x5a) bad++; }
                    else if(x%db==0) {
                        unsigned px=x/db-3,v[4],a[4],expect[4]; uint8 bytes[4];
                        ni_pixel_read(mem+y*256+(px+1)*sb,sf,a);
                        unsigned alpha=override?255:mf?(px%3)*127+(px%3==2):a[3];
                        unsigned inv=op==3?255-alpha:0;
                        ni_pixel_store(bytes,df,(a[0]*alpha+(255-a[0])*inv+127)/255,
                            (a[1]*alpha+(255-a[1])*inv+127)/255,
                            (a[2]*alpha+(255-a[2])*inv+127)/255,255);
                        ni_pixel_read(bytes,df,expect); ni_pixel_read(mem+NI_TEST_PLANE+j,df,v);
                        for(unsigned c=0;c<3;c++) {int diff=(int)v[c]-(int)expect[c]; if(diff < -(df?8:2)||diff>(df?8:2)) bad++;}
                        if(!df && v[3]!=((px&1)?255u:55u)) bad++;
                        if(df && radeon_ni_pixel_hwformat(df)==10 && (!!(mem[NI_TEST_PLANE+j+(radeon_ni_pixel_endian(df)?0:1)]&0x80)!=(px&1))) bad++;
                    }
                }
                if(R.ready) for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                    unsigned y=j/256,x=j%256; uint8 bytes[4];
                    if(y<3 && x>=sb && x<18*sb) {unsigned px=x/sb-1;ni_pixel_store(bytes,sf,(px&1)*255,((px>>1)&1)*255,((px>>2)&1)*255,(px%3)*127+(px%3==2)); if(mem[j]!=bytes[x%sb]) bad++;}
                    else if(mem[j]!=0x5a) bad++;
                }
                if(R.ready && mf) for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                    unsigned y=j/256,x=j%256; uint8 expected=0x5a;
                    if(y<3 && x>=mb && x<18*mb && x%mb==0) {unsigned px=x/mb-1;expected=(uint8)((px%3)*127+(px%3==2));}
                    if(mem[2*NI_TEST_PLANE+j]!=expected) bad++;
                }
                if(!bad && R.ready) {
                    if(mf) ni_pixel_mask_pairs[sf]|=1u<<(df*2+(mf==2));
                    else if(override) ni_pixel_override_pairs[sf]|=1u<<(df*2+(op==3));
                    else ni_pixel_pairs[sf]|=1u<<(df*2+(op==3));
                }
                DRAD("cayman: packed composite %u -> %u op %u override %u mask %u %s (%u differences)",sf,df,op,(unsigned)override,mf,bad?"FAIL":"PASS",bad);
            }
        }
    }
}
static void ni_visible_selftest(struct RadeonState *rs,volatile uint8 *s,uint64 gpu)
{
    volatile uint8 *d=s+NI_TEST_PLANE;
    ni_visible_modes=0;
    for(unsigned mode=0;mode<4 && R.ready;mode++) {
        unsigned bad=0;
        for(unsigned pass=0;pass<2 && R.ready;pass++) {
            const unsigned sw=pass?64:32,sh=7,sp=512,dp=1024,so=260,doff=268;
            unsigned w=(mode&1)?sw*2:sw,h=(mode&1)?sh*2:sh;
            float step=(mode&1)?0.5f:1.0f;
            for(unsigned j=0;j<2*NI_TEST_PLANE;j++) s[j]=0x5a;
            for(unsigned y=0;y<sh;y++) for(unsigned x=0;x<sw;x++) for(unsigned k=0;k<4;k++)
                s[so+y*sp+x*4+k]=ni_test_pixel(x,y,pass,k);
            for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) for(unsigned k=0;k<4;k++)
                d[doff+y*dp+x*4+k]=ni_test_pixel(x+13,y+11,pass+67,k);
            /* A waited draw and two dependent queued blends exercise both
             * standalone and asynchronous state reuse, including alpha. */
            ni_batch_limit=pass?NI_RASTER_BATCH:1;
            int result=ni_visible_draw(rs,gpu+so,sp,sw,sh,gpu+NI_TEST_PLANE+doff,dp,w,h,0,0,step,step,(mode&2)!=0,FALSE,pass!=0);
            if(pass && result==1)
                result=ni_visible_draw(rs,gpu+so,sp,sw,sh,gpu+NI_TEST_PLANE+doff,dp,w,h,0,0,step,step,(mode&2)!=0,FALSE,TRUE);
            BOOL done=radeon_cayman_raster_sync(rs); ni_batch_limit=1;
            if(result!=1 || !done) { bad++; break; }
            for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                unsigned si=j>=so?j-so:0,di=j>=doff?j-doff:0;
                uint8 se=0x5a,de=0x5a;
                if(j>=so && si/sp<sh && si%sp<sw*4) se=ni_test_pixel((si%sp)/4,si/sp,pass,si&3);
                if(j>=doff && di/dp<h && di%dp<w*4) {
                    unsigned x=(di%dp)/4,y=di/dp,k=di&3, xx=(unsigned)((x+0.5f)*step), yy=(unsigned)((y+0.5f)*step);
                    uint8 sc[4],dc[4];
                    for(unsigned q=0;q<4;q++) { sc[q]=ni_test_pixel(xx,yy,pass,q); dc[q]=ni_test_pixel(x+13,y+11,pass+67,q); }
                    if(mode&2) sc[0]=255;
                    if(pass) for(unsigned q=1;q<4;q++) dc[q]=(uint8)radeon_ni_pd_channel(3,TRUE,sc,dc,q);
                    de=(uint8)radeon_ni_pd_channel(3,TRUE,sc,dc,k);
                }
                int delta=(int)d[j]-(int)de;
                BOOL pixel=j>=doff && di/dp<h && di%dp<w*4;
                if(s[j]!=se || (pixel && (di&3)?(delta< -2 || delta>2):delta!=0)) bad++;
            }
        }
        if(!bad && R.ready) ni_visible_modes|=1u<<mode;
        DRAD("cayman: direct visible SrcOver mode %u (scale=%u alpha override=%u) %s (%u differences)",mode,mode&1u,(mode>>1)&1u,bad?"FAIL":"PASS",bad);
    }
    DRAD("cayman: direct visible SrcOver mask %x",(unsigned)ni_visible_modes);
}
/* Real GPU oracle: non-uniform alpha, clipped shared diagonal, both
 * windings, point/bilinear and consecutive overlapping triangle lists.
 * Check all untouched bytes, source preservation and destination alpha. */
static void ni_vertex_selftest(struct RadeonState *rs,volatile uint8 *mem,uint64 gpu)
{
    ni_vertex_modes=ni_vertex_alpha_modes=0;
    for(unsigned variant=0;variant<2 && R.ready;variant++)
    for(unsigned mode=0;mode<52 && R.ready;mode++) {
        struct RadeonNIVertexDraw p={0}; unsigned bad=0;
        p.src=gpu; p.dst=gpu+NI_TEST_PLANE; p.temp=gpu+2*NI_TEST_PLANE;
        p.sp=p.dp=256; p.sw=16; p.sh=8; p.dw=32; p.dh=16;
        p.temp_bytes=NI_TEST_PLANE; p.alpha=variant?0.5f:1.0f; p.op=radeon_ni_vertex_op(mode/4); p.bil=(mode&2)!=0; p.override_alpha=(mode&1)!=0;
        p.x0=3; p.y0=2; p.x1=22; p.y1=13;
        for(unsigned j=0;j<3*NI_TEST_PLANE;j++) mem[j]=0x5a;
        for(unsigned y=0;y<p.sh;y++) for(unsigned x=0;x<p.sw;x++) for(unsigned k=0;k<4;k++)
            mem[y*p.sp+x*4+k]=ni_test_pixel(x,y,29,k);
        for(unsigned y=0;y<p.dh;y++) for(unsigned x=0;x<p.dw;x++) for(unsigned k=0;k<4;k++)
            mem[NI_TEST_PLANE+y*p.dp+x*4+k]=ni_test_pixel(x,y,111,k);
        /* A 2x scaled quad, shared edge. Second triangle opposite winding.
         * Source coords in texels, not normalized. */
        const float v[24]={0,0,0,0, 0,16,0,8, 32,16,16,8,
                           0,0,0,0, 32,0,16,0, 32,16,16,8};
        ni_batch_limit=NI_RASTER_BATCH;
        BOOL ok=ni_vertex_prepare(rs,&p);
        if(ok) ok=ni_vertex_draw(rs,&p,v,2)==1;
        if(ok) ok=ni_vertex_draw(rs,&p,v,2)==1;
        if(!radeon_cayman_raster_sync(rs)) ok=FALSE;
        ni_batch_limit=1;
        if(!ok) bad++;
        if(ok) for(unsigned j=0;j<NI_TEST_PLANE;j++) {
            unsigned y=j/p.dp,x=(j%p.dp)/4,k=j&3;
            uint8 se=y<p.sh && x<p.sw?ni_test_pixel(x,y,29,k):0x5a;
            uint8 de=y<p.dh && x<p.dw?ni_test_pixel(x,y,111,k):0x5a;
            BOOL inside=x>=p.x0 && x<p.x1 && y>=p.y0 && y<p.y1;
            float expected=de;
            if(inside && k) {
                float fx=(x+0.5f)*0.5f-(p.bil?0.5f:0),fy=(y+0.5f)*0.5f-(p.bil?0.5f:0);
                int ix=(int)fx,iy=(int)fy; if(fx<ix) ix--; if(fy<iy) iy--;
                float ax=p.bil?fx-ix:0,ay=p.bil?fy-iy:0,alpha=0,value=0;
                for(unsigned yy=0;yy<2;yy++) for(unsigned xx=0;xx<2;xx++) {
                    int sx=ix+xx,sy=iy+yy; if(sx<0)sx=0; if(sx>15)sx=15; if(sy<0)sy=0; if(sy>7)sy=7;
                    float f=(xx?ax:1-ax)*(yy?ay:1-ay),a=(p.override_alpha?255.0f:ni_test_pixel(sx,sy,29,0))*p.alpha;
                    alpha+=f*a; value+=f*a*ni_test_pixel(sx,sy,29,k)/255.0f;
                }
                for(unsigned pass=0;pass<2;pass++) {
                    unsigned sa=(unsigned)(alpha+0.5f);
                    unsigned sf=radeon_ni_pd_factor(radeon_ni_pd_factors[p.op][0],sa,255);
                    unsigned df=radeon_ni_pd_factor(radeon_ni_pd_factors[p.op][1],sa,255);
                    expected=value*(sf/255.0f)+expected*(df/255.0f);
                    if(expected>255) expected=255;
                    expected=(float)(unsigned)(expected+0.5f);
                }
            }
            int diff=(int)mem[NI_TEST_PLANE+j]-(int)(expected+0.5f);
            if(mem[j]!=se || (inside && k?(diff< -3 || diff>3):diff!=0)) bad++;
            unsigned plane_bytes=p.sp*((p.sh+7u)&~7u);
            unsigned planes=radeon_ni_vertex_temp_planes(&p);
            if(j>=plane_bytes*planes || (j%plane_bytes)/p.sp>=p.sh || (j%p.sp)/4>=p.sw)
                if(mem[2*NI_TEST_PLANE+j]!=0x5a) bad++;
        }
        if(!bad && R.ready) {
            if(variant) ni_vertex_alpha_modes|=1ULL<<mode; else ni_vertex_modes|=1ULL<<mode;
        }
        DRAD("cayman: native triangle list op %u filter %u override %u constant-alpha %u %s (%u differences)",p.op,p.bil,p.override_alpha,variant,bad?"FAIL":"PASS",bad);
    }
    DRAD("cayman: verified native vertex mode mask %02lx (legacy eight)",(unsigned long)(ni_vertex_modes&255u));
    DRAD("cayman: verified native vertex all 52 mode bits %08lx:%08lx",
         (unsigned long)(ni_vertex_modes>>32),(unsigned long)(uint32)ni_vertex_modes);
    DRAD("cayman: verified native vertex constant SrcAlpha 52 mode bits %08lx:%08lx",
         (unsigned long)(ni_vertex_alpha_modes>>32),(unsigned long)(uint32)ni_vertex_alpha_modes);
}
static void ni_fast_comp_selftest(struct RadeonState *rs,volatile uint8 *s,uint64 gpu)
{
    volatile uint8 *d=s+NI_TEST_PLANE,*o=d+NI_TEST_PLANE;
    for(unsigned mode=0;mode<30 && R.ready;mode++) {
        if(!(ni_comp_modes&(1u<<mode))) continue;
        unsigned op=mode/2,bad=0; BOOL keep=(mode&1)!=0;
        uint32 blend;
        if(!radeon_ni_pd_blend(op,keep,&blend)) continue;
        for(unsigned pass=0;pass<2 && R.ready;pass++) {
            uint32 w=pass?128:64,h=pass?15:7,sp=pass?768:512,dp=pass?768:1024;
            uint32 pitch=radeon_cayman_packed_pitch(w),ph=radeon_cayman_packed_height(h);
            const uint32 so=260,doff=268;
            for(unsigned j=0;j<4*NI_TEST_PLANE;j++) s[j]=0x5a;
            for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) for(unsigned k=0;k<4;k++) {
                s[so+y*sp+x*4+k]=ni_test_pixel(x,y,pass,k);
                d[doff+y*dp+x*4+k]=ni_test_pixel(x+13,y+11,pass+67,k);
            }
            if(ni_comp_fast_strip(rs,op,keep,gpu+so,sp,gpu+NI_TEST_PLANE+doff,dp,
                     gpu+2*NI_TEST_PLANE,gpu+3*NI_TEST_PLANE,pitch/4,ph,w,h,blend)!=1) { bad++; break; }
            for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
                uint8 sc[4],dc[4];
                for(unsigned k=0;k<4;k++) { sc[k]=ni_test_pixel(x,y,pass,k); dc[k]=ni_test_pixel(x+13,y+11,pass+67,k); }
                for(unsigned k=0;k<4;k++) {
                    int delta=(int)o[y*pitch+x*4+k]-(int)radeon_ni_pd_channel(op,keep,sc,dc,k);
                    if(delta< -2 || delta>2 || (keep && !k && delta)) {
                        if(!bad) DRAD("cayman: batched op %u mode %u first mismatch (%u,%u) channel %u got %u expected %u",op,mode,x,y,k,(unsigned)o[y*pitch+x*4+k],radeon_ni_pd_channel(op,keep,sc,dc,k));
                        bad++;
                    }
                }
            }
            for(unsigned j=0;j<NI_TEST_PLANE;j++) {
                unsigned si=j>=so?j-so:0,di=j>=doff?j-doff:0;
                uint8 se=0x5a,de=0x5a;
                if(j>=so && si/sp<h && si%sp<w*4) se=ni_test_pixel((si%sp)/4,si/sp,pass,si&3);
                if(j>=doff && di/dp<h && di%dp<w*4) de=ni_test_pixel((di%dp)/4+13,di/dp+11,pass+67,di&3);
                if(s[j]!=se || d[j]!=de || ((j/pitch>=h || j%pitch>=w*4) && o[j]!=0x5a)) bad++;
            }
        }
        if(!bad && R.ready) ni_fast_comp_modes|=1u<<mode;
        DRAD("cayman: batched strided composite op %u%s %s (%u differences)",op,keep?" IgnoreDestAlpha":"",bad?"FAIL":"PASS",bad);
    }
    DRAD("cayman: batched direct-input composite mask %08lx",(unsigned long)ni_fast_comp_modes);
}
uint32 radeon_cayman_raster_test(struct RadeonState *rs,volatile uint32 *test,uint64 gpu)
{
    ni_raster_modes=0; ni_fast_raster=FALSE; ni_batch_count=0; ni_batch_limit=1;
    ni_fast_comp_modes=0; ni_fast_ext=ni_queue_private=FALSE;
    if(test && !(gpu&4095u) && radeon_cayman_render_ok(rs))
        ni_raster_selftest(rs,(volatile uint8 *)test,gpu);
    return radeon_cayman_raster_modes(rs);
}
void radeon_cayman_raster_fast_test(struct RadeonState *rs,volatile uint32 *test,uint64 gpu)
{
    if(!test || (gpu&4095u) || !radeon_cayman_cp_idle(rs) || !ni_raw_ok) return;
    if(test && R.ready && ni_raw_ok) {
        ni_cache_state=TRUE; ni_state_valid=FALSE;
        ni_fast_raster_selftest(rs,(volatile uint8 *)test,gpu);
        if(!ni_fast_raster && R.ready) {
            ni_cache_state=FALSE; ni_state_valid=FALSE;
            ni_fast_raster_selftest(rs,(volatile uint8 *)test,gpu);
        }
        DRAD("cayman: persistent native raster state %s",ni_cache_state && ni_fast_raster?"verified":"disabled");
    }
    if(test && R.ready && ni_raw_ok && ni_linear_mode==0 && !ni_swap32) {
        ni_fast_comp_selftest(rs,(volatile uint8 *)test,gpu);
        if(R.ready && ni_ext_modes) {
            uint32 baseline=ni_ext_modes;
            ni_ext_modes=0; ni_fast_ext=TRUE;
            ni_extended_selftest(rs,(volatile uint8 *)test,gpu);
            ni_fast_ext=R.ready && ni_ext_modes==baseline;
            if(R.ready) ni_ext_modes=baseline;
            DRAD("cayman: batched extended composite %s",ni_fast_ext?"PASS":"disabled (baseline retained)");
        }
        if(R.ready) ni_visible_selftest(rs,(volatile uint8 *)test,gpu);
        if(R.ready && ni_ext_modes) ni_extended_selftest_impl(rs,(volatile uint8 *)test,gpu,TRUE);
        if(R.ready) ni_vertex_selftest(rs,(volatile uint8 *)test,gpu);
        if(R.ready && ni_ext_modes) ni_dest_selftest(rs,(volatile uint8 *)test,gpu);
        if(R.ready && ni_ext_modes && !ni_optional95_blacklisted) {
            ni_mask_crop_selftest(rs,(volatile uint8 *)test,gpu);
            if(R.ready) ni_mask2_selftest(rs,(volatile uint8 *)test,gpu);
            if(!R.ready) ni_optional95_blacklisted=TRUE;
        }
        if(R.ready && !ni_pixel_blacklisted) {
            ni_pixel_raster_selftest(rs,(volatile uint8 *)test,gpu);
            if(R.ready) ni_pixel_color_selftest(rs,(volatile uint8 *)test,gpu);
            if(!R.ready) ni_pixel_blacklisted=TRUE;
        }
    }
    ni_direct_draws=ni_direct_batches=ni_comp_fast_strips=ni_state_loads=ni_visible_draws=0;
}

BOOL radeon_cayman_optional95_failed(void) { return ni_optional95_blacklisted || ni_pixel_blacklisted; }

uint32 radeon_cayman_composite_test(struct RadeonState *rs, volatile uint32 *shader,
                                   uint64 shader_gpu, volatile uint32 *test, uint64 test_gpu)
{
    unsigned mode,i,k,bad;
    ni_pixel_src=ni_pixel_dst=ni_pixel_raw_modes=ni_pixel_raster_draws=ni_pixel_composite_draws=0;
    for(i=0;i<NI_PIX_COUNT;i++) ni_pixel_pairs[i]=ni_pixel_override_pairs[i]=ni_pixel_mask_pairs[i]=0;
    ni_fast_raster=FALSE; ni_batch_count=0; ni_batch_limit=1;
    ni_fast_comp_modes=0; ni_fast_ext=ni_queue_private=FALSE;
    ni_direct_draws=ni_direct_batches=ni_comp_fast_strips=ni_state_loads=ni_visible_draws=0;
    ni_visible_modes=ni_visible_ext_modes=0; ni_vertex_modes=ni_vertex_alpha_modes=0; ni_cache_state=ni_state_valid=FALSE;
    for(unsigned m=0;m<6;m++) ni_dest_modes[m]=0;
    ni_comp_modes=0; ni_raster_modes=0; ni_ext_modes=0; ni_direct_modes=0; ni_direct_testing=FALSE; ni_mask_native_modes=ni_mask_crop_modes=0; ni_mask2_modes=ni_mask2_direct_modes=ni_mask2_format=ni_mask2_draws=ni_mask2_direct_draws=0; ni_raw_ok=FALSE; ni_rm_seq=0;
    if (!rs || rs->chip!=CHIP_CAYMAN || rs->shared || !R.ready || !shader || !test ||
        ((shader_gpu|test_gpu)&4095)) return 0;
    ni_shader_cpu=shader; ni_shader_gpu=shader_gpu;
    for(i=0;i<ARRAY_SIZE(ni_vs);i++) ni_le_word(shader+i,ni_vs[i]);
    for(i=0;i<ARRAY_SIZE(ni_ps);i++) ni_le_word(shader+64+i,ni_ps[i]);
    for(i=0;i<ARRAY_SIZE(ni_ps_mask);i++) ni_le_word(shader+NI_MASK_PS_OFFSET/4+i,ni_ps_mask[i]);
    if(!rs->cayman_tiling_valid) return 0;
    {
        struct RadeonCaymanTiling live;
        uint32 gb=rad_rreg32(rs,0x98f8), hdp=rad_rreg32(rs,0x2f48), dmif=rad_rreg32(rs,0x0bd4);
        if(!radeon_cayman_decode_tiling(gb,rad_rreg32(rs,0x2760),&live) ||
           live.tile_config!=rs->cayman_tile_config || hdp==0xffffffffu || dmif==0xffffffffu ||
           ((gb^hdp)&0x33773777u) || ((gb^dmif)&0x30073777u)) {
            DRAD("cayman: address geometry changed after CP reset (GB %08lx HDP %08lx DMIF %08lx); native render deferred",
                 (unsigned long)gb,(unsigned long)hdp,(unsigned long)dmif);
            rs->cayman_tiling_valid=FALSE; return 0;
        }
    }
    volatile uint8 *s=(volatile uint8 *)test, *d=s+NI_TEST_PLANE, *o=d+NI_TEST_PLANE, *t=o+NI_TEST_PLANE;
    /* Prefer unswapped linear general (P96's 256-byte base alignment),
     * then linear aligned with correct MC-derived pitch/base alignment.
     * Cross-check both directions using independently encoded microtiles.
     * A tiled identity copy by itself is insufficient to enable Mesa. */
    ni_native_copy=FALSE;
    int linear_candidate=-1;
    for (unsigned candidate=0;candidate<6 && R.ready;candidate++) {
        unsigned linear=candidate<2?0u:1u;
        BOOL raw=TRUE, cross=TRUE;
        ni_vertex_be=(candidate&1u)==0;
        ni_swap32=candidate>=4;
        for (unsigned pass=0;pass<2;pass++) {
            unsigned w=128,h=8*(pass+1);
            if(!ni_test_layout(rs,s,test_gpu,linear,linear,w,h,pass)) raw=FALSE;
            if(!R.ready) return 0;
            if(!ni_test_layout(rs,s,test_gpu,linear,2,w,h,pass)) cross=FALSE;
            if(!R.ready) return 0;
            if(!ni_test_layout(rs,s,test_gpu,2,linear,w,h,pass)) cross=FALSE;
            if(!R.ready) return 0;
        }
        if(raw && linear_candidate<0) linear_candidate=(int)candidate;
        if(raw && cross) {
            ni_linear_mode=ni_target_mode=linear;
            ni_raw_ok=TRUE;
            DRAD("cayman: linear copy and independent 1D conversion PASS; selected layout %u swap32 %u",linear,(unsigned)ni_swap32);
            break;
        }
    }
    if(!ni_raw_ok) {
        if(linear_candidate>=0) {
            unsigned candidate=(unsigned)linear_candidate;
            ni_linear_mode=ni_target_mode=candidate<2?0u:1u;
            ni_vertex_be=(candidate&1u)==0; ni_swap32=candidate>=4;
            DRAD("cayman: linear identity verified, mixed layout failed; pointwise operators only, RM remains disabled");
        } else {
            BOOL tiled=FALSE;
            ni_native_copy=FALSE;
            for(unsigned candidate=0;candidate<4 && R.ready;candidate++) {
                ni_vertex_be=(candidate&1u)==0; ni_swap32=candidate>=2;
                if(ni_test_layout(rs,s,test_gpu,2,2,128,8,0) &&
                   ni_test_layout(rs,s,test_gpu,2,2,128,16,1)) { tiled=TRUE; break; }
            }
            if(!tiled) {
                ni_swap32=FALSE; ni_vertex_be=TRUE; ni_native_copy=TRUE;
                if(R.ready) (void)ni_test_layout(rs,s,test_gpu,2,2,128,16,0);
                ni_native_copy=FALSE;
                return 0;
            }
            DRAD("cayman: tiled ARGB copy verified; testing private staged pointwise blend, RM remains disabled");
        }
    }
    for(mode=0;mode<30 && R.ready;mode++) {
        unsigned op=mode/2, total_bad=0;
        BOOL keep=(mode&1)!=0, completed=TRUE;
        for(unsigned pass=0;pass<2;pass++) {
            unsigned w=pass?128:64, h=pass?16:7;
            unsigned sp=w*4+32, dp=w*4+64, so=4, doff=12;
            unsigned pitch=radeon_cayman_packed_pitch(w), ph=radeon_cayman_packed_height(h);
            /* 4 KiB per stage plane: the 128x16 case must render 2 strips. */
            uint32 temp_bytes=3*4096u;
            for(i=0;i<6*NI_TEST_PLANE;i++) s[i]=0x5a;
            for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
                for(k=0;k<4;k++) {
                    s[so+y*sp+x*4+k]=ni_test_pixel(x,y,pass,k);
                    d[doff+y*dp+x*4+k]=ni_test_pixel(x+13,y+11,pass+67,k);
                }
            }
            if(!ni_composite_render(rs,op,keep,test_gpu+so,test_gpu+NI_TEST_PLANE+doff,test_gpu+2*NI_TEST_PLANE,
                                    test_gpu+3*NI_TEST_PLANE,temp_bytes,sp,dp,w,h)) { completed=FALSE; break; }
            bad=0;
            for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
                uint8 sc[4],dc[4];
                for(k=0;k<4;k++) { sc[k]=ni_test_pixel(x,y,pass,k); dc[k]=ni_test_pixel(x+13,y+11,pass+67,k); }
                for(k=0;k<4;k++) {
                    int expected=radeon_ni_pd_channel(op,keep,sc,dc,k);
                    int diff=(int)o[y*pitch+x*4+k]-expected;
                    if(diff < -2 || diff > 2 || (keep && k==0 && diff)) {
                        if(!bad) DRAD("cayman: VLIW4 op %u mode %u first mismatch (%u,%u) channel %u got %u expected %u",op,mode,x,y,k,(unsigned)o[y*pitch+x*4+k],(unsigned)expected);
                        bad++;
                    }
                }
            }
            /* Check every byte of both original strided buffers, including
             * gaps and guards, and the unused reserved scratch area. */
            for(i=0;i<NI_TEST_PLANE;i++) {
                unsigned si=i>=so?i-so:0, di=i>=doff?i-doff:0;
                uint8 se=0x5a,de=0x5a;
                if(i>=so && si/sp<h && si%sp<w*4) se=ni_test_pixel((si%sp)/4,si/sp,pass,si&3);
                if(i>=doff && di/dp<h && di%dp<w*4) de=ni_test_pixel((di%dp)/4+13,di/dp+11,pass+67,di&3);
                if(s[i]!=se || d[i]!=de || (i>=pitch*ph && o[i]!=0x5a)) bad++;
            }
            for(i=temp_bytes;i<3*NI_TEST_PLANE;i++) if(t[i]!=0x5a) bad++;
            total_bad+=bad;
            DRAD("cayman: VLIW4 operator %u%s %ux%u strided/guard test %s (%u byte/channel or guard differences)",op,keep?" IgnoreDestAlpha":"",w,h,bad?"FAIL":"PASS",bad);
        }
        if(!completed) DRAD("cayman: VLIW4 operator %u%s staged render incomplete",op,keep?" IgnoreDestAlpha":"");
        if(completed && !total_bad) ni_comp_modes|=1u<<mode;
    }
    if(R.ready && ni_raw_ok && ni_linear_mode==0 && !ni_swap32) {
        ni_direct_testing=TRUE;
        for(mode=0;mode<30 && R.ready;mode++) {
            if(!(ni_comp_modes&(1u<<mode))) continue;
            unsigned op=mode/2; BOOL keep=(mode&1)!=0; unsigned err=0;
            const unsigned w=128,h=16,pitch=512,bytes=pitch*h;
            for(i=0;i<6*NI_TEST_PLANE;i++) s[i]=0x5a;
            for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) for(k=0;k<4;k++) {
                s[y*pitch+x*4+k]=ni_test_pixel(x,y,5,k);
                d[y*pitch+x*4+k]=ni_test_pixel(x+13,y+11,72,k);
            }
            if(!ni_composite_render(rs,op,keep,test_gpu,test_gpu+NI_TEST_PLANE,test_gpu+2*NI_TEST_PLANE,
                                     test_gpu+3*NI_TEST_PLANE,3*4096,pitch,pitch,w,h)) err++;
            else {
                for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
                    uint8 sc[4],dc[4];
                    for(k=0;k<4;k++) { sc[k]=ni_test_pixel(x,y,5,k); dc[k]=ni_test_pixel(x+13,y+11,72,k); }
                    for(k=0;k<4;k++) {
                        unsigned i0=y*pitch+x*4+k;
                        int delta=(int)o[i0]-(int)radeon_ni_pd_channel(op,keep,sc,dc,k);
                        if(delta < -2 || delta > 2 || (keep && !k && delta) || s[i0]!=sc[k] || d[i0]!=dc[k]) err++;
                    }
                }
                for(i=bytes;i<NI_TEST_PLANE;i++) if(s[i]!=0x5a || d[i]!=0x5a || o[i]!=0x5a) err++;
            }
            if(!err) ni_direct_modes|=1u<<mode;
            DRAD("cayman: direct linear input op %u%s %s (%u differences)",op,keep?" IgnoreDestAlpha":"",err?"FAIL":"PASS",err);
        }
        ni_direct_testing=FALSE;
        DRAD("cayman: direct input verified mode mask %08lx",(unsigned long)ni_direct_modes);
    }
    if(R.ready && ni_raw_ok) ni_extended_selftest(rs,s,test_gpu);
    if(R.ready && ni_raw_ok) ni_native_mask_selftest(rs,s,test_gpu);
    if(!R.ready) { ni_comp_modes=0; ni_raster_modes=0; }
    bad=0; for(i=0;i<30;i++) if(ni_comp_modes&(1u<<i)) bad++;
    DRAD("cayman: VLIW4 verified %u/30 composite modes",bad);
    return ni_comp_modes;
}

uint32 radeon_cayman_composite_modes(struct RadeonState *rs)
{
    return rs && rs->chip==CHIP_CAYMAN && !rs->shared && g_si.rs==rs && R.ready?ni_comp_modes:0;
}
BOOL radeon_cayman_composite_argb(struct RadeonState *rs, uint32 op, BOOL keep,
                                 uint64 src, uint64 dst, uint64 out, uint64 temp,
                                 uint32 temp_bytes, uint32 sp, uint32 dp, uint32 w, uint32 h)
{
    if(op>14 || !(radeon_cayman_composite_modes(rs)&(1u<<(2*op+(keep?1u:0u))))) return FALSE;
    return ni_composite_render(rs,op,keep,src,dst,out,temp,temp_bytes,sp,dp,w,h);
}

#else
int radeon_cayman_composite_mask_direct(struct RadeonState *rs,const struct RadeonNIComposite *p) { return 0; }
void radeon_cayman_mask_stats(struct RadeonState *rs,uint32 *staged,uint32 *direct,uint32 *modes) { *staged=*direct=*modes=0; }
BOOL radeon_cayman_raster_fast(struct RadeonState *rs) { return FALSE; }
BOOL radeon_cayman_raster_sync(struct RadeonState *rs) { return FALSE; }
void radeon_cayman_raster_batch(struct RadeonState *rs,uint32 n) { }
void radeon_cayman_raster_stats(struct RadeonState *rs,uint32 *d,uint32 *b,uint32 *c) { *d=*b=*c=0; }
uint32 radeon_cayman_raster_pending(struct RadeonState *rs) { return 0; }
BOOL radeon_cayman_raster_direct(struct RadeonState *rs,uint64 src,uint32 sp,uint64 dst,uint32 dp,uint32 w,uint32 h,uint8 rop,volatile uint8 *cpu,uint64 gpu,uint32 value,uint64 limit) { return FALSE; }
uint32 radeon_cayman_raster_test(struct RadeonState *rs,volatile uint32 *test,uint64 gpu) { return 0; }
void radeon_cayman_raster_fast_test(struct RadeonState *rs,volatile uint32 *test,uint64 gpu) { }
uint32 radeon_cayman_raster_modes(struct RadeonState *rs) { return 0; }
BOOL radeon_cayman_raster_draw(struct RadeonState *rs,uint64 src,uint64 dst,uint32 w,uint32 h,uint8 rop,BOOL constant) { return FALSE; }
uint32 radeon_cayman_extended_modes(struct RadeonState *rs) { return 0; }
uint32 radeon_cayman_native_mask_modes(struct RadeonState *rs) { return 0; }
BOOL radeon_cayman_dest_alpha_ok(struct RadeonState *rs,uint32 op,uint32 mode) { return FALSE; }
BOOL radeon_cayman_composite_extended(struct RadeonState *rs,const struct RadeonNIComposite *p) { return FALSE; }
int radeon_cayman_composite_visible(struct RadeonState *rs,uint64 src,uint32 sp,uint32 sw,uint32 sh,uint64 dst,uint32 dp,uint32 w,uint32 h,float sx,float sy,float stepx,float stepy,BOOL override) { return 0; }
int radeon_cayman_composite_visible_extended(struct RadeonState *rs,const struct RadeonNIComposite *p) { return 0; }
uint64 radeon_cayman_vertex_modes(struct RadeonState *rs) { return 0; }
BOOL radeon_cayman_vertex_mode_ok(struct RadeonState *rs,const struct RadeonNIVertexDraw *p) { return FALSE; }
BOOL radeon_cayman_vertex_prepare(struct RadeonState *rs,struct RadeonNIVertexDraw *p) { return FALSE; }
int radeon_cayman_vertex_draw(struct RadeonState *rs,const struct RadeonNIVertexDraw *p,const float *v,uint32 n) { return 0; }
void radeon_cayman_visible_stats(struct RadeonState *rs,uint32 *draws,uint32 *loads) { *draws=*loads=0; }
BOOL radeon_cayman_cp_idle(struct RadeonState *rs) { return FALSE; }
BOOL radeon_cayman_cp_copy(struct RadeonState *rs,uint64 src,uint64 dst,uint32 bytes) { return FALSE; }
BOOL radeon_cayman_cp_copy_rows(struct RadeonState *rs,uint64 src,uint32 sp,uint64 dst,uint32 dp,uint32 row,uint32 h) { return FALSE; }
BOOL radeon_cayman_client_ib(struct RadeonState *rs,uint64 addr,uint32 ndw,uint32 *seq) { return FALSE; }
BOOL radeon_cayman_seq_done(struct RadeonState *rs,uint32 seq) { return FALSE; }
BOOL radeon_cayman_render_ok(struct RadeonState *rs) { return FALSE; }
BOOL radeon_cayman_cp_init(struct RadeonState *rs, volatile uint32 *cpu,
                          uint64 gpu, uint32 bytes, uint64 wb)
{ return FALSE; }

BOOL radeon_cayman_optional95_failed(void) { return FALSE; }
uint32 radeon_cayman_pixel_raster_modes(struct RadeonState *rs) { return 0; }
int radeon_cayman_pixel_raster(struct RadeonState *rs,uint64 src,uint32 sp,uint64 dst,uint32 dp,uint32 w,uint32 h,unsigned bpp,uint8 rop,volatile uint8 *cpu,uint64 cg,uint32 value,uint64 limit) { return 0; }
BOOL radeon_cayman_pixel_composite_ok(struct RadeonState *rs,unsigned sf,unsigned df,unsigned op,BOOL override,unsigned mf) { return FALSE; }
int radeon_cayman_pixel_composite(struct RadeonState *rs,uint64 src,uint32 sp,unsigned sf,uint64 dst,uint32 dp,unsigned df,uint32 w,uint32 h,unsigned op,uint64 limit,BOOL override,uint64 mg,uint32 mp,unsigned mf) { return 0; }
void radeon_cayman_pixel_stats(struct RadeonState *rs,uint32 *raster,uint32 *comp,uint32 *modes) { *raster=*comp=*modes=0; }
uint32 radeon_cayman_composite_test(struct RadeonState *rs, volatile uint32 *shader,
                                   uint64 shader_gpu, volatile uint32 *test, uint64 test_gpu)
{ return 0; }

uint32 radeon_cayman_composite_modes(struct RadeonState *rs)
{ return 0; }

BOOL radeon_cayman_composite_argb(struct RadeonState *rs, uint32 op, BOOL keep,
                                 uint64 src, uint64 dst, uint64 out, uint64 temp,
                                 uint32 temp_bytes, uint32 sp, uint32 dp, uint32 w, uint32 h)
{ return FALSE; }

#endif
/* Forget old software fence and ring pointers without touching the GPU. */
void radeon_si_gfx_forget(void)
{
    __builtin_memset(&R, 0, sizeof(R));
    __builtin_memset(&g_si, 0, sizeof(g_si));
#if RAD_BUILD_NI || RAD_BUILD_SI
    __builtin_memset(fw_cache, 0, sizeof(fw_cache));
#endif
#if RAD_BUILD_SI
    __builtin_memset(g_fw, 0, sizeof(g_fw));
    g_pre_cp = NULL;
    g_pre_cp_ctx = NULL;
    g_rptr_wb_gpu = 0;
#endif
#if RAD_BUILD_NI
    ni_shader_cpu = NULL;
    ni_shader_gpu = 0;
    ni_batch_count = 0;
    ni_batch_limit = 1;
    ni_raw_ok = ni_state_valid = ni_cache_state = FALSE;
    ni_optional95_blacklisted = ni_pixel_blacklisted = FALSE;
#endif
}

void radeon_si_gfx_stop(struct RadeonState *rs)
{
    struct radeon_device *rdev = &g_si;
    if (!R.ready || rdev->rs != rs)
        return;
    if (rs->chip == CHIP_CAYMAN) { rad_wreg32(rs,0x86d8,0x14000000); (void)rad_rreg32(rs,0x86d8); }

#if RAD_BUILD_SI
    else si_cp_enable(rdev, false);
#endif
    R.ready = FALSE;
}

#if RAD_BUILD_SI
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
    R.client_state = false;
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

/* No progress for RADEON_LOCKUP_MS: the engine is taken as hung (wait_seq
 * and ring_room).  2D drawing with the 3D engine goes off; rchip_gfx.c
 * resets the GPU as Linux radeon_gpu_reset does. */
static void lockup(struct radeon_device *rdev, const char *what, u32 f, u32 seq)
{
    DRAD("gfx: %s did not finish (no progress for %lu ms; fence 0x%08lx, want %lu, rptr %lu, "
         "wptr %lu, GRBM_STATUS 0x%08lx) -- 2D drawing with the 3D engine off",
         what, (unsigned long)RADEON_LOCKUP_MS, (unsigned long)f, (unsigned long)seq,
         (unsigned long)RREG32(CP_RB0_RPTR), (unsigned long)(R.wptr & (R.dw - 1)),
         (unsigned long)RREG32(GRBM_STATUS));
    R.draw = false;
    R.hung = true;
}

static bool wait_seq(struct radeon_device *rdev, u32 seq, const char *what)
{
    unsigned long t0 = radeon_jiffies();
    unsigned long t_prog = t0, t_look = t0;     /* last progress, last look at the ring */
    u32 last_f = 0, last_rptr = RREG32(CP_RB0_RPTR);
    bool have_f = false;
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
            if ((int32)(f - R.done_seq) > 0) {
                /* A RAM fence also completes CPU-visible VRAM writes. */
                if (R.fence_ram) { WREG32(HDP_DEBUG0_REG,1); (void)RREG32(HDP_DEBUG0_REG); }
                R.done_seq = f;
            }
            R.st.t_wait += radeon_ticks() - tt;
            return true;
        }
        if (R.fence_ram && radeon_jiffies() - t0 > 20 && fence_lost(rdev, f, &seq)) {
            t0 = radeon_jiffies();
            continue;
        }
        /* Linux radeon_ring_test_lockup: hung only without progress.  The
         * read pointer is read at most once per millisecond. */
        unsigned long now = radeon_jiffies();
        if (now != t_look) {
            u32 rptr = RREG32(CP_RB0_RPTR);
            t_look = now;
            if (!have_f || f != last_f || rptr != last_rptr) {
                have_f = true;
                last_f = f;
                last_rptr = rptr;
                t_prog = now;
            } else if (now - t_prog > RADEON_LOCKUP_MS) {
                lockup(rdev, what, f, seq);
                return false;
            }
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
static bool ring_room_n(struct radeon_device *rdev, u32 need)
{
    unsigned long tj = 0;
    u32 last_rptr = 0;
    for (;;) {
        u32 used = ((R.wptr & (R.dw - 1)) - R.rptr_seen) & (R.dw - 1);
        if (used + need < R.dw) {
            R.st.rptr_cached++;
            return true;
        }
        R.rptr_seen = RREG32(CP_RB0_RPTR);
        R.st.rptr_reads++;
        used = ((R.wptr & (R.dw - 1)) - R.rptr_seen) & (R.dw - 1);
        if (used + need < R.dw)
            return true;
        if (R.pending || R.unfenced) {          /* the engine must have it all */
            flush_now(rdev);
            R.st.forced++;
        }
        /* hung only when the engine fetches nothing for RADEON_LOCKUP_MS
         * (Linux radeon_ring_test_lockup), not after a fixed time */
        if (!tj || R.rptr_seen != last_rptr) {
            tj = radeon_jiffies();
            last_rptr = R.rptr_seen;
        } else if (radeon_jiffies() - tj > RADEON_LOCKUP_MS) {
            u32 f;
            if (R.fence_ram) {
                if (R.fence_inval) R.fence_inval(R.fence_cpu);
            } else {
                WREG32(HDP_DEBUG0_REG, 1);
                (void)RREG32(HDP_DEBUG0_REG);
            }
            f = bswap32(*R.fence_cpu);
            lockup(rdev, "ring", f, R.seq);
            return false;
        }
    }
}

/* Every native operation keeps 512 dwords free behind it (unchanged). */
static bool ring_room(struct radeon_device *rdev)
{
    return ring_room_n(rdev, 512);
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
/* Upper bound of restore_client_state(): emit_2d_state() plus the six
 * reset packets; checked at run time (R.st.restore_max_dw). */
#define RESTORE_RESERVE_DW 256u
static void restore_client_state(struct radeon_device *rdev)
{
    u32 w0 = R.wptr;
    emit_2d_state(rdev);
    set_ctx(0xA2E5, 2); ring_write(0); ring_write(0);
    set_ctx(0xA2AE, 1); ring_write(0);
    set_ctx(0xA2A1, 1); ring_write(0);
    set_ctx(0xA2DC, 1); ring_write(0);
    set_ctx(0xA201, 1); ring_write(0);
    set_ctx(0xA208, 1); ring_write(0);
    R.cb_ok = false;
    R.ps_code = 0;
    R.client_state = false;
    u32 n = R.wptr - w0;
    R.st.restores++;
    if (n > R.st.restore_max_dw) R.st.restore_max_dw = n;
    if (n > RESTORE_RESERVE_DW && !R.st.restore_overrun++)
        DRAD("gfx: 2D state restore used %lu dwords, more than the %u reserved",
             (unsigned long)n, RESTORE_RESERVE_DW);
}
static bool begin_op_common(struct radeon_device *rdev, uint64 rlo, uint64 rhi, uint64 wlo, uint64 whi,
                            bool cs, bool client)
{
    uint64 t0 = radeon_ticks();
    if (!R.draw)
        return false;
    /* A deferred restore comes in front of this operation: keep room for
     * both, so the operation still has its usual 512-dword reserve. */
    if (!ring_room_n(rdev, 512u + ((!client && R.client_state) ? RESTORE_RESERVE_DW : 0u)))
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
    /* Linux model: whoever draws next sets its complete state.  The
     * restore comes after the full cross-owner barrier above, before the
     * first native draw; ring room for it was reserved above. */
    if (!client && R.client_state)
        restore_client_state(rdev);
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

static bool begin_op_x(struct radeon_device *rdev, uint64 rlo, uint64 rhi, uint64 wlo, uint64 whi,
                       bool cs)
{
    return begin_op_common(rdev, rlo, rhi, wlo, whi, cs, false);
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
 * order, as for RadeonHD.chip); after it: invalidate the cached 2D state,
 * keep the full barrier and fence, and restore the context on the next
 * actual native 2D operation. Consecutive client IBs do not restore 2D. */
/* 0.53: 0x32, as Linux radeon (sid.h) and RadeonHD.chip on SI; 0.52 had
 * 0x3F (the CIK opcode): the SI microcode skipped the packet, the fence
 * behind it passed, the client's commands never ran (probe stage 0:
 * "NOTHING WRITTEN") */
#define PACKET3_INDIRECT_BUFFER_SI 0x32

BOOL radeon_si_gfx_client_ib_mode(struct RadeonState *rs, uint64 ib_gpu, uint32 ndw, uint32 *seq, BOOL defer_2d)
{
    struct radeon_device *rdev = &g_si;
    if (!R.draw || rdev->rs != rs || !ndw || ndw > 0xFFFFF || (ib_gpu & 3))
        return FALSE;
    R.need_barrier = true;
    if (!begin_op_common(rdev, 0, ~0ULL, 0, ~0ULL, false, defer_2d))
        return FALSE;
    ring_write(PACKET3(PACKET3_INDIRECT_BUFFER_SI, 2));
    ring_write(((u32)ib_gpu & 0xFFFFFFFC) | 2);
    ring_write((u32)(ib_gpu >> 32) & 0xFFFF);
    ring_write(ndw);
    R.cs_since_fence = true;            /* the fence: CS flush + TC write-back too */
    R.cs_since_barrier = true;
    R.cb_ok = false;
    R.ps_code = 0;
    /* Consecutive client IBs set their own graphics state. Defer the
     * native restore until an actual 2D draw instead of resetting after
     * every external command buffer. Keep all original reset registers. */
    R.client_state = true;
    if (!defer_2d)
        restore_client_state(rdev);
    else {
        /* The original restore programmed the coherency register before
         * the fence. Preserve it even when the graphics state is deferred. */
        ring_write(PACKET3(PACKET3_SET_CONFIG_REG, 1));
        ring_write((CP_COHER_CNTL2 - PACKET3_SET_CONFIG_REG_START) >> 2);
        ring_write(0);
    }
    R.need_barrier = true;
    R.st.client_ibs++;
    R.unfenced++;
    R.pending++;
    flush_now(rdev);
    *seq = R.seq;
    return TRUE;
}

BOOL radeon_si_gfx_client_ib(struct RadeonState *rs, uint64 ib_gpu, uint32 ndw, uint32 *seq)
{
    return radeon_si_gfx_client_ib_mode(rs,ib_gpu,ndw,seq,FALSE);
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
    if ((int32)(f - R.done_seq) > 0) {
        if (R.fence_ram) { WREG32(HDP_DEBUG0_REG,1); (void)RREG32(HDP_DEBUG0_REG); }
        R.done_seq = f;
    }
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
    R.client_state = false;
    R.draw = true;
    if (!draw_selftest(rdev, test_cpu, test_gpu)) {
        R.draw = false;
        return FALSE;
    }
    DRAD("gfx: 2D drawing with the 3D engine: fill (8/16/32 bpp), copy, ROP3 and template test passed");
    return TRUE;
}

#else
BOOL radeon_si_gfx_hung(struct RadeonState *rs)
{ return FALSE; }

uint32 radeon_si_gfx_reset_check(struct RadeonState *rs)
{ return 0; }

uint32 radeon_si_gfx_soft_reset(struct RadeonState *rs, uint32 reset_mask)
{ return 0; }

BOOL radeon_si_gfx_restart(struct RadeonState *rs)
{ return FALSE; }

BOOL radeon_si_gfx_2d_restart(struct RadeonState *rs)
{ return FALSE; }

BOOL radeon_si_gfx_client_ib(struct RadeonState *rs, uint64 ib_gpu, uint32 ndw, uint32 *seq)
{ return FALSE; }

BOOL radeon_si_gfx_client_ib_mode(struct RadeonState *rs, uint64 ib_gpu, uint32 ndw, uint32 *seq, BOOL defer_2d)
{ return FALSE; }

BOOL radeon_si_gfx_seq_done(struct RadeonState *rs, uint32 seq)
{ return FALSE; }

BOOL radeon_si_gfx_seq_wait(struct RadeonState *rs, uint32 seq)
{ return FALSE; }

BOOL radeon_si_gfx_sync(struct RadeonState *rs)
{ return FALSE; }

void radeon_si_gfx_set_async(struct RadeonState *rs, BOOL on)
{  }

void radeon_si_gfx_set_batch(struct RadeonState *rs, uint32 n)
{  }

BOOL radeon_si_gfx_flush(struct RadeonState *rs, BOOL trailing)
{ return FALSE; }

uint32 radeon_si_gfx_pending(struct RadeonState *rs)
{ return 0; }

void radeon_si_gfx_touch(struct RadeonState *rs)
{  }

void radeon_si_gfx_get_stats(struct RadeonState *rs, struct radeon_gfx_stats *out, BOOL reset)
{ for (unsigned i=0; i<sizeof(*out); i++) ((uint8 *)out)[i]=0; }

BOOL radeon_si_gfx_fill(struct RadeonState *rs, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                        uint32 x, uint32 y, uint32 w, uint32 h, uint32 value, uint8 rop3)
{ return FALSE; }

BOOL radeon_si_gfx_copy(struct RadeonState *rs, uint64 src_gpu, uint32 src_pitch,
                        uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                        uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h,
                        uint8 rop3)
{ return FALSE; }

BOOL radeon_si_gfx_cpcopy(struct RadeonState *rs, uint64 src_gpu, uint32 src_pitch,
                          uint64 dst_gpu, uint32 dst_pitch, uint32 bpp,
                          uint32 sx, uint32 sy, uint32 dx, uint32 dy, uint32 w, uint32 h)
{ return FALSE; }

BOOL radeon_si_gfx_mono(struct RadeonState *rs, uint64 dst_gpu, uint32 pitch, uint32 bpp,
                        uint32 x, uint32 y, uint32 w, uint32 h,
                        uint64 bits_gpu, uint32 stride, int32 xoff, int32 yoff,
                        uint32 xmask, uint32 ymask, BOOL invert, BOOL jam2,
                        uint32 fg, uint32 bg, uint8 rop3)
{ return FALSE; }

BOOL radeon_si_gfx_composite_keep_alpha(struct RadeonState *rs, BOOL keep)
{ return FALSE; }

BOOL radeon_si_gfx_composite_ok(struct RadeonState *rs)
{ return FALSE; }

BOOL radeon_si_gfx_composite_mask_ok(struct RadeonState *rs)
{ return FALSE; }

BOOL radeon_si_gfx_compt_ok(struct RadeonState *rs)
{ return FALSE; }

BOOL radeon_si_gfx_composite(struct RadeonState *rs, uint32 op,
                             uint64 src_gpu, uint32 src_pitch, const uint8 *src_sel,
                             uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                             uint32 dx, uint32 dy, uint32 w, uint32 h,
                             float stepx, float stepy, float offx, float offy,
                             uint32 sx0, uint32 sx1, uint32 sy0, uint32 sy1,
                             float ka, float kb, BOOL bilinear, BOOL dst_alpha)
{ return FALSE; }

BOOL radeon_si_gfx_composite_m(struct RadeonState *rs, uint32 op, const uint32 *blk,
                               volatile uint32 *blk_cpu, uint64 blk_gpu,
                               uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                               uint32 dx, uint32 dy, uint32 w, uint32 h)
{ return FALSE; }

void radeon_si_gfx_compt_words(uint32 *wd, const struct radeon_compt *c)
{  }

BOOL radeon_si_gfx_compt_tri(struct radeon_compt *c, const float *v)
{ return FALSE; }

void radeon_si_gfx_compt_written(struct RadeonState *rs, volatile uint32 *last_word)
{  }

BOOL radeon_si_gfx_composite_t(struct RadeonState *rs, uint64 blk_gpu, BOOL kill,
                               uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                               uint32 dx, uint32 dy, uint32 w, uint32 h,
                               uint64 src_lo, uint64 src_hi)
{ return FALSE; }

void radeon_si_gfx_composite_words(uint32 *wd, uint32 op,
                                   uint64 src_gpu, uint32 src_pitch, const uint8 *src_sel,
                                   BOOL src_none,
                                   uint64 dst_gpu, uint32 dst_pitch, uint32 dst_swap,
                                   float stepx, float stepy, float offx, float offy,
                                   uint32 sx0, uint32 sx1, uint32 sy0, uint32 sy1,
                                   float ka, float kb, BOOL dst_alpha)
{  }

u32 radeon_si_gfx_series(struct RadeonState *rs, volatile uint32 *cpu, uint64 gpu)
{ return 7; }

void radeon_si_gfx_choose_paths(struct RadeonState *rs, uint64 area_gpu)
{  }

BOOL radeon_si_gfx_move_fence(struct RadeonState *rs, volatile uint32 *cpu, uint64 gpu,
                              BOOL in_ram, void (*inval)(volatile void *p))
{ return FALSE; }

void radeon_si_gfx_measure(struct RadeonState *rs, uint64 area_gpu)
{  }

BOOL radeon_si_gfx_2d_init(struct RadeonState *rs, volatile uint8 *sh_cpu, uint64 sh_gpu,
                           volatile uint32 *fence_cpu, uint64 fence_gpu,
                           volatile uint32 *test_cpu, uint64 test_gpu)
{ return FALSE; }

#endif
