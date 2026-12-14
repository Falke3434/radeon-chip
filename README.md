# radeon.chip — 0.65

A free Picasso96 chip driver for ATI/AMD Radeon graphics cards on
AmigaOS 4.1 PPC (big endian), written from scratch.

**Experimental. Use at your own risk; there is no liability for damaged
hardware.** Hardware tests have been performed on Radeon R9 270X (Pitcairn)
and HD 6950 (Cayman) in QEMU (AmigaOne) with VFIO passthrough. Other cards
and real AmigaOS hardware are not confirmed by these tests.

Version **0.65** adds lossless firmware packing, SI GART/RM corrections and
CPU-visible VRAM for Mesa (heap 3), the Linux-style deferred 2D state restore
after Mesa command buffers on all SI chips, and SI display-side HDMI audio
(see [CHANGELOG.md](CHANGELOG.md) and the 0.65 documents in `docs/`).
Hardware qualification of these changes is pending.

Version **0.64** consolidated all development since 0.63, including the
FAST-reboot fresh-initialization path (Warm Reboot confirmed five times in a
row on the HD 6950 in QEMU; SI and CIK not yet tested). See
[CHANGELOG.md](CHANGELOG.md), [warm-reboot notes](docs/0.64-warm-reboot.txt)
and [technical status](docs/0.64-status.txt) for hardware evidence.

The hardware implementation follows the Linux Radeon driver and AMD firmware.
The project reuses its own SI drawing and synchronization infrastructure where
applicable. RadeonHD 3.7 recovery/disassembly and measured behavior are only
supplementary AmigaOS references, not original source or a correctness oracle.
No proprietary implementation is incorporated.

The Cayman topology companion resource required by Mesa r600 0.57 is
now integrated into this source tree. No separate Mesa driver patch is
needed. See [RM API](docs/RM_API.md#separate-cayman-topology-resource-v1-integrated-in-064)
for the boot-time query check.

## Driver modules and supported graphics cards

One source tree, three driver modules - one per GPU family. Choose the
module by the **GPU chip** of your card, not by its marketing name: AMD
sold the same chip under several names. If unsure, `radeon_probe` shows
the chip.

| Module | GPU family | Support |
|---|---|---|
| `radeon_ni.chip` | Northern Islands (HD 6000) | Cayman: full; other NI chips: picture only |
| `radeon_si.chip` | Southern Islands (HD 7000, R7, R9) | full |
| `radeon_cik.chip` | Sea Islands (HD 7790, R7 260, R9 290) | picture only |
| `radeon.chip` | all of the above plus Evergreen (HD 5000) | optional, only for HD 5000; not in the normal build (see below) |

**full** = 2D and composite acceleration, GART, power management (DPM) and
Mesa support (RadeonHD_RM.resource).
**picture only** = Workbench and screen modes, no acceleration or DPM.

The normal build produces only the three family modules. The universal
`radeon.chip` is needed only for HD 5000 (Evergreen) cards and is built
separately with `./radeon_probe_os4_build.sh atom ALL`.

### Graphics cards

| Graphics card | GPU chip | Module | Status |
|---|---|---|---|
| HD 6950, HD 6970, HD 6990 ¹ | Cayman | `radeon_ni.chip` | full - **tested (HD 6950)** |
| HD 6790, 6850, 6870 | Barts | `radeon_ni.chip` | picture only, untested |
| HD 6570, 6670 | Turks | `radeon_ni.chip` | picture only, untested |
| HD 6450 | Caicos | `radeon_ni.chip` | picture only, untested |
| HD 7950, 7970, R9 280, 280X | Tahiti | `radeon_si.chip` | full, untested |
| HD 7850, 7870, R7 265, R9 270, 270X | Pitcairn | `radeon_si.chip` | full - **tested (R9 270X)** |
| HD 7750, 7770, R7 250X | Cape Verde | `radeon_si.chip` | full, untested |
| R7 240, R7 250 (Oland variants) | Oland | `radeon_si.chip` | full, untested |
| HD 7790, R7 260, 260X | Bonaire | `radeon_cik.chip` | picture only, untested |
| R9 290, 290X | Hawaii | `radeon_cik.chip` | picture only, untested |
| HD 5450 - HD 5970 | Evergreen | `radeon.chip` | picture only, untested |

¹ HD 6990: dual GPU; only one GPU is used.

**Not supported:** Hainan (mobile chip without display output), X1000 and
HD 2000-4000 (detected by `radeon.chip`, picture not confirmed), Tonga,
Fiji, Polaris, Vega, Navi and newer, integrated/APU graphics, CrossFire and
multi-GPU.

**Displays:** one active output at a time; the driver starts with the first
connector that delivers an EDID. RadeonInfo can rescan and switch to another
monitor if it supports the current Workbench resolution.

A card listed here is not a guarantee that it works. "Tested" means tested
in QEMU (AmigaOne) with VFIO passthrough during development.

## Features

- Workbench, monitor EDID modes, palette, hardware mouse pointer (classic
  3-colour and AISS truecolour pointers), polling VBlank and single-output
  display handling on supported display families.
- Hang detection as in Linux on all families: the 3D and DMA engines count
  as hung only after 10 s without progress, so slow work at low DPM clocks
  no longer causes false GPU resets.
- **Northern Islands (Cayman):** native DMA and VLIW4 raster/ROP, template,
  pattern, compositing (including fast two-texture SrcOver masks), restricted
  affine vertex arrays and destination-alpha operations; optional native
  8-/16-bit raster and packed RGB composite paths gated by hardware self-tests.
  GART (1 GiB, VM context 0), native IBs, RM and invisible VRAM transfers;
  NI DPM with live SCLK/MCLK diagnostics. No working Cayman OpenGL backend
  is supplied: Mesa Gallium r600 and AmigaOS winsys integration are required.
- **Southern Islands:** existing GCN 2D/compositing, 1 GiB GART, RM for
  compatible mesa.library, DPM and IRQ paths retained. Earlier Mesa tests
  include yquake2, yquake2 Remaster and MACE on SI.
- **RadeonInfo** and **radeon_probe**: shared tools for all module builds,
  including read-only diagnostics under another active driver. RadeonInfo
  provides Warm Reboot (`Reboot FAST SYNC`) with reset preparation and fresh OS-object acquisition,
  full Cold Reboot (`Reboot SYNC`), connector/EDID inventory, rescan and
  compact manual single-output controls through the chip driver's DPM task.
- DCE5 HDMI display-side configuration; no HDMI PCM playback, AHI driver,
  video decoding or new Warp3D driver included.

Not all operations or pixel formats are hardware accelerated. Cayman full
VBlank delivery, precise GPU occupancy, live fan PWM/RPM, all packed-format
paths and the SysMon stability fix still need target validation.

## Installation

Keep your existing driver and boot entry as a fallback.

1. Copy the appropriate `.chip` file(s) to `SYS:Kickstart/` under their
   **original names**. Never rename a family module to `radeon.chip` or
   `RadeonHD.chip`.
2. Copy your existing `SYS:Kickstart/Kicklayout` section (from `LABEL` to
   the next `LABEL` or end of file). Give the copy a new label such as
   `Radeon-Test`.
3. In the new section replace the `RadeonHD.chip` MODULE line with exactly
   **one** of the following, matching your GPU:

   | GPU family | Kicklayout line |
   |---|---|
   | NI / HD 6950 | `MODULE Kickstart/radeon_ni.chip` |
   | SI / R9 270X | `MODULE Kickstart/radeon_si.chip` |
   | CIK / R9 290 | `MODULE Kickstart/radeon_cik.chip` |
   | Evergreen / HD 5000 (only with the separately built universal module) | `MODULE Kickstart/radeon.chip` |

   All family files may remain on disk, but do not activate all of them
   in one boot entry. Although only the matching resident claims the GPU,
   the SLB loads every listed module before that selection. A combined
   module configuration failed during hardware testing; the exact size
   limit is unknown. Do not mix releases or activate ALL alongside a
   specialised module in the same boot entry.
4. Reboot and select `Radeon-Test`. The original entry remains available.

The saved RadeonHD screen mode may not match the new driver. If Workbench
starts at 640x480, choose a `Radeon:` mode in Prefs/ScreenMode and press
**Use**, not Save, while testing. Copy the matching `RadeonInfo` and
`radeon_probe` to `SYS:Utilities/` and `C:` or another suitable location.

### Performance level

SI and Cayman use the common setting `ENVARC:radeon.chip/dpm_level`.
Select High / Auto / Low in RadeonInfo or use the shell:

```
SetEnv SAVE radeon.chip/dpm_level high
```

`high` is the default and recommended benchmark baseline; `auto` allows
firmware-controlled clock transitions and `low` forces the lowest level.
For Cayman all three DPM levels were observed during development. Actual
fan PWM/RPM and effective thermal throttling have not been verified; BIOS
fan data is nominal and table voltages are not physical measurements.
See the [technical status](docs/0.64-status.txt) for diagnostic switches.

### Mesa switches (Southern Islands)

| Setting | Effect |
|---|---|
| `SetEnv SAVE radeon.chip/defer_2d off` | restore the 2D state after every mesa.library command buffer (default: before the next 2D operation, as Linux) |
| `SetEnv SAVE radeon.chip/rm_vram3 off` | no Mesa buffers in CPU-visible card memory (heap 3); heap 4 stays |
| `SetEnv SAVE radeon.chip/rm_vram off` | no Mesa buffers in card memory at all (heaps 3 and 4) |

All are read once after boot. mesa.library reads the resulting heap
capacities from `radeon.rm.heaps.resource` instead of probing with a
256 MB test allocation.

## Family-specific builds

| Command (`make -f Makefile.radeon`) | Output in `build/radeon/` |
|---|---|
| `chip-ni` or `chip GPU=NI` | `radeon_ni.chip` |
| `chip-si` or `chip GPU=SI` | `radeon_si.chip` |
| `chip-cik` or `chip GPU=CIK` | `radeon_cik.chip` |
| `chip GPU=ALL` | `radeon.chip` (optional universal module) |
| `chip-families` or `chip` | All three specialised modules |
| `info` / `all ATOM=1` | `RadeonInfo` / `radeon_probe` |

The Docker script builds the three specialised modules and universal tools
by default. To build just one module and the tools, use
`./radeon_probe_os4_build.sh atom NI` (or `SI`, `CIK`, `ALL`). Use a clean
build or a fresh `BUILD` directory when changing diagnostic flags.

## Reporting problems

Please always include:

- the system (real hardware or QEMU with version, machine and
  passthrough), and the AmigaOS version
- the graphics card (exact model, PCI ID such as `1002:6810`),
  connector, monitor and resolution
- the driver and its version
- what works and what does not
- these two files:

```
radeon_probe --all >RAM:probe.txt
DumpDebugBuffer >RAM:radeon.log
```

If the screen stays black, press Amiga+E on the Workbench, type the
command blind and press Return, then copy `RAM:radeon.log` to a USB
stick and boot with your old driver to fetch it.

## Building

The build runs in the Docker image `walkero/amigagccondocker:os4-gcc11`.
From the top directory:

```
./radeon_probe_os4_build.sh          # three family chips, RadeonInfo, radeon_probe
./radeon_probe_os4_build.sh noatom   # radeon_probe without atom.c (read-only)
./radeon_probe_os4_build.sh clean    # remove build/ and dist/
```

The results are placed in `dist/`. Use the matching module and tools from the same release.

The Linux power management code in `src/radeon/dpm/lx_*.c` is generated
from the Linux sources by `tools/dpm/gen_dpm_linux.py`; see
`tools/dpm/README.md`. Do not edit the generated files by hand.

## Source layout

| Directory | Content |
|---|---|
| `src/rchip/` | the chip driver: Picasso96 BoardInfo hooks, init, modes, acceleration, power management glue, info block and RadeonInfo display-request handling in the existing DPM monitor task |
| `src/radeon/` | hardware layer: probe, AtomBIOS glue, display, SI/Cayman graphics engines, GART, ported Linux code |
| `src/radeon/dpm/` | Linux power management code, generated (see above) |
| `src/tools/` | radeon_probe and RadeonInfo |
| `include/` | headers of the driver and the hardware layer |
| `third_party/atom/` | Linux AtomBIOS interpreter and tables, unchanged |
| `third_party/radeon/` | Linux radeon register and state headers, unchanged |
| `firmware/radeon/` | GPU microcode from linux-firmware, unchanged |
| `tools/` | DPM code generator, host checks, shader sources |
| `docs/` | technical notes and historical versions (`docs/RADEON_PORT.md`, German) |

## Licence

MIT, see `LICENSE`. Files taken from the Linux kernel keep their
original copyright notices (MIT). The firmware in `firmware/radeon/` is
AMD microcode from linux-firmware, redistributable in binary form under
the terms in `firmware/radeon/LICENSE.radeon`.

## Credits

- The starting point was virtiogpu.chip by derfsss (Picasso96 BoardInfo
  layout, PCIGraphics.card hook and library frame).
- The Linux radeon driver developers (AMD, Red Hat and others) for the
  code and documentation this driver is based on.
- kas1e for mesa.library.
- AI was used during development.
