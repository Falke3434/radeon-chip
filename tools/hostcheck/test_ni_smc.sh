#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
${HOSTCC:-gcc} -std=gnu99 -Wall -Werror -DRADEON_HOSTCHECK -DRADEON_HAVE_ATOM \
 -Itools/hostcheck/shim -Iinclude -Ithird_party/radeon/dpm/shim -Ithird_party/radeon/dpm \
 -Ithird_party/radeon -Ithird_party/atom -Ithird_party/atom/shim -include radeon/radeon_kpi.h \
 -ffunction-sections -fdata-sections -Wl,--gc-sections tools/hostcheck/test_ni_smc.c \
 src/radeon/dpm/lx_rv770_smc.c src/radeon/dpm/lx_rv770_dpm.c src/radeon/dpm/lx_ni_dpm.c -o "$out/test"
"$out/test"
