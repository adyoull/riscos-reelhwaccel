#!/bin/bash
# tests/host/run.sh - every host test: each test tool and the HEVCHW module
# run as arm-linux programs under qemu, with RISC OS's alignment rules
# (tests/qemu/aligntrap.sh), against fakes of the VCHIQ module, the MMAL
# firmware, the firmware mailbox and the HEVC block.
#
# Needs: arm-linux-gnueabihf-gcc and libc6-dev-armhf-cross, ffmpeg with libx264
# (for mp4_check.sh; skipped without), FFMPEG_TARBALL=.../ffmpeg-5.1.10.tar.xz for
# the h264_vchiq tests (tests/host/ffmpeg; skipped without), and qemu-arm
# with tests/qemu/qemu-8.2.2-align-trap.patch (tests/qemu/build-qemu.sh;
# QEMU=path if it isn't the qemu-arm on PATH). The HEVCHW module's build
# check uses arm-linux-gnueabihf-gcc too (MODULE_CROSS=... to change it).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
O=${OUT:-$TOP/out/host}
mkdir -p "$O"
bad=0

# tools/hevcprobe: the Pi 4 HEVC block probe, against a fake firmware and fake registers
arm-linux-gnueabihf-gcc -O1 -DPROBE_TEST -I$HERE/fake -Wall -no-pie -o "$O/hevcprobe_test" "$TOP/tools/hevcprobe/hevcprobe.c" "$HERE/hevcprobe_test.c" || bad=1
echo "== hevcprobe_test (the Pi 4 HEVC block probe: the clock on only around reads, put back)"
"$TOP/tests/qemu/aligntrap.sh" "$O/hevcprobe_test" | grep -v "^  &\|^hevcprobe:\|^$" || bad=1

# tools/vchiqprobe: the VCHIQ module's interface and clients, against fake modules
arm-linux-gnueabihf-gcc -O1 -DPROBE_TEST -I$HERE/fake -Wall -no-pie -o "$O/vchiqprobe_test" "$TOP/tools/vchiqprobe/vchiqprobe.c" "$HERE/vchiqprobe_test.c" || bad=1
echo "== vchiqprobe_test (VCHIQ's SWIs and commands, the modules calling it, copies saved)"
"$TOP/tests/qemu/aligntrap.sh" "$O/vchiqprobe_test" | grep "FAIL\|vchiqprobe_test:" || bad=1

# tools/mmalprobe: MMAL over VCHIQ to the video decoder, against a fake VCHIQ and firmware
arm-linux-gnueabihf-gcc -O1 -DPROBE_TEST -I$HERE/fake -Wall -no-pie -o "$O/mmalprobe_test" "$TOP/tools/mmalprobe/mmalprobe.c" "$HERE/mmalprobe_test.c" || bad=1
echo "== mmalprobe_test (VCHIQ service open, ril.video_decode created, ports, encodings, all closed)"
"$TOP/tests/qemu/aligntrap.sh" "$O/mmalprobe_test" | grep "FAIL\|mmalprobe_test:" || bad=1

# tools/mmaldecode: H.264 decoded through a fake VCHIQ + MMAL decoder that behaves as the Pi's did,
# the real callback stub, checksums as framecrc
arm-linux-gnueabihf-gcc -O1 -marm -DPROBE_TEST -I$HERE/fake -Wall -no-pie -o "$O/mmaldecode_test" "$TOP/tools/mmaldecode/mmaldecode.c" "$HERE/mmaldecode_test.c" || bad=1
echo "== mmaldecode_test (stream in by bulk, pictures back by bulk, format changes, buffer numbering, checksums, clean-up;"
echo "   MP4 input: access units with pts, display order, flush and seek, -t)"
"$TOP/tests/qemu/aligntrap.sh" "$O/mmaldecode_test" > "$O/mmaldecode_test.out" || bad=1
grep "FAIL\|mmaldecode_test:" "$O/mmaldecode_test.out"
# ... and its MP4 input against real MP4s from x264, decoded by FFmpeg (skipped without them)
"$HERE/mp4_check.sh" "$O/mmaldecode_test" "$O" || bad=1

# vcdec: the library, its copy routines (VCDEC_HOST: OS_EnterOS opens the fake's PCI memory), and
# tools/vcdectest, against the same fake VCHIQ + MMAL decoder (tests/host/mmaldecode_test.c, included)
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DVCDEC_HOST -DPROBE_TEST -I$HERE/fake -I$TOP/vcdec -Wall \
  -Wno-unused-function -no-pie -o "$O/vcdec_test" "$HERE/vcdec_test.c" "$TOP/vcdec/vcdec.c" "$TOP/vcdec/vcmmal.c" "$TOP/vcdec/vcdec_copy.S" \
  "$TOP/tools/vcdectest/vcdectest.c" || bad=1
echo "== vcdec_test (the library: a whole decode, receives finishing late, unaligned planes, seeks before and after"
echo "   the end, input full, bad calls, unsupported streams, decoders that misbehave; then VCDecTest on the fake)"
"$TOP/tests/qemu/aligntrap.sh" "$O/vcdec_test" > "$O/vcdec_test.out" || bad=1
grep "FAIL\|vcdec_test:" "$O/vcdec_test.out"
# ... and a program that exits with decoders open (vcdec_close_all at exit)
"$TOP/tests/qemu/aligntrap.sh" "$O/vcdec_test" --exit > "$O/vcdec_exit.out" 2>&1 || bad=1
grep "FAIL\|vcdec_test --exit:" "$O/vcdec_exit.out"
grep -q "vcdec_test --exit: all passed" "$O/vcdec_exit.out" || bad=1
"$TOP/tests/qemu/aligntrap.sh" "$O/vcdec_test" --exit-app > "$O/vcdec_exit_app.out" 2>&1 || bad=1
grep "FAIL\|vcdec_test --exit:" "$O/vcdec_exit_app.out"
grep -q "vcdec_test --exit: all passed" "$O/vcdec_exit_app.out" && grep -q "^-X: exiting after 4 pictures" "$O/vcdec_exit_app.out" || bad=1
# ... and VCDecTest's MP4 reader against real MP4s (as mmaldecode's)
"$HERE/mp4_check.sh" "$O/vcdec_test" "$O/vcdectest" || bad=1

# tools/smemprobe: the VideoCore's SMEM service and zero-copy decoding, against the same fake (with SMEM)
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DVCDEC_HOST -DPROBE_TEST -I$HERE/fake -I$TOP/vcdec -Wall \
  -Wno-unused-function -no-pie -o "$O/smemprobe_test" "$HERE/smemprobe_test.c" "$TOP/vcdec/vcdec.c" "$TOP/vcdec/vcmmal.c" \
  "$TOP/vcdec/vcdec_copy.S" "$TOP/tools/smemprobe/smemprobe.c" || bad=1
echo "== smemprobe_test (SMEM opened, memory imported, a clip decoded zero copy and checked; refusals)"
"$TOP/tests/qemu/aligntrap.sh" "$O/smemprobe_test" > "$O/smemprobe_test.out" || bad=1
grep "FAIL\|smemprobe_test:" "$O/smemprobe_test.out"

# vcdec/vcenc.c: the H.264 encoder, against a fake MMAL ril.video_encode on the same fake VCHIQ
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DVCDEC_HOST -DPROBE_TEST -I$HERE/fake -I$TOP/vcdec -Wall \
  -Wno-unused-function -no-pie -o "$O/vcenc_test" "$HERE/vcenc_test.c" "$TOP/vcdec/vcenc.c" "$TOP/vcdec/vcdec.c" "$TOP/vcdec/vcmmal.c" "$TOP/vcdec/vcdec_copy.S" \
  "$TOP/tools/vcenctest/vcenctest.c" -lm || bad=1
echo "== vcenc_test (pictures in through pools and PCI memory, packets in order with pts, keyframes and headers,"
echo "   input full, late receives, bigger buffers, settings refused, encoders that misbehave, bad calls; VCEncTest)"
"$TOP/tests/qemu/aligntrap.sh" "$O/vcenc_test" > "$O/vcenc_test.out" || bad=1
grep "FAIL\|vcenc_test:" "$O/vcenc_test.out"
"$TOP/tests/qemu/aligntrap.sh" "$O/vcenc_test" --exit > "$O/vcenc_exit.out" 2>&1 || bad=1
grep "FAIL\|vcenc_test --exit:" "$O/vcenc_exit.out"
grep -q "vcenc_test --exit: all passed" "$O/vcenc_exit.out" || bad=1

# hwvideo: one interface over the decoders, on vcdec's fake (hevcdec stood in for)
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DVCDEC_HOST -DPROBE_TEST -DHWVIDEO_HOST -I$HERE/fake -I$HERE -I$TOP/vcdec -Wall \
  -Wno-unused-function -no-pie -o "$O/hwvideo_test" "$HERE/hwvideo_test.c" "$TOP/hwvideo/hwvideo.c" "$TOP/hwvideo/coda.c" "$TOP/hwvideo/v4l2dec.c" "$TOP/hwvideo/ipu.c" "$TOP/hwvideo/show.c" "$HERE/coda_none.c" "$TOP/vcdec/vcdec.c" \
  "$TOP/vcdec/vcmmal.c" "$TOP/vcdec/vcdec_copy.S" "$TOP/tools/vcdectest/vcdectest.c" || bad=1
echo "== hwvideo_test (the backend chosen, refused, named; a whole H.264 decode, halving, late frames dropped,"
echo "   frames held past close; hevcdec frames prepared or not)"
"$TOP/tests/qemu/aligntrap.sh" "$O/hwvideo_test" > "$O/hwvideo_test.out" || bad=1
grep "FAIL\|hwvideo_test:" "$O/hwvideo_test.out"
grep -q "hwvideo_test: all passed" "$O/hwvideo_test.out" || bad=1
# (hwvideo 0.6) hwvideo's v4l2 backend (RISC OS on Linux) on a fake Linux with a V4L2 stateful decoder
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DHWVIDEO_HOST -DHWVIDEO_NO_HEVC -I$HERE/fake -Wall -Wextra -Wno-unused-parameter \
  -no-pie -o "$O/v4l2_test" "$HERE/v4l2_test.c" "$TOP/hwvideo/hwvideo.c" "$TOP/hwvideo/coda.c" "$TOP/hwvideo/v4l2dec.c" "$TOP/hwvideo/ipu.c" "$TOP/hwvideo/show.c" || bad=1
echo "== v4l2_test (the device found or why not; whole decodes single- and multi-planar, I420 and NV12, cropped, cache hints,"
echo "   the end by DECODER_CMD, an empty buffer or the EOS event; held past close, seeks, a change of size, big access units)"
"$TOP/tests/qemu/aligntrap.sh" "$O/v4l2_test" > "$O/v4l2_test.out" || bad=1
grep "FAIL\|v4l2_test:" "$O/v4l2_test.out"
grep -q "v4l2_test: all passed" "$O/v4l2_test.out" || bad=1
# common/contig.h: which run of pages the libraries' pools claim
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -I$HERE/fake -I"$TOP/common" -Wall -Wextra -no-pie -o "$O/contig_test" "$HERE/contig_test.c" || bad=1
echo "== contig_test (a clear run, the fewest in use, RISC OS's list wrong as on the ARMX6, older RISC OSes, none)"
"$TOP/tests/qemu/aligntrap.sh" "$O/contig_test" > "$O/contig_test.out" || bad=1
cat "$O/contig_test.out"
grep -q "contig_test: all passed" "$O/contig_test.out" || bad=1
# hwvideo's coda backend (the i.MX6's VPU) on a fake i.MX6 and CODA960 fed as packets come (a 64 KB ring, to wrap)
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DHWVIDEO_HOST -DHWVIDEO_NO_HEVC -DPROBE_TEST -DCODA_BB_SIZE=65536u -I$HERE/fake \
  -Wall -Wno-unused-parameter -no-pie -o "$O/coda_test" "$HERE/coda_test.c" "$TOP/hwvideo/hwvideo.c" "$TOP/hwvideo/coda.c" "$TOP/hwvideo/v4l2dec.c" "$TOP/hwvideo/ipu.c" "$TOP/hwvideo/show.c" \
  "$TOP/tools/hwvtest/hwvtest.c" || bad=1
echo "== coda_test (chosen and refused; whole, cropped, long (the ring wraps), held frames, a full queue, seeks, headers alone,"
echo "   no SPS first, late frames dropped, too big, a hang, firmware already running, the clock; HWVTest on it)"
"$TOP/tests/qemu/aligntrap.sh" "$O/coda_test" > "$O/coda_test.out" || bad=1
grep "FAIL\|coda_test:" "$O/coda_test.out"
grep -q "coda_test: all passed" "$O/coda_test.out" || bad=1
echo "   ... and all of it again with the VPU's interrupt starting the next run (HWVideoIPU's vpum.c, as it is)"
"$TOP/tests/qemu/aligntrap.sh" "$O/coda_test" --irq > "$O/coda_test_irq.out" || bad=1
grep "FAIL\|coda_test --irq:" "$O/coda_test_irq.out"
grep -q "coda_test --irq: all passed" "$O/coda_test_irq.out" || bad=1

# tools/codaprobe: the i.MX6 VPU probe, against a fake i.MX6 and CODA960
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DPROBE_TEST -I$HERE/fake -Wall -Wextra -no-pie \
  -o "$O/codaprobe_test" "$HERE/codaprobe_test.c" "$TOP/tools/codaprobe/codaprobe.c" || bad=1
echo "== codaprobe_test (looking only, not an i.MX6, no power, the clock off and -c, firmware loaded both orders,"
echo "   no answer, the wrong product, firmware already running, no PCI memory, not firmware;"
echo "   (0.02) decoding: right, cropped, a wrong picture, out of order, -m, no SPS, 20 frames, a hang, the bus stuck, a failed picture, no clip;"
echo "   pools: little PCI memory, -P, pages not contiguous, no pools)"
"$TOP/tests/qemu/aligntrap.sh" "$O/codaprobe_test" > "$O/codaprobe_test.out" || bad=1
grep "FAIL\|codaprobe_test:" "$O/codaprobe_test.out"

# ffmpeg/: the h264_vchiq decoder built into FFmpeg 5.1.10 (FFMPEG_TARBALL; skipped without it)
"$HERE/ffmpeg/run.sh" "$O" || bad=1
# ffmpeg/0003: the h264_vchiq encoder built into FFmpeg 5.1.10, on vcenc and the fake encoder
"$HERE/ffmpeg/enc_run.sh" "$O" || bad=1

# hevcdec/hevcdec_conv.c: the conversions (NEON under qemu, and plain C) against a reference
arm-linux-gnueabihf-gcc -O2 -marm -march=armv7-a -mfpu=neon -mfloat-abi=hard -mno-unaligned-access -Wall -no-pie \
  -I"$TOP/hevcdec" -o "$O/hevcdec_conv_test" "$TOP/hevcdec/hevcdec_conv.c" "$HERE/hevcdec_conv_test.c" || bad=1
gcc -O2 -Wall -I"$TOP/hevcdec" -o "$O/hevcdec_conv_test_c" "$TOP/hevcdec/hevcdec_conv.c" "$HERE/hevcdec_conv_test.c" || bad=1
echo "== hevcdec_conv_test (conversions, 1:1 and halved, against a reference; guard pages and bytes)"
"$TOP/tests/qemu/aligntrap.sh" "$O/hevcdec_conv_test" || bad=1
"$O/hevcdec_conv_test_c" || bad=1

# hevcdec/ and tools/hevctest: against a fake HEVC block, on traces from tools/hevctrace
"$HERE/hevc/run.sh" "$O" || bad=1
# ffmpeg/: the hevc_hwdec decoder and hwaccel built into FFmpeg 5.1.10, on hevc/'s clips
"$HERE/ffmpeg/hevc_run.sh" "$O" || bad=1

# hevchw/module: the HEVCHW module (its C, and header.s's veneers and IRQ handler) on a fake RISC OS
arm-linux-gnueabihf-gcc -c -o "$O/hevchw_header.o" "$TOP/hevchw/module/header.s" &&
  arm-linux-gnueabihf-objcopy --weaken-symbol=hw_swi "$O/hevchw_header.o" &&
  arm-linux-gnueabihf-gcc -O1 -marm -DHW_TEST -Wall -no-pie -o "$O/hevchw_test" "$TOP/hevchw/module/hevchw.c" \
    "$HERE/hevchw_test.c" "$O/hevchw_header.o" || bad=1
echo "== hevchw_test (the HEVCHW module: maps, register test, the interrupt found then claimed, memory)"
"$TOP/tests/qemu/aligntrap.sh" "$O/hevchw_test" | grep -v "^  &\|^$" || bad=1
"$TOP/hevchw/module/build.sh" "$O/hevchw" | tail -1 || bad=1

# UnixLib's sscanf doesn't fill a long long (%lld: only the low word; MMALDecode 0.13 on the Pi)
if grep -n 'scanf[^;]*%ll' "$TOP"/tools/*/*.c "$TOP"/hevchw/*/*.c "$TOP"/vcdec/*.c "$TOP"/hevcdec/*.c; then
  echo "FAIL: scanf with %ll (UnixLib fills only the low word)"; bad=1
fi
[ $bad = 0 ] && echo "all host tests passed" || echo "SOME HOST TESTS FAILED"
exit $bad
