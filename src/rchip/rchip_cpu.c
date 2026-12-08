/* SPDX-License-Identifier: MIT */
/*
 * rchip_cpu.c -- CPU drawing into board memory.
 *
 * Only a fallback: the accelerated BoardInfo functions (rchip_accel.c)
 * hand cases the DMA engine cannot do to graphics.library's own routine
 * for that slot; these functions are used only where graphics.library
 * left the slot empty.
 *
 * Raster operations: the 4-bit two-input op of BltBitMap (bit 3: S and D,
 * bit 2: S and not D, bit 1: not S and D, bit 0: neither), e.g. 0xC copy,
 * 0x0 clear, 0xF set, 0x5 invert D, 0x6 S xor D.  mask: plane write mask,
 * only for 8-bit CLUT (0xFF = all planes).
 */

#include "rchip/rchip.h"

static inline uint32 rop32(UBYTE rop, uint32 s, uint32 d)
{
    uint32 r = 0;
    if (rop & 8) r |=  s &  d;
    if (rop & 4) r |=  s & ~d;
    if (rop & 2) r |= ~s &  d;
    if (rop & 1) r |= ~s & ~d;
    return r;
}

/* the result depends on D unless bit 3 = bit 2 and bit 1 = bit 0 */
static inline BOOL rop_reads_dst(UBYTE rop)
{
    return ((rop >> 3) & 1) != ((rop >> 2) & 1) || ((rop >> 1) & 1) != (rop & 1);
}

/* one row of n bytes; backwards when d lies above s in the same row */
static void row_op(UBYTE *d, const UBYTE *s, uint32 n, UBYTE rop, UBYTE mask)
{
    BOOL back = s && d > s && d < s + n;
    uint32 m32 = (uint32)mask * 0x01010101u;
    BOOL rd = mask != 0xFF || rop_reads_dst(rop);

    if ((((uint32)d | (uint32)s | n) & 3) && !(((uint32)d | (uint32)s | n) & 1)) {
        uint16 *d16=(uint16 *)d;
        const uint16 *s16=(const uint16 *)s;
        uint32 m16=(uint32)mask*0x0101u;
        for(uint32 k=0;k<n/2;k++) {
            uint32 i=back?n/2-1-k:k,sv=s16?s16[i]:0,dv=rd?d16[i]:0;
            d16[i]=(uint16)((rop32(rop,sv,dv)&m16)|(dv&~m16));
        }
        return;
    }
    if (((uint32)d | (uint32)s | n) & 3) {
        for (uint32 k = 0; k < n; k++) {
            uint32 i = back ? n - 1 - k : k;
            uint32 sv = s ? s[i] : 0, dv = rd ? d[i] : 0;
            uint32 r = rop32(rop, sv, dv);
            d[i] = (UBYTE)((r & mask) | (dv & ~(uint32)mask));
        }
        return;
    }
    uint32 *d32 = (uint32 *)d;
    const uint32 *s32 = (const uint32 *)s;
    uint32 nw = n >> 2;
    for (uint32 k = 0; k < nw; k++) {
        uint32 i = back ? nw - 1 - k : k;
        uint32 sv = s32 ? s32[i] : 0, dv = rd ? d32[i] : 0;
        uint32 r = rop32(rop, sv, dv);
        d32[i] = (r & m32) | (dv & ~m32);
    }
}

void rchip_cpu_fill(struct RenderInfoChip *ri, WORD x, WORD y, UWORD w, UWORD h,
                    ULONG color, UBYTE mask, RGBFTYPE format)
{
    if (!ri || !ri->Memory || !w || !h)
        return;
    if (g_rchip) g_rchip->cpu_calls++;
    UWORD bpp = rchip_format_bpp(format);
    uint32 pitch = ri->BytesPerRow;
    UBYTE *base = (UBYTE *)ri->Memory + (uint32)y * pitch + (uint32)x * bpp;
    if (bpp != 1)
        mask = 0xFF;

    for (uint32 r = 0; r < h; r++) {
        UBYTE *d = base + r * pitch;
        if (bpp == 1) {
            UBYTE c = (UBYTE)color;
            for (uint32 i = 0; i < w; i++)
                d[i] = (UBYTE)((c & mask) | (d[i] & ~mask));
        } else if (bpp == 2) {
            UWORD *p = (UWORD *)d;
            for (uint32 i = 0; i < w; i++) p[i] = (UWORD)color;
        } else if (bpp == 3) {
            for (uint32 i = 0; i < w; i++) {
                d[3 * i]     = (UBYTE)(color >> 16);
                d[3 * i + 1] = (UBYTE)(color >> 8);
                d[3 * i + 2] = (UBYTE)color;
            }
        } else {
            uint32 *p = (uint32 *)d;
            for (uint32 i = 0; i < w; i++) p[i] = (uint32)color;
        }
    }
}

void rchip_cpu_blit(struct RenderInfoChip *src, struct RenderInfoChip *dst,
                    WORD x, WORD y, WORD dx, WORD dy, UWORD w, UWORD h,
                    UBYTE rop, UBYTE mask, RGBFTYPE format)
{
    if (g_rchip) g_rchip->cpu_calls++;
    if (!dst || !dst->Memory || !w || !h)
        return;
    UWORD bpp = rchip_format_bpp(format);
    uint32 dp = dst->BytesPerRow, rb = (uint32)w * bpp;
    UBYTE *db = (UBYTE *)dst->Memory + (uint32)dy * dp + (uint32)dx * bpp;
    const UBYTE *sb = NULL;
    uint32 sp = 0;
    BOOL up = FALSE;
    if (bpp != 1)
        mask = 0xFF;

    /* the result depends on S unless bit 3 = bit 1 and bit 2 = bit 0
     * (clear, set, invert D, keep D need no source) */
    BOOL need_s = ((rop >> 2) & 3) != (rop & 3);
    if (need_s) {
        if (!src || !src->Memory)
            return;
        sp = src->BytesPerRow;
        sb = (const UBYTE *)src->Memory + (uint32)y * sp + (uint32)x * bpp;
        /* same bitmap, destination below the source: bottom-up */
        up = src->Memory == dst->Memory && dy > y;
        if(sp==dp && (uint64)(uint32)sb < (uint64)(uint32)db+(uint64)(h-1)*dp+rb &&
           (uint64)(uint32)db < (uint64)(uint32)sb+(uint64)(h-1)*sp+rb)
            up=(uint32)db>(uint32)sb;
    }
    for (uint32 k = 0; k < h; k++) {
        uint32 r = up ? h - 1 - k : k;
        row_op(db + r * dp, sb ? sb + r * sp : NULL, rb, rop, mask);
    }
}
