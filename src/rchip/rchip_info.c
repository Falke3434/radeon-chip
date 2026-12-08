/* SPDX-License-Identifier: MIT */
/*
 * rchip_info.c -- the information block for tools (0.57), see
 * include/rchip/rchip_info.h.  Exec named memory "resident" /
 * "radeon.chip.info", filled at the end of InitCard; the RM resource and
 * the mode switch keep the live part up to date.
 *
 * Only what the driver read or set goes in -- nothing is estimated.
 */
#include "rchip/rchip.h"
#include "radeon/radeon_dpm.h"
#include "radeon/radeon_cayman_raster.h"
#include "rchip/rchip_info.h"
#include <proto/exec.h>
#include <exec/exectags.h>
#include <interfaces/expansion.h>

static struct RChipInfo *g_info;

void rchip_info_forget(void) { g_info = NULL; }

static void scopy(char *d, const char *s, uint32 n)
{
    uint32 i = 0;
    if (s)
        for (; i + 1 < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
}

static uint16 rom16(const uint8 *rom, uint32 off)
{
    return (uint16)(rom[off] | (rom[off + 1] << 8));
}

/* "ATOM BIOS:" name exactly as Linux atom_parse() takes it (leading CR/LF
 * skipped, up to the first character outside '.'..'z'), and the whole
 * message line (printable ASCII up to the first control character). */
static void vbios_strings(const struct RadeonState *rs, struct RChipInfo *in)
{
    const uint8 *rom = rs->rom;
    if (!rom || rs->rom_size < 0x200 || rom[0] != 0x55 || rom[1] != 0xAA)
        return;
    in->vbios_size = (uint32)rom[2] * 512;
    if (rs->bios_kind != RADEON_BIOS_ATOM)
        return;
    uint32 base = rom16(rom, 0x48);
    if (base + 0x12 > rs->rom_size)
        return;
    uint32 msg = rom16(rom, base + 0x10);
    if (!msg || msg >= rs->rom_size)
        return;
    while (msg < rs->rom_size && (rom[msg] == '\n' || rom[msg] == '\r'))
        msg++;
    uint32 i;
    for (i = 0; i + 1 < sizeof(in->vbios_name) && msg + i < rs->rom_size; i++) {
        char c = (char)rom[msg + i];
        if (c < '.' || c > 'z') break;
        in->vbios_name[i] = c;
    }
    in->vbios_name[i] = 0;
    for (i = 0; i + 1 < sizeof(in->vbios_msg) && msg + i < rs->rom_size; i++) {
        uint8 c = rom[msg + i];
        if (c < 0x20 || c > 0x7e) break;
        in->vbios_msg[i] = (char)c;
    }
    while (i && in->vbios_msg[i - 1] == ' ') i--;
    in->vbios_msg[i] = 0;
}

/* memory configuration: the same fields radeon_report.c decodes
 * (MC_ARB_RAMCFG, MC_SHARED_CHMAP, MC_SEQ_MISC0; Linux si_mc_init) */
static void memory(const struct RadeonState *rs, struct RChipInfo *in)
{
    static const uint8 nch[] = { 1, 2, 4, 8, 3, 6, 10, 12, 16 };
    uint32 ram = rad_rreg32(rs, 0x2760), chm = rad_rreg32(rs, 0x2004), m0 = rad_rreg32(rs, 0x2a00);
    if (ram == 0xFFFFFFFFu || chm == 0xFFFFFFFFu)
        return;
    uint32 ch = (chm >> 12) & 0xf;
    uint32 n = ch < sizeof(nch) ? nch[ch] : 0;
    in->vram_bus_bits = (uint16)(n * (((ram >> 8) & 1) ? 64 : 32));
    if (m0 != 0xFFFFFFFFu) {
        in->mc_seq_misc0 = m0;
        in->vram_type = (uint8)((m0 >> 28) & 0xf);
    }
}

/* PCI Express capability: link capability and status, read-only */
static void pcie(const struct RadeonState *rs, struct RChipInfo *in)
{
    if (!rs->pci || !(rs->pci->ReadConfigWord(0x06) & 0x10))
        return;
    uint32 off = rs->pci->ReadConfigByte(0x34) & 0xfc;
    for (int guard = 0; off >= 0x40 && guard < 48; guard++) {
        uint32 hdr = rs->pci->ReadConfigLong(off);
        if ((hdr & 0xff) == 0x10) {
            uint32 cap = rs->pci->ReadConfigLong(off + 0x0c);
            uint16 sta = rs->pci->ReadConfigWord(off + 0x12);
            in->pcie_cap_speed = (uint8)(cap & 0xf);
            in->pcie_cap_width = (uint8)((cap >> 4) & 0x3f);
            in->pcie_speed = (uint8)(sta & 0xf);
            in->pcie_width = (uint8)((sta >> 4) & 0x3f);
            in->pcie_found = 1;
            return;
        }
        off = ((hdr >> 8) & 0xff) & 0xfc;
    }
}

void rchip_info_mode(const struct radeon_mode *m)
{
    struct RChipInfo *in = g_info;
    if (!in || !m)
        return;
    in->live_mode_w = m->hdisplay;
    in->live_mode_h = m->vdisplay;
    in->live_pixclk_khz = m->clock;
    in->live_mode_hz10 = (m->htotal && m->vtotal)
        ? (uint32)(((uint64)m->clock * 10000) / ((uint32)m->htotal * m->vtotal)) : 0;
}

void rchip_info_display_control_ready(BOOL ready)
{
    if (g_info) {
        g_info->display_control_ready = ready ? 1u : 0u;
        __asm__ volatile("sync" ::: "memory");
    }
}

void rchip_info_display_update(struct RChip *rc)
{
    struct RChipInfo *in = g_info;
    int n;
    if (!in || !rc) return;
    if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
    n = radeon_kms_connector_count();
    if (n < 0) n = 0;
    if (n > RCHIP_DISPLAY_MAX_CONNECTORS) n = RCHIP_DISPLAY_MAX_CONNECTORS;
    in->display_count = (uint32)n;
    in->display_active = 0xffffffffu;
    for (int i = 0; i < RCHIP_DISPLAY_MAX_CONNECTORS; i++) {
        struct RChipDisplayInfo *d = &in->display[i];
        if (i < n) {
            struct radeon_connector_info c;
            if (radeon_kms_get_connector_info(i, &c)) {
                d->conn_id = c.conn_id;
                d->manufacturer = c.manufacturer;
                d->product = c.product;
                d->reserved = 0;
                d->max_clock_khz = c.max_clock_khz;
                d->type = c.type;
                d->hpd = c.hpd;
                d->connected = c.connected;
                d->edid_valid = c.edid_valid;
                d->active = c.active;
                d->digital = c.digital;
                d->is_hdmi = c.is_hdmi;
                d->edid_blocks = c.edid_blocks;
                scopy(d->connector, c.connector, sizeof(d->connector));
                scopy(d->monitor, c.monitor, sizeof(d->monitor));
                if (c.active) in->display_active = (uint32)i;
                continue;
            }
        }
        {
            uint8 *p = (uint8 *)d;
            for (uint32 j = 0; j < sizeof(*d); j++) p[j] = 0;
        }
    }
    if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
    __asm__ volatile("sync" ::: "memory");
    in->display_generation++;
}

void rchip_info_display_process(struct RChip *rc)
{
    struct RChipInfo *in = g_info;
    uint32 req, result = RCHIP_DISPLAY_RESULT_FAILED;
    if (!in || !rc || rc->resetting) return;
    req = in->display_request;
    if (!req) return;
    in->display_request = 0;
    in->display_result = RCHIP_DISPLAY_RESULT_PENDING;
    if (req == RCHIP_DISPLAY_REQ_REFRESH) {
        BOOL ok;
        if (rc->accel_mutex) rc->IExec->MutexObtain(rc->accel_mutex);
        ok = radeon_kms_refresh_connectors(&rc->rs);
        if (rc->accel_mutex) rc->IExec->MutexRelease(rc->accel_mutex);
        result = ok ? RCHIP_DISPLAY_RESULT_OK : RCHIP_DISPLAY_RESULT_FAILED;
    } else if (req <= RCHIP_DISPLAY_MAX_CONNECTORS) {
        result = rchip_display_select_connector(rc, (int)req - 1);
    }
    rchip_info_display_update(rc);
    in->display_result = result;
}

/* 0.60: the DPM tables (after DPM was started or changed state) */
void rchip_dpm_info(struct RChip *rc)
{
    struct RChipInfo *in = g_info;
    struct radeon_dpm_status st;
    uint32 i;
    if (!in || !rc)
        return;
    radeon_dpm_si_status(&rc->rs, &st);
    in->ni_mpll_count = 0;
    in->ni_mpll_ref_khz = st.ni_mpll_ref_khz;
    for (i=0;i<RADEON_NI_MPLL_MAX;i++) in->ni_mpll[i]=st.ni_mpll[i];
    in->ni_mpll_count = st.ni_mpll_count;
    in->dpm_state = st.state;
    in->dpm_num_ps = st.num_ps;
    in->dpm_ps_class = st.ps_class;
    in->dpm_ps_class2 = st.ps_class2;
    in->dpm_forced = st.forced;
    in->dpm_n_levels = st.n_levels > 8 ? 8 : st.n_levels;
    for (i = 0; i < 8; i++) {
        struct RChipDpmLevel *l = &in->dpm_level[i];
        if (i < in->dpm_n_levels) {
            l->sclk = st.level[i].sclk_khz;
            l->mclk = st.level[i].mclk_khz;
            l->vddc = st.level[i].vddc_mv;
            l->vddci = st.level[i].vddci_mv;
            l->pcie_gen = (uint8)(st.level[i].pcie_gen + 1);
        } else {
            l->sclk = l->mclk = 0;
            l->vddc = l->vddci = 0;
            l->pcie_gen = 0;
        }
    }
    in->dpm_boot_sclk = st.boot_sclk_khz;
    in->dpm_boot_mclk = st.boot_mclk_khz;
    in->thermal_type = st.thermal_type;
    in->temp_alert_min = st.temp_min_mc;
    in->temp_alert_max = st.temp_max_mc;
    in->fan_none = (uint8)st.no_fan;
    in->fan_ucode = (uint8)st.ucode_fan;
    in->fan_pulses = st.fan_pulses;
    in->fan_min_rpm = st.fan_min_rpm;
    in->fan_max_rpm = st.fan_max_rpm;
    in->fan_t_hyst = st.fan_t_hyst;
    in->fan_t_min = st.fan_t_min;
    in->fan_t_med = st.fan_t_med;
    in->fan_t_high = st.fan_t_high;
    in->fan_t_max = st.fan_t_max;
    in->fan_pwm_min = st.fan_pwm_min;
    in->fan_pwm_med = st.fan_pwm_med;
    in->fan_pwm_high = st.fan_pwm_high;
    /* the clocks block follows what DPM set */
    in->clk_flags = rc->rs.clk.flags;
    in->boot_sclk = rc->rs.clk.boot_sclk;
    in->boot_mclk = rc->rs.clk.boot_mclk;
    in->boot_vddc = rc->rs.clk.boot_vddc;
    in->pp_sclk = rc->rs.clk.pp_sclk;
    in->pp_mclk = rc->rs.clk.pp_mclk;
    in->pp_vddc = rc->rs.clk.pp_vddc;
    in->pp_vddci = rc->rs.clk.pp_vddci;
    in->pp_states = rc->rs.clk.pp_states;
    in->sclk = rc->rs.clk.sclk;
    in->mclk = rc->rs.clk.mclk;
    if (rc->rs.chip==CHIP_CAYMAN && st.state==RADEON_DPM_ACTIVE) {
        uint32 cur = radeon_dpm_si_current_level(&rc->rs);
        in->vddc = cur < in->dpm_n_levels ? in->dpm_level[cur].vddc :
                   (!in->dpm_n_levels && cur==0 ? st.boot_vddc_mv : 0);
        in->vddci = cur < in->dpm_n_levels ? in->dpm_level[cur].vddci :
                    (!in->dpm_n_levels && cur==0 ? st.boot_vddci_mv : 0);
    }
}

void rchip_info_rm(uint32 contexts, uint32 buffers, uint32 refused, uint32 gtt_kb,
                   uint32 vram_kb, uint32 client_ibs)
{
    struct RChipInfo *in = g_info;
    if (!in)
        return;
    in->live_rm_contexts = contexts;
    in->live_rm_buffers = buffers;
    in->live_rm_refused = refused;
    in->live_gtt_used_kb = gtt_kb;
    in->live_vram_used_kb = vram_kb;
    in->live_client_ibs = client_ibs;
}

void rchip_info_publish(struct RChip *rc)
{
    struct ExecIFace *IExec = rc->IExec;
    struct RadeonState *rs = &rc->rs;
    struct RChipInfo *in;

    in = (struct RChipInfo *)IExec->FindNamedMemory(RCHIP_INFO_SPACE, RCHIP_INFO_NAME);
    if (in && (in->magic != RCHIP_INFO_MAGIC || in->size != sizeof(*in))) {
        /* left by another version: replace it if nobody holds it */
        if (!IExec->FreeNamedMemory(RCHIP_INFO_SPACE, RCHIP_INFO_NAME)) {
            DCHIP("info: named memory %s/%s of another layout is in use -- no info block",
                  RCHIP_INFO_SPACE, RCHIP_INFO_NAME);
            return;
        }
        in = NULL;
    }
    if (!in)
        in = (struct RChipInfo *)IExec->AllocNamedMemoryTags(sizeof(*in), RCHIP_INFO_SPACE,
                                                            RCHIP_INFO_NAME, TAG_DONE);
    if (!in) {
        DCHIP("info: named memory %s/%s could not be allocated", RCHIP_INFO_SPACE, RCHIP_INFO_NAME);
        return;
    }
    {
        uint8 *p = (uint8 *)in;
        for (uint32 i = 0; i < sizeof(*in); i++) p[i] = 0;
    }
    in->size = sizeof(*in);
    in->version = RCHIP_INFO_VERSION;
    scopy(in->driver, RCHIP_VERSION, sizeof(in->driver));
    scopy(in->module, RCHIP_LIB_NAME, sizeof(in->module));

    in->vendor = rs->vendor;
    in->device = rs->device;
    in->revision = rs->revision;
    if (rs->pci) {
        UBYTE b = 0, d = 0, f = 0;
        rs->pci->GetAddress(&b, &d, &f);
        in->bus = b; in->dev = d; in->fn = f;
        in->sub_vendor = rs->pci->ReadConfigWord(0x2c);
        in->sub_device = rs->pci->ReadConfigWord(0x2e);
    }
    scopy(in->chip, radeon_chip_name(rs->chip), sizeof(in->chip));
    scopy(in->family, radeon_family_name(rs->family), sizeof(in->family));

    in->features = (rc->kms ? RCHIP_F_KMS : 0) | (rc->accel ? RCHIP_F_DMA : 0) |
                   (rc->gfx ? RCHIP_F_GFX : 0) | ((rc->gfx2d || (rc->rs.chip==CHIP_CAYMAN && rc->accel && radeon_cayman_raster_modes(rs)==NI_RASTER_ALL)) ? RCHIP_F_GFX2D : 0) |
                   (rc->gart ? RCHIP_F_GART : 0) | (rc->rm ? RCHIP_F_RM : 0);
    if (rs->pci) {
        UBYTE b = 0, d = 0, f = 0;
        char name[40], *p = name;
        const char *pre = "AtomBIOS:";
        rs->pci->GetAddress(&b, &d, &f);
        while (*pre) *p++ = *pre++;
        /* same name rchip_rm.c publishes: "AtomBIOS:<bus>.<dev>,<fn>" */
        {
            UBYTE v[3] = { b, d, f };
            const char sep[3] = { '.', ',', 0 };
            for (int k = 0; k < 3; k++) {
                char t[4]; int n = 0;
                UBYTE x = v[k];
                do { t[n++] = (char)('0' + x % 10); x /= 10; } while (x);
                while (n) *p++ = t[--n];
                if (sep[k]) *p++ = sep[k];
            }
            *p = 0;
        }
        if (IExec->FindNamedMemory("resident", name))
            in->features |= RCHIP_F_VBIOS_PUB;
    }

    vbios_strings(rs, in);

    in->vram_mb = rs->vram_size >> 20;
    in->vram_aperture_mb = rs->vram_aperture >> 20;
    in->p96_kb = rc->mem_size >> 10;
    memory(rs, in);

    in->clk_flags = rs->clk.flags;
    in->ref_khz = rs->clk.ref_khz;
    in->boot_sclk = rs->clk.boot_sclk;
    in->boot_mclk = rs->clk.boot_mclk;
    in->boot_vddc = rs->clk.boot_vddc;
    in->max_sclk = rs->clk.max_sclk;
    in->max_mclk = rs->clk.max_mclk;
    in->pp_sclk = rs->clk.pp_sclk;
    in->pp_mclk = rs->clk.pp_mclk;
    in->pp_vddc = rs->clk.pp_vddc;
    in->pp_vddci = rs->clk.pp_vddci;
    in->pp_states = rs->clk.pp_states;
    in->sclk = rs->clk.sclk;
    in->mclk = rs->clk.mclk;
    in->vddc = rs->clk.vddc;
    in->vddci = rs->clk.vddci;
    for (int k = 0; k < 4; k++) in->leak_mv[k] = rs->clk.leak_mv[k];

    pcie(rs, in);

    in->mmio_base = rs->mmio_base;
    in->mmio_size = rs->mmio_size;
    if (rc->gart) {
        in->gart_mb = RCHIP_GART_PAGES / 256;
        in->gtt_mb = (RCHIP_GART_PAGES - RCHIP_GART_RM_FIRST) / 256;
    }
    in->rm_vram_mb = rchip_rm_vram_mb();

    g_info = in;
    {   /* the mode on the screen now */
        const struct radeon_mode *m = NULL;
        for (int i = 0; i < rc->n_modes; i++)
            if (rc->modes[i].w == rc->hw_w && rc->modes[i].h == rc->hw_h) { m = &rc->modes[i].tm; break; }
        if (!m && rc->fw_mode.hdisplay == rc->hw_w && rc->fw_mode.vdisplay == rc->hw_h)
            m = &rc->fw_mode;
        rchip_info_mode(m);
    }
    rchip_rm_info();
    rchip_dpm_info(rc);
    rchip_info_display_update(rc);
    __asm__ volatile("sync" ::: "memory");
    in->magic = RCHIP_INFO_MAGIC;       /* last: the block is complete */
    DCHIP("info: active driver %s %s; %s/%s published for tools (%lu bytes): VBIOS %s, engine %lu MHz, memory %lu MHz, "
          "VDDC %lu mV, VDDCI %lu mV%s", RCHIP_LIB_NAME, RCHIP_VERSION, RCHIP_INFO_SPACE, RCHIP_INFO_NAME, (unsigned long)sizeof(*in),
          in->vbios_name[0] ? in->vbios_name : "?", (unsigned long)(in->sclk / 1000),
          (unsigned long)(in->mclk / 1000), (unsigned long)in->vddc, (unsigned long)in->vddci,
          rs->chip==CHIP_CAYMAN && in->dpm_state==1 ? " (DPM level table, not measured)" : "");
}

/* 0.60f: where a tool asks for a DPM performance level (rchip_dpm.c) */
volatile uint32 *rchip_info_force_req(void)
{
    return g_info ? &g_info->dpm_force_req : NULL;
}
