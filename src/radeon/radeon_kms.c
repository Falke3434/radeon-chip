/* SPDX-License-Identifier: MIT */
/*
 * radeon_kms.c -- display output and mode setting for DCE4..DCE8
 * (Evergreen, Northern Islands, Southern Islands, Sea Islands).
 *
 * Ported from Linux drivers/gpu/drm/radeon (MIT licence, see
 * third_party/atom/README.md), tree 4dce97c6c265:
 *   radeon_atombios.c   object table (connectors, encoders, DDC, HPD),
 *                       GPIO_I2C_Info, FirmwareInfo (PLL limits)
 *   radeon_clocks.c     PLL divider limits for AVIVO and newer
 *   radeon_display.c    radeon_compute_pll_avivo()
 *   radeon_i2c.c        bit-banged DDC over the GPIO pads (Linux default)
 *   atombios_crtc.c     PLL pick/adjust/program, DTD timing, lock, blank,
 *                       enable, power gating, overscan, scaler, disp clock
 *   atombios_encoders.c encoder mode, DIG encoder / UNIPHY transmitter
 *                       control, DAC, SelectCRTC_Source, output lock
 *   atombios_dp.c       AUX channel (ATOM), DPCD, link config, training
 *   drm_dp_helper.c,    the few DP and EDID helpers these use
 *   drm_edid.c
 *
 * One CRTC (the one the firmware lit) drives one output (the first
 * connector with a monitor that answers on DDC/AUX).  The call sequence
 * of radeon_kms_set_mode() is the one the DRM CRTC helper runs for a mode
 * set on these chips: encoder prepare, CRTC prepare, CRTC mode_set,
 * encoder mode_set, CRTC commit, encoder commit.
 *
 * Left out, compared with Linux:
 *   - spread spectrum (Linux turns it off before programming a PLL and
 *     back on afterwards when the VBIOS lists it; here it stays off),
 *   - audio playback / HDA streaming: no OS audio driver. Display-side
 *     HDMI packet setup is implemented for DCE5/6/8; DP for DCE6/8,
 *   - FMT dithering/truncation (8-bit framebuffer: nothing to truncate),
 *   - line buffer split and display watermarks: the firmware values are
 *     kept (one display, no scaling); 0.60: with DPM running the Linux
 *     dce6_bandwidth_update() sets them after each mode set, as in Linux
 *     (src/radeon/dpm/lx_si.c, called from radeon_si_dpm_glue.c),
 *   - LVDS/eDP panels, TV/CV, DVO, external encoders, DP bridges, DDC
 *     routers, MST, IGPs (DCE4.1/6.1): not on the supported boards or
 *     not detected; such outputs are skipped.
 */
#include "radeon/radeon_hw.h"

#ifndef RADEON_HAVE_ATOM

void radeon_kms_forget(void) {}

BOOL radeon_kms_init(struct RadeonState *rs, int crtc)
{ (void)rs; (void)crtc; DRAD("mode setting needs atom.c (make ATOM=1)"); return FALSE; }
int radeon_kms_mode_count(void) { return 0; }
const struct radeon_mode *radeon_kms_get_mode(int i) { (void)i; return NULL; }
const struct radeon_mode *radeon_kms_find_mode(uint32 w, uint32 h) { (void)w; (void)h; return NULL; }
int radeon_kms_connector_count(void) { return 0; }
BOOL radeon_kms_get_connector_info(int i, struct radeon_connector_info *out) { (void)i; (void)out; return FALSE; }
BOOL radeon_kms_refresh_connectors(struct RadeonState *rs) { (void)rs; return FALSE; }
BOOL radeon_kms_select_connector(struct RadeonState *rs, int i) { (void)rs; (void)i; return FALSE; }
BOOL radeon_kms_set_mode(struct RadeonState *rs, const struct radeon_mode *m)
{ (void)rs; (void)m; return FALSE; }
int radeon_kms_get_edid(const uint8 **edid) { if (edid) *edid = NULL; return 0; }
BOOL radeon_kms_mode_valid(const struct radeon_mode *m) { (void)m; return FALSE; }
BOOL radeon_kms_dpms(struct RadeonState *rs, BOOL on) { (void)rs; (void)on; return FALSE; }
BOOL radeon_kms_active(void) { return FALSE; }
BOOL radeon_kms_hpd_check(struct RadeonState *rs) { (void)rs; return FALSE; }
void radeon_kms_cancel_switch(struct RadeonState *rs) { (void)rs; }
uint32 radeon_kms_max_clock(void) { return 0; }
int radeon_kms_dig_encoder(void) { return -1; }

#else /* RADEON_HAVE_ATOM */

#include "radeon/radeon_kpi.h"
#include "radeon/radeon_dce5_audio.h"
#include "radeon/radeon_dce5_route.h"
#include "radeon/radeon_si_audio.h"
#include "radeon.h"             /* shim: struct radeon_device */
#include "atom.h"

/* ---------------------------------------------------------------------
 * Chip generation tests (Linux radeon.h).  The ID table holds no IGPs,
 * so the DCE4.1 / DCE6.1 (APU) branches are never taken.
 * --------------------------------------------------------------------- */
#define FAM          (K.rs->chip)
#define IS_DCE4      (FAM >= CHIP_CEDAR)
#define IS_DCE41     0
#define IS_DCE5      (FAM >= CHIP_BARTS)
#define IS_DCE6      (FAM >= CHIP_ARUBA)
#define IS_DCE61     0
#define IS_DCE8      (FAM >= CHIP_BONAIRE)

#define ENCODER_MODE_IS_DP(em) (((em) == ATOM_ENCODER_MODE_DP) || \
                                ((em) == ATOM_ENCODER_MODE_DP_MST))

#define RREG32(r)     rad_rreg32(K.rs, (r))
#define WREG32(r, v)  rad_wreg32(K.rs, (r), (v))

/* Registers (evergreen_reg.h, si_reg.h, cik_reg.h, r600_reg.h, r500_reg.h) */
#define AVIVO_D1VGA_CONTROL              0x0330
#define AVIVO_D2VGA_CONTROL              0x0338
#define EVERGREEN_D3VGA_CONTROL          0x03e0
#define EVERGREEN_D4VGA_CONTROL          0x03e4
#define EVERGREEN_D5VGA_CONTROL          0x03e8
#define EVERGREEN_D6VGA_CONTROL          0x03ec
#define R600_BIOS_6_SCRATCH              0x173c
#define EVERGREEN_DC_GPIO_HPD_A          0x64b4
#define SI_DC_GPIO_HPD_A                 0x65b4
#define DC_HPD1_INT_STATUS               0x601c     /* HPDn: + (n-1) * 0xc */
#define   DC_HPDx_SENSE                  (1u << 1)
#define DC_HPD1_CONTROL                  0x6024
#define   DC_HPDx_EN                     (1u << 28)

/* radeon_mode.h PLL flags */
#define RADEON_PLL_USE_REF_DIV           (1 << 2)
#define RADEON_PLL_PREFER_LOW_REF_DIV    (1 << 4)
#define RADEON_PLL_PREFER_HIGH_FB_DIV    (1 << 7)
#define RADEON_PLL_USE_FRAC_FB_DIV       (1 << 10)
#define RADEON_PLL_USE_POST_DIV          (1 << 12)
#define RADEON_PLL_IS_LCD                (1 << 13)
#define RADEON_PLL_PREFER_MINM_OVER_MAXP (1 << 14)

/* Linux enum radeon_hpd_id */
#define HPD_NONE 0xff

/* DisplayPort (include/drm/display/drm_dp.h) */
#define DP_DPCD_REV                      0x000
#define DP_MAX_LINK_RATE                 0x001
#define DP_MAX_LANE_COUNT                0x002
#define   DP_MAX_LANE_COUNT_MASK         0x1f
#define   DP_TPS3_SUPPORTED              (1 << 6)
#define   DP_ENHANCED_FRAME_CAP          (1 << 7)
#define DP_TRAINING_AUX_RD_INTERVAL      0x00e
#define DP_RECEIVER_CAP_SIZE             0xf
#define DP_LINK_BW_SET                   0x100
#define DP_LANE_COUNT_SET                0x101
#define   DP_LANE_COUNT_ENHANCED_FRAME_EN (1 << 7)
#define DP_TRAINING_PATTERN_SET          0x102
#define   DP_TRAINING_PATTERN_DISABLE    0
#define   DP_TRAINING_PATTERN_1          1
#define   DP_TRAINING_PATTERN_2          2
#define   DP_TRAINING_PATTERN_3          3
#define DP_TRAINING_LANE0_SET            0x103
#define   DP_TRAIN_VOLTAGE_SWING_MASK    0x3
#define   DP_TRAIN_MAX_SWING_REACHED     (1 << 2)
#define   DP_TRAIN_PRE_EMPHASIS_MASK     (3 << 3)
#define   DP_TRAIN_PRE_EMPHASIS_SHIFT    3
#define   DP_TRAIN_MAX_PRE_EMPHASIS_REACHED (1 << 5)
#define DP_DOWNSPREAD_CTRL               0x107
#define   DP_SPREAD_AMP_0_5              (1 << 4)
#define DP_EDP_CONFIGURATION_SET         0x10a
#define DP_LANE0_1_STATUS                0x202
#define   DP_LANE_CR_DONE                (1 << 0)
#define   DP_LANE_CHANNEL_EQ_DONE        (1 << 1)
#define   DP_LANE_SYMBOL_LOCKED          (1 << 2)
#define   DP_INTERLANE_ALIGN_DONE        (1 << 0)
#define DP_LINK_STATUS_SIZE              6
#define DP_SET_POWER                     0x600
#define   DP_SET_POWER_D0                0x1
#define   DP_SET_POWER_D3                0x2
#define DP_AUX_I2C_WRITE                 0x0
#define DP_AUX_I2C_READ                  0x1
#define DP_AUX_I2C_MOT                   0x4
#define DP_AUX_NATIVE_WRITE              0x8
#define DP_AUX_NATIVE_READ               0x9
#define DP_AUX_NATIVE_REPLY_MASK         (0x3 << 0)
#define DP_AUX_NATIVE_REPLY_ACK          (0x0 << 0)
#define DP_AUX_NATIVE_REPLY_DEFER        (0x2 << 0)
#define DP_AUX_I2C_REPLY_MASK            (0x3 << 2)
#define DP_AUX_I2C_REPLY_ACK             (0x0 << 2)
#define DP_AUX_I2C_REPLY_DEFER           (0x2 << 2)

#define DDC_ADDR 0x50

/* ---------------------------------------------------------------------
 * State
 * --------------------------------------------------------------------- */
struct kms_i2c {                /* Linux struct radeon_i2c_bus_rec */
    BOOL   valid;
    BOOL   hw_capable;
    uint8  i2c_id;
    uint8  hpd;
    uint32 mask_clk_reg, mask_data_reg, a_clk_reg, a_data_reg;
    uint32 en_clk_reg, en_data_reg, y_clk_reg, y_data_reg;
    uint32 mask_clk_mask, mask_data_mask, a_clk_mask, a_data_mask;
    uint32 en_clk_mask, en_data_mask, y_clk_mask, y_data_mask;
};

enum kms_ctype { KC_UNKNOWN, KC_DVII, KC_DVID, KC_VGA, KC_HDMIA, KC_HDMIB,
                 KC_DP, KC_EDP, KC_LVDS, KC_TV };
static const char *const kc_name[] = { "?", "DVI-I", "DVI-D", "VGA", "HDMI-A",
                                       "HDMI-B", "DisplayPort", "eDP", "LVDS", "TV" };

struct kms_encoder {
    uint16 enc_enum;            /* object id incl. type and enum          */
    uint8  id;                  /* ENCODER_OBJECT_ID_*                     */
    uint16 devices;             /* ATOM_DEVICE_*_SUPPORT                   */
    uint16 caps;                /* ATOM_ENCODER_CAP_RECORD                 */
    BOOL   linkb;
    int    dig_encoder;         /* -1 = none                               */
};

#define KMS_MAX_ENC   10
#define KMS_MAX_CON   8
#define KMS_CON_ENC   4

struct kms_connector {
    uint16 conn_id;             /* full object id                          */
    uint8  obj_id;              /* CONNECTOR_OBJECT_ID_*                   */
    enum kms_ctype type;
    uint16 devices;
    struct kms_i2c ddc;
    uint8  hpd;                 /* 0..5, HPD_NONE                          */
    int    enc[KMS_CON_ENC];
    int    n_enc;
    BOOL   router;              /* DDC/clock-data router: not supported    */
    /* RadeonInfo snapshot, populated by the read-only connector scan. */
    BOOL   detected, edid_valid, digital, is_hdmi;
    uint8  edid_blocks;
    uint16 manufacturer, product;
    uint32 max_clock;
    char   monitor[32];
};

struct kms_pll {                /* Linux struct radeon_pll (used fields)   */
    uint32 reference_freq, reference_div, post_div;
    uint32 pll_in_min, pll_in_max, pll_out_min, pll_out_max;
    uint32 lcd_pll_out_min, lcd_pll_out_max;
    uint32 min_ref_div, max_ref_div, min_post_div, max_post_div;
    uint32 min_feedback_div, max_feedback_div;
    uint32 flags;
};

struct kms_state {
    struct RadeonState  *rs;
    struct atom_context *ctx;
    BOOL                 ok;

    struct kms_encoder   enc[KMS_MAX_ENC];
    int                  n_enc;
    struct kms_connector con[KMS_MAX_CON];
    int                  n_con;

    struct kms_pll       p1pll, p2pll, dcpll;
    uint32               dp_extclk, default_dispclk, max_pixel_clock; /* 10 kHz */

    /* the output in use */
    int                  ci, ei;            /* connector, encoder index  */
    BOOL                 digital;
    uint16               active_device;
    BOOL                 is_hdmi;           /* monitor: HDMI VSDB in EDID */
    BOOL                 has_audio;         /* 0.62: monitor reports audio */
    uint32               vco_freq;          /* 0.62: 10 kHz, DP audio DTO  */
    int                  audio_pin;         /* 0.62: AZ pin in use, -1 none */
    int                  dp_sink_type;      /* CONNECTOR_OBJECT_ID_*      */
    uint8                dpcd[DP_RECEIVER_CAP_SIZE];
    uint32               dp_clock;          /* kHz                        */
    uint32               dp_lane_count;
    int                  panel_mode;
    uint8                edid[256];
    int                  edid_blocks;
    uint32               max_clock;         /* kHz, monitor/link limit    */

    /* the CRTC */
    int                  crtc_id;
    int                  pll_id;
    uint32               pll_flags, pll_reference_div, pll_post_div;
    uint32               adjusted_clock;
    int                  bpc;
    uint32               pixel_clock;       /* encoder pixel clock, kHz  */
    BOOL                 hw_inited;

    struct radeon_mode   modes[RADEON_KMS_MAX_MODES];
    int                  n_modes;
};
static struct kms_state K;
static struct kms_state kms_previous;
static BOOL kms_switch_pending;

/* Runs a command table.  Linux ignores the result; here a table that is
 * present but fails (atom.c: bad opcode, 5 s loop) marks the mode set as
 * failed.  A table the VBIOS does not have is skipped, as in Linux, where
 * atom_execute_table() then returns an error nobody looks at. */
static BOOL g_atom_failed;

void radeon_kms_forget(void)
{
    memset(&K, 0, sizeof(K));
    memset(&kms_previous, 0, sizeof(kms_previous));
    kms_switch_pending = FALSE;
    g_atom_failed = FALSE;
}
static void exec_table(int index, void *args, int size)
{
    uint8 frev, crev;
    if (!atom_parse_cmd_header(K.ctx, index, &frev, &crev))
        return;
    if (atom_execute_table(K.ctx, index, (uint32_t *)args, size) != 0) {
        DRAD("kms: ATOM command table %d failed", index);
        g_atom_failed = TRUE;
    }
}

/* Parameter space as Linux passes it, padded: atom.c bounds-checks PS
 * indices (dwords) against the size in bytes, so a table may read past a
 * small argument struct. */
#define ARGS_PAD  uint32_t pad_[16]

/* ---------------------------------------------------------------------
 * Object table: Linux radeon_get_atom_connector_info_from_object_table()
 * and helpers (radeon_atombios.c), without IGP, CV, router support.
 * --------------------------------------------------------------------- */
static const enum kms_ctype object_connector_convert[] = {
    KC_UNKNOWN, KC_DVII, KC_DVII, KC_DVID, KC_DVID, KC_VGA, KC_TV, KC_TV,
    KC_UNKNOWN, KC_UNKNOWN, KC_TV, KC_UNKNOWN, KC_HDMIA, KC_HDMIB, KC_LVDS,
    KC_TV, KC_UNKNOWN, KC_UNKNOWN, KC_UNKNOWN, KC_DP, KC_EDP, KC_UNKNOWN
};

static struct kms_i2c lookup_i2c_gpio(uint8 id)
{
    struct kms_i2c i2c;
    uint16 data_offset, size;
    int index = GetIndexIntoMasterTable(DATA, GPIO_I2C_Info);

    memset(&i2c, 0, sizeof(i2c));
    if (!atom_parse_data_header(K.ctx, index, &size, NULL, NULL, &data_offset))
        return i2c;
    if (size < sizeof(ATOM_COMMON_TABLE_HEADER))
        return i2c;
    int num = (size - sizeof(ATOM_COMMON_TABLE_HEADER)) / sizeof(ATOM_GPIO_I2C_ASSIGMENT);
    if (num > 16) num = 16;                             /* RADEON_MAX_I2C_BUS */
    struct _ATOM_GPIO_I2C_INFO *info =
        (struct _ATOM_GPIO_I2C_INFO *)((u8 *)K.ctx->bios + data_offset);

    for (int i = 0; i < num; i++) {
        ATOM_GPIO_I2C_ASSIGMENT g = info->asGPIO_Info[i];   /* copy: quirks below */

        /* radeon_lookup_i2c_gpio_quirks(): bad entry on some evergreen boards */
        if (IS_DCE4 && i == 7 && le16_to_cpu(g.usClkMaskRegisterIndex) == 0x1936 &&
            g.sucI2cId.ucAccess == 0) {
            g.sucI2cId.ucAccess = 0x97;
            g.ucDataMaskShift = 8;
            g.ucDataEnShift = 8;
            g.ucDataY_Shift = 8;
            g.ucDataA_Shift = 8;
        }
        if (g.sucI2cId.ucAccess != id)
            continue;

        i2c.mask_clk_reg  = le16_to_cpu(g.usClkMaskRegisterIndex) * 4;
        i2c.mask_data_reg = le16_to_cpu(g.usDataMaskRegisterIndex) * 4;
        i2c.en_clk_reg    = le16_to_cpu(g.usClkEnRegisterIndex) * 4;
        i2c.en_data_reg   = le16_to_cpu(g.usDataEnRegisterIndex) * 4;
        i2c.y_clk_reg     = le16_to_cpu(g.usClkY_RegisterIndex) * 4;
        i2c.y_data_reg    = le16_to_cpu(g.usDataY_RegisterIndex) * 4;
        i2c.a_clk_reg     = le16_to_cpu(g.usClkA_RegisterIndex) * 4;
        i2c.a_data_reg    = le16_to_cpu(g.usDataA_RegisterIndex) * 4;
        i2c.mask_clk_mask  = 1u << g.ucClkMaskShift;
        i2c.mask_data_mask = 1u << g.ucDataMaskShift;
        i2c.en_clk_mask    = 1u << g.ucClkEnShift;
        i2c.en_data_mask   = 1u << g.ucDataEnShift;
        i2c.y_clk_mask     = 1u << g.ucClkY_Shift;
        i2c.y_data_mask    = 1u << g.ucDataY_Shift;
        i2c.a_clk_mask     = 1u << g.ucClkA_Shift;
        i2c.a_data_mask    = 1u << g.ucDataA_Shift;
        i2c.hw_capable     = (g.sucI2cId.ucAccess & 0x80) ? TRUE : FALSE; /* bfHW_Capable */
        i2c.i2c_id         = g.sucI2cId.ucAccess;
        i2c.valid          = i2c.mask_clk_reg ? TRUE : FALSE;
        break;
    }
    return i2c;
}

/* radeon_atombios_lookup_gpio() + radeon_atom_get_hpd_info_from_gpio() */
static uint8 lookup_hpd(uint8 gpio_id)
{
    uint16 data_offset, size;
    int index = GetIndexIntoMasterTable(DATA, GPIO_Pin_LUT);

    if (!atom_parse_data_header(K.ctx, index, &size, NULL, NULL, &data_offset))
        return HPD_NONE;
    if (size < sizeof(ATOM_COMMON_TABLE_HEADER))
        return HPD_NONE;
    int num = (size - sizeof(ATOM_COMMON_TABLE_HEADER)) / sizeof(ATOM_GPIO_PIN_ASSIGNMENT);
    struct _ATOM_GPIO_PIN_LUT *info =
        (struct _ATOM_GPIO_PIN_LUT *)((u8 *)K.ctx->bios + data_offset);
    uint32 hpd_reg = IS_DCE6 ? SI_DC_GPIO_HPD_A : EVERGREEN_DC_GPIO_HPD_A;

    for (int i = 0; i < num; i++) {
        ATOM_GPIO_PIN_ASSIGNMENT *pin = &info->asGPIO_Pin[i];
        if (pin->ucGPIO_ID != gpio_id)
            continue;
        if ((uint32)le16_to_cpu(pin->usGpioPin_AIndex) * 4 != hpd_reg)
            return HPD_NONE;
        switch (1u << pin->ucGpioPinBitShift) {
        case 1u << 0:  return 0;
        case 1u << 8:  return 1;
        case 1u << 16: return 2;
        case 1u << 24: return 3;
        case 1u << 26: return 4;
        case 1u << 28: return 5;
        default:       return HPD_NONE;
        }
    }
    return HPD_NONE;
}

/* radeon_add_atom_encoder() + radeon_atombios_set_dig_info() */
static int add_encoder(uint16 enc_enum, uint16 devices, uint16 caps)
{
    for (int i = 0; i < K.n_enc; i++)
        if (K.enc[i].enc_enum == enc_enum) {
            K.enc[i].devices |= devices;
            return i;
        }
    if (K.n_enc >= KMS_MAX_ENC)
        return -1;
    struct kms_encoder *e = &K.enc[K.n_enc];
    memset(e, 0, sizeof(*e));
    e->enc_enum    = enc_enum;
    e->id          = (enc_enum & OBJECT_ID_MASK) >> OBJECT_ID_SHIFT;
    e->devices     = devices;
    e->caps        = caps;
    e->dig_encoder = -1;
    e->linkb       = ((enc_enum & ENUM_ID_MASK) >> ENUM_ID_SHIFT) == 2;
    return K.n_enc++;
}

static void link_encoder(struct kms_connector *c, int ei)
{
    if (ei < 0) return;
    for (int i = 0; i < c->n_enc; i++)
        if (c->enc[i] == ei) return;
    if (c->n_enc < KMS_CON_ENC)
        c->enc[c->n_enc++] = ei;
}

static BOOL parse_object_table(void)
{
    uint16 size, data_offset;
    uint8 frev, crev;
    int index = GetIndexIntoMasterTable(DATA, Object_Header);

    if (!atom_parse_data_header(K.ctx, index, &size, &frev, &crev, &data_offset))
        return FALSE;
    if (crev < 2)
        return FALSE;

    u8 *base = (u8 *)K.ctx->bios + data_offset;
    ATOM_OBJECT_HEADER *obj_header = (ATOM_OBJECT_HEADER *)base;
    ATOM_DISPLAY_OBJECT_PATH_TABLE *path_obj = (ATOM_DISPLAY_OBJECT_PATH_TABLE *)
        (base + le16_to_cpu(obj_header->usDisplayPathTableOffset));
    ATOM_CONNECTOR_OBJECT_TABLE *con_obj = (ATOM_CONNECTOR_OBJECT_TABLE *)
        (base + le16_to_cpu(obj_header->usConnectorObjectTableOffset));
    ATOM_ENCODER_OBJECT_TABLE *enc_obj = (ATOM_ENCODER_OBJECT_TABLE *)
        (base + le16_to_cpu(obj_header->usEncoderObjectTableOffset));
    uint16 device_support = le16_to_cpu(obj_header->usDeviceSupport);

    int path_size = 0;
    for (int i = 0; i < path_obj->ucNumOfDispPath; i++) {
        ATOM_DISPLAY_OBJECT_PATH *path =
            (ATOM_DISPLAY_OBJECT_PATH *)((u8 *)path_obj->asDispPath + path_size);
        path_size += le16_to_cpu(path->usSize);
        uint16 tag     = le16_to_cpu(path->usDeviceTag);
        uint16 conn_id = le16_to_cpu(path->usConnObjectId);

        if (!(device_support & tag))
            continue;
        if (tag == ATOM_DEVICE_CV_SUPPORT)
            continue;
        uint8 con_obj_id = (conn_id & OBJECT_ID_MASK) >> OBJECT_ID_SHIFT;
        enum kms_ctype type = con_obj_id < sizeof(object_connector_convert) /
                                           sizeof(object_connector_convert[0])
                            ? object_connector_convert[con_obj_id] : KC_UNKNOWN;
        if (type == KC_UNKNOWN)
            continue;

        /* find or add the connector (radeon_add_atom_connector merges
         * paths with the same connector id, e.g. DVI-I: DFP + CRT) */
        struct kms_connector *c = NULL;
        for (int k = 0; k < K.n_con; k++)
            if (K.con[k].conn_id == conn_id) { c = &K.con[k]; break; }
        BOOL new_con = (c == NULL);
        if (new_con) {
            if (K.n_con >= KMS_MAX_CON) continue;
            c = &K.con[K.n_con];
            memset(c, 0, sizeof(*c));
            c->conn_id = conn_id;
            c->obj_id  = con_obj_id;
            c->type    = type;
            c->hpd     = HPD_NONE;
        }
        c->devices |= tag;

        int n_obj = (le16_to_cpu(path->usSize) - 8) / 2;
        for (int j = 0; j < n_obj; j++) {
            uint16 gid = le16_to_cpu(path->usGraphicObjIds[j]);
            uint8 gtype = (gid & OBJECT_TYPE_MASK) >> OBJECT_TYPE_SHIFT;
            if (gtype == GRAPH_OBJECT_TYPE_ROUTER) {
                c->router = TRUE;
                continue;
            }
            if (gtype != GRAPH_OBJECT_TYPE_ENCODER)
                continue;
            for (int k = 0; k < enc_obj->ucNumberOfObjects; k++) {
                if (le16_to_cpu(enc_obj->asObjects[k].usObjectID) != gid)
                    continue;
                ATOM_COMMON_RECORD_HEADER *rec = (ATOM_COMMON_RECORD_HEADER *)
                    (base + le16_to_cpu(enc_obj->asObjects[k].usRecordOffset));
                uint16 caps = 0;
                while (rec->ucRecordSize > 0 && rec->ucRecordType > 0 &&
                       rec->ucRecordType <= ATOM_MAX_OBJECT_RECORD_NUMBER) {
                    if (rec->ucRecordType == ATOM_ENCODER_CAP_RECORD_TYPE)
                        caps = le16_to_cpu(((ATOM_ENCODER_CAP_RECORD *)rec)->usEncoderCap);
                    rec = (ATOM_COMMON_RECORD_HEADER *)((u8 *)rec + rec->ucRecordSize);
                }
                link_encoder(c, add_encoder(gid, tag, caps));
            }
        }

        /* DDC and HPD from the connector object's records */
        if (new_con && !(tag & (ATOM_DEVICE_TV_SUPPORT | ATOM_DEVICE_CV_SUPPORT))) {
            for (int j = 0; j < con_obj->ucNumberOfObjects; j++) {
                if (le16_to_cpu(con_obj->asObjects[j].usObjectID) != conn_id)
                    continue;
                ATOM_COMMON_RECORD_HEADER *rec = (ATOM_COMMON_RECORD_HEADER *)
                    (base + le16_to_cpu(con_obj->asObjects[j].usRecordOffset));
                while (rec->ucRecordSize > 0 && rec->ucRecordType > 0 &&
                       rec->ucRecordType <= ATOM_MAX_OBJECT_RECORD_NUMBER) {
                    if (rec->ucRecordType == ATOM_I2C_RECORD_TYPE) {
                        ATOM_I2C_RECORD *ir = (ATOM_I2C_RECORD *)rec;
                        c->ddc = lookup_i2c_gpio(
                            ((ATOM_I2C_ID_CONFIG_ACCESS *)&ir->sucI2cId)->ucAccess);
                    } else if (rec->ucRecordType == ATOM_HPD_INT_RECORD_TYPE) {
                        ATOM_HPD_INT_RECORD *hr = (ATOM_HPD_INT_RECORD *)rec;
                        c->hpd = lookup_hpd(hr->ucHPDIntGPIOID);
                    }
                    rec = (ATOM_COMMON_RECORD_HEADER *)((u8 *)rec + rec->ucRecordSize);
                }
                break;
            }
        }
        c->ddc.hpd = c->hpd;    /* needed for aux chan transactions */
        if (new_con)
            K.n_con++;
    }
    return K.n_con > 0;
}

/* radeon_atom_get_clock_info() + radeon_clocks.c limits (AVIVO+) */
union firmware_info {
    ATOM_FIRMWARE_INFO info;
    ATOM_FIRMWARE_INFO_V1_2 info_12;
    ATOM_FIRMWARE_INFO_V1_3 info_13;
    ATOM_FIRMWARE_INFO_V1_4 info_14;
    ATOM_FIRMWARE_INFO_V2_1 info_21;
    ATOM_FIRMWARE_INFO_V2_2 info_22;
};

static BOOL get_clock_info(void)
{
    uint16 data_offset;
    uint8 frev, crev;
    int index = GetIndexIntoMasterTable(DATA, FirmwareInfo);

    if (!atom_parse_data_header(K.ctx, index, NULL, &frev, &crev, &data_offset))
        return FALSE;
    union firmware_info *fw = (union firmware_info *)((u8 *)K.ctx->bios + data_offset);
    struct kms_pll *p1 = &K.p1pll;

    memset(p1, 0, sizeof(*p1));
    p1->reference_freq = le16_to_cpu(fw->info.usReferenceClock);
    if ((frev < 2) && (crev < 2))
        p1->pll_out_min = le16_to_cpu(fw->info.usMinPixelClockPLL_Output);
    else
        p1->pll_out_min = le32_to_cpu(fw->info_12.ulMinPixelClockPLL_Output);
    p1->pll_out_max = le32_to_cpu(fw->info.ulMaxPixelClockPLL_Output);
    if (((frev < 2) && (crev >= 4)) || (frev >= 2)) {
        p1->lcd_pll_out_min = le16_to_cpu(fw->info_14.usLcdMinPixelClockPLL_Output) * 100;
        if (p1->lcd_pll_out_min == 0) p1->lcd_pll_out_min = p1->pll_out_min;
        p1->lcd_pll_out_max = le16_to_cpu(fw->info_14.usLcdMaxPixelClockPLL_Output) * 100;
        if (p1->lcd_pll_out_max == 0) p1->lcd_pll_out_max = p1->pll_out_max;
    } else {
        p1->lcd_pll_out_min = p1->pll_out_min;
        p1->lcd_pll_out_max = p1->pll_out_max;
    }
    if (p1->pll_out_min == 0)
        p1->pll_out_min = 64800;
    p1->pll_in_min = le16_to_cpu(fw->info.usMinPixelClockPLL_Input);
    p1->pll_in_max = le16_to_cpu(fw->info.usMaxPixelClockPLL_Input);

    /* radeon_clocks.c, ASIC_IS_AVIVO */
    p1->min_post_div = 2;
    p1->max_post_div = 0x7f;
    p1->min_ref_div = 2;
    p1->max_ref_div = 0x3ff;
    p1->min_feedback_div = 4;
    p1->max_feedback_div = 0x7ff;
    K.p2pll = *p1;
    K.dcpll = *p1;
    K.dcpll.max_feedback_div = 0xfff;

    K.default_dispclk = le32_to_cpu(fw->info_21.ulDefaultDispEngineClkFreq);
    if (K.default_dispclk == 0)
        K.default_dispclk = IS_DCE5 && !IS_DCE6 ? 54000 : 60000;
    if (IS_DCE6 && K.default_dispclk < 53900)
        K.default_dispclk = 60000;
    K.dp_extclk = le16_to_cpu(fw->info_21.usUniphyDPModeExtClkFreq);
    K.max_pixel_clock = le16_to_cpu(fw->info.usMaxPixelClock);
    if (K.max_pixel_clock == 0)
        K.max_pixel_clock = 40000;
    /* 0.62: rdev->clock.vco_freq (DCE4.1 APUs are not in the ID table) */
    if (IS_DCE8)
        K.vco_freq = le32_to_cpu(fw->info_22.ulGPUPLL_OutputFreq);
    else
        K.vco_freq = K.default_dispclk;
    if (K.vco_freq == 0)
        K.vco_freq = 360000;            /* 3.6 GHz */
    return TRUE;
}

/* ---------------------------------------------------------------------
 * DDC over the GPIO pads: radeon_i2c.c pre_xfer/post_xfer/get_/set_
 * clock/data, with a small i2c-algo-bit style master (udelay 10 us,
 * clock stretching timeout 2.2 ms as Linux sets for radeon buses).
 * --------------------------------------------------------------------- */
static void i2c_pre(const struct kms_i2c *r)
{
    uint32 t;
    if (r->hw_capable) {            /* DCE3+: switch the pads to ddc mode */
        t = RREG32(r->mask_clk_reg) & ~(1u << 16);
        WREG32(r->mask_clk_reg, t);
    }
    WREG32(r->a_clk_reg,  RREG32(r->a_clk_reg)  & ~r->a_clk_mask);
    WREG32(r->a_data_reg, RREG32(r->a_data_reg) & ~r->a_data_mask);
    WREG32(r->en_clk_reg,  RREG32(r->en_clk_reg)  & ~r->en_clk_mask);
    WREG32(r->en_data_reg, RREG32(r->en_data_reg) & ~r->en_data_mask);
    WREG32(r->mask_clk_reg, RREG32(r->mask_clk_reg) | r->mask_clk_mask);
    (void)RREG32(r->mask_clk_reg);
    WREG32(r->mask_data_reg, RREG32(r->mask_data_reg) | r->mask_data_mask);
    (void)RREG32(r->mask_data_reg);
}

static void i2c_post(const struct kms_i2c *r)
{
    WREG32(r->mask_clk_reg, RREG32(r->mask_clk_reg) & ~r->mask_clk_mask);
    (void)RREG32(r->mask_clk_reg);
    WREG32(r->mask_data_reg, RREG32(r->mask_data_reg) & ~r->mask_data_mask);
    (void)RREG32(r->mask_data_reg);
}

static int  get_scl(const struct kms_i2c *r) { return (RREG32(r->y_clk_reg) & r->y_clk_mask) != 0; }
static int  get_sda(const struct kms_i2c *r) { return (RREG32(r->y_data_reg) & r->y_data_mask) != 0; }
static void set_scl(const struct kms_i2c *r, int v)
{
    uint32 t = RREG32(r->en_clk_reg) & ~r->en_clk_mask;
    WREG32(r->en_clk_reg, t | (v ? 0 : r->en_clk_mask));
}
static void set_sda(const struct kms_i2c *r, int v)
{
    uint32 t = RREG32(r->en_data_reg) & ~r->en_data_mask;
    WREG32(r->en_data_reg, t | (v ? 0 : r->en_data_mask));
}

#define I2C_UDELAY 10
static BOOL scl_high(const struct kms_i2c *r)
{
    set_scl(r, 1);
    for (int i = 0; i < 2200 / I2C_UDELAY; i++) {
        if (get_scl(r)) { udelay(I2C_UDELAY); return TRUE; }
        udelay(I2C_UDELAY);
    }
    return FALSE;
}
static void i2c_start(const struct kms_i2c *r)
{
    set_sda(r, 1); scl_high(r);
    set_sda(r, 0); udelay(I2C_UDELAY);
    set_scl(r, 0); udelay(I2C_UDELAY);
}
static void i2c_stop(const struct kms_i2c *r)
{
    set_sda(r, 0); udelay(I2C_UDELAY);
    scl_high(r);
    set_sda(r, 1); udelay(I2C_UDELAY);
}
static BOOL i2c_write_byte(const struct kms_i2c *r, uint8 b)
{
    for (int i = 7; i >= 0; i--) {
        set_sda(r, (b >> i) & 1); udelay(I2C_UDELAY / 2);
        if (!scl_high(r)) return FALSE;
        set_scl(r, 0); udelay(I2C_UDELAY / 2);
    }
    set_sda(r, 1); udelay(I2C_UDELAY / 2);
    if (!scl_high(r)) return FALSE;
    BOOL ack = !get_sda(r);
    set_scl(r, 0); udelay(I2C_UDELAY / 2);
    return ack;
}
static BOOL i2c_read_byte(const struct kms_i2c *r, uint8 *out, BOOL ack)
{
    uint8 b = 0;
    set_sda(r, 1);
    for (int i = 0; i < 8; i++) {
        udelay(I2C_UDELAY / 2);
        if (!scl_high(r)) return FALSE;
        b = (uint8)((b << 1) | get_sda(r));
        set_scl(r, 0);
    }
    set_sda(r, ack ? 0 : 1); udelay(I2C_UDELAY / 2);
    if (!scl_high(r)) return FALSE;
    set_scl(r, 0); udelay(I2C_UDELAY / 2);
    set_sda(r, 1);
    *out = b;
    return TRUE;
}

/* EDID block `block` (128 bytes) from address 0x50 over GPIO DDC */
static BOOL ddc_read_block(const struct kms_i2c *r, int block, uint8 *buf)
{
    BOOL ok = FALSE;
    i2c_pre(r);
    for (int tries = 0; tries < 3 && !ok; tries++) {
        i2c_start(r);
        if (!i2c_write_byte(r, DDC_ADDR << 1) ||
            !i2c_write_byte(r, (uint8)(block * 128))) {
            i2c_stop(r);
            continue;
        }
        i2c_start(r);                               /* repeated start */
        if (!i2c_write_byte(r, (DDC_ADDR << 1) | 1)) {
            i2c_stop(r);
            continue;
        }
        ok = TRUE;
        for (int i = 0; i < 128 && ok; i++)
            ok = i2c_read_byte(r, &buf[i], i < 127);
        i2c_stop(r);
    }
    i2c_post(r);
    return ok;
}

/* ---------------------------------------------------------------------
 * DP AUX channel through the ATOM table (atombios_dp.c)
 * --------------------------------------------------------------------- */
static void atom_copy_swap(u8 *dst, const u8 *src, u8 num_bytes, BOOL to_le)
{
    u32 src_tmp[5], dst_tmp[5];
    u8 align = (u8)((num_bytes + 3) & ~3);
    if (to_le) {
        memset(src_tmp, 0, sizeof(src_tmp));
        memcpy(src_tmp, src, num_bytes);
        for (int i = 0; i < align / 4; i++) dst_tmp[i] = cpu_to_le32(src_tmp[i]);
        memcpy(dst, dst_tmp, align);
    } else {
        memcpy(src_tmp, src, align);
        for (int i = 0; i < align / 4; i++) dst_tmp[i] = le32_to_cpu(src_tmp[i]);
        memcpy(dst, dst_tmp, num_bytes);
    }
}

union aux_channel_transaction {
    PROCESS_AUX_CHANNEL_TRANSACTION_PS_ALLOCATION v1;
    PROCESS_AUX_CHANNEL_TRANSACTION_PARAMETERS_V2 v2;
    ARGS_PAD;
};

/* radeon_process_aux_ch(): returns bytes received or -1 */
static int process_aux_ch(const struct kms_i2c *chan, u8 *send, int send_bytes,
                          u8 *recv, int recv_size, u8 delay, u8 *ack)
{
    union aux_channel_transaction args;
    int index = GetIndexIntoMasterTable(COMMAND, ProcessAuxChannelTransaction);

    if (!K.ctx->scratch)
        return -1;
    memset(&args, 0, sizeof(args));
    u8 *base = (u8 *)(K.ctx->scratch + 1);
    atom_copy_swap(base, send, (u8)send_bytes, TRUE);
    args.v1.lpAuxRequest = cpu_to_le16((u16)(0 + 4));
    args.v1.lpDataOut = cpu_to_le16((u16)(16 + 4));
    args.v1.ucDataOutLen = 0;
    args.v1.ucChannelID = chan->i2c_id;
    args.v1.ucDelay = delay / 10;
    if (IS_DCE4)
        args.v2.ucHPD_ID = chan->hpd;

    if (atom_execute_table_scratch_unlocked(K.ctx, index, (uint32_t *)&args, sizeof(args)) != 0)
        return -1;
    *ack = args.v1.ucReplyStatus;
    if (args.v1.ucReplyStatus == 1 || args.v1.ucReplyStatus == 2 ||
        args.v1.ucReplyStatus == 3)
        return -1;
    int recv_bytes = args.v1.ucDataOutLen;
    if (recv_bytes > recv_size)
        recv_bytes = recv_size;
    if (recv && recv_size)
        atom_copy_swap(recv, base + 16, (u8)recv_bytes, FALSE);
    return recv_bytes;
}

/* radeon_dp_aux_transfer_atom() + the retry loop of drm_dp_dpcd_access()
 * / drm_dp_i2c_do_msg() for AUX and I2C defers.  Returns the payload
 * size, -1 on error. */
static int aux_transfer(uint8 request, uint32 address, u8 *buffer, int size)
{
    const struct kms_i2c *chan = &K.con[K.ci].ddc;
    u8 tx_buf[20], ack = 0;
    int tx_size, ret = -1;

    if (size > 16) return -1;
    for (int retry = 0; retry < 32; retry++) {
        tx_buf[0] = address & 0xff;
        tx_buf[1] = (address >> 8) & 0xff;
        tx_buf[2] = (u8)((request << 4) | ((address >> 16) & 0xf));
        tx_buf[3] = size ? (u8)(size - 1) : 0;

        switch (request & ~DP_AUX_I2C_MOT) {
        case DP_AUX_NATIVE_WRITE:
        case DP_AUX_I2C_WRITE:
            if (size > 12) return -1;
            tx_size = 4 + size;
            tx_buf[3] |= (u8)((size == 0 ? 3 : tx_size) << 4);
            if (size) memcpy(tx_buf + 4, buffer, size);
            ret = process_aux_ch(chan, tx_buf, tx_size, NULL, 0, 0, &ack);
            if (ret >= 0) ret = size;
            break;
        case DP_AUX_NATIVE_READ:
        case DP_AUX_I2C_READ:
            tx_size = 4;
            tx_buf[3] |= (u8)((size == 0 ? 3 : tx_size) << 4);
            ret = process_aux_ch(chan, tx_buf, tx_size, buffer, size, 0, &ack);
            break;
        default:
            return -1;
        }
        if (ret < 0)
            return -1;
        u8 reply = ack >> 4;
        if ((reply & DP_AUX_NATIVE_REPLY_MASK) == DP_AUX_NATIVE_REPLY_DEFER ||
            ((request & DP_AUX_NATIVE_WRITE) == 0 &&
             (reply & DP_AUX_I2C_REPLY_MASK) == DP_AUX_I2C_REPLY_DEFER)) {
            udelay(500);
            continue;
        }
        if ((reply & DP_AUX_NATIVE_REPLY_MASK) != DP_AUX_NATIVE_REPLY_ACK)
            return -1;
        if ((request & DP_AUX_NATIVE_WRITE) == 0 &&
            (reply & DP_AUX_I2C_REPLY_MASK) != DP_AUX_I2C_REPLY_ACK)
            return -1;
        return ret;
    }
    return -1;
}

static int dpcd_read(uint32 addr, u8 *buf, int size)
{
    int done = 0;
    while (done < size) {
        int n = size - done > 16 ? 16 : size - done;
        int r = aux_transfer(DP_AUX_NATIVE_READ, addr + done, buf + done, n);
        if (r <= 0) return done ? done : -1;
        done += r;
    }
    return done;
}
static int dpcd_write(uint32 addr, const u8 *buf, int size)
{
    u8 tmp[12];
    if (size > 12) return -1;
    memcpy(tmp, buf, size);
    return aux_transfer(DP_AUX_NATIVE_WRITE, addr, tmp, size);
}
static int dpcd_writeb(uint32 addr, u8 v) { return dpcd_write(addr, &v, 1); }

/* EDID over I2C-over-AUX (drm_dp_i2c_xfer: MOT on all but the last) */
static BOOL aux_read_edid_block(int block, uint8 *buf)
{
    u8 off = (u8)(block * 128);
    if (aux_transfer(DP_AUX_I2C_WRITE | DP_AUX_I2C_MOT, DDC_ADDR, &off, 1) != 1)
        return FALSE;
    for (int i = 0; i < 128; i += 16)
        if (aux_transfer(DP_AUX_I2C_READ | DP_AUX_I2C_MOT, DDC_ADDR, buf + i, 16) != 16) {
            aux_transfer(DP_AUX_I2C_READ, DDC_ADDR, NULL, 0);
            return FALSE;
        }
    aux_transfer(DP_AUX_I2C_READ, DDC_ADDR, NULL, 0);       /* stop */
    return TRUE;
}

/* radeon_dp_encoder_service() */
static u8 dp_encoder_service(int action, int dp_clock, u8 ucconfig, u8 lane_num)
{
    union { DP_ENCODER_SERVICE_PARAMETERS p; ARGS_PAD; } args;
    int index = GetIndexIntoMasterTable(COMMAND, DPEncoderService);

    memset(&args, 0, sizeof(args));
    args.p.ucLinkClock = cpu_to_le16((u16)(dp_clock / 10));
    args.p.ucConfig = ucconfig;
    args.p.ucAction = (u8)action;
    args.p.ucLaneNum = lane_num;
    args.p.ucStatus = 0;
    exec_table(index, &args, sizeof(args));
    return args.p.ucStatus;
}

/* ---------------------------------------------------------------------
 * EDID
 * --------------------------------------------------------------------- */
static BOOL edid_block_ok(const uint8 *b, BOOL base)
{
    static const uint8 hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    uint8 sum = 0;
    if (base && memcmp(b, hdr, 8) != 0) return FALSE;
    for (int i = 0; i < 128; i++) sum += b[i];
    return sum == 0;
}

static BOOL read_edid_for(int ci, BOOL use_aux)
{
    const struct kms_connector *c = &K.con[ci];
    int saved = K.ci;
    BOOL ok;

    K.ci = ci;          /* aux_transfer() uses K.ci */
    ok = use_aux ? aux_read_edid_block(0, K.edid)
                 : (c->ddc.valid && ddc_read_block(&c->ddc, 0, K.edid));
    if (ok && !edid_block_ok(K.edid, TRUE)) {
        DRAD("kms: %s: EDID checksum/header bad", kc_name[c->type]);
        ok = FALSE;
    }
    K.edid_blocks = 0;
    if (ok) {
        K.edid_blocks = 1;
        if (K.edid[126] >= 1) {
            BOOL e = use_aux ? aux_read_edid_block(1, K.edid + 128)
                             : ddc_read_block(&c->ddc, 1, K.edid + 128);
            if (e && edid_block_ok(K.edid + 128, FALSE))
                K.edid_blocks = 2;
        }
    }
    if (!ok) K.ci = saved;
    return ok;
}

/* drm_detect_hdmi_monitor(): CEA block with the HDMI VSDB (OUI 000C03) */
static BOOL edid_is_hdmi(void)
{
    if (K.edid_blocks < 2) return FALSE;
    const uint8 *e = K.edid + 128;
    if (e[0] != 0x02) return FALSE;
    int d = e[2];
    if (d < 4 || d > 127) return FALSE;
    for (int i = 4; i < d; ) {
        int tag = e[i] >> 5, len = e[i] & 0x1f;
        if (i + len >= d) break;
        if (tag == 3 && len >= 3 && e[i + 1] == 0x03 && e[i + 2] == 0x0c && e[i + 3] == 0x00)
            return TRUE;
        i += len + 1;
    }
    return FALSE;
}

/* 0.62: audio capabilities of the monitor from the CEA extension block,
 * read only, for the log (and later the ELD of HDMI audio).  The parsing
 * follows Linux drm_edid.c: basic audio (cea byte 3 bit 6,
 * drm_detect_monitor_audio), Short Audio Descriptors of the audio data
 * block (tag 1, drm_edid_to_sad), speaker allocation (tag 4,
 * drm_edid_to_speaker_allocation), latency fields of the HDMI VSDB
 * (drm_parse_hdmi_vsdb_audio).  Nothing is written to the card. */
static const char *const sad_fmt[16] = {
    "reserved", "LPCM", "AC-3", "MPEG-1", "MP3", "MPEG-2", "AAC-LC", "DTS",
    "ATRAC", "DSD", "E-AC-3", "DTS-HD", "Dolby TrueHD (MAT)", "DST", "WMA Pro", "extended"
};

static void edid_audio_log(void)
{
    const uint8 *e;
    int d, i, n_sad = 0;
    BOOL spk = FALSE, lat = FALSE;

    if (!K.digital) {
        DRAD("kms: audio: analog output -- no audio over this connector");
        return;
    }
    if (K.edid_blocks < 2 || K.edid[128] != 0x02) {
        DRAD("kms: audio: no CEA extension block in the EDID -- the monitor reports no audio");
        return;
    }
    e = K.edid + 128;
    d = e[2];
    DRAD("kms: audio: CEA block revision %u, basic audio %s%s", (unsigned)e[1],
         (e[3] & 0x40) ? "yes (2-channel LPCM)" : "no",
         K.is_hdmi ? ", HDMI monitor (audio possible over this connector)"
                   : ", no HDMI VSDB (DVI sink: no audio over the cable)");
    if (d < 4 || d > 127)
        return;
    for (i = 4; i < d; ) {
        int tag = e[i] >> 5, len = e[i] & 0x1f;
        const uint8 *p = e + i + 1;
        if (i + len >= d)
            break;
        if (tag == 1) {                                 /* audio data block */
            for (int k = 0; k + 2 < len; k += 3) {
                unsigned fmt = (p[k] >> 3) & 0x0f, ch = (p[k] & 0x07) + 1;
                unsigned r = p[k + 1];
                n_sad++;
                if (fmt == 1)
                    DRAD("kms: audio:   SAD %d: %s, up to %u channels, rates%s%s%s%s%s%s%s kHz,%s%s%s bit",
                         n_sad, sad_fmt[fmt], ch,
                         (r & 0x01) ? " 32" : "", (r & 0x02) ? " 44.1" : "", (r & 0x04) ? " 48" : "",
                         (r & 0x08) ? " 88.2" : "", (r & 0x10) ? " 96" : "",
                         (r & 0x20) ? " 176.4" : "", (r & 0x40) ? " 192" : "",
                         (p[k + 2] & 1) ? " 16" : "", (p[k + 2] & 2) ? " 20" : "",
                         (p[k + 2] & 4) ? " 24" : "");
                else if (fmt >= 2 && fmt <= 8)          /* byte 3: max bit rate / 8 kbit/s */
                    DRAD("kms: audio:   SAD %d: %s, up to %u channels, rates%s%s%s%s%s%s%s kHz, max %u kbit/s",
                         n_sad, sad_fmt[fmt], ch,
                         (r & 0x01) ? " 32" : "", (r & 0x02) ? " 44.1" : "", (r & 0x04) ? " 48" : "",
                         (r & 0x08) ? " 88.2" : "", (r & 0x10) ? " 96" : "",
                         (r & 0x20) ? " 176.4" : "", (r & 0x40) ? " 192" : "",
                         (unsigned)p[k + 2] * 8);
                else
                    DRAD("kms: audio:   SAD %d: %s, up to %u channels, rates%s%s%s%s%s%s%s kHz, byte 3 = 0x%02x",
                         n_sad, sad_fmt[fmt], ch,
                         (r & 0x01) ? " 32" : "", (r & 0x02) ? " 44.1" : "", (r & 0x04) ? " 48" : "",
                         (r & 0x08) ? " 88.2" : "", (r & 0x10) ? " 96" : "",
                         (r & 0x20) ? " 176.4" : "", (r & 0x40) ? " 192" : "",
                         (unsigned)p[k + 2]);
            }
        } else if (tag == 4 && len >= 1) {             /* speaker allocation */
            unsigned a = p[0], b = len >= 2 ? p[1] : 0;
            spk = TRUE;
            DRAD("kms: audio:   speakers:%s%s%s%s%s%s%s%s%s%s%s",
                 (a & 0x01) ? " FL/FR" : "", (a & 0x02) ? " LFE" : "", (a & 0x04) ? " FC" : "",
                 (a & 0x08) ? " RL/RR" : "", (a & 0x10) ? " RC" : "", (a & 0x20) ? " FLC/FRC" : "",
                 (a & 0x40) ? " RLC/RRC" : "", (a & 0x80) ? " FLW/FRW" : "",
                 (b & 0x01) ? " FLH/FRH" : "", (b & 0x02) ? " TC" : "", (b & 0x04) ? " FCH" : "");
        } else if (tag == 3 && len >= 8 && p[0] == 0x03 && p[1] == 0x0c && p[2] == 0x00) {
            /* HDMI VSDB: physical address, flags, max TMDS, latency */
            DRAD("kms: audio:   HDMI VSDB: physical address %u.%u.%u.%u%s",
                 (unsigned)(p[3] >> 4), (unsigned)(p[3] & 15), (unsigned)(p[4] >> 4),
                 (unsigned)(p[4] & 15), (p[5] & 0x80) ? ", supports AI (ACP/ISRC packets)" : "");
            if (len >= 10 && (p[7] & 0x80)) {
                unsigned v = p[8], au = p[9];
                lat = TRUE;
                DRAD("kms: audio:   latency: video %u, audio %u (value v means (v - 1) x 2 ms; 0 unknown, 255 not supported)",
                     v, au);
                if (v && v != 255 && au && au != 255)
                    DRAD("kms: audio:   latency in ms: video %u, audio %u", (v - 1) * 2, (au - 1) * 2);
            }
        }
        i += len + 1;
    }
    DRAD("kms: audio: %d short audio descriptor(s)%s%s", n_sad,
         spk ? "" : ", no speaker allocation block",
         lat ? "" : ", no latency fields");
}

/* ---------------------------------------------------------------------
 * Modes
 * --------------------------------------------------------------------- */
static uint32 mode_refresh_mhz(const struct radeon_mode *m)
{
    uint64 n = (uint64)m->clock * 1000000ULL;
    uint32 d = (uint32)m->htotal * m->vtotal;
    return d ? (uint32)(n / d) : 0;
}

/* EDID detailed timing descriptor (drm_mode_detailed) */
static BOOL dtd_to_mode(const uint8 *d, struct radeon_mode *m)
{
    uint32 clk = (uint32)(d[0] | (d[1] << 8)) * 10;     /* kHz */
    if (clk == 0) return FALSE;
    uint32 ha = d[2] | ((d[4] & 0xf0) << 4);
    uint32 hb = d[3] | ((d[4] & 0x0f) << 8);
    uint32 va = d[5] | ((d[7] & 0xf0) << 4);
    uint32 vb = d[6] | ((d[7] & 0x0f) << 8);
    uint32 hso = d[8] | ((d[11] & 0xc0) << 2);
    uint32 hsw = d[9] | ((d[11] & 0x30) << 4);
    uint32 vso = (d[10] >> 4) | ((d[11] & 0x0c) << 2);
    uint32 vsw = (d[10] & 0x0f) | ((d[11] & 0x03) << 4);
    if (ha == 0 || va == 0 || hsw == 0 || vsw == 0) return FALSE;
    if (d[17] & 0x80) return FALSE;                     /* interlaced: skipped */
    memset(m, 0, sizeof(*m));
    m->clock = clk;
    m->hdisplay = (uint16)ha;
    m->hsync_start = (uint16)(ha + hso);
    m->hsync_end = (uint16)(ha + hso + hsw);
    m->htotal = (uint16)(ha + hb);
    m->vdisplay = (uint16)va;
    m->vsync_start = (uint16)(va + vso);
    m->vsync_end = (uint16)(va + vso + vsw);
    m->vtotal = (uint16)(va + vb);
    if (m->hsync_end > m->htotal) m->htotal = m->hsync_end + 1;
    if (m->vsync_end > m->vtotal) m->vtotal = m->vsync_end + 1;
    /* drm_mode_detailed(): bit 1 hsync positive, bit 2 vsync positive */
    if (!(d[17] & 0x02)) m->flags |= RADEON_MODE_NHSYNC;
    if (!(d[17] & 0x04)) m->flags |= RADEON_MODE_NVSYNC;
    return TRUE;
}

/* VESA DMT timings for the established timings and the common standard
 * timings (drm_edid.c drm_dmt_modes[], 60 Hz entries + 640x480@60). */
static const struct radeon_mode dmt_modes[] = {
    {  25175,  640,  656,  752,  800,  480,  490,  492,  525, RADEON_MODE_NHSYNC | RADEON_MODE_NVSYNC },
    {  40000,  800,  840,  968, 1056,  600,  601,  605,  628, 0 },
    {  65000, 1024, 1048, 1184, 1344,  768,  771,  777,  806, RADEON_MODE_NHSYNC | RADEON_MODE_NVSYNC },
    {  74250, 1280, 1390, 1430, 1650,  720,  725,  730,  750, 0 },
    {  79500, 1280, 1344, 1472, 1664,  768,  771,  778,  798, RADEON_MODE_NHSYNC },
    {  83500, 1280, 1352, 1480, 1680,  800,  803,  809,  831, RADEON_MODE_NHSYNC },
    { 108000, 1280, 1376, 1488, 1800,  960,  961,  964, 1000, 0 },
    { 108000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, 0 },
    {  85500, 1360, 1424, 1536, 1792,  768,  771,  777,  795, 0 },
    { 101000, 1400, 1448, 1480, 1560, 1050, 1053, 1057, 1080, RADEON_MODE_NVSYNC },
    { 106500, 1440, 1520, 1672, 1904,  900,  903,  909,  934, RADEON_MODE_NHSYNC },
    { 108000, 1600, 1624, 1704, 1800,  900,  901,  904, 1000, 0 },
    { 162000, 1600, 1664, 1856, 2160, 1200, 1201, 1204, 1250, 0 },
    { 146250, 1680, 1784, 1960, 2240, 1050, 1053, 1059, 1089, RADEON_MODE_NHSYNC },
    { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 0 },
    { 154000, 1920, 1968, 2000, 2080, 1200, 1203, 1209, 1235, RADEON_MODE_NVSYNC },
    { 241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, RADEON_MODE_NVSYNC },
    { 268500, 2560, 2608, 2640, 2720, 1600, 1603, 1609, 1646, RADEON_MODE_NVSYNC },
};

static const struct radeon_mode *dmt_find(uint32 w, uint32 h)
{
    for (unsigned i = 0; i < sizeof(dmt_modes) / sizeof(dmt_modes[0]); i++)
        if (dmt_modes[i].hdisplay == w && dmt_modes[i].vdisplay == h)
            return &dmt_modes[i];
    return NULL;
}

/* CVT reduced blanking (v1), 60 Hz, for standard timings without a DMT
 * entry (drm_cvt_mode(..., reduced=true)). */
static BOOL cvt_rb_mode(uint32 w, uint32 h, struct radeon_mode *m)
{
    uint32 vsync;
    uint32 r4 = h * 4, r3 = w * 3;
    if (r4 == r3) vsync = 4;                            /* 4:3   */
    else if (h * 16 == w * 9) vsync = 5;                /* 16:9  */
    else if (h * 16 == w * 10) vsync = 6;               /* 16:10 */
    else if (h * 5 == w * 4 || h * 15 == w * 9) vsync = 7;
    else vsync = 10;
    /* h_period estimate in ns: (1e9/60 - 460000) / h */
    uint32 hpe = (16666667u - 460000u) / h;
    uint32 vbi = 460000u / hpe + 1;
    if (vbi < 3 + vsync + 6) vbi = 3 + vsync + 6;
    memset(m, 0, sizeof(*m));
    m->hdisplay = (uint16)w;
    m->hsync_start = (uint16)(w + 48);
    m->hsync_end = (uint16)(w + 80);
    m->htotal = (uint16)(w + 160);
    m->vdisplay = (uint16)h;
    m->vsync_start = (uint16)(h + 3);
    m->vsync_end = (uint16)(h + 3 + vsync);
    m->vtotal = (uint16)(h + vbi);
    uint64 clk = (uint64)m->htotal * m->vtotal * 60ULL / 1000ULL;   /* kHz */
    m->clock = (uint32)(clk - clk % 250);
    m->flags = RADEON_MODE_NVSYNC;
    return TRUE;
}

static BOOL mode_valid(const struct radeon_mode *m)
{
    if (m->clock == 0 || m->clock > K.max_clock) return FALSE;
    if (m->hdisplay < 640 || m->vdisplay < 480) return FALSE;
    if (m->hdisplay > 4096 || m->vdisplay > 2560) return FALSE;
    if (m->clock / 10 > K.max_pixel_clock) return FALSE;
    return TRUE;
}

/* One timing per resolution (Picasso96 has one per resolution): the EDID
 * detailed timing wins, otherwise the one closest to 60 Hz. */
static void add_mode(const struct radeon_mode *m, BOOL detailed)
{
    if (!mode_valid(m)) return;
    for (int i = 0; i < K.n_modes; i++) {
        struct radeon_mode *o = &K.modes[i];
        if (o->hdisplay != m->hdisplay || o->vdisplay != m->vdisplay) continue;
        if (o->flags & RADEON_MODE_DETAILED) return;
        if (detailed) { *o = *m; o->flags |= RADEON_MODE_DETAILED; return; }
        uint32 a = mode_refresh_mhz(o), b = mode_refresh_mhz(m);
        uint32 da = a > 60000 ? a - 60000 : 60000 - a;
        uint32 db = b > 60000 ? b - 60000 : 60000 - b;
        if (db < da) *o = *m;
        return;
    }
    if (K.n_modes >= RADEON_KMS_MAX_MODES) return;
    K.modes[K.n_modes] = *m;
    if (detailed) K.modes[K.n_modes].flags |= RADEON_MODE_DETAILED;
    K.n_modes++;
}

static void build_modes(void)
{
    struct radeon_mode m;
    const uint8 *e = K.edid;

    K.n_modes = 0;
    /* monitor range limits (0xFD): max pixel clock in 10 MHz */
    for (int i = 0; i < 4; i++) {
        const uint8 *d = e + 54 + i * 18;
        if (d[0] == 0 && d[1] == 0 && d[3] == 0xfd && d[9] != 0 &&
            (uint32)d[9] * 10000 < K.max_clock)
            K.max_clock = (uint32)d[9] * 10000;
    }
    for (int i = 0; i < 4; i++)
        if (dtd_to_mode(e + 54 + i * 18, &m)) {
            if (i == 0) m.flags |= RADEON_MODE_PREFERRED;
            add_mode(&m, TRUE);
        }
    if (K.edid_blocks > 1 && K.edid[128] == 0x02) {
        const uint8 *c = K.edid + 128;
        for (int off = c[2]; off >= 4 && off + 18 <= 127; off += 18)
            if (dtd_to_mode(c + off, &m))
                add_mode(&m, TRUE);
    }
    /* established timings: 60 Hz entries only */
    static const struct { uint8 byte, bit; uint16 w, h; } est[] = {
        { 35, 5, 640, 480 }, { 35, 0, 800, 600 }, { 36, 3, 1024, 768 },
    };
    for (unsigned i = 0; i < sizeof(est) / sizeof(est[0]); i++)
        if (e[est[i].byte] & (1 << est[i].bit)) {
            const struct radeon_mode *d = dmt_find(est[i].w, est[i].h);
            if (d) add_mode(d, FALSE);
        }
    /* standard timings */
    for (int i = 0; i < 8; i++) {
        uint8 b0 = e[38 + i * 2], b1 = e[39 + i * 2];
        if ((b0 == 0x01 && b1 == 0x01) || b0 == 0) continue;
        uint32 w = (b0 + 31) * 8, h;
        switch (b1 >> 6) {
        case 0:  h = (e[18] == 1 && e[19] < 3) ? w : w * 10 / 16; break;
        case 1:  h = w * 3 / 4; break;
        case 2:  h = w * 4 / 5; break;
        default: h = w * 9 / 16; break;
        }
        if ((b1 & 0x3f) + 60 != 60) continue;           /* 60 Hz only */
        const struct radeon_mode *d = dmt_find(w, h);
        if (d) add_mode(d, FALSE);
        else if (cvt_rb_mode(w, h, &m)) add_mode(&m, FALSE);
    }
    /* every monitor can do 640x480@60 (also the Picasso96 boot screen) */
    add_mode(&dmt_modes[0], FALSE);
}

/* ---------------------------------------------------------------------
 * Encoder helpers (atombios_encoders.c)
 * --------------------------------------------------------------------- */
static struct kms_encoder *cur_enc(void) { return &K.enc[K.ei]; }
static struct kms_connector *cur_con(void) { return &K.con[K.ci]; }

static BOOL enc_is_dig(const struct kms_encoder *e)
{
    switch (e->id) {
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY:
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1:
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2:
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY3:
    case ENCODER_OBJECT_ID_INTERNAL_KLDSCP_LVTMA:
        return TRUE;
    default:
        return FALSE;
    }
}
static BOOL enc_is_dac(const struct kms_encoder *e)
{
    return e->id == ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC1 ||
           e->id == ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC2;
}

/* DCE5 uses the Linux dce4_*_funcs. DCE6/8 retain their existing path.
 * DCE4 (Evergreen) remains unchanged; no new DP audio on DCE5. */
static BOOL audio_dce5(void)
{
    return FAM==CHIP_CAYMAN || FAM==CHIP_BARTS || FAM==CHIP_TURKS || FAM==CHIP_CAICOS;
}
static BOOL audio_si(void)
{
    return radeon_family_of_chip(FAM) == RADEON_FAMILY_SI;
}
static BOOL hdmi_audio_dce(void)
{
    return !K.rs->shared && (IS_DCE6 || audio_dce5());
}

/* atombios_get_encoder_mode() with radeon_audio = -1 (auto, the Linux
 * default) and the connector audio property RADEON_AUDIO_AUTO: an HDMI
 * monitor (HDMI VSDB in the EDID, display_info.is_hdmi) gets the HDMI
 * encoder mode -- on DCE5/DCE6/DCE8, see hdmi_audio_dce(). */
static int get_encoder_mode(void)
{
    BOOL hdmi = K.is_hdmi && hdmi_audio_dce();
    switch (cur_con()->type) {
    case KC_DVII:
    case KC_HDMIB:
        if (hdmi)
            return ATOM_ENCODER_MODE_HDMI;
        return K.digital ? ATOM_ENCODER_MODE_DVI : ATOM_ENCODER_MODE_CRT;
    case KC_DP:
        if (K.dp_sink_type == CONNECTOR_OBJECT_ID_DISPLAYPORT ||
            K.dp_sink_type == CONNECTOR_OBJECT_ID_eDP)
            return ATOM_ENCODER_MODE_DP;
        return hdmi ? ATOM_ENCODER_MODE_HDMI : ATOM_ENCODER_MODE_DVI;
    case KC_EDP:
        return ATOM_ENCODER_MODE_DP;
    case KC_VGA:
        return ATOM_ENCODER_MODE_CRT;
    case KC_DVID:
    case KC_HDMIA:
    default:
        return hdmi ? ATOM_ENCODER_MODE_HDMI : ATOM_ENCODER_MODE_DVI;
    }
}

/* radeon_dig_monitor_is_duallink() */
static BOOL is_duallink(uint32 pixel_clock)
{
    switch (cur_con()->type) {
    case KC_DVII:
    case KC_HDMIB:
        if (!K.digital) return FALSE;
        __attribute__((fallthrough));
    case KC_DVID:
    case KC_HDMIA:
    case KC_DP:
        if (cur_con()->type == KC_DP &&
            (K.dp_sink_type == CONNECTOR_OBJECT_ID_DISPLAYPORT ||
             K.dp_sink_type == CONNECTOR_OBJECT_ID_eDP))
            return FALSE;
        if (IS_DCE6 && K.is_hdmi)
            return pixel_clock > 340000;
        return pixel_clock > 165000;
    default:
        return FALSE;
    }
}

static u8 get_bpc_code(void)
{
    switch (K.bpc) {
    case 0:  return PANEL_BPC_UNDEFINE;
    case 6:  return PANEL_6BIT_PER_COLOR;
    case 10: return PANEL_10BIT_PER_COLOR;
    case 12: return PANEL_12BIT_PER_COLOR;
    case 16: return PANEL_16BIT_PER_COLOR;
    case 8:
    default: return PANEL_8BIT_PER_COLOR;
    }
}

union dig_encoder_control {
    DIG_ENCODER_CONTROL_PS_ALLOCATION v1;
    DIG_ENCODER_CONTROL_PARAMETERS_V2 v2;
    DIG_ENCODER_CONTROL_PARAMETERS_V3 v3;
    DIG_ENCODER_CONTROL_PARAMETERS_V4 v4;
    ARGS_PAD;
};

/* atombios_dig_encoder_setup2(), DCE4+ table */
static void dig_encoder_setup(int action, int panel_mode)
{
    struct kms_encoder *e = cur_enc();
    union dig_encoder_control args;
    int index = GetIndexIntoMasterTable(COMMAND, DIGxEncoderControl);
    uint8 frev, crev;
    int hpd_id = cur_con()->hpd;

    if (e->dig_encoder == -1)
        return;
    memset(&args, 0, sizeof(args));
    if (!atom_parse_cmd_header(K.ctx, index, &frev, &crev))
        return;
    if (frev != 1) { DRAD("kms: DIGxEncoderControl %d.%d unknown", frev, crev); g_atom_failed = TRUE; return; }

    switch (crev) {
    case 1:
        args.v1.ucAction = (u8)action;
        args.v1.usPixelClock = cpu_to_le16((u16)(K.pixel_clock / 10));
        if (action == ATOM_ENCODER_CMD_SETUP_PANEL_MODE)
            args.v3.ucPanelMode = (u8)panel_mode;
        else
            args.v1.ucEncoderMode = (u8)get_encoder_mode();
        if (ENCODER_MODE_IS_DP(args.v1.ucEncoderMode))
            args.v1.ucLaneNum = (u8)K.dp_lane_count;
        else if (is_duallink(K.pixel_clock))
            args.v1.ucLaneNum = 8;
        else
            args.v1.ucLaneNum = 4;
        switch (e->id) {
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY:
            args.v1.ucConfig = ATOM_ENCODER_CONFIG_V2_TRANSMITTER1; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1:
        case ENCODER_OBJECT_ID_INTERNAL_KLDSCP_LVTMA:
            args.v1.ucConfig = ATOM_ENCODER_CONFIG_V2_TRANSMITTER2; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2:
            args.v1.ucConfig = ATOM_ENCODER_CONFIG_V2_TRANSMITTER3; break;
        }
        args.v1.ucConfig |= e->linkb ? ATOM_ENCODER_CONFIG_LINKB : ATOM_ENCODER_CONFIG_LINKA;
        if (ENCODER_MODE_IS_DP(args.v1.ucEncoderMode) && (K.dp_clock == 270000))
            args.v1.ucConfig |= ATOM_ENCODER_CONFIG_DPLINKRATE_2_70GHZ;
        break;
    case 2:
    case 3:
        args.v3.ucAction = (u8)action;
        args.v3.usPixelClock = cpu_to_le16((u16)(K.pixel_clock / 10));
        if (action == ATOM_ENCODER_CMD_SETUP_PANEL_MODE)
            args.v3.ucPanelMode = (u8)panel_mode;
        else
            args.v3.ucEncoderMode = (u8)get_encoder_mode();
        if (ENCODER_MODE_IS_DP(args.v3.ucEncoderMode))
            args.v3.ucLaneNum = (u8)K.dp_lane_count;
        else if (is_duallink(K.pixel_clock))
            args.v3.ucLaneNum = 8;
        else
            args.v3.ucLaneNum = 4;
        if (ENCODER_MODE_IS_DP(args.v3.ucEncoderMode) && (K.dp_clock == 270000))
            args.v1.ucConfig |= ATOM_ENCODER_CONFIG_V3_DPLINKRATE_2_70GHZ;
        args.v3.acConfig.ucDigSel = (u8)e->dig_encoder;
        args.v3.ucBitPerColor = get_bpc_code();
        break;
    case 4:
        args.v4.ucAction = (u8)action;
        args.v4.usPixelClock = cpu_to_le16((u16)(K.pixel_clock / 10));
        if (action == ATOM_ENCODER_CMD_SETUP_PANEL_MODE)
            args.v4.ucPanelMode = (u8)panel_mode;
        else
            args.v4.ucEncoderMode = (u8)get_encoder_mode();
        if (ENCODER_MODE_IS_DP(args.v4.ucEncoderMode))
            args.v4.ucLaneNum = (u8)K.dp_lane_count;
        else if (is_duallink(K.pixel_clock))
            args.v4.ucLaneNum = 8;
        else
            args.v4.ucLaneNum = 4;
        if (ENCODER_MODE_IS_DP(args.v4.ucEncoderMode)) {
            if (K.dp_clock == 540000)
                args.v1.ucConfig |= ATOM_ENCODER_CONFIG_V4_DPLINKRATE_5_40GHZ;
            else if (K.dp_clock == 324000)
                args.v1.ucConfig |= ATOM_ENCODER_CONFIG_V4_DPLINKRATE_3_24GHZ;
            else if (K.dp_clock == 270000)
                args.v1.ucConfig |= ATOM_ENCODER_CONFIG_V4_DPLINKRATE_2_70GHZ;
            else
                args.v1.ucConfig |= ATOM_ENCODER_CONFIG_V4_DPLINKRATE_1_62GHZ;
        }
        args.v4.acConfig.ucDigSel = (u8)e->dig_encoder;
        args.v4.ucBitPerColor = get_bpc_code();
        args.v4.ucHPD_ID = (hpd_id == HPD_NONE) ? 0 : (u8)(hpd_id + 1);
        break;
    default:
        DRAD("kms: DIGxEncoderControl %d.%d unknown", frev, crev);
        g_atom_failed = TRUE;
        return;
    }
    exec_table(index, &args, sizeof(args));
}

union dig_transmitter_control {
    DIG_TRANSMITTER_CONTROL_PS_ALLOCATION v1;
    DIG_TRANSMITTER_CONTROL_PARAMETERS_V2 v2;
    DIG_TRANSMITTER_CONTROL_PARAMETERS_V3 v3;
    DIG_TRANSMITTER_CONTROL_PARAMETERS_V4 v4;
    DIG_TRANSMITTER_CONTROL_PARAMETERS_V1_5 v5;
    ARGS_PAD;
};

/* atombios_dig_transmitter_setup2() for UNIPHY on DCE4+ (crev 3, 4, 5) */
static void dig_transmitter_setup(int action, uint8 lane_num, uint8 lane_set)
{
    struct kms_encoder *e = cur_enc();
    struct kms_connector *c = cur_con();
    union dig_transmitter_control args;
    int index = 0;
    uint8 frev, crev;
    int dig_encoder = e->dig_encoder;
    int pll_id = K.pll_id;
    int hpd_id = c->hpd;
    int connector_object_id = c->obj_id;
    BOOL is_dp;

    if (action == ATOM_TRANSMITTER_ACTION_INIT)
        dig_encoder = 0;
    if (dig_encoder == -1)
        return;
    is_dp = ENCODER_MODE_IS_DP(get_encoder_mode());

    memset(&args, 0, sizeof(args));
    switch (e->id) {
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY:
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1:
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2:
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY3:
        index = GetIndexIntoMasterTable(COMMAND, UNIPHYTransmitterControl);
        break;
    case ENCODER_OBJECT_ID_INTERNAL_KLDSCP_LVTMA:
        index = GetIndexIntoMasterTable(COMMAND, LVTMATransmitterControl);
        break;
    default:
        return;
    }
    if (!atom_parse_cmd_header(K.ctx, index, &frev, &crev))
        return;
    if (frev != 1) { DRAD("kms: transmitter table %d.%d unknown", frev, crev); g_atom_failed = TRUE; return; }

    uint32 pclk = K.pixel_clock;
    switch (crev) {
    case 3:
        args.v3.ucAction = (u8)action;
        if (action == ATOM_TRANSMITTER_ACTION_INIT) {
            args.v3.usInitInfo = cpu_to_le16((u16)connector_object_id);
        } else if (action == ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH) {
            args.v3.asMode.ucLaneSel = lane_num;
            args.v3.asMode.ucLaneSet = lane_set;
        } else {
            if (is_dp)
                args.v3.usPixelClock = cpu_to_le16((u16)(K.dp_clock / 10));
            else if (is_duallink(pclk))
                args.v3.usPixelClock = cpu_to_le16((u16)((pclk / 2) / 10));
            else
                args.v3.usPixelClock = cpu_to_le16((u16)(pclk / 10));
        }
        if (is_dp)
            args.v3.ucLaneNum = (u8)K.dp_lane_count;
        else if (is_duallink(pclk))
            args.v3.ucLaneNum = 8;
        else
            args.v3.ucLaneNum = 4;
        if (e->linkb)
            args.v3.acConfig.ucLinkSel = 1;
        if (dig_encoder & 1)
            args.v3.acConfig.ucEncoderSel = 1;
        if (is_dp && K.dp_extclk)
            args.v3.acConfig.ucRefClkSource = 2;    /* external src */
        else
            args.v3.acConfig.ucRefClkSource = (u8)pll_id;
        switch (e->id) {
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY:  args.v3.acConfig.ucTransmitterSel = 0; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1: args.v3.acConfig.ucTransmitterSel = 1; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2: args.v3.acConfig.ucTransmitterSel = 2; break;
        }
        if (is_dp)
            args.v3.acConfig.fCoherentMode = 1;     /* DP requires coherent */
        else if (K.active_device & ATOM_DEVICE_DFP_SUPPORT) {
            args.v3.acConfig.fCoherentMode = 1;     /* dig->coherent_mode default */
            if (is_duallink(pclk))
                args.v3.acConfig.fDualLinkConnector = 1;
        }
        break;
    case 4:
        args.v4.ucAction = (u8)action;
        if (action == ATOM_TRANSMITTER_ACTION_INIT) {
            args.v4.usInitInfo = cpu_to_le16((u16)connector_object_id);
        } else if (action == ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH) {
            args.v4.asMode.ucLaneSel = lane_num;
            args.v4.asMode.ucLaneSet = lane_set;
        } else {
            if (is_dp)
                args.v4.usPixelClock = cpu_to_le16((u16)(K.dp_clock / 10));
            else if (is_duallink(pclk))
                args.v4.usPixelClock = cpu_to_le16((u16)((pclk / 2) / 10));
            else
                args.v4.usPixelClock = cpu_to_le16((u16)(pclk / 10));
        }
        if (is_dp)
            args.v4.ucLaneNum = (u8)K.dp_lane_count;
        else if (is_duallink(pclk))
            args.v4.ucLaneNum = 8;
        else
            args.v4.ucLaneNum = 4;
        if (e->linkb)
            args.v4.acConfig.ucLinkSel = 1;
        if (dig_encoder & 1)
            args.v4.acConfig.ucEncoderSel = 1;
        if (is_dp)
            args.v4.acConfig.ucRefClkSource = K.dp_extclk ? ENCODER_REFCLK_SRC_EXTCLK
                                                          : ENCODER_REFCLK_SRC_DCPLL;
        else
            args.v4.acConfig.ucRefClkSource = (u8)pll_id;
        switch (e->id) {
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY:  args.v4.acConfig.ucTransmitterSel = 0; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1: args.v4.acConfig.ucTransmitterSel = 1; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2: args.v4.acConfig.ucTransmitterSel = 2; break;
        }
        if (is_dp)
            args.v4.acConfig.fCoherentMode = 1;
        else if (K.active_device & ATOM_DEVICE_DFP_SUPPORT) {
            args.v4.acConfig.fCoherentMode = 1;
            if (is_duallink(pclk))
                args.v4.acConfig.fDualLinkConnector = 1;
        }
        break;
    case 5:
        args.v5.ucAction = (u8)action;
        args.v5.usSymClock = cpu_to_le16((u16)((is_dp ? K.dp_clock : pclk) / 10));
        switch (e->id) {
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY:
            args.v5.ucPhyId = e->linkb ? ATOM_PHY_ID_UNIPHYB : ATOM_PHY_ID_UNIPHYA; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1:
            args.v5.ucPhyId = e->linkb ? ATOM_PHY_ID_UNIPHYD : ATOM_PHY_ID_UNIPHYC; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2:
            args.v5.ucPhyId = e->linkb ? ATOM_PHY_ID_UNIPHYF : ATOM_PHY_ID_UNIPHYE; break;
        case ENCODER_OBJECT_ID_INTERNAL_UNIPHY3:
            args.v5.ucPhyId = ATOM_PHY_ID_UNIPHYG; break;
        }
        if (is_dp)
            args.v5.ucLaneNum = (u8)K.dp_lane_count;
        else if (is_duallink(pclk))
            args.v5.ucLaneNum = 8;
        else
            args.v5.ucLaneNum = 4;
        args.v5.ucConnObjId = (u8)connector_object_id;
        args.v5.ucDigMode = (u8)get_encoder_mode();
        if (is_dp && K.dp_extclk)
            args.v5.asConfig.ucPhyClkSrcId = ENCODER_REFCLK_SRC_EXTCLK;
        else
            args.v5.asConfig.ucPhyClkSrcId = (u8)pll_id;
        if (is_dp || (K.active_device & ATOM_DEVICE_DFP_SUPPORT))
            args.v5.asConfig.ucCoherentMode = 1;
        args.v5.asConfig.ucHPDSel = (hpd_id == HPD_NONE) ? 0 : (u8)(hpd_id + 1);
        args.v5.ucDigEncoderSel = (u8)(1 << dig_encoder);
        args.v5.ucDPLaneSet = lane_set;
        break;
    default:
        DRAD("kms: transmitter table %d.%d unknown", frev, crev);
        g_atom_failed = TRUE;
        return;
    }
    exec_table(index, &args, sizeof(args));
}

/* atombios_dac_setup() for a CRT */
static void dac_setup(int action)
{
    union { DAC_ENCODER_CONTROL_PS_ALLOCATION p; ARGS_PAD; } args;
    int index = (cur_enc()->id == ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC2)
              ? GetIndexIntoMasterTable(COMMAND, DAC2EncoderControl)
              : GetIndexIntoMasterTable(COMMAND, DAC1EncoderControl);
    memset(&args, 0, sizeof(args));
    args.p.ucAction = (u8)action;
    args.p.ucDacStandard = ATOM_DAC1_PS2;
    args.p.usPixelClock = cpu_to_le16((u16)(K.pixel_clock / 10));
    exec_table(index, &args, sizeof(args));
}

/* radeon_atom_encoder_dpms_avivo() for a DAC on DCE4 (DAC1/2OutputControl) */
static void dac_output_control(int action)
{
    union { DISPLAY_DEVICE_OUTPUT_CONTROL_PS_ALLOCATION p; ARGS_PAD; } args;
    int index = (cur_enc()->id == ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC2)
              ? GetIndexIntoMasterTable(COMMAND, DAC2OutputControl)
              : GetIndexIntoMasterTable(COMMAND, DAC1OutputControl);
    memset(&args, 0, sizeof(args));
    args.p.ucAction = (u8)action;
    exec_table(index, &args, sizeof(args));
}

/* radeon_atom_output_lock() */
static void output_lock(BOOL lock)
{
    uint32 s6 = RREG32(R600_BIOS_6_SCRATCH);
    if (lock) {
        s6 |= ATOM_S6_CRITICAL_STATE;
        s6 &= ~ATOM_S6_ACC_MODE;
    } else {
        s6 &= ~ATOM_S6_CRITICAL_STATE;
        s6 |= ATOM_S6_ACC_MODE;
    }
    WREG32(R600_BIOS_6_SCRATCH, s6);
}

union crtc_source_param {
    SELECT_CRTC_SOURCE_PS_ALLOCATION v1;
    SELECT_CRTC_SOURCE_PARAMETERS_V2 v2;
    ARGS_PAD;
};

/* atombios_set_encoder_crtc_source() (AVIVO branch) */
static void set_encoder_crtc_source(void)
{
    struct kms_encoder *e = cur_enc();
    union crtc_source_param args;
    int index = GetIndexIntoMasterTable(COMMAND, SelectCRTC_Source);
    uint8 frev, crev;

    memset(&args, 0, sizeof(args));
    if (!atom_parse_cmd_header(K.ctx, index, &frev, &crev))
        return;
    if (frev != 1) { DRAD("kms: SelectCRTC_Source %d.%d unknown", frev, crev); g_atom_failed = TRUE; return; }
    if (crev == 2) {
        args.v2.ucCRTC = (u8)K.crtc_id;
        args.v2.ucEncodeMode = (u8)get_encoder_mode();
        if (enc_is_dig(e)) {
            static const u8 dig_ids[7] = {
                ASIC_INT_DIG1_ENCODER_ID, ASIC_INT_DIG2_ENCODER_ID,
                ASIC_INT_DIG3_ENCODER_ID, ASIC_INT_DIG4_ENCODER_ID,
                ASIC_INT_DIG5_ENCODER_ID, ASIC_INT_DIG6_ENCODER_ID,
                ASIC_INT_DIG7_ENCODER_ID };
            if (e->dig_encoder >= 0 && e->dig_encoder < 7)
                args.v2.ucEncoderID = dig_ids[e->dig_encoder];
        } else if (e->id == ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC1) {
            args.v2.ucEncoderID = ASIC_INT_DAC1_ENCODER_ID;
        } else if (e->id == ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC2) {
            args.v2.ucEncoderID = ASIC_INT_DAC2_ENCODER_ID;
        }
    } else {
        args.v1.ucCRTC = (u8)K.crtc_id;
        if (e->id == ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC2)
            args.v1.ucDevice = ATOM_DEVICE_CRT2_INDEX;
        else
            args.v1.ucDevice = ATOM_DEVICE_CRT1_INDEX;
    }
    exec_table(index, &args, sizeof(args));
}

/* radeon_atom_pick_dig_encoder() for DCE4/5/6 (and DCE8, same mapping) */
static int pick_dig_encoder(void)
{
    struct kms_encoder *e = cur_enc();
    switch (e->id) {
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY:  return e->linkb ? 1 : 0;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1: return e->linkb ? 3 : 2;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2: return e->linkb ? 5 : 4;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY3: return IS_DCE6 ? 6 : 0;
    default:                                 return 0;
    }
}

/* ---------------------------------------------------------------------
 * DisplayPort link (atombios_dp.c)
 * --------------------------------------------------------------------- */
/* radeon_dp_get_dp_link_config(), bpc 8 */
static BOOL dp_link_config(uint32 pix_clock, uint32 *lanes, uint32 *rate)
{
    static const uint32 link_rates[3] = { 162000, 270000, 540000 };
    uint32 max_link_rate, max_lanes = K.dpcd[DP_MAX_LANE_COUNT] & DP_MAX_LANE_COUNT_MASK;
    switch (K.dpcd[DP_MAX_LINK_RATE]) {
    case 0x06: max_link_rate = 162000; break;
    case 0x0a: max_link_rate = 270000; break;
    case 0x14: max_link_rate = 540000; break;
    default:   max_link_rate = 162000; break;
    }
    for (int i = 0; i < 3 && link_rates[i] <= max_link_rate; i++)
        for (uint32 ln = 1; ln <= max_lanes; ln <<= 1)
            if ((ln * link_rates[i] * 8) / 24 >= pix_clock) {
                *lanes = ln;
                *rate = link_rates[i];
                return TRUE;
            }
    return FALSE;
}

/* radeon_connector_is_dp12_capable() */
static BOOL dp12_capable(void)
{
    return IS_DCE5 && K.default_dispclk >= 53900 &&
           (cur_enc()->caps & ATOM_ENCODER_CAP_RECORD_HBR2);
}

static void dp_set_rx_power_state(u8 state)
{
    if (K.dpcd[0] >= 0x11) {
        dpcd_writeb(DP_SET_POWER, state);
        udelay(1000);
    }
}

static u8 lane_status(const u8 *ls, int lane)
{
    return (ls[lane >> 1] >> ((lane & 1) * 4)) & 0xf;
}

static void dp_get_adjust_train(const u8 *ls, int lanes, u8 *train_set)
{
    u8 v = 0, p = 0;
    for (int lane = 0; lane < lanes; lane++) {
        u8 adj = (ls[4 + (lane >> 1)] >> ((lane & 1) * 4)) & 0xf;
        u8 this_v = adj & 0x3;
        u8 this_p = (u8)(((adj >> 2) & 0x3) << DP_TRAIN_PRE_EMPHASIS_SHIFT);
        if (this_v > v) v = this_v;
        if (this_p > p) p = this_p;
    }
    if (v >= 3) v |= DP_TRAIN_MAX_SWING_REACHED;
    if (p >= (3 << DP_TRAIN_PRE_EMPHASIS_SHIFT)) p |= DP_TRAIN_MAX_PRE_EMPHASIS_REACHED;
    for (int lane = 0; lane < 4; lane++)
        train_set[lane] = v | p;
}

static void dp_update_vs_emph(u8 *train_set)
{
    dig_transmitter_setup(ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH, 0, train_set[0]);
    dpcd_write(DP_TRAINING_LANE0_SET, train_set, (int)K.dp_lane_count);
}

static void dp_set_tp(int tp)
{
    int rtp = ATOM_ENCODER_CMD_DP_LINK_TRAINING_PATTERN1;
    if (tp == DP_TRAINING_PATTERN_2) rtp = ATOM_ENCODER_CMD_DP_LINK_TRAINING_PATTERN2;
    if (tp == DP_TRAINING_PATTERN_3) rtp = ATOM_ENCODER_CMD_DP_LINK_TRAINING_PATTERN3;
    dig_encoder_setup(rtp, 0);              /* ASIC_IS_DCE4 path */
    dpcd_writeb(DP_TRAINING_PATTERN_SET, (u8)tp);
}

static void dp_delay(BOOL eq)
{
    u8 iv = K.dpcd[DP_TRAINING_AUX_RD_INTERVAL] & 0x7f;
    if (iv == 0) udelay(eq ? 400 : 100);
    else mdelay(iv * 4);
}

/* radeon_dp_link_train() for DCE4+ */
static BOOL dp_link_train(void)
{
    u8 train_set[4], ls[DP_LINK_STATUS_SIZE], tmp;
    BOOL tp3 = FALSE, ok = FALSE;
    int lanes = (int)K.dp_lane_count;

    if (dpcd_read(DP_MAX_LANE_COUNT, &tmp, 1) == 1 && IS_DCE5 && (tmp & DP_TPS3_SUPPORTED))
        tp3 = TRUE;

    /* init */
    dp_set_rx_power_state(DP_SET_POWER_D0);
    dpcd_writeb(DP_DOWNSPREAD_CTRL, (K.dpcd[3] & 0x1) ? DP_SPREAD_AMP_0_5 : 0);
    if (K.panel_mode == DP_PANEL_MODE_INTERNAL_DP2_MODE)
        dpcd_writeb(DP_EDP_CONFIGURATION_SET, 1);
    tmp = (u8)K.dp_lane_count;
    if (K.dpcd[0] >= 0x11 && (K.dpcd[DP_MAX_LANE_COUNT] & DP_ENHANCED_FRAME_CAP))
        tmp |= DP_LANE_COUNT_ENHANCED_FRAME_EN;
    dpcd_writeb(DP_LANE_COUNT_SET, tmp);
    dpcd_writeb(DP_LINK_BW_SET, (u8)(K.dp_clock / 27000));
    dig_encoder_setup(ATOM_ENCODER_CMD_DP_LINK_TRAINING_START, 0);
    dpcd_writeb(DP_TRAINING_PATTERN_SET, DP_TRAINING_PATTERN_DISABLE);

    /* clock recovery */
    dp_set_tp(DP_TRAINING_PATTERN_1);
    memset(train_set, 0, sizeof(train_set));
    dp_update_vs_emph(train_set);
    udelay(400);
    BOOL cr = FALSE;
    int tries = 0;
    u8 voltage = 0xff;
    for (;;) {
        dp_delay(FALSE);
        if (dpcd_read(DP_LANE0_1_STATUS, ls, DP_LINK_STATUS_SIZE) != DP_LINK_STATUS_SIZE)
            break;
        int l;
        for (l = 0; l < lanes; l++)
            if (!(lane_status(ls, l) & DP_LANE_CR_DONE)) break;
        if (l == lanes) { cr = TRUE; break; }
        for (l = 0; l < lanes; l++)
            if ((train_set[l] & DP_TRAIN_MAX_SWING_REACHED) == 0) break;
        if (l == lanes) break;
        if ((train_set[0] & DP_TRAIN_VOLTAGE_SWING_MASK) == voltage) {
            if (++tries == 5) break;
        } else
            tries = 0;
        voltage = train_set[0] & DP_TRAIN_VOLTAGE_SWING_MASK;
        dp_get_adjust_train(ls, lanes, train_set);
        dp_update_vs_emph(train_set);
    }
    if (!cr) {
        DRAD("kms: DP clock recovery failed");
        goto finish;
    }

    /* channel equalization */
    dp_set_tp(tp3 ? DP_TRAINING_PATTERN_3 : DP_TRAINING_PATTERN_2);
    tries = 0;
    for (;;) {
        dp_delay(TRUE);
        if (dpcd_read(DP_LANE0_1_STATUS, ls, DP_LINK_STATUS_SIZE) != DP_LINK_STATUS_SIZE)
            break;
        int l;
        BOOL eq = (ls[2] & DP_INTERLANE_ALIGN_DONE) != 0;
        for (l = 0; l < lanes && eq; l++)
            if ((lane_status(ls, l) & (DP_LANE_CR_DONE | DP_LANE_CHANNEL_EQ_DONE |
                                       DP_LANE_SYMBOL_LOCKED)) !=
                (DP_LANE_CR_DONE | DP_LANE_CHANNEL_EQ_DONE | DP_LANE_SYMBOL_LOCKED))
                eq = FALSE;
        if (eq) { ok = TRUE; break; }
        if (tries > 5) break;
        dp_get_adjust_train(ls, lanes, train_set);
        dp_update_vs_emph(train_set);
        tries++;
    }
    if (!ok)
        DRAD("kms: DP channel equalization failed");

finish:
    udelay(400);
    dpcd_writeb(DP_TRAINING_PATTERN_SET, DP_TRAINING_PATTERN_DISABLE);
    dig_encoder_setup(ATOM_ENCODER_CMD_DP_LINK_TRAINING_COMPLETE, 0);
    DRAD("kms: DP link %lu lanes at %lu MHz: %s", (unsigned long)K.dp_lane_count,
         (unsigned long)(K.dp_clock / 1000), ok ? "trained" : "NOT trained");
    return ok;
}

/* ---------------------------------------------------------------------
 * 0.62: HDMI audio, display side -- Linux radeon_audio.c, dce6_afmt.c,
 * evergreen_hdmi.c (dce4_hdmi_funcs on DCE5, dce6_hdmi_funcs otherwise), with the EDID helpers of drm_edid.c
 * and the AVI infoframe of video/hdmi.c. DCE5 HDMI, DCE6/DCE8 HDMI/DP.
 *
 * What it does, as Linux with radeon.audio = -1 (default):
 *  - at the start (radeon_audio_init): all audio pins off
 *  - for the monitor found (radeon_audio_detect, digital outputs): when it
 *    reports audio (basic audio or an audio data block,
 *    display_info.has_audio) one free pin is taken and switched on
 *    (AUDIO_ENABLED), otherwise the pin is switched off.  Audio data only
 *    flows in the HDMI or DP encoder mode: a DVI monitor without HDMI VSDB
 *    keeps the DVI mode (no audio packets), as in Linux.
 *  - at a mode set in the HDMI encoder mode (radeon_audio_hdmi_mode_set):
 *    with audio: AV mute, speaker allocation, SADs, latency into the pin,
 *    audio clock (DTO), VBI/GC packets, colour depth, ACR (N/CTS), audio
 *    packets, pin select, AVI infoframe, unmute; without audio: colour
 *    depth and AVI infoframe only.
 *  - in the DP encoder mode (radeon_audio_dp_mode_set, only with audio):
 *    speaker allocation (DP), SADs, latency, DTO1 from the display clock
 *    VCO, audio packets, pin select, AVI infoframe.
 *  - encoder on/off (radeon_audio_dpms -> evergreen_hdmi_enable /
 *    evergreen_dp_enable): infoframes / secondary stream and audio
 *    samples on (only with audio) or off.
 * --------------------------------------------------------------------- */
#include "radeon/radeon_cea_modes.h"

#define AZ_F0_CODEC_ENDPOINT_INDEX        0x5E00
#define   AZ_ENDPOINT_REG_WRITE_EN        (1u << 8)
#define AZ_F0_CODEC_ENDPOINT_DATA         0x5E04
#define AZ_CHANNEL_SPEAKER                0x25
#define   AZ_SPEAKER_ALLOCATION_MASK      0x7f
#define   AZ_HDMI_CONNECTION              (1u << 16)
#define   AZ_DP_CONNECTION                (1u << 17)
#define AZ_RESPONSE_LIPSYNC               0x37
#define AZ_HOT_PLUG_CONTROL               0x54
#define   AZ_AUDIO_ENABLED                (1u << 31)
#define AZ_CONFIGURATION_DEFAULT          0x56
#define DCCG_AUDIO_DTO_SOURCE             0x05ac
#define DCCG_AUDIO_DTO0_PHASE             0x05b0
#define DCCG_AUDIO_DTO0_MODULE            0x05b4
#define DCCG_AUDIO_DTO0_CNTL              0x05bc
#define HDMI_CONTROL                      0x7030
#define   HDMI_DEEP_COLOR_ENABLE          (1u << 24)
#define   HDMI_DEEP_COLOR_DEPTH_MASK      (3u << 28)
#define HDMI_AUDIO_PACKET_CONTROL         0x7038
#define HDMI_ACR_PACKET_CONTROL           0x703c
#define   HDMI_ACR_SOURCE                 (1u << 8)
#define   HDMI_ACR_AUTO_SEND              (1u << 12)
#define HDMI_VBI_PACKET_CONTROL           0x7040
#define   HDMI_NULL_SEND                  (1u << 0)
#define   HDMI_GC_SEND                    (1u << 4)
#define   HDMI_GC_CONT                    (1u << 5)
#define HDMI_INFOFRAME_CONTROL0           0x7044
#define   HDMI_AVI_INFO_SEND              (1u << 0)
#define   HDMI_AVI_INFO_CONT              (1u << 1)
#define   HDMI_AUDIO_INFO_SEND            (1u << 4)
#define   HDMI_AUDIO_INFO_CONT            (1u << 5)
#define HDMI_INFOFRAME_CONTROL1           0x7048
#define   HDMI_AVI_INFO_LINE_MASK         0x3fu
#define HDMI_GC                           0x7058
#define   HDMI_GC_AVMUTE                  (1u << 0)
#define AFMT_AUDIO_PACKET_CONTROL2        0x705c
#define AFMT_AVI_INFO0                    0x7084
#define AFMT_AVI_INFO1                    0x7088
#define AFMT_AVI_INFO2                    0x708c
#define AFMT_AVI_INFO3                    0x7090
#define HDMI_ACR_32_0                     0x70dc
#define HDMI_ACR_32_1                     0x70e0
#define HDMI_ACR_44_0                     0x70e4
#define HDMI_ACR_44_1                     0x70e8
#define HDMI_ACR_48_0                     0x70ec
#define HDMI_ACR_48_1                     0x70f0
#define AFMT_60958_0                      0x7104
#define AFMT_60958_1                      0x7108
#define AFMT_60958_2                      0x7120
#define AFMT_AUDIO_PACKET_CONTROL         0x712c
#define   AFMT_AUDIO_SAMPLE_SEND          (1u << 0)
#define   AFMT_RESET_FIFO_WHEN_AUDIO_DIS  (1u << 11)
#define   AFMT_60958_CS_UPDATE            (1u << 26)
#define AFMT_INFOFRAME_CONTROL0           0x7134
#define   AFMT_AUDIO_INFO_UPDATE          (1u << 7)
#define AFMT_AUDIO_SRC_CONTROL            0x713c
#define DCCG_AUDIO_DTO1_PHASE             0x05c0
#define DCCG_AUDIO_DTO1_MODULE            0x05c4
#define   DCCG_AUDIO_DTO_SEL              (1u << 4)
#define DCE8_DCCG_AUDIO_DTO1_PHASE        0x05b8
#define DCE8_DCCG_AUDIO_DTO1_MODULE       0x05bc
#define DENTIST_DISPCLK_CNTL              0x0490
#define EVERGREEN_DP_SEC_CNTL             0x7280
#define   DP_SEC_STREAM_ENABLE            (1u << 0)
#define   DP_SEC_ASP_ENABLE               (1u << 4)
#define   DP_SEC_ATP_ENABLE               (1u << 8)
#define   DP_SEC_AIP_ENABLE               (1u << 12)
#define EVERGREEN_DP_SEC_TIMESTAMP        0x72a4

/* radeon_display.c eg_offsets[]: AFMT block n = DIG encoder n */
static uint32 afmt_offset(int dig)
{
    static const uint32 off[7] = {
        0x6df0 - 0x6df0, 0x79f0 - 0x6df0, 0x105f0 - 0x6df0, 0x111f0 - 0x6df0,
        0x11df0 - 0x6df0, 0x129f0 - 0x6df0, 0x13830 - 0x7030 };
    return (dig >= 0 && dig < 7) ? off[dig] : 0;
}

/* radeon_audio_init(): number of endpoints */
static int audio_num_pins(void)
{
    if (audio_dce5()) return 1; /* Linux radeon_audio_init: one logical pin */
    if (FAM == CHIP_KABINI || FAM == CHIP_MULLINS) return 3;   /* DCE8.3 */
    if (IS_DCE8)               return 7;                       /* DCE8, DCE8.1 */
    if (FAM == CHIP_OLAND)     return 2;                       /* DCE6.4 */
    return 6;                                                  /* DCE6 */
}

static const uint32 audio_pin_off[7] = { 0x00, 0x18, 0x30, 0x48, 0x60, 0x78, 0x90 };

/* dce6_endpoint_rreg / dce6_endpoint_wreg */
static uint32 az_rreg(int pin, uint32 reg)
{
    if (audio_dce5()) {
        uint32 off=radeon_dce5_codec_reg(reg);
        return pin==0 && off ? RREG32(off) : 0;
    }
    WREG32(AZ_F0_CODEC_ENDPOINT_INDEX + audio_pin_off[pin], reg);
    return RREG32(AZ_F0_CODEC_ENDPOINT_DATA + audio_pin_off[pin]);
}
static void az_wreg(int pin, uint32 reg, uint32 v)
{
    if (audio_dce5()) {
        uint32 off=radeon_dce5_codec_reg(reg);
        if (pin==0 && off) WREG32(off,v);
        return;
    }
    if (IS_DCE8)
        WREG32(AZ_F0_CODEC_ENDPOINT_INDEX + audio_pin_off[pin], reg);
    else
        WREG32(AZ_F0_CODEC_ENDPOINT_INDEX + audio_pin_off[pin],
               AZ_ENDPOINT_REG_WRITE_EN | (reg & 0xff));
    WREG32(AZ_F0_CODEC_ENDPOINT_DATA + audio_pin_off[pin], v);
}

/* dce6_audio_enable() */
static void audio_enable(int pin, BOOL on)
{
    if (pin < 0 || !hdmi_audio_dce() || pin >= audio_num_pins())
        return;
    if (audio_dce5()) {
        /* Linux dce4_audio_enable: preserve jack/unsolicited bits;
         * radeon_audio_detect supplies enable_mask=0xf. */
        az_wreg(pin, AZ_HOT_PLUG_CONTROL,
                radeon_dce5_pin_control(az_rreg(pin, AZ_HOT_PLUG_CONTROL),on));
    } else
        az_wreg(pin, AZ_HOT_PLUG_CONTROL, on ? AZ_AUDIO_ENABLED : 0);
}

/* --- EDID (drm_edid.c) --- */
#define CEA_MAX_DB 32
/* cea_db_iter over the CTA extension: revision 3+ only, a block must end
 * before the detailed timings */
static int cea_dbs(const uint8 *db[CEA_MAX_DB])
{
    int n = 0;
    if (K.edid_blocks < 2)
        return 0;
    const uint8 *e = K.edid + 128;
    if (e[0] != 0x02 || e[1] < 3)
        return 0;
    int d = e[2];
    if (d < 4 || d > 127)
        return 0;
    for (int i = 4; i < d && n < CEA_MAX_DB; ) {
        int len = e[i] & 0x1f;
        if (i + 1 + len > d)
            break;
        db[n++] = e + i;
        i += len + 1;
    }
    return n;
}
#define DB_TAG(db)   ((db)[0] >> 5)
#define DB_LEN(db)   ((db)[0] & 0x1f)
static BOOL db_is_vendor(const uint8 *db, uint32 oui)
{
    return DB_TAG(db) == 3 && DB_LEN(db) >= 3 &&
           (((uint32)db[3] << 16) | ((uint32)db[2] << 8) | db[1]) == oui;
}
static BOOL db_is_ext(const uint8 *db, int tag)
{
    return DB_TAG(db) == 7 && DB_LEN(db) >= 1 && db[1] == tag;
}
#define HDMI_IEEE_OUI        0x000c03
#define HDMI_FORUM_IEEE_OUI  0xc45dd8
static BOOL db_is_hdmi_vsdb(const uint8 *db)
{
    return db_is_vendor(db, HDMI_IEEE_OUI) && DB_LEN(db) >= 5;
}
static BOOL db_is_hf(const uint8 *db)   /* HF-VSDB or HF-SCDB */
{
    return (db_is_vendor(db, HDMI_FORUM_IEEE_OUI) && DB_LEN(db) >= 7) ||
           (db_is_ext(db, 0x79) && DB_LEN(db) >= 7);
}

/* drm_detect_monitor_audio / display_info.has_audio: basic audio in a
 * CEA extension, or an audio data block */
static BOOL edid_has_audio(void)
{
    const uint8 *db[CEA_MAX_DB];
    if (K.edid_blocks >= 2 && K.edid[128] == 0x02 && (K.edid[131] & 0x40))
        return TRUE;
    int n = cea_dbs(db);
    for (int i = 0; i < n; i++)
        if (DB_TAG(db[i]) == 1)
            return TRUE;
    return FALSE;
}

/* --- CEA / HDMI VIC (drm_match_cea_mode, drm_match_hdmi_mode) --- */
static BOOL cea_valid_vic(int vic)
{
    return (vic >= 1 && vic <= 127) || (vic >= 193 && vic <= 219);
}
#define KHZ2PICOS(a) (1000000000UL / (a))
static BOOL cea_timing_match(const struct radeon_mode *m, const struct cea_mode_entry *c,
                             uint16 vss, uint16 vse, uint16 vt)
{
    uint8 f = (uint8)(((m->flags & RADEON_MODE_NHSYNC) ? 1 : 0) |
                      ((m->flags & RADEON_MODE_NVSYNC) ? 2 : 0));
    return m->hdisplay == c->hdisplay && m->hsync_start == c->hsync_start &&
           m->hsync_end == c->hsync_end && m->htotal == c->htotal &&
           m->vdisplay == c->vdisplay && m->vsync_start == vss &&
           m->vsync_end == vse && m->vtotal == vt && f == c->flags;
}
static BOOL cea_clock_match(const struct radeon_mode *m, const struct cea_mode_entry *c)
{
    return KHZ2PICOS(m->clock) == KHZ2PICOS(c->clock) ||
           KHZ2PICOS(m->clock) == KHZ2PICOS(c->alt_clock);
}
static const struct cea_mode_entry *cea_match(const struct radeon_mode *m)
{
    if (!m->clock)
        return NULL;
    for (unsigned i = 0; i < sizeof(cea_modes) / sizeof(cea_modes[0]); i++) {
        const struct cea_mode_entry *c = &cea_modes[i];
        if (!cea_clock_match(m, c))
            continue;
        /* cea_mode_alternate_timings(): VIC 12/13 (and 8/9) up to vtotal
         * 263, VIC 27/28 (and 23/24) up to 314, one line at a time */
        int lim = (c->vic == 12 || c->vic == 13) ? 263 :
                  (c->vic == 27 || c->vic == 28) ? 314 : c->vtotal;
        uint16 vss = c->vsync_start, vse = c->vsync_end, vt = c->vtotal;
        for (;;) {
            if (cea_timing_match(m, c, vss, vse, vt))
                return c;
            if (vt >= lim)
                break;
            vss++; vse++; vt++;
        }
    }
    return NULL;
}
static const struct cea_mode_entry *hdmi_vic_match(const struct radeon_mode *m)
{
    if (!m->clock)
        return NULL;
    for (unsigned i = 0; i < sizeof(hdmi_4k_modes) / sizeof(hdmi_4k_modes[0]); i++) {
        const struct cea_mode_entry *c = &hdmi_4k_modes[i];
        if (cea_clock_match(m, c) &&
            cea_timing_match(m, c, c->vsync_start, c->vsync_end, c->vtotal))
            return c;
    }
    return NULL;
}

/* --- AVI infoframe (drm_hdmi_avi_infoframe_from_display_mode,
 *     hdmi_avi_infoframe_pack; radeon output_csc = BYPASS, so no
 *     quantization range is set) --- */
static void avi_infoframe(const struct radeon_mode *m, uint8 buf[17], int *vic_out)
{
    const uint8 *db[CEA_MAX_DB];
    int n = cea_dbs(db);
    BOOL has_hdmi_infoframe = FALSE, hdmi2 = FALSE;
    uint8 vics[64];
    int nvics = 0;

    for (int i = 0; i < n; i++) {
        const uint8 *d = db[i];
        if (db_is_hdmi_vsdb(d)) {
            if (DB_LEN(d) >= 8 && (d[8] & 0x20))   /* HDMI_Video_present */
                has_hdmi_infoframe = TRUE;
        } else if (db_is_hf(d)) {                   /* drm_parse_hdmi_forum_scds */
            has_hdmi_infoframe = TRUE;
            if (d[6] & 0x80)                        /* SCDC present */
                hdmi2 = TRUE;
        } else if (DB_TAG(d) == 2) {                /* video data block */
            for (int k = 1; k <= DB_LEN(d) && nvics < 64; k++) {
                int svd = d[k];
                int vic = ((svd >= 1 && svd <= 64) || (svd >= 129 && svd <= 192)) ? (svd & 127) : svd;
                vics[nvics++] = (uint8)(cea_valid_vic(vic) ? vic : 0);
            }
        } else if (db_is_ext(d, 14)) {              /* Y420VDB */
            for (int k = 2; k <= DB_LEN(d); k++) {
                int svd = d[k];
                int vic = ((svd >= 1 && svd <= 64) || (svd >= 129 && svd <= 192)) ? (svd & 127) : svd;
                if (cea_valid_vic(vic))
                    hdmi2 = TRUE;                   /* YCbCr 4:2:0 */
            }
        } else if (db_is_ext(d, 15)) {              /* Y420CMDB */
            int map_len = DB_LEN(d) - 1;
            BOOL map = map_len == 0;
            for (int k = 0; k < map_len && k < 8; k++)
                if (d[2 + k])
                    map = TRUE;
            if (map)
                hdmi2 = TRUE;
        }
    }

    const struct cea_mode_entry *hv = has_hdmi_infoframe ? hdmi_vic_match(m) : NULL;
    const struct cea_mode_entry *cv = hv ? NULL : cea_match(m);
    int vic = cv ? cv->vic : 0;
    int aspect = cv ? cv->aspect : hv ? hv->aspect : 0;
    if (aspect > 2)                     /* > HDMI_PICTURE_ASPECT_16_9 */
        aspect = 0;
    if (!hdmi2 && vic > 64) {           /* vic_for_avi_infoframe() */
        BOOL in_vdb = FALSE;
        for (int i = 0; i < nvics; i++)
            if (vics[i] == vic)
                in_vdb = TRUE;
        if (!in_vdb)
            vic = 0;
    }

    memset(buf, 0, 17);
    buf[0] = 0x82;                      /* HDMI_INFOFRAME_TYPE_AVI */
    buf[1] = 2;                         /* version */
    buf[2] = 13;                        /* HDMI_AVI_INFOFRAME_SIZE */
    /* PB1: RGB, active format present (active aspect = picture, 8),
     * underscan (2); PB2: picture aspect, active aspect */
    buf[4] = (uint8)(2 | (1 << 4));
    buf[5] = (uint8)(((aspect & 3) << 4) | 8);
    buf[6] = 0;                         /* PB3: no ITC, default quantization */
    buf[7] = (uint8)(vic & 0x7f);       /* PB4: VIC */
    buf[8] = 0;                         /* PB5: limited YCC range, graphics, no repetition */
    uint8 sum = 0;
    for (int i = 0; i < 17; i++)
        sum = (uint8)(sum + buf[i]);
    buf[3] = (uint8)(256 - sum);
    *vic_out = vic;
}

/* --- ACR (radeon_audio_acr, radeon_audio_calc_cts) --- */
struct hdmi_acr { uint32 clock; int n32, cts32, n44, cts44, n48, cts48; };
static uint32 gcd_u32(uint32 a, uint32 b)
{
    while (b) { uint32 t = a % b; a = b; b = t; }
    return a;
}
static void acr_calc(uint32 clock, int *CTS, int *N, int freq)
{
    int n = 128 * freq, cts = (int)(clock * 1000);
    uint32 div = gcd_u32((uint32)n, (uint32)cts);
    n /= (int)div;
    cts /= (int)div;
    unsigned long mul = (unsigned long)(((128 * freq / 1000) + (n - 1)) / n);
    n *= (int)mul;
    cts *= (int)mul;
    if (n < (128 * freq / 1500) || n > (128 * freq / 300))
        DRAD("kms: HDMI audio: calculated ACR N %d for %d Hz is outside the spec", n, freq);
    *N = n;
    *CTS = cts;
}
static void acr_for(uint32 clock, struct hdmi_acr *a)
{
    static const struct hdmi_acr tab[] = {
        /*  clock    N32  CTS32    N44  CTS44   N48  CTS48 */
        {  25175,  4096,  25175, 28224, 125875, 6144,  25175 },
        {  25200,  4096,  25200,  6272,  28000, 6144,  25200 },
        {  27000,  4096,  27000,  6272,  30000, 6144,  27000 },
        {  27027,  4096,  27027,  6272,  30030, 6144,  27027 },
        {  54000,  4096,  54000,  6272,  60000, 6144,  54000 },
        {  54054,  4096,  54054,  6272,  60060, 6144,  54054 },
        {  74176,  4096,  74176,  5733,  75335, 6144,  74176 },
        {  74250,  4096,  74250,  6272,  82500, 6144,  74250 },
        { 148352,  4096, 148352,  5733, 150670, 6144, 148352 },
        { 148500,  4096, 148500,  6272, 165000, 6144, 148500 },
    };
    for (unsigned i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if (tab[i].clock == clock) {
            *a = tab[i];
            return;
        }
    a->clock = clock;
    acr_calc(clock, &a->cts32, &a->n32, 32000);
    acr_calc(clock, &a->cts44, &a->n44, 44100);
    acr_calc(clock, &a->cts48, &a->n48, 48000);
}

/* radeon_audio_init(): all pins off */
static void audio_init(void)
{
    if (!hdmi_audio_dce())
        return;
    for (int p = 0; p < audio_num_pins(); p++)
        audio_enable(p, FALSE);
    K.audio_pin = -1;
}

/* dce6_audio_get_pin(): the first connected pin (port connectivity not
 * "none"); one output is driven, so no other encoder holds a pin */
static int audio_get_pin(void)
{
    if (audio_dce5()) return 0; /* r600_audio_get_pin */
    for (int p = 0; p < audio_num_pins(); p++) {
        uint32 cfg = az_rreg(p, AZ_CONFIGURATION_DEFAULT);
        if (audio_si() ? si_azalia_connected(cfg) : ((cfg >> 30) & 3) != 1)
            return p;
    }
    DRAD("kms: HDMI audio: no connected audio pins found");
    return -1;
}

/* radeon_audio_detect() for the output in use */
static void audio_detect(void)
{
    if (!hdmi_audio_dce())
        return;
    if (!K.digital) {                   /* radeon_encoder_is_digital() */
        K.has_audio = FALSE;
        DRAD("kms: audio: off (analog output)");
        return;
    }
    K.has_audio = edid_has_audio();
    /* DCE5 HDMI only; leave native DP and DVI audio disabled. */
    if (audio_dce5() && get_encoder_mode()!=ATOM_ENCODER_MODE_HDMI)
        K.has_audio=FALSE;
    if (audio_si() && K.has_audio) {
        int em = get_encoder_mode();
        if (em != ATOM_ENCODER_MODE_HDMI && !ENCODER_MODE_IS_DP(em)) K.has_audio = FALSE;
    }
    if (K.has_audio) {
        int em = get_encoder_mode();
        if (K.audio_pin < 0)
            K.audio_pin = audio_get_pin();
        if (audio_si()) {
            if (K.audio_pin < 0) { K.has_audio = FALSE; return; }
            audio_enable(K.audio_pin, FALSE);
            DRAD("kms: SI audio: selected AZ pin %d, activation deferred until mode commit", K.audio_pin);
        } else audio_enable(K.audio_pin, TRUE);
        DRAD("kms: audio: monitor with audio, AZ pin %d %s%s", K.audio_pin,
             audio_si() ? "prepared" : "on",
             em == ATOM_ENCODER_MODE_HDMI ? " (HDMI)" :
             ENCODER_MODE_IS_DP(em) ? " (DisplayPort)" :
             " (DVI mode: no HDMI VSDB, so no audio data is sent)");
    } else {
        audio_enable(K.audio_pin, FALSE);
        K.audio_pin = -1;
        DRAD("kms: audio: off (the monitor reports no audio)");
    }
}

/* radeon_audio_write_speaker_allocation (dce6_afmt_hdmi_/dp_write_speaker_
 * allocation), radeon_audio_write_sad_regs (dce6_afmt_write_sad_regs),
 * radeon_audio_write_latency_fields (dce6_afmt_write_latency_fields) */
static void audio_write_pin(BOOL dp)
{
    const uint8 *db[CEA_MAX_DB];
    int n = cea_dbs(db), pin = K.audio_pin;
    uint32 t;

    if (pin < 0)                        /* !dig->pin */
        return;
    const uint8 *spk = NULL;
    for (int i = 0; i < n && !spk; i++)
        if (DB_TAG(db[i]) == 4 && DB_LEN(db[i]) == 3)
            spk = db[i] + 1;
    t = az_rreg(pin, AZ_CHANNEL_SPEAKER);
    if (dp) {
        t &= ~(AZ_HDMI_CONNECTION | AZ_SPEAKER_ALLOCATION_MASK);
        t |= AZ_DP_CONNECTION;
    } else {
        t &= ~(AZ_DP_CONNECTION | AZ_SPEAKER_ALLOCATION_MASK);
        t |= AZ_HDMI_CONNECTION;
    }
    t |= spk ? (spk[0] & 0x7fu) : 5u;               /* 5: stereo */
    az_wreg(pin, AZ_CHANNEL_SPEAKER, t);


    /* dce6_afmt_write_sad_regs() -- only when there are SADs
     * (radeon_audio_write_sad_regs returns for sad_count <= 0) */
    const uint8 *sad = NULL;
    int nsad = 0;
    for (int i = 0; i < n && !sad; i++)
        if (DB_TAG(db[i]) == 1) {
            sad = db[i] + 1;
            nsad = DB_LEN(db[i]) / 3;
        }
    if (nsad > 0) {
        static const uint8 reg_type[12][2] = {      /* descriptor reg, HDMI coding type */
            { 0x28, 1 }, { 0x29, 2 }, { 0x2A, 3 }, { 0x2B, 4 }, { 0x2C, 5 }, { 0x2D, 6 },
            { 0x2E, 7 }, { 0x2F, 8 }, { 0x31, 10 }, { 0x32, 11 }, { 0x33, 12 }, { 0x35, 14 } };
        for (int r = 0; r < 12; r++) {
            uint32 value = 0;
            uint8 stereo_freqs = 0;
            int max_channels = -1;
            for (int j = 0; j < nsad; j++) {
                const uint8 *s3 = sad + j * 3;
                int format = (s3[0] & 0x78) >> 3, channels = s3[0] & 7;
                uint8 freq = s3[1] & 0x7f, byte2 = s3[2];
                if (format == reg_type[r][1]) {
                    if (channels > max_channels) {
                        value = (uint32)(channels & 7) | ((uint32)byte2 << 16) |
                                ((uint32)freq << 8);
                        max_channels = channels;
                    }
                    if (format == 1)
                        stereo_freqs |= freq;
                    else
                        break;
                }
            }
            value |= (uint32)stereo_freqs << 24;
            az_wreg(pin, reg_type[r][0], value);
        }
    }

    /* dce6_afmt_write_latency_fields(), progressive mode */
    t = audio_dce5()?0xffffu:0; /* Linux dce4: unsupported latency */
    for (int i = 0; i < n; i++)
        if (db_is_hdmi_vsdb(db[i]) && DB_LEN(db[i]) >= 10 && (db[i][8] & 0x80))
            t = db[i][9] | ((uint32)db[i][10] << 8);
    az_wreg(pin, AZ_RESPONSE_LIPSYNC, t);
}

/* radeon_audio_set_avi_packet() -> evergreen_set_avi_packet() */
static void audio_set_avi_packet(const struct radeon_mode *m, uint32 o, const char *what)
{
    uint8 avi[17];
    int vic = 0;
    avi_infoframe(m, avi, &vic);
    const uint8 *f = avi + 3;
    WREG32(AFMT_AVI_INFO0 + o, f[0] | (f[1] << 8) | (f[2] << 16) | ((uint32)f[3] << 24));
    WREG32(AFMT_AVI_INFO1 + o, f[4] | (f[5] << 8) | (f[6] << 16) | ((uint32)f[7] << 24));
    WREG32(AFMT_AVI_INFO2 + o, f[8] | (f[9] << 8) | (f[10] << 16) | ((uint32)f[11] << 24));
    WREG32(AFMT_AVI_INFO3 + o, f[12] | (f[13] << 8) | ((uint32)avi[1] << 24));
    WREG32(HDMI_INFOFRAME_CONTROL1 + o,
           (RREG32(HDMI_INFOFRAME_CONTROL1 + o) & ~HDMI_AVI_INFO_LINE_MASK) | 2);
    DRAD("kms: %s: AVI infoframe VIC %d, picture aspect %s", what, vic,
         (avi[5] >> 4) == 1 ? "4:3" : (avi[5] >> 4) == 2 ? "16:9" : "none");
}

/* dce4_set_audio_packet() + dce6_afmt_select_pin() */
static void audio_set_audio_packet(uint32 o)
{
    WREG32(AFMT_INFOFRAME_CONTROL0 + o, AFMT_AUDIO_INFO_UPDATE);
    WREG32(AFMT_60958_0 + o, 1u << 20);                       /* channel L = 1 */
    WREG32(AFMT_60958_1 + o, 2u << 20);                       /* channel R = 2 */
    WREG32(AFMT_60958_2 + o, 3u | (4u << 4) | (5u << 8) | (6u << 12) | (7u << 16) | (8u << 20));
    WREG32(AFMT_AUDIO_PACKET_CONTROL2 + o, 0xffu << 8);       /* all channels */
    WREG32(HDMI_AUDIO_PACKET_CONTROL + o, (1u << 4) | (3u << 16)); /* delay, 3 per line */
    WREG32(AFMT_AUDIO_PACKET_CONTROL + o, RREG32(AFMT_AUDIO_PACKET_CONTROL + o) |
           AFMT_RESET_FIFO_WHEN_AUDIO_DIS | AFMT_60958_CS_UPDATE);
}
static void audio_select_pin(uint32 o)
{
    if (audio_dce5() || K.audio_pin < 0) /* DCE4/5 have no DCE6 pin mux */
        return;
    WREG32(AFMT_AUDIO_SRC_CONTROL + o, (uint32)K.audio_pin & 7);
}

/* radeon_audio_hdmi_mode_set() with dce6_hdmi_funcs */
static void audio_hdmi_mode_set(const struct radeon_mode *m)
{
    int dig = cur_enc()->dig_encoder;
    if (dig < 0)
        return;
    uint32 o = afmt_offset(dig);
    BOOL audio = K.has_audio;           /* connector->display_info.has_audio */
    uint32 phase=24000;

    if (audio) {
        /* dce4_set_mute(true) */
        WREG32(HDMI_GC + o, RREG32(HDMI_GC + o) | HDMI_GC_AVMUTE);

        audio_write_pin(FALSE);

        /* dce4_hdmi_audio_set_dto selects a wallclock ratio on DCE5;
         * DCE6/8 retain 24 MHz phase. */
        if (audio_dce5()) {
            uint32 ratio;
            phase=radeon_dce5_dto_phase(m->clock,&ratio);
            WREG32(DCCG_AUDIO_DTO0_CNTL,
                   radeon_dce5_dto_control(RREG32(DCCG_AUDIO_DTO0_CNTL),ratio));
        }
        WREG32(DCCG_AUDIO_DTO_SOURCE, audio_si() ?
               si_azalia_dto_source(RREG32(DCCG_AUDIO_DTO_SOURCE), (unsigned)K.crtc_id, FALSE) :
               (uint32)K.crtc_id & 7);
        WREG32(DCCG_AUDIO_DTO0_PHASE, phase);
        WREG32(DCCG_AUDIO_DTO0_MODULE, m->clock);

        /* dce4_set_vbi_packet() */
        WREG32(HDMI_VBI_PACKET_CONTROL + o, HDMI_NULL_SEND | HDMI_GC_SEND | HDMI_GC_CONT);
    }

    /* dce4_hdmi_set_color_depth(), bpc 8: deep colour off */
    WREG32(HDMI_CONTROL + o,
           RREG32(HDMI_CONTROL + o) & ~(HDMI_DEEP_COLOR_ENABLE | HDMI_DEEP_COLOR_DEPTH_MASK));

    if (audio) {
        /* evergreen_hdmi_update_acr(), bpc 8: CTS from the registers */
        struct hdmi_acr a;
        acr_for(m->clock, &a);
        WREG32(HDMI_ACR_PACKET_CONTROL + o, HDMI_ACR_SOURCE | HDMI_ACR_AUTO_SEND);
        WREG32(HDMI_ACR_32_0 + o, ((uint32)a.cts32 & 0xfffff) << 12);
        WREG32(HDMI_ACR_32_1 + o, (uint32)a.n32);
        WREG32(HDMI_ACR_44_0 + o, ((uint32)a.cts44 & 0xfffff) << 12);
        WREG32(HDMI_ACR_44_1 + o, (uint32)a.n44);
        WREG32(HDMI_ACR_48_0 + o, ((uint32)a.cts48 & 0xfffff) << 12);
        WREG32(HDMI_ACR_48_1 + o, (uint32)a.n48);

        audio_set_audio_packet(o);
        audio_select_pin(o);
        if (audio_dce5() || audio_si()) {
            BOOL clocks_ok=RREG32(DCCG_AUDIO_DTO0_PHASE)==phase &&
                RREG32(DCCG_AUDIO_DTO0_MODULE)==m->clock &&
                (RREG32(DCCG_AUDIO_DTO_SOURCE)&0x17u)==((uint32)K.crtc_id&7u);
            BOOL acr_ok=(RREG32(HDMI_ACR_32_0+o)>>12)==(uint32)a.cts32 &&
                (RREG32(HDMI_ACR_44_0+o)>>12)==(uint32)a.cts44 &&
                (RREG32(HDMI_ACR_48_0+o)>>12)==(uint32)a.cts48 &&
                (RREG32(HDMI_ACR_32_1+o)&0xfffffu)==(uint32)a.n32 &&
                (RREG32(HDMI_ACR_44_1+o)&0xfffffu)==(uint32)a.n44 &&
                (RREG32(HDMI_ACR_48_1+o)&0xfffffu)==(uint32)a.n48;
            DRAD("kms: %s DTO readback %s, ACR N/CTS readback %s (registers only)",
                 audio_si()?"DCE6":"DCE5",clocks_ok?"PASS":"FAIL",acr_ok?"PASS":"FAIL");
        }

        DRAD("kms: HDMI audio: DIG%d, AZ pin %d, audio clock %lu/%lu, ACR N/CTS 32k %d/%d, "
             "44.1k %d/%d, 48k %d/%d", dig, K.audio_pin, (unsigned long)phase, (unsigned long)m->clock,
             a.n32, a.cts32, a.n44, a.cts44, a.n48, a.cts48);
    }

    audio_set_avi_packet(m, o, audio ? "HDMI" : "HDMI (no audio: infoframe only)");

    if (audio)                          /* dce4_set_mute(false) */
        WREG32(HDMI_GC + o, RREG32(HDMI_GC + o) & ~HDMI_GC_AVMUTE);
}

/* radeon_audio_decode_dfs_div() */
static uint32 audio_decode_dfs_div(uint32 div)
{
    if (div >= 8 && div < 64)
        return (div - 8) * 25 + 200;
    if (div >= 64 && div < 96)
        return (div - 64) * 50 + 1600;
    if (div >= 96 && div < 128)
        return (div - 96) * 100 + 3200;
    return 0;
}

/* radeon_audio_dp_mode_set() with dce6_dp_funcs (only with audio) */
static void audio_dp_mode_set(const struct radeon_mode *m)
{
    int dig = cur_enc()->dig_encoder;
    if (dig < 0 || !K.has_audio)
        return;
    uint32 o = afmt_offset(dig);
    uint32 clock = K.vco_freq * 10;     /* radeon_audio_set_dto(rdev->clock.vco_freq * 10) */

    audio_write_pin(TRUE);

    /* dce6_dp_audio_set_dto(): DTO1 */
    WREG32(DCCG_AUDIO_DTO_SOURCE, audio_si() ?
           si_azalia_dto_source(RREG32(DCCG_AUDIO_DTO_SOURCE), (unsigned)K.crtc_id, TRUE) :
           DCCG_AUDIO_DTO_SEL | ((uint32)K.crtc_id & 7));
    if (IS_DCE8) {
        uint32 div = audio_decode_dfs_div((RREG32(DENTIST_DISPCLK_CNTL) >> 24) & 0x7f);
        if (div)
            clock = clock * 100 / div;
        WREG32(DCE8_DCCG_AUDIO_DTO1_PHASE, 24000);
        WREG32(DCE8_DCCG_AUDIO_DTO1_MODULE, clock);
    } else {
        WREG32(DCCG_AUDIO_DTO1_PHASE, 24000);
        WREG32(DCCG_AUDIO_DTO1_MODULE, clock);
    }

    audio_set_audio_packet(o);
    audio_select_pin(o);
    audio_set_avi_packet(m, o, "DP audio");
    DRAD("kms: DP audio: DIG%d, AZ pin %d, audio clock DTO1 24000/%lu",
         dig, K.audio_pin, (unsigned long)clock);
}

/* evergreen_dp_enable() on DCE6/DCE8 (no N base multiple there) */
static void audio_dp_enable(BOOL on)
{
    int dig = cur_enc()->dig_encoder;
    if (dig < 0)
        return;
    uint32 o = afmt_offset(dig);
    if (on && K.has_audio) {
        WREG32(AFMT_AUDIO_PACKET_CONTROL + o,
               RREG32(AFMT_AUDIO_PACKET_CONTROL + o) | AFMT_AUDIO_SAMPLE_SEND);
        WREG32(EVERGREEN_DP_SEC_TIMESTAMP + o, 1);          /* timestamp mode 1 */
        WREG32(EVERGREEN_DP_SEC_CNTL + o, DP_SEC_ASP_ENABLE | DP_SEC_ATP_ENABLE |
               DP_SEC_AIP_ENABLE | DP_SEC_STREAM_ENABLE);
    } else {
        WREG32(EVERGREEN_DP_SEC_CNTL + o, 0);
        WREG32(AFMT_AUDIO_PACKET_CONTROL + o,
               RREG32(AFMT_AUDIO_PACKET_CONTROL + o) & ~AFMT_AUDIO_SAMPLE_SEND);
    }
}

/* evergreen_hdmi_enable() */
static void audio_hdmi_enable(BOOL on)
{
    int dig = cur_enc()->dig_encoder;
    if (dig < 0)
        return;
    uint32 o = afmt_offset(dig);
    if (on) {
        if (K.has_audio) {
            WREG32(HDMI_INFOFRAME_CONTROL0 + o, HDMI_AVI_INFO_SEND | HDMI_AVI_INFO_CONT |
                   HDMI_AUDIO_INFO_SEND | HDMI_AUDIO_INFO_CONT);
            WREG32(AFMT_AUDIO_PACKET_CONTROL + o,
                   RREG32(AFMT_AUDIO_PACKET_CONTROL + o) | AFMT_AUDIO_SAMPLE_SEND);
            if (audio_dce5()) {
                uint32 af=RREG32(AFMT_AUDIO_PACKET_CONTROL+o),inf=RREG32(HDMI_INFOFRAME_CONTROL0+o);
                DRAD("kms: DCE5 HDMI packet enable DIG%d: AFMT %08lx infoframes %08lx (%s; stream not tested)",
                     dig,(unsigned long)af,(unsigned long)inf,
                     (af&AFMT_AUDIO_SAMPLE_SEND) && (inf&0x33u)==0x33u?"readback PASS":"readback FAIL");
            }
        } else {
            WREG32(HDMI_INFOFRAME_CONTROL0 + o, HDMI_AVI_INFO_SEND | HDMI_AVI_INFO_CONT);
            WREG32(AFMT_AUDIO_PACKET_CONTROL + o,
                   RREG32(AFMT_AUDIO_PACKET_CONTROL + o) & ~AFMT_AUDIO_SAMPLE_SEND);
        }
    } else {
        WREG32(AFMT_AUDIO_PACKET_CONTROL + o,
               RREG32(AFMT_AUDIO_PACKET_CONTROL + o) & ~AFMT_AUDIO_SAMPLE_SEND);
        WREG32(HDMI_INFOFRAME_CONTROL0 + o, 0);
    }
}

/* radeon_audio_dpms(): HDMI or DP encoder mode (DCE6/DCE8) */
static void audio_dpms(BOOL on)
{
    if (!hdmi_audio_dce())
        return;
    int em = get_encoder_mode();
    if (em == ATOM_ENCODER_MODE_HDMI)
        audio_hdmi_enable(on);
    else if (!audio_dce5() && ENCODER_MODE_IS_DP(em))
        audio_dp_enable(on);
}

/* ---------------------------------------------------------------------
 * Encoder dpms / prepare / mode_set / commit
 * --------------------------------------------------------------------- */
/* radeon_atom_encoder_dpms_dig() for DCE4+ (DCE5+ incl. panel mode) */
/* DIG backends whose enable bit cayman_single_output() cleared (stale
 * firmware output). The ATOM encoder/transmitter tables do not set it
 * again, so a later switch to that output (RadeonInfo manual selection,
 * HPD) restores the saved value before the encoder is enabled. */
static uint32 g_dig_be_off[6];
static uint8 g_dig_be_off_mask;
static void dig_be_restore(int dig)
{
    if (dig < 0 || dig >= 6 || !(g_dig_be_off_mask & (1u << dig))) return;
    uint32 o = radeon_dce5_dig_offset((unsigned)dig);
    WREG32(0x7144 + o, g_dig_be_off[dig]);
    uint32 rb = RREG32(0x7144 + o);
    g_dig_be_off_mask &= (uint8)~(1u << dig);
    DRAD("kms: DIG%d backend enable restored for this output %s (%08lx)", dig,
         rb != 0xffffffffu && (rb & 1u) ? "PASS" : "FAIL", (unsigned long)rb);
}

static void encoder_dpms_dig(BOOL on)
{
    BOOL dp = ENCODER_MODE_IS_DP(get_encoder_mode());
    if (on) {
        dig_be_restore(cur_enc()->dig_encoder);
        if (IS_DCE5) {
            dig_encoder_setup(ATOM_ENCODER_CMD_SETUP, 0);
            dig_encoder_setup(ATOM_ENCODER_CMD_SETUP_PANEL_MODE, K.panel_mode);
        } else {
            dig_encoder_setup(ATOM_ENCODER_CMD_SETUP, 0);
        }
        dig_transmitter_setup(ATOM_TRANSMITTER_ACTION_ENABLE, 0, 0);
        if (dp) {
            dp_link_train();
            dig_encoder_setup(ATOM_ENCODER_CMD_DP_VIDEO_ON, 0);
        }
    } else {
        if (dp)
            dig_encoder_setup(ATOM_ENCODER_CMD_DP_VIDEO_OFF, 0);
        if (dp)
            dp_set_rx_power_state(DP_SET_POWER_D3);
        dig_transmitter_setup(ATOM_TRANSMITTER_ACTION_DISABLE, 0, 0);
    }
}

/* radeon_atom_encoder_dpms() */
static void encoder_dpms(BOOL on)
{
    struct kms_encoder *e = cur_enc();
    /* DCE6: disable endpoint before changing the link, enable only after
     * ATOM transmitter + DTO/AFMT programming and packet enable.  DCE5/8
     * keep their existing sequence. */
    if (enc_is_dig(e) && audio_si()) {
        if (!on) { audio_enable(K.audio_pin, FALSE); audio_dpms(FALSE); }
        encoder_dpms_dig(on);
        if (on && !g_atom_failed) {
            audio_dpms(TRUE);
            int em = get_encoder_mode();
            if (K.has_audio && K.audio_pin >= 0 &&
                (em == ATOM_ENCODER_MODE_HDMI || ENCODER_MODE_IS_DP(em))) {
                audio_enable(K.audio_pin, TRUE);
                uint32 hp = az_rreg(K.audio_pin, AZ_HOT_PLUG_CONTROL);
                BOOL ok = hp != 0xffffffffu && (hp & AZ_AUDIO_ENABLED);
                DRAD("kms: SI AZ pin %d enable readback %08lx %s", K.audio_pin,
                     (unsigned long)hp, ok ? "PASS" : "FAIL");
                if (!ok) { audio_enable(K.audio_pin, FALSE); audio_dpms(FALSE); }
            }
        } else if (on) { audio_enable(K.audio_pin, FALSE); audio_dpms(FALSE); }
    } else if (enc_is_dig(e)) {
        audio_dpms(on);
        encoder_dpms_dig(on);
    } else if (enc_is_dac(e)) {
        if (IS_DCE5)
            dac_setup(on ? ATOM_ENABLE : ATOM_DISABLE);
        else
            dac_output_control(on ? ATOM_ENABLE : ATOM_DISABLE);
    }
}

/* ---------------------------------------------------------------------
 * CRTC (atombios_crtc.c)
 * --------------------------------------------------------------------- */
static void crtc_simple(int table_index, int state)
{
    union { ENABLE_CRTC_PS_ALLOCATION p; ARGS_PAD; } args;
    memset(&args, 0, sizeof(args));
    args.p.ucCRTC = (u8)K.crtc_id;
    args.p.ucEnable = (u8)state;
    exec_table(table_index, &args, sizeof(args));
}
#define lock_crtc(s)          crtc_simple(GetIndexIntoMasterTable(COMMAND, UpdateCRTC_DoubleBufferRegisters), (s))
#define enable_crtc(s)        crtc_simple(GetIndexIntoMasterTable(COMMAND, EnableCRTC), (s))
#define enable_crtc_memreq(s) crtc_simple(GetIndexIntoMasterTable(COMMAND, EnableCRTCMemReq), (s))

static const uint32 vga_control_regs[6] = {
    AVIVO_D1VGA_CONTROL, AVIVO_D2VGA_CONTROL, EVERGREEN_D3VGA_CONTROL,
    EVERGREEN_D4VGA_CONTROL, EVERGREEN_D5VGA_CONTROL, EVERGREEN_D6VGA_CONTROL,
};

static void blank_crtc(int state)
{
    union { BLANK_CRTC_PS_ALLOCATION p; ARGS_PAD; } args;
    int index = GetIndexIntoMasterTable(COMMAND, BlankCRTC);
    uint32 vga_control = 0;

    memset(&args, 0, sizeof(args));
    if (IS_DCE8) {
        vga_control = RREG32(vga_control_regs[K.crtc_id]);
        WREG32(vga_control_regs[K.crtc_id], vga_control | 1);
    }
    args.p.ucCRTC = (u8)K.crtc_id;
    args.p.ucBlanking = (u8)state;
    exec_table(index, &args, sizeof(args));
    if (IS_DCE8)
        WREG32(vga_control_regs[K.crtc_id], vga_control);
}

static void powergate_crtc(int state)
{
    union { ENABLE_DISP_POWER_GATING_PARAMETERS_V2_1 p; ARGS_PAD; } args;
    memset(&args, 0, sizeof(args));
    args.p.ucDispPipeId = (u8)K.crtc_id;
    args.p.ucEnable = (u8)state;
    exec_table(GetIndexIntoMasterTable(COMMAND, EnableDispPowerGating), &args, sizeof(args));
}

/* atombios_crtc_dpms() */
static void crtc_dpms(BOOL on)
{
    BOOL dce3_not6 = !IS_DCE6;      /* ASIC_IS_DCE3 && !ASIC_IS_DCE6 */
    if (on) {
        enable_crtc(ATOM_ENABLE);
        if (dce3_not6)
            enable_crtc_memreq(ATOM_ENABLE);
        blank_crtc(ATOM_DISABLE);
    } else {
        blank_crtc(ATOM_ENABLE);
        if (dce3_not6)
            enable_crtc_memreq(ATOM_DISABLE);
        enable_crtc(ATOM_DISABLE);
    }
}

/* atombios_set_crtc_dtd_timing(), no borders */
static void set_crtc_dtd_timing(const struct radeon_mode *m)
{
    union { SET_CRTC_USING_DTD_TIMING_PARAMETERS p; ARGS_PAD; } args;
    u16 misc = 0;

    memset(&args, 0, sizeof(args));
    args.p.usH_Size = cpu_to_le16(m->hdisplay);
    args.p.usH_Blanking_Time = cpu_to_le16((u16)(m->htotal - m->hdisplay));
    args.p.usV_Size = cpu_to_le16(m->vdisplay);
    args.p.usV_Blanking_Time = cpu_to_le16((u16)(m->vtotal - m->vdisplay));
    args.p.usH_SyncOffset = cpu_to_le16((u16)(m->hsync_start - m->hdisplay));
    args.p.usH_SyncWidth = cpu_to_le16((u16)(m->hsync_end - m->hsync_start));
    args.p.usV_SyncOffset = cpu_to_le16((u16)(m->vsync_start - m->vdisplay));
    args.p.usV_SyncWidth = cpu_to_le16((u16)(m->vsync_end - m->vsync_start));
    args.p.ucH_Border = 0;
    args.p.ucV_Border = 0;
    if (m->flags & RADEON_MODE_NVSYNC) misc |= ATOM_VSYNC_POLARITY;
    if (m->flags & RADEON_MODE_NHSYNC) misc |= ATOM_HSYNC_POLARITY;
    args.p.susModeMiscInfo.usAccess = cpu_to_le16(misc);
    args.p.ucCRTC = (u8)K.crtc_id;
    exec_table(GetIndexIntoMasterTable(COMMAND, SetCRTC_UsingDTDTiming), &args, sizeof(args));
}

/* atombios_overscan_setup(), RMX_OFF, no borders */
static void overscan_setup(void)
{
    union { SET_CRTC_OVERSCAN_PS_ALLOCATION p; ARGS_PAD; } args;
    memset(&args, 0, sizeof(args));
    args.p.ucCRTC = (u8)K.crtc_id;
    exec_table(GetIndexIntoMasterTable(COMMAND, SetCRTC_OverScan), &args, sizeof(args));
}

/* atombios_scaler_setup(), RMX_OFF on AVIVO+ */
static void scaler_setup(void)
{
    union { ENABLE_SCALER_PS_ALLOCATION p; ARGS_PAD; } args;
    memset(&args, 0, sizeof(args));
    args.p.ucScaler = (u8)K.crtc_id;
    args.p.ucEnable = ATOM_SCALER_DISABLE;
    exec_table(GetIndexIntoMasterTable(COMMAND, EnableScaler), &args, sizeof(args));
}

/* atombios_disable_ss(), DCE4 branch (SS off before the PLL changes) */
#define EVERGREEN_P1PLL_SS_CNTL   0x414
#define EVERGREEN_P2PLL_SS_CNTL   0x454
#define   EVERGREEN_PxPLL_SS_EN   (1u << 12)

union enable_ss {
    ENABLE_SPREAD_SPECTRUM_ON_PPLL_V2 v2;
    ENABLE_SPREAD_SPECTRUM_ON_PPLL_V3 v3;
    ARGS_PAD;
};

/* atombios_crtc_program_ss(ATOM_DISABLE) for DCE4/DCE5+ */
static void disable_ss(int pll_id)
{
    union enable_ss args;
    memset(&args, 0, sizeof(args));
    if (IS_DCE5) {
        args.v3.usSpreadSpectrumAmountFrac = cpu_to_le16(0);
        switch (pll_id) {
        case ATOM_PPLL1: args.v3.ucSpreadSpectrumType = ATOM_PPLL_SS_TYPE_V3_P1PLL; break;
        case ATOM_PPLL2: args.v3.ucSpreadSpectrumType = ATOM_PPLL_SS_TYPE_V3_P2PLL; break;
        case ATOM_DCPLL: args.v3.ucSpreadSpectrumType = ATOM_PPLL_SS_TYPE_V3_DCPLL; break;
        default: return;
        }
        args.v3.ucEnable = ATOM_DISABLE;
    } else {
        switch (pll_id) {
        case ATOM_PPLL1: args.v2.ucSpreadSpectrumType = ATOM_PPLL_SS_TYPE_V2_P1PLL; break;
        case ATOM_PPLL2: args.v2.ucSpreadSpectrumType = ATOM_PPLL_SS_TYPE_V2_P2PLL; break;
        case ATOM_DCPLL: args.v2.ucSpreadSpectrumType = ATOM_PPLL_SS_TYPE_V2_DCPLL; break;
        default: return;
        }
        args.v2.ucEnable = ATOM_DISABLE;
    }
    exec_table(GetIndexIntoMasterTable(COMMAND, EnableSpreadSpectrumOnPPLL), &args, sizeof(args));
}

union adjust_pixel_clock {
    ADJUST_DISPLAY_PLL_PS_ALLOCATION v1;
    ADJUST_DISPLAY_PLL_PS_ALLOCATION_V3 v3;
    ARGS_PAD;
};

/* atombios_adjust_pll() for DCE4+ (no SS) */
static uint32 adjust_pll(const struct radeon_mode *m)
{
    struct kms_encoder *e = cur_enc();
    uint32 adjusted_clock = m->clock;
    int encoder_mode = get_encoder_mode();
    uint32 dp_clock = m->clock;
    uint32 clock = m->clock;
    BOOL duallink = is_duallink(m->clock);
    uint8 frev, crev;
    int index = GetIndexIntoMasterTable(COMMAND, AdjustDisplayPll);
    union adjust_pixel_clock args;

    K.pll_flags = 0;
    if (m->clock > 200000)                      /* ASIC_IS_DCE32 */
        K.pll_flags |= RADEON_PLL_PREFER_HIGH_FB_DIV;
    else
        K.pll_flags |= RADEON_PLL_PREFER_LOW_REF_DIV;
    if (IS_DCE8)
        K.pll_flags |= RADEON_PLL_USE_FRAC_FB_DIV;
    if (m->clock > 165000)
        K.pll_flags |= RADEON_PLL_USE_FRAC_FB_DIV;
    if (K.active_device & ATOM_DEVICE_DFP_SUPPORT)
        dp_clock = K.dp_clock;

    if (!atom_parse_cmd_header(K.ctx, index, &frev, &crev))
        return adjusted_clock;
    memset(&args, 0, sizeof(args));
    if (frev != 1)
        return adjusted_clock;
    switch (crev) {
    case 1:
    case 2:
        args.v1.usPixelClock = cpu_to_le16((u16)(clock / 10));
        args.v1.ucTransmitterID = e->id;
        args.v1.ucEncodeMode = (u8)encoder_mode;
        exec_table(index, &args, sizeof(args));
        adjusted_clock = le16_to_cpu(args.v1.usPixelClock) * 10;
        break;
    case 3:
        args.v3.sInput.usPixelClock = cpu_to_le16((u16)(clock / 10));
        args.v3.sInput.ucTransmitterID = e->id;
        args.v3.sInput.ucEncodeMode = (u8)encoder_mode;
        args.v3.sInput.ucDispPllConfig = 0;
        if (ENCODER_MODE_IS_DP(encoder_mode)) {
            args.v3.sInput.ucDispPllConfig |= DISPPLL_CONFIG_COHERENT_MODE;
            args.v3.sInput.usPixelClock = cpu_to_le16((u16)(dp_clock / 10));
        } else if (K.active_device & ATOM_DEVICE_DFP_SUPPORT) {
            args.v3.sInput.ucDispPllConfig |= DISPPLL_CONFIG_COHERENT_MODE;
            if (duallink)
                args.v3.sInput.ucDispPllConfig |= DISPPLL_CONFIG_DUAL_LINK;
        }
        args.v3.sInput.ucExtTransmitterID = 0;
        exec_table(index, &args, sizeof(args));
        adjusted_clock = le32_to_cpu(args.v3.sOutput.ulDispPllFreq) * 10;
        if (args.v3.sOutput.ucRefDiv) {
            K.pll_flags |= RADEON_PLL_USE_FRAC_FB_DIV | RADEON_PLL_USE_REF_DIV;
            K.pll_reference_div = args.v3.sOutput.ucRefDiv;
        }
        if (args.v3.sOutput.ucPostDiv) {
            K.pll_flags |= RADEON_PLL_USE_FRAC_FB_DIV | RADEON_PLL_USE_POST_DIV;
            K.pll_post_div = args.v3.sOutput.ucPostDiv;
        }
        break;
    default:
        DRAD("kms: AdjustDisplayPll %d.%d unknown", frev, crev);
        break;
    }
    return adjusted_clock;
}

/* radeon_display.c: avivo_reduce_ratio, avivo_get_fb_ref_div,
 * radeon_compute_pll_avivo */
static uint32 gcd_u(uint32 a, uint32 b)
{
    while (b) { uint32 t = a % b; a = b; b = t; }
    return a;
}
#define DIV_ROUND_UP(n, d)       (((n) + (d) - 1) / (d))
#define DIV_ROUND_CLOSEST(n, d)  (((n) + (d) / 2) / (d))
static uint32 clamp_u(uint32 v, uint32 lo, uint32 hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void avivo_reduce_ratio(uint32 *nom, uint32 *den, uint32 nom_min, uint32 den_min)
{
    uint32 tmp = gcd_u(*nom, *den);
    *nom /= tmp;
    *den /= tmp;
    if (*nom < nom_min) {
        tmp = DIV_ROUND_UP(nom_min, *nom);
        *nom *= tmp;
        *den *= tmp;
    }
    if (*den < den_min) {
        tmp = DIV_ROUND_UP(den_min, *den);
        *nom *= tmp;
        *den *= tmp;
    }
}

static void avivo_get_fb_ref_div(uint32 nom, uint32 den, uint32 post_div,
                                 uint32 fb_div_max, uint32 ref_div_max,
                                 uint32 *fb_div, uint32 *ref_div)
{
    ref_div_max = clamp_u(100 / post_div, 1, ref_div_max);
    *ref_div = clamp_u(den / post_div, 1, ref_div_max);
    *fb_div = DIV_ROUND_CLOSEST(nom * *ref_div * post_div, den);
    if (*fb_div > fb_div_max) {
        *ref_div = (*ref_div * fb_div_max) / (*fb_div);
        *fb_div = fb_div_max;
    }
}

static void compute_pll_avivo(struct kms_pll *pll, uint32 freq, uint32 *dot_clock_p,
                              uint32 *fb_div_p, uint32 *frac_fb_div_p,
                              uint32 *ref_div_p, uint32 *post_div_p)
{
    uint32 target_clock = (pll->flags & RADEON_PLL_USE_FRAC_FB_DIV) ? freq : freq / 10;
    uint32 fb_div_min, fb_div_max, fb_div;
    uint32 post_div_min, post_div_max, post_div;
    uint32 ref_div_min, ref_div_max, ref_div;
    uint32 post_div_best, diff_best;
    uint32 nom, den;

    fb_div_min = pll->min_feedback_div;
    fb_div_max = pll->max_feedback_div;
    if (pll->flags & RADEON_PLL_USE_FRAC_FB_DIV) {
        fb_div_min *= 10;
        fb_div_max *= 10;
    }
    if (pll->flags & RADEON_PLL_USE_REF_DIV)
        ref_div_min = pll->reference_div;
    else
        ref_div_min = pll->min_ref_div;
    if ((pll->flags & RADEON_PLL_USE_FRAC_FB_DIV) && (pll->flags & RADEON_PLL_USE_REF_DIV))
        ref_div_max = pll->reference_div;
    else if (pll->flags & RADEON_PLL_PREFER_MINM_OVER_MAXP)
        ref_div_max = pll->max_ref_div < 7 ? pll->max_ref_div : 7;
    else
        ref_div_max = pll->max_ref_div;

    if (pll->flags & RADEON_PLL_USE_POST_DIV) {
        post_div_min = pll->post_div;
        post_div_max = pll->post_div;
    } else {
        uint32 vco_min, vco_max;
        if (pll->flags & RADEON_PLL_IS_LCD) {
            vco_min = pll->lcd_pll_out_min;
            vco_max = pll->lcd_pll_out_max;
        } else {
            vco_min = pll->pll_out_min;
            vco_max = pll->pll_out_max;
        }
        if (pll->flags & RADEON_PLL_USE_FRAC_FB_DIV) {
            vco_min *= 10;
            vco_max *= 10;
        }
        post_div_min = vco_min / target_clock;
        if ((target_clock * post_div_min) < vco_min)
            ++post_div_min;
        if (post_div_min < pll->min_post_div)
            post_div_min = pll->min_post_div;
        post_div_max = vco_max / target_clock;
        if ((target_clock * post_div_max) > vco_max)
            --post_div_max;
        if (post_div_max > pll->max_post_div)
            post_div_max = pll->max_post_div;
    }

    nom = target_clock;
    den = pll->reference_freq;
    avivo_reduce_ratio(&nom, &den, fb_div_min, post_div_min);

    post_div_best = (pll->flags & RADEON_PLL_PREFER_MINM_OVER_MAXP) ? post_div_min : post_div_max;
    diff_best = ~0u;
    for (post_div = post_div_min; post_div <= post_div_max; ++post_div) {
        uint32 diff, out;
        avivo_get_fb_ref_div(nom, den, post_div, fb_div_max, ref_div_max, &fb_div, &ref_div);
        out = (pll->reference_freq * fb_div) / (ref_div * post_div);
        diff = target_clock > out ? target_clock - out : out - target_clock;
        if (diff < diff_best || (diff == diff_best &&
            !(pll->flags & RADEON_PLL_PREFER_MINM_OVER_MAXP))) {
            post_div_best = post_div;
            diff_best = diff;
        }
    }
    post_div = post_div_best;
    avivo_get_fb_ref_div(nom, den, post_div, fb_div_max, ref_div_max, &fb_div, &ref_div);
    avivo_reduce_ratio(&fb_div, &ref_div, fb_div_min, ref_div_min);

    if ((pll->flags & RADEON_PLL_USE_FRAC_FB_DIV) && (fb_div % 10)) {
        uint32 m2 = (9 - (fb_div % 10)) * 20 + 50;
        if (m2 > fb_div_min) fb_div_min = m2;
        if (fb_div < fb_div_min) {
            uint32 tmp = DIV_ROUND_UP(fb_div_min, fb_div);
            fb_div *= tmp;
            ref_div *= tmp;
        }
    }

    if (pll->flags & RADEON_PLL_USE_FRAC_FB_DIV) {
        *fb_div_p = fb_div / 10;
        *frac_fb_div_p = fb_div % 10;
    } else {
        *fb_div_p = fb_div;
        *frac_fb_div_p = 0;
    }
    *dot_clock_p = ((pll->reference_freq * *fb_div_p * 10) +
                    (pll->reference_freq * *frac_fb_div_p)) / (ref_div * post_div * 10);
    *ref_div_p = ref_div;
    *post_div_p = post_div;
}

union set_pixel_clock {
    SET_PIXEL_CLOCK_PS_ALLOCATION base;
    PIXEL_CLOCK_PARAMETERS v1;
    PIXEL_CLOCK_PARAMETERS_V2 v2;
    PIXEL_CLOCK_PARAMETERS_V3 v3;
    PIXEL_CLOCK_PARAMETERS_V5 v5;
    PIXEL_CLOCK_PARAMETERS_V6 v6;
    ARGS_PAD;
};

/* atombios_crtc_program_pll(), crev 5 and 6 (DCE4+) */
static void program_pll(int crtc_id, int pll_id, int encoder_mode, int encoder_id,
                        uint32 clock, uint32 ref_div, uint32 fb_div,
                        uint32 frac_fb_div, uint32 post_div)
{
    uint8 frev, crev;
    int index = GetIndexIntoMasterTable(COMMAND, SetPixelClock);
    union set_pixel_clock args;

    memset(&args, 0, sizeof(args));
    if (!atom_parse_cmd_header(K.ctx, index, &frev, &crev))
        return;
    if (frev != 1) { DRAD("kms: SetPixelClock %d.%d unknown", frev, crev); g_atom_failed = TRUE; return; }
    switch (crev) {
    case 5:
        args.v5.ucCRTC = (u8)crtc_id;
        args.v5.usPixelClock = cpu_to_le16((u16)(clock / 10));
        args.v5.ucRefDiv = (u8)ref_div;
        args.v5.usFbDiv = cpu_to_le16((u16)fb_div);
        args.v5.ulFbDivDecFrac = cpu_to_le32(frac_fb_div * 100000);
        args.v5.ucPostDiv = (u8)post_div;
        args.v5.ucMiscInfo = 0;
        if (encoder_mode == ATOM_ENCODER_MODE_HDMI)     /* bpc 8 */
            args.v5.ucMiscInfo |= PIXEL_CLOCK_V5_MISC_HDMI_24BPP;
        args.v5.ucTransmitterID = (u8)encoder_id;
        args.v5.ucEncoderMode = (u8)encoder_mode;
        args.v5.ucPpll = (u8)pll_id;
        break;
    case 6:
        args.v6.ulDispEngClkFreq = cpu_to_le32((uint32)crtc_id << 24 | clock / 10);
        args.v6.ucRefDiv = (u8)ref_div;
        args.v6.usFbDiv = cpu_to_le16((u16)fb_div);
        args.v6.ulFbDivDecFrac = cpu_to_le32(frac_fb_div * 100000);
        args.v6.ucPostDiv = (u8)post_div;
        args.v6.ucMiscInfo = 0;
        if (encoder_mode == ATOM_ENCODER_MODE_HDMI)     /* bpc 8 */
            args.v6.ucMiscInfo |= PIXEL_CLOCK_V6_MISC_HDMI_24BPP;
        args.v6.ucTransmitterID = (u8)encoder_id;
        args.v6.ucEncoderMode = (u8)encoder_mode;
        args.v6.ucPpll = (u8)pll_id;
        break;
    default:
        DRAD("kms: SetPixelClock %d.%d unknown", frev, crev);
        g_atom_failed = TRUE;
        return;
    }
    exec_table(index, &args, sizeof(args));
}

/* atombios_crtc_set_disp_eng_pll() + radeon_atom_disp_eng_pll_init() */
static void disp_eng_pll_init(void)
{
    uint8 frev, crev;
    int index = GetIndexIntoMasterTable(COMMAND, SetPixelClock);
    union set_pixel_clock args;

    memset(&args, 0, sizeof(args));
    if (!atom_parse_cmd_header(K.ctx, index, &frev, &crev) || frev != 1)
        return;
    if (!IS_DCE6)
        disable_ss(ATOM_DCPLL);
    switch (crev) {
    case 5:
        args.v5.ucCRTC = ATOM_CRTC_INVALID;
        args.v5.usPixelClock = cpu_to_le16((u16)K.default_dispclk);
        args.v5.ucPpll = ATOM_DCPLL;
        break;
    case 6:
        args.v6.ulDispEngClkFreq = cpu_to_le32(K.default_dispclk);
        if (IS_DCE8)
            args.v6.ucPpll = ATOM_EXT_PLL1;
        else if (IS_DCE6)
            args.v6.ucPpll = ATOM_PPLL0;
        else
            args.v6.ucPpll = ATOM_DCPLL;
        break;
    default:
        return;
    }
    exec_table(index, &args, sizeof(args));
}

/* radeon_atom_pick_pll() for one active CRTC (no PLL is shared) */
static int pick_pll(void)
{
    BOOL dp = ENCODER_MODE_IS_DP(get_encoder_mode());
    if (IS_DCE8) {
        if (dp && K.dp_extclk)
            return ATOM_PPLL_INVALID;
        return ATOM_PPLL2;              /* CI: PPLL2 first */
    }
    if (dp) {
        if (K.dp_extclk) return ATOM_PPLL_INVALID;
        if (IS_DCE6)     return ATOM_PPLL0;
        if (IS_DCE5)     return ATOM_DCPLL;
    }
    return ATOM_PPLL1;
}

/* atombios_crtc_set_pll() without spread spectrum */
static void crtc_set_pll(const struct radeon_mode *m)
{
    uint32 pll_clock = m->clock, clock = m->clock;
    uint32 ref_div = 0, fb_div = 0, frac_fb_div = 0, post_div = 0;
    struct kms_pll *pll;

    switch (K.pll_id) {
    case ATOM_PPLL1: pll = &K.p1pll; break;
    case ATOM_PPLL2: pll = &K.p2pll; break;
    default:         pll = &K.dcpll; break;
    }
    pll->flags = K.pll_flags;
    pll->reference_div = K.pll_reference_div;
    pll->post_div = K.pll_post_div;
    compute_pll_avivo(pll, K.adjusted_clock, &pll_clock, &fb_div, &frac_fb_div,
                      &ref_div, &post_div);
    disable_ss(K.pll_id);
    program_pll(K.crtc_id, K.pll_id, get_encoder_mode(), cur_enc()->id, clock,
                ref_div, fb_div, frac_fb_div, post_div);
    DRAD("kms: PLL %d: %lu kHz (adjusted %lu) fb %lu.%lu ref %lu post %lu -> %lu kHz",
         K.pll_id, (unsigned long)clock, (unsigned long)K.adjusted_clock,
         (unsigned long)fb_div, (unsigned long)frac_fb_div, (unsigned long)ref_div,
         (unsigned long)post_div, (unsigned long)(pll_clock * 10));
}

/* ---------------------------------------------------------------------
 * Detection
 * --------------------------------------------------------------------- */
static BOOL hpd_sense(uint8 hpd)
{
    if (hpd > 5) return FALSE;
    return (RREG32(DC_HPD1_INT_STATUS + hpd * 0xc) & DC_HPDx_SENSE) != 0;
}

/* pick the connector's encoder for the digital or analog side */
static int encoder_for(const struct kms_connector *c, BOOL digital)
{
    for (int i = 0; i < c->n_enc; i++) {
        const struct kms_encoder *e = &K.enc[c->enc[i]];
        if (digital && enc_is_dig(e)) return c->enc[i];
        if (!digital && enc_is_dac(e)) return c->enc[i];
    }
    return -1;
}

static void set_max_clock(void);
static void build_modes(void);

static BOOL probe_connector(int ci)
{
    struct kms_connector *c = &K.con[ci];
    BOOL have = FALSE;

    if (c->router || c->type == KC_LVDS || c->type == KC_EDP || c->type == KC_TV)
        return FALSE;

    K.dp_sink_type = 0;
    if (c->type == KC_DP) {
        K.ci = ci;
        K.dp_sink_type = dp_encoder_service(ATOM_DP_ACTION_GET_SINK_TYPE, 0, c->ddc.i2c_id, 0);
        if (K.dp_sink_type == CONNECTOR_OBJECT_ID_DISPLAYPORT) {
            u8 dpcd[DP_RECEIVER_CAP_SIZE];
            if (dpcd_read(DP_DPCD_REV, dpcd, DP_RECEIVER_CAP_SIZE) == DP_RECEIVER_CAP_SIZE &&
                dpcd[0] != 0) {
                memcpy(K.dpcd, dpcd, sizeof(dpcd));
                have = read_edid_for(ci, TRUE);
            }
        } else {
            have = read_edid_for(ci, FALSE);    /* passive DVI/HDMI adapter */
        }
    } else {
        have = read_edid_for(ci, FALSE);
    }
    DRAD("kms: connector %d %s (id 0x%04x, ddc 0x%02x, hpd %d%s%s): %s",
         ci, kc_name[c->type], c->conn_id, c->ddc.i2c_id,
         c->hpd == HPD_NONE ? -1 : c->hpd,
         (c->hpd != HPD_NONE && hpd_sense(c->hpd)) ? " sensed" : "",
         c->type == KC_DP ? (K.dp_sink_type == CONNECTOR_OBJECT_ID_DISPLAYPORT
                             ? ", DP sink" : ", adapter") : "",
         have ? "monitor found" : "nothing");
    if (!have)
        return FALSE;

    /* digital or analog (DVI-I): EDID input definition, bit 7 */
    BOOL digital = TRUE;
    if (c->type == KC_VGA)
        digital = FALSE;
    else if (c->type == KC_DVII)
        digital = (K.edid[20] & 0x80) != 0;
    int ei = encoder_for(c, digital);
    if (ei < 0) {
        DRAD("kms: connector %d has no %s encoder", ci, digital ? "digital" : "analog");
        return FALSE;
    }
    K.ci = ci;
    K.ei = ei;
    K.digital = digital;
    K.active_device = K.enc[ei].devices & c->devices &
                      (digital ? ATOM_DEVICE_DFP_SUPPORT : ATOM_DEVICE_CRT_SUPPORT);
    K.is_hdmi = digital && edid_is_hdmi();
    return TRUE;
}

static void kms_copy_text(char *dst, unsigned dst_size, const char *src)
{
    unsigned i = 0;
    if (!dst || !dst_size) return;
    if (src) for (; i + 1 < dst_size && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

static char kms_hex_digit(unsigned v)
{
    return (char)(v < 10 ? '0' + v : 'A' + v - 10);
}

static void edid_monitor_name(const uint8 *edid, char *out, unsigned out_size)
{
    unsigned i, j;
    if (!out || !out_size) return;
    out[0] = 0;
    if (!edid) return;
    for (i = 0; i < 4; i++) {
        const uint8 *d = edid + 54 + i * 18;
        if (d[0] || d[1] || d[2] || d[3] != 0xfc) continue;
        for (j = 0; j + 1 < out_size && j < 13; j++) {
            uint8 c = d[5 + j];
            if (c == 0x0a || c == 0x0d || c == 0) break;
            out[j] = (c >= 0x20 && c <= 0x7e) ? (char)c : ' ';
        }
        while (j && (out[j - 1] == ' ' || out[j - 1] == '\t')) j--;
        out[j] = 0;
        if (j) return;
    }
    /* No monitor-name descriptor: retain a useful, explicitly identified
     * EDID manufacturer/product fallback rather than inventing a model. */
    {
        uint16 m = (uint16)((edid[8] << 8) | edid[9]);
        uint16 p = (uint16)(edid[10] | (edid[11] << 8));
        char id[4];
        unsigned k;
        id[0] = (char)(((m >> 10) & 31) ? (((m >> 10) & 31) + 'A' - 1) : '?');
        id[1] = (char)(((m >> 5) & 31) ? (((m >> 5) & 31) + 'A' - 1) : '?');
        id[2] = (char)((m & 31) ? ((m & 31) + 'A' - 1) : '?');
        id[3] = 0;
        if (out_size < 14) return;
        kms_copy_text(out, out_size, "EDID ");
        for (k = 0; k < 3 && 5 + k + 1 < out_size; k++) out[5 + k] = id[k];
        out[8] = '-';
        out[9] = kms_hex_digit((p >> 12) & 15);
        out[10] = kms_hex_digit((p >> 8) & 15);
        out[11] = kms_hex_digit((p >> 4) & 15);
        out[12] = kms_hex_digit(p & 15);
        out[13] = 0;
    }
}

/* Probe every VBIOS connector while preserving the active KMS transaction.
 * DDC/AUX may toggle only the monitor-detection pins; no encoder or CRTC is
 * programmed and the active scanout route is left unchanged. */
BOOL radeon_kms_refresh_connectors(struct RadeonState *rs)
{
    static struct kms_state saved;
    static struct kms_connector updated[KMS_MAX_CON];
    int i, n;
    if (!K.ok || rs != K.rs) return FALSE;
    saved = K;
    n = saved.n_con;
    if (n > KMS_MAX_CON) n = KMS_MAX_CON;
    for (i = 0; i < n; i++) {
        struct kms_connector c = saved.con[i];
        BOOL sensed = c.hpd != HPD_NONE && hpd_sense(c.hpd);
        BOOL have;
        K = saved;
        have = probe_connector(i);
        c.detected = have || sensed;
        c.edid_valid = have;
        c.digital = have ? K.digital : FALSE;
        c.is_hdmi = have ? K.is_hdmi : FALSE;
        c.edid_blocks = have ? (uint8)K.edid_blocks : 0;
        c.manufacturer = have ? (uint16)((K.edid[8] << 8) | K.edid[9]) : 0;
        c.product = have ? (uint16)(K.edid[10] | (K.edid[11] << 8)) : 0;
        c.max_clock = 0;
        c.monitor[0] = 0;
        if (have) {
            set_max_clock();
            build_modes();
            c.max_clock = K.max_clock;
            edid_monitor_name(K.edid, c.monitor, sizeof(c.monitor));
        }
        updated[i] = c;
    }
    K = saved;
    for (i = 0; i < n; i++) K.con[i] = updated[i];
    return TRUE;
}

/* maximum clock for the output in use (radeon_dvi_mode_valid,
 * radeon_dp_mode_valid_helper, VGA: max_pixel_clock) -- 0.61: own
 * function, also used when the runtime check changes the output */
static void set_max_clock(void)
{
    struct kms_connector *c = cur_con();
    if (!K.digital) {
        K.max_clock = K.max_pixel_clock * 10;
    } else if (get_encoder_mode() == ATOM_ENCODER_MODE_DP) {
        uint32 lanes = K.dpcd[DP_MAX_LANE_COUNT] & DP_MAX_LANE_COUNT_MASK;
        uint32 rate = (K.dpcd[DP_MAX_LINK_RATE] >= 0x14 && dp12_capable() && K.dpcd[0] >= 0x12)
                    ? 540000 : (K.dpcd[DP_MAX_LINK_RATE] >= 0x0a ? 270000 : 162000);
        K.max_clock = lanes * rate * 8 / 24;
        if (K.max_clock > 340000 && !(dp12_capable() && K.dpcd[0] >= 0x12))
            K.max_clock = 340000;
    } else if (c->obj_id == CONNECTOR_OBJECT_ID_DUAL_LINK_DVI_I ||
               c->obj_id == CONNECTOR_OBJECT_ID_DUAL_LINK_DVI_D ||
               c->obj_id == CONNECTOR_OBJECT_ID_HDMI_TYPE_B) {
        K.max_clock = 330000;
    } else if (IS_DCE6 && K.is_hdmi) {
        K.max_clock = 340000;
    } else {
        K.max_clock = 165000;
    }
}

/* ---------------------------------------------------------------------
 * Public
 * --------------------------------------------------------------------- */
BOOL radeon_kms_init(struct RadeonState *rs, int crtc)
{
    kms_switch_pending=FALSE;
    g_dig_be_off_mask=0;
    memset(&K, 0, sizeof(K));
    K.rs = rs;
    K.ctx = rs->atom;
    K.crtc_id = crtc;
    K.pll_id = ATOM_PPLL_INVALID;
    K.bpc = 8;
    K.audio_pin = -1;

    if (!K.ctx || crtc < 0)
        return FALSE;
    if (rs->chip < CHIP_CEDAR || rs->chip == CHIP_HAINAN || rs->chip > CHIP_HAWAII) {
        DRAD("kms: mode setting is implemented for DCE4..DCE8 only");
        return FALSE;
    }
    if (!radeon_jiffies()) {
        DRAD("kms: no time base");
        return FALSE;
    }
    if (!get_clock_info()) {
        DRAD("kms: no FirmwareInfo table");
        return FALSE;
    }
    if (!parse_object_table()) {
        DRAD("kms: no display objects in the VBIOS");
        return FALSE;
    }
    DRAD("kms: %d connectors, %d encoders; ref clock %lu kHz, PLL out %lu-%lu kHz, "
         "max pixel clock %lu kHz, dispclk %lu kHz%s",
         K.n_con, K.n_enc, (unsigned long)K.p1pll.reference_freq * 10,
         (unsigned long)K.p1pll.pll_out_min * 10, (unsigned long)K.p1pll.pll_out_max * 10,
         (unsigned long)K.max_pixel_clock * 10, (unsigned long)K.default_dispclk * 10,
         K.dp_extclk ? ", DP ext clock" : "");

    /* first a connector whose hot-plug pin sees a monitor, then the rest */
    int found = -1;
    for (int pass = 0; pass < 2 && found < 0; pass++)
        for (int i = 0; i < K.n_con && found < 0; i++) {
            BOOL sensed = K.con[i].hpd != HPD_NONE && hpd_sense(K.con[i].hpd);
            if ((pass == 0) != sensed) continue;
            if (probe_connector(i)) found = i;
        }
    if (found < 0) {
        DRAD("kms: no monitor answered on DDC/AUX");
        return FALSE;
    }

    struct kms_connector *c = cur_con();
    set_max_clock();
    build_modes();
    DRAD("kms: output %s via encoder 0x%04x (%s%s), %d EDID block(s), max %lu kHz, %d modes",
         kc_name[c->type], cur_enc()->enc_enum, K.digital ? "digital" : "analog",
         K.is_hdmi ? ", HDMI monitor" : "", K.edid_blocks,
         (unsigned long)K.max_clock, K.n_modes);
    edid_audio_log();
    /* 0.62: radeon_audio_init() and radeon_audio_detect() */
    audio_init();
    audio_detect();
    for (int i = 0; i < K.n_modes; i++) {
        const struct radeon_mode *m = &K.modes[i];
        uint32 r = mode_refresh_mhz(m);
        DRAD("kms:   %ux%u %lu.%02lu Hz, %lu kHz%s%s", m->hdisplay, m->vdisplay,
             (unsigned long)(r / 1000), (unsigned long)((r % 1000) / 10),
             (unsigned long)m->clock,
             (m->flags & RADEON_MODE_DETAILED) ? ", EDID timing" : "",
             (m->flags & RADEON_MODE_PREFERRED) ? ", preferred" : "");
    }
    K.ok = K.n_modes > 0;
    if (K.ok) radeon_kms_refresh_connectors(rs);
    return K.ok;
}

int radeon_kms_mode_count(void) { return K.ok ? K.n_modes : 0; }

uint32 radeon_kms_max_clock(void) { return K.ok ? K.max_clock : 0; }

const struct radeon_mode *radeon_kms_get_mode(int i)
{
    if (!K.ok || i < 0 || i >= K.n_modes) return NULL;
    return &K.modes[i];
}

const struct radeon_mode *radeon_kms_find_mode(uint32 width, uint32 height)
{
    if (!K.ok) return NULL;
    for (int i = 0; i < K.n_modes; i++)
        if (K.modes[i].hdisplay == width && K.modes[i].vdisplay == height)
            return &K.modes[i];
    return NULL;
}

int radeon_kms_connector_count(void)
{
    return K.ok ? K.n_con : 0;
}

BOOL radeon_kms_get_connector_info(int i, struct radeon_connector_info *out)
{
    const struct kms_connector *c;
    if (!K.ok || !out || i < 0 || i >= K.n_con || i >= KMS_MAX_CON)
        return FALSE;
    c = &K.con[i];
    memset(out, 0, sizeof(*out));
    out->conn_id = c->conn_id;
    out->manufacturer = c->manufacturer;
    out->product = c->product;
    out->max_clock_khz = c->max_clock;
    out->type = (uint8)c->type;
    out->hpd = c->hpd;
    out->connected = c->detected;
    out->edid_valid = c->edid_valid;
    out->active = (i == K.ci);
    out->digital = c->digital;
    out->is_hdmi = c->is_hdmi;
    out->edid_blocks = c->edid_blocks;
    kms_copy_text(out->connector, sizeof(out->connector),
                  c->type <= KC_TV ? kc_name[c->type] : "Unknown");
    kms_copy_text(out->monitor, sizeof(out->monitor), c->monitor);
    return TRUE;
}

int radeon_kms_get_edid(const uint8 **edid)
{
    if (edid) *edid = K.edid;
    return K.ok ? K.edid_blocks * 128 : 0;
}

/* A timing from elsewhere (graphics.library's own mode database): the
 * same limits as the EDID modes, plus a consistent timing. */
BOOL radeon_kms_mode_valid(const struct radeon_mode *m)
{
    if (!K.ok || !m) return FALSE;
    if (m->hsync_start < m->hdisplay || m->hsync_end <= m->hsync_start ||
        m->htotal <= m->hsync_end || m->vsync_start < m->vdisplay ||
        m->vsync_end <= m->vsync_start || m->vtotal <= m->vsync_end)
        return FALSE;
    return mode_valid(m);
}

/* The driver supports one output. A posted card may have additional CRTCs
 * scanning old VRAM (observed CRTC1 while HDMI uses CRTC0). Retire them only
 * after successful commit of the selected output. Do not reprogram shared
 * PLLs, transmitter clocks or a PHY that may be used by the new connector.
 * For an unambiguously independent stale TMDS backend, clear its enable bit
 * (NI_DIG_BE_EN_CNTL_ENABLE), keeping clocks and source selection intact.
 * The remaining CRTCs are blanked/stopped by their own ATOM command tables.
 * This is display quiescence, not a claim of verified PHY power gating.
 * 0.65: also Southern Islands (DCE6): same DIG FE/BE registers and DCE5+
 * offsets as Linux evergreen_mc_stop()/evergreen_blank_dp_output() use
 * for SI (HDMI selected at boot, DVI kept showing a stale picture). */
static void cayman_single_output(void)
{
    BOOL si = radeon_family_of_chip(FAM) == RADEON_FAMILY_SI && FAM != CHIP_HAINAN;
    const char *fam = si ? "SI" : "Cayman";
    if ((FAM != CHIP_CAYMAN && !si) || K.rs->shared || K.crtc_id < 0 || K.crtc_id >= 6) return;
    int active=K.crtc_id, dig=cur_enc()->dig_encoder;
    uint32 ctl=RREG32(RAD_REG_EG_CRTC_CONTROL+radeon_eg_crtc_offset(active));
    uint32 fe[6],be[6],en[6];
    if(ctl==0xffffffffu || !(ctl&RAD_EG_CRTC_MASTER_EN)) return;
    for(unsigned i=0;i<6;i++) {
        uint32 o=radeon_dce5_dig_offset(i);
        fe[i]=RREG32(0x7000+o); be[i]=RREG32(0x7140+o); en[i]=RREG32(0x7144+o);
    }
    if(enc_is_dig(cur_enc()) && dig>=0 && dig<6) {
        for(unsigned i=0;i<6;i++) if(radeon_dce5_stale_tmds(fe,be,en,dig,active,i)) {
            uint32 o=radeon_dce5_dig_offset(i), v=RREG32(0x7144+o);
            if(v!=en[i] || RREG32(0x7140+o)!=be[i]) continue;
            WREG32(0x7144+o,v&~1u);
            uint32 rb=RREG32(0x7144+o);
            if(rb!=0xffffffffu && !(rb&1u)) { g_dig_be_off[i]=v; g_dig_be_off_mask|=(uint8)(1u<<i); }
            DRAD("kms: %s unused TMDS DIG%u backend disable %s (PHY clocks preserved)",fam,i,
                 rb!=0xffffffffu&&!(rb&1u)?"PASS":"FAIL");
        }
    }
    for(int i=0;i<radeon_num_crtc(FAM)&&i<6;i++) {
        uint32 o=radeon_eg_crtc_offset(i), v=RREG32(RAD_REG_EG_CRTC_CONTROL+o);
        if(i==active || v==0xffffffffu || !(v&RAD_EG_CRTC_MASTER_EN)) continue;
        K.crtc_id=i; g_atom_failed=FALSE;
        lock_crtc(ATOM_ENABLE);
        crtc_dpms(FALSE);
        lock_crtc(ATOM_DISABLE);
        uint32 rb=RREG32(RAD_REG_EG_CRTC_CONTROL+o);
        DRAD("kms: %s inactive CRTC%d off %s (control %08lx)",fam,i,
             !g_atom_failed&&rb!=0xffffffffu&&!(rb&RAD_EG_CRTC_MASTER_EN)?"PASS":"FAIL",(unsigned long)rb);
        K.crtc_id=active; g_atom_failed=FALSE; /* selected commit already succeeded */
    }
}

/* The DRM helper sequence: encoder prepare, crtc prepare, crtc mode_set,
 * encoder mode_set, crtc commit, encoder commit. */
static BOOL kms_set_mode_impl(struct RadeonState *rs, const struct radeon_mode *m)
{
    if (!K.ok || rs != K.rs || !m)
        return FALSE;
    struct kms_encoder *e = cur_enc();
    BOOL dig = enc_is_dig(e);

    g_atom_failed = FALSE;
    K.pixel_clock = m->clock;
    K.pll_reference_div = 0;
    K.pll_post_div = 0;

    if (get_encoder_mode() == ATOM_ENCODER_MODE_DP) {
        if (!dp_link_config(m->clock, &K.dp_lane_count, &K.dp_clock)) {
            DRAD("kms: %ux%u: DP link too slow", m->hdisplay, m->vdisplay);
            return FALSE;
        }
        if (K.dp_clock == 540000 && !(dp12_capable() && K.dpcd[0] >= 0x12)) {
            DRAD("kms: %ux%u needs HBR2, not available", m->hdisplay, m->vdisplay);
            return FALSE;
        }
        K.panel_mode = DP_PANEL_MODE_EXTERNAL_DP_MODE;
    }

    DRAD("kms: setting %ux%u, %lu kHz on CRTC%d", m->hdisplay, m->vdisplay,
         (unsigned long)m->clock, K.crtc_id);

    /* crtc mode_fixup: prepare_pll + pick_pll */
    K.adjusted_clock = adjust_pll(m);
    K.pll_id = pick_pll();
    if (K.pll_id == ATOM_PPLL_INVALID && get_encoder_mode() != ATOM_ENCODER_MODE_DP) {
        DRAD("kms: no PLL");
        return FALSE;
    }
    if (g_atom_failed)
        return FALSE;

    /* once: display engine clock (radeon_atom_disp_eng_pll_init) and the
     * transmitter init (radeon_atom_encoder_init), as Linux does at load */
    if (!K.hw_inited) {
        disp_eng_pll_init();
        if (dig) {
            e->dig_encoder = 0;
            dig_transmitter_setup(ATOM_TRANSMITTER_ACTION_INIT, 0, 0);
            e->dig_encoder = -1;
        }
        K.hw_inited = TRUE;
    }

    /* encoder prepare */
    if (dig)
        e->dig_encoder = pick_dig_encoder();
    output_lock(TRUE);
    set_encoder_crtc_source();

    /* crtc prepare */
    if (IS_DCE6)
        powergate_crtc(ATOM_DISABLE);
    lock_crtc(ATOM_ENABLE);
    crtc_dpms(FALSE);

    /* crtc mode_set */
    crtc_set_pll(m);
    set_crtc_dtd_timing(m);
    /* (crtc_set_base: rchip_scanout_apply() after this function) */
    overscan_setup();
    scaler_setup();

    /* encoder mode_set */
    encoder_dpms(FALSE);
    if (enc_is_dac(e))
        dac_setup(ATOM_ENABLE);
    /* 0.62: radeon_audio_mode_set() at the end of the encoder mode_set
     * (HDMI or DP encoder mode, DCE6/DCE8) */
    if (dig && hdmi_audio_dce()) {
        int em = get_encoder_mode();
        if (em == ATOM_ENCODER_MODE_HDMI)
            audio_hdmi_mode_set(m);
        else if (!audio_dce5() && ENCODER_MODE_IS_DP(em))
            audio_dp_mode_set(m);
    }

    /* crtc commit */
    crtc_dpms(TRUE);
    lock_crtc(ATOM_DISABLE);

    /* encoder commit */
    encoder_dpms(TRUE);
    output_lock(FALSE);

    if (g_atom_failed) {
        DRAD("kms: an ATOM table failed during the mode set");
        return FALSE;
    }
    cayman_single_output();
    if (kms_switch_pending && dig && e->dig_encoder >= 0 && e->dig_encoder < 6 &&
        (FAM == CHIP_CAYMAN || (radeon_family_of_chip(FAM) == RADEON_FAMILY_SI && FAM != CHIP_HAINAN))) {
        uint32 o = radeon_dce5_dig_offset((unsigned)e->dig_encoder);
        DRAD("kms: switched output on DIG%d: FE %08lx BE %08lx EN %08lx", e->dig_encoder,
             (unsigned long)RREG32(0x7000 + o), (unsigned long)RREG32(0x7140 + o),
             (unsigned long)RREG32(0x7144 + o));
    }
    DRAD("kms: %ux%u set", m->hdisplay, m->vdisplay);
    return TRUE;
}


/* Restore connector and encoder metadata before the caller reapplies its
 * previous timing. A physically disconnected monitor cannot be restored. */
void radeon_kms_cancel_switch(struct RadeonState *rs)
{
    if (!kms_switch_pending || rs != K.rs) return;
    if(K.hw_inited && (!enc_is_dig(cur_enc()) || cur_enc()->dig_encoder >= 0))
        encoder_dpms(FALSE);
    audio_enable(K.audio_pin,FALSE);
    K=kms_previous;
    kms_switch_pending=FALSE;
    DRAD("kms: connector switch cancelled; old connector metadata restored");
}

/* Manual RadeonInfo selection.  It follows the same safe encoder hand-off
 * as HPD auto-switching, but does not touch the CRTC until the caller has
 * verified that the current Workbench resolution exists on the new sink. */
BOOL radeon_kms_select_connector(struct RadeonState *rs, int ci)
{
    static struct kms_state old, neu;
    if (!K.ok || rs != K.rs || ci < 0 || ci >= K.n_con || ci >= KMS_MAX_CON)
        return FALSE;
    if (ci == K.ci) return TRUE;
    if (!K.con[ci].detected || !K.con[ci].edid_valid || K.con[ci].router)
        return FALSE;

    old = K;
    K = old;
    if (!probe_connector(ci)) {
        K = old;
        DRAD("kms: manual connector %d probe failed", ci);
        return FALSE;
    }
    set_max_clock();
    build_modes();
    if (!K.n_modes) {
        K = old;
        DRAD("kms: manual connector %d has no usable modes", ci);
        return FALSE;
    }
    neu = K;

    /* Disable only the old encoder; preserve shared clocks and the CRTC
     * until the new mode has passed validation and is committed. */
    K = old;
    g_atom_failed = FALSE;
    if (K.hw_inited) encoder_dpms(FALSE);
    cur_enc()->dig_encoder = -1;
    audio_enable(K.audio_pin, FALSE);
    neu.enc[old.ei] = K.enc[old.ei];
    K = neu;
    K.audio_pin = -1;

    kms_previous = old;
    kms_switch_pending = TRUE;
    if (K.hw_inited && enc_is_dig(cur_enc())) {
        cur_enc()->dig_encoder = 0;
        dig_transmitter_setup(ATOM_TRANSMITTER_ACTION_INIT, 0, 0);
        cur_enc()->dig_encoder = -1;
    }
    audio_detect();
    DRAD("kms: manual connector selection: %s (%d), %d mode(s)",
         kc_name[cur_con()->type], ci, K.n_modes);
    return TRUE;
}

BOOL radeon_kms_set_mode(struct RadeonState *rs, const struct radeon_mode *m)
{
    BOOL ok=kms_set_mode_impl(rs,m);
    if (rs == K.rs && kms_switch_pending) {
        if(ok) kms_switch_pending=FALSE;
        else radeon_kms_cancel_switch(rs);
    }
    return ok;
}

/* 0.61: DPMS (Picasso96 SetDPMSLevel) as the DRM helper does it for the
 * legacy radeon driver: lower power = encoders first, then the CRTC
 * (atombios_crtc_dpms, radeon_atom_encoder_dpms); on = CRTC first, then
 * the encoder.  Standby, suspend and off are the same for both
 * (DRM_MODE_DPMS_STANDBY/SUSPEND/OFF).  Before the first mode set of this
 * driver the encoder has not been set up by it (the firmware mode runs):
 * then only the CRTC is switched, which stops the sync signals too. */
BOOL radeon_kms_dpms(struct RadeonState *rs, BOOL on)
{
    if (!K.ok || rs != K.rs)
        return FALSE;
    g_atom_failed = FALSE;
    if (on) {
        crtc_dpms(TRUE);
        if (K.hw_inited)
            encoder_dpms(TRUE);
    } else {
        if (K.hw_inited)
            encoder_dpms(FALSE);
        crtc_dpms(FALSE);
    }
    DRAD("kms: DPMS %s (CRTC%d%s)%s", on ? "on" : "off", K.crtc_id,
         K.hw_inited ? " and encoder" : " only, firmware mode",
         g_atom_failed ? " -- an ATOM table failed" : "");
    return !g_atom_failed;
}

/* this driver has set a mode (encoder and PLL are its own) */
BOOL radeon_kms_active(void)
{
    return K.ok && K.hw_inited;
}

/* 0.62: DIG encoder of the output in use (-1: none / analog), for the
 * audio log (rchip_audio.c: which AFMT block belongs to the monitor) */
int radeon_kms_dig_encoder(void)
{
    if (!K.ok)
        return -1;
    return cur_enc()->dig_encoder;
}

/* 0.61: monitor check at a mode switch, as RadeonHD.chip rhdHPDCheck
 * ("HPD Check detected a monitor ..."): when the hot-plug pin of the
 * output in use no longer senses a monitor and another connector's pin
 * does, that connector is probed (DDC/AUX, as at the start) and becomes
 * the output.  Linux does the same on the hot-plug interrupt
 * (radeon_hotplug_work_func -> connector detect).  Analog outputs and
 * outputs without a hot-plug pin (VGA) are left alone.  TRUE: the output changed, the next
 * mode set goes to the new one. */
BOOL radeon_kms_hpd_check(struct RadeonState *rs)
{
    static __typeof__(K) old;
    static int logged_ci = -1;
    struct kms_connector *c;
    int i, found = -1;

    if (!K.ok || rs != K.rs)
        return FALSE;
    c = cur_con();
    /* analog output in use (VGA, DVI-I with an analog monitor): the
     * hot-plug pin says nothing there (Linux detects analog by DDC) */
    if (!K.digital || c->hpd == HPD_NONE || hpd_sense(c->hpd)) {
        logged_ci = -1;
        return FALSE;
    }
    for (i = 0; i < K.n_con; i++)
        if (i != K.ci && K.con[i].hpd != HPD_NONE && hpd_sense(K.con[i].hpd))
            break;
    if (i >= K.n_con) {
        if (logged_ci != K.ci)
            DRAD("kms: hot-plug check: no monitor sensed on %s (hpd %d), none on another output -- unchanged",
                 kc_name[c->type], c->hpd);
        logged_ci = K.ci;
        return FALSE;
    }

    old = K;
    for (i = 0; i < K.n_con && found < 0; i++) {
        if (i == old.ci || K.con[i].hpd == HPD_NONE || !hpd_sense(K.con[i].hpd))
            continue;
        if (probe_connector(i))
            found = i;
        else
            K = old;                    /* a failed probe changes the state: back */
    }
    if (found < 0) {
        K = old;
        DRAD("kms: hot-plug check: a pin senses a monitor, but it did not answer on DDC/AUX -- unchanged");
        logged_ci = K.ci;
        return FALSE;
    }

    kms_previous = old;
    kms_switch_pending = TRUE;
    /* the old output off with its own state (encoder disable), then the new one */
    {
        static __typeof__(K) neu;       /* static: K is several KB, the caller's stack may be small */
        neu = K;
        K = old;
        g_atom_failed = FALSE;
        if (K.hw_inited)
            encoder_dpms(FALSE);
        cur_enc()->dig_encoder = -1;
        /* 0.62: radeon_audio_detect() for the old connector (disconnected) */
        audio_enable(K.audio_pin, FALSE);
        neu.enc[old.ei] = K.enc[old.ei];
        K = neu;
        K.audio_pin = -1;
    }
    set_max_clock();
    /* the new transmitter has not been initialised (radeon_atom_encoder_init
     * runs once for every DIG encoder in Linux; here for the one in use) */
    if (K.hw_inited && enc_is_dig(cur_enc())) {
        cur_enc()->dig_encoder = 0;
        dig_transmitter_setup(ATOM_TRANSMITTER_ACTION_INIT, 0, 0);
        cur_enc()->dig_encoder = -1;
    }
    c = cur_con();
    DRAD("kms: hot-plug check: monitor on %s (connector %d) is gone, now %s (connector %d, encoder 0x%04x, %s%s), max %lu kHz",
         kc_name[old.con[old.ci].type], old.ci, kc_name[c->type], K.ci, cur_enc()->enc_enum,
         K.digital ? "digital" : "analog", K.is_hdmi ? ", HDMI monitor" : "",
         (unsigned long)K.max_clock);
    edid_audio_log();
    audio_detect();                     /* 0.62: radeon_audio_detect() */
    logged_ci = -1;
    radeon_kms_refresh_connectors(rs);
    return TRUE;
}

#endif /* RADEON_HAVE_ATOM */
