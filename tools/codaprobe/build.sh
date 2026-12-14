#!/bin/bash
# tools/codaprobe/build.sh [VERSION] - builds CODAProbe-VERSION.zip in dist/:
# codaprobe for RISC OS, its Obey files and the ReadMe. No firmware: NXP's
# file is the user's to fetch (see the ReadMe).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
. "$TOP/common/toolchain.sh"
V=${1:-0.01}
TMP=$(mktemp -d)
mkdir -p "$TMP/CODAProbe"
${CROSS}gcc -O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra -static \
  -o "$TMP/codaprobe.elf" "$HERE/codaprobe.c" "$HERE/coda_svc.S"
"$ELF2AIF" -e "$TMP/codaprobe.elf" "$TMP/CODAProbe/codaprobe,ff8" >/dev/null
[ -z "${KEEP_ELF:-}" ] || { mkdir -p "$KEEP_ELF"; cp "$TMP/codaprobe.elf" "$KEEP_ELF/"; }   # for ci/checks.sh
cp "$HERE"/app/* "$TMP/CODAProbe/"
mkdir -p "$TOP/dist"
rm -f "$TOP/dist/CODAProbe-$V.zip"
( cd "$TMP" && python3 "$TOP/tools/mkrozip.py" "$TOP/dist/CODAProbe-$V.zip" CODAProbe )
rm -rf "$TMP"
echo "dist/CODAProbe-$V.zip"
