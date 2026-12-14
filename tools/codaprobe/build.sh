#!/bin/bash
# tools/codaprobe/build.sh [VERSION] - builds CODAProbe-VERSION.zip in dist/:
# codaprobe for RISC OS, its Obey files and the ReadMe, and (0.02) three
# H.264 clips made here with the host's ffmpeg and x264 (as VCDecTest's:
# 640x360 Main with B frames, 426x240 Baseline, 1920x1080 High) as Annex B
# streams, with FFmpeg's checksums of each picture (-f framecrc). No
# firmware: NXP's file is the user's to fetch (see the ReadMe).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
. "$TOP/common/toolchain.sh"
V=${1:-0.02}
FFMPEG=${FFMPEG:-ffmpeg}
TMP=$(mktemp -d)
mkdir -p "$TMP/CODAProbe"
${CROSS}gcc -O2 -march=armv7-a -mfpu=vfpv3 -mfloat-abi=hard -fstack-clash-protection -Wall -Wextra -static \
  -o "$TMP/codaprobe.elf" "$HERE/codaprobe.c" "$HERE/coda_svc.S"
"$ELF2AIF" -e "$TMP/codaprobe.elf" "$TMP/CODAProbe/codaprobe,ff8" >/dev/null
[ -z "${KEEP_ELF:-}" ] || { mkdir -p "$KEEP_ELF"; cp "$TMP/codaprobe.elf" "$KEEP_ELF/"; }   # for ci/checks.sh
cp "$HERE"/app/* "$TMP/CODAProbe/"
C="$TMP/CODAProbe/clips"
mkdir -p "$C/small" "$C/odd" "$C/hd"       # (clips.NAME.h264: no dots in RISC OS names)
$FFMPEG -v error -y -f lavfi -i testsrc2=size=640x360:rate=25 -frames:v 60 -c:v libx264 -profile:v main -bf 2 -g 20 \
  -pix_fmt yuv420p -f h264 "$C/small/h264"
$FFMPEG -v error -y -f lavfi -i testsrc2=size=426x240:rate=25 -frames:v 30 -c:v libx264 -profile:v baseline -g 15 \
  -pix_fmt yuv420p -f h264 "$C/odd/h264"
$FFMPEG -v error -y -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 150 -c:v libx264 -profile:v high \
  -level 4.1 -crf 26 -bf 3 -g 50 -pix_fmt yuv420p -f h264 "$C/hd/h264"
for c in small odd hd; do
  $FFMPEG -v error -y -f h264 -i "$C/$c/h264" -f framecrc -pix_fmt yuv420p "$C/$c/crc"
done
mkdir -p "$TOP/dist"
rm -f "$TOP/dist/CODAProbe-$V.zip"
( cd "$TMP" && python3 "$TOP/tools/mkrozip.py" "$TOP/dist/CODAProbe-$V.zip" CODAProbe )
rm -rf "$TMP"
echo "dist/CODAProbe-$V.zip"
