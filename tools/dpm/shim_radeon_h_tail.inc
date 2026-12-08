/* ======================================================================
 * radeon.chip part: the device as the DPM code sees it.  Member names and
 * types as in Linux (radeon.h, radeon_mode.h, drm); only the members the
 * DPM code uses are present.
 * ====================================================================== */

/* drm_modes.h: the timing fields of struct drm_display_mode that
 * r600_dpm.c and si.c (dce6 watermarks) read */
#define DRM_MODE_FLAG_INTERLACE (1 << 4)
#define DRM_MODE_FLAG_DBLSCAN   (1 << 5)
struct drm_display_mode {
	int clock;		/* in kHz */
	u16 hdisplay, hsync_start, hsync_end, htotal, hskew;
	u16 vdisplay, vsync_start, vsync_end, vtotal, vscan;
	u32 flags;
	int crtc_clock;
	u16 crtc_hdisplay, crtc_hblank_start, crtc_hblank_end;
	u16 crtc_hsync_start, crtc_hsync_end, crtc_htotal, crtc_hskew;
	u16 crtc_vdisplay, crtc_vblank_start, crtc_vblank_end;
	u16 crtc_vsync_start, crtc_vsync_end, crtc_vtotal;
};
int drm_mode_vrefresh(const struct drm_display_mode *mode);

/* drm_crtc.h: enabled and the mode set on it */
struct drm_crtc {
	bool enabled;
	struct drm_display_mode mode;
};

/* radeon_mode.h struct radeon_crtc: the members dpm and dce6 watermarks use */
struct radeon_crtc {
	struct drm_crtc base;
	int crtc_id;
	bool enabled;
	uint32_t crtc_offset;
	enum radeon_rmx_type rmx_type;
	u8 h_border;
	u8 v_border;
	fixed20_12 vsc;
	fixed20_12 hsc;
	/* for dpm */
	u32 line_time;
	u32 wm_low;
	u32 wm_high;
	u32 lb_vblank_lead_lines;
	struct drm_display_mode hw_mode;
};

/* radeon_mode.h struct radeon_mode_info */
struct radeon_mode_info {
	struct atom_context *atom_context;
	bool mode_config_initialized;
	struct radeon_crtc *crtcs[RADEON_MAX_CRTCS];
	/* firmware flags */
	u16 firmware_flags;
};

/* linux/firmware.h */
struct firmware {
	size_t size;
	const u8 *data;
};

/* linux/pci.h: what si_dpm_init and the PCIe helpers read */
enum pci_bus_speed {
	PCIE_SPEED_2_5GT = 0x14,
	PCIE_SPEED_5_0GT = 0x15,
	PCIE_SPEED_8_0GT = 0x16,
	PCI_SPEED_UNKNOWN = 0xff,
};
struct pci_dev;
struct pci_bus {
	struct pci_bus *parent;
	struct pci_dev *self;
};
struct pci_dev {
	struct pci_bus *bus;
	unsigned short vendor, device, subsystem_vendor, subsystem_device;
	u8 revision;
};
static inline bool pci_is_root_bus(struct pci_bus *pbus) { return !(pbus->parent); }
enum pci_bus_speed pcie_get_speed_cap(struct pci_dev *dev);

/* radeon.h struct radeon_ring / radeon_irq: the members the DPM code reads */
#define RADEON_NUM_RINGS 8
struct radeon_ring { bool ready; };
struct radeon_irq { bool dpm_thermal; bool installed; };

/* radeon.h struct radeon_asic: the hooks the DPM code calls (filled in as
 * Linux radeon_asic.c si_asic does, see radeon_si_dpm_glue.c) */
struct radeon_asic {
	bool (*gui_idle)(struct radeon_device *rdev);
	u32 (*get_xclk)(struct radeon_device *rdev);
	struct {
		void (*bandwidth_update)(struct radeon_device *rdev);
	} display;
	struct {
		int (*get_pcie_lanes)(struct radeon_device *rdev);
		void (*set_pcie_lanes)(struct radeon_device *rdev, int lanes);
		int (*set_uvd_clocks)(struct radeon_device *rdev, u32 vclk, u32 dclk);
		int (*set_vce_clocks)(struct radeon_device *rdev, u32 evclk, u32 ecclk);
		int (*get_temperature)(struct radeon_device *rdev);
	} pm;
	struct {
		int (*init)(struct radeon_device *rdev);
		void (*setup_asic)(struct radeon_device *rdev);
		int (*enable)(struct radeon_device *rdev);
		int (*late_enable)(struct radeon_device *rdev);
		void (*disable)(struct radeon_device *rdev);
		int (*pre_set_power_state)(struct radeon_device *rdev);
		int (*set_power_state)(struct radeon_device *rdev);
		void (*post_set_power_state)(struct radeon_device *rdev);
		void (*display_configuration_changed)(struct radeon_device *rdev);
		void (*fini)(struct radeon_device *rdev);
		u32 (*get_sclk)(struct radeon_device *rdev, bool low);
		u32 (*get_mclk)(struct radeon_device *rdev, bool low);
		void (*print_power_state)(struct radeon_device *rdev, struct radeon_ps *ps);
		void (*debugfs_print_current_performance_level)(struct radeon_device *rdev, struct seq_file *m);
		int (*force_performance_level)(struct radeon_device *rdev, enum radeon_dpm_forced_level level);
		bool (*vblank_too_short)(struct radeon_device *rdev);
		void (*powergate_uvd)(struct radeon_device *rdev, bool gate);
		void (*enable_bapm)(struct radeon_device *rdev, bool enable);
		void (*fan_ctrl_set_mode)(struct radeon_device *rdev, u32 mode);
		u32 (*fan_ctrl_get_mode)(struct radeon_device *rdev);
		int (*set_fan_speed_percent)(struct radeon_device *rdev, u32 speed);
		int (*get_fan_speed_percent)(struct radeon_device *rdev, u32 *speed);
		u32 (*get_current_sclk)(struct radeon_device *rdev);
		u32 (*get_current_mclk)(struct radeon_device *rdev);
		u16 (*get_current_vddc)(struct radeon_device *rdev);
	} dpm;
};

struct RadeonState;

struct radeon_device {
	struct RadeonState		*rs;	/* radeon.chip: registers, atom */
	struct pci_dev			*pdev;
	enum radeon_family		family;
	unsigned long			flags;
	u32				cg_flags;
	u32				pg_flags;
	int				usec_timeout;
	struct radeon_asic		*asic;
	struct radeon_clock		clock;
	struct radeon_mode_info		mode_info;
	int				num_crtc;
	int				disp_priority;
	const struct firmware		*mc_fw;
	const struct firmware		*smc_fw;
	const struct firmware		*rlc_fw;	/* 0.60e: si_rlc_resume */
	struct radeon_rlc		rlc;
	bool				has_uvd;
	spinlock_t			uvd_idx_lock;
	spinlock_t			pcie_idx_lock;
	u32				pcie_reg_mask;
	struct { struct si_asic si; }	config;	/* Linux union radeon_asic_config, SI member only */
	int				new_fw;
	struct radeon_irq		irq;
	struct radeon_pm		pm;
	spinlock_t			smc_idx_lock;
	spinlock_t			pciep_idx_lock;
	struct radeon_ring		ring[RADEON_NUM_RINGS];
	struct mutex			ring_lock;
};

/* radeon.h register access: MMIO through radeon.chip's mapping (Linux
 * r100_mm_rreg / r100_mm_wreg) */
u32 radeon_dpm_rreg(struct radeon_device *rdev, u32 reg);
void radeon_dpm_wreg(struct radeon_device *rdev, u32 reg, u32 v);
#define RREG32(reg) radeon_dpm_rreg(rdev, (reg))
#define WREG32(reg, v) radeon_dpm_wreg(rdev, (reg), (v))
#define RREG32_PCIE_PORT(reg) r600_pciep_rreg(rdev, (reg))
#define WREG32_PCIE_PORT(reg, v) r600_pciep_wreg(rdev, (reg), (v))
/* NI CG indirect access, serialized by the caller's engine mutex. */
static inline u32 eg_cg_rreg(struct radeon_device *rdev, u32 reg) { radeon_dpm_wreg(rdev, 0x8f8, reg & 0xffff); return radeon_dpm_rreg(rdev, 0x8fc); }
static inline void eg_cg_wreg(struct radeon_device *rdev, u32 reg, u32 v) { radeon_dpm_wreg(rdev, 0x8f8, reg & 0xffff); radeon_dpm_wreg(rdev, 0x8fc, v); }
#define RREG32_CG(reg) eg_cg_rreg(rdev, (reg))
#define WREG32_CG(reg,v) eg_cg_wreg(rdev, (reg), (v))
/* DPM thermal IRQ is not installed on NI; do not advertise it. */
static inline void radeon_irq_set(struct radeon_device *rdev) { (void)rdev; }
#define RREG32_SMC(reg) tn_smc_rreg(rdev, (reg))
#define WREG32_SMC(reg, v) tn_smc_wreg(rdev, (reg), (v))
u32 tn_smc_rreg(struct radeon_device *rdev, u32 reg);
void tn_smc_wreg(struct radeon_device *rdev, u32 reg, u32 v);
u32 r600_pciep_rreg(struct radeon_device *rdev, u32 reg);
void r600_pciep_wreg(struct radeon_device *rdev, u32 reg, u32 v);

/* radeon.h: the asic hook macros the DPM code uses (unchanged) */
#define radeon_get_pcie_lanes(rdev) (rdev)->asic->pm.get_pcie_lanes((rdev))
#define radeon_set_pcie_lanes(rdev, l) (rdev)->asic->pm.set_pcie_lanes((rdev), (l))
#define radeon_set_uvd_clocks(rdev, v, d) (rdev)->asic->pm.set_uvd_clocks((rdev), (v), (d))
#define radeon_set_vce_clocks(rdev, ev, ec) (rdev)->asic->pm.set_vce_clocks((rdev), (ev), (ec))
#define radeon_get_temperature(rdev) (rdev)->asic->pm.get_temperature((rdev))
#define radeon_bandwidth_update(rdev) (rdev)->asic->display.bandwidth_update((rdev))
#define radeon_gui_idle(rdev) (rdev)->asic->gui_idle((rdev))
#define radeon_get_xclk(rdev) (rdev)->asic->get_xclk((rdev))
#define radeon_dpm_init(rdev) rdev->asic->dpm.init((rdev))
#define radeon_dpm_setup_asic(rdev) rdev->asic->dpm.setup_asic((rdev))
#define radeon_dpm_enable(rdev) rdev->asic->dpm.enable((rdev))
#define radeon_dpm_late_enable(rdev) rdev->asic->dpm.late_enable((rdev))
#define radeon_dpm_disable(rdev) rdev->asic->dpm.disable((rdev))
#define radeon_dpm_pre_set_power_state(rdev) rdev->asic->dpm.pre_set_power_state((rdev))
#define radeon_dpm_set_power_state(rdev) rdev->asic->dpm.set_power_state((rdev))
#define radeon_dpm_post_set_power_state(rdev) rdev->asic->dpm.post_set_power_state((rdev))
#define radeon_dpm_display_configuration_changed(rdev) rdev->asic->dpm.display_configuration_changed((rdev))
#define radeon_dpm_fini(rdev) rdev->asic->dpm.fini((rdev))
#define radeon_dpm_get_sclk(rdev, l) rdev->asic->dpm.get_sclk((rdev), (l))
#define radeon_dpm_get_mclk(rdev, l) rdev->asic->dpm.get_mclk((rdev), (l))
#define radeon_dpm_print_power_state(rdev, ps) rdev->asic->dpm.print_power_state((rdev), (ps))
#define radeon_dpm_debugfs_print_current_performance_level(rdev, m) rdev->asic->dpm.debugfs_print_current_performance_level((rdev), (m))
#define radeon_dpm_force_performance_level(rdev, l) rdev->asic->dpm.force_performance_level((rdev), (l))
#define radeon_dpm_vblank_too_short(rdev) rdev->asic->dpm.vblank_too_short((rdev))
#define radeon_dpm_get_current_sclk(rdev) rdev->asic->dpm.get_current_sclk((rdev))
#define radeon_dpm_get_current_mclk(rdev) rdev->asic->dpm.get_current_mclk((rdev))

/* radeon_drv.c module parameters (radeon.dpm, radeon.disp_priority) */
extern int radeon_dpm;
extern int radeon_disp_priority;

/* radeon_fence.c: wait until the ring is idle (radeon.chip: engine sync) */
int radeon_fence_wait_empty(struct radeon_device *rdev, int ring);

/* radeon_i2c.c: external thermal chips on I2C are not supported here */
struct radeon_i2c_bus_rec radeon_lookup_i2c_gpio(struct radeon_device *rdev, uint8_t id);
struct radeon_i2c_chan *radeon_i2c_lookup(struct radeon_device *rdev, struct radeon_i2c_bus_rec *i2c_bus);
static inline void *i2c_new_client_device(struct i2c_adapter *a, struct i2c_board_info const *i) { (void)a; (void)i; return 0; }
#define strscpy(d, s, n) do { size_t __i; for (__i = 0; __i + 1 < (n) && (s)[__i]; __i++) (d)[__i] = (s)[__i]; (d)[__i] = 0; } while (0)

/* radeon_acpi.c: no ACPI on AmigaOS */
bool radeon_acpi_is_pcie_performance_request_supported(struct radeon_device *rdev);
int radeon_acpi_pcie_performance_request(struct radeon_device *rdev, u8 perf_req, bool advertise);

#endif /* RADEON_DPM_SHIM_RADEON_H */
