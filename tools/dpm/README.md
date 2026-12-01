# tools/dpm -- generators for the Linux DPM code

The SI power management of radeon.chip 0.60 is Linux code.  Two files
(`si_dpm.c`, `si_smc.c`) are used as they are; everything else they need
from Linux is extracted with these scripts, so nothing is retyped:

* `gen_shim_radeon_h.py <linux radeon dir> <out>` builds
  `third_party/radeon/dpm/shim/radeon.h`: the power-management types of
  Linux `radeon.h` / `radeon_mode.h` copied by line range (marked), plus
  `shim_radeon_h_head.inc` (kernel services) and `shim_radeon_h_tail.inc`
  (struct radeon_device with the members the DPM code uses).
* `LINUX_RADEON=<linux radeon dir> gen_dpm_linux.py src/radeon/dpm`
  builds `src/radeon/dpm/lx_<file>.c`, one per Linux source file: the
  functions listed in `dpm_functions.txt` (found with a transitive scan
  of what si_dpm.c / si_smc.c call), copied unchanged with file and line,
  in source order, with the file-scope #defines, types and tables they
  use (also unchanged).  `adapted_<file>.inc` is appended where Linux code
  had to differ (DRM CRTC list, radeon_pm_init without sysfs, ...); every
  such piece is marked "ADAPTED" and says what differs and why.
* `linux_funcs.py`: the function finder both use.

Linux tree: torvalds/linux `4dce97c6c265` (as `third_party/atom`).  After
regenerating, check that the marked blocks still equal the source: the
check in docs/RADEON_PORT.md (0.60) compares every block with the Linux
file at the given line.
