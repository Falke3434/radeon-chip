#!/bin/sh
# Host-only: verify actual selected DPM object sets, exported graphics API,
# byte-for-byte firmware and absence of other families' native graphics/DPM.
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
cc=${HOSTCC:-gcc}
base='-O2 -std=gnu99 -Wall -Werror -DRADEON_HOSTCHECK -Itools/hostcheck/shim -Iinclude -Ithird_party/atom -Ithird_party/radeon'
dpm='-DRADEON_HAVE_ATOM -Ithird_party/radeon/dpm/shim -Ithird_party/radeon/dpm -Ithird_party/atom/shim -include radeon/radeon_kpi.h'
for gpu in ALL NI SI CIK; do
    mkdir "$out/$gpu"
    def=""; [ "$gpu" = ALL ] || def="-DRADEON_BUILD_$gpu"
    $cc $base $def -c src/radeon/radeon_si_gfx.c -o "$out/$gpu/gfx.o"
    $cc $base $def -c src/radeon/radeon_cayman.c -o "$out/$gpu/cayman.o"
    nm -a "$out/$gpu/gfx.o" > "$out/$gpu/gfx.nm"
    objcopy --dump-section .rodata="$out/$gpu/firmware.bin" "$out/$gpu/gfx.o" 2>/dev/null || [ "$gpu" = CIK ]
    if [ "$gpu" = CIK ]; then
        $cc $base $def -c src/radeon/radeon_dpm_disabled.c -o "$out/$gpu/dpm.o"
    else
        for f in $(make -s -f Makefile.radeon chip-dpm-sources GPU="$gpu"); do
            $cc $base $def $dpm -c "$f" -o "$out/$gpu/$(basename "$f" .c).o"
        done
        # All DPM dependencies must resolve against the selected object set
        # or the same external driver services as the universal build.
        ld -r "$out/$gpu"/lx_*.o "$out/$gpu"/*dpm_glue.o $(find "$out/$gpu" -name 'si_*.o') -o "$out/$gpu/dpm.o"
    fi
    nm -u "$out/$gpu/dpm.o" | awk '{print $NF}' | sort -u > "$out/$gpu/dpm.und"
    nm -g --defined-only "$out/$gpu/dpm.o" > "$out/$gpu/dpm.nm"
done
python3 - "$out" <<'PY'
from pathlib import Path
import sys, zlib
root=Path(sys.argv[1]); fw=Path('firmware/radeon')
def symbols(p):
    return {a[-1]: int(a[0],16) for line in p.read_text().splitlines() if len(a:=line.split())==3 and a[1] not in ('U','u')}
all_syms=symbols(root/'ALL/gfx.nm')
all_fw={s for s in all_syms if s.startswith('radeon_fw_') and not s.endswith('_end')}
assert len(all_fw)==41, len(all_fw)
for gpu in ('ALL','NI','SI','CIK'):
    path=root/gpu; sym=symbols(path/'gfx.nm')
    actual={s for s in sym if s.startswith('radeon_fw_') and not s.endswith('_end')}
    expected={s for s in all_fw if gpu=='ALL' or (gpu=='NI' and 'CAYMAN_' in s) or (gpu=='SI' and 'CAYMAN_' not in s)}
    assert actual==expected, (gpu,actual^expected)
    if actual:
        data=(path/'firmware.bin').read_bytes()
        for name in actual:
            assert zlib.decompress(data[sym[name]:sym[name+'_end']],-15)==(fw/(name.removeprefix('radeon_fw_')+'.bin')).read_bytes(), name
    assert ('ni_vs' in sym)==(gpu in ('ALL','NI'))
    assert ('sh_vs' in sym)==(gpu in ('ALL','SI'))
    dpm=symbols(path/'dpm.nm')
    assert ('ni_dpm_enable' in dpm)==(gpu in ('ALL','NI'))
    assert ('si_dpm_enable' in dpm)==(gpu in ('ALL','SI'))
    ext=set((path/'dpm.und').read_text().splitlines())
    baseline=set((root/'ALL/dpm.und').read_text().splitlines())
    assert ext<=baseline, (gpu,ext-baseline)
    print(f'{gpu}: {len(actual)} firmware labels, shader/DPM separation and relocatable DPM link PASS')
PY
