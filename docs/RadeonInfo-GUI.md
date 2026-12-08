# RadeonInfo System and Display controls (0.64)

## System page

- **Warm Reboot** confirms and launches `Reboot FAST SYNC` asynchronously.
  FAST keeps the loaded kernel modules resident, not the validity of old OS
  object pointers. The Exec reset callback prepares the GPU; the next
  resident entry obtains fresh PCI and PCIGraphics objects and reconstructs
  the driver runtime. No old BoardInfo, GART pages or task pointers are reused.
- **Cold Reboot** confirms and launches `Reboot SYNC` asynchronously. RadeonInfo
  uses private `NIL:` streams and exits immediately so it does not retain its
  current-directory lock while DOS inhibits volumes. It requests a full
  guest/system reboot; it does not power off the QEMU host.
- Both commands use DOS `SystemTagList`; the GUI does not synthesize keyboard
  reset events.

## Display page

- Connector inventory comes from the chip-side AtomBIOS connector table,
  HPD sense and DDC/AUX EDID probes. The GUI never reads or writes display
  registers directly.
- Each row reports connector type, EDID monitor name (or manufacturer /
  product fallback), detection state and current active output.
- **Rescan** submits `RCHIP_DISPLAY_REQ_REFRESH` to the driver's existing DPM monitor task. The Switch and Rescan buttons use natural widths rather than stretching across the row.
- **Use selected** submits connector index + 1. The driver's existing DPM monitor task waits for
  DMA/CP idle, probes the target again, disables the previous encoder,
  validates the current Workbench resolution against the target monitor's
  EDID modes, programs the new route and restores scanout/cursor/DPM/audio
  state. Failed mode commits restore the previous connector and timing.
- Only one output is active. The current Workbench resolution must exist in
  the target monitor's EDID mode list. The GUI does not change the Picasso96
  screen-mode database, and it does not create simultaneous multi-monitor
  desktops.

## Shared information ABI

`RCHIP_INFO_VERSION` is 7. The previous version-6 block is still accepted by
`rchip_info_valid`, but does not expose display controls. The appended fields
contain connector snapshots, a generation counter, worker-ready flag,
request and result. The driver owns the snapshots; only the request fields
are written by RadeonInfo. All KMS and MMIO work stays in the chip module.

## Validation status

The corrected GUI layout and buttons were confirmed by the user. Manual
HDMI/DVI switching was also confirmed. The previous FAST rebind implementation
failed with an ISI exception during RadeonBoard resident initialization.
The fresh-initialization correction requires a new native PPC build and a
QEMU/VFIO test; see docs/0.64-warm-reboot.txt for the expected markers.
