#!/bin/bash
# tools/hwvtest/build.sh [VERSION] - builds HWVTest-VERSION.zip in dist/:
# hwvtest for RISC OS (hwvideo with the coda backend, and vcdec; H.264
# only), three H.264 clips made here with the host's ffmpeg and x264 (as
# CODAProbe's: 640x360 Main with B frames, 426x240 Baseline, 1920x1080
# High) with FFmpeg's checksums, the Obey file and the ReadMe. No
# firmware: NXP's file is the user's to fetch.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
. "$TOP/common/toolchain.sh"
V=${1:-0.1.2}
FFMPEG=${FFMPEG:-ffmpeg}
TMP=$(mktemp -d)
mkdir -p "$TMP/HWVTest"
CROSS=$CROSS "$TOP/vcdec/build.sh" "$TMP/lib" >/dev/null
F="-O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra"
${CROSS}gcc $F -DHWVIDEO_NO_HEVC -c -o "$TMP/hwvideo.o" "$TOP/hwvideo/hwvideo.c"
${CROSS}gcc $F -c -o "$TMP/coda.o" "$TOP/hwvideo/coda.c"
${CROSS}gcc $F -c -o "$TMP/v4l2dec.o" "$TOP/hwvideo/v4l2dec.c"
${CROSS}gcc $F -c -o "$TMP/ipu.o" "$TOP/hwvideo/ipu.c"
${CROSS}gcc $F -c -o "$TMP/show.o" "$TOP/hwvideo/show.c"
${CROSS}gcc -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -c -o "$TMP/coda_svc.o" "$TOP/hwvideo/coda_svc.S"
${CROSS}gcc $F -static -o "$TMP/hwvtest.elf" "$HERE/hwvtest.c" "$TMP/hwvideo.o" "$TMP/coda.o" "$TMP/v4l2dec.o" "$TMP/ipu.o" "$TMP/show.o" "$TMP/coda_svc.o" -L"$TMP/lib" -lvcdec
"$ELF2AIF" -e "$TMP/hwvtest.elf" "$TMP/HWVTest/hwvtest,ff8" >/dev/null
[ -z "${KEEP_ELF:-}" ] || { mkdir -p "$KEEP_ELF"; cp "$TMP/hwvtest.elf" "$KEEP_ELF/"; }   # for ci/checks.sh
cp "$HERE"/app/* "$TMP/HWVTest/"
"$TOP/hwvideo/ipum/build.sh" "$TMP/ipum" >/dev/null   # (0.1.18) the HWVideoIPU module: IPU2's interrupt for -g
cp "$TMP/ipum/HWVideoIPU,ffa" "$TMP/HWVTest/"
C="$TMP/HWVTest/clips"
mkdir -p "$C/small" "$C/odd" "$C/hd"
$FFMPEG -v error -y -f lavfi -i testsrc2=size=640x360:rate=25 -frames:v 60 -c:v libx264 -profile:v main -bf 2 -g 20 \
  -pix_fmt yuv420p -f h264 "$C/small/h264"
$FFMPEG -v error -y -f lavfi -i testsrc2=size=426x240:rate=25 -frames:v 30 -c:v libx264 -profile:v baseline -g 15 \
  -pix_fmt yuv420p -f h264 "$C/odd/h264"
$FFMPEG -v error -y -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 150 -c:v libx264 -profile:v high \
  -level 4.1 -crf 26 -bf 3 -g 50 -pix_fmt yuv420p -f h264 "$C/hd/h264"
# (0.1.26) one stream whose size changes part way, as a site's does when it changes quality: each part checked against
# FFmpeg's decode of it alone
mkdir -p "$C/sizes"
: > "$C/sizes/h264"; : > "$C/sizes/crc"
for z in 384x216 960x540 704x396 384x216 1280x720; do
  $FFMPEG -v error -y -f lavfi -i testsrc2=size=$z:rate=25 -frames:v 30 -c:v libx264 -profile:v high -bf 2 -g 24 \
    -pix_fmt yuv420p -f h264 "$TMP/part"
  cat "$TMP/part" >> "$C/sizes/h264"
  $FFMPEG -v error -y -f h264 -i "$TMP/part" -f framecrc -pix_fmt yuv420p "$TMP/part.crc"
  if [ -s "$C/sizes/crc" ]; then grep -v '^#' "$TMP/part.crc" >> "$C/sizes/crc"; else cp "$TMP/part.crc" "$C/sizes/crc"; fi
done
for c in small odd hd; do
  $FFMPEG -v error -y -f h264 -i "$C/$c/h264" -f framecrc -pix_fmt yuv420p "$C/$c/crc"
  # (0.1.8) block-mean signatures: "within rounding" (the Pi's VideoCore isn't always bit-exact)
  dims=$(grep '^#dimensions 0:' "$C/$c/crc" | sed 's/.*: *//')
  $FFMPEG -v error -f h264 -i "$C/$c/h264" -f rawvideo -pix_fmt yuv420p - | python3 "$TOP/tools/mmaldecode/mksig.py" ${dims%x*} ${dims#*x} > "$C/$c/sig"
done
mkdir -p "$TOP/dist"
rm -f "$TOP/dist/HWVTest-$V.zip"
( cd "$TMP" && python3 "$TOP/tools/mkrozip.py" "$TOP/dist/HWVTest-$V.zip" HWVTest )
rm -rf "$TMP"
echo "dist/HWVTest-$V.zip"
