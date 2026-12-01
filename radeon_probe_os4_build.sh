#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# radeon_probe_os4_build.sh -- baut radeon_probe (Stufe 0 des Radeon-Chip-
# Treibers) fuer AmigaOS 4.1 PPC im Docker-Image
# walkero/amigagccondocker:os4-gcc11.
#
# Aufruf aus dem Wurzelverzeichnis des radeon-skeleton:
#   ./radeon_probe_os4_build.sh            mit Linux atom.c (ATOM=1)
#   ./radeon_probe_os4_build.sh noatom     ohne atom.c (nur lesen, kein --post)
#   ./radeon_probe_os4_build.sh clean      Build-Verzeichnisse loeschen
#
# Ergebnis: dist/radeon_probe (AmigaOS-4-Executable)
#
# Gelinkt wird nur gegen newlib und -lauto aus dem SDK (Startup/Interfaces);
# radeon_probe braucht keine weiteren Bibliotheken, also auch keine extlibs.
# ---------------------------------------------------------------------------
set -euo pipefail

IMAGE="walkero/amigagccondocker:os4-gcc11"
SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DIST_DIR="${SRC_DIR}/dist"
MODE="${1:-atom}"

case "${MODE}" in
    atom)   ATOM=1 ;;
    noatom) ATOM=0 ;;
    clean)
        rm -rf "${SRC_DIR}/build/radeon" "${DIST_DIR}"
        echo "Build-Verzeichnisse geloescht."
        exit 0 ;;
    *)
        echo "Aufruf: $0 [atom|noatom|clean]" >&2
        exit 10 ;;
esac

# --- Voraussetzungen --------------------------------------------------------
command -v docker >/dev/null 2>&1 || { echo "FEHLER: docker nicht gefunden." >&2; exit 1; }
for f in Makefile.radeon src/radeon/radeon_probe.c src/tools/radeon_probe_main.c src/tools/radeon_gfx.c \
         third_party/atom/radeon_family.h third_party/atom/atom.c src/rchip/rchip_lib.c; do
    [ -f "${SRC_DIR}/${f}" ] || { echo "FEHLER: ${f} fehlt -- Skript im radeon-skeleton-Verzeichnis starten." >&2; exit 1; }
done
if [ "${ATOM}" = "1" ] && [ ! -f "${SRC_DIR}/third_party/atom/atom.c" ]; then
    echo "FEHLER: third_party/atom/atom.c fehlt (siehe third_party/atom/README.md)." >&2
    exit 1
fi

if ! docker image inspect "${IMAGE}" >/dev/null 2>&1; then
    echo "==> Lade Docker-Image ${IMAGE}"
    docker pull "${IMAGE}"
fi

# --- Build im Container -----------------------------------------------------
# Quellbaum unter /work, Dateien mit der eigenen UID/GID anlegen.
echo "==> Baue radeon_probe (ATOM=${ATOM})"
docker run --rm \
    -u "$(id -u):$(id -g)" \
    -v "${SRC_DIR}:/work" \
    -w /work \
    "${IMAGE}" \
    bash -c "set -e
             export PATH=/opt/ppc-amigaos/bin:\$PATH
             command -v ppc-amigaos-gcc >/dev/null || { echo 'FEHLER: ppc-amigaos-gcc nicht im Image gefunden' >&2; exit 1; }
             ppc-amigaos-gcc --version | head -n 1
             make -f Makefile.radeon clean
             make -f Makefile.radeon all ATOM=${ATOM}
             make -f Makefile.radeon chip
             make -f Makefile.radeon info"

# --- Ergebnis ---------------------------------------------------------------
BIN="${SRC_DIR}/build/radeon/radeon_probe"
[ -f "${BIN}" ] || { echo "FEHLER: ${BIN} wurde nicht erzeugt." >&2; exit 1; }

CHIP="${SRC_DIR}/build/radeon/radeon.chip"
[ -f "${CHIP}" ] || { echo "FEHLER: ${CHIP} wurde nicht erzeugt." >&2; exit 1; }

INFO="${SRC_DIR}/build/radeon/RadeonInfo"
[ -f "${INFO}" ] || { echo "FEHLER: ${INFO} wurde nicht erzeugt." >&2; exit 1; }

mkdir -p "${DIST_DIR}"
cp "${BIN}" "${DIST_DIR}/radeon_probe"
cp "${CHIP}" "${DIST_DIR}/radeon.chip"
cp "${INFO}" "${DIST_DIR}/RadeonInfo"

if command -v file >/dev/null 2>&1; then
    file "${DIST_DIR}/radeon_probe"
    file "${DIST_DIR}/radeon.chip"
fi
echo "==> Fertig: ${DIST_DIR}/radeon_probe"
echo "==> Fertig: ${DIST_DIR}/radeon.chip"
echo "==> Fertig: ${DIST_DIR}/RadeonInfo"
