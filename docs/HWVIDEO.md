# hwvideo: one interface for every hardware video decoder (the plan)

The owner's aim (14 Dec 2026): ReelHWAccel should not care which hardware
decoder a machine has. A program asks for H.264 or HEVC and gets the right
decoder for the machine it is on, or a clear "not here" so that FFmpeg
decodes in software.

## The decoders, and the two kinds

| Backend | Hardware | Codecs | Kind |
|---|---|---|---|
| `vcdec` | Pi (VideoCore, VCHIQ/MMAL): Pi 2/3/4, native or ROL | H.264 (and MJPEG) | stream in, pictures out |
| `coda` | i.MX6 VPU (CODA960): R-Comp ARMX6 | H.264 (MPEG-2, MPEG-4, VC-1 later) | stream in, pictures out |
| `hevcdec` | Pi 4 HEVC block; rpivid under ROL | HEVC 8/10-bit to 4K | parsed pictures in (stateless) |
| `v4l2` (0.6) | RISC OS on Linux: Linux's own stateful decoder, whichever the machine has (bcm2835-codec on a Pi 3/4, Qualcomm venus/iris on a Windows Dev Kit 2023, ...) | H.264, HEVC 8-bit (what the device takes) | stream in, pictures out (I420 or NV12) |

Two kinds, and the interface has to have both:

- **Stream decoders** (`vcdec`, `coda`) take the raw H.264 stream and keep
  their own reference pictures. "Send a packet, receive a picture."
- **Picture decoders** (`hevcdec`) decode one picture at a time from
  parameters that a parser has already worked out (SPS, PPS, slice
  headers, the reference list). FFmpeg's HEVC decoder is that parser
  (`hevc_hwdec` is a hardware accelerator inside it). There is no
  "send a packet" without a parser, and writing our own HEVC parser would
  duplicate FFmpeg's.

So hwvideo has one way to open, choose and describe a decoder, and one
way to handle the pictures (frames) that come out, whichever kind made
them. Getting pictures in depends on the kind: `hwvideo_send` for stream
decoders, and the backend's own call from FFmpeg's hardware accelerator
for picture decoders.

## The interface (`hwvideo/hwvideo.h`)

- **Choosing:** `hwvideo_probe(codec, width, height, depth, &caps)` says
  which backend would be used and what it can do (kind, maximum size,
  features), or why none can. `hwvideo_open` tries the backends that
  handle the codec in order, and the first that opens is used. The system
  variable `ReelHWAccel$Backend` (or the config) can name one, for tests.
- **Stream decoders:** `hwvideo_send`, `hwvideo_send_eos`,
  `hwvideo_receive` (a frame, held), `hwvideo_flush`.
- **Frames, from either kind:** `hwvideo_frame_info` (size, pts, flags,
  layout), `hwvideo_frame_done` (ready to read, without waiting),
  `hwvideo_frame_prepare` (cache maintenance on the decoder's thread),
  `hwvideo_frame_to_i420` / `_to_i420_half` (into the caller's planes),
  `hwvideo_frame_release`.
- **Features as flags, not lost:** late-picture dropping, skipping
  non-reference pictures, frames made at open, conversion on other cores,
  direct output. A backend reports what it supports in `caps.features`;
  asking for one it lacks is refused, not ignored.
- **Common:** `hwvideo_error`, `hwvideo_stats` (the common counts, plus
  the backend's own), `hwvideo_close`, `hwvideo_close_all`.

The backends' own APIs (vcdec.h, hwhevcdec.h) stay as they are, under
hwvideo, so nothing that uses them today breaks.

## FFmpeg

- `h264_reelhw`: one H.264 decoder over hwvideo's stream decoders. It uses
  vcdec on a Pi and coda on an ARMX6, with no change to Reel, Reel Edit or
  MLT. `h264_vchiq` stays as another name for a while.
- HEVC stays a hardware accelerator in FFmpeg's HEVC decoder (`hevc_hwdec`,
  later `hevc_reelhw`), handing its frames out as hwvideo frames.

## The interrupt module (small, beside the library)

A library only gets to start the hardware's next step when the program
calls it. A module can do it from the hardware's interrupt, while the
program is converting, drawing, or paged out by the Wimp. That matters for
hardware that needs the ARM between steps:

- **i.MX6 CODA:** one picture per PIC_RUN; from the interrupt, the next run
  starts the moment one ends.
- **Pi 4 HEVC block:** two phases per picture. riscos-ffmpeg measured about
  18 ms of block idle after each phase at 4K 10-bit, worked round by
  polling every 1 ms. From the interrupt, no gap and no polling.
- **Not vcdec:** the VideoCore queues work itself.

The module only does that: on "finished", start the next queued step and
wake the program. Everything else stays in the library. The queued work
must be in memory the module can always reach (the pools, not the
application slot), which is how the buffers already are.

Later, if wanted: the module freeing a dead program's decoders (the
VideoCore left full after a program is killed), and sharing the single HEVC
block or VPU between programs.

## Steps

1. **hwvideo 0.1:** the interface, the vcdec backend (stream), hevcdec's
   frames as hwvideo frames, the choosing and `ReelHWAccel$Backend`; host
   tests on the existing fakes (backend chosen, refused, overridden, frames
   from both kinds). Then `h264_reelhw` in FFmpeg (patch), a devkit
   release, and a handoff to riscos-ffmpeg.
2. **The coda backend** from CODAProbe 0.02's code (polled first), so the
   same `h264_reelhw` decodes on the ARMX6.
3. **The interrupt module:** coda first (the bigger gain), then hevcdec's
   phases. Measured against polling on both machines.
4. **Encoding** the same way later (vcenc now; the CODA960 encodes H.264).

The V4L2 shim from the earlier i.MX6 plan is no longer the architecture: a
V4L2 face can be added over hwvideo later for programs that only speak V4L2.
