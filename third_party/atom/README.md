# third_party/atom -- Linux AtomBIOS interpreter

The radeon chip needs an AtomBIOS interpreter to initialise ("post") the
card and, later, to program CRTCs, PLLs and encoders through the card's
own BIOS tables.  These files are taken unchanged from the Linux radeon
driver:

| File | From | License |
|---|---|---|
| `atom.c`, `atom.h`, `atom-bits.h`, `atom-names.h` | `drivers/gpu/drm/radeon/` | MIT (AMD 2008) |
| `atom-types.h` | `drivers/gpu/drm/radeon/` | MIT (Red Hat 2008) |
| `atombios.h`, `ObjectID.h` | `drivers/gpu/drm/radeon/` | MIT (AMD 2006-2007) |
| `pptable.h` | `drivers/gpu/drm/radeon/` | MIT (AMD 2013) |
| `radeon_family.h` | `drivers/gpu/drm/radeon/` | MIT (AMD, Red Hat 2008) |

Linux tree: torvalds/linux master, commit `4dce97c6c265` (2026-11-24).  All files come from that one tree; do not mix versions.  Each
file keeps its own license header.

`radeon_family.h` (the `CHIP_*` list) is used by every `radeon_*` file,
so this directory is always on the include path.  The other files are
only used in a build with `ATOM=1`.

## How atom.c is built

* `include/radeon/radeon_kpi.h` is force-included in front of `atom.c`
  (`-include radeon/radeon_kpi.h`).  It provides exactly what atom.c and
  its headers use: fixed-width types, byte order, `get_unaligned_le32`,
  logging, `kzalloc`/`kzalloc_obj`/`kcalloc`/`kfree`, no-op mutexes,
  `udelay`/`mdelay`/`msleep`/`jiffies` (src/radeon/radeon_time.c),
  `str_yes_no`, `EINVAL`/`ENOMEM` and `__counted_by`.
* `shim/` holds empty stand-ins for the Linux headers atom.c includes
  (`linux/*.h`, `drm/*.h`) and a minimal `radeon.h` with
  `struct radeon_device { family; rs; }` -- atom.c only reads `family`
  (RV515 IIO quirk, fan table before R600).
* `src/radeon/radeon_atom_glue.c` installs the register callbacks the
  way Linux `radeon_atombios_init()` does.

Build: `make -f Makefile.radeon all ATOM=1`
Check on the host: `make -f Makefile.radeon hostcheck hostcheck-test ATOM=1`

## Byte order

* atom.c reads the ROM byte by byte (`CU8`/`CU16`/`CU32`), stores the
  parameter space with `cpu_to_le32()` and reads it back with
  `get_unaligned_le32()`.  radeon_kpi.h makes both real swaps on
  big-endian targets.
* `atom-types.h` picks the big-endian bitfield layouts of `atombios.h`
  from the kernel macro `__BIG_ENDIAN`.  glibc defines that macro on
  every target, so radeon_kpi.h sets `ATOM_BIG_ENDIAN` itself from the
  compiler's `__BYTE_ORDER__`; atom-types.h keeps a value that is already
  set.
* Linux ran this interpreter on big-endian PowerMacs.  The callers that
  fill table parameter structs for modesetting must convert every field
  with `cpu_to_le*()` -- that matters from stage 1 on.

The host test (`tools/hostcheck/test_probe_logic.c`) runs atom.c on a
synthetic ROM, both on x86 and on 32-bit big-endian PowerPC under
qemu-user (see Makefile.radeon).
