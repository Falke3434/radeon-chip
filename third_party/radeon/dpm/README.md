# third_party/radeon/dpm -- Linux SI dynamic power management

Dynamic power management for Southern Islands (Tahiti, Pitcairn, Verde,
Oland, Hainan) as the Linux radeon driver does it: the SMC (the
microcontroller on the card) runs the power states of the VBIOS PowerPlay
table, switches between their levels by load, regulates the fan from the
VBIOS fan table and throttles at the thermal limit.

All files here are taken **unchanged** from Linux
`drivers/gpu/drm/radeon/`, tree `4dce97c6c265` (the same tree as
`third_party/atom/`); each keeps its own licence header (MIT):

| File | Content |
|---|---|
| `si_dpm.c`, `si_dpm.h` | SI DPM: power state parsing, SMC tables, state switching, thermal, fan |
| `si_smc.c`, `sislands_smc.h`, `ppsmc.h` | SMC microcode upload, messages, SRAM access |
| `ni_dpm.h`, `nislands_smc.h`, `rv770_dpm.h`, `rv770_smc.h`, `cypress_dpm.h`, `evergreen_smc.h`, `btc_dpm.h`, `r600_dpm.h` | the older DPM structures SI builds on |
| `evergreen.h`, `rv770.h`, `si.h`, `vce.h`, `radeon_ucode.h` | declarations |
| `radeon_reg.h`, `r300_reg.h`, `r500_reg.h`, `r600_reg.h`, `evergreen_reg.h`, `ni_reg.h`, `si_reg.h`, `cik_reg.h`, `r600d.h`, `rv770d.h`, `evergreend.h`, `nid.h` | register headers (sid.h is in `../`) |
| `clearstate_si.h`, `clearstate_defs.h` | 0.60e: the clear-state register list the RLC gets (si_cs_data) |
| `shim/drm/drm_fixed.h` | Linux `include/drm/drm_fixed.h` |

Not from Linux:

* `shim/radeon.h`, `shim/radeon_asic.h`: stand-ins for the big Linux
  headers, **generated** by `tools/dpm/` from Linux `radeon.h`,
  `radeon_mode.h` and `radeon_asic.h`.  The power-management types are
  copied line for line (each block marked with its Linux file and lines);
  only the kernel services at the top and `struct radeon_device` at the
  end (the members the DPM code uses, Linux names and types) are
  radeon.chip's.
* `shim/linux/*.h`: `math64.h` and `wordpart.h` give the 64-bit division
  and word helpers with the kernel's semantics; the others are empty.

The functions `si_dpm.c` calls from other Linux files (r600_dpm.c,
rv770_dpm.c, btc_dpm.c, ni_dpm.c, radeon_atombios.c, radeon_pm.c, si.c,
...) are in `src/radeon/dpm/lx_*.c`, also generated and unchanged (see
`tools/dpm/README.md`).  `src/radeon/radeon_si_dpm_glue.c` sets up the
device and calls everything in Linux's order.

SMC microcode: linux-firmware `radeon/<chip>_smc.bin` and
`<chip>_k_smc.bin`, `banks_k_2_smc.bin` (new format with header), in
`firmware/radeon/`, picked as Linux `si_init_microcode()` does.
