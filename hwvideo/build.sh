#!/bin/bash
# hwvideo/build.sh OUTDIR - libhwvideo.a for RISC OS (GCCSDK GCC 10 at CROSS,
# hard float as riscos-ffmpeg), with hwvideo.h beside it. A program links
# -lhwvideo -lhevcdec -lvcdec (hwvideo calls the backends' libraries).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
. "$TOP/common/toolchain.sh"
O=${1:?usage: hwvideo/build.sh OUTDIR}
mkdir -p "$O"
${CROSS}gcc -O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra -c -o "$O/hwvideo.o" "$HERE/hwvideo.c"
rm -f "$O/libhwvideo.a"
${CROSS}ar rcs "$O/libhwvideo.a" "$O/hwvideo.o"
cp "$HERE/hwvideo.h" "$O/"
