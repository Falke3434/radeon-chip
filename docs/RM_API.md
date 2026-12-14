# Radeon Resource Manager (RM) – the 3D interface mesa.library uses

kas1e's mesa.library for AmigaOS 4 (Mesa 26.1.5, radeonsi + ACO, hardware
3D) does not go through Warp3D Nova. It talks to the board driver directly,
through an Exec resource:

| Resource | Driver | API |
|---|---|---|
| `RadeonRX_RM.resource` | RadeonRX.chip 2.12 | v3 |
| `RadeonHD_RM.resource` | RadeonHD.chip 5.20 | v3 |
| `RadeonHD_RM.resource` | RadeonHD.chip 3.7 | v1 (no GART path, slow according to the README) |

For supported SI GPUs, a compatible `RadeonHD_RM.resource` enables that
mesa.library backend. Cayman (chipset 61) needs Gallium r600 plus an AmigaOS
winsys; the radeonsi backend cannot run VLIW4. The RM interface is not
by itself proof of OpenGL support. This file collects
what is known; everything marked *(disassembly)* comes from the binaries
(mesa.library from the archive, RadeonHD.chip 3.7) and still has to be
confirmed by `radeon_probe --gfx` (stage 0) under RadeonHD.chip.

## How mesa.library finds the driver *(disassembly, mesa.library 0x1014fa8)*

1. `OpenResource("RadeonRX_RM.resource")`, if absent
   `OpenResource("RadeonHD_RM.resource")`.
2. `res+16` must be a function; `ver = (res+16)(res)` must be **1**
   (otherwise status 7, "resource-version-unsupported").
3. `res+24` (open) and `res+28` (close) must be present (status 6,
   "resource-method-missing").
4. `LockBitMapTags(bitmap, …)` on the target bitmap (status 8 if it fails),
   unlocked again.
5. `ctx = (res+24)(res, bitmap, 1)` (status 9 if NULL).
6. `ctx+16` must be a function; `api = (ctx+16)(ctx)`:
   - `3`: v3 path, about 30 context methods copied from ctx+20..+144;
   - `1`: accepted only for `RadeonHD_RM.resource`; mesa.library builds its
     internal method table from ctx+16..+108 and fills the rest with its
     own adapters (0x1017508);
   - anything else: status 11 ("context-api-unsupported"), context closed with
     `(res+28)(res, ctx)`.

Methods used from a v1 context (offsets in the context): +16, +20, +28, +32,
+36, +40, +48, +52, +56, +60, +64, +68, +72, +76, +80, +92, +96, +104, +108.

Besides the RM, mesa.library reads registers itself (GRBM/SMC index
registers, "register-profile", "gpu-topology"), reads the AtomBIOS through
expansion.library/PCI, and tracks bitmaps through graphics.library (status
names "track-bitmap-failed", "bitmap-address-unavailable"). These are the
next things to analyse.

## The resource in RadeonHD.chip 3.7 *(disassembly, 0x1086774)*

60 bytes, `AllocVecTags`, then `AddResource`:

| Offset | Content |
|---|---|
| +0 | `struct Node`, name "RadeonHD_RM.resource" |
| +16 | `GetResourceVersion` 0x01085350 – returns the word at +40 |
| +20 | 0x010853CC – finds a board by name ("PCI:bus.dev,fn") in the list at +44, calls its open-context method |
| +24 | `OpenContext` 0x010857E8 – `(res, bitmap, flag)`: board from the bitmap's BoardInfo, name "PCI:…", then +20 |
| +28 | `CloseContext` 0x010854A4 |
| +32 | 0x01016230 |
| +36 | 0x010162A8 |
| +40 | version = 1 |
| +44 | list of boards (one node per card, 744 bytes, name "PCI:bus.dev,fn") |

Per board, the SI variant sets chip-specific methods (board+228…+248). The
context itself (164 bytes) is created by board+228 = 0x0108BFE4
(`AllocVecTags(164)`, common init 0x01086084, SI methods at ctx+24, +36,
+44, +48, +52, +56).

## Function names in RadeonHD.chip 3.7

The error messages pass the function name, which ties code to names:
`rhdRMGetResourceVersion`, `rhdRMOpenContext`, `rhdRMCtxGetAPIVersion`,
`rhdRMCtxGetChipSetType`, `rhdRMCtxUnlockCP`, `rhdRMCtxGetCardName`,
`rhdRMOpenContextBM`, `rhdRMCtxLockCP`, `rhdRMCtxGetIndirectBuffer`,
`rhdRMCtxFreeIndirectBuffer`, `rhdRMSICPStart`,
`rhdRMCtxSISubmitIndirectBuffer`, `rhdRMCtxCopyFromVRAM`,
`rhdRMCtxCopyToVRAM` (plus R6xx/Evergreen/NI variants).

## v1 context of RadeonHD.chip 3.7 (probe stage 0 under RadeonHD.chip, 30.11.2026)

Context 0x60276180, 164+ bytes. Function pointers translated to the ELF
addresses of RadeonHD.chip 3.7 and named by the error strings in each
function; "mesa" = used by mesa.library's v1 path.

| Offset | ELF address | Function | mesa |
|---|---|---|---|
| +0, +4 | data | node / links | |
| +16 | 0x010854D0 | GetAPIVersion → word at +128 (= 1) | yes |
| +20 | 0x01085550 | GetChipSetType → board+208 → +60 | yes |
| +24 | 0x01094F40 | R6XX SubmitBufferDirect (SI variant set by board) | |
| +28 | 0x010859F4 | GetIndirectBuffer | yes |
| +32 | 0x0108563C | wrapper: calls +64 with (arg+16, arg+20) | yes |
| +36 | 0x0109934C | SISubmitIndirectBuffer | yes |
| +40 | 0x01085C84 | FreeIndirectBuffer | yes |
| +44 | 0x010902BC | R6XX IsIdle | |
| +48 | 0x01095488 | R6XX WaitIdle | yes |
| +52 | 0x010934D8 | R6XX IsDone (reads SRBM_STATUS, VGT_CNTL_STATUS) | yes |
| +56 | 0x01092BE0 | R6XX WaitDone | yes |
| +60 | 0x010858FC | LockCP | yes |
| +64 | 0x01085648 | UnlockCP (IExec call on board+264) | yes |
| +68 | 0x0109EBE8 | ? (no name string; memory manager area) | yes |
| +72 | 0x0109DB88 | ? | yes |
| +76 | 0x0109F0D4 | ? | yes |
| +80 | 0x0109DA54 | ? | yes |
| +84 | 0x01015238 | ? (board/bitmap helpers, uses rtg.library) | |
| +88 | 0x01015120 | ? | |
| +92 | 0x0101554C | ? | yes |
| +96 | 0x01015C1C | ? (opens rtg.library "main") | yes |
| +100 | 0x01014BB4 | ? | |
| +104 | 0x0109CC90 | CopyToVRAM / CopyFromVRAM (pair) | yes |
| +108 | 0x0109CAD0 | CopyFromVRAM | yes |
| +112 | 0x0109C7E4 | small helper | |
| +116 | 0x0109C7F0 | small helper | |
| +120 | 0x01085710 | GetCardName → board+208 → +4 | |
| +124 | data | board (744-byte node "PCI:…") | |
| +128 | data | API version 1 | |

Still to analyse before radeon.chip can offer the resource: the signatures
and semantics of +28/+36/+40 (indirect buffers), +52/+56 (fences), +68…+80
and +92/+96 (memory), +104/+108 (copies), and how mesa.library calls each
of them.


## mesa.library side of the v1 context *(disassembly, mesa.library)*

mesa.library copies the v1 methods into its own 22-entry table at
device+44 (device = mesa's 224-byte winsys object, ctx at device+4):

| mesa device offset | from | use (as far as known) |
|---|---|---|
| +44 | ctx+16 | API version |
| +48 | ctx+20 | chipset type (→ "tahiti"/"pitcairn"/"oland"/polaris…) |
| +52 | ctx+28 | **GetIB(ctx, 0x8000)** → IB; mesa requires `ib[0]` = CPU pointer (4-aligned, not in the top 32 KB of the address space) and `ib[1]` = 0x8000; mesa then uses 8192 dwords |
| +56 | ctx+32 | **GetIBGPUAddress(ctx, ib)** → u64 (r3:r4) = `ib[4]:ib[5]`, must be aligned |
| +60 | ctx+36 | **SubmitIB(ctx, ib, ndw)** → fence sequence (non-zero, increasing) |
| +64 | ctx+40 | FreeIB(ctx, ib, 0) for IBs that were not submitted |
| +68 | ctx+56 | WaitDone(ctx, seq) |
| +72 | ctx+68 | **AllocBuffer(ctx, size, 8, flags)** → buffer object |
| +76 | ctx+72 | FreeBuffer(ctx, buf) |
| +80 | ctx+76 | **LockView(ctx, buf, 3 = CPU / 12 = GPU)** → view (8 words) |
| +84 | ctx+80 | UnlockView(ctx, view, …) |
| +88 | mesa 0x010174B4 | v1 adapter: `buf+52 == 2` (buffer in heap 2) |
| +92 | ctx+104 | copy (8–9 arguments) |
| +96 | ctx+108 | copy (8–9 arguments) |
| +100 | ctx+92 | ? (RadeonHD: builds a buffer object from a bitmap, flags 3/12) |
| +104 | ctx+96 | ? (RadeonHD: bitmap/rtg.library side) |
| +108 | ctx+48 | WaitIdle(ctx) |
| +112 | ctx+52 | IsDone(ctx, seq) |
| +116 | ctx+60 | LockCP(ctx) |
| +120 | ctx+64 | UnlockCP(ctx) |
| +124 | mesa 0x010174E0 | v1 adapter: `arg != 0` |
| +128 | mesa 0x010174EC | v1 adapter: `arg2 == 0` |

Buffer flags mesa passes to AllocBuffer (by buffer class): 17, 20, 22, 25,
28, 97, 100, 102, 105, 108, 276, 356, 388 (bits 1/2 and 4/8 select CPU and
GPU access, 16/32/64/128/256 further placement; RadeonHD picks heap
preference lists by `flags & 128`, `& 3`, `& 12`, `& 16`).

View (LockView result, 8 words), as mesa checks it: words 0–3 two 64-bit
values (address/size; the second pair must be non-zero), word 4 compared with
device+148, word 6 = ctx, word 7 = the flags given (3 or 12).

## Submission in RadeonHD.chip 3.7 (SISubmitIndirectBuffer, 0x0109934C)

1. `ndw <= ib[1]`; pads the IB with type-2 NOPs (0x80000000) to a multiple
   of 16 dwords; `msync`.
2. `ObtainSemaphore(board+264)`; sequence = board+352, incremented.
3. Ring: `PACKET3(INDIRECT_BUFFER, 2)`, address low | 2 (CP swaps 32-bit
   words: the CPU writes the IB in its own byte order), address high,
   `ndw`; optionally a cache flush (SET_CONFIG_REG 0x85E8 = 0,
   SURFACE_SYNC 0x28C00000 / 0xFFFFFFFF / 0 / 10), then
   `EVENT_WRITE_EOP` (event 0x514, fence address board+348/344, data =
   sequence).
4. Commit, ctx+132 = sequence, the IB goes back to the pool once the
   sequence is done, `ReleaseSemaphore`, return the sequence.

## Status codes of mesa.library (index → name)

0 unknown-status, 1 bad-argument, 2 allocation-failed, 3 exec-unavailable,
4 graphics-unavailable, 5 resource-unavailable, 6 resource-method-missing,
7 resource-version-unsupported, 8 bitmap-lock-failed, 9 context-open-failed,
10 context-method-missing, 11 context-api-unsupported, 12 chipset-invalid,
… 37 cp-lock-failed, 38 wait-idle-failed, … 45 invalid-state,
46 size-unrepresentable, 47 alignment-unrepresentable,
48 memory-request-create-failed, 49 cpu-view-acquire-failed,
50 gpu-view-acquire-failed, 51 request-view-invalid, 52 alignment-not-met,
53 range-invalid, 54 command-allocate-failed, 55 command-object-invalid,
56 command-capacity-invalid, 57 command-stream-empty,
58 command-stream-too-large, 59 submission-outstanding,
60 submit-failed-fatal, 61 wait-failed-fatal, 62 vram-copy-failed-fatal,
65 device-poisoned.

## radeon.chip 0.52

`src/rchip/rchip_rm.c` implements this v1 interface in radeon.chip
(resource and context layout as above, compile-time offset checks in the
file). Heaps: 4 = VRAM behind the CPU aperture (first-fit, GPU only),
2 = GTT (locked main memory, GART pages 8448..16383 -- 0.56: 8448..262143, 991 MB, persistent mapping),
1 = main memory; heap 3 was not offered through 0.64. Since 0.65 SI offers a bounded CPU-visible VRAM heap sharing the P96 allocator (see 0.65-firmware-gart.md); NI retains the old allocation policy. The heap order per flags is
RadeonHD.chip 3.7's. Client IBs go through radeon.chip's ring with a full
barrier before and the 2D state re-emitted after them (INDIRECT_BUFFER opcode
0x32 as Linux radeon and RadeonHD.chip on SI; 0.52 used 0x3F, which the SI
microcode skips -- fixed in 0.53). Copies (+104/+108)
return -1. Not yet verified on hardware.

## Still open

- AllocBuffer: meaning of each flag bit, the heaps (VRAM visible / VRAM
  invisible / GTT), the 80+-byte buffer object (mesa reads +52).
- LockView/UnlockView: exact view layout and what UnlockView's extra
  argument does.
- ctx+92 / +96 (bitmap-backed buffers via rtg.library), the two copies.
- What mesa.library reads/writes directly (registers over PCI, AtomBIOS).

## Probe stage 0

`radeon_probe --gfx` (and `--all`) now starts with stage 0: it opens both
resources, prints every word of the resource and of a context opened on the
Workbench bitmap, marks the words that point into the driver's code (as an
offset from `GetResourceVersion` and, for RadeonHD.chip 3.7, as the address
in the ELF file), calls the resource version and the context API version,
and closes the context again – exactly the first calls mesa.library makes.
Since 0.52 it also makes the calls mesa.library makes while running
(chipset, LockCP, AllocBuffer with flags 17/20/97/276, views, TrackBitMap,
GetIB, a submitted IB with WRITE_DATA into a GTT buffer read back by the
CPU, FreeIB, idle, FreeBuffer), under both drivers.
One run under RadeonHD.chip 3.7 gives the complete map
"context offset → RadeonHD function", which is the template for radeon.chip.

## Separate Cayman topology resource v1 (integrated in 0.64)

`radeon.cayman.topology.resource` is the project-specific companion API
required by Mesa r600, not an extension of the original RadeonHD RM vector
table. The exact client headers are `include/rchip/rm_topology{,_native}.h`.
The 32-byte PPC32 resource has a query pointer at +28 and returns a
96-byte native-endian payload. The driver captures the per-SE masks and
validated geometry at Cayman initialization; query verifies the RM
identity, state, GART and capacity constraints before copying the payload.
No synthetic default topology or register writes in the query.

After a cold reboot, check `rm: separate Cayman topology resource v1 added`
and `rm: Cayman topology query PASS`. The latter runs the same decoder as
Mesa without opening a GPU context. A failed query prints its status.
The existing RM resource and version are unchanged; SI/CIK do not publish
the Cayman resource. Mesa 0.57 does not need rebuilding for this change.
