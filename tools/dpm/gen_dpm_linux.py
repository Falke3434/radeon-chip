#!/usr/bin/env python3
"""Builds src/radeon/dpm/lx_*.c: the functions the SI DPM code
(third_party/radeon/dpm/si_dpm.c, si_smc.c) calls from other files of the
Linux radeon driver, copied unchanged with file and line, one C file per
Linux source file (each with that file's register header, as in Linux).
Per file, tools/dpm/extra_<stem>.inc (file-scope types and tables, copied
unchanged) goes in front of the functions and adapted_<stem>.inc (code that
differs from Linux, each piece marked) behind them.  Usage:
  LINUX_RADEON=<linux drivers/gpu/drm/radeon> gen_dpm_linux.py <outdir>"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import linux_funcs as fx

import re
def toplevel_items(src):
    """file-scope #defines and struct/union/enum/table definitions:
    [(start, kind, name, text)]"""
    items = []
    lines = src.split('\n')
    pos = 0
    i = 0
    offs = []
    o = 0
    for l in lines:
        offs.append(o); o += len(l) + 1
    while i < len(lines):
        l = lines[i]
        m = re.match(r'#define\s+(\w+)', l)
        if m:
            j = i
            while lines[j].endswith('\\'):
                j += 1
            items.append((offs[i], 'define', m.group(1), '\n'.join(lines[i:j + 1])))
            i = j + 1
            continue
        m = re.match(r'(?:static\s+)?(?:const\s+)?(struct|union|enum)\s+(\w+)\s*\{\s*$', l) or \
            re.match(r'(?:static\s+)?(?:const\s+)?(?:struct\s+\w+|union\s+\w+|enum\s+\w+|\w+)\s*\*?\s*(\w+)\s*(?:\[[^\]]*\])+\s*=\s*\{?\s*$', l)
        if m:
            name = m.group(m.lastindex)
            kind = 'tag' if m.lastindex == 2 else 'var'
            j = i
            while not lines[j].startswith('};'):
                j += 1
            items.append((offs[i], kind, name, '\n'.join(lines[i:j + 1])))
            i = j + 1
            continue
        i += 1
    return items

def needed_items(src, texts):
    items = toplevel_items(src)
    body = '\n'.join(texts)
    take = set()
    changed = True
    while changed:
        changed = False
        for k, it in enumerate(items):
            if k in take:
                continue
            if re.search(r'\b' + re.escape(it[2]) + r'\b', body):
                take.add(k); body += '\n' + it[3]; changed = True
    return [items[k] for k in sorted(take)]

HERE = os.path.dirname(os.path.abspath(__file__))
L = fx.SRC
OUT = sys.argv[1]
names = [n.strip() for n in open(os.path.join(HERE, 'dpm_functions.txt')) if n.strip() and not n.startswith('#')]
# 'file.c:name': a file-scope table (not a function) the DPM code uses
forced = {}
for n in [n for n in names if ':' in n]:
    f, v = n.split(':')
    forced.setdefault(f, []).append(v)
names = [n for n in names if ':' not in n]
INCLUDES = {
    'rv770_smc.c': ['radeon.h','rv770d.h','rv770_dpm.h','rv770_smc.h','atom.h','radeon_ucode.h'],
    'cypress_dpm.c': ['atom.h','cypress_dpm.h','evergreen.h','evergreend.h','r600_dpm.h','rv770.h','radeon.h','radeon_asic.h'],
    'rv740_dpm.c': ['radeon.h','rv740d.h','r600_dpm.h','rv770.h','rv770_dpm.h','atom.h'],
    'radeon_atombios.c': ['radeon.h', 'atom.h', 'atom-bits.h', 'radeon_asic.h'],
    'r600.c':            ['radeon.h', 'radeon_asic.h', 'r600d.h'],
    'ni.c':              ['radeon.h', 'nid.h'],
    'r600_dpm.c':        ['radeon.h', 'radeon_asic.h', 'r600d.h', 'r600_dpm.h', 'atom.h'],
    'rv770_dpm.c':       ['radeon.h', 'radeon_asic.h', 'rv770.h', 'rv770d.h', 'r600_dpm.h', 'rv770_dpm.h',
                          'cypress_dpm.h', 'atom.h', 'evergreen.h'],
    'btc_dpm.c':         ['atom.h', 'btc_dpm.h', 'btcd.h', 'cypress_dpm.h', 'evergreen.h', 'r600_dpm.h', 'rv770.h',
                          'radeon.h', 'radeon_asic.h'],
    'ni_dpm.c':          ['atom.h', 'evergreen.h', 'ni_dpm.h', 'nid.h', 'r600_dpm.h', 'rv770.h', 'radeon.h',
                          'radeon_asic.h'],
    'evergreen.c':       ['radeon.h', 'evergreen.h', 'evergreend.h'],
    'radeon_uvd.c':      ['radeon.h', 'r600d.h'],
    'si.c':              ['atom.h', 'clearstate_si.h', 'evergreen.h', 'radeon.h', 'radeon_asic.h', 'radeon_ucode.h',
                          'si.h', 'sid.h'],
    'radeon_display.c':  ['radeon.h'],
    'radeon_pm.c':       ['atom.h', 'r600_dpm.h', 'radeon.h', 'radeon_asic.h'],
    'radeon_ucode.c':    ['radeon.h', 'radeon_ucode.h'],
    'vce_v1_0.c':        ['radeon.h', 'radeon_asic.h', 'sid.h', 'vce.h'],
    'r300.c':            ['radeon.h', 'radeon_asic.h', 'radeon_reg.h'],
}
byfile = {}
for n in names:
    f, start, end, text = fx.DB[n]
    byfile.setdefault(f, []).append((start, n, text))
for f in byfile:
    if f not in INCLUDES:
        raise SystemExit('no include list for ' + f)
for f in INCLUDES:
    if f == 'ni_dpm.c':
        # The complete native source, not a selected SI dependency subset.
        open(os.path.join(OUT, 'lx_ni_dpm.c'), 'w').write(open(os.path.join(L, f)).read())
        continue
    stem = f[:-2]
    src = open(os.path.join(L, f)).read()
    o = ['/* SPDX-License-Identifier: MIT */',
         '/*',
         ' * lx_%s.c -- functions from Linux drivers/gpu/drm/radeon/%s' % (stem, f),
         ' * (tree 4dce97c6c265, MIT licence of that file) that the SI DPM code uses.',
         ' *',
         ' * GENERATED by tools/dpm/gen_dpm_linux.py.  Every function between the',
         ' * "Linux %s, line N" markers is copied unchanged.  Code that differs' % f,
         ' * from Linux is only in the part taken from adapted_%s.inc (at the end,' % stem,
         ' * marked).  Do not edit: change the generator inputs and run it again.',
         ' */']
    o += ['#include "%s"' % h for h in INCLUDES[f]]
    o.append('')
    ex = os.path.join(HERE, 'extra_%s.inc' % stem)
    if os.path.exists(ex):
        o.append(open(ex).read())
    texts = [t for _, _, t in byfile.get(f, [])]
    ad = os.path.join(HERE, 'adapted_%s.inc' % stem)
    if os.path.exists(ad):
        texts.append(open(ad).read())
    texts += ['%s' % v for v in forced.get(f, [])]
    for start, kind, name, text in needed_items(src, texts):
        line = src.count('\n', 0, start) + 1
        o.append('/* Linux %s, line %d */\n%s\n' % (f, line, text))
    for start, n, text in sorted(byfile.get(f, [])):
        line = src.count('\n', 0, start) + 1
        o.append('/* Linux %s, line %d */\n%s' % (f, line, text))
    ad = os.path.join(HERE, 'adapted_%s.inc' % stem)
    if os.path.exists(ad):
        o.append(open(ad).read())
    open(os.path.join(OUT, 'lx_%s.c' % stem), 'w').write('\n'.join(o))

# AmigaOS NI error propagation and recovery. Fail on mismatched Linux input.
import subprocess
subprocess.run(['patch', '--batch', '--forward', '-p1', '-i',
                os.path.join(HERE, 'ni_port_fixes.patch')], cwd=OUT, check=True)

# Keep the common NI helpers in the SI build but exclude native NI DPM.
subprocess.run(['patch', '--batch', '--forward', '-p1', '-i',
                os.path.join(HERE, 'ni_build_families.patch')], cwd=OUT, check=True)

# NI SPLL fixed-point correction and explicit DLL saturation.
subprocess.run(['patch', '--batch', '--forward', '-p1', '-i',
                os.path.join(HERE, 'ni_083_fixes.patch')], cwd=OUT, check=True)

# Retain uploaded NI PLL words for read-only diagnostics.
subprocess.run(['patch', '--batch', '--forward', '-p1', '-i',
                os.path.join(HERE, 'ni_084_mpll.patch')], cwd=OUT, check=True)
