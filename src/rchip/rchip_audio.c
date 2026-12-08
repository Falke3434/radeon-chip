/* SPDX-License-Identifier: MIT */
/*
 * rchip_audio.c -- 0.62: audio diagnosis, log only.
 *
 * Nothing here makes the card play sound.  It writes into the log what an
 * HDMI/DP audio driver (Linux radeon + snd-hda-intel / patch_hdmi.c) would
 * have to know, so every log shows the complete audio state:
 *
 * 1. Display side (GPU registers, Linux dce6_afmt.c / evergreen_hdmi.c):
 *    - the audio endpoints ("AZ pins") of DCE5: direct codec registers; DCE6/DCE8: indirect registers
 *      through AZ_F0_CODEC_ENDPOINT_INDEX/DATA + pin offset
 *      (dce6_endpoint_rreg).  Only the index register is written, the
 *      values are read.
 *    - DCCG audio DTO (audio clock), read only
 *    - the DIG / AFMT block of every digital encoder (HDMI packets, ACR,
 *      infoframes, audio source pin), read only
 * 2. HD Audio side (PCI function .1 of the card):
 *    - controller registers (GCAP, version, GCTL, STATESTS, CORB/RIRB)
 *    - the HDMI codec(s) on the link: vendor ID, function group, widgets,
 *      converters and pins (caps, pin config default, pin sense).
 *    For the codec query the controller is taken out of reset and the
 *    command rings are started exactly like Linux azx_init_chip()
 *    (snd_hdac_bus_reset_link + snd_hdac_bus_init_cmd_io), then stopped
 *    again (snd_hdac_bus_stop_cmd_io); a controller that was in reset is
 *    put back into reset.  Only GET verbs are sent to the codec.
 *    If another driver uses the controller (command rings running or
 *    interrupts on), only the registers are read.
 */
#include "rchip/rchip.h"
#include "radeon/radeon_dce5_audio.h"
#include <proto/expansion.h>
#include <expansion/pci.h>
#include <exec/execbase.h>

/* ---- small string builder (no sprintf in the chip) ------------------ */
struct sbuf { char b[160]; int n; };

static void sb_add(struct sbuf *s, const char *t)
{
    while (*t && s->n < (int)sizeof(s->b) - 1)
        s->b[s->n++] = *t++;
    s->b[s->n] = 0;
}

static void sb_init(struct sbuf *s) { s->n = 0; s->b[0] = 0; }

/* ===================================================================
 * 1. Display side
 * =================================================================== */

/* sid.h */
#define AZ_F0_CODEC_ENDPOINT_INDEX   0x5E00
#define AZ_F0_CODEC_ENDPOINT_DATA    0x5E04
#define AZ_CHANNEL_SPEAKER           0x25
#define AZ_AUDIO_DESCRIPTOR0         0x28
#define AZ_RESPONSE_LIPSYNC          0x37
#define AZ_RESPONSE_HBR              0x38
#define AZ_SINK_INFO0                0x3a
#define AZ_HOT_PLUG_CONTROL          0x54
#define AZ_CONFIGURATION_DEFAULT     0x56
#define DCCG_AUDIO_DTO_SOURCE        0x05ac
#define DCCG_AUDIO_DTO0_PHASE        0x05b0
#define DCCG_AUDIO_DTO0_MODULE       0x05b4
#define DCCG_AUDIO_DTO1_PHASE        0x05c0
#define DCCG_AUDIO_DTO1_MODULE       0x05c4
#define AFMT_AUDIO_SRC_CONTROL       0x713c
/* evergreen_reg.h / ni_reg.h */
#define NI_DIG_FE_CNTL               0x7000
#define NI_DIG_BE_CNTL               0x7140
#define NI_DIG_BE_EN_CNTL            0x7144
/* evergreend.h */
#define HDMI_CONTROL                 0x7030
#define HDMI_STATUS                  0x7034
#define HDMI_AUDIO_PACKET_CONTROL    0x7038
#define HDMI_ACR_PACKET_CONTROL      0x703c
#define HDMI_VBI_PACKET_CONTROL      0x7040
#define HDMI_INFOFRAME_CONTROL0      0x7044
#define HDMI_INFOFRAME_CONTROL1      0x7048
#define HDMI_GENERIC_PACKET_CONTROL  0x704c
#define HDMI_GC                      0x7058
#define AFMT_AUDIO_PACKET_CONTROL2   0x705c
#define HDMI_ACR_32_0                0x70dc
#define HDMI_ACR_32_1                0x70e0
#define HDMI_ACR_44_0                0x70e4
#define HDMI_ACR_44_1                0x70e8
#define HDMI_ACR_48_0                0x70ec
#define HDMI_ACR_48_1                0x70f0
#define AFMT_AUDIO_INFO0             0x70fc
#define AFMT_AUDIO_INFO1             0x7100
#define AFMT_60958_0                 0x7104
#define AFMT_STATUS                  0x7128
#define AFMT_AUDIO_PACKET_CONTROL    0x712c
#define AFMT_INFOFRAME_CONTROL0      0x7134

/* dce6_afmt.c pin_offsets[] */
static const uint32 az_pin_off[7] = { 0x00, 0x18, 0x30, 0x48, 0x60, 0x78, 0x90 };

/* descriptor n holds audio format n + 1 (sid.h comments) */
static const char *const az_desc_name[14] = {
    "LPCM", "AC-3", "MPEG-1", "MP3", "MPEG-2", "AAC", "DTS", "ATRAC",
    "one bit audio", "Dolby Digital+", "DTS-HD", "MAT (MLP)", "DST", "WMA Pro"
};

/* DCE5 direct codec register file; DCE6/8 indexed endpoints. */
static uint32 az_rreg(struct RadeonState *rs, int pin, uint32 reg)
{
    if (radeon_family_of_chip(rs->chip)==RADEON_FAMILY_NI) {
        uint32 off=radeon_dce5_codec_reg(reg);
        return pin==0 && off ? rad_rreg32(rs,off) : 0;
    }
    if (rs->shared) return 0xffffffffu; /* no index write in shared mode */
    rad_wreg32(rs, AZ_F0_CODEC_ENDPOINT_INDEX + az_pin_off[pin], reg & 0xff);
    return rad_rreg32(rs, AZ_F0_CODEC_ENDPOINT_DATA + az_pin_off[pin]);
}

/* Linux radeon_audio_init(): number of audio pins */
static int az_num_pins(enum RadeonFamily fam, int chip)
{
    if (fam == RADEON_FAMILY_NI) return 1; /* DCE5: shared logical pin */
    if (fam == RADEON_FAMILY_SI) {
        if (chip == CHIP_HAINAN) return 0;          /* no display block */
        if (chip == CHIP_OLAND)  return 2;          /* DCE6.4 */
        return 6;                                   /* DCE6.0 */
    }
    if (fam == RADEON_FAMILY_CIK) {
        if (chip == CHIP_KABINI || chip == CHIP_MULLINS) return 3;  /* DCE8.3 */
        return 7;                                   /* DCE8 / DCE8.1 */
    }
    return -1;
}

static void sb_rates(struct sbuf *s, uint32 r)
{
    static const char *const n[8] = { " 32", " 44.1", " 48", " 88.2", " 96", " 176.4", " 192", " ?" };
    for (int i = 0; i < 8; i++)
        if (r & (1u << i))
            sb_add(s, n[i]);
    if (!(r & 0xff))
        sb_add(s, " -");
}

static void az_dump_pin(struct RadeonState *rs, int pin)
{
    uint32 spk  = az_rreg(rs, pin, AZ_CHANNEL_SPEAKER);
    uint32 hp   = az_rreg(rs, pin, AZ_HOT_PLUG_CONTROL);
    BOOL dce5=radeon_family_of_chip(rs->chip)==RADEON_FAMILY_NI;
    uint32 cfg  = dce5?0:az_rreg(rs, pin, AZ_CONFIGURATION_DEFAULT);
    uint32 lip  = az_rreg(rs, pin, AZ_RESPONSE_LIPSYNC);
    uint32 hbr  = az_rreg(rs, pin, AZ_RESPONSE_HBR);
    static const char *const conn[4] = {
        "jack", "not connected", "fixed (built in)", "jack + fixed" };

    DRAD("audio: AZ pin %d: connectivity %s, audio %s, sink on %s%s%s, speakers 0x%02lx, "
         "lipsync video %lu audio %lu, HBR %s",
         pin, dce5?"DCE5 shared codec":conn[(cfg >> 30) & 3], (hp & 0x80000000u) ? "enabled" : "disabled",
         (spk & 0x10000) ? "HDMI" : "", (spk & 0x20000) ? " DP" : "",
         (spk & 0x30000) ? "" : "nothing",
         (unsigned long)(spk & 0x7f), (unsigned long)(lip & 0xff),
         (unsigned long)((lip >> 8) & 0xff), (hbr & 1) ? "capable" : "off");
    if (dce5)
        DRAD("audio:   direct CHANNEL_SPEAKER 0x%08lx HOT_PLUG_CONTROL 0x%08lx LIPSYNC 0x%08lx HBR 0x%08lx",
             (unsigned long)spk,(unsigned long)hp,(unsigned long)lip,(unsigned long)hbr);
    else DRAD("audio:   raw: CHANNEL_SPEAKER 0x%08lx, HOT_PLUG_CONTROL 0x%08lx, "
         "CONFIGURATION_DEFAULT 0x%08lx, LIPSYNC 0x%08lx, HBR 0x%08lx",
         (unsigned long)spk, (unsigned long)hp, (unsigned long)cfg,
         (unsigned long)lip, (unsigned long)hbr);

    if (dce5)
        DRAD("audio:   DCE5 direct AZ_HOT_PLUG_CONTROL: pin enable mask 0x%lx, global audio %s",
             (unsigned long)((hp>>24)&15),hp&0x80000000u?"on":"off");
    int nd = 0;
    for (int d = 0; d < 14; d++) {
        uint32 v = az_rreg(rs, pin, AZ_AUDIO_DESCRIPTOR0 + d);
        struct sbuf s;
        if (!v)
            continue;
        nd++;
        sb_init(&s);
        sb_rates(&s, (v >> 8) & 0xff);
        if (d == 0) {
            struct sbuf st;
            sb_init(&st);
            sb_rates(&st, (v >> 24) & 0xff);
            DRAD("audio:   descriptor %d (%s): 0x%08lx = %lu channels, rates%s kHz, "
                 "sizes 0x%02lx, stereo rates%s kHz",
                 d, az_desc_name[d], (unsigned long)v, (unsigned long)((v & 7) + 1),
                 s.b, (unsigned long)((v >> 16) & 0xff), st.b);
        } else
            DRAD("audio:   descriptor %d (%s): 0x%08lx = %lu channels, rates%s kHz, byte 2 0x%02lx",
                 d, az_desc_name[d], (unsigned long)v, (unsigned long)((v & 7) + 1),
                 s.b, (unsigned long)((v >> 16) & 0xff));
    }
    if (!nd)
        DRAD("audio:   no audio descriptors (the driver writes them from the EDID: "
             "evergreen_hdmi_write_sad_regs / dce6_afmt_write_sad_regs)");

    if (dce5) return; /* DCE6-only sink information */
    uint32 si0 = az_rreg(rs, pin, AZ_SINK_INFO0);
    uint32 si1 = az_rreg(rs, pin, AZ_SINK_INFO0 + 1);
    if (si0 || si1) {
        char name[19];
        int len = (int)(si1 & 0xff), k = 0;
        if (len > 18) len = 18;
        for (int r = 0; r < 5 && k < len; r++) {
            uint32 v = az_rreg(rs, pin, AZ_SINK_INFO0 + 4 + r);
            for (int b = 0; b < 4 && k < len; b++, k++) {
                char c = (char)((v >> (b * 8)) & 0xff);
                name[k] = (c >= 32 && c < 127) ? c : '.';
            }
        }
        name[k] = 0;
        DRAD("audio:   sink info: manufacturer 0x%04lx, product 0x%04lx, name \"%s\"",
             (unsigned long)(si0 & 0xffff), (unsigned long)(si0 >> 16), name);
    }
}

static void afmt_dump(struct RadeonState *rs, int dig, BOOL in_use)
{
    uint32 o   = radeon_eg_crtc_offset(dig);
    uint32 fe  = rad_rreg32(rs, NI_DIG_FE_CNTL + o);
    uint32 be  = rad_rreg32(rs, NI_DIG_BE_CNTL + o);
    uint32 en  = rad_rreg32(rs, NI_DIG_BE_EN_CNTL + o);
    BOOL dce5=radeon_family_of_chip(rs->chip)==RADEON_FAMILY_NI;
    uint32 src = dce5?0:rad_rreg32(rs, AFMT_AUDIO_SRC_CONTROL + o);
    static const char *const mode[8] = {
        "DP", "LVDS", "DVI", "HDMI", "?4", "DP MST", "?6", "?7" };

    DRAD("audio: DIG%d%s: backend %s, mode %s, frontend crtc %lu; audio from AZ pin %lu "
         "(FE 0x%08lx BE 0x%08lx EN 0x%08lx)",
         dig, in_use ? " (monitor)" : "", (en & 1) ? "on" : "off", mode[(be >> 16) & 7],
         (unsigned long)(fe & 3), (unsigned long)(src & 7),
         (unsigned long)fe, (unsigned long)be, (unsigned long)en);
    if (!(en & 1) && !in_use)
        return;

    uint32 ctl  = rad_rreg32(rs, HDMI_CONTROL + o);
    uint32 st   = rad_rreg32(rs, HDMI_STATUS + o);
    uint32 apc  = rad_rreg32(rs, HDMI_AUDIO_PACKET_CONTROL + o);
    uint32 acr  = rad_rreg32(rs, HDMI_ACR_PACKET_CONTROL + o);
    uint32 vbi  = rad_rreg32(rs, HDMI_VBI_PACKET_CONTROL + o);
    uint32 if0  = rad_rreg32(rs, HDMI_INFOFRAME_CONTROL0 + o);
    uint32 if1  = rad_rreg32(rs, HDMI_INFOFRAME_CONTROL1 + o);
    uint32 gen  = rad_rreg32(rs, HDMI_GENERIC_PACKET_CONTROL + o);
    uint32 gc   = rad_rreg32(rs, HDMI_GC + o);
    uint32 apc2 = rad_rreg32(rs, AFMT_AUDIO_PACKET_CONTROL2 + o);
    uint32 ast  = rad_rreg32(rs, AFMT_STATUS + o);
    uint32 aapc = rad_rreg32(rs, AFMT_AUDIO_PACKET_CONTROL + o);
    uint32 aif0 = rad_rreg32(rs, AFMT_INFOFRAME_CONTROL0 + o);
    uint32 ai0  = rad_rreg32(rs, AFMT_AUDIO_INFO0 + o);
    uint32 ai1  = rad_rreg32(rs, AFMT_AUDIO_INFO1 + o);
    uint32 cs0  = rad_rreg32(rs, AFMT_60958_0 + o);

    DRAD("audio:   HDMI_CONTROL 0x%08lx (deep color %s), STATUS 0x%08lx (AV mute %s%s%s)",
         (unsigned long)ctl, (ctl & (1u << 24)) ? "on" : "off", (unsigned long)st,
         (st & 1) ? "active" : "off", (st & (1u << 16)) ? ", audio packet error" : "",
         (st & (1u << 20)) ? ", VBI packet error" : "");
    DRAD("audio:   audio packets: HDMI 0x%08lx (%lu per line), AFMT 0x%08lx (samples %s), "
         "AFMT status 0x%08lx (audio stream from the HD Audio controller: %s%s), channels 0x%02lx",
         (unsigned long)apc, (unsigned long)((apc >> 16) & 0x1f), (unsigned long)aapc,
         (aapc & 1) ? "sent" : "not sent", (unsigned long)ast,
         (ast & 0x10) ? "yes" : "none", (ast & 0x100) ? ", HBR" : "",
         (unsigned long)((apc2 >> 8) & 0xff));
    DRAD("audio:   ACR 0x%08lx (%s%s, source %s, N x%lu), VBI 0x%08lx (null %s, GC %s), GC 0x%08lx",
         (unsigned long)acr, (acr & 1) ? "send" : (acr & 0x1000) ? "auto send" : "off",
         (acr & 2) ? " continuous" : "",
         (acr & 0x100) ? "CTS registers" : "hardware",
         (unsigned long)((acr >> 16) & 7), (unsigned long)vbi,
         (vbi & 1) ? "on" : "off", (vbi & 0x10) ? "on" : "off", (unsigned long)gc);
    DRAD("audio:   infoframes 0x%08lx / 0x%08lx (AVI %s, audio %s, audio info from %s), "
         "generic 0x%08lx",
         (unsigned long)if0, (unsigned long)if1, (if0 & 1) ? "sent" : "off",
         (if0 & 0x10) ? "sent" : "off", (aif0 & 0x40) ? "AFMT registers" : "sound block",
         (unsigned long)gen);
    DRAD("audio:   audio infoframe CC %lu CA 0x%02lx, IEC 60958 rate code %lu; "
         "ACR N/CTS 32k %lu/%lu, 44.1k %lu/%lu, 48k %lu/%lu",
         (unsigned long)((ai0 >> 8) & 7), (unsigned long)(ai1 & 0xff),
         (unsigned long)((cs0 >> 24) & 0xf),
         (unsigned long)(rad_rreg32(rs, HDMI_ACR_32_1 + o) & 0xfffff),
         (unsigned long)(rad_rreg32(rs, HDMI_ACR_32_0 + o) >> 12),
         (unsigned long)(rad_rreg32(rs, HDMI_ACR_44_1 + o) & 0xfffff),
         (unsigned long)(rad_rreg32(rs, HDMI_ACR_44_0 + o) >> 12),
         (unsigned long)(rad_rreg32(rs, HDMI_ACR_48_1 + o) & 0xfffff),
         (unsigned long)(rad_rreg32(rs, HDMI_ACR_48_0 + o) >> 12));
}

void rchip_audio_display_dump(struct RChip *rc, const char *when)
{
    struct RadeonState *rs = &rc->rs;
    enum RadeonFamily fam = radeon_family_of_chip(rs->chip);
    int pins = az_num_pins(fam, (int)rs->chip);
    int dig = radeon_kms_dig_encoder();

    if (pins < 0) {
        DRAD("audio: display side: only DCE5/DCE6/DCE8 (Northern/Southern/Sea Islands) are decoded");
        return;
    }
    if (rs->shared && fam!=RADEON_FAMILY_NI) {
        DRAD("audio: indexed codec diagnosis skipped in shared mode");
        return;
    }
    if (pins == 0) {
        DRAD("audio: display side: chip without display block");
        return;
    }
    if (dig < 0)
        DRAD("audio: --- display side (%s), %d audio pins, no DIG assigned yet (before the first mode set) ---",
             when, pins);
    else
        DRAD("audio: --- display side (%s), %d audio pins, monitor on DIG%d ---", when, pins, dig);
    uint32 dsrc = rad_rreg32(rs, DCCG_AUDIO_DTO_SOURCE);
    DRAD("audio: audio clock DTO: source 0x%08lx (DTO%d, crtc %lu), DTO0 %lu/%lu, DTO1 %lu/%lu "
         "(phase/module, DCE5 wallclock ratio or DCE6/8 24 MHz)",
         (unsigned long)dsrc, (dsrc & 0x10) ? 1 : 0, (unsigned long)(dsrc & 7),
         (unsigned long)rad_rreg32(rs, DCCG_AUDIO_DTO0_PHASE),
         (unsigned long)rad_rreg32(rs, DCCG_AUDIO_DTO0_MODULE),
         (unsigned long)rad_rreg32(rs, DCCG_AUDIO_DTO1_PHASE),
         (unsigned long)rad_rreg32(rs, DCCG_AUDIO_DTO1_MODULE));
    if (fam==RADEON_FAMILY_NI) {
        uint32 c=rad_rreg32(rs,0x05bc);
        DRAD("audio: DCE5 direct codec registers, DTO0_CNTL 0x%08lx, wallclock ratio code %lu",
             (unsigned long)c,(unsigned long)(c&7));
    }
    for (int p = 0; p < pins; p++)
        az_dump_pin(rs, p);
    for (int d = 0; d < 6; d++)
        afmt_dump(rs, d, d == dig);
}

/* ===================================================================
 * 2. HD Audio controller and codec
 * =================================================================== */

/* hda_register.h */
#define HDA_GCAP       0x00
#define HDA_VMIN       0x02
#define HDA_VMAJ       0x03
#define HDA_OUTPAY     0x04
#define HDA_INPAY      0x06
#define HDA_GCTL       0x08
#define   GCTL_CRST    0x01
#define   GCTL_UNSOL   0x100
#define HDA_WAKEEN     0x0c
#define HDA_STATESTS   0x0e
#define HDA_GSTS       0x10
#define HDA_INTCTL     0x20
#define HDA_INTSTS     0x24
#define HDA_CORBLBASE  0x40
#define HDA_CORBUBASE  0x44
#define HDA_CORBWP     0x48
#define HDA_CORBRP     0x4a
#define   CORBRP_RST   0x8000
#define HDA_CORBCTL    0x4c
#define   CORBCTL_RUN  0x02
#define HDA_CORBSIZE   0x4e
#define HDA_RIRBLBASE  0x50
#define HDA_RIRBUBASE  0x54
#define HDA_RIRBWP     0x58
#define   RIRBWP_RST   0x8000
#define HDA_RINTCNT    0x5a
#define HDA_RIRBCTL    0x5c
#define   RBCTL_DMA_EN 0x02
#define HDA_RIRBSIZE   0x5e
#define HDA_IC         0x60
#define HDA_IR         0x64
#define HDA_IRS        0x68
#define   IRS_BUSY     0x01
#define   IRS_VALID    0x02

static uint32 hb;                       /* controller registers */

static inline uint8 h_rb(uint32 o)
{
#if defined(__powerpc__) || defined(__PPC__)
    uint32 r;
    __asm__ volatile("lbz %0,0(%1); mbar" : "=r"(r) : "b"(hb + o) : "memory");
    return (uint8)r;
#else
    return *(volatile uint8 *)(uintptr_t)(hb + o);
#endif
}
static inline uint16 h_rw(uint32 o)
{
#if defined(__powerpc__) || defined(__PPC__)
    uint32 r;
    __asm__ volatile("lhbrx %0,0,%1; mbar" : "=r"(r) : "r"(hb + o) : "memory");
    return (uint16)r;
#else
    return *(volatile uint16 *)(uintptr_t)(hb + o);
#endif
}
static inline uint32 h_rl(uint32 o) { return rad_mmio_read32(hb + o); }
static inline void h_wb(uint32 o, uint8 v) { rad_mmio_write8(hb + o, v); }
static inline void h_ww(uint32 o, uint16 v)
{
#if defined(__powerpc__) || defined(__PPC__)
    uint32 x = v;
    __asm__ volatile("sthbrx %1,0,%0; mbar" : : "r"(hb + o), "r"(x) : "memory");
#else
    *(volatile uint16 *)(uintptr_t)(hb + o) = v;
#endif
}
static inline void h_wl(uint32 o, uint32 v) { rad_mmio_write32(hb + o, v); }

static inline uint32 le32(uint32 v)
{
#if defined(__powerpc__) || defined(__PPC__)
    return __builtin_bswap32(v);
#else
    return v;
#endif
}

/* command transport */
static struct ExecIFace *hx;
static volatile uint32 *corb, *rirb;    /* NULL: immediate command interface */
static uint32 rirb_rp;
static BOOL   use_imm;

static BOOL corb_cmd(uint32 verb, uint32 *res)
{
    uint32 wp = (h_rw(HDA_CORBWP) + 1) & 0xff;
    corb[wp] = le32(verb);
    hx->CacheClearE((APTR)&corb[wp], 4, CACRF_ClearD);
    h_ww(HDA_CORBWP, (uint16)wp);
    /* up to 50 ms; counted in steps, so it ends even without a clock */
    for (int t = 0; t < 5000; t++) {
        if ((h_rw(HDA_RIRBWP) & 0xff) != rirb_rp) {
            rirb_rp = (rirb_rp + 1) & 0xff;
            hx->CacheClearE((APTR)&rirb[rirb_rp * 2], 8, CACRF_InvalidateD);
            uint32 r = le32(rirb[rirb_rp * 2]), ex = le32(rirb[rirb_rp * 2 + 1]);
            if (ex & 0x10)                  /* unsolicited response: skip */
                continue;
            *res = r;
            return TRUE;
        }
        radeon_udelay(10);
    }
    return FALSE;
}

/* azx_single_send_cmd() / azx_single_wait_for_response() */
static BOOL imm_cmd(uint32 verb, uint32 *res)
{
    int t;
    for (t = 0; t < 1000 && (h_rw(HDA_IRS) & IRS_BUSY); t++)
        radeon_udelay(1);
    if (t == 1000)
        return FALSE;
    h_ww(HDA_IRS, h_rw(HDA_IRS) | IRS_VALID);
    h_wl(HDA_IC, verb);
    h_ww(HDA_IRS, h_rw(HDA_IRS) | IRS_BUSY);
    for (t = 0; t < 5000; t++) {
        if (h_rw(HDA_IRS) & IRS_VALID) {
            *res = h_rl(HDA_IR);
            return TRUE;
        }
        radeon_udelay(1);
    }
    return FALSE;
}

static int cmd_fail;

/* 12-bit verb with 8-bit payload */
static uint32 hv(unsigned cad, unsigned nid, unsigned verb, unsigned pl)
{
    uint32 c = ((uint32)cad << 28) | ((uint32)(nid & 0x7f) << 20) | ((verb & 0xfff) << 8) | (pl & 0xff);
    uint32 r = 0;
    if (!(use_imm ? imm_cmd(c, &r) : corb_cmd(c, &r))) {
        cmd_fail++;
        return 0xFFFFFFFFu;
    }
    return r;
}
#define PARAM(cad, nid, p)   hv(cad, nid, 0xF00, p)

static void sb_pcm(struct sbuf *s, uint32 pcm, uint32 fmt)
{
    static const char *const rn[12] = { " 8", " 11.025", " 16", " 22.05", " 32", " 44.1",
                                        " 48", " 88.2", " 96", " 176.4", " 192", " 384" };
    static const char *const bn[5] = { " 8", " 16", " 20", " 24", " 32" };
    sb_add(s, "rates");
    for (int i = 0; i < 12; i++)
        if (pcm & (1u << i)) sb_add(s, rn[i]);
    sb_add(s, " kHz, bits");
    for (int i = 0; i < 5; i++)
        if (pcm & (1u << (16 + i))) sb_add(s, bn[i]);
    sb_add(s, ", formats");
    if (fmt & 1) sb_add(s, " PCM");
    if (fmt & 2) sb_add(s, " float32");
    if (fmt & 4) sb_add(s, " AC-3");
    if (!(fmt & 7)) sb_add(s, " -");
}

static const char *const wtype[16] = {
    "audio out (converter)", "audio in", "mixer", "selector", "pin", "power",
    "volume knob", "beep", "?8", "?9", "?a", "?b", "?c", "?d", "?e", "vendor" };
static const char *const pdev[16] = {
    "line out", "speaker", "HP out", "CD", "SPDIF out", "digital other out",
    "modem line", "modem handset", "line in", "aux", "mic", "telephony",
    "SPDIF in", "digital other in", "reserved", "other" };
static const char *const pconn[4] = { "jack", "no physical connection", "fixed", "jack + fixed" };

static void hda_widget(unsigned cad, unsigned nid, uint32 afg_pcm, uint32 afg_fmt)
{
    uint32 wc = PARAM(cad, nid, 0x09);
    unsigned type = (wc >> 20) & 0xf;
    unsigned ch = ((((wc >> 13) & 7) << 1) | (wc & 1)) + 1;
    uint32 pwr = (wc & (1u << 10)) ? hv(cad, nid, 0xF05, 0) : 0;

    DRAD("audio:     node 0x%02x: %s, caps 0x%08lx (%u ch%s%s%s%s)%s",
         nid, wtype[type], (unsigned long)wc, ch, (wc & (1u << 9)) ? ", digital" : "",
         (wc & (1u << 8)) ? ", connection list" : "", (wc & (1u << 10)) ? ", power ctl" : "",
         (wc & (1u << 7)) ? ", unsol" : "",
         (wc & (1u << 10)) ? ((pwr & 0x30) == 0 ? ", power D0" : ", power down") : "");
    if (type == 0) {                                    /* output converter */
        uint32 pcm = (wc & (1u << 4)) ? PARAM(cad, nid, 0x0A) : afg_pcm;
        uint32 fmt = (wc & (1u << 4)) ? PARAM(cad, nid, 0x0B) : afg_fmt;
        uint32 conv = hv(cad, nid, 0xF06, 0);
        uint32 dig  = hv(cad, nid, 0xF0D, 0);
        uint32 cc   = hv(cad, nid, 0xF2D, 0);
        struct sbuf s;
        sb_init(&s);
        sb_pcm(&s, pcm, fmt);
        DRAD("audio:       %s", s.b);
        DRAD("audio:       stream %lu channel %lu, digital 0x%04lx (%s), converter channels %lu",
             (unsigned long)((conv >> 4) & 0xf), (unsigned long)(conv & 0xf),
             (unsigned long)(dig & 0xffff), (dig & 1) ? "on" : "off",
             (unsigned long)((cc & 0xff) + 1));
    } else if (type == 4) {                             /* pin */
        uint32 pc  = PARAM(cad, nid, 0x0C);
        uint32 cfg = hv(cad, nid, 0xF1C, 0);
        uint32 ctl = hv(cad, nid, 0xF07, 0);
        uint32 sense = (pc & (1u << 2)) ? hv(cad, nid, 0xF09, 0) : 0;
        DRAD("audio:       pin caps 0x%08lx (%s%s%s%s%s), pin control 0x%02lx (output %s)",
             (unsigned long)pc, (pc & (1u << 4)) ? "output" : "no output",
             (pc & (1u << 7)) ? ", HDMI" : "", (pc & (1u << 24)) ? ", DP" : "",
             (pc & (1u << 27)) ? ", HBR" : "", (pc & (1u << 2)) ? ", presence detect" : "",
             (unsigned long)(ctl & 0xff), (ctl & 0x40) ? "on" : "off");
        DRAD("audio:       config default 0x%08lx: %s, %s, association %lu sequence %lu",
             (unsigned long)cfg, pconn[(cfg >> 30) & 3], pdev[(cfg >> 20) & 0xf],
             (unsigned long)((cfg >> 4) & 0xf), (unsigned long)(cfg & 0xf));
        if (pc & (1u << 2))
            DRAD("audio:       pin sense 0x%08lx: monitor %s, ELD %s",
                 (unsigned long)sense, (sense & 0x80000000u) ? "present" : "not present",
                 (sense & 0x40000000u) ? "valid" : "not valid");
    }
    if (wc & (1u << 8)) {                               /* connection list */
        uint32 len = PARAM(cad, nid, 0x0E);
        uint32 sel = hv(cad, nid, 0xF01, 0);
        uint32 l0  = hv(cad, nid, 0xF02, 0);
        if (len & 0x80)
            DRAD("audio:       connections: %lu (long form) 0x%04lx 0x%04lx, selected %lu",
                 (unsigned long)(len & 0x7f), (unsigned long)(l0 & 0xffff),
                 (unsigned long)(l0 >> 16), (unsigned long)(sel & 0xff));
        else
            DRAD("audio:       connections: %lu, first 0x%02lx 0x%02lx 0x%02lx 0x%02lx, selected %lu",
                 (unsigned long)(len & 0x7f), (unsigned long)(l0 & 0xff),
                 (unsigned long)((l0 >> 8) & 0xff), (unsigned long)((l0 >> 16) & 0xff),
                 (unsigned long)(l0 >> 24), (unsigned long)(sel & 0xff));
    }
}

static void hda_codec(unsigned cad)
{
    uint32 vid = PARAM(cad, 0, 0x00);
    if (vid == 0xFFFFFFFFu) {
        DRAD("audio:   codec %u: no answer", cad);
        return;
    }
    uint32 rev = PARAM(cad, 0, 0x02);
    uint32 nc  = PARAM(cad, 0, 0x04);
    unsigned start = (nc >> 16) & 0xff, cnt = nc & 0xff;
    DRAD("audio:   codec %u: vendor %04lx:%04lx%s, revision 0x%08lx, %u function group(s) from node 0x%02x",
         cad, (unsigned long)(vid >> 16), (unsigned long)(vid & 0xffff),
         (vid >> 16) == 0x1002 ? " (ATI/AMD HDMI codec, Linux patch_hdmi.c: patch_atihdmi)" : "",
         (unsigned long)rev, cnt, start);
    if (cnt > 8) cnt = 8;
    for (unsigned fg = start; fg < start + cnt; fg++) {
        uint32 ft   = PARAM(cad, fg, 0x05);
        uint32 sub  = hv(cad, fg, 0xF20, 0);
        uint32 fcap = PARAM(cad, fg, 0x08);
        uint32 pcm  = PARAM(cad, fg, 0x0A);
        uint32 fmt  = PARAM(cad, fg, 0x0B);
        uint32 pwr  = hv(cad, fg, 0xF05, 0);
        uint32 wn   = PARAM(cad, fg, 0x04);
        unsigned ws = (wn >> 16) & 0xff, wcnt = wn & 0xff;
        struct sbuf s;
        DRAD("audio:   function group node 0x%02x: type %lu (%s), subsystem 0x%08lx, caps 0x%08lx, "
             "power 0x%02lx, %u widgets from node 0x%02x",
             fg, (unsigned long)(ft & 0xff), (ft & 0xff) == 1 ? "audio" : (ft & 0xff) == 2 ? "modem" : "other",
             (unsigned long)sub, (unsigned long)fcap, (unsigned long)(pwr & 0xff), wcnt, ws);
        if ((ft & 0xff) != 1)
            continue;
        sb_init(&s);
        sb_pcm(&s, pcm, fmt);
        DRAD("audio:     default %s", s.b);
        if (wcnt > 64) wcnt = 64;
        for (unsigned n = ws; n < ws + wcnt; n++)
            hda_widget(cad, n, pcm, fmt);
    }
}

/* snd_hdac_bus_enter/exit_link_reset(): wait up to 100 ms for CRST */
static BOOL crst_wait(BOOL want)
{
    for (int t = 0; t < 200; t++) {     /* 200 x 0.5 ms, ends without a clock too */
        if (((h_rb(HDA_GCTL) & GCTL_CRST) != 0) == want)
            return TRUE;
        radeon_udelay(500);
    }
    return FALSE;
}

static void rchip_audio_hda(struct RadeonState *rs, struct PCIDevice *d, uint32 base, uint32 size)
{
    struct ExecIFace *IExec = rs->IExec;
    uint16 cmd = d->ReadConfigWord(0x04);
    APTR mem = NULL;
    uint32 phys = 0;

    DRAD("audio: --- HD Audio controller ---");
    if (!(cmd & 2)) {
        DRAD("audio: memory decoding of the audio function is off: controller not touched");
        return;
    }
    if (size < 0x80) {
        DRAD("audio: register BAR too small (%lu bytes)", (unsigned long)size);
        return;
    }
    /* the waits below need the time base; without a VBIOS (no ATOM) it is
     * not opened yet -- in 0.62 that made the reset wait endless */
    if (!radeon_time_open(IExec)) {
        DRAD("audio: no time base: controller not touched");
        return;
    }
    /* MMIO: cache-inhibited + guarded, like the register BAR of the GPU */
    radeon_mmu_set_attrs(IExec, base, size, 0, MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED);
    hb = base;
    hx = IExec;

    uint16 gcap = h_rw(HDA_GCAP);
    uint32 gctl = h_rl(HDA_GCTL);
    uint32 intctl = h_rl(HDA_INTCTL);
    uint8  corbctl = h_rb(HDA_CORBCTL), rirbctl = h_rb(HDA_RIRBCTL);
    uint8  corbsz = h_rb(HDA_CORBSIZE), rirbsz = h_rb(HDA_RIRBSIZE);
    uint16 statests = h_rw(HDA_STATESTS);

    if (gcap == 0xFFFF && gctl == 0xFFFFFFFFu) {
        DRAD("audio: controller does not answer (all ones)");
        return;
    }
    DRAD("audio: HDA version %u.%u, GCAP 0x%04x: %u output / %u input / %u bidirectional streams, "
         "%u SDO line(s), 64 bit DMA %s",
         (unsigned)h_rb(HDA_VMAJ), (unsigned)h_rb(HDA_VMIN), (unsigned)gcap,
         (unsigned)(gcap >> 12), (unsigned)((gcap >> 8) & 0xf), (unsigned)((gcap >> 3) & 0x1f),
         1u << ((gcap >> 1) & 3), (gcap & 1) ? "yes" : "no");
    DRAD("audio: GCTL 0x%08lx (%s%s), STATESTS 0x%04x, WAKEEN 0x%04x, GSTS 0x%04x, OUTPAY %u, INPAY %u",
         (unsigned long)gctl, (gctl & GCTL_CRST) ? "running" : "in reset",
         (gctl & GCTL_UNSOL) ? ", unsolicited on" : "", (unsigned)statests,
         (unsigned)h_rw(HDA_WAKEEN), (unsigned)h_rw(HDA_GSTS),
         (unsigned)h_rw(HDA_OUTPAY), (unsigned)h_rw(HDA_INPAY));
    DRAD("audio: INTCTL 0x%08lx, INTSTS 0x%08lx, CORBCTL 0x%02x, RIRBCTL 0x%02x, "
         "CORBSIZE 0x%02x, RIRBSIZE 0x%02x",
         (unsigned long)intctl, (unsigned long)h_rl(HDA_INTSTS), (unsigned)corbctl,
         (unsigned)rirbctl, (unsigned)corbsz, (unsigned)rirbsz);

    if ((corbctl & CORBCTL_RUN) || (rirbctl & RBCTL_DMA_EN) || (intctl & 0x80000000u)) {
        DRAD("audio: the controller is in use (command rings or interrupts on): "
             "codec query skipped");
        return;
    }

    BOOL was_reset = !(gctl & GCTL_CRST);
    BOOL set_master = !(cmd & 4);
    if (set_master)
        d->WriteConfigWord(0x04, cmd | 4);

    /* snd_hdac_bus_reset_link(bus, full_reset = true) */
    if (gctl & GCTL_CRST)
        h_ww(HDA_STATESTS, 0xFF);           /* STATESTS_INT_MASK */
    h_wl(HDA_GCTL, h_rl(HDA_GCTL) & ~GCTL_CRST);
    BOOL ok = crst_wait(FALSE);
    radeon_udelay(1000);
    h_wl(HDA_GCTL, h_rl(HDA_GCTL) | GCTL_CRST);
    ok = crst_wait(TRUE) && ok;
    radeon_udelay(1200);
    if (!ok) {
        DRAD("audio: controller reset timed out (GCTL 0x%08lx)", (unsigned long)h_rl(HDA_GCTL));
        goto out;
    }
    uint16 mask;
    int waited = 0;
    while (!(mask = h_rw(HDA_STATESTS)) && waited < 100) {  /* up to 50 ms */
        radeon_udelay(500);
        waited++;
    }
    DRAD("audio: controller out of reset, codec mask 0x%04x (after %d.%d ms)",
         (unsigned)mask, waited / 2, (waited & 1) * 5);
    if (!mask) {
        DRAD("audio: no codec on the link (HDMI codec missing or not powered)");
        goto out;
    }

    /* snd_hdac_bus_init_cmd_io(): one page, CORB at 0, RIRB at 2048 */
    mem = IExec->AllocVecTags(4096, AVT_Type, MEMF_SHARED, AVT_Alignment, 4096,
                              AVT_Lock, TRUE, AVT_ClearWithValue, 0, TAG_DONE);
    if (mem) {
        uint32 ne = IExec->StartDMA(mem, 4096, 0);
        struct DMAEntry e[2];
        if (ne == 1) {
            IExec->GetDMAList(mem, 4096, 0, e);
            phys = (uint32)e[0].PhysicalAddress;
        } else {
            if (ne) IExec->EndDMA(mem, 4096, 0);
            DRAD("audio: DMA list of the ring page has %lu entries", (unsigned long)ne);
            IExec->FreeVec(mem);
            mem = NULL;
        }
    }
    use_imm = TRUE;
    if (mem) {
        corb = (volatile uint32 *)mem;
        rirb = (volatile uint32 *)((uint8 *)mem + 2048);
        IExec->CacheClearE(mem, 4096, CACRF_ClearD);
        h_wl(HDA_CORBLBASE, phys);
        h_wl(HDA_CORBUBASE, 0);
        h_wb(HDA_CORBSIZE, 0x02);
        h_ww(HDA_CORBWP, 0);
        h_ww(HDA_CORBRP, CORBRP_RST);
        int t;
        for (t = 0; t < 1000 && !(h_rw(HDA_CORBRP) & CORBRP_RST); t++)
            radeon_udelay(1);
        h_ww(HDA_CORBRP, 0);
        for (t = 0; t < 1000 && h_rw(HDA_CORBRP); t++)
            radeon_udelay(1);
        h_wb(HDA_CORBCTL, CORBCTL_RUN);
        h_wl(HDA_RIRBLBASE, phys + 2048);
        h_wl(HDA_RIRBUBASE, 0);
        h_wb(HDA_RIRBSIZE, 0x02);
        h_ww(HDA_RIRBWP, RIRBWP_RST);
        h_ww(HDA_RINTCNT, 1);
        h_wb(HDA_RIRBCTL, RBCTL_DMA_EN);    /* polled, no interrupt */
        rirb_rp = h_rw(HDA_RIRBWP) & 0xff;
        use_imm = FALSE;
        uint32 r;
        if (corb_cmd(((uint32)(__builtin_ctz(mask)) << 28) | 0xF0000, &r)) {
            DRAD("audio: command rings (CORB/RIRB) at 0x%08lx work", (unsigned long)phys);
        } else {
            DRAD("audio: no answer over the command rings (CORBRP %u, RIRBWP %u) -- "
                 "trying the immediate command interface",
                 (unsigned)h_rw(HDA_CORBRP), (unsigned)h_rw(HDA_RIRBWP));
            use_imm = TRUE;
        }
        if (use_imm) {
            /* snd_hdac_bus_stop_cmd_io() before the other interface */
            h_wb(HDA_RIRBCTL, 0);
            h_wb(HDA_CORBCTL, 0);
            for (t = 0; t < 100 && ((h_rb(HDA_RIRBCTL) & RBCTL_DMA_EN) ||
                                    (h_rb(HDA_CORBCTL) & CORBCTL_RUN)); t++)
                radeon_udelay(1000);
        }
    }
    if (use_imm) {
        uint32 r;
        if (imm_cmd(((uint32)(__builtin_ctz(mask)) << 28) | 0xF0000, &r))
            DRAD("audio: immediate command interface works");
        else {
            DRAD("audio: the immediate command interface does not answer either: "
                 "codec not queried");
            goto stop;
        }
    }

    cmd_fail = 0;
    for (unsigned cad = 0; cad < 15; cad++)
        if (mask & (1u << cad))
            hda_codec(cad);
    if (cmd_fail)
        DRAD("audio: %d codec command(s) without answer", cmd_fail);

stop:
    if (mem) {
        /* snd_hdac_bus_stop_cmd_io(); the ring addresses are cleared as
         * well because the page is freed */
        h_wb(HDA_RIRBCTL, 0);
        h_wb(HDA_CORBCTL, 0);
        for (int t = 0; t < 100 && ((h_rb(HDA_RIRBCTL) & RBCTL_DMA_EN) ||
                                    (h_rb(HDA_CORBCTL) & CORBCTL_RUN)); t++)
            radeon_udelay(1000);
        h_wl(HDA_CORBLBASE, 0);
        h_wl(HDA_RIRBLBASE, 0);
        IExec->EndDMA(mem, 4096, 0);
        IExec->FreeVec(mem);
        mem = NULL;
        corb = rirb = NULL;
    }
out:
    if (was_reset) {
        h_wl(HDA_GCTL, h_rl(HDA_GCTL) & ~GCTL_CRST);
        crst_wait(FALSE);
    }
    if (set_master)
        d->WriteConfigWord(0x04, cmd);
    DRAD("audio: controller left %s%s", (h_rl(HDA_GCTL) & GCTL_CRST) ? "running" : "in reset",
         was_reset ? " (as found)" : " (it was running)");
}

/* InitCard: PCI function, controller + codec, display side */
void rchip_audio_report(struct RChip *rc)
{
    radeon_pci_audio_report(&rc->rs, rchip_audio_hda);
    rchip_audio_display_dump(rc, "start");
}

/* after the first successful mode set: DIG/AFMT now belong to the mode */
void rchip_audio_after_modeset(struct RChip *rc)
{
    static BOOL done;
    if (done && radeon_family_of_chip(rc->rs.chip)!=RADEON_FAMILY_NI)
        return;
    done = TRUE;
    rchip_audio_display_dump(rc, "after mode set");
}
