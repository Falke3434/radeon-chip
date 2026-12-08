/* SPDX-License-Identifier: MIT */
#ifndef RADEON_CAYMAN_RASTER_H
#define RADEON_CAYMAN_RASTER_H
/* A minterm uses the same S,D truth table as P96 and the NI CB ROP3. */
#define NI_RASTER_CONSTANT (1u<<16)
#define NI_RASTER_MONO     (1u<<17)
#define NI_RASTER_STAGED   (1u<<18)
#define NI_RASTER_ALL      0x7ffffu
static inline uint8 radeon_ni_rop_byte(unsigned op, uint8 s, uint8 d)
{
    return (uint8)(((op&1)?(~s&~d):0) | ((op&2)?(~s&d):0) |
                   ((op&4)?(s&~d):0) | ((op&8)?(s&d):0));
}
/* Prepare raw source bytes in the framebuffer's byte order. No read or
 * modification of destination pixels on the CPU. JAM1 uses (D & M) | P;
 * COMPLEMENT uses D xor P; JAM2 replaces D with P. */
static inline void radeon_ni_mono_pixel(volatile uint8 *p, volatile uint8 *m,
                                       unsigned bpp, BOOL set, BOOL jam2,
                                       BOOL complement, uint32 fg, uint32 bg)
{
    uint32 pen=set?fg:jam2?bg:0;
    for(unsigned k=0;k<bpp;k++) {
        p[k]=(uint8)(pen>>(8*(bpp-1-k)));
        if(m) m[k]=(!set && !jam2 && !complement)?255:0;
    }
}
/* Direct linear CB/texture view of a rectangle in raw 32-bit storage
 * units. Rebase to 256-byte alignment without changing row stride.
 * Do not describe a rectangle crossing the rebased row or allocation. */
struct RadeonNIRasterView { uint64 base; uint32 pitch, height, x; };
static inline BOOL radeon_ni_raster_view(uint64 addr,uint32 pitch,uint32 width,uint32 h,
                                        uint64 lo,uint64 hi,struct RadeonNIRasterView *v)
{
    uint64 base=addr&~255ULL, bytes;
    uint32 x=(uint32)(addr-base)/4, ph;
    if(!v || (addr&3u) || !pitch || (pitch&31u) || pitch>8192 || !width ||
       width>pitch/4 || x>pitch/4-width || !h || h>2048 || base<lo || base>=hi) return FALSE;
    ph=(h+7u)&~7u; bytes=(uint64)pitch*ph;
    if(bytes>hi-base) return FALSE;
    v->base=base; v->pitch=pitch/4; v->height=ph; v->x=x;
    return TRUE;
}
/* NI formats, not the SI CB format enumeration. Raw16 is two bytes
 * (COLOR_8_8), not normalized 16-bit scalar: every byte must roundtrip. */
enum RadeonNIPixelFormat {
    NI_PIX_ARGB=0, NI_PIX_RAW8, NI_PIX_RAW16, NI_PIX_565BE, NI_PIX_565LE,
    NI_PIX_555BE, NI_PIX_555LE, NI_PIX_BGR565LE, NI_PIX_BGR555LE, NI_PIX_COUNT
};
static inline unsigned radeon_ni_pixel_bytes(unsigned f)
{ return f==NI_PIX_ARGB?4:f==NI_PIX_RAW8?1:f<NI_PIX_COUNT?2:0; }
static inline BOOL radeon_ni_pixel_view(uint64 addr,uint32 pitch,uint32 width,uint32 h,
                                        uint32 bpp,uint64 lo,uint64 hi,struct RadeonNIRasterView *v)
{
    uint64 base=addr&~255ULL, bytes;
    if(!v || (bpp!=1 && bpp!=2 && bpp!=4) || (addr&(bpp-1)) || !pitch ||
       (pitch&255u) || pitch/bpp>2048 || !width || !h || h>2048 || base<lo || base>=hi) return FALSE;
    uint32 x=(uint32)(addr-base)/bpp, px=pitch/bpp, ph=(h+7u)&~7u;
    if(x>=px || width>px-x) return FALSE;
    bytes=(uint64)pitch*ph;
    if(bytes>hi-base) return FALSE;
    v->base=base; v->pitch=px; v->height=ph; v->x=x;
    return TRUE;
}
/* Format descriptors from evergreend.h and Mesa r600g: packed B5G6R5
 * uses ZYX and CB STD_REV; B5G5R5X1 uses CB ALT. BE swaps within a word.
 * All candidate color pairs must independently pass the GPU oracle. */
static inline unsigned radeon_ni_pixel_hwformat(unsigned f)
{ return f==NI_PIX_RAW8?1:f==NI_PIX_RAW16?7:(f==NI_PIX_565BE||f==NI_PIX_565LE||f==NI_PIX_BGR565LE)?8:f>=NI_PIX_555BE?10:0x1a; }
static inline unsigned radeon_ni_pixel_endian(unsigned f)
{ return f==NI_PIX_565BE || f==NI_PIX_555BE; }
static inline unsigned radeon_ni_pixel_texsel(unsigned f)
{
    if(f==NI_PIX_RAW8) return (4u<<19)|(4u<<22)|(5u<<25);
    if(f==NI_PIX_RAW16) return (1u<<19)|(4u<<22)|(5u<<25);
    unsigned bgr=f==NI_PIX_BGR565LE||f==NI_PIX_BGR555LE;
    return (radeon_ni_pixel_endian(f)<<12)|((bgr?0u:2u)<<16)|(1u<<19)|((bgr?2u:0u)<<22)|(5u<<25);
}
static inline unsigned radeon_ni_pixel_cbinfo(unsigned f)
{
    unsigned hw=radeon_ni_pixel_hwformat(f), swap=0;
    if(f==NI_PIX_565BE||f==NI_PIX_565LE) swap=2;
    if(f==NI_PIX_555BE||f==NI_PIX_555LE) swap=1;
    if(f==NI_PIX_BGR555LE) swap=3;
    return radeon_ni_pixel_endian(f)|(hw<<2)|(swap<<15)|(1u<<19)|(1u<<24);
}
static inline unsigned radeon_ni_pixel_mask(unsigned f)
{ return f==NI_PIX_RAW8?1:f==NI_PIX_RAW16?3:7; }
#define NI_RASTER_BATCH 8u
#define NI_RASTER_CONST_BYTES (NI_RASTER_BATCH*4096u)
/* Write a complete framebuffer dword with the explicit BE storage bytes.
 * The PPC aperture already uses native aligned 32-bit stores in SI. */
static inline void radeon_ni_store_be(volatile uint32 *p,uint32 v)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    *p=__builtin_bswap32(v);
#else
    *p=v;
#endif
}
#endif
