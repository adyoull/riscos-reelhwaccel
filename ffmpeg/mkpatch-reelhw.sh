#!/bin/bash
# ffmpeg/mkpatch-reelhw.sh FFMPEG_TARBALL - makes 0004-avcodec-h264_reelhw.patch:
# FFmpeg 5.1.10 with 0001 (h264_vchiq) applied, then h264_reelhw added
# (reelhwdec.c, --enable-reelhw). It applies after 0001; 0002 and 0003
# may come before or after it.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
TAR=${1:?usage: ffmpeg/mkpatch-reelhw.sh ffmpeg-5.1.10.tar.xz}
T=$(mktemp -d)
tar xf "$TAR" -C "$T"
cd "$T"/ffmpeg-5.1.10
git init -q && git add -A && git -c user.name=base -c user.email=base commit -qm base
git -c user.name="Andrew Youll" -c user.email=andrewyoull86@gmail.com am -q "$HERE/0001-avcodec-h264_vchiq.patch"
python3 - <<'PY'
def edit(path, anchor, new, before=True):
    s = open(path).read()
    assert s.count(anchor) == 1, (path, anchor)
    s = s.replace(anchor, new + anchor if before else anchor + new)
    open(path, 'w').write(s)
edit('configure', '  --enable-mmal            enable Broadcom Multi-Media Abstraction Layer (Raspberry Pi) via MMAL [no]\n',
     '  --enable-reelhw          enable H.264 decoding on RISC OS\'s hardware decoder, whichever\n'
     '                           this machine has (hwvideo, riscos-reelhwaccel) [no]\n')
edit('configure', '    libxavs\n', '    reelhw\n')
edit('configure', 'h264_rkmpp_decoder_deps="rkmpp"\n',
     'h264_reelhw_decoder_deps="reelhw"\nh264_reelhw_decoder_select="h264_mp4toannexb_bsf"\n')
edit('configure', 'enabled libvpx            && {\n',
     'enabled reelhw            && require reelhw hwvideo.h hwvideo_open -lhwvideo -lhevcdec -lvcdec\n')
edit('libavcodec/Makefile', 'OBJS-$(CONFIG_H264_MMAL_DECODER)       += mmaldec.o\n',
     'OBJS-$(CONFIG_H264_REELHW_DECODER)     += reelhwdec.o\n')
edit('libavcodec/allcodecs.c', 'extern const FFCodec ff_h264_mediacodec_decoder;\n',
     'extern const FFCodec ff_h264_reelhw_decoder;\n', before=False)
PY
cp "$HERE/reelhwdec.c" libavcodec/reelhwdec.c
git add -A
git -c user.name="Andrew Youll" -c user.email=andrewyoull86@gmail.com commit -q -F - <<'MSG'
avcodec: h264_reelhw, H.264 on RISC OS's hardware decoder, whichever
 the machine has

H.264 through riscos-reelhwaccel's hwvideo, which uses the hardware
decoder this RISC OS machine has: the VideoCore on a Raspberry Pi
(vcdec), the i.MX6's VPU on an ARMX6 (coda, when hwvideo has it). The
program doesn't need to know which. As h264_vchiq otherwise: Annex B
access units in (h264_mp4toannexb), YUV420P frames out in display order,
by default the decoder's own buffers held until the frame is freed;
waits only when the input is full or at the end; a flush is a seek.

Refused at open with AVERROR(ENOSYS) when no decoder here can take the
stream (profile, depth, size, no hardware), so a player can use the
h264 decoder instead. Not the default: ask for it by name.

--enable-reelhw (GPL), needs hwvideo.h, libhwvideo, libhevcdec and
libvcdec (riscos-reelhwaccel's devkit 0.2.33 or later). Applies after
0001 (h264_vchiq). Options: backend (vcdec or coda; else this machine's,
or ReelHWAccel$Backend), zero_copy, out_buffers, drop_before.
MSG
git format-patch -q -1 --stdout > "$HERE/0004-avcodec-h264_reelhw.patch"
rm -rf "$T"
echo "ffmpeg/0004-avcodec-h264_reelhw.patch made"
