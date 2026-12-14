/* SPDX-License-Identifier: MIT */
/*
 * rchip.h -- radeon.chip, the Picasso96 chip driver for Radeon cards.
 *
 * Layout (docs/RADEON_PORT.md):
 *   Picasso96 / AmigaOS side, src/rchip/:
 *     rchip_lib.c      library, ROM tag, FindCard entry
 *     rchip_board.c    RadeonBoard resident, PCIGraphics.card hook
 *     rchip_init.c     HardwareInit: card, VBIOS, VRAM, BoardInfo
 *     rchip_mem.c      card memory (AllocCardMem / FreeCardMem)
 *     rchip_modes.c    mode list, Resolutions, EDID callback
 *     rchip_p96.c      display functions of the BoardInfo table
 *     rchip_scanout.c  scanout surface, LUT, mode switch
 *     rchip_accel.c    2D with the DMA engine
 *     rchip_cpu.c      CPU drawing where neither the engine nor
 *                      graphics.library takes over
 *     rchip_cursor.c   hardware cursor, vertical blank
 *   Hardware side, src/radeon/: PCI, registers, VBIOS, AtomBIOS, KMS.
 */
#ifndef RCHIP_H
#define RCHIP_H

#ifndef RADEON_CHIP
#define RADEON_CHIP 1
#endif

#include "radeon/radeon_hw.h"
#include <graphics/gfx.h>
#include <utility/tagitem.h>
#include <libraries/Picasso96.h>
#include "p96/boardinfo.h"

#include "radeon/radeon_build_family.h"
#define RCHIP_LIB_NAME   RAD_BUILD_MODULE
/* Driver version, pre-release until 1.0: lib_Version / rt_Version use
 * the major number, lib_Revision the minor one. */
#include "radeon/radeon_version.h"
#define RCHIP_VER_MAJOR  RADEON_RELEASE_MAJOR
#define RCHIP_VER_MINOR  RADEON_RELEASE_MINOR
#define RCHIP_VERSION    RADEON_RELEASE_TEXT

/* Board type for BoardInfo->BoardType: a value outside Hyperion's
 * reserved range; display only. */
#define BT_RADEONCHIP    0x52   /* 'R' */

/* Logging to the serial port / debug buffer (DumpDebugBuffer). */
extern struct ExecIFace *g_IExec_early;
#define DCHIP(fmt, ...) \
    do { if (g_IExec_early) g_IExec_early->DebugPrintF("[" RCHIP_LIB_NAME "] " fmt "\n", ##__VA_ARGS__); } while (0)
#define DBOARD(fmt, ...) \
    do { if (g_IExec_early) g_IExec_early->DebugPrintF("[" RAD_BUILD_BOARD "] " fmt "\n", ##__VA_ARGS__); } while (0)
#ifdef RCHIP_VERBOSE
#define DCHIP_V(fmt, ...)  DCHIP(fmt, ##__VA_ARGS__)
#define DBOARD_V(fmt, ...) DBOARD(fmt, ##__VA_ARGS__)
#else
#define DCHIP_V(fmt, ...)  do {} while (0)
#define DBOARD_V(fmt, ...) do {} while (0)
#endif

/* Bytes per pixel of a Picasso96 format. */
static inline UWORD rchip_format_bpp(RGBFTYPE format)
{
    switch (format) {
    case RGBFB_CLUT:
        return 1;
    case RGBFB_R8G8B8: case RGBFB_B8G8R8:
        return 3;
    case RGBFB_R5G6B5PC: case RGBFB_R5G5B5PC:
    case RGBFB_R5G6B5:   case RGBFB_R5G5B5:
    case RGBFB_B5G6R5PC: case RGBFB_B5G5R5PC:
        return 2;
    default:
        return 4;
    }
}

/* Driver state.  One board per system for now. */
struct RChip {
    struct RadeonState   rs;            /* hardware half                     */
    struct ExecIFace    *IExec;
    struct BoardInfo    *bi;
    volatile BOOL        resetting; /* reset callback: no new worker requests */

    /* VRAM as Picasso96 sees it: the CPU-visible aperture (BAR0) from
     * VRAM offset 0.  Card memory is [0, mem_size); the reserved block
     * (res_off) follows it. */
    UBYTE               *vram_cpu;
    uint32               mem_size;

    /* Current Picasso96 view of the display. */
    struct ModeInfo     *mode;
    uint32               width, height;
    uint32               mode_bpp; /* requested SetGC depth, separate from actual SetPanning format */
    RGBFTYPE             format;
    APTR                 scan_mem;      /* SetPanning: bitmap on screen      */
    uint32               scan_width;    /* SetPanning: bitmap width (pixels) */
    WORD                 pan_x, pan_y;
    BOOL                 display_on;
    ULONG                dpms_level;

    /* rchip_scanout.c: CRTC in use (the one the firmware left running),
     * -1 if none, and what was last written to its surface registers. */
    int                  crtc;
    BOOL                 scan_applied;
    uint32               scan_sig[6];

    /* Modes offered to Picasso96; slot (part of the DisplayID) = index + 1.
     * Timing is found by size (rchip_find_timing). */
    struct RChipMode {
        UWORD              w, h;
        ULONG              clock_hz;
        struct radeon_mode tm;
    }                    modes[RADEON_KMS_MAX_MODES];
    int                  n_modes;
    /* Pixel clocks for Picasso96 (rchip_modes.c): ascending, index 1 ..
     * clk_count - 1 = clk_min + (index - 1) * clk_step kHz; index 0 is not
     * handed out (graphics.library takes 0 as failure) and repeats index 1. */
    uint32               clk_min, clk_step, clk_count;
    BOOL                 kms;           /* modes can be set (radeon_kms.c)   */
    /* Active size of the mode on the CRTC now; the viewport is set to it,
     * scaler off.  0 = unknown. */
    uint32               hw_w, hw_h;
    struct radeon_mode   fw_mode;       /* what the firmware ran: fallback   */
    uint32               scan_skew;     /* surface x skew (rchip_scanout.c)  */

    /* VRAM block reserved at the top of the aperture (rchip_init.c):
     * DMA ring, test area, cursor image, scratch.  0 = none. */
    uint32               res_off;
    uint64               res_gpu;       /* its MC (GPU) address              */
    uint64               fb_gpu;        /* MC address of VRAM offset 0       */

    /* rchip_accel.c: DMA engine */
    BOOL                 accel;
    APTR                 accel_mutex;
    volatile uint32     *ring_cpu;
    uint32               ring_wptr, ring_pending;
    BOOL                 ring_busy;     /* committed work may be running     */
    BOOL                 dma_fault, ni_gpu_fault; /* retain allocations after uncertain completion */
    uint32               ring_rptr_seen; /* last read pointer read back      */
    BOOL                 fill_swap;
    uint32               accel_count[11];
    BOOL                 cp_copy;       /* CP DMA copies verified (diag) */
    BOOL                 cp_block_fast, cp_rows_fast;   /* 0.50: CP DMA beat the 3D engine (diag) */

    /* rchip_gfx.c: graphics engine running (ring test passed); gfx2d:
     * 2D drawing with it (self-test passed) */
    BOOL                 gfx, gfx2d;
    /* trailing flush (rchip_accel.c): a task that starts drawing left in
     * the ring when no further call follows */
    struct Task         *flusher;
    volatile BOOL        flusher_up;    /* running: draws may wait for a batch */
    volatile BOOL        flusher_tried;
    volatile BOOL        flush_armed;   /* the task has been asked to flush    */
    unsigned long        flush_sig;     /* its signal mask                     */
    uint32               staging_pos;   /* next free byte in the staging area */

    /* rchip_gart.c (0.46): GART on (self-test passed), its GPU address,
     * fence/test page in main memory, DMA list, next free window page */
    BOOL                 gart, ni_rm_ready, ni_gart_comp_ready, gart_quarantined;
    uint64               gart_start;
    UBYTE               *gart_ram;
    struct DMAEntry     *gart_list;
    uint32               gart_next;
    struct Interrupt     reset_callback;
    BOOL                 reset_callback_on;
    uint32               gart_calls, gart_fails;   /* drawing calls with main memory */
    /* rchip_rm.c (0.52): RadeonHD_RM.resource for mesa.library */
    APTR                 rm;
    uint32               rm_ctx_open, rm_ibs, rm_bufs, rm_fails;


    /* Statistics (rchip_accel.c, logged every 5 s while drawing goes on):
     * calls handed to graphics.library's own routine for a slot, with the
     * summed size (pixels >> 4); drawing nobody could do; CPU fallbacks. */
    uint32               fb_calls[6], fb_px[6];
    uint32               nodraw, cpu_calls;
    unsigned long        stats_ms;
    uint32               stats_last;
    /* size histogram of 3D fills ([0]) and copies ([1]) by area in pixels:
     * <=16, <=64, <=256, <=1024, <=4096, more; and fills one pixel high or wide */
    uint32               size_hist[2][6];
    uint32               fill_thin;
    uint32               rect_rejects;
    uint32               comp_hw, comp_sw, comp_px, comp_logged;   /* composite hook */
    uint32               comp_mask;     /* of comp_hw: mask / solid colour / modulation (0.49) */
    uint32               comp_vtx;      /* of comp_hw: vertex arrays (0.58) */
    APTR                 comp_ram_seen[8];  /* 0.51: main-memory bitmaps left to graphics.library once */
    uint32               comp_ram_pos;
    BOOL                 comp_ram_direct;   /* graphics.library does not move them: GART at once */
    /* time spent inside the drawing slots (time base ticks), per slot:
     * 0 Fill, 1 Blit, 2 BlitNMC, 3 Invert, 4 Template, 5 Pattern, 6 Wait */
    uint64               slot_ticks[8];
    uint32               slot_calls[8];
    uint64               stats_t0;

    /* rchip_cursor.c */
    BOOL                 cursor_ok, cursor_on;
    UBYTE                cursor_rgb[3][3];

    /* 0.61 */
    struct radeon_mode   hw_mode;       /* the timing set by the last mode set (hw_mode_ok) */
    BOOL                 hw_mode_ok;
    uint32               gfx_resets;    /* GPU resets after a hang (rchip_gfx.c) */
    BOOL                 irq;           /* VBlank interrupt running (rchip_irq.c) */
    BOOL                 irq_server;    /* driver server added with AddIntServer */
    struct Interrupt     irq_private;   /* NI: never share PCIGraphics.card list node */
    struct Interrupt    *irq_node;
    volatile uint32      irq_causes, irq_overflows, irq_badptr;
    ULONG                irq_num;       /* PCIDevice->MapInterrupt() */
    uint32               irq_rptr;      /* IH ring read pointer (bytes) */
    volatile uint32      irq_vblanks;   /* VBlank interrupts seen on our CRTC */
    volatile uint32      irq_calls;     /* calls of the interrupt server */
    BOOL                 irq_vbl_on;    /* VBlank source enabled (SetInterrupt) */
};

/* Timing the firmware left on a CRTC, in Picasso96 ModeInfo terms. */
struct RChipTiming {
    UWORD  width, height;               /* active area of the CRTC         */
    UWORD  htotal, hsync_start, hsync_size;   /* sync start = front porch  */
    UWORD  vtotal, vsync_start, vsync_size;
    UBYTE  flags;                       /* GMF_*                           */
};

extern struct RChip *g_rchip;

/* rchip_init.c */
BOOL rchip_InitCard(struct BoardInfo *bi, APTR cardDesc);

/* rchip_mem.c: card memory.  RCHIP_MEM_ALIGN: the display engine takes
 * surface addresses in 256-byte units (GRPH_PRIMARY_SURFACE_ADDRESS
 * bits 7:0 are ignored), so every block can be scanned out. */
#define RCHIP_MEM_ALIGN  256
/* Cayman r600 linear native bitmap attachments require 512-byte bases. */
#define RCHIP_MEM_ALIGN_CAYMAN 512
/* FAST restart: invalidate only software references at new resident entry. */
void   rchip_new_boot(void);
BOOL   rchip_boot_after_reset(void);
void   rchip_mem_forget(void);
void   rchip_info_forget(void);
void   rchip_rm_forget(void);
void   rchip_dpm_forget(void);
BOOL   rchip_dpm_reset_stop(struct RChip *rc);
BOOL   rchip_reset_boot_check(struct RChip *rc);
void   rchip_reset_install(struct RChip *rc);
BOOL   rchip_accel_reset_quiesce(struct RChip *rc);
void   rchip_irq_reset_quiesce(struct RChip *rc);
BOOL   rchip_mem_init(struct RChip *rc);
void   rchip_mem_exit(struct RChip *rc);
void   rchip_mem_fill_vtable(struct BoardInfo *bi);
/* TRUE if mem lies in card memory; *off = its VRAM offset */
BOOL   rchip_mem_offset(const struct RChip *rc, const void *mem, uint32 *off);
BOOL rchip_mem_rm_alloc(struct RChip *,uint32,uint32,uint32 *);
BOOL rchip_mem_rm_free(struct RChip *,uint32,uint32);
BOOL   rchip_mem_contains(struct RChip *rc, uint64 off, uint64 bytes);

/* rchip_modes.c */
void   rchip_modes_init(struct RChip *rc, struct BoardInfo *bi);
uint32 rchip_clock_khz(const struct RChip *rc, uint32 index);
uint32 rchip_clock_index(const struct RChip *rc, uint32 khz);

/* rchip_cpu.c: CPU drawing into board memory */
void   rchip_cpu_fill(struct RenderInfoChip *ri, WORD x, WORD y, UWORD w, UWORD h,
                      ULONG color, UBYTE mask, RGBFTYPE format);
void   rchip_cpu_blit(struct RenderInfoChip *src, struct RenderInfoChip *dst,
                      WORD x, WORD y, WORD dx, WORD dy, UWORD w, UWORD h,
                      UBYTE rop, UBYTE mask, RGBFTYPE format);

/* rchip_p96.c */
void   rchip_fill_vtable(struct BoardInfo *bi);
uint32 rchip_pitch_pixels(uint32 width, uint32 bpp);

/* rchip_scanout.c */
int    rchip_scanout_find_crtc(const struct RadeonState *rs);
void   rchip_scanout_apply(struct RChip *rc);
uint32 rchip_display_select_connector(struct RChip *rc, int connector);
BOOL   rchip_scanout_read_timing(const struct RadeonState *rs, int crtc,
                                 struct RChipTiming *t);
void   rchip_lut_load(struct RChip *rc, uint32 start, uint32 count);
void   rchip_mode_switch(struct RChip *rc, struct ModeInfo *mi);

/* Reserved block at the top of the VRAM aperture (rchip_init.c), offsets:
 *   DMA ring 16 KB, test area / read-pointer slots 4 KB (DMA at +0xff0,
 *   CP at +0xfe0, 3D fence at +0xfc0), cursor image 64x64x4 = 16 KB,
 *   GFX (CP) ring 16 KB, 3D shaders, 3D test area, scratch for
 *   overlapping copies 1 MB. */
#define RCHIP_RESERVED_VRAM  0x500000   /* 5 MB at the top of the aperture (0.56: 2 MB GART table) */
#define RCHIP_RES_DMA_RING   0x000000
#define RCHIP_RES_TEST       0x004000
#define RCHIP_RES_CURSOR     0x008000
#define RCHIP_RES_RLC        0x00C000   /* 0.60e: RLC save/restore + clear-state blocks, 32 KB */
#define RCHIP_RLC_BYTES      0x8000
#define RCHIP_RES_GFX_RING   0x020000   /* 64 KB: operations queue up */
#define RCHIP_GFX_RING_BYTES 0x10000
#define RCHIP_RES_GFX_SHADER 0x014000   /* 3D engine shaders, up to 16 KB (0.58: 8 KB used) */
#define RCHIP_RES_GFX_TEST   0x018000   /* 3D engine self-test, 2 KB */
#define RCHIP_GFX_FENCE      0x0fc0     /* in the test area */
#define RCHIP_RES_IH_RING    0x030000   /* 0.61: interrupt (IH) ring, 64 KB */
#define RCHIP_IH_RING_BYTES  0x10000
#define RCHIP_RES_STAGING    0x040000   /* templates/patterns for the 3D engine */
#define RCHIP_STAGING_BYTES  0x0C0000
#define RCHIP_RES_SCRATCH    0x100000
#define RCHIP_GART_OLD_TOP   0x100000   /* 0.46..0.55: GART page table 1 MB below the aperture top --
                                         * only to switch off a GART an older run left on */
#define RCHIP_RES_GART_DUMMY 0x220000   /* page unmapped GART entries point to */
#define RCHIP_RES_GART_TABLE 0x300000   /* 0.56: GART page table, 262144 entries (2 MB) */

/* rchip_gfx.c: graphics engine (CP) */
void   rchip_gfx_init(struct RChip *rc);
void   rchip_gfx_2d_init(struct RChip *rc);
/* 0.61: GPU reset after a hang; the caller holds accel_mutex */
void   rchip_gfx_reset_locked(struct RChip *rc);
/* rchip_accel.c (0.61): the DMA engine started again (after a GPU reset) */
void   rchip_accel_dma_restart(struct RChip *rc);
/* rchip_scanout.c (0.61): picture back after the reset (Linux mc_resume +
 * mode set); crtc_ctl / blank_ctl as read before the reset */
void   rchip_display_after_reset(struct RChip *rc, uint32 crtc_ctl, uint32 blank_ctl, BOOL dc_reset);
/* 0.61 DPMS (rchip_scanout.c) and runtime monitor check */
void   rchip_dpms(struct RChip *rc, ULONG level);
/* rchip_irq.c (0.61): VBlank interrupt through the IH ring */
void   rchip_irq_init(struct RChip *rc, struct BoardInfo *bi);
BOOL   rchip_irq_set(struct RChip *rc, BOOL enable);
void   rchip_irq_resume(struct RChip *rc);
/* rchip_bridge.c (0.61): blind prefetch on a PLX PEX 8111/8112 above the card */
void   rchip_bridge_prefetch(struct RChip *rc);
/* rchip_audio.c (0.62): audio diagnosis, log only */
void   rchip_audio_report(struct RChip *rc);
void   rchip_audio_si_checkpoint(struct RChip *rc, const char *stage, BOOL early, BOOL restore_clock);
void   rchip_audio_display_dump(struct RChip *rc, const char *when);
void   rchip_audio_after_modeset(struct RChip *rc);

/* rchip_gart.c */
void   rchip_gart_init(struct RChip *rc);
/* 0.52: GART pages from here to the end are the GTT heap of the RM
 * resource (rchip_rm.c); below it the drawing window (2 x 16 MB).
 * 0.56: 1 GB of GART as Linux radeon sets up for this generation
 * (radeon_gart_size 1024 for RV770 and later) -- 991 MB GTT for mesa.library */
#define RCHIP_GART_RM_FIRST  8448
#define RCHIP_GART_PAGES     262144
void   rchip_rm_init(struct RChip *rc);
uint32 rchip_rm_vram_mb(void);          /* size of the RM VRAM heap */
void   rchip_rm_info(void);             /* push the RM counters into the info block */

/* rchip_info.c (0.57): named memory "resident"/"radeon.chip.info" for tools */
void   rchip_info_publish(struct RChip *rc);
void   rchip_info_mode(const struct radeon_mode *m);
void   rchip_info_display_update(struct RChip *rc);
void   rchip_info_display_process(struct RChip *rc);
void   rchip_info_display_control_ready(BOOL ready);
void   rchip_info_rm(uint32 contexts, uint32 buffers, uint32 refused, uint32 gtt_kb,
                     uint32 vram_kb, uint32 client_ibs);
void   rchip_gart_begin(struct RChip *rc);
void   rchip_gart_finish(struct RChip *rc);
BOOL   rchip_gart_map(struct RChip *rc, const void *addr, uint32 len, BOOL gpu_reads, uint64 *gpu);
void   rchip_gart_unmap(struct RChip *rc, const void *addr, uint32 len, BOOL gpu_reads);

/* rchip_accel.c */
void   rchip_accel_init(struct RChip *rc, struct BoardInfo *bi);
void   rchip_accel_rebind(struct RChip *rc, struct BoardInfo *bi);
void   rchip_accel_stats(struct RChip *rc, BOOL force);   /* log "stats:" (every 5 s, or now) */
BOOL   rchip_accel_sync_checked(struct RChip *rc);
void   rchip_accel_sync(struct RChip *rc);     /* wait until the DMA engine is idle */
BOOL   rchip_accel_idle_checked_locked(struct RChip *rc);
void   rchip_accel_idle_locked(struct RChip *rc); /* 0.60: both engines idle, accel_mutex held */
APTR   rchip_cursor_cpu(struct RChip *rc);
uint64 rchip_cursor_gpu(struct RChip *rc);

/* rchip_dpm.c (0.60): Linux SI dynamic power management */
BOOL   rchip_dpm_init(struct RChip *rc);       /* where the clocks were raised statically */
void   rchip_dpm_late(struct RChip *rc);       /* end of init, before the first mode set */
volatile uint32 *rchip_info_force_req(void); /* 0.60f: rchip_info.c */
void   rchip_rm_set_vram(BOOL on);           /* 0.60h: rchip_rm.c, test switch ENV radeon.chip/rm_vram */
void   rchip_rm_set_vram3(BOOL on);          /* ENV radeon.chip/rm_vram3: heap 3 only */
void   rchip_rm_set_defer_2d(BOOL on);       /* ENV radeon.chip/defer_2d */
void   rchip_dpm_display(struct RChip *rc, const struct radeon_mode *m);   /* after a mode set */
void   rchip_dpm_info(struct RChip *rc);       /* DPM tables into the info block */

/* rchip_cursor.c */
void   rchip_cursor_init(struct RChip *rc, struct BoardInfo *bi);
void   rchip_cursor_restore(struct RChip *rc);

#endif /* RCHIP_H */
