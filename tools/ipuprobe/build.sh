#!/bin/bash
# tools/ipuprobe/build.sh - builds ipuprobe,ff8 (a look at the i.MX6's IPUs and VideoOverlay; -c IPU2 converting) into out/ipuprobe
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
. "$TOP/common/toolchain.sh"
O="$TOP/out/ipuprobe"; mkdir -p "$O"
F="-O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -Wall -Wextra"
${CROSS}gcc $F -c -o "$O/svc.o" "$TOP/tools/codaprobe/coda_svc.S"
${CROSS}gcc $F -static -o "$O/ipuprobe.elf" "$HERE/ipuprobe.c" "$O/svc.o" -lm
"$ELF2AIF" -e "$O/ipuprobe.elf" "$O/ipuprobe,ff8" >/dev/null
echo "$O/ipuprobe,ff8"
