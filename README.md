# radeon.chip

A free Picasso96 chip driver for ATI/AMD Radeon graphics cards on
AmigaOS 4.1 PPC, written from scratch.

**Experimental. Use at your own risk; there is no liability for damaged
hardware.** So far it has only been tested with an R9 270X (Pitcairn) in
QEMU (AmigaOne machine) with the card passed through via vfio. Reports
from other cards and from real hardware (X5000, A1222, Sam460,
Pegasos2, ...) are very welcome.

The hardware side follows the Linux radeon driver: the AtomBIOS
interpreter, register definitions, the 3D engine start-up and the power
management come from the Linux kernel, mostly unchanged. The GPU
microcode comes from linux-firmware.

## Features

- Workbench, palette, and screen modes read from the monitor's EDID
- Hardware mouse pointer (HD 5000 and newer)
- Southern Islands cards (HD 7000 / R7 / R9 200):
  - 2D acceleration and compositing on the GPU (all 15 Porter-Duff
    operators, alpha masks, scaling, SDL2 vertex arrays)
  - 1 GB GART (the GPU can access main memory)
  - 3D through kas1e's mesa.library (via RadeonHD_RM.resource);
    tested with yquake2, yquake2 Remaster and MACE
  - dynamic power management like Linux (since 0.60): the card's SMC
    sets clocks and fan by load and temperature, with a performance
    level setting (auto / low / high, default high)
- **RadeonInfo**: a window showing card, VBIOS, clocks, voltages,
  power levels, temperature, fan, load, memory and screen mode
- **radeon_probe**: a test and report tool; it also runs read-only
  under the original RadeonHD driver

Not yet: HDMI audio, video decoding.

## Supported cards

Level 1 = picture: Workbench, screen modes, palette, mouse pointer
(drawing is done by the CPU).
Level 2 = additionally GPU acceleration, compositing, GART, Mesa and
power management.

| Family | Cards | Level | Tested |
|---|---|---|---|
| Pitcairn | HD 7850, 7870, R7 265, R9 270/270X | 1 + 2 | R9 270X |
| Cape Verde | HD 7750, 7770, R7 250X | 1 + 2 | no |
| Tahiti | HD 7950, 7970, R9 280/280X | 1 + 2 | no |
| Oland | R7 240, R7 250 | 1 + 2 | no |
| Evergreen | HD 5000 series | 1 | no |
| Northern Islands | HD 6000 series | 1 | no |
| Sea Islands | HD 7790, R7 260/260X (Bonaire), R9 290/290X (Hawaii) | 1 | no |

Detected, but no picture yet: X1000 series, HD 2000 to HD 4000.

Not supported: R9 285/380 (Tonga), R9 Fury, RX 400/500 (Polaris), Vega,
RX 5000 and newer.

## Installation

Your current driver stays installed; radeon.chip is added as a second
entry in the Kickstart boot menu.

1. Copy `radeon.chip` to `SYS:Kickstart/`.
2. Open `SYS:Kickstart/Kicklayout` in a text editor. Copy your existing
   section (from `LABEL` up to the next `LABEL` or the end of the file)
   and append the copy at the end.
3. In the copy, rename the label (for example `LABEL Radeon-Test`) and
   replace `MODULE Kickstart/RadeonHD.chip` with
   `MODULE Kickstart/radeon.chip`.
4. Reboot and choose "Radeon-Test" in the boot menu.

To go back, simply boot the first entry.

On the first start the Workbench opens in 640x480, because the saved
screen mode belongs to RadeonHD.chip. In Prefs/ScreenMode choose a
"Radeon:" mode with 32 bit and press **Use**, not Save (Save would also
change the start with RadeonHD.chip).

Copy `RadeonInfo` and `radeon_probe` anywhere you like, for example to
`SYS:Utilities/` and `C:`.

### Performance level

On Southern Islands cards the performance level can be changed in
RadeonInfo ("Clocks & voltages", "Performance level"). The change takes
effect immediately; "Save" stores it in
`ENVARC:radeon.chip/dpm_level`, which the driver reads after every
boot. Without RadeonInfo:

```
SetEnv SAVE radeon.chip/dpm_level auto
```

- `high` (default): the card stays at its highest level
  (R9 270X: 1070 MHz engine, 1400 MHz memory). Fan and thermal
  protection are still controlled by the SMC.
- `auto`: the SMC chooses the level by load. Under AmigaOS the GPU is
  often only 10-25 % busy even in games, so the card stays at low clocks
  and the system feels slower.
- `low`: always the lowest level.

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
./radeon_probe_os4_build.sh          # radeon.chip, RadeonInfo, radeon_probe
./radeon_probe_os4_build.sh noatom   # radeon_probe without atom.c (read-only)
./radeon_probe_os4_build.sh clean    # remove build/ and dist/
```

The results are placed in `dist/`. The build must compile without
warnings.

The Linux power management code in `src/radeon/dpm/lx_*.c` is generated
from the Linux sources by `tools/dpm/gen_dpm_linux.py`; see
`tools/dpm/README.md`. Do not edit the generated files by hand.

## Source layout

| Directory | Content |
|---|---|
| `src/rchip/` | the chip driver: Picasso96 BoardInfo hooks, init, modes, acceleration, power management glue, info block |
| `src/radeon/` | hardware layer: probe, AtomBIOS glue, display, SI 3D engine, GART, ported Linux code |
| `src/radeon/dpm/` | Linux power management code, generated (see above) |
| `src/tools/` | radeon_probe and RadeonInfo |
| `include/` | headers of the driver and the hardware layer |
| `third_party/atom/` | Linux AtomBIOS interpreter and tables, unchanged |
| `third_party/radeon/` | Linux radeon register and state headers, unchanged |
| `firmware/radeon/` | GPU microcode from linux-firmware, unchanged |
| `tools/` | DPM code generator, host checks, shader sources |
| `docs/` | design notes and version history (`docs/RADEON_PORT.md`, German) |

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
