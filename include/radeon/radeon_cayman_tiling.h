/* SPDX-License-Identifier: MIT */
#ifndef RADEON_CAYMAN_TILING_H
#define RADEON_CAYMAN_TILING_H
#include "radeon/radeon_hw.h"
/* ni.c cayman_gpu_init: packed legacy tiling information for Cayman.
 * GB_ADDR_CONFIG encodes the address geometry, MC_ARB_RAMCFG the banks.
 * This is not a SI GB_TILE_MODE table and does not enable tiled scanout. */
struct RadeonCaymanTiling {
    uint32 tile_config, pipes, banks, interleave_bytes, row_kb;
    uint32 shader_engines, num_gpus, multi_gpu_tile, shader_engine_tile;
};
static inline BOOL radeon_cayman_decode_tiling(uint32 gb, uint32 ram,
                                               struct RadeonCaymanTiling *t)
{
    uint32 pipes = gb & 7u, banks = ram & 3u;
    uint32 group = (gb >> 4) & 7u, row = (gb >> 28) & 3u;
    if (!t || gb == 0xffffffffu || ram == 0xffffffffu || pipes > 3 ||
        banks > 2 || group > 1 || row > 2 || ((gb >> 12) & 3u) > 1)
        return FALSE;
    t->tile_config = pipes | (banks << 4) | (group << 8) | (row << 12);
    t->pipes = 1u << pipes;
    t->banks = 4u << banks;
    t->interleave_bytes = (group + 1) * 256;
    t->row_kb = 1u << row;
    t->shader_engines = ((gb >> 12) & 3u) + 1;
    t->num_gpus = ((gb >> 20) & 7u) + 1;
    t->multi_gpu_tile = 1u << ((gb >> 24) & 3u);
    t->shader_engine_tile = 32;
    return TRUE;
}
/* MC_ARB_RAMCFG.BURSTLENGTH [9] and NOOFCOLS [7:6]: the original
 * NI configuration code derives 256/512-byte bursts and 1/2/4-KB rows.
 * Retain the ASIC's pipe/SE/multi-GPU fields, replace only these two
 * fields. Do not invent a geometry for an unreadable MC register. */
static inline BOOL radeon_cayman_mc_geometry(uint32 golden, uint32 ram, uint32 *gb)
{
    struct RadeonCaymanTiling t;
    uint32 cols, group, row, v;
    if (!gb || !ram || ram == 0xffffffffu || !radeon_cayman_decode_tiling(golden, ram, &t))
        return FALSE;
    cols = (ram >> 6) & 3u;
    row = cols > 2 ? 2 : cols;
    group = (ram >> 9) & 1u;
    v = (golden & ~0x30000070u) | (row << 28) | (group << 4);
    if (!radeon_cayman_decode_tiling(v, ram, &t)) return FALSE;
    *gb = v;
    return TRUE;
}
/* evergreen_cs.c: LINEAR_ALIGNED pitch >= max(64, group/4),
 * 1D thin pitch >= max(8, group/32); CB bases have 256-byte units.
 * This driver's packed surfaces always have eight-line height alignment. */
static inline BOOL radeon_cayman_surface_valid(uint32 tile_config, uint32 mode,
                                               uint64 addr, uint32 w, uint32 h)
{
    uint32 group = ((tile_config >> 8) & 15u);
    uint32 align;
    if (group > 1 || mode > 2 || !w || !h || (h & 7) || (w & 7)) return FALSE;
    group = (group + 1) * 256;
    align = mode == 1 ? group / 4 : mode == 2 ? group / 32 : 8;
    if (mode == 1 && align < 64) align = 64;
    return !(addr & ((mode ? group : 256u) - 1)) && !(w & (align - 1));
}
/* Displayable 32-bpp 8x8 microtiles, independent CPU reference used
 * only to verify GPU layout conversion (AMD AddrLib ComputePixelIndex
 * WithinMicroTile; bit order x0 x1 y0 x2 y1 y2). */
static inline uint32 radeon_cayman_pixel_index(uint32 mode, uint32 w,
                                               uint32 x, uint32 y)
{
    if (mode != 2) return y*w+x;
    return ((y/8)*(w/8)+x/8)*64 + (x&3u) + ((y&1u)<<2) +
           ((x&4u)<<1) + ((y&6u)<<3);
}
/* Internal staging uses a common 128-pixel pitch and 8-row height,
 * satisfying both 256 and 512-byte NI group sizes. The caller commits
 * only the requested rectangle, never the padded pixels. */
static inline uint32 radeon_cayman_packed_pitch(uint32 w)
{
    return w && w<=2048 ? ((w+127u)&~127u)*4u : 0;
}
static inline uint32 radeon_cayman_packed_height(uint32 h)
{
    return h && h<=2048 ? (h+7u)&~7u : 0;
}
/* Source crop for a destination tile. Retain a texel of halo on both
 * sides for bilinear filtering. Coordinates remain in the original
 * source rectangle; only the texture base and origin are rebased. */
static inline BOOL radeon_cayman_tile_axis(float origin, float step,
                                           uint32 offset, uint32 count,
                                           uint32 extent, uint32 *base,
                                           uint32 *length, float *local)
{
    double first=(double)origin+(double)offset*step;
    double last=first+(double)count*step;
    uint32 lo, hi;
    if(!base || !length || !local || !count || !extent || extent>16384 ||
       !(step>0 && step<32768 && first>=0 && first<extent && last>=first)) return FALSE;
    lo=(uint32)first;
    if(lo) --lo;
    hi=last>=extent?extent:(uint32)last+2u;
    if(hi>extent) hi=extent;
    if(hi<=lo) return FALSE;
    *base=lo; *length=hi-lo; *local=(float)(first-lo);
    return TRUE;
}
#endif
