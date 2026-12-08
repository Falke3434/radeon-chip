/* SPDX-License-Identifier: MIT */
/*
 * rchip_irq.c -- 0.61: VBlank interrupt through the card's interrupt
 * handler (IH ring), as RadeonHD.chip 3.7 offers it (BIF_VBLANKINTERRUPT,
 * HardInterrupt.is_Code, SetInterrupt; FUN_01016f9c / FUN_01016974 /
 * FUN_01013f7c of the binary) and with the Linux register sequences:
 *
 *   si_irq_init()        IH ring, INTERRUPT_CNTL, IH_CNTL, enable
 *                        (the RLC part is done by rchip_gfx.c already)
 *   si_irq_set()         only the VBlank source of the CRTC in use
 *                        (INT_MASK VBLANK_INT_MASK), switched by SetInterrupt
 *   si_irq_ack()         DISP_INTERRUPT_STATUS*, VBLANK/VLINE acks
 *   si_irq_process()     ring entries, src_id 1..6 (D1..D6), src_data 0
 *   si_get_ih_wptr()     write pointer, overflow handling
 *
 * The ring is in the reserved VRAM block (RadeonHD.chip has it in card
 * memory too); no write-back of the write pointer, the register is read
 * (Linux without rdev->wb.enabled).  The CPU reads the ring through the
 * HDP, so its read cache is invalidated first (HDP_DEBUG0).
 *
 * Picasso96: the driver puts its handler into bi->HardInterrupt and adds
 * it with AddIntServer on PCIDevice->MapInterrupt() (RadeonHD.chip does
 * exactly that); on a VBlank the handler causes bi->SoftInterrupt, which
 * graphics.library set up.  BIF_VBLANKINTERRUPT is only set after a
 * self-test: VBlank on for a moment, at least two interrupts must arrive
 * within 200 ms.  If U-Boot left no interrupt line (config 0x3C = 0xFF,
 * RadeonHD.chip: "UBoot has not initialized the graphics card's interrupt
 * line"), or nothing arrives, everything stays as up to 0.60 (no flag,
 * graphics.library keeps its own timing).
 */
#include "rchip/rchip.h"
#include "radeon/radeon_dpm.h"

#ifndef CAYMAN_IRQ_MODE
#define CAYMAN_IRQ_MODE 0
#endif
#if CAYMAN_IRQ_MODE < 0 || CAYMAN_IRQ_MODE > 2
#error Invalid CAYMAN_IRQ_MODE
#endif

#define IH_RB_CNTL              0x3e00
#define   IH_RB_ENABLE          (1u << 0)
#define   IH_WPTR_OVERFLOW_ENABLE (1u << 16)
#define   IH_WPTR_OVERFLOW_CLEAR (1u << 31)
#define IH_RB_BASE              0x3e04
#define IH_RB_RPTR              0x3e08
#define IH_RB_WPTR              0x3e0c
#define   RB_OVERFLOW           (1u << 0)
#define IH_RB_WPTR_ADDR_HI      0x3e10
#define IH_RB_WPTR_ADDR_LO      0x3e14
#define IH_CNTL                 0x3e18
#define   ENABLE_INTR           (1u << 0)
#define   MC_WRREQ_CREDIT(x)    ((x) << 15)
#define   MC_WR_CLEAN_CNT(x)    ((x) << 20)
#define   MC_VMID(x)            ((x) << 25)
#define INTERRUPT_CNTL          0x5468
#define   IH_DUMMY_RD_OVERRIDE  (1u << 0)
#define   IH_REQ_NONSNOOP_EN    (1u << 3)
#define INTERRUPT_CNTL2         0x546c
#define INT_MASK                0x6b40
#define   VBLANK_INT_MASK       (1u << 0)
#define VBLANK_STATUS           0x6bbc
#define   VBLANK_ACK            (1u << 4)
#define VLINE_STATUS            0x6bb8
#define   VLINE_ACK             (1u << 4)
#define   LB_D1_VLINE_INTERRUPT  (1u << 2)
#define   LB_D1_VBLANK_INTERRUPT (1u << 3)
#define HDP_DEBUG0              0x2f30

static const uint32 disp_int_status[6] = {
    0x60f4, 0x60f8, 0x60fc, 0x6100, 0x614c, 0x6150   /* DISP_INTERRUPT_STATUS(_CONTINUE..5) */
};

static uint32 order_base_2(uint32 n)
{
    uint32 o = 0;
    while ((1u << o) < n) o++;
    return o;
}

static volatile uint32 *ih_ring(struct RChip *rc)
{
    return (volatile uint32 *)(rc->vram_cpu + rc->res_off + RCHIP_RES_IH_RING);
}

static inline uint32 le32(uint32 v)
{
    return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

/* Linux si_disable_interrupts() */
static void ih_disable(struct RadeonState *rs)
{
    uint32 rb=rad_rreg32(rs,IH_RB_CNTL), ic=rad_rreg32(rs,IH_CNTL);
    if (rb==0xffffffffu || ic==0xffffffffu) return;
    rad_wreg32(rs, IH_RB_CNTL, rb & ~IH_RB_ENABLE);
    rad_wreg32(rs, IH_CNTL, ic & ~ENABLE_INTR);
    rad_wreg32(rs, IH_RB_RPTR, 0);
    rad_wreg32(rs, IH_RB_WPTR, 0);
}

/* Linux evergreen_rlc_resume (discrete Cayman) and
 * evergreen_disable_interrupt_state. Only VBlank is consumed by OS4.
 * Do not enable SMC thermal interrupts: no OS4 thermal IRQ worker exists. */
static BOOL cayman_irq_prepare(struct RadeonState *rs)
{
    uint32 bytes, saved, rlc;
    const uint8 *fw = radeon_si_fw_blob("CAYMAN_rlc", &bytes);
    if (!fw || bytes != 1024u * 4 || !radeon_cayman_cp_idle(rs) ||
        (rad_rreg32(rs, 0x8010) & 0x80000000u)) return FALSE;
    rlc=rad_rreg32(rs,0x3f00);
    if(rlc==0xffffffffu || rad_rreg32(rs,IH_RB_CNTL)==0xffffffffu || rad_rreg32(rs,IH_CNTL)==0xffffffffu) return FALSE;
    ih_disable(rs);
    /* Do not reload a running RLC that firmware/DPM already owns. */
    if (!(rlc & 1u)) {
        rad_wreg32(rs, 0x3f00, 0);
        rad_wreg32(rs, 0x3f0c, 0); /* HB_CNTL */
        for (uint32 r = 0x3f10; r <= 0x3f20; r += 4) rad_wreg32(rs, r, 0);
        rad_wreg32(rs, 0x3f44, 0); rad_wreg32(rs, 0x3f48, 0);
        for (uint32 i = 0; i < bytes / 4; i++) {
            const uint8 *b = fw + 4*i;
            rad_wreg32(rs, 0x3f2c, i);
            rad_wreg32(rs, 0x3f30, ((uint32)b[0]<<24)|((uint32)b[1]<<16)|((uint32)b[2]<<8)|b[3]);
        }
        rad_wreg32(rs, 0x3f2c, 0);
        rad_wreg32(rs, 0x3f00, 1);
    }
    if (rad_rreg32(rs, 0x3f00) == 0xffffffffu || !(rad_rreg32(rs, 0x3f00)&1u)) return FALSE;
    saved = rad_rreg32(rs, 0x0e44); /* SRBM_GFX_CNTL, banked CP_INT_CNTL */
    for (uint32 i=0; i<3; i++) {
        rad_wreg32(rs, 0x0e44, i);
        rad_wreg32(rs, 0xc124, i ? 0 : (1u<<19)|(1u<<20));
    }
    rad_wreg32(rs, 0x0e44, saved);
    rad_wreg32(rs, 0xd02c, rad_rreg32(rs, 0xd02c)&~1u);
    rad_wreg32(rs, 0xd82c, rad_rreg32(rs, 0xd82c)&~1u);
    rad_wreg32(rs, 0x8060, 0); rad_wreg32(rs, 0x0ea0, 0);
    /* Linux evergreen_irq_set clears these IH delivery bits when no
     * thermal IRQ worker is installed. Preserve threshold and protection. */
    rad_wreg32(rs, 0x0734, rad_rreg32(rs,0x0734)&~((1u<<24)|(1u<<25)));
    for (int i=0; i<radeon_num_crtc(rs->chip) && i<6; i++) {
        uint32 o=radeon_eg_crtc_offset(i);
        rad_wreg32(rs, INT_MASK+o, 0);
        rad_wreg32(rs, 0x685c+o, 0); /* GRPH_INT_CONTROL */
        rad_wreg32(rs, VBLANK_STATUS+o, VBLANK_ACK);
        rad_wreg32(rs, VLINE_STATUS+o, VLINE_ACK);
    }
    rad_wreg32(rs, 0x67c8, 0); /* DACB, DCE5 only one DAC */
    for (uint32 i=0; i<6; i++) {
        uint32 r=0x6020+12*i;
        rad_wreg32(rs,r,rad_rreg32(rs,r)&(1u<<8)); /* retain HPD polarity */
    }
    (void)rad_rreg32(rs, 0x0e50);
    DCHIP("irq: Cayman RLC and interrupt sources prepared (readback only)");
    return TRUE;
}

/* Linux si_irq_init / r600_irq_init without ring allocation */
static void ih_setup(struct RChip *rc)
{
    struct RadeonState *rs = &rc->rs;
    volatile uint32 *ring = ih_ring(rc);
    uint64 ring_gpu = rc->res_gpu + RCHIP_RES_IH_RING;
    uint64 dummy = rc->res_gpu + RCHIP_RES_GART_DUMMY;
    uint32 interrupt_cntl, ih_rb_cntl;

    ih_disable(rs);
    (void)rad_rreg32(rs, IH_CNTL);
    for (uint32 i = 0; i < RCHIP_IH_RING_BYTES / 4; i++)
        ring[i] = 0;
    __asm__ volatile("sync" ::: "memory");
    /* set dummy read address to dummy page address */
    rad_wreg32(rs, INTERRUPT_CNTL2, (uint32)(dummy >> 8));
    interrupt_cntl = rad_rreg32(rs, INTERRUPT_CNTL);
    interrupt_cntl &= ~IH_DUMMY_RD_OVERRIDE;
    /* IH_REQ_NONSNOOP_EN=1 if ring is in non-cacheable memory, e.g., vram
     * (Linux has the ring in system memory and clears it; here it is in VRAM) */
    interrupt_cntl |= IH_REQ_NONSNOOP_EN;
    rad_wreg32(rs, INTERRUPT_CNTL, interrupt_cntl);

    rad_wreg32(rs, IH_RB_BASE, (uint32)(ring_gpu >> 8));
    ih_rb_cntl = IH_WPTR_OVERFLOW_ENABLE | IH_WPTR_OVERFLOW_CLEAR |
                 (order_base_2(RCHIP_IH_RING_BYTES / 4) << 1);
    /* write-back address set whether it is used or not (not used here) */
    rad_wreg32(rs, IH_RB_WPTR_ADDR_LO, (uint32)(rc->res_gpu + RCHIP_RES_TEST + 0xfa0) & 0xFFFFFFFCu);
    rad_wreg32(rs, IH_RB_WPTR_ADDR_HI, (uint32)((rc->res_gpu + RCHIP_RES_TEST + 0xfa0) >> 32) & 0xFF);
    rad_wreg32(rs, IH_RB_CNTL, ih_rb_cntl);
    rad_wreg32(rs, IH_RB_RPTR, 0);
    rad_wreg32(rs, IH_RB_WPTR, 0);
    rc->irq_rptr = 0;
    /* Default settings for IH_CNTL (disabled at first); no MSI: no RPTR_REARM */
    rad_wreg32(rs, IH_CNTL, MC_WRREQ_CREDIT(0x10) | MC_WR_CLEAN_CNT(0x10) | MC_VMID(0));
    /* the VBlank source of every CRTC off (si_disable_interrupt_state did
     * the rest at the engine start) */
    for (int i = 0; i < radeon_num_crtc(rs->chip) && i < 6; i++)
        rad_wreg32(rs, INT_MASK + radeon_eg_crtc_offset(i), 0);
    /* Keep the established SI start sequence; Cayman is armed only once
     * its interrupt server is attached and base/size read back. */
    if(rs->chip!=CHIP_CAYMAN) {
        rad_wreg32(rs, IH_CNTL, rad_rreg32(rs, IH_CNTL) | ENABLE_INTR);
        rad_wreg32(rs, IH_RB_CNTL, rad_rreg32(rs, IH_RB_CNTL) | IH_RB_ENABLE);
    }
}

static BOOL cayman_ih_enable(struct RChip *rc)
{
    struct RadeonState *rs=&rc->rs;
    uint32 rb=rad_rreg32(rs,IH_RB_CNTL), ih=rad_rreg32(rs,IH_CNTL);
    uint32 expected=order_base_2(RCHIP_IH_RING_BYTES/4)<<1;
    if(rb==0xffffffffu || ih==0xffffffffu || (rb&0x3eu)!=expected ||
       rad_rreg32(rs,IH_RB_BASE)!=(uint32)((rc->res_gpu+RCHIP_RES_IH_RING)>>8)) return FALSE;
    rad_wreg32(rs,0x5480,1); (void)rad_rreg32(rs,0x5480); /* HDP coherency */
    rad_wreg32(rs,IH_CNTL,ih|ENABLE_INTR);
    rad_wreg32(rs,IH_RB_CNTL,rb|IH_RB_ENABLE);
    rb=rad_rreg32(rs,IH_RB_CNTL); ih=rad_rreg32(rs,IH_CNTL);
    return rb!=0xffffffffu && ih!=0xffffffffu && (rb&IH_RB_ENABLE) && (ih&ENABLE_INTR);
}

/* VBlank source of our CRTC on / off (si_irq_set ->
 * radeon_irq_kms_set_irq_n_enabled for INT_MASK) */
static void vbl_source(struct RChip *rc, BOOL on)
{
    struct RadeonState *rs = &rc->rs;
    uint32 o = radeon_eg_crtc_offset(rc->crtc);
    uint32 v = rad_rreg32(rs, INT_MASK + o);
    if (!on) rc->irq_vbl_on = FALSE; /* stop software delivery before masking */
    if (v == 0xffffffffu) { rc->irq_vbl_on = FALSE; return; }
    if (on && rs->chip == CHIP_CAYMAN) {
        rad_wreg32(rs, VBLANK_STATUS + o, VBLANK_ACK);
        rad_wreg32(rs, VLINE_STATUS + o, VLINE_ACK);
    }
    v = on ? (v | VBLANK_INT_MASK) : (v & ~VBLANK_INT_MASK);
    rad_wreg32(rs, INT_MASK + o, v);
    (void)rad_rreg32(rs, 0x0e50);                   /* posting read (SRBM_STATUS) */
    if (rs->chip == CHIP_CAYMAN) {
        uint32 rb=rad_rreg32(rs, INT_MASK + o);
        rc->irq_vbl_on = on && rb != 0xffffffffu && (rb & VBLANK_INT_MASK);
    } else rc->irq_vbl_on = on;
}

/* The interrupt server (bi->HardInterrupt.is_Code).  Linux si_irq_process
 * for the display sources.  Runs in interrupt context: register reads and
 * writes, the ring, Cause() -- nothing else. */
static ULONG irq_server(struct ExceptionContext *ctx, struct ExecBase *SysBase, APTR data)
{
    struct RChip *rc = g_rchip;
    struct RadeonState *rs;
    uint32 wptr, rptr, disp_int[6];
    BOOL vbl = FALSE;
    int n, i;
    (void)ctx; (void)SysBase; (void)data;

    if (!rc || !rc->irq_server || (rc->rs.chip == CHIP_CAYMAN && data != rc))
        return 0;
    rs = &rc->rs;
    rc->irq_calls++;
    /* si_get_ih_wptr() */
    wptr = rad_rreg32(rs, IH_RB_WPTR);
    if (wptr == 0xFFFFFFFFu)
        return 0;                                   /* card gone / not answering */
    /* Four dwords per entry; never follow a malformed hardware pointer. */
    if (wptr & 0x0eu) { rc->irq_badptr++; return 0; }
    if (wptr & RB_OVERFLOW) {
        rc->irq_overflows++;
        wptr &= ~RB_OVERFLOW;
        rc->irq_rptr = (wptr + 16) & (RCHIP_IH_RING_BYTES - 1);
        rad_wreg32(rs, IH_RB_CNTL, rad_rreg32(rs, IH_RB_CNTL) | IH_WPTR_OVERFLOW_CLEAR);
    }
    wptr &= RCHIP_IH_RING_BYTES - 1;
    rptr = rc->irq_rptr;
    if (wptr == rptr)
        return 0;                                   /* not ours (shared line) */

    /* si_irq_ack(): status of all display controllers, acks in pairs */
    n = radeon_num_crtc(rs->chip);
    if (n > 6) n = 6;
    for (i = 0; i < 6; i++)
        disp_int[i] = rad_rreg32(rs, disp_int_status[i]);
    for (i = 0; i < n; i++) {
        uint32 o = radeon_eg_crtc_offset(i);
        if (disp_int[i] & LB_D1_VBLANK_INTERRUPT)
            rad_wreg32(rs, VBLANK_STATUS + o, VBLANK_ACK);
        if (disp_int[i] & LB_D1_VLINE_INTERRUPT)
            rad_wreg32(rs, VLINE_STATUS + o, VLINE_ACK);
    }

    /* the ring is in VRAM: HDP read cache invalidate before reading it */
    uint32 hdp=rs->chip==CHIP_CAYMAN?0x5480:HDP_DEBUG0;
    rad_wreg32(rs, hdp, 1);
    (void)rad_rreg32(rs, hdp);
    __asm__ volatile("sync" ::: "memory");
    {
        volatile uint32 *ring = ih_ring(rc);
        for (uint32 left=RCHIP_IH_RING_BYTES/16; rptr != wptr && left; --left) {
            uint32 r = rptr / 4;
            uint32 src_id   = le32(ring[r]) & 0xff;
            uint32 src_data = le32(ring[r + 1]) & 0xfffffff;
            if (src_id >= 1 && src_id <= 6 && src_data == 0 &&
                (int)(src_id - 1) == rc->crtc)
                vbl = TRUE;
            rptr = (rptr + 16) & (RCHIP_IH_RING_BYTES - 1);
        }
    }
    rc->irq_rptr = rptr;
    rad_wreg32(rs, IH_RB_RPTR, rptr);

    if (vbl) {
        rc->irq_vblanks++;
        if (rc->irq && rc->irq_vbl_on && rc->bi && rc->bi->SoftInterrupt.is_Code &&
            (rs->chip != CHIP_CAYMAN || (CAYMAN_IRQ_MODE == 2 &&
             (rc->bi->Flags & BIF_VBLANKINTERRUPT) &&
             !((ULONG)rc->bi->SoftInterrupt.is_Code & 3u)))) {
            rc->irq_causes++;
            rc->IExec->Cause(&rc->bi->SoftInterrupt);
        }
    }
    return 1;
}

void rchip_irq_init(struct RChip *rc, struct BoardInfo *bi)
{
    struct RadeonState *rs = &rc->rs;
    struct ExecIFace *IExec = rc->IExec;
    uint8 line;

    rc->irq = FALSE;
    bi->Flags &= ~BIF_VBLANKINTERRUPT;
    if (rs->chip == CHIP_CAYMAN && CAYMAN_IRQ_MODE == 0) {
        DCHIP("irq: Cayman safety polling (" RCHIP_VERSION "); hardware IRQ diagnostic available as CAYMAN_IRQ_MODE=1");
        return;
    }
    if ((rs->chip != CHIP_CAYMAN && (rs->chip < CHIP_TAHITI || rs->chip > CHIP_HAINAN)) || rs->shared || !rs->pci ||
        rc->crtc < 0 || !rc->res_off || rs->mmio_size < 0x20000 || !radeon_jiffies()) {
        DCHIP("irq: no VBlank interrupt (needs Cayman/Southern Islands, a running CRTC and the reserved block)");
        return;
    }
    line = rs->pci->ReadConfigByte(0x3C);
    if (line == 0xFF) {
        DCHIP("irq: U-Boot has not initialized the graphics card's interrupt line -- "
              "no VBlank interrupt (as RadeonHD.chip)");
        return;
    }
    rc->irq_num = rs->pci->MapInterrupt();
    if (rs->chip == CHIP_CAYMAN && !cayman_irq_prepare(rs)) {
        DCHIP("irq: Cayman RLC/CP preparation refused -- polling fallback");
        return;
    }
    ih_setup(rc);

    /* PCIGraphics.card can also register BoardInfo.HardInterrupt. Reusing
     * its list node can corrupt the kernel interrupt list. NI owns a separate
     * resident node; leave the BoardInfo no-op handler intact. SI unchanged. */
    rc->irq_node = rs->chip == CHIP_CAYMAN ? &rc->irq_private : &bi->HardInterrupt;
    rc->irq_node->is_Node.ln_Type = NT_INTERRUPT;
    rc->irq_node->is_Node.ln_Pri  = 0;
    rc->irq_node->is_Node.ln_Name = (STRPTR)RCHIP_LIB_NAME " VBlank";
    rc->irq_node->is_Data = rs->chip == CHIP_CAYMAN ? (APTR)rc : (APTR)bi;
    rc->irq_node->is_Code = (VOID (*)())irq_server;
    rc->irq_calls = rc->irq_vblanks = rc->irq_causes = rc->irq_overflows = rc->irq_badptr = 0;
    rc->irq_server = TRUE;
    if (!IExec->AddIntServer(rc->irq_num, rc->irq_node)) {
        rc->irq_server = FALSE;
        ih_disable(rs);
        rc->irq_node->is_Code = NULL;
        DCHIP("irq: AddIntServer(%lu) failed -- no VBlank interrupt", (unsigned long)rc->irq_num);
        return;
    }

    if(rs->chip==CHIP_CAYMAN && !cayman_ih_enable(rc)) {
        ih_disable(rs);
        IExec->RemIntServer(rc->irq_num,rc->irq_node);
        rc->irq_server=FALSE;
        rc->irq_node->is_Code=NULL;
        DCHIP("irq: Cayman IH base/size/enable readback failed -- polling fallback");
        return;
    }
    /* self-test: does an interrupt arrive at all? */
    vbl_source(rc, TRUE);
    {
        unsigned long t0 = radeon_jiffies();
        while (rc->irq_vblanks < 2 && radeon_jiffies() - t0 < 200)
            radeon_udelay(1000);
    }
    vbl_source(rc, FALSE);
    if (rc->irq_vblanks < 2) {
        if(rs->chip==CHIP_CAYMAN) ih_disable(rs);
        IExec->RemIntServer(rc->irq_num, rc->irq_node);
        rc->irq_server = FALSE;
        ih_disable(rs);
        rc->irq_node->is_Code = NULL;
        DCHIP("irq: interrupt line %u (system %lu): %lu VBlank interrupts in 200 ms, %lu server calls, "
              "IH write pointer 0x%lx -- interrupts do not arrive, no VBlank interrupt",
              (unsigned)line, (unsigned long)rc->irq_num, (unsigned long)rc->irq_vblanks,
              (unsigned long)rc->irq_calls, (unsigned long)rad_rreg32(rs, IH_RB_WPTR));
        return;
    }
    if (rs->chip == CHIP_CAYMAN && CAYMAN_IRQ_MODE == 1) {
        ih_disable(rs);
        IExec->RemIntServer(rc->irq_num, rc->irq_node);
        rc->irq_server = FALSE;
        rc->irq_node->is_Code = NULL;
        DCHIP("irq: Cayman isolated IH self-test PASS (%lu VBlank, %lu calls); no Cause, polling retained",
              (unsigned long)rc->irq_vblanks, (unsigned long)rc->irq_calls);
        return;
    }
    rc->irq = TRUE;
    bi->Flags |= BIF_VBLANKINTERRUPT;
    DCHIP("irq: VBlank interrupt on CRTC%d via interrupt line %u (system %lu): self-test %lu interrupts "
          "-- BIF_VBLANKINTERRUPT set, source switched by SetInterrupt",
          rc->crtc, (unsigned)line, (unsigned long)rc->irq_num, (unsigned long)rc->irq_vblanks);
}

/* Reset callback: mask hardware sources only. Exec tears down its old
 * interrupt lists itself; do not remove/free a node from reset context. */
void rchip_irq_reset_quiesce(struct RChip *rc)
{
    if (!rc || rc->rs.shared || !rc->irq_server) return;
    if (rc->crtc >= 0) vbl_source(rc, FALSE);
    rc->irq = FALSE;
    ih_disable(&rc->rs);
}

BOOL rchip_irq_set(struct RChip *rc, BOOL enable)
{
    if (!rc->irq)
        return FALSE;
    if (enable != rc->irq_vbl_on)
        vbl_source(rc, enable);
    return rc->rs.chip != CHIP_CAYMAN || rc->irq_vbl_on == enable;
}

static void cayman_irq_detach(struct RChip *rc)
{
    vbl_source(rc,FALSE);
    rc->irq=FALSE;
    if(rc->bi) rc->bi->Flags&=~BIF_VBLANKINTERRUPT;
    ih_disable(&rc->rs);
    if(rc->irq_server) {
        rc->irq_server=FALSE;
        rc->IExec->RemIntServer(rc->irq_num,rc->irq_node);
    }
}

/* after a GPU reset that included the interrupt handler (SOFT_RESET_IH) */
void rchip_irq_resume(struct RChip *rc)
{
    BOOL on;
    if (!rc->irq_server)
        return;
    on = rc->irq_vbl_on;
    if (rc->rs.chip == CHIP_CAYMAN) {
        rc->irq_vbl_on = FALSE;
        rc->irq = FALSE;
    }
    if (rc->rs.chip == CHIP_CAYMAN && !cayman_irq_prepare(&rc->rs)) {
        cayman_irq_detach(rc);
        DCHIP("irq: Cayman restart refused; polling fallback");
        return;
    }
    ih_setup(rc);
    if(rc->rs.chip==CHIP_CAYMAN && !cayman_ih_enable(rc)) {
        cayman_irq_detach(rc);
        DCHIP("irq: Cayman restart IH readback failed; polling fallback");
        return;
    }
    if (rc->rs.chip == CHIP_CAYMAN) rc->irq = TRUE;
    if (on)
        vbl_source(rc, TRUE);
    DCHIP("gfx reset: interrupt ring set up again");
}
