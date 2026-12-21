#!/bin/bash
# tests/host/ffmpeg/run.sh OUTDIR - FFmpeg 5.1.10 with ffmpeg/0001-avcodec-h264_vchiq.patch,
# built for arm-linux (only what the tests need, no asm) and linked with vcdec (VCDEC_HOST) and
# the fake VCHIQ module and MMAL decoder (fake_vc.c); then under qemu:
#   vchiq_test     h264_vchiq through libavformat/libavcodec (see vchiq_test.c)
#   ffmpeg itself  -c:v h264_vchiq on the fake MP4 to framecrc: every checksum as expected,
#                  whole and with -ss (a seek before any picture), the fake left clean.
# Needs FFmpeg's tarball: FFMPEG_TARBALL=.../ffmpeg-5.1.10.tar.xz (sha256 208592f1...);
# skipped (and said so) without it. FFmpeg is rebuilt only when the patch changes.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
mkdir -p "${1:?usage: tests/host/ffmpeg/run.sh OUTDIR}"
O=$(cd "$1" && pwd)/ffmpeg
TAR=${FFMPEG_TARBALL:-}
PATCH=$TOP/ffmpeg/0001-avcodec-h264_vchiq.patch
PATCH4=$TOP/ffmpeg/0004-avcodec-h264_reelhw.patch      # (hwvideo 0.1: h264_reelhw, on top of 0001)
if [ -z "$TAR" ] || [ ! -f "$TAR" ]; then
  echo "ffmpeg tests: skipped (set FFMPEG_TARBALL to ffmpeg-5.1.10.tar.xz)"
  exit 0
fi
[ "$(sha256sum < "$TAR" | cut -c1-16)" = 208592f16306932f ] || { echo "FAIL: $TAR isn't FFmpeg 5.1.10's tarball"; exit 1; }
mkdir -p "$O/lib"
bad=0
# the host libvcdec: vcdec, its copy routines and the fake, all in one
CC="arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DVCDEC_HOST -I$TOP/tests/host/fake -I$TOP/vcdec -Wall -Wno-unused-function"
$CC -c "$TOP/vcdec/vcdec.c" -o "$O/lib/vcdec.o" && $CC -c "$TOP/vcdec/vcmmal.c" -o "$O/lib/vcmmal.o" &&
  $CC -c "$TOP/vcdec/vcdec_copy.S" -o "$O/lib/vcdec_copy.o" &&
  $CC -c "$TOP/tests/host/fake_vc.c" -o "$O/lib/fake_vc.o" || exit 1
rm -f "$O/lib/libvcdec.a"
arm-linux-gnueabihf-ar rcs "$O/lib/libvcdec.a" "$O/lib/"*.o
cp "$TOP/vcdec/vcdec.h" "$TOP/tests/host/fake_vc.h" "$O/lib/"
# the host libhwvideo, H.264 only (HWVIDEO_NO_HEVC: an empty libhevcdec is enough to link)
$CC -DHWVIDEO_HOST -DHWVIDEO_NO_HEVC -c "$TOP/hwvideo/hwvideo.c" -o "$O/hwvideo.o" && $CC -DHWVIDEO_HOST -c "$TOP/hwvideo/coda.c" -o "$O/coda.o" && $CC -DHWVIDEO_HOST -c "$TOP/hwvideo/v4l2dec.c" -o "$O/v4l2dec.o" && $CC -DHWVIDEO_HOST -c "$TOP/hwvideo/ipu.c" -o "$O/ipu.o" && $CC -DHWVIDEO_HOST -c "$TOP/hwvideo/show.c" -o "$O/show.o" &&
  $CC -c "$TOP/tests/host/coda_none.c" -o "$O/coda_none.o" || exit 1
rm -f "$O/lib/libhwvideo.a" "$O/lib/libhevcdec.a"
arm-linux-gnueabihf-ar rcs "$O/lib/libhwvideo.a" "$O/hwvideo.o" "$O/coda.o" "$O/v4l2dec.o" "$O/ipu.o" "$O/show.o" "$O/coda_none.o"
arm-linux-gnueabihf-ar rcs "$O/lib/libhevcdec.a"
cp "$TOP/hwvideo/hwvideo.h" "$O/lib/"
# FFmpeg, patched (again only if the patch has changed)
stamp=$(cat "$PATCH" "$PATCH4" | sha256sum | cut -c1-16)
if [ "$(cat "$O/stamp" 2>/dev/null)" != "$stamp" ]; then
  rm -rf "$O/src" "$O/build"
  mkdir -p "$O/src" "$O/build"
  tar xf "$TAR" -C "$O/src"
  ( cd "$O/src/ffmpeg-5.1.10" && patch -s -p1 < "$PATCH" && patch -s -p1 < "$PATCH4" ) ||
    { echo "FAIL: the patches don't apply"; exit 1; }
  ( cd "$O/build" && "$O/src/ffmpeg-5.1.10/configure" --enable-cross-compile --arch=arm --target-os=linux \
      --cross-prefix=arm-linux-gnueabihf- --disable-asm --disable-doc --disable-everything --enable-gpl --enable-vchiq --enable-reelhw \
      --enable-decoder=h264,h264_vchiq,h264_reelhw --enable-demuxer=mov,h264 --enable-parser=h264 --enable-bsf=h264_mp4toannexb \
      --enable-protocol=file,pipe --enable-muxer=framecrc --enable-encoder=rawvideo,wrapped_avframe \
      --enable-filter=null,format,scale,buffer,buffersink --disable-ffplay --disable-ffprobe \
      --extra-cflags="-mno-unaligned-access -I$O/lib" --extra-ldflags="-L$O/lib -no-pie" > configure.log 2>&1 ) ||
    { echo "FAIL: FFmpeg's configure (see $O/build/configure.log)"; exit 1; }
  grep -q "CONFIG_H264_VCHIQ_DECODER 1" "$O/build/config_components.h" || { echo "FAIL: h264_vchiq not enabled by configure"; exit 1; }
  grep -q "CONFIG_H264_REELHW_DECODER 1" "$O/build/config_components.h" || { echo "FAIL: h264_reelhw not enabled by configure"; exit 1; }
  echo "$stamp" > "$O/stamp"
fi
# the patch's vchiqdec.c must be ffmpeg/vchiqdec.c (else: ffmpeg/mkpatch.sh)
cmp -s "$O/src/ffmpeg-5.1.10/libavcodec/vchiqdec.c" "$TOP/ffmpeg/vchiqdec.c" ||
  { echo "FAIL: ffmpeg/vchiqdec.c differs from the patch's (run ffmpeg/mkpatch.sh)"; bad=1; }
cmp -s "$O/src/ffmpeg-5.1.10/libavcodec/reelhwdec.c" "$TOP/ffmpeg/reelhwdec.c" ||
  { echo "FAIL: ffmpeg/reelhwdec.c differs from the patch's (run ffmpeg/mkpatch-reelhw.sh)"; bad=1; }
( cd "$O/build" && rm -f ffmpeg ffmpeg_g && make -j"$(nproc)" ffmpeg > make.log 2>&1 ) ||
  { echo "FAIL: building FFmpeg (see $O/build/make.log)"; exit 1; }
B=$O/build
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -Wall -I"$B" -I"$O/src/ffmpeg-5.1.10" -I"$O/lib" \
  -o "$O/vchiq_test" "$HERE/vchiq_test.c" "$B/libavformat/libavformat.a" "$B/libavcodec/libavcodec.a" \
  "$B/libswresample/libswresample.a" "$B/libavutil/libavutil.a" -L"$O/lib" -lhwvideo -lhevcdec -lvcdec -lm -lpthread -no-pie || exit 1
echo "== h264_vchiq in FFmpeg 5.1.10 (libavcodec's API; the ffmpeg command, whole and with -ss)"
"$TOP/tests/qemu/aligntrap.sh" "$O/vchiq_test" > "$O/vchiq_test.out" 2>&1 || bad=1
grep "FAIL\|vchiq_test:" "$O/vchiq_test.out"
"$TOP/tests/qemu/aligntrap.sh" "$O/vchiq_test" h264_reelhw > "$O/vchiq_test_reelhw.out" 2>&1 || bad=1   # (the same through hwvideo)
grep "FAIL\|vchiq_test" "$O/vchiq_test_reelhw.out"
# ffmpeg itself (the fake MP4 was written by vchiq_test)
want=$(awk -F', ' '!/^#/{print $6}' /tmp/mmaldecode_test4.crc | tr '\n' ' ')
for ss in "" 0.24; do
  FAKE_VC_REPORT=1 "$TOP/tests/qemu/aligntrap.sh" "$B/ffmpeg" -nostdin -loglevel quiet ${ss:+-ss $ss} -c:v h264_vchiq \
    -i /tmp/mmaldecode_test.mp4 -f framecrc - > "$O/ffmpeg$ss.crc" 2> "$O/ffmpeg$ss.err" || { echo "FAIL: ffmpeg $ss"; bad=1; }
  got=$(awk -F', ' '!/^#/{print $6}' "$O/ffmpeg$ss.crc" | tr '\n' ' ')
  exp=$want
  [ -n "$ss" ] && exp=$(echo "$want" | cut -d' ' -f7-)
  [ "$got" = "$exp" ] || { echo "FAIL: ffmpeg ${ss:+-ss $ss }-c:v h264_vchiq: $got"; bad=1; }
  grep -q "fake_vc: 0 failures" "$O/ffmpeg$ss.err" && ! grep -q FAIL "$O/ffmpeg$ss.err" ||
    { echo "FAIL: the fake after ffmpeg $ss:"; cat "$O/ffmpeg$ss.err"; bad=1; }
done
# (hwvideo 0.1) h264_reelhw: the same pictures through hwvideo (vcdec chosen here), whole, with -ss,
# and copied rather than held; and refused when ReelHWAccel$Backend names a decoder that isn't here
echo "== h264_reelhw in FFmpeg 5.1.10 (whole, -ss, -zero_copy 0; refused when the backend named isn't here)"
for way in "" "-ss 0.24" "-zero_copy 0"; do
  FAKE_VC_REPORT=1 "$TOP/tests/qemu/aligntrap.sh" "$B/ffmpeg" -nostdin -loglevel verbose ${way%%-zero*} \
    ${way##*-ss 0.24} -c:v h264_reelhw -i /tmp/mmaldecode_test.mp4 -f framecrc - > "$O/reelhw.crc" 2> "$O/reelhw.err" ||
    { echo "FAIL: ffmpeg -c:v h264_reelhw $way"; bad=1; }
  got=$(awk -F', ' '!/^#/{print $6}' "$O/reelhw.crc" | tr '\n' ' ')
  exp=$want
  [ "$way" = "-ss 0.24" ] && exp=$(echo "$want" | cut -d' ' -f7-)
  [ "$got" = "$exp" ] || { echo "FAIL: ffmpeg -c:v h264_reelhw $way: $got"; bad=1; }
  grep -q "H.264 on vcdec (hwvideo 0.14)" "$O/reelhw.err" || { echo "FAIL: h264_reelhw $way didn't say vcdec"; bad=1; }
  grep -q "fake_vc: 0 failures" "$O/reelhw.err" && ! grep -q FAIL "$O/reelhw.err" ||
    { echo "FAIL: the fake after h264_reelhw $way:"; cat "$O/reelhw.err"; bad=1; }
done
# (hwvideo 0.5) skip_frame: vcdec can't skip, so every picture still comes, and the log says so
FAKE_VC_REPORT=1 "$TOP/tests/qemu/aligntrap.sh" "$B/ffmpeg" -nostdin -loglevel verbose -skip_frame noref -c:v h264_reelhw \
  -i /tmp/mmaldecode_test.mp4 -f framecrc - > "$O/reelhw_skip.crc" 2> "$O/reelhw_skip.err" || { echo "FAIL: h264_reelhw -skip_frame nonref"; bad=1; }
got=$(awk -F', ' '!/^#/{print $6}' "$O/reelhw_skip.crc" | tr '\n' ' ')
[ "$got" = "$want" ] || { echo "FAIL: h264_reelhw -skip_frame nonref on vcdec: $got"; bad=1; }
grep -q "skip_frame: vcdec decodes every picture" "$O/reelhw_skip.err" || { echo "FAIL: h264_reelhw -skip_frame didn't say vcdec decodes every picture"; bad=1; }
if env 'ReelHWAccel$Backend=coda' "$TOP/tests/qemu/aligntrap.sh" "$B/ffmpeg" -nostdin -loglevel verbose -c:v h264_reelhw \
     -i /tmp/mmaldecode_test.mp4 -f framecrc - > /dev/null 2> "$O/reelhw_coda.err"; then
  echo "FAIL: h264_reelhw decoded with ReelHWAccel\$Backend=coda"; bad=1
fi
grep -q "No hardware H.264 decoder: coda: ReelHWAccel\$CODAFirmware isn't set" "$O/reelhw_coda.err" ||
  { echo "FAIL: h264_reelhw with coda named didn't say why:"; tail -5 "$O/reelhw_coda.err"; bad=1; }
[ $bad = 0 ] && echo "ffmpeg tests: all passed" || echo "ffmpeg tests: FAILED"
exit $bad
