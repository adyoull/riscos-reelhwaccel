# ReelHWAccel - hardware video for RISC OS: the Raspberry Pi, the R-Comp ARMX6 (i.MX6) and RISC OS on Linux

ReelHWAccel decodes, encodes and converts video with the machine's own
hardware instead of the ARM, for Reel and for FFmpeg on RISC OS
(github.com/adyoull/riscos-ffmpeg, where it started).

| Library | What it drives | Codecs | Machines | FFmpeg codec |
|---|---|---|---|---|
| `hwvideo` (0.18) | one interface over the decoders below: it uses the one this machine has (`ReelHWAccel$Backend` or the `backend` option names one) | H.264 (and HEVC where the machine has it) | Pi, ARMX6, ROL | `h264_reelhw` |
| `vcdec` (0.4.21, in libvcdec) | the VideoCore's decoder, through RISC OS's VCHIQ module and the firmware's MMAL service | H.264 (8-bit 4:2:0, up to 1080p), Motion JPEG | Pi 4 (tested); Pi 2, 3 (untested) | `h264_vchiq`, and `h264_reelhw` through hwvideo |
| `vcenc` (0.1.11, in libvcdec) | the VideoCore's encoder, the same way | H.264 encoding (8-bit 4:2:0, up to 1080p) | Pi 4 (tested) | `h264_encvchiq` |
| `hevcdec` (0.1.24) | the Pi 4's HEVC block ("rpivid" on Linux) directly: its registers, clock and memory from RISC OS, its commands built by `rpivid_h265.c` from the Raspberry Pi Linux kernel, unmodified. On RISC OS on Linux (ROL), Linux's own rpivid driver instead, through V4L2 | HEVC (H.265), 8-bit and 10-bit 4:2:0, up to 4096x4096 (4K) | Pi 4, 400, CM4; on ROL also Pi 5 and CM5 (untested) | `hevc_hwdec` |
| hwvideo's `coda` backend | the i.MX6's VPU (Chips&Media CODA960) directly, with NXP's firmware (not included: see below) | H.264 (8-bit 4:2:0, up to 1920x1088) | R-Comp ARMX6 (tested) | `h264_reelhw` |
| hwvideo's `v4l2` backend | Linux's own stateful V4L2 decoder under ROL, whichever the machine has (found by asking each `/dev/video*`) | H.264, and HEVC where the device takes it | Pi 4 under ROL (tested: bcm2835-codec); Windows Dev Kit 2023 and others (untested) | `h264_reelhw` |
| hwvideo's IPU2 path, and the **HWVideoIPU** module | the i.MX6's IPU2 Image Converter: a decoded frame converted to 32bpp RGB and scaled, while the ARM works; the module's interrupt starts each part and sets a poll word. (0.03) It also has the VPU's interrupt start the next picture | YUV to RGB, scaling | R-Comp ARMX6 (tested) | (`hwvideo_frame_to_rgb_start`, used by Reel) |
| `hwvideo_frame_show` (hwvideo 0.13) | a decoded frame shown on the screen the best way the machine has: the GPU through RISC3D's YUV present (on the ARMX6 EtnaRender's GC320), else IPU2, else the ARM; the program gives the screen rectangles and hwvideo chooses | YUV to RGB, scaling, onto the screen | R-Comp ARMX6 (GPU: EtnaRender's GC320); Pi 4 (GPU: V3DRender, NV12 frames); the ARM's way anywhere | (Reel, next) |

Reel and FFmpeg use them through this project's devkit (0.2.51): the
libraries, their headers, the HWVideoIPU module and four FFmpeg 5.1.10
patches: three decoders and one encoder (`devkit/`, and
`devkit/README.md` for how to use them). The decoders are `h264_vchiq`,
`hevc_hwdec` and `h264_reelhw` (H.264 on whichever hardware the machine
has), not `h264_mmal`, which is FFmpeg's existing decoder for Linux's MMAL
library; the encoder is `h264_encvchiq`. Each refuses what its hardware
can't do (AVERROR(ENOSYS)), so a program falls back to FFmpeg's software
codecs.

## Decoding on a Raspberry Pi 4

Every picture is exactly as FFmpeg's software decoder gives it (H.264:
within the VideoCore's rounding of chroma). Checked on a Pi 4 with the
test programs below.

| | Pictures a second | ARM time a picture |
|---|---|---|
| H.264 1080p (vcdec, zero-copy) | 85.7 | 0.13 ms |
| HEVC 1080p 8-bit (hevcdec, pipelined) | 353 | 4.0 ms converting (2.0 halved) |
| HEVC 1080p 10-bit | 316 | 4.7 ms to 8-bit, 7.7 ms to 16-bit |
| HEVC 4K 8-bit | 83 | 16.3 ms converting, 7.7 ms halved |
| HEVC 4K 10-bit | 79 | 18.0 ms to 8-bit, 10.0 ms halved |

In Reel (riscos-ffmpeg) this plays 1080p60 H.264, and 1080p HEVC at
35-45% of the ARM (Reel 0.1.23 test builds, which convert each picture
from the block straight into the video overlay, halving 4K).

## Decoding and converting on the R-Comp ARMX6

hwvideo's `coda` backend drives the i.MX6's VPU as Linux's coda driver
does: packets are streamed into the VPU as they arrive, a picture is run
when Linux would run one, and the VPU keeps running between decoders, so
only a program's first decoder waits for the firmware. Every picture is
exactly as FFmpeg's software decoder gives it (HWVTest, below).

| On an ARMX6 | |
|---|---|
| H.264 1080p, decoding alone | about 23 pictures a second |
| H.264 720p (`ffmpeg -c:v h264_reelhw`, riscos26) | 62 pictures a second |
| Reel, 720p, IPU2 drawing into the screen | 30 a second, the ARM asleep 81-89% |
| IPU2: 1080p to 1920x1080 / 1280x720 / 960x540 | 42 / 27 / 16 ms a picture, within 4 of floating point |

- **The firmware:** see the next section.
- **Skipping:** a player that's behind can ask for non-reference pictures
  to be passed over undecoded (`skip_frame`), so it catches up.
- **IPU2:** `hwvideo_frame_to_rgb_start` has IPU2 convert and scale a frame
  into the screen or contiguous memory, in tiles as Linux's
  ipu-image-convert makes them. With the **HWVideoIPU** module loaded,
  IPU2's interrupt starts each tile and sets a poll word a desktop program
  can sleep on (Wimp_Poll bit 22). IPU2 and the VPU share the memory: 1080p
  decoded with every picture converted runs at about 15.5 a second.
- **In place:** `hwvideo_frame_buffer` says where a frame's whole buffer
  is (page aligned, physically contiguous, locked), for programs that have
  the GPU read the pictures without a copy.

### The VPU's firmware, and !VPUFirmware

The i.MX6's VPU only decodes once it's running Chips&Media's firmware, as
NXP ships it: `vpu_fw_imx6q` (253,952 bytes; `vpu_fw_imx6d` on a DualLite
or Solo). It's NXP's, under NXP's own licence, which doesn't allow it to be
passed on. So it isn't in this repository, the devkit, the test zips or
any release, and it never will be. Each user fetches it from NXP and
accepts NXP's licence themselves.

- **The easy way: `!VPUFirmware`** (1.01), a small desktop application
  made for this, in the Reel package (riscos-ffmpeg). Double-click it once
  on the ARMX6. Its window says what it's for, and it:
  1. downloads NXP's `firmware-imx-8.11.bin` from www.nxp.com over https,
     showing its progress while the desktop carries on;
  2. opens NXP's licence in your text editor (Show licence opens it again);
  3. waits for you: **Accept and install** goes on; **Decline**, or closing
     the window, stops, and nothing is installed;
  4. checks the firmware is the one Reel was tested with (its sha256), and
     installs `vpu_fw_imx6q` and `vpu_fw_imx6d`, NXP's `Licence` and `SCR`,
     and a `ReadMe` as `Choices:ReelHWAccel`.

  If anything goes wrong (no network, a full disc, not the expected
  firmware), an error box says what and nothing is installed. It needs
  RISC OS 5.28 or later (AcornSSL, for https), SharedUnixLibrary and
  ARMEABISupport. `ReelHWAccel$CODAFirmware` is set when the Filer sees
  `!VPUFirmware`, and by Reel and ReelEGL when they start. To run it in a
  task window instead (typing yes to accept): `<VPUFirmware$Dir>.vpufw --cli`.
  Don't pass the firmware on: NXP's licence covers your own use with your
  ARMX6.
- **Where hwvideo looks:** `ReelHWAccel$CODAFirmware` if it's set, else
  `Choices:ReelHWAccel.vpu_fw_imx6q`, which is where `!VPUFirmware`
  installs it. Path variables are resolved first.
- **By hand:** NXP's `firmware-imx` package (a self-extracting file from
  nxp.com that asks you to accept NXP's licence) has it as
  `firmware/vpu/vpu_fw_imx6q.bin`. Copy that anywhere and set
  `ReelHWAccel$CODAFirmware` to it. On a DualLite or Solo, use
  `vpu_fw_imx6d.bin` the same way (untested).
- **Without it,** hwvideo says why ("ReelHWAccel$CODAFirmware isn't set,
  and there's no Choices:ReelHWAccel.vpu_fw_imx6q …") and `h264_reelhw`
  refuses, so Reel and FFmpeg decode on the ARM as before. hwvideo never
  looks at the i.MX6's registers on a Pi or under ROL, even with the file
  there.
- **Loaded once:** the firmware is loaded at a program's first decoder
  and, as Linux does, left running between decoders, so later ones open in
  a few centiseconds. Firmware 3.1.1 (CODA960) is the one tested.

## Decoding under RISC OS on Linux

hwvideo's `v4l2` backend asks Linux which of its decoders takes the codec
and uses it through ROL's IXSupport_LinuxSyscall, as Linux's stateful
decoder interface describes. On a Pi 4 under ROL (bcm2835-codec) every
picture of the test clips is within the VideoCore's rounding of FFmpeg's;
1080p decodes at 88 pictures a second. HEVC on the Pi 4 under ROL is
hevcdec's (Linux's rpivid, stateless).

## Encoding H.264 on the VideoCore

`h264_encvchiq` (vcenc underneath) encodes on the VideoCore. It's never
FFmpeg's default H.264 encoder, so ask for it by name:

    ffmpeg -c:v h264_vchiq -i in.mp4 -c:v h264_encvchiq -profile:v main -b:v 5M -c:a aac out.mp4

| On a Raspberry Pi 4 | Speed |
|---|---|
| 1080p30 (VCEncTest, pictures already made) | 72 frames a second |
| 720p | 155 frames a second |
| Converting a 1280x544 trailer with AAC (riscos-ffmpeg's Convert window), `h264_vchiq` decoding + `h264_encvchiq` | 3.4x real time |
| The same with ARM decoding + `h264_encvchiq` | 2.2x real time |
| The same with libx264 (veryfast) on the ARM | 0.66x real time |

- **Input:** YUV420P frames, even sizes up to 1920x1088 (1080p needs `gpu_mem=128`).
- **Output:** H.264 Baseline, Main or High, Annex B, one access unit a packet, in order (no B frames, so dts = pts).
- **Headers:** the SPS and PPS are the extradata for MP4 and Matroska; otherwise they're in front of the first packet. `repeat_headers` puts them in front of every keyframe.
- **Settings:**
  - `b` (default 10 Mbit/s);
  - `g` (the keyframe interval; the encoder's default is about 60);
  - `profile` by name (`baseline`, `main`, `high`) or number;
  - `level`, `qp_min`, `qp_max`;
  - keyframes on request (a frame with pict_type I).
- **Quality:** every stream VCEncTest made decoded back close to the pictures sent (luma PSNR 33 to 52 dB). The 360p and 1080p streams it kept also play in FFmpeg's software decoder.
- **Constant bit rate:** the Pi 4's firmware refuses it every way, so `rc_constant` gives variable. Variable keeps to the asked rate on real material: 1080p30 at 8 Mbit/s came out at 8.04.

From a program of your own, `vcdec/vcenc.h` is the same without FFmpeg: open, send pictures until the input is full, take packets, send the end, close.

## The test programs

The Pi test zips (`./build.sh`, into `dist/`) are what found out how to
drive the hardware from RISC OS, and check it:

- **VCDecTest** (`tools/vcdectest`): vcdec as a player drives it: every
  picture checked, seeks before and after the end of the stream, zero
  copy, memory, speed, and several decoders open at once (Multi).
- **SMEMProbe** (`tools/smemprobe`): can the VideoCore write pictures
  straight into RISC OS memory, as Linux's zero copy does? It opens the
  firmware's shared-memory service, imports memory into it, decodes a clip
  that way (every picture checked) and times it against vcdec. It can
  (Pi 4, 2026-10-22), and vcdec 0.4.5 decodes that way by default
  ("direct output": no bulk transfers, no copy of the buffers in gpu_mem;
  `VCDEC_NO_DIRECT` turns it off).
- **VCEncTest** (`tools/vcenctest`): vcenc as a program drives it: test
  pictures encoded, the stream checked and decoded again by vcdec
  (PSNR), each setting in turn, speed.
- **HWVTest** (`tools/hwvtest`): hwvideo as `h264_reelhw` drives it, on
  whichever decoder the machine has (Pi, ARMX6, ROL): every picture
  checked against FFmpeg's, skipping, seeks, speed; `-g WxH` also converts
  every picture with the ARMX6's IPU2 and checks it. Its zip has the
  HWVideoIPU module.
- **CODAProbe** and **IPUProbe** (`tools/codaprobe`, `tools/ipuprobe`):
  the ARMX6's VPU and IPU2 first reached from RISC OS: the firmware
  started, a clip decoded, conversions timed and checked.
- **HEVCTest** (`tools/hevctest`): replays traces of FFmpeg's HEVC
  decoder (made on the host by `tools/hevctrace`) through hevcdec and
  checks every picture, 1:1, halved and 10-bit, blocking and pipelined,
  1080p and 4K; `-K` times the conversions.
- Earlier probes: **VCHIQProbe** (the VCHIQ module's SWIs), **MMALProbe**
  and **MMALDecode** (the firmware's video decoder through VCHIQ and
  MMAL), **HEVCProbe** and the **HEVCHW** module (the HEVC block's
  registers, clock, interrupt and memory).

How it got here, version by version, is in `CHANGELOG.md`. Some of what
it took:

- **H.264:** physically contiguous buffers numbered from 1, output
  buffers given at once (until vcdec 0.4.9 only after the decoder's
  format change, which cost Reel Edit 2 s a clip), every receive queued
  as its message arrives, and `gpu_mem=128` for 1080p. Pictures arrive
  in a cacheable Physical Memory Pool and are handed out without a copy.
  Since vcdec 0.4.5 the decoder writes them there itself, through the
  firmware's shared-memory service (SMEM) and MMAL's zero copy.
- **HEVC:** the block's scaling-factor RAM persists and is used even
  when the stream has no scaling lists, so the factors are always
  loaded. The block's two phases overlap, decoding while the program
  works, and hevcdec polls the block between the columns of a
  conversion, so the next picture is decoded during the copy. Frames
  are cacheable and converted with NEON from the block's 128-byte
  columns (three 10-bit samples a word at 10-bit).
- **Encoding:** the encoder is set up as Linux's bcm2835-codec driver
  sets it, over the same transport as the decoder. The firmware sends
  the SPS and PPS as soon as the output has buffers, and again as a
  buffer of their own before each later keyframe, which vcenc puts at
  the start of the keyframe's packet. It refuses constant bit rate, and
  once it has refused an enable it refuses every later one on that
  encoder, so vcenc tries constant only on the running encoder.
- **Memory:** both libraries' contiguous memory (`common/contig.h`)
  avoids the running program's page at &8000. Taking it moves the
  program to another page, which ARMEABISupport doesn't notice (the
  "EMT trap" seen after hardware runs).

## Building

    ./build.sh                 # every Pi test zip and the devkit, into dist/
    ci/build.sh                # ./build.sh, then riscos-crossdev's checks (as GitHub runs it)
    vcdec/build.sh OUTDIR      # libvcdec.a (vcdec, vcenc and the MMAL connection they share), vcdec.h and vcenc.h
    hevcdec/build.sh OUTDIR    # libhevcdec.a and hwhevcdec.h, for RISC OS
    tools/hevctrace/build.sh .../ffmpeg-5.1.10.tar.xz   # the host ffmpeg that writes traces (HEVC_TRACE=file)
    hwvideo/build.sh OUTDIR    # libhwvideo.a and hwvideo.h
    hwvideo/ipum/build.sh OUTDIR   # the HWVideoIPU module
    devkit/build.sh            # dist/riscos-reelhwaccel-devkit-V.tgz (V=0.2.51)
    FFMPEG_TARBALL=.../ffmpeg-5.1.10.tar.xz tests/host/run.sh   # the host tests
    ffmpeg/mkpatch.sh .../ffmpeg-5.1.10.tar.xz   # patch 0001, after vchiqdec.c changes
    ffmpeg/mkpatch-hevc.sh .../ffmpeg-5.1.10.tar.xz   # patch 0002, after hevc_hwdec.c changes
    ffmpeg/mkpatch-enc.sh .../ffmpeg-5.1.10.tar.xz    # patch 0003, after vchiqenc.c changes
    ffmpeg/mkpatch-reelhw.sh .../ffmpeg-5.1.10.tar.xz # patch 0004, after reelhwdec.c changes

**The toolchain** (`common/toolchain.sh`) is
[riscos-crossdev](https://github.com/adyoull/riscos-crossdev)'s, at
`$RISCOS_TOOLCHAIN` (set in its container image and by its `env.sh`), or a
GCCSDK GCC 10 environment (`CROSS=.../arm-riscos-gnueabihf-`, with
`tools/elf2aif` built: `make -C tools/elf2aif GCCSDK_SRC=<gccsdk>`). The
HEVCHW and HWVideoIPU modules are built with `arm-linux-gnueabihf-gcc`
(position independent, no GOT).

**Test zips with clips** need more, and `build.sh` skips them (saying so)
without it: MMALDecode and VCDecTest need the host's ffmpeg with libx264,
HEVCTest needs libx265 and `FFMPEG_TARBALL` (for the tracing ffmpeg).

**On GitHub,** every push builds with `ci/build.sh` in riscos-crossdev's
container image, the version named in `.riscos-deps`, and keeps `dist/` as
the run's artifact. `ci/build.sh` runs riscos-crossdev's checks on each
program and on both libraries: static linking, stack probes, no
VFPv4-only instructions (so they run on VFPv3 machines), UnixLib
consistency, and casts that could load unaligned. Once a day a second
workflow looks for a newer riscos-crossdev release and opens a pull
request moving `.riscos-deps` to it, saying whether the build passed.
Neither runs anything on RISC OS, and neither releases.

**The host tests** run each tool as an arm-linux program under a QEMU that
traps unaligned accesses as RISC OS does (`tests/qemu/build-qemu.sh`, or
riscos-crossdev's: `QEMU=$RISCOS_TOOLCHAIN/bin/qemu-arm-aligntrap`),
against fakes of the VCHIQ module, the MMAL firmware, the firmware
mailbox, the HEVC block, the i.MX6's VPU and IPU2, and Linux's V4L2
decoders; the fakes behave as the Pi did in each of
the runs above. They need `FFMPEG_TARBALL`, libx264 and libx265, so they
are run before each release rather than on GitHub.

## Licence

The GNU GPL version 2 (see `COPYING`), without "or later": the same
licence as Linux's drivers that ReelHWAccel was made against.

- vcdec is a new implementation over RISC OS's VCHIQ module, with its own
  MMAL client. That client is based on the MMAL message formats as
  Linux's vchiq-mmal driver defines them in its headers, because there's
  no published specification of the protocol. It contains none of the
  driver's code, but because it used the driver as its reference, it is
  treated as derived from it, and so has the driver's licence: GPL
  version 2. vcenc, its encoder, is the same, with Linux's
  bcm2835-codec driver as its reference for how the encoder is set up.
  Its client for the firmware's shared-memory service (direct output,
  vcdec 0.4.5) is likewise made with Linux's vc-sm-cma driver as its
  reference.
- hevcdec is the same for the HEVC block: its own code over RISC OS,
  with Linux's rpivid driver (GPL version 2) as its reference for the
  block's registers and for what `rpivid_h265.c` expects of the rest of
  the driver. `rpivid_h265.c` itself is included unchanged, under its
  own GPL version 2 or later, which allows its use under version 2.
  On RISC OS on Linux (hevcdec 0.1.15, `hevcdec_linux.c`) it drives
  Linux's rpivid driver through V4L2's stateless decoder interface and
  the media request API, with that driver as its reference for how.

- hwvideo's coda backend is the same for the i.MX6's VPU, with Linux's
  coda driver as its reference for the registers, the firmware's commands
  and how they are used; its IPU2 path and the HWVideoIPU module are made
  with Linux's ipu-v3 driver as their reference. NXP's VPU firmware is
  not part of ReelHWAccel and is never distributed with it.
- hwvideo's v4l2 backend uses Linux's V4L2 stateful decoder interface as
  its documentation and uAPI headers describe it, with ROL's LinuxCodec
  module as the example of reaching it from RISC OS.

Reel and FFmpeg (riscos-ffmpeg), which use it, are GPL already (FFmpeg's
build includes x264), and say version 2 for it too.

The build and test helpers come from riscos-ffmpeg: `tools/elf2aif` is
GCCSDK's elf2aif (GPL v2 or later); `tools/mkrozip.py`,
`tests/host/fake/kernel.h` and `tests/qemu` are riscos-ffmpeg's.

What it's built from, and how:

| Source | Licence | Used for |
|---|---|---|
| Raspberry Pi userland, MMAL client (`interface/mmal/vc/mmal_vc_msgs.h`, `mmal_vc_client.c`) | BSD-3-Clause (Broadcom) | MMAL message layouts and how the client handles them, checked against these: no code copied |
| Linux `vchiq-mmal` (`mmal-msg*.h`, `mmal-vchiq.c`) | GPL-2.0 only | the reference for the MMAL message formats and how the client handles them: none of its code, but treated as derived from it (hence GPL version 2) |
| Linux `bcm2835-codec` (`bcm2835-v4l2-codec.c`) and userland's `mmal_parameters_video.h` | GPL-2.0 only; BSD-3-Clause | vcenc's encoder setup (the parameters, and the order Linux sets them in) and their numbers: no code copied |
| Linux `vc-sm-cma` (`vc_sm_defs.h`, `vc_sm_cma_vchi.c`, `vc_sm.c`) and `vchiq-mmal`'s zero copy (rpi-6.6.y) | GPL-2.0 only | vcmmal's client for the firmware's "SMEM" service (its messages: import, free) and MMAL zero copy (a buffer's data as the VideoCore's handle): none of their code, but treated as derived from them |
| Linux `rpivid` (`rpivid_hw.h`, `rpivid.h`, `rpivid_hw.c`, `rpivid_video.c`) and device tree (`bcm2711*.dtsi`) | GPL-2.0 only | the reference for the HEVC block's registers, addresses, clock and interrupt, and what `rpivid_h265.c` expects of the rest of the driver: none of their code (hevcdec's `rpivid.h`, `rpivid_hw.h` and `rpivid_video.h` are our own), but treated as derived from them |
| Linux `rpivid_h265.c` (rpi-6.6.y) | GPL-2.0-or-later | `hevcdec/rpivid_h265.c`, unchanged: the block's commands for each picture |
| Linux `rpivid` (`rpivid.c`, `rpivid_video.c`, rpi-6.6.y), and V4L2's and the media controller's uAPI headers | GPL-2.0 only; uAPI with the syscall note | hevcdec 0.1.15's `hevcdec_linux.c` on RISC OS on Linux: the driver's formats, controls, buffers and requests as a program uses them (its 32-bit structures written out), and `tests/host/fake_rpivid.c`, which behaves as it does: none of their code |
| RISC OS on Linux's LinuxCodec module (`linuxcodec.c`, `rolsys.h`) | MIT | how RISC OS reaches Linux's calls (IXSupport_LinuxSyscall) and V4L2 from there (`hevcdec_lsys.c`): no code copied |
| Linux `hevc-ctrls.h` (V4L2 stateless HEVC controls) | BSD-3-Clause or GPL-2.0 (uAPI) | `hevcdec/hevc_ctrls.h`, with plain types |
| Raspberry Pi's FFmpeg (`v4l2_req_hevc_vx.c`) | LGPL-2.1-or-later | `tools/hevctrace/hevc_trace.c` and `ffmpeg/hevc_hwdec.c`: filling the controls from FFmpeg's HEVC decoder |
| RISC OS's VCHIQ, BCMSound and BCMVideo modules (in the ROM) | - | the VCHIQ SWI conventions, learnt by running and disassembling them |
| Linux `coda` (drivers/media/platform/chips-media/coda: `coda-common.c`, `coda-bit.c`, `coda_regs.h`, `coda.h`) | GPL-2.0-or-later | hwvideo's coda backend and CODAProbe: the VPU's registers, the firmware's commands and the order Linux uses them: no code copied |
| Linux `ipu-v3` (drivers/gpu/ipu-v3: `ipu-image-convert.c`, `ipu-ic.c`, `ipu-cpmem.c`, `ipu-ic-csc.c`, `ipu-prv.h`), `imx-ipu-v3.h`, `arch/arm/mach-imx/src.c` and the i.MX6 device tree (`imx6q.dtsi`, `imx6qdl.dtsi`) | GPL-2.0 (or later, as each file says) | hwvideo's IPU2 path, IPUProbe and HWVideoIPU: the IPU's registers, the tiling, the colour conversion tables, IPU2's reset and interrupt: no code copied |
| Linux's V4L2 stateful decoder interface (`dev-decoder.rst`) and uAPI headers | GPL-2.0 (uAPI with the syscall note) | hwvideo's v4l2 backend: the structures as a 32-bit program passes them |
| RISC3D's client header `lib/r3d_gpu.h` (RISC3D client 0.17-1) | MIT | `hwvideo_frame_show`'s GPU way: RISC3D's SWI numbers, the present, import, wait and caps blocks, as that header describes them: no code copied |
| NXP's `vpu_fw_imx6q` (firmware-imx) | NXP's licence | not included: fetched by the user (Reel's !VPUFirmware) |

Code from `mmal-vchiq.c` or rpivid's other files (GPL-2.0 only) is not
to be copied.
