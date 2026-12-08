/*
 * radeon_gfx.c -- "radeon_probe --gfx": what does graphics.library do on
 * the board, and who does the work (driver or CPU)?
 *
 * Uses only public graphics.library V54 calls, so it runs under every
 * driver (radeon.chip, RadeonHD.chip, ...) and never touches the card
 * itself.  Run it once per driver and compare the two outputs.
 *
 *   1. Board data (GetBoardDataTags): name, PCI IDs, drivers, memory.
 *   2. Test bitmaps (A8R8G8B8, friend of the Workbench screen) and whether
 *      they really live on the board; the memory the board lost for them.
 *   3. CompositeTags with COMPFLAG_HardwareOnly: the call fails with
 *      COMPERR_SoftwareFallback when graphics.library would have to do it
 *      in software.  That is exactly "has the driver a composite hook
 *      (BoardInfo slot 50) and does it take this operation".
 *   4. Composite speed, hardware path against COMPFLAG_ForceSoftware.
 *   5. Rates of RectFill, BltBitMap RTG->RTG, RAM->RTG and RTG->RAM.
 *   6. Composite accuracy against graphics.library's software (bitmaps on
 *      the board and, since 0.46, a source in main memory; since 0.49 an
 *      8-bit alpha mask, a solid colour through it, Color1Modulate).
 *   7. Pitch series (0.45): RectFillColor and BltBitMap on bitmaps of
 *      several widths (so several pitches), for rectangle widths 1..65 and
 *      start columns 0/1/3, two rows; the bitmap is read back and compared
 *      byte by byte (a margin around the rectangle must stay as it was);
 *      then BltBitMap timed for square sizes 4..64.
 *      The verdict ("GPU-like" / "CPU-like") is only an estimate from the
 *      speed: a CPU writing to the uncached VRAM manages about 16 MPixel/s
 *      (65 MB/s), reading it back about 1 MPixel/s.
 *
 * Time base: radeon_jiffies() (ms), every loop runs at least 150 ms.
 */
#include <proto/exec.h>
#include <exec/exec.h>
#include <interfaces/graphics.h>
#include <interfaces/expansion.h>
#include <exec/exectags.h>
#include <interfaces/intuition.h>
#include <graphics/gfx.h>
#include <graphics/composite.h>
#include <graphics/board.h>
#include <graphics/rastport.h>
#include <intuition/screens.h>
#include <stdio.h>
#include <string.h>
#include "radeon/radeon_hw.h"
#include "rchip/rchip_info.h"
#include "radeon/radeon_ni_pm4.h"

int radeon_gfx_report(void);

static struct Library        *gfxbase, *intbase;
static struct GraphicsIFace  *G;
static struct IntuitionIFace *I;

#define LOOP_MS 150UL

static unsigned long now_ms(void) { return radeon_jiffies(); }

static const char *op_name[COMPOSITE_NumOperators] = {
    "Clear", "Src", "Dest", "Src_Over_Dest", "Dest_Over_Src",
    "Src_In_Dest", "Dest_In_Src", "Src_Out_Dest", "Dest_Out_Src",
    "Src_Atop_Dest", "Dest_Atop_Src", "Src_Xor_Dest", "Plus",
    "Maximum", "Minimum"
};

static const char *err_name(uint32 e)
{
    switch (e) {
    case COMPERR_Success:          return "ok";
    case COMPERR_Incompatible:     return "Incompatible";
    case COMPERR_Value:            return "Value";
    case COMPERR_SoftwareFallback: return "SoftwareFallback";
    case COMPERR_OutOfMemory:      return "OutOfMemory";
    case COMPERR_Generic:          return "Generic";
    case COMPERR_UnknownOperator:  return "UnknownOperator";
    case COMPERR_MissingInput:     return "MissingInput";
    }
    return "?";
}

/* ---- board data ------------------------------------------------------- */

/* GetBoardDataTags: ti_Data may be a pointer to the result or the result
 * is stored in ti_Data itself.  Both are handled: ti_Data starts as the
 * address of our variable; if it changed, the value is in ti_Data. */
static void board_value(uint32 board, Tag tag, uint32 *out)
{
    uint32 var = 0;
    struct TagItem t[2];
    t[0].ti_Tag = tag;
    t[0].ti_Data = (uint32)&var;
    t[1].ti_Tag = TAG_DONE;
    t[1].ti_Data = 0;
    G->GetBoardDataTagList(board, t);
    *out = (t[0].ti_Data != (uint32)&var) ? t[0].ti_Data : var;
    /* On 54.256 the PCI identifiers can be stored in a BE UWORD. */
    if ((tag == GBD_PCIVendorID || tag == GBD_PCIProductID) && (*out & 0xffffu)==0 && (*out >> 16))
        *out >>= 16;
}

static void print_str(const char *label, uint32 v)
{
    if (v && IExec->TypeOfMem((APTR)v))
        printf("  %-18s %s\n", label, (const char *)v);
    else
        printf("  %-18s -\n", label);
}

static uint32 board_free(uint32 board)
{
    uint32 v;
    board_value(board, GBD_FreeMemory, &v);
    return v;
}

static void print_boards(void)
{
    for (uint32 b = 0; b < 4; b++) {
        uint32 name, total, freem, large, intsz, intfree, ven, prod, bdrv, cdrv;
        board_value(b, GBD_BoardName, &name);
        board_value(b, GBD_PCIVendorID, &ven);
        board_value(b, GBD_PCIProductID, &prod);
        if (!(name && IExec->TypeOfMem((APTR)name)) && !ven)
            break;
        board_value(b, GBD_TotalMemory, &total);
        board_value(b, GBD_FreeMemory, &freem);
        board_value(b, GBD_LargestFreeMemory, &large);
        board_value(b, GBD_InternalMemorySize, &intsz);
        board_value(b, GBD_FreeInternalMemorySize, &intfree);
        board_value(b, GBD_BoardDriver, &bdrv);
        board_value(b, GBD_ChipDriver, &cdrv);
        printf("board %lu:\n", (unsigned long)b);
        const struct RChipInfo *in=(const struct RChipInfo *)IExec->FindNamedMemory(RCHIP_INFO_SPACE,RCHIP_INFO_NAME);
        BOOL own=rchip_info_valid(in) && in->vendor==ven && in->device==prod;
        if ((!name || !IExec->TypeOfMem((APTR)name)) && own)
            printf("  %-18s %.15s (driver report)\n", "name",in->chip);
        else print_str("name", name);
        printf("  %-18s %04lx:%04lx\n", "PCI vendor:device",
               (unsigned long)ven, (unsigned long)prod);
        print_str("board driver", bdrv);
        if ((!cdrv || !IExec->TypeOfMem((APTR)cdrv)) && own)
            printf("  %-18s %s (driver report)\n", "chip driver",rchip_info_module(in));
        else print_str("chip driver", cdrv);
        if (total) printf("  %-18s %lu KB, free %lu KB, largest block %lu KB\n", "memory",
               (unsigned long)(total / 1024), (unsigned long)(freem / 1024), (unsigned long)(large / 1024));
        else {
            if (own)
                printf("  %-18s %lu KB (driver report), free/largest unavailable\n", "memory",(unsigned long)in->p96_kb);
            else printf("  %-18s unavailable (graphics.library returned zero)\n", "memory");
        }
        if (intsz || intfree)
            printf("  %-18s %lu KB, free %lu KB\n", "internal memory",
                   (unsigned long)(intsz / 1024), (unsigned long)(intfree / 1024));
    }
}

/* ---- test bitmaps ----------------------------------------------------- */

static struct BitMap *new_bm(uint32 w, uint32 h, const struct BitMap *fr)
{
    if (fr)
        return G->AllocBitMapTags(w, h, 32, BMATags_Friend, fr,
                                  BMATags_PixelFormat, PIXF_A8R8G8B8,
                                  BMATags_Clear, TRUE, TAG_DONE);
    return G->AllocBitMapTags(w, h, 32, BMATags_PixelFormat, PIXF_A8R8G8B8,
                              BMATags_Clear, TRUE, TAG_DONE);
}

/* Lock the bitmap; returns the lock (or NULL) and its address data. */
static APTR lock_bm(struct BitMap *bm, uint32 *onboard, uint32 *base, uint32 *bpr)
{
    uint32 ob = 0, ba = 0, br = 0;
    APTR lk = G->LockBitMapTags(bm, LBM_IsOnBoard, &ob, LBM_BaseAddress, &ba,
                                LBM_BytesPerRow, &br, TAG_DONE);
    if (onboard) *onboard = ob;
    if (base)    *base = ba;
    if (bpr)     *bpr = br;
    return lk;
}

static void fill_pattern(struct BitMap *bm, uint32 w, uint32 h)
{
    uint32 ob, base, bpr;
    APTR lk = lock_bm(bm, &ob, &base, &bpr);
    if (!lk) return;
    if (base && bpr) {
        for (uint32 y = 0; y < h; y++) {
            uint32 *row = (uint32 *)(base + y * bpr);
            for (uint32 x = 0; x < w; x++) {
                uint32 a = (x * 255) / (w > 1 ? w - 1 : 1);
                row[x] = (a << 24) | (((y * 255) / (h > 1 ? h - 1 : 1)) << 16)
                       | (0x40 << 8) | 0x80;
            }
        }
    }
    G->UnlockBitMap(lk);
}

static void describe_bm(const char *name, struct BitMap *bm, uint32 w, uint32 h)
{
    uint32 ob = 0, base = 0, bpr = 0;
    APTR lk = lock_bm(bm, &ob, &base, &bpr);
    /* Unlock BEFORE printing: while a bitmap on the board is locked, the
     * board is locked for everybody, and the shell window that shows our
     * text needs the board to draw it -- printing under the lock freezes
     * the machine. */
    if (lk) G->UnlockBitMap(lk);
    printf("  %-8s %lux%lu A8R8G8B8, on board: %s, address 0x%08lx, %lu bytes/row\n",
           name, (unsigned long)w, (unsigned long)h, ob ? "yes" : "NO",
           (unsigned long)base, (unsigned long)bpr);
}


/* ---- Radeon resource manager (0.52) -------------------------------------
 * kas1e's mesa.library (hardware Mesa, radeonsi + ACO) does not use
 * Warp3D Nova: it talks to the board driver through an Exec resource,
 * "RadeonRX_RM.resource" (RadeonRX.chip) or "RadeonHD_RM.resource"
 * (RadeonHD.chip; API v1 in 3.7, v3 in 5.20).  For radeon.chip to run
 * that mesa.library, it has to offer the same resource.  This stage looks
 * at the live resource and does exactly the calls mesa.library does first
 * (read from its code): resource version (+16), open a context on the
 * Workbench bitmap (+24, flag 1), context API version (ctx +16), close
 * (+28).  Every word of the resource and the context is printed; words
 * that point into the driver's code are also printed as an offset from
 * GetResourceVersion and, for RadeonHD.chip 3.7, as the address in its
 * ELF file (GetResourceVersion = 0x01085350 there), which names the
 * function in the disassembly.  Under radeon.chip without the resource
 * this only says so. */
typedef ULONG (*rm_ver_fn)(APTR res);
typedef APTR  (*rm_open_fn)(APTR res, struct BitMap *bm, ULONG flags);
typedef void  (*rm_close_fn)(APTR res, APTR ctx);
typedef ULONG (*rm_ctxver_fn)(APTR ctx);

#define RHD37_GETRESVER 0x01085350UL

static void rm_words(const char *what, const uint32 *p, int n, uint32 code)
{
    for (int i = 0; i < n; i++) {
        uint32 v = p[i];
        printf("    %-8s +%3d  0x%08lx", what, i * 4, (unsigned long)v);
        if (code && v - code + 0x200000UL < 0x400000UL)
            printf("   code: GetResourceVersion %+ld, relative reference ELF 0x%08lx (not identification)",
                   (long)(v - code), (unsigned long)(v - code + RHD37_GETRESVER));
        printf("\n");
    }
}

/* The calls mesa.library makes while it runs, in its order and with its
 * arguments (docs/RM_API.md): chipset, CP lock, buffers in the heaps it
 * asks for, CPU/GPU views, bitmap as render target, a command buffer that
 * the CP executes (WRITE_DATA of a known value into a GPU buffer, read
 * back through the CPU view), fences, free.  Same calls under RadeonHD.chip
 * and radeon.chip, so the two can be compared line by line.  Waiting is
 * done by polling IsDone for at most 2 s (WaitDone only when done), so a
 * command buffer the CP does not finish cannot hang the probe. */
typedef ULONG  (*rm_f1)(APTR);
typedef ULONG  (*rm_f2)(APTR, ULONG);
typedef ULONG  (*rm_f3)(APTR, ULONG, ULONG);
typedef APTR   (*rm_p2)(APTR, ULONG);
typedef APTR   (*rm_p3)(APTR, APTR, ULONG);
typedef APTR   (*rm_p4)(APTR, ULONG, ULONG, ULONG);
typedef uint64 (*rm_q2)(APTR, APTR);
typedef ULONG  (*rm_s3)(APTR, APTR, ULONG);
typedef void   (*rm_v2)(APTR, APTR);
typedef void   (*rm_v3)(APTR, APTR, ULONG);
typedef CONST_STRPTR (*rm_n1)(APTR);

static BOOL rm_fn(const uint32 *c, int off)
{
    return c[off / 4] && IExec->TypeOfMem((APTR)c[off / 4]);
}
#define RMF(t, off) ((t)c[(off) / 4])

static const char *rm_heap(uint32 h)
{
    return h == 1 ? "main memory" : h == 2 ? "GTT" : h == 3 ? "VRAM (CPU-visible)" :
           h == 4 ? "VRAM (invisible)" : "?";
}

static void rm_calls(APTR ctx, struct BitMap *bm)
{
    const uint32 *c = (const uint32 *)ctx;
    static const int need[] = { 20, 28, 32, 36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 92, 96 };
    for (unsigned i = 0; i < sizeof(need) / sizeof(need[0]); i++)
        if (!rm_fn(c, need[i])) {
            printf("    RM call test: ctx +%d missing: stop\n", need[i]);
            return;
        }
    printf("    RM call test (as mesa.library calls it):\n");
    ULONG chipset = RMF(rm_f1, 20)(ctx);
    BOOL ni = chipset == 61;
    if (ni) printf("      CAYMAN requires Mesa Gallium r600 (VLIW4), not radeonsi (GCN). RM tests are not an OpenGL support test.\n");
    printf("      chipset (+20): %lu  (61 cayman, 63 tahiti, 64 pitcairn, 65 verde, 66 oland)\n", (unsigned long)chipset);
    if (rm_fn(c, 120)) {
        CONST_STRPTR n = RMF(rm_n1, 120)(ctx);
        printf("      card name (+120): \"%s\"\n", n && IExec->TypeOfMem((APTR)n) ? (const char *)n : "?");
    }
    ULONG lk = RMF(rm_f2, 60)(ctx, 0);
    printf("      LockCP (+60): %lu\n", (unsigned long)lk);
    if (lk) RMF(rm_v2, 64)(ctx, NULL);

    /* buffers with mesa.library's flags: 17 = GTT first, 20 = VRAM first */
    static const uint32 fl[] = { 17, 20, 97, 276 };
    APTR buf[4] = { 0 };
    uint32 *cpu17 = NULL; uint64 gpu17 = 0, gpu20 = 0;
    for (int i = 0; i < 4; i++) {
        buf[i] = RMF(rm_p4, 68)(ctx, 65536, 8, fl[i]);
        if (!buf[i]) { printf("      AllocBuffer(64 KB, align 2^8, flags %lu) (+68): failed\n", (unsigned long)fl[i]); continue; }
        uint32 heap = ((uint32 *)buf[i])[13];
        APTR vc = RMF(rm_p3, 76)(ctx, buf[i], 3), vg = RMF(rm_p3, 76)(ctx, buf[i], 12);
        uint32 *wc = (uint32 *)vc, *wg = (uint32 *)vg;
        printf("      AllocBuffer(64 KB, align 2^8, flags %3lu): heap %lu %-19s CPU view %s", (unsigned long)fl[i],
               (unsigned long)heap, rm_heap(heap), wc ? "" : "none");
        if (wc) printf("0x%08lx", (unsigned long)wc[0]);
        printf(", GPU view ");
        if (wg) printf("0x%02lx%08lx%s", (unsigned long)wg[2], (unsigned long)wg[3],
                       (wg[3] & 255) ? " NOT 256-aligned" : "");
        else printf("none");
        if (wc && wc[4] != 65536) printf(" (view size %lu?)", (unsigned long)wc[4]);
        printf("\n");
        if (i == 0 && wc && wg) { cpu17 = (uint32 *)wc[0]; gpu17 = ((uint64)wg[2] << 32) | wg[3]; }
        if (i == 1 && heap == 4 && wg) gpu20 = ((uint64)wg[2] << 32) | wg[3];
        if (vc) RMF(rm_v3, 80)(ctx, vc, 0);
        if (vg) RMF(rm_v3, 80)(ctx, vg, 0);
    }

    /* the Workbench bitmap as a render target */
    APTR trk = RMF(rm_p3, 92)(ctx, bm, 8);
    if (trk) {
        uint32 *t = (uint32 *)trk;
        printf("      TrackBitMap(Workbench, 8) (+92): GPU 0x%02lx%08lx%s\n", (unsigned long)t[2],
               (unsigned long)t[3], (t[3] & 255) ? " NOT 256-aligned" : "");
        RMF(rm_v3, 96)(ctx, trk, 0);
    } else
        printf("      TrackBitMap(Workbench, 8) (+92): failed\n");

    /* a bitmap in card memory the CPU can read back: second target of the
     * command buffer (shows whether the buffer ran at all when the write
     * into main memory does not arrive) */
    struct BitMap *vbm = new_bm(64, 4, bm);
    APTR vtrk = NULL;
    volatile uint32 *vcpu = NULL;
    uint64 vgpu = 0;
    if (vbm) {
        uint32 ob = 0, base = 0, bpr = 0;
        APTR lk = lock_bm(vbm, &ob, &base, &bpr);
        if (lk) G->UnlockBitMap(lk);
        if (ob && base) {
            vtrk = RMF(rm_p3, 92)(ctx, vbm, 8);
            if (vtrk) {
                vcpu = (volatile uint32 *)base;
                vgpu = ((uint64)((uint32 *)vtrk)[2] << 32) | ((uint32 *)vtrk)[3];
            }
        }
    }

    /* a command buffer: WRITE_DATA 0x12345678 into the GTT buffer (memory,
     * as mesa.library writes it), 0x23456789 into GTT +4 (memory over GRBM,
     * as Linux radeon writes its read pointer), 0x3456789A into the bitmap */
    APTR ib = RMF(rm_p2, 28)(ctx, 0x8000);
    if (!ib) printf("      GetIB(32 KB) (+28): failed\n");
    else {
        uint32 *iw = (uint32 *)ib;
        uint64 ig = RMF(rm_q2, 32)(ctx, ib);
        printf("      GetIB(32 KB) (+28): CPU 0x%08lx, size %lu, GPU 0x%02lx%08lx (+32: 0x%02lx%08lx)\n",
               (unsigned long)iw[0], (unsigned long)iw[1], (unsigned long)iw[4], (unsigned long)iw[5],
               (unsigned long)(ig >> 32), (unsigned long)ig);
        if (!cpu17 || !iw[0]) {
            printf("      no GTT buffer with CPU and GPU view: command buffer not submitted\n");
            goto free_test_ib;
        }
        else {
            volatile uint32 *cmd = (volatile uint32 *)iw[0];
            cpu17[0] = cpu17[1] = cpu17[2] = cpu17[3] = 0xDEADBEEF;
            if (ni && gpu20) for (unsigned j=0;j<4;j++) { cpu17[16+j]=0x1234abcd ^ (j*0x1020304u); cpu17[32+j]=0xdeadbeef; }
            IExec->CacheClearE(cpu17, ni && gpu20 ? 192 : 64, CACRF_ClearD);
            if (vcpu) { vcpu[0] = 0xDEADBEEF; vcpu[1] = 0xDEADBEEF; }
            uint32 n = 0;
            if (ni) { /* evergreen_ring_ib_execute: native MEM_WRITE, two dwords. */
                if (!radeon_ni_mem_write_pair(cmd+n,gpu17,0x12345678,0x11223344)) {
                    printf("      NI MEM_WRITE: unaligned GTT target; test skipped\n");
                    goto free_test_ib;
                }
                n+=5;
            } else {
                cmd[n++] = 0xC0033700;
                cmd[n++] = (5u << 8) | (1u << 20);
                cmd[n++] = (uint32)gpu17;
                cmd[n++] = (uint32)(gpu17 >> 32);
                cmd[n++] = 0x12345678;
            }
            cmd[n++] = 0xC0033700;
            cmd[n++] = (1u << 8) | (1u << 20);  /* memory over GRBM */
            cmd[n++] = (uint32)gpu17 + (ni ? 8 : 4);
            cmd[n++] = (uint32)(gpu17 >> 32);
            cmd[n++] = 0x23456789;
            if (vcpu) {
                if (ni) {
                    if (!radeon_ni_mem_write_pair(cmd+n,vgpu,0x3456789A,0x55667788)) {
                        printf("      NI MEM_WRITE: unaligned bitmap target; test skipped\n");
                        goto free_test_ib;
                    }
                    n+=5;
                } else {
                    cmd[n++] = 0xC0033700;
                    cmd[n++] = (5u << 8) | (1u << 20);
                    cmd[n++] = (uint32)vgpu;
                    cmd[n++] = (uint32)(vgpu >> 32);
                    cmd[n++] = 0x3456789A;
                }
            }
            if (ni && gpu20) {
                /* Native CP_DMA: actual invisible VRAM roundtrip via RM allocations. */
                uint64 ss[2]={gpu17+64,gpu20}, dd[2]={gpu20,gpu17+128};
                for (unsigned j=0;j<2;j++) {
                    cmd[n++]=0xC0044100; cmd[n++]=(uint32)ss[j];
                    cmd[n++]=(uint32)(ss[j]>>32)|(1u<<31); cmd[n++]=(uint32)dd[j];
                    cmd[n++]=(uint32)(dd[j]>>32); cmd[n++]=16;
                }
            }
            ULONG seq = RMF(rm_s3, 36)(ctx, ib, n);
            printf("      SubmitIB(%lu dwords) (+36): sequence %lu\n", (unsigned long)n, (unsigned long)seq);
            if (seq) {
                unsigned long t0 = now_ms();
                ULONG d;
                while (!(d = RMF(rm_f2, 52)(ctx, seq)) && now_ms() - t0 < 2000)
                    ;
                printf("      IsDone (+52): %s after %lu ms", d ? "yes" : "NO", now_ms() - t0);
                if (d) printf(", WaitDone (+56): %lu", (unsigned long)RMF(rm_f3, 56)(ctx, seq, 0));
                printf("\n");
                IExec->CacheClearE(cpu17, ni && gpu20 ? 192 : 64, CACRF_InvalidateD);
                if (ni && gpu20) {
                    unsigned bad=0;
                    for (unsigned j=0;j<4;j++) if(cpu17[32+j]!=(0x1234abcd ^ (j*0x1020304u))) bad++;
                    printf("      NI RM CP_DMA GTT -> invisible VRAM -> GTT: %s (%u/4 words wrong)\n", d && !bad ? "PASS":"FAIL",bad);
                }
                uint32 v = cpu17[0], v1 = cpu17[ni ? 2 : 1], v2 = vcpu ? vcpu[0] : 0;
                if (ni) printf("      NI native MEM_WRITE (second dword): GTT %08lx%s, VRAM %08lx%s\n",
                    (unsigned long)cpu17[1], cpu17[1]==0x11223344 || cpu17[1]==0x44332211 ? " OK":" FAIL",
                    (unsigned long)(vcpu?vcpu[1]:0), !vcpu?" n/a":vcpu[1]==0x55667788 || vcpu[1]==0x88776655?" OK":" FAIL");
                printf("      GPU wrote into GTT (memory):        0x%08lx  %s\n", (unsigned long)v,
                       v == 0x12345678 ? "OK" : v == 0x78563412 ? "OK (bytes swapped: CP writes little-endian)" :
                       v == 0xDEADBEEF ? "NOTHING WRITTEN" : "WRONG");
                printf("      GPU wrote into GTT (memory, GRBM):  0x%08lx  %s\n", (unsigned long)v1,
                       v1 == 0x23456789 || v1 == 0x89674523 ? "OK" : v1 == 0xDEADBEEF ? "NOTHING WRITTEN" : "WRONG");
                if (vcpu)
                    printf("      GPU wrote into a bitmap (VRAM):     0x%08lx  %s\n", (unsigned long)v2,
                           v2 == 0x3456789A || v2 == 0x9A785634 ? "OK" : v2 == 0xDEADBEEF ? "NOTHING WRITTEN" : "WRONG");
                else
                    printf("      bitmap in card memory for the VRAM write: not available\n");
            }
        }
        goto next_test_ib;
free_test_ib:
        RMF(rm_v3, 40)(ctx, ib, 0);
next_test_ib:;
        /* an unsubmitted IB goes back with FreeIB */
        APTR ib2 = RMF(rm_p2, 28)(ctx, 0x8000);
        if (ib2) { RMF(rm_v3, 40)(ctx, ib2, 0); printf("      second GetIB + FreeIB (+40): done\n"); }
    }
    if (vtrk) RMF(rm_v3, 96)(ctx, vtrk, 0);
    if (vbm) { G->WaitBlit(); G->FreeBitMap(vbm); }
    printf("      IsIdle (+44): %lu", (unsigned long)RMF(rm_f1, 44)(ctx));
    printf(", WaitIdle (+48): %lu\n", (unsigned long)RMF(rm_f2, 48)(ctx, 0));
    for (int i = 0; i < 4; i++)
        if (buf[i]) RMF(rm_v2, 72)(ctx, buf[i]);
    printf("      FreeBuffer (+72) x%d: done\n", (buf[0] != 0) + (buf[1] != 0) + (buf[2] != 0) + (buf[3] != 0));
}

static void rm_report_one(const char *name, struct BitMap *bm)
{
    APTR res;
    IExec->Forbid();
    res = IExec->OpenResource(name);
    IExec->Permit();
    printf("  %s: %s", name, res ? "present" : "not present\n");
    if (!res)
        return;
    const uint32 *r = (const uint32 *)res;
    const struct Node *nd = (const struct Node *)res;
    printf(" at %p, node type %u pri %d name \"%s\"\n", res, nd->ln_Type, nd->ln_Pri,
           nd->ln_Name && IExec->TypeOfMem(nd->ln_Name) ? nd->ln_Name : "?");
    uint32 code = r[4];
    if (!code || !IExec->TypeOfMem((APTR)code)) {
        printf("    word +16 (GetResourceVersion for mesa.library) is not a function: stop\n");
        rm_words("resource", r, 16, 0);
        return;
    }
    rm_words("resource", r, 16, code);
    ULONG rv = ((rm_ver_fn)code)(res);
    printf("    resource version (+16): %lu  (mesa.library 1.x needs 1)\n", (unsigned long)rv);
    if (!r[6] || !r[7] || !IExec->TypeOfMem((APTR)r[6]) || !IExec->TypeOfMem((APTR)r[7])) {
        printf("    open (+24) / close (+28) missing: stop\n");
        return;
    }
    APTR ctx = ((rm_open_fn)r[6])(res, bm, 1);
    printf("    open context (+24) on the Workbench bitmap, flag 1: %p\n", ctx);
    if (!ctx)
        return;
    const uint32 *c = (const uint32 *)ctx;
    rm_words("context", c, 48, code);
    if (c[4] && IExec->TypeOfMem((APTR)c[4]))
        printf("    context API version (ctx +16): %lu  (mesa.library: 1 on RadeonHD, 3 on both)\n",
               (unsigned long)((rm_ctxver_fn)c[4])(ctx));
    rm_calls(ctx, bm);
    ((rm_close_fn)r[7])(res, ctx);
    printf("    context closed (+28)\n");
}

/* 0.55: the card's VBIOS as mesa.library reads it -- Exec named memory
 * "AtomBIOS:<bus>.<dev>,<fn>" in the space "resident", a ULONG length and the
 * image (status 29 "named-memory-unavailable" without it) */
static void rm_atombios_check(void)
{
    struct Library *eb = IExec->OpenLibrary("expansion.library", 54);
    struct PCIIFace *IPCI = eb ? (struct PCIIFace *)IExec->GetInterface(eb, "pci", 1, NULL) : NULL;
    struct PCIDevice *dev = IPCI ? radeon_pci_find_gpu(IPCI, 0) : NULL;
    char name[40];
    if (!dev) {
        printf("  AtomBIOS named memory: no Radeon found on the PCI bus\n");
    } else {
        UBYTE b = 0, d = 0, f = 0;
        uint16 vid = dev->ReadConfigWord(0), did = dev->ReadConfigWord(2);
        dev->GetAddress(&b, &d, &f);
        snprintf(name, sizeof(name), "AtomBIOS:%u.%u,%u", b, d, f);
        const uint32 *m = (const uint32 *)IExec->AttemptNamedMemory("resident", name);
        uint32 len = 0, ok = 0;
        uint16 pv = 0, pd = 0;
        if (m) {
            const uint8 *r = (const uint8 *)(m + 1);
            len = m[0];
            if (len >= 512 && r[0] == 0x55 && r[1] == 0xAA && (uint32)r[2] * 512 == len) {
                uint32 pcir = r[0x18] | (r[0x19] << 8);
                if (pcir + 24 <= len && r[pcir] == 'P' && r[pcir + 1] == 'C' && r[pcir + 2] == 'I' && r[pcir + 3] == 'R') {
                    pv = r[pcir + 4] | (r[pcir + 5] << 8);
                    pd = r[pcir + 6] | (r[pcir + 7] << 8);
                    ok = pv == vid && pd == did;
                }
            }
            IExec->UnlockNamedMemory("resident", name);
        }
        printf("  AtomBIOS named memory resident/%s: %s", name, m ? "present" : "MISSING (mesa.library: named-memory-unavailable)\n");
        if (m)
            printf(", %lu bytes, PCIR %04x:%04x -> %s\n", (unsigned long)len, pv, pd,
                   ok ? "ok for mesa.library" : "DOES NOT MATCH the card");
        IPCI->FreeDevice(dev);
    }
    if (IPCI) IExec->DropInterface((struct Interface *)IPCI);
    if (eb) IExec->CloseLibrary(eb);
}

static void rm_report(struct BitMap *bm)
{
    printf("\n[stage 0/5] Radeon resource manager (what mesa.library uses for hardware 3D):\n");
    rm_atombios_check();
    rm_report_one("RadeonRX_RM.resource", bm);
    rm_report_one("RadeonHD_RM.resource", bm);
}

/* ---- composite -------------------------------------------------------- */

struct cpar {
    uint32 flags;
    uint32 sw, sh, dw, dh;
    int    alpha;       /* COMPTAG_SrcAlpha 0.5 */
    int    scale2;      /* scale 2.0 in both directions */
    struct BitMap *mask;    /* 0.49: COMPTAG_SrcAlphaMask (8-bit) */
    int    solid;       /* 0.49: COMPSRC_SOLIDCOLOR with COMPTAG_Color0 */
    int    mod;         /* 0.49: COMPFLAG_Color1Modulate with COMPTAG_Color1 */
};

#define COLOR0 0xC0FF8020UL     /* solid colour: A R G B */
#define COLOR1 0xFF80C0FFUL     /* modulation colour */

static uint32 comp(uint32 op, struct BitMap *s, struct BitMap *d, const struct cpar *p)
{
    struct TagItem t[16];
    int n = 0;
#define T(tag, val) do { t[n].ti_Tag = (tag); t[n].ti_Data = (uint32)(val); n++; } while (0)
    T(COMPTAG_SrcX, 0);          T(COMPTAG_SrcY, 0);
    T(COMPTAG_SrcWidth, p->sw);  T(COMPTAG_SrcHeight, p->sh);
    T(COMPTAG_DestX, 0);         T(COMPTAG_DestY, 0);
    T(COMPTAG_DestWidth, p->dw); T(COMPTAG_DestHeight, p->dh);
    T(COMPTAG_Flags, p->flags | (p->mod ? COMPFLAG_Color1Modulate : 0));
    if (p->mask)   T(COMPTAG_SrcAlphaMask, p->mask);
    if (p->solid)  T(COMPTAG_Color0, COLOR0);
    if (p->mod)    T(COMPTAG_Color1, COLOR1);
    if (p->alpha)  T(COMPTAG_SrcAlpha, COMP_FLOAT_TO_FIX(0.5f));
    if (p->scale2) { T(COMPTAG_ScaleX, COMP_FLOAT_TO_FIX(2.0f));
                     T(COMPTAG_ScaleY, COMP_FLOAT_TO_FIX(2.0f)); }
    T(TAG_DONE, 0);
#undef T
    return G->CompositeTagList(op, p->solid ? COMPSRC_SOLIDCOLOR : s, d, t);
}

/* 0.49: 8-bit alpha mask (main memory) with a pattern: a diagonal ramp
 * plus a hard edge, like anti-aliased glyphs.  0.50: PIXF_CLUT -- the
 * formats graphics.library 54.256 takes for a mask are CLUT and the 32-bit
 * ones (ALPHA8 gives COMPERR_Incompatible) */
static struct BitMap *new_mask(uint32 w, uint32 h)
{
    struct BitMap *m = G->AllocBitMapTags(w, h, 8, BMATags_PixelFormat, PIXF_CLUT,
                                          BMATags_Clear, TRUE, TAG_DONE);
    uint32 ob, base, bpr;
    APTR lk;
    if (!m) return NULL;
    lk = lock_bm(m, &ob, &base, &bpr);
    if (lk) {
        if (base && bpr)
            for (uint32 y = 0; y < h; y++) {
                uint8 *row = (uint8 *)(base + y * bpr);
                for (uint32 x = 0; x < w; x++)
                    row[x] = ((x + y) & 31) < 4 ? 0 : ((x + y) & 31) > 27 ? 0xFF
                           : (uint8)(((x * 3 + y * 5) * 255) / (w * 3 + h * 5));
            }
        G->UnlockBitMap(lk);
    }
    return m;
}

/* Time n calls; returns microseconds per call (0 on error: *err set). */
static unsigned long time_comp(uint32 op, struct BitMap *s, struct BitMap *d,
                               const struct cpar *p, uint32 *err)
{
    unsigned long t0, n = 0, el;
    *err = comp(op, s, d, p);
    if (*err != COMPERR_Success) return 0;
    G->WaitBlit();
    t0 = now_ms();
    do { *err=comp(op, s, d, p); if (*err != COMPERR_Success) { G->WaitBlit(); return 0; } n++; el = now_ms() - t0; } while (el < LOOP_MS && n < 20000);
    G->WaitBlit();
    el = now_ms() - t0;
    return n ? (el * 1000UL) / n : 0;
}

static void composite_matrix(struct BitMap *s, struct BitMap *d, uint32 *nok, uint32 *nfb)
{
    struct cpar p;
    memset(&p, 0, sizeof(p));
    p.flags = COMPFLAG_HardwareOnly;
    p.sw = p.sh = p.dw = p.dh = 128;
    *nok = *nfb = 0;
    printf("\ncomposite, COMPFLAG_HardwareOnly, 128x128:\n");
    for (uint32 op = 0; op < COMPOSITE_NumOperators; op++) {
        uint32 e = comp(op, s, d, &p);
        if (e == COMPERR_Success) (*nok)++;
        if (e == COMPERR_SoftwareFallback) (*nfb)++;
        printf("  %-14s %s\n", op_name[op], err_name(e));
    }
    printf("variants of Src_Over_Dest:\n");
    {
        struct cpar v = p;
        printf("  %-14s %s\n", "plain", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
        v.alpha = 1;
        printf("  %-14s %s\n", "SrcAlpha 0.5", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
        v = p; v.scale2 = 1; v.dw = v.dh = 256;
        printf("  %-14s %s\n", "scale 2.0", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
        v.flags |= COMPFLAG_SrcFilter;
        printf("  %-14s %s\n", "scale + filter", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
        /* 0.49: what GfxBench2D calls CompositeSrcMask, text and fills */
        /* 0.51: as big as the source bitmap (512x512) -- a smaller mask
         * gave COMPERR_Incompatible under both drivers */
        struct BitMap *m = new_mask(512, 512);
        if (!m)
            printf("  (no 8-bit alpha mask bitmap: mask variants skipped)\n");
        else {
            v = p; v.mask = m;
            printf("  %-14s %s\n", "alpha mask", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
            v.solid = 1;
            printf("  %-14s %s\n", "colour + mask", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
            G->FreeBitMap(m);
        }
        v = p; v.solid = 1;
        printf("  %-14s %s\n", "solid colour", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
        v = p; v.mod = 1;
        printf("  %-14s %s\n", "Color1Modulate", err_name(comp(COMPOSITE_Src_Over_Dest, s, d, &v)));
    }
}

static void composite_speed(struct BitMap *s, struct BitMap *d, const char *what)
{
    static const uint32 sizes[3] = { 32, 128, 512 };
    printf("\ncomposite speed, Src_Over_Dest, %s (default path / forced software):\n", what);
    for (int i = 0; i < 3; i++) {
        struct cpar p;
        uint32 e1, e2;
        unsigned long hw, sw;
        memset(&p, 0, sizeof(p));
        p.sw = p.sh = p.dw = p.dh = sizes[i];
        hw = time_comp(COMPOSITE_Src_Over_Dest, s, d, &p, &e1);
        p.flags = COMPFLAG_ForceSoftware;
        sw = time_comp(COMPOSITE_Src_Over_Dest, s, d, &p, &e2);
        printf("  %3lux%-3lu ", (unsigned long)sizes[i], (unsigned long)sizes[i]);
        if (e1) printf("default: %-16s", err_name(e1));
        else    printf("default: %7lu us (%lu MPixel/s)  ", hw,
                       hw ? (unsigned long)(sizes[i] * sizes[i]) / hw : 0);
        if (e2) printf("software: %s\n", err_name(e2));
        else    printf("software: %7lu us (%lu MPixel/s)\n", sw,
                       sw ? (unsigned long)(sizes[i] * sizes[i]) / sw : 0);
    }
}

/* 0.49: solid colour through an 8-bit alpha mask in main memory
 * (CompositeSrcMask in GfxBench2D, anti-aliased text) */
static void composite_mask_speed(struct BitMap *d)
{
    static const uint32 sizes[3] = { 32, 128, 512 };
    struct BitMap *m = new_mask(512, 512);
    printf("\ncomposite speed, colour through 8-bit alpha mask in main memory, Src_Over_Dest "
           "(default path / forced software):\n");
    if (!m) { printf("  cannot allocate the mask bitmap\n"); return; }
    for (int i = 0; i < 3; i++) {
        struct cpar p;
        uint32 e1, e2;
        unsigned long hw, sw;
        memset(&p, 0, sizeof(p));
        p.sw = p.sh = p.dw = p.dh = sizes[i];
        p.mask = m; p.solid = 1;
        hw = time_comp(COMPOSITE_Src_Over_Dest, NULL, d, &p, &e1);
        p.flags = COMPFLAG_ForceSoftware;
        sw = time_comp(COMPOSITE_Src_Over_Dest, NULL, d, &p, &e2);
        printf("  %3lux%-3lu ", (unsigned long)sizes[i], (unsigned long)sizes[i]);
        if (e1) printf("default: %-16s", err_name(e1));
        else    printf("default: %7lu us (%lu MPixel/s)  ", hw,
                       hw ? (unsigned long)(sizes[i] * sizes[i]) / hw : 0);
        if (e2) printf("software: %s\n", err_name(e2));
        else    printf("software: %7lu us (%lu MPixel/s)\n", sw,
                       sw ? (unsigned long)(sizes[i] * sizes[i]) / sw : 0);
    }
    G->FreeBitMap(m);
}

/* ---- 2D rates --------------------------------------------------------- */

/* ---- accuracy: hardware result against graphics.library's software ------ */

#define ACC_N 64

static void fill_acc(struct BitMap *bm, uint32 seed)
{
    uint32 ob, base, bpr;
    APTR lk = lock_bm(bm, &ob, &base, &bpr);
    if (!lk) return;
    if (base && bpr)
        for (uint32 y = 0; y < ACC_N; y++) {
            uint32 *row = (uint32 *)(base + y * bpr);
            for (uint32 x = 0; x < ACC_N; x++) {
                uint32 a = seed ? (y * 255) / (ACC_N - 1) : (x * 255) / (ACC_N - 1);
                uint32 r = seed ? (x * 255) / (ACC_N - 1) : 0xC0;
                uint32 g = seed ? 0x30 : (y * 255) / (ACC_N - 1);
                row[x] = (a << 24) | (r << 16) | (g << 8) | (seed ? 0xE0 : 0x20);
            }
        }
    G->UnlockBitMap(lk);
}

static int read_acc(struct BitMap *bm, uint32 *out)
{
    uint32 ob, base, bpr;
    APTR lk = lock_bm(bm, &ob, &base, &bpr);
    if (!lk) return 0;
    if (base && bpr)
        for (uint32 y = 0; y < ACC_N; y++)
            memcpy(out + y * ACC_N, (void *)(base + y * bpr), ACC_N * 4);
    G->UnlockBitMap(lk);
    return base != 0;
}

/* Disambiguate component min/max from a destination-only software path.
 * Read the actual stored pixels rather than reconstructing them from a ramp. */
static void minmax_oracle(struct BitMap *friend_bm)
{
    static const uint32 sv[]={0xffff0000,0xff0000ff,0x00ffffff,0xffffffff,0x8000ff00,0x40ff8000,0x010000ff,0x80808080};
    static const uint32 dv[]={0xff0000ff,0xffff0000,0xffffffff,0x00ffffff,0x80ff0000,0xc00080ff,0xfeff0000,0x40808080};
    struct BitMap *s=new_bm(ACC_N,ACC_N,friend_bm), *d=new_bm(ACC_N,ACC_N,friend_bm);
    static uint32 actual_s[ACC_N*ACC_N], actual_d[ACC_N*ACC_N], result[ACC_N*ACC_N];
    struct cpar p={0}; p.sw=p.sh=p.dw=p.dh=ACC_N; p.flags=COMPFLAG_ForceSoftware;
    printf("\n  Maximum/Minimum software oracle (opaque, transparent and partial alpha):\n");
    if(!s || !d) goto out;
    for(uint32 op=13;op<=14;op++) {
        BOOL ready=TRUE;
        for(unsigned j=0;j<2;j++) {
            uint32 ob=0,base=0,bpr=0; APTR lk=lock_bm(j?d:s,&ob,&base,&bpr);
            if(!lk) { ready=FALSE; break; }
            if(!base || bpr<ACC_N*4) ready=FALSE;
            if(ready) for(unsigned y=0;y<ACC_N;y++) for(unsigned x=0;x<ACC_N;x++)
                ((uint32 *)(base+y*bpr))[x]=(j?dv:sv)[x&7u];
            G->UnlockBitMap(lk);
            if(!ready) break;
        }
        if(!ready || !read_acc(s,actual_s) || !read_acc(d,actual_d)) break;
        uint32 err=comp(op,s,d,&p); G->WaitBlit();
        printf("    %s: %s\n",op_name[op],err_name(err));
        if(!err && read_acc(d,result)) for(unsigned x=0;x<8;x++)
            printf("      S=%08lx D=%08lx SW=%08lx\n",(unsigned long)actual_s[x],(unsigned long)actual_d[x],(unsigned long)result[x]);
    }
out:
    if(s) G->FreeBitMap(s);
    if(d) G->FreeBitMap(d);
}

/* sfr/dfr: friend for source / destinations (NULL: bitmap in main memory) */
static void composite_accuracy_one(const struct BitMap *sfr, const struct BitMap *dfr, const char *what,
                                   int variant)        /* 0.49: 1 mask, 2 colour + mask, 3 Color1Modulate */
{
    struct BitMap *s = new_bm(ACC_N, ACC_N, sfr), *da = new_bm(ACC_N, ACC_N, dfr),
                  *db = new_bm(ACC_N, ACC_N, dfr);
    static uint32 ra[ACC_N * ACC_N], rb[ACC_N * ACC_N];
    struct cpar p;
    memset(&p, 0, sizeof(p));
    printf("  %s:\n", what);
    if (!s || !da || !db) { printf("  cannot allocate bitmaps\n"); goto out; }
    p.sw = p.sh = p.dw = p.dh = ACC_N;
    if (variant == 1 || variant == 2) {
        p.mask = new_mask(ACC_N, ACC_N);
        if (!p.mask) { printf("  cannot allocate the mask bitmap\n"); goto out; }
    }
    p.solid = variant == 2;
    p.mod = variant == 3;
    for (uint32 op = 0; op < COMPOSITE_NumOperators; op++) {
        uint32 e1, e2;
        int md[4] = { 0, 0, 0, 0 }, bad = 0, ok;
        fill_acc(s, 1); fill_acc(da, 0); fill_acc(db, 0);
        p.flags = COMPFLAG_HardwareOnly;
        e1 = comp(op, s, da, &p);
        p.flags = COMPFLAG_ForceSoftware;
        e2 = comp(op, s, db, &p);
        G->WaitBlit();
        if (e1 != COMPERR_Success || e2 != COMPERR_Success) {
            printf("  %-14s not compared (driver: %s, software: %s)\n", op_name[op],
                   err_name(e1), err_name(e2));
            if (e2==COMPERR_Success && variant==0 && op>=13 && read_acc(db,rb)) {
                static const unsigned samples[]={0,1,31,63,31*64,31*64+31,63*64,4095};
                for (unsigned j=0;j<sizeof(samples)/sizeof(samples[0]);j++) {
                    unsigned i=samples[j];
                    unsigned x=i%64,y=i/64;
                    uint32 a=x*255/63,b=y*255/63;
                    uint32 spix=(b<<24)|(a<<16)|0x30e0, dpix=(a<<24)|0xc00000|(b<<8)|0x20;
                    printf("    software oracle %s (%u,%u): src %08lx dst %08lx result %08lx\n",op_name[op],x,y,(unsigned long)spix,(unsigned long)dpix,(unsigned long)rb[i]);
                }
            }
            continue;
        }
        ok = read_acc(da, ra) && read_acc(db, rb);
        if (!ok) { printf("  %-14s cannot read the bitmaps\n", op_name[op]); continue; }
        for (uint32 i = 0; i < ACC_N * ACC_N; i++) {
            int worst = 0;
            for (int k = 0; k < 4; k++) {
                int d = (int)((ra[i] >> (24 - 8 * k)) & 0xFF) - (int)((rb[i] >> (24 - 8 * k)) & 0xFF);
                if (d < 0) d = -d;
                if (d > md[k]) md[k] = d;
                if (d > worst) worst = d;
            }
            if (worst > 2) {
                if (!bad && variant==0) printf("    %s first difference (%lu,%lu): HW %08lx SW %08lx\n",op_name[op],(unsigned long)(i%ACC_N),(unsigned long)(i/ACC_N),(unsigned long)ra[i],(unsigned long)rb[i]);
                bad++;
            }
        }
        printf("  %-14s %3d %3d %3d %3d   %s (%d of %d pixels differ by more than 2)\n",
               op_name[op], md[0], md[1], md[2], md[3],
               bad == 0 ? "same" : bad < 100 ? "close" : "DIFFERENT", bad, ACC_N * ACC_N);
    }
out:
    if (p.mask) G->FreeBitMap(p.mask);
    if (s) G->FreeBitMap(s);
    if (da) G->FreeBitMap(da);
    if (db) G->FreeBitMap(db);
}

static void composite_accuracy(const struct BitMap *fr)
{
    printf("\n[stage 4/5] composite accuracy (driver against graphics.library's software, 64x64, "
           "max difference per byte A R G B):\n");
    composite_accuracy_one(fr, fr, "source and destination friends of the screen", 0);
    /* 0.46: the driver reaches main memory over the GART */
    composite_accuracy_one(NULL, fr, "source in main memory (no friend), destination friend of the screen", 0);
    composite_accuracy_one(fr, NULL, "source friend of the screen, destination in main memory", 0);
    /* 0.49: source alpha mask, solid colour, colour modulation */
    composite_accuracy_one(fr, fr, "8-bit alpha mask (main memory) on a source bitmap", 1);
    composite_accuracy_one(fr, fr, "solid colour through 8-bit alpha mask (CompositeSrcMask)", 2);
    composite_accuracy_one(fr, fr, "Color1Modulate", 3);
    minmax_oracle((struct BitMap *)fr);
}

static const char *verdict(unsigned long mpix10)   /* MPixel/s * 10 */
{
    if (mpix10 >= 2000) return "GPU-like";
    if (mpix10 <= 400)  return "CPU-like";
    return "in between";
}

static void rate_line(const char *what, uint32 w, uint32 h, unsigned long us)
{
    unsigned long mp10 = us ? (unsigned long)((w * h * 10UL) / us) : 0;
    printf("  %-22s %3lux%-3lu %8lu us  %5lu.%lu MPixel/s  %s\n", what,
           (unsigned long)w, (unsigned long)h, us, mp10 / 10, mp10 % 10,
           verdict(mp10));
}

typedef void (*op_fn)(struct BitMap *s, struct BitMap *d, struct RastPort *rp,
                      uint32 w, uint32 h);

static void op_fill(struct BitMap *s, struct BitMap *d, struct RastPort *rp, uint32 w, uint32 h)
{
    (void)s; (void)d;
    G->RectFillColor(rp, 0, 0, w - 1, h - 1, 0xFF336699);
}
static void op_blit(struct BitMap *s, struct BitMap *d, struct RastPort *rp, uint32 w, uint32 h)
{
    (void)rp;
    G->BltBitMap(s, 0, 0, d, 0, 0, (WORD)w, (WORD)h, 0xC0, 0xFF, NULL);
}

static unsigned long time_op(op_fn fn, struct BitMap *s, struct BitMap *d,
                             struct RastPort *rp, uint32 w, uint32 h)
{
    unsigned long t0, n = 0, el;
    fn(s, d, rp, w, h);
    G->WaitBlit();
    t0 = now_ms();
    do { fn(s, d, rp, w, h); n++; el = now_ms() - t0; } while (el < LOOP_MS && n < 20000);
    G->WaitBlit();
    el = now_ms() - t0;
    return n ? (el * 1000UL) / n : 0;
}

static void rates(struct BitMap *rtg_a, struct BitMap *rtg_b, struct BitMap *ram)
{
    static const uint32 sizes[3] = { 16, 128, 512 };
    struct RastPort rp;
    G->InitRastPort(&rp);
    rp.BitMap = rtg_b;
    printf("\n2D rates through graphics.library (estimate, see header):\n");
    for (int i = 0; i < 3; i++)
        rate_line("RectFillColor", sizes[i], sizes[i],
                  time_op(op_fill, NULL, rtg_b, &rp, sizes[i], sizes[i]));
    for (int i = 0; i < 3; i++)
        rate_line("BltBitMap RTG->RTG", sizes[i], sizes[i],
                  time_op(op_blit, rtg_a, rtg_b, &rp, sizes[i], sizes[i]));
    rate_line("BltBitMap RAM->RTG", 128, 128,
              time_op(op_blit, ram, rtg_b, &rp, 128, 128));
    rate_line("BltBitMap RTG->RAM", 128, 128,
              time_op(op_blit, rtg_a, ram, &rp, 128, 128));
}

/* ---- pitch series ------------------------------------------------------- */

#define PS_ROWS 4

static uint32 ps_bg(uint32 x, uint32 y)  { return 0x01000000u * ((x * 7 + y * 3) & 0xFF) + (x * 0x10101u) + y; }
static uint32 ps_src(uint32 x, uint32 y) { return 0x80000000u | (y << 16) | (x & 0xFFFF); }

static void ps_fill_bm(struct BitMap *bm, uint32 w, int src)
{
    uint32 ob, base, bpr;
    APTR lk = lock_bm(bm, &ob, &base, &bpr);
    if (!lk) return;
    if (base && bpr)
        for (uint32 y = 0; y < PS_ROWS; y++) {
            uint32 *row = (uint32 *)(base + y * bpr);
            for (uint32 x = 0; x < w; x++)
                row[x] = src ? ps_src(x, y) : ps_bg(x, y);
        }
    G->UnlockBitMap(lk);
}

/* 0 = right; otherwise prints the first wrong pixel */
static int ps_check(struct BitMap *bm, uint32 bw, int kind, uint32 x, uint32 sx, uint32 w,
                    const char *what, uint32 *bpr_out)
{
    uint32 ob, base, bpr, bad = 0, bx = 0, by = 0, got = 0, want = 0;
    APTR lk = lock_bm(bm, &ob, &base, &bpr);
    if (!lk) return 1;
    *bpr_out = bpr;
    if (base && bpr)
        for (uint32 y = 0; y < PS_ROWS && !bad; y++) {
            const uint32 *row = (const uint32 *)(base + y * bpr);
            for (uint32 i = 0; i < bw; i++) {
                uint32 v = ps_bg(i, y);
                if (y >= 1 && y <= 2 && i >= x && i < x + w)
                    v = kind == 0 ? 0xFF336699u : ps_src(sx + (i - x), y);
                if (row[i] != v) { bad = 1; bx = i; by = y; got = row[i]; want = v; break; }
            }
        }
    G->UnlockBitMap(lk);
    if (bad)
        printf("  %-9s bitmap %4lu wide (%lu bytes/row), x %lu w %2lu: pixel %lu,%lu is %08lx, want %08lx\n",
               what, (unsigned long)bw, (unsigned long)bpr, (unsigned long)x, (unsigned long)w,
               (unsigned long)bx, (unsigned long)by, (unsigned long)got, (unsigned long)want);
    return bad;
}

static void pitch_series(const struct BitMap *fr)
{
    static const uint32 bws[4] = { 72, 100, 640, 1920 };
    static const uint32 ws[6] = { 1, 3, 16, 17, 64, 65 }, xs[3] = { 0, 1, 3 };
    uint32 cases = 0, bad = 0;
    printf("\n[stage 5/5] pitch series (RectFillColor, BltBitMap; widths 1..65, start 0/1/3, 2 rows)\n");
    for (int b = 0; b < 4; b++) {
        uint32 bw = bws[b], bpr = 0, nb = 0;
        struct BitMap *d = new_bm(bw, PS_ROWS, fr), *sb = new_bm(bw, PS_ROWS, fr);
        if (!d || !sb) { printf("  cannot allocate %lu-wide bitmaps\n", (unsigned long)bw); goto next; }
        ps_fill_bm(sb, bw, 1);
        for (int wi = 0; wi < 6; wi++)
            for (int xi = 0; xi < 3; xi++) {
                uint32 w = ws[wi], x = xs[xi], sx = x ^ 1;
                if (sx + w > bw || x + w > bw) continue;
                struct RastPort rp;
                G->InitRastPort(&rp);
                rp.BitMap = d;
                ps_fill_bm(d, bw, 0);
                G->RectFillColor(&rp, x, 1, x + w - 1, 2, 0xFF336699);
                G->WaitBlit();
                cases++;
                if (ps_check(d, bw, 0, x, sx, w, "fill", &bpr)) { bad++; nb++; }
                ps_fill_bm(d, bw, 0);
                G->BltBitMap(sb, (WORD)sx, 1, d, (WORD)x, 1, (WORD)w, 2, 0xC0, 0xFF, NULL);
                G->WaitBlit();
                cases++;
                if (ps_check(d, bw, 1, x, sx, w, "blit", &bpr)) { bad++; nb++; }
            }
        printf("  bitmap %4lu wide, %5lu bytes/row: %s\n", (unsigned long)bw, (unsigned long)bpr,
               nb ? "WRONG" : "ok");
    next:
        if (d) G->FreeBitMap(d);
        if (sb) G->FreeBitMap(sb);
    }
    printf("  %lu cases, %lu wrong\n", (unsigned long)cases, (unsigned long)bad);
}

static void blit_sizes(struct BitMap *a, struct BitMap *b)
{
    static const uint32 sz[5] = { 4, 8, 16, 32, 64 };
    struct RastPort rp;
    G->InitRastPort(&rp);
    rp.BitMap = b;
    printf("  BltBitMap RTG->RTG by size (where small blits turn slow):\n");
    for (int i = 0; i < 5; i++)
        rate_line("BltBitMap RTG->RTG", sz[i], sz[i], time_op(op_blit, a, b, &rp, sz[i], sz[i]));
    for (int i = 0; i < 5; i++)
        rate_line("RectFillColor", sz[i], sz[i], time_op(op_fill, NULL, b, &rp, sz[i], sz[i]));
}

/* ---- main entry ------------------------------------------------------- */

int radeon_gfx_report(void)
{
    struct Screen *scr;
    struct BitMap *fr, *src = NULL, *dst = NULL, *ram = NULL;
    uint32 free0, free1, nok = 0, nfb = 0;
    int rc = 5;

    setvbuf(stdout, NULL, _IONBF, 0);       /* every line at once: the last one shows where it stopped */
    if (!radeon_time_open(IExec)) {
        printf("no time base\n");
        return 5;
    }
    gfxbase = IExec->OpenLibrary("graphics.library", 54);
    intbase = IExec->OpenLibrary("intuition.library", 50);
    if (gfxbase) G = (struct GraphicsIFace *)IExec->GetInterface(gfxbase, "main", 1, NULL);
    if (intbase) I = (struct IntuitionIFace *)IExec->GetInterface(intbase, "main", 1, NULL);
    if (!G || !I) {
        printf("graphics.library 54 / intuition.library 50 not available\n");
        goto out;
    }
    printf("graphics.library %lu.%lu\n", (unsigned long)gfxbase->lib_Version,
           (unsigned long)gfxbase->lib_Revision);
    {
        const struct RChipInfo *in = (const struct RChipInfo *)IExec->FindNamedMemory(RCHIP_INFO_SPACE, RCHIP_INFO_NAME);
        if (rchip_info_valid(in))
            printf("Active Radeon-Skeleton driver: %s %s (PCI %04x:%04x at %u:%u.%u)\n",
                   rchip_info_module(in), in->driver, (unsigned)in->vendor, (unsigned)in->device,
                   (unsigned)in->bus, (unsigned)in->dev, (unsigned)in->fn);
        else
            printf("Active Radeon-Skeleton driver: not identified; see graphics.library board data\n");
    }
    print_boards();

    scr = I->LockPubScreen(NULL);
    if (!scr) { printf("no public screen\n"); goto out; }
    fr = scr->RastPort.BitMap;
    printf("\nWorkbench screen %ldx%ld, RTG: %s\n", (long)scr->Width, (long)scr->Height,
           G->GetBitMapAttr(fr, BMA_ISRTG) ? "yes" : "NO");
    if (!G->GetBitMapAttr(fr, BMA_ISRTG)) {
        printf("The Workbench is not on an RTG board; nothing to test.\n");
        I->UnlockPubScreen(NULL, scr);
        goto out;
    }
    rm_report(fr);

    free0 = board_free(0);
    src = new_bm(512, 512, fr);
    dst = new_bm(512, 512, fr);
    ram = new_bm(512, 512, NULL);
    free1 = board_free(0);
    I->UnlockPubScreen(NULL, scr);
    if (!src || !dst || !ram) { printf("cannot allocate test bitmaps\n"); goto out; }
    fill_pattern(src, 512, 512);
    fill_pattern(dst, 512, 512);
    fill_pattern(ram, 512, 512);

    printf("test bitmaps:\n");
    describe_bm("src", src, 512, 512);
    describe_bm("dst", dst, 512, 512);
    describe_bm("ram", ram, 512, 512);
    if (free0 && free1 && free0 >= free1) printf("  board 0 memory used by the bitmaps: %ld KB\n", (long)((free0-free1)/1024));
    else printf("  board 0 memory usage delta: unavailable\n");

    /* 0.50: blits with the main-memory bitmap before anything else used it:
     * graphics.library may move such a bitmap into card memory on its own
     * (then these are card-to-card blits); stage 3 repeats them after the
     * composite with main memory (GART) */
    printf("\nblits with the main-memory bitmap before the composite tests:\n");
    {
        struct RastPort rp;
        G->InitRastPort(&rp);
        rp.BitMap = dst;
        rate_line("BltBitMap RAM->RTG", 128, 128, time_op(op_blit, ram, dst, &rp, 128, 128));
        rate_line("BltBitMap RTG->RAM", 128, 128, time_op(op_blit, src, ram, &rp, 128, 128));
    }
    describe_bm("ram", ram, 512, 512);

    printf("\n[stage 1/5] composite matrix\n");
    composite_matrix(src, dst, &nok, &nfb);
    printf("\n[stage 2/5] composite speed\n");
    composite_speed(src, dst, "board -> board");
    {
        struct BitMap *fresh=new_bm(512,512,NULL);
        if (fresh) {
            fill_pattern(fresh,512,512);
            describe_bm("RAM benchmark source before",fresh,512,512);
            composite_speed(fresh,dst,"requested RAM source -> board (bitmap placement may change)");
            describe_bm("RAM benchmark source after",fresh,512,512);
            G->FreeBitMap(fresh);
        } else printf("RAM composite benchmark: fresh allocation failed\n");
    }
    composite_mask_speed(dst);
    printf("\n[stage 3/5] 2D rates\n");
    describe_bm("ram", ram, 512, 512);
    rates(src, dst, ram);
    blit_sizes(src, dst);
    composite_accuracy(src);
    pitch_series(src);

    printf("\nsummary:\n");
    if (nok == COMPOSITE_NumOperators)
        printf("  composite: all %d operators are done by the driver.\n",
               (int)COMPOSITE_NumOperators);
    else if (nfb == COMPOSITE_NumOperators)
        printf("  composite: NO hardware path (graphics.library falls back to "
               "software for every operator).\n"
               "             Either the driver has no composite hook (BoardInfo "
               "slot 50 is NULL) or the hook returns SoftwareFallback.\n");
    else
        printf("  composite: %lu of %d operators in hardware, %lu fall back to "
               "software.\n", (unsigned long)nok, (int)COMPOSITE_NumOperators,
               (unsigned long)nfb);
    rc = 0;
out:
    if (ram) G->FreeBitMap(ram);
    if (dst) G->FreeBitMap(dst);
    if (src) G->FreeBitMap(src);
    if (I) IExec->DropInterface((struct Interface *)I);
    if (G) IExec->DropInterface((struct Interface *)G);
    if (intbase) IExec->CloseLibrary(intbase);
    if (gfxbase) IExec->CloseLibrary(gfxbase);
    return rc;
}
