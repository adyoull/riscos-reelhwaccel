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
${CROSS}gcc -O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra -c -o "$O/coda.o" "$HERE/coda.c"
${CROSS}gcc -O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra -c -o "$O/v4l2dec.o" "$HERE/v4l2dec.c"
${CROSS}gcc -O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra -c -o "$O/ipu.o" "$HERE/ipu.c"
${CROSS}gcc -O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra -c -o "$O/show.o" "$HERE/show.c"
${CROSS}gcc -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -c -o "$O/coda_svc.o" "$HERE/coda_svc.S"
rm -f "$O/libhwvideo.a"
${CROSS}ar rcs "$O/libhwvideo.a" "$O/hwvideo.o" "$O/coda.o" "$O/v4l2dec.o" "$O/ipu.o" "$O/show.o" "$O/coda_svc.o"
cp "$HERE/hwvideo.h" "$O/"
