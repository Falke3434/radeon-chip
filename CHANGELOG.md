# Changelog

## 0.65 — 2026-12-13

### Firmware, GART and RM (Southern Islands)

- Lossless firmware compression with verified original length and CRC32; the original firmware files and their metadata stay in `firmware/radeon`. See docs/0.65-firmware-gart.md.
- SI: CPU-visible VRAM (heap 3) shared with the Picasso96 allocator, bounded to a quarter of the aperture with at least 1/8 left free for Picasso96 (no eviction as Linux TTM has, so the share stays small). `ENV:radeon.chip/rm_vram3 = off` disables only heap 3; `rm_vram = off` still disables heaps 3 and 4.
- SI: GART placed within the VRAM address32 window where possible, dummy PTE as local VRAM, DMA segments checked before publishing PTEs, temporary mappings retired only after completion (otherwise GART/RM quarantined until reboot).
- Constant-time RM free-space totals; no RM ABI change, no UVD changes.
- Cache/IB: full-page proof of cache-inhibited CPU views (same MMU mask as Mesa, 0x4c2 == 0x82); the three most recent IB addresses per SI RM context stay reserved for Mesa's four-deep FIFO. See docs/0.65-cache-ib.md.
- Heap capacities for mesa.library as a separate, versioned resource `radeon.rm.heaps.resource` (`include/rchip/rm_heaps.h`, the Linux `DRM_RADEON_GEM_INFO` equivalent): GTT, hidden and visible VRAM capacities, GART range and the current `rm_vram`/`rm_vram3` switches. Lets Mesa drop its 256 MB start-up test allocation. RM v1 ABI unchanged; RadeonHD.chip has no such resource and Mesa keeps its old probe there.
- GTT (heap 2) block pool after Linux `ttm_pool` (`include/rchip/rm_gtt_pool.h`): a freed block the GPU is done with keeps its locked memory and its started DMA and serves the next buffer of the same size; only the GART entries are given back. At most 64 MB in 64 blocks, oldest first out; drained completely when main memory runs short. Saves AllocVecTags/AVT_Lock and StartDMA on reuse (Mesa context create/destroy cycles).
- Log: the heap 3 limit is printed as a quarter of the aperture (was printed as half).
- Linux model for client command buffers on all SI chips: after a mesa.library command buffer only the barrier, the coherency register and the fence follow; the next native 2D operation restores the complete 2D state itself (after the full barrier), with its own ring reserve (256 dwords, checked at run time and logged as "step 3b"). No Mesa marker needed; `ENV:radeon.chip/defer_2d = off` restores after every command buffer as before. See docs/GART-HOTPATH-0.65.md.

### Display-side audio (Southern Islands)

- DCE6 endpoint activation order as Linux (`dce_v6_0`): endpoint off during detection and link changes, on after transmitter, DTO/AFMT and packet setup, with readback check; unrelated DTO source bits kept.
- AZALIA_SCLK_CONTROL golden bits checked at the initialization stages.
- The PCI HDA function is visited once per boot, early: AmigaOne BAR64 high-dword repair (verified, decode/BME off during the repair) and a read-only snapshot. Later checkpoints read only GPU-side registers. See docs/0.65-si-audio.md.

### Display (Southern Islands)

- Single active output as on Cayman: after the selected mode is committed, other CRTCs still running from the VBIOS are switched off by their ATOM tables, and an independent stale TMDS backend (DIG BE enable bit only, PHY clocks kept) is disabled. Fixes the stale ghost picture on a DVI monitor when HDMI is selected at boot (HD 7000/R7/R9, not Hainan). Log: "kms: SI inactive CRTCn off", "kms: SI unused TMDS DIGn backend disable". The cleared backend enable bit is restored before that DIG is enabled again (RadeonInfo manual switch HDMI -> DVI stayed black on both monitors; the ATOM encoder tables do not set it). Log: "kms: DIGn backend enable restored for this output", after a switch "kms: switched output on DIGn: FE/BE/EN".

### Cayman

- Visible Picasso96 card-memory blocks on 512-byte GPU boundaries (native Mesa colour attachments); other families keep 256 bytes. See docs/0.64-cayman-mesa-alignment.txt.

### Validation

Host checks, host tests, family builds and firmware checks pass. Native build and hardware verification of the 0.65 changes are pending.

## 0.64 — 2026-12-04

Complete update to 0.63, with the following changes consolidated into a single release.

### Added

- Separate Northern Islands (`radeon_ni.chip`), Southern Islands (`radeon_si.chip`) and Sea Islands/CIK (`radeon_cik.chip`) modules with family-specific firmware and code selection. The optional `radeon.chip` universal build remains available.
- Native Cayman initialization: golden registers, memory-controller and address geometry, CP/RLC firmware, command ring, DMA and hardware self-tests.
- Cayman DPM based on the VBIOS and Linux NI code, including SCLK, MCLK, VDDC/VDDCI tables, performance profiles and clock/thermal diagnostics.
- Cayman GART (VM context 0), native command submissions, indirect buffers, RM buffers and transfers to/from non-CPU-visible VRAM.
- Native Cayman VLIW4 2D and compositing: raster/ROP, fills, copies, overlapping blits, templates and patterns, Porter-Duff blending, source/destination alpha and masks, scaling/filtering, restricted affine triangle lists, and RAM bitmap staging via GART.
- Fast two-texture SrcOver mask shader with direct VRAM rendering and GPU staging; persistent drawing state and shared fences.
- Self-test-gated native 8-/16-bit raster and packed RGB565/RGB555 bitmap compositing/conversion, including endian variants and odd coordinates/widths.
- DCE5 HDMI display-side configuration and diagnostics, including DTO, ACR and InfoFrames (not PCM playback).
- Cayman hardware VBlank/IH diagnostic and experimental Picasso96 delivery modes; polling remains the default.
- Extended RadeonInfo and radeon_probe diagnostics for family, clocks, voltage tables, GART/RM, fan data, drawing paths and hardware test results.
- Added RadeonInfo Warm Reboot (`Reboot FAST SYNC`) and Cold Reboot (`Reboot SYNC`) with confirmation and asynchronous DOS command launch.
- Added driver-owned display connector inventory (HPD/DDC/AUX/EDID), monitor identification, active-output status, rescan and guarded manual connector selection at the current Workbench resolution. The Switch and Rescan controls use compact natural widths.

### Improved / fixed

- Integrated the Cayman topology resource v1 required by Mesa r600 0.57 directly into the driver. Exposes validated initialization geometry, masks, GART/VRAM capacities and clock; existing RadeonHD RM v1 ABI unchanged. Includes publication diagnostics and a boot-time query check. Native target verification pending.

- Correct FAST restart: never reuse prior-boot PCI, interface, BoardInfo, allocator or worker-task pointers. Acquire fresh OS objects and rebuild the runtime at resident entry. Prepare hardware through the existing Exec reset callback, stop new drawing/display/DPM submissions and check retained GPU state before restarting. Confirmed on the HD 6950 (QEMU/VFIO): five Warm Reboots in a row, each with reset preparation PASS and a complete fresh initialization; SI and CIK not yet tested.
- Fix RadeonInfo compilation with the AmigaOS SDK by using only supported DOS command tags and two private NIL: streams.
- Reduce unnecessary shader/state initialization, intermediate surfaces and CPU mask expansion. Keep efficient existing SI and DMA paths.
- Disable unused display controllers and independently identified stale TMDS outputs when switching Cayman to a single active display; improve connector rollback and scanout geometry validation.
- Check pitch, coordinates, bitmap allocation ranges, overlapping copies, DMA/CP completion and buffer lifetimes before reuse or software fallback; guard RM/GART frees and explicit DPM transitions.
- Extend host and hardware self-tests, including guard bytes, pixel formats, command packets and family builds. Add optional synchronous drawing and allocation tracing for stability diagnosis.
- Unify public version metadata across chip modules and tools; retain independent information-block and RM ABI versions.

- Hang detection as in Linux `radeon_ring_test_lockup`: a ring (3D engine fences, CP ring space, DMA engine) counts as hung only after 10 s without progress of its read pointer or fence, no longer after a fixed 500 ms. Fixes false GPU resets at low DPM clocks (R7 240/Oland tester log, 0.63: two resets in GfxBench2D at 300/150 MHz while the engine was still working). Applies to all families.
- Truecolour (AISS) mouse pointer: `SetSpriteImage` uses the ARGB image the system provides at BoardInfo +1638 (with the extension flag, bit 29, and size value above 1641), as RadeonHD.chip 3.7 and RadeonRX.chip do; otherwise the classic 3-colour image as before. Cursor in non-premultiplied ARGB mode (`CURSOR_24_8_UNPREMULT`, as RadeonHD.chip). All families (DCE4 and newer).
- `BoardInfo.MemoryClock` is filled (Hz: highest PowerPlay memory clock, else the set or boot clock), so Ranger and similar tools show it.
- `boardinfo.h`: bit 29 renamed to `BIB_EXTENDEDBOARDINFO` (was the unused guess `BIB_NOMASKEDBLITS`); offset and accessor for the ARGB pointer image added.

### Known limitations

- Experimental source release. The 16-bit Workbench improvement and manual HDMI/DVI switching have been confirmed by the Cayman tester. Warm Reboot has been confirmed on Cayman only; exhaustive packed-format validation and Warm Reboot on SI/CIK remain pending. After a Warm Reboot the last Workbench picture stays visible until the driver sets the first mode again. The reproducible SysMon 2D test / Workbench drawer crash has not been conclusively fixed.
- Manual display switching is single-output only, requires valid EDID and the current Workbench resolution on the target monitor; it does not change the Picasso96 screen mode list or provide simultaneous multi-monitor desktops. Cayman full VBlank delivery, precise GPU occupancy, live fan PWM/RPM and actual thermal throttling are not verified. Maximum/Minimum and unsupported composite combinations use fallbacks; pixel-exact parity with graphics.library is not guaranteed.
- Cayman OpenGL requires a separate Gallium r600/AmigaOS winsys integration; the existing SI Mesa backend is not sufficient. No new CIK acceleration, HDMI PCM/AHI playback or video decoder is included.
- FAST/Warm Reboot fresh initialization requires a new QEMU/VFIO target test. If reset preparation or fresh initialization reports failure, use Cold Reboot. The 16-bit RGB565/RGB555 acceleration paths are retained unchanged.

See [README](README.md) for GPU/module selection and installation, [warm-reboot notes](docs/0.64-warm-reboot.txt) for the reset test procedure, and [0.64 technical status](docs/0.64-status.txt) for earlier hardware evidence.

## 0.63 and earlier

The existing release history up to and including 0.63 is retained in [docs/RADEON_PORT.md](docs/RADEON_PORT.md#5-versionen).
