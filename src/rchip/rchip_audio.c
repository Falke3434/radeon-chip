/* SPDX-License-Identifier: MIT */
/*
 * Display-side audio and non-invasive HDA diagnostics.  The standalone
 * radeon.audio owns reset, codec commands, streams, DMA and interrupts.
 * Only at SI hardware initialization, repair the known AmigaOne BAR64 probe
 * defect under exclusive PCI ownership, with no HDA register writes.
 */
#include "rchip/rchip.h"
#include "radeon/radeon_dce5_audio.h"
#include "radeon/radeon_si_audio.h"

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

static void hda_read(struct RadeonState *rs, struct PCIDevice *d, uint32 base, uint32 phys, uint32 size)
{
    radeon_hda_snapshot(rs, d, base, phys, size, FALSE);
}
static void hda_early(struct RadeonState *rs, struct PCIDevice *d, uint32 base, uint32 phys, uint32 size)
{
    radeon_hda_snapshot(rs, d, base, phys, size, TRUE);
}

/* The GPU-side AZALIA registers are separate from the HDA PCI BAR.
 * The golden RMW is repeated only if the relevant bits drift during boot.
 * Never restore clock bits after playback may have started. */
void rchip_audio_si_checkpoint(struct RChip *rc, const char *stage, BOOL early, BOOL restore_clock)
{
    struct RadeonState *rs = &rc->rs;
    if (rs->shared || !rs->pci_locked || radeon_family_of_chip(rs->chip) != RADEON_FAMILY_SI ||
        rs->chip == CHIP_HAINAN) return;
    uint32 before = rad_rreg32(rs, SI_AZALIA_SCLK_CONTROL);
    if (restore_clock && before != 0xffffffffu && !si_azalia_clock_valid(before))
        rad_wreg32(rs, SI_AZALIA_SCLK_CONTROL, si_azalia_clock_value(before));
    uint32 after = rad_rreg32(rs, SI_AZALIA_SCLK_CONTROL);
    DRAD("audio: SI checkpoint %s: AZALIA_SCLK_CONTROL %08lx -> %08lx (%s), GPU AZALIA caps %08lx codec ID %08lx rev %08lx",
         stage, (unsigned long)before, (unsigned long)after,
         si_azalia_clock_valid(after) ? "golden bits PASS" : "golden bits NOT SET",
         (unsigned long)rad_rreg32(rs, SI_AZALIA_GLOBAL_CAPABILITIES),
         (unsigned long)rad_rreg32(rs, SI_AZALIA_CODEC_VENDOR_DEVICE),
         (unsigned long)rad_rreg32(rs, SI_AZALIA_CODEC_REVISION));
    /* The PCI HDA function is visited once per boot (early: BAR64 repair
     * and read-only snapshot).  Later checkpoints read only the GPU-side
     * AZALIA registers: no PCI scan, no MMU change, no HDA access. */
    if (early)
        radeon_pci_audio_report(rs, hda_early);
}

/* per boot: a FAST reboot keeps the module's data */
static BOOL g_after_modeset_done;

void rchip_audio_report(struct RChip *rc)
{
    g_after_modeset_done = FALSE;
    if (radeon_family_of_chip(rc->rs.chip) == RADEON_FAMILY_SI)
        rchip_audio_si_checkpoint(rc, "after KMS detection", FALSE, FALSE);
    else
        radeon_pci_audio_report(&rc->rs, hda_read);
    rchip_audio_display_dump(rc, "start");
}

void rchip_audio_after_modeset(struct RChip *rc)
{
    if (g_after_modeset_done && radeon_family_of_chip(rc->rs.chip)!=RADEON_FAMILY_NI)
        return;
    g_after_modeset_done = TRUE;
    rchip_audio_si_checkpoint(rc, "after first mode set and DPM display update", FALSE, FALSE);
    rchip_audio_display_dump(rc, "after mode set");
}
