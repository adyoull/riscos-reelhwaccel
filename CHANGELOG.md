# Changes

## devkit 0.2.62: memory nobody is using, on a busy machine too; hwvideo 0.22, vcdec 0.4.24, vcenc 0.1.14, hevcdec 0.1.27; HWVTest 0.1.31, CODAProbe 0.05, HEVCTest 0.1.23, VCDecTest 0.3.15, VCEncTest 0.1.9

From running 0.2.61 on the ARMX6. Every picture was right, but the first small claim of a program could still take pages in use.

- **What was wrong:** the search has to know how RISC OS lists a page that's not in use, and learnt it from the runs it looked at. With the low memory all in use, for 65 MB there, the first 8 runs told it nothing. It gave up, and claimed pages in use after all.
- **Now it's found out first,** from 64 pages spread over the whole memory (more, if those are all in use).
- **Fewer looks:** each time a whole run is in use, the next look is further on, up to 4 MB. Before, a claim of a few pages could have run out of looks.
- **Seen on both machines (28 December):** ARMX6: 960x540, 1080p and a stream that changes size five times, every picture exactly as FFmpeg's; taking over from a program that ended without closing. Pi 4: HEVC 1080p and 4K, 8-bit and 10-bit, exact (the 8-bit 1080p clip's buffers all above 1 GB, the 4K ones' on both sides of it); H.264 as before, below it.
- **Not changed, and slow:** RISC OS takes about 0.2 to 0.3 ms to hand over each page asked for by number, in use or not, on a machine that's been in use: opening the VPU 120 to 140 cs (5 to 11 cs just after a restart), seventeen 4K HEVC frames 13 s or so. hwvideo 0.19 and hevcdec 0.1.24 are the same there.
- **Tests:** contig_test has a machine with its low memory full, a claim of 3 pages there, and room only at the very end of the memory.

## devkit 0.2.61: HEVC leaves the low 1 GB to the VideoCore; hevcdec 0.1.26 (hwvideo 0.21, vcdec 0.4.23, vcenc 0.1.13, HWVTest 0.1.30, CODAProbe 0.04: the same shared code)

From the owner's point that VCHIQ can only reach the low memory: the VideoCore (H.264) can use the first 1 GB only, the Pi 4's HEVC block anything below 4 GB.

- **hevcdec takes a run with no page in use above 1 GB first,** then one below it, then the one with fewest in use anywhere. A 4K film takes 250 to 325 MB, which came out of the VideoCore's 1 GB before. A 1 GB machine has nothing above, so there it's as before.
- **vcdec and vcenc** still claim below 1 GB only, as they always have.
- **Tests:** contig_test has the preference, room there running out, none there, and RISC OSes that ignore a range. 3 more mutants.

## devkit 0.2.60: the libraries claim memory nobody is using; hwvideo 0.20, vcdec 0.4.22, vcenc 0.1.12, hevcdec 0.1.25; HWVTest 0.1.29, CODAProbe 0.03

From Strada's and Multicore's handoffs of 28 December: on an ARMX6 up for 21 hours, opening the VPU took 567 cs, and RISC OS aborted while it moved a page for our claim. MWC's worker cores then stayed held.

- **What a claim moved:** `OS_Memory 12` gives the lowest run of pages that nobody has locked, in use or not, and claiming it has RISC OS copy every page in use somewhere else first. On a machine that's been up a while the low memory is full of other programs' pages.
- **Why it aborted (read from the ARMX6 before its restart):** RISC OS's own list of pages was wrong about 32,071 of them (125 MB). They were listed where a dynamic area had been, and nothing was mapped there. The claim asked for one, RISC OS went to copy it from that address, and aborted. What left the list wrong isn't known.
- **`common/contig.h`, in every library:** the runs are now looked at from the lowest up for one with **no page in use**, so nothing is moved. If there's none, the one with fewest. A page whose entry is wrong is never asked for; if every run has one, the open fails and says to restart the machine.
- **The log** says, before the claim, when pages in use are to be moved and whose, and when the list is wrong.
- **ARMX6, the same machine in the same state, choosing only:** all 18 sizes tried got a clear run, in 0 to 2 cs. The old way had 72 pages in use in each 1080p picture buffer.
- **vcdec:** the log line at a stream's end no longer suggests that the picture buffers were freed.
- **Tests:** `contig_test`, a made-up machine: a clear run, the fewest in use, the ARMX6's fault, a page listed where another is, every run wrong, older RISC OSes, none to be had. 10 mutants, all caught.

## Release 0.2.59 (2026-12-24)

Covers devkit 0.2.59. Release notes: `release-notes/v0.2.59.md`. No code changed since devkit 0.2.59.

- **Assets, as delivered and tested:** devkit 0.2.59 (b703c58b…), HWVTest 0.1.28 (cc53146e…); HEVCTest 0.1.22, VCDecTest 0.3.14 and VCEncTest 0.1.8, as in v0.2.58.

## devkit 0.2.59: hwvideo 0.19, a dead program's buffers freed with the VPU it left; HWVTest 0.1.28

Asked for by EtnaRender: three programs' buffers, 29 MB each, were found left on the ARMX6. All the sizes fit HWVTest's own `-X`, which ends without closing anything, and had been run there three times that day.

- **Taking over an abandoned VPU now frees the dead program's memory too:** its firmware, stream, frame and picture buffers. `ReelHWAccel$VPUOwner` also names that program's pool handler, a piece of the RMA that belongs to it alone, so only its own areas are freed, never by name.
- **Left alone** if the VPU's bus or reset didn't finish (it might still write), or if IPU2 is still converting into them after a second. Nothing is freed for a program that used hwvideo 0.18 or older, as it didn't say which were its own.
- **When:** at the next open. What the last program left stays until then, or until a restart.
- **ARMX6 (results in dist/r113/results):** `-X` leaves 18 areas, 29,688 KB. After a second `-X` there was still one set, not two, and after a decode that closed properly none; its 400 pictures were exactly FFmpeg's.
- **Tests:** another live program's areas and an ordinary one kept, the reset not finishing, an area that won't go, an 0.18 program, the owner still there. Mutation checks.

## Release 0.2.58 (2026-12-24)

Covers devkits 0.2.53 to 0.2.58. Release notes: `release-notes/v0.2.58.md`. No code changed since devkit 0.2.58.

- **Assets, as delivered and tested:** devkit 0.2.58 (32887f99…), HWVTest 0.1.27 (0e15ce69…), HEVCTest 0.1.22 (a9f95815…); VCDecTest 0.3.14 and VCEncTest 0.1.8, as in v0.2.52.
- **riscos-ffmpeg's test build with it (24 Dec, ARMX6):** ReelEGL, 1280x720 at 50 a second drawn by the GPU: 49.9-50.0 shown with the interrupt, 45.9 without.
- **Open:** Strada at 960x540 and 50 a second.

## devkit 0.2.58: hwvideo 0.18, the ARMX6's VPU starts the next picture from its own interrupt; hevcdec 0.1.24 can keep its memory between films; vcdec 0.4.21, vcenc 0.1.11; HWVideoIPU 0.03; HWVTest 0.1.27, HEVCTest 0.1.22

Asked for by Strada: iPlayer's 960x540 at 50 a second fell behind on the ARMX6, and the time looked like waiting.

- **It was waiting.** The VPU's own time a run (ARMX6, real footage at 50 a second): 704x396 3.6 ms, 960x540 6.9, 1280x720 11.4. Decoding alone: 193, 107 and 62 pictures a second. With the GC320 showing each picture to 1248x702 and each show waited for: 76, 53 and 40. (Strada's log had 21 to 37 ms a run: the time until the program next called.)
- **HWVideoIPU 0.03 starts the next run from the VPU's interrupt,** while a picture buffer is free and the next access unit is whole in the ring. hwvideo queues them; the results wait for the program's next receive. Nothing in the interface changed. Without the module (or with 0.02, or `ReelHWAccel$CODAInterrupt` set to 0) the program's calls start each run, as before. The module still serves programs built with older hwvideos.
- **A player of 50 pictures a second** (`hwvtest -R`, ARMX6), pictures not there when due, of 400:

  | | with the interrupt | without |
  |---|---|---|
  | 960x540, a look every 20 ms | 0 | 1 |
  | 960x540, every 40 ms | 28 (at most 1 behind) | 204 (4 behind) |
  | 1280x720, every 20 ms | 0, 0 and 6 in three runs (at most 1 behind) | 385 (95 behind: 40 a second) |

- **The closing line** now has the VPU's real time, the time from each run's end until the program saw it, and how many runs the interrupt started. It also counts the runs that decoded nothing.
- **An abandoned VPU is taken over.** hwvideo notes which task started the firmware (`ReelHWAccel$VPUOwner`). If that task has gone without closing (a crash), the next `hwvideo_open` stops the firmware and starts again; it was refused until a power cycle. A VPU whose owner is still running, or not known (an older hwvideo, or not a Wimp task), is still refused with "already running". The module forgets the dead program's run first, so that nothing of it is started on the new firmware.
- **Closing from a worker core, in every library:** the close is put off to core 0, and the caller's log handle may be freed before then. The log callback is now cleared first (hwvideo and its backends, vcdec, vcenc, hevcdec), also for frames held past the close and at the exit. Before, a program could crash at its exit and leave the VPU running.
- **hevcdec 0.1.24, `hevcdec_keep_buffers`:** a program may keep a closed decoder's memory for the next film; off unless it asks. Pi 4, the second film of a size, open and frames together: 4K 4.9 s to 0.10 s (0.03 with `no_clear_frames`), 4K 10-bit 6.2 s to 0.12 s, 1080p 1.2 s to 0.02 s. Every picture still exactly FFmpeg's, and nothing left behind once it's given back.
- **h264_reelhw (patch 0004)** takes a waiting packet at each call, even when a picture is ready, so a player that keeps packets ahead has them in the decoder, where the VPU's interrupt can start them.
- **HWVTest 0.1.27:** `-R F,C` (a player of F pictures a second that looks in every C centiseconds), `-X n` (ends without closing anything after n pictures). **HEVCTest 0.1.22:** `-k MB`.
- **ARMX6 (results in dist/r111/results):** 960x540 and 1080p by the interrupt, and five sizes in one stream (plain, three held, skipping toggled): every picture exactly FFmpeg's. No interrupt lost or unexpected in 9,925. A stream that changes from 704x396 to 960x540: 828 of 998 runs started by it, so it goes on after a change. (The interrupt starts nothing while the last pictures before a change, or before the end, come out: with a change every 40 pictures, all of them already sent, that's the whole stream.)
- **Tests:** the whole coda suite is run twice, the second time with the module's own code taking interrupts from the fake VPU at any moment, plus the program away, closing then, a lost interrupt, and dead, live and unknown owners. Mutation checks on the new code.

## devkit 0.2.57: hwvideo 0.17, the ARMX6's VPU and a stream whose size changes; HWVTest 0.1.26

- **Fixed: a picture size that changes part way (ARMX6).** The VPU was given its frames once, for the first SPS. When a stream went on at another size in the same decoder (iPlayer raising its quality in Strada: 384x216, then larger), the VPU decoded the new pictures into the old size's frames: green, torn pictures, and a bigger picture was written **past the ends of the frame buffers, over whatever physical memory came next**. That could stop or crash anything on the machine.
- **Now** `coda_send` reads each SPS (profile, level, size, cropping, reference frames; not its VUI). If it differs from the sequence's, the pictures before it are drained as at the end of a stream, then a new sequence is started with frames of the new size. Until then the send says HWVIDEO_AGAIN, as when the input is full, and so does `hwvideo_send_eos`: h264_reelhw needs no change. Picture buffers grow as they're next used, and frames the program holds stay as they are.
- **A stream larger than the size given to `hwvideo_open`** is decoded too (up to 1920x1088); it was refused.
- The VideoCore and V4L2 backends already followed size changes.
- **HWVTest 0.1.26:** `clips.sizes`, five sizes in one stream.
- **ARMX6 (results in dist/r110/results):** a stream of 220 pictures, 384x216 to 960x540, 704x396, 384x216, 1280x720 and 384x216, opened at the smallest: every picture exactly FFmpeg's, plain, with three held, with little queued, with skipping toggled and in three decoders in turn. A change costs 0-10 cs for the new frames, 0 once their memory is kept. 1080p, 640x360 and 426x240 still exact.
- **Tests:** size up, down, with frames held, with runs waiting for stream, skipping, slow runs; more references; only the VUI different; a seek in the middle of a change; too big a change. Six of them decode into the wrong frames without the fix. Mutation checks on the new code.

## IPUProbe 0.04: the ARMX6's display side, read only (22 Dec 2026)

- **`ipuprobe -d`** (`-w SECS` then watches IPU1 and says each change): the interface each IPU drives, the display processor's planes, key and conversion, and the IDMAC channels behind them. Asked for by EtnaRender, with the owner's yes to reading IPU1. No register is written (`tools/ipuprobe/ipudisp.c` has no write in it).
- **Found on the ARMX6 (1920x1200):** IPU1 drives the desktop through its DP and DI0: channel 23, 32bpp, one buffer at physical &10000000, never flipped. **The DP's foreground plane is the hardware mouse pointer** (channel 27, 32x32, alpha per pixel): its position followed the pointer each time it was moved. So there's no spare plane for a video overlay. IPU2 is idle.
- **Corrected:** the DP registers were read from the SRM's shadow (&340000), which IMXVideo never writes and holds junk; the live ones are at &218000. 0.01-0.03's DP_COM_CONF line (plane on or off) was that junk, and named the wrong bit for global alpha.

## devkit 0.2.56: hwvideo 0.16, the ARMX6's VPU decodes while a picture is shown; HWVTest 0.1.25

- **`coda_receive` starts the next decode before it gives a picture.** It used to start only at the next receive, so the VPU stood idle for as long as the program took to show each picture. No call or structure changed. With every other picture buffer held it still waits for one.
- **ARMX6, 1080p to 1440x810, unread, 0.15 and 0.16 alternated twice (results in dist/r108/results), pictures a second:** by the GPU 12.5 -> 15.3-15.4; by IPU2 12.8-12.9 -> 14.7; by the ARM 7.1-7.2 -> 8.1. The VPU's idle time went from 280-450 cs to 0-1. Each show takes longer (the GPU's 31 -> 45 ms, IPU2's 28 -> 33, the ARM's 75 -> 93), as they share the memory with the VPU. Checked runs (shown, skipping toggled, three held, 360p): every picture exactly FFmpeg's, with its own pts.
- **HWVTest 0.1.25:** `-P` says how much of each show was in the call and how much was waiting.
- **A correction to devkit 0.2.52's note:** the 40 ms or so of the GPU way was called "the present's own". It is spent after the call returns (0.1-0.2 ms in it), until RISC3D's fence passes; EtnaRender 0.32 times the GC320's work at 2.9 ms. Where the rest goes isn't known yet.
- **Test:** the next run under way as each picture is given, except with every buffer held; it fails without the change.

## devkit 0.2.55: hevcdec 0.1.23, vcdec 0.4.20, hwvideo 0.15: smaller per-picture costs from the code review

From the owner's code review ("please" to the cheap fixes, and to the measured ones after timing):
- **hevcdec 0.1.23, `hevcdec_conv.c`:** where a column's piece starts is worked out once a column, not once a row, and every division is by a constant. The 10-bit width (96 or 48) was a variable, so each row called the library's `__divsi3`/`__modsi3`; GCC now multiplies by the reciprocal (96, 48) or shifts (128, 64), with no library division left (the owner's point). Pi 4 (HEVCTest 0.1.21 `-K`, old and new alternated, results in dist/r107/results): **halved 4K 7.66 → 6.66 ms (8-bit), 12.66 → 11.33 ms (10-bit)**, Reel's 4K route; 1:1 the same within the timer's 0.33 ms; every picture still exactly FFmpeg's.
- **hevcdec 0.1.23, RISC OS on Linux:** `hevcdec_lx_poll` (called between conversion columns) asks the driver for finished slices or pictures only while some are out: no syscalls for nothing.
- **vcdec 0.4.20:** `vcdec_check_stream` (every packet) stops at the first slice; `copy_neon` takes any alignment (VLD1.8/VST1.8 need none: unaligned rows were copied a byte at a time) and copies 16 bytes at a time after the 64-byte blocks.
- **hwvideo 0.15:** `hwvideo_receive` keeps a spare frame structure from an empty poll instead of a calloc/free each time; `ReelHWAccel$CODASkipBits` read at the open, `ReelHWAccel$Show` once a second, not every picture; the ARM's show reads a cacheable I420 frame in place, keeps its column table, and has no byte-order test in the pixel loop.
- **core0.h:** the drain's emptiness check and the deferring push use relaxed loads (the exchange orders what's read); only r0 set before MWC_CurrentCore.
- **Tried and dropped:** caching IPU2's destination physical address (checking three pages instead of walking ~2,000): no difference on the ARMX6 (1440x810 onto the screen 28.6 vs 29.5 ms, the buffered way 71.5 vs 71.8 ms), so not kept. **Not done:** batching coda's register writes (~55 SVC entries a picture, about 0.1 ms against a 20 ms VPU run).
- HEVCTest 0.1.21, HWVTest 0.1.24 (versions only). Mutation checks on the new code.

## devkit 0.2.54: the FFmpeg wrappers wait more kindly (patches 0001, 0003, 0004)

From a review of the FFmpeg wrappers (the owner: "do them"):
- **h264_reelhw, h264_vchiq and h264_encvchiq:** when nothing moved (the hardware's input full and no picture or packet ready, or the end being drained), the receive loop calls `sched_yield()` before trying again, so the program's other threads on that core get a turn (UnixLib's threads take turns on core 0). It isn't a sleep, so it adds no delay when they have nothing to do. Returning EAGAIN instead stays impossible (FFmpeg 5.1 loses a buffered packet at the end).
- **h264_reelhw and h264_vchiq:** a keyframe given the stream's SPS/PPS in front (an MP4's avcC) is joined once and kept while the decoder's input is full, not scanned and copied again on every retry; `has_sps` stops at the first slice (an access unit's SPS comes before it), instead of looking through the whole picture.
- No library changed; the devkit's patches are regenerated. FFmpeg host tests (decoders and encoder) pass.

## devkit 0.2.53: `hwvideo_frame_show`'s GPU way on the Pi 4 (V3DRender's NV12 present); hwvideo 0.14, vcdec 0.4.19, HWVTest 0.1.23

- **The GPU way takes the VideoCore's frames too:** any frame `hwvideo_frame_buffer` describes as I420 or NV12 (vcdec's held pictures in its pools as well as coda's). On the Pi 4 V3DRender 0.64 presents NV12 only, so open with `config.layout = HWVIDEO_LAYOUT_NV12` (h264_reelhw `-nv12 1`); I420 frames there fall to the ARM, saying why. The Pi's HEVC (SAND) waits for V3DRender's layout 10.
- **Imports:** cacheable buffers (the VideoCore's pools) are imported with NO_CPU_WRITES only; uncached (the ARMX6's) with all three flags as before.
- **vcdec 0.4.19:** `vcdec_set_pool_freeing(fn)`: called with an output pool's address just before it's freed, so hwvideo lets the GPU's import go first.
- **NV12 pictures not a multiple of 16 wide go to the ARM** for now: V3DRender 0.64 showed the 426x240 clip wrong (mean 123 out); asked of V3DRender. `ReelHWAccel$GPUAnyWidth` (set to anything) lets them through, for trying a fix.
- **HWVTest 0.1.23:** `-P` opens with 6 out buffers (the shown picture is held until the next is on the screen; without them the VideoCore refused the second receive).
- **Pi 4 (native 5.31, TestAgent, 21 Dec; RISC3D 0.19, V3DRender 0.64; `SDFS::ePic.$.Test.HWVT21`, results in dist/r105/results):** with `-N`, every picture by the GPU and within rounding of FFmpeg's. 1080p to 1440x810 **7.6 ms** from the call to on the screen (two rectangles 7.8), to 1920x1080 12.6, to 1280x720 12.6 (polling the same, 12.2); 640x360 to 1280x720 3.0 ms. I420 frames: the ARM, 22.6 ms for 1080p to 1440x810, the why said.
- **Tests:** hwvideo_test with a fake V3DRender (NV12 only) through swi_hook: an NV12 held picture shown by the GPU (format, UV plane, pitches, import flags 2), imports let go when the decoder closes, RISC3D closed; I420 on the Pi to the ARM. coda_test: cached coda frames imported with flags 2. 4 mutants, all caught.

## Release 0.2.52 (2026-12-21)

Covers devkit 0.2.52: `hwvideo_frame_show` (the GPU, IPU2 or the ARM, whichever is best), `hwvideo_show_wait`. Release notes: `release-notes/v0.2.52.md`.

- **Assets, as delivered and tested:**
  - devkit 0.2.52 (14b959d7…);
  - HWVTest 0.1.22 (0f2bcb1a…);
  - VCDecTest 0.3.14 (b630e610…);
  - VCEncTest 0.1.8 and HEVCTest 0.1.20, as in v0.2.48.
- **Open:** the GPU way's time on VPU buffers (asked of EtnaRender); the Pi's and ROL's ways.

## devkit 0.2.52: `hwvideo_frame_show`, the best way onto the screen; hwvideo 0.13, HWVTest 0.1.22

The owner asked (through EtnaRender's handoff of 21 Dec) for Reel's faster path: one call, and whichever way is best and available is used.

- **`hwvideo_frame_show(f, rects, n, scaled_w, scaled_h, flags)`** (`hwvideo/show.c`): the screen rectangles (a Wimp redraw's, in screen pixels) and the picture's scaled size; hwvideo picks the way and `hwvideo_show_way()` says which, `hwvideo_show_why()` why a better one wasn't used:
  1. **the GPU** through RISC3D's YUV present (RISC3D_Open once; each picture buffer imported once with flags 7, keyed by `hwvideo_buffer`'s base and id, let go before coda frees its memory; present with SCALE, BILINEAR, FENCE, BT709). Refusals (ENODEV: the 2D core off or taken) fall through and the GPU is asked again every 2 s. The ARMX6's frames for now.
  2. **IPU2** on a 32bpp TBGR screen: one whole rectangle straight onto the screen (not waited for); otherwise into hwvideo's own memory (waited for, once a picture) and the rectangles copied.
  3. **the ARM**, nearest pixel, BT.601/709, video or full range, either 32bpp order.
- `hwvideo_show_done(f)` never waits; a frame given back before it says 1 waits up to 0.2 s first. `ReelHWAccel$Show` `ipu`/`cpu` leaves ways out. `hwvideo_close_all` (and exit) let the imports go and close RISC3D. Core 0 only.
- No structure changed shape: programs built against 0.2.51 link unchanged.
- `hwvideo_show_wait(f, cs)`: as `hwvideo_show_done`, sleeping in RISC3D_Wait (or IPU2's wait) up to cs centiseconds.
- **ARMX6 (TestAgent2, 21 Dec; `SCSI::HardDisc4.$.Test.HWVTest`, results in dist/r103/results):** every way works and every picture decoded is FFmpeg's.
  - **GPU** (EtnaRender 0.30, the setting on for the run): every picture of hd, odd and small by the GPU, onto the screen. From the call to on the screen, 1080p to 1440x810 41.6–42.8 ms (two rectangles 62 ms), to 1920x1080 50 ms, to 1280x720 39 ms; 640x360 to 1280x720 18 ms; 426x240 1:1 1 ms. The same with `hwvideo_show_wait` as with polling, so the time is the present's own on these VPU buffers, well above EtnaRender kit 32's 6–10 ms for its own buffers: asked of EtnaRender.
  - **IPU2** (the setting off: "the GPU doesn't show I420" said): 1080p to 1440x810 straight onto the screen 31 ms; two rectangles (converted, waited for, copied) 58 ms.
  - **ARM**: 1080p to 1440x810 94 ms, within 1 of floating point.
- **HWVTest 0.1.22:** `-P WxH` shows every picture at (64, 64) as a player would, timed to on the screen, ways counted, the first compared with the ARM's conversion; `-U` two rectangles; `-Q` polls instead of waiting; Show Obey file → ResultShow.
- **Tests:** a fake RISC3D (caps, import, release, a present that paints the screen from the imported memory as the block says, fences after polls) and a fake screen in coda_test: the GPU way (two rectangles scaled, one import, done after its fence, a frame given back mid-present waited for, imports kept per buffer), the 2D core taken (IPU2, asked again after 2 s), full range not taken, IPU2 copied and onto the screen, a redraw not converted again, the ARM (BT.709, full range, RGB order, by the variable), clipping, 16bpp, bad calls, a worker core, imports released before the memory goes and RISC3D closed; HWVTest -P -U on the fake by the GPU and by the ARM.

## Release 0.2.51 (2026-12-21)

Covers devkits 0.2.49–0.2.51: the decoders' pictures for the GPU, NV12 from the VideoCore, h264_reelhw's `nv12`, and vcdec 0.4.18's fix for decoders opened bigger than the stream. Release notes: `release-notes/v0.2.51.md`.

- **Assets, as delivered and tested:**
  - devkit 0.2.51 (fc44ee79…);
  - HWVTest 0.1.21 (bc9ef9e8…);
  - VCDecTest 0.3.14 (b630e610…);
  - VCEncTest 0.1.8 and HEVCTest 0.1.20, as in v0.2.48.
- **Not yet tried:** V3DRender's kit with a real VideoCore NV12 frame (HWVTest `-N -B` is ready for it), and h264_reelhw's `nv12` inside FFmpeg on a Pi.

## devkit 0.2.51 (r101): h264_reelhw's `nv12` option; hwvideo 0.12

- **Asked by riscos-ffmpeg** (`FFmpeg/handoffs/2026-12-21-ffmpeg-to-reelhwaccel-0.2.50-taken-nv12-option-yes.md`): a private `nv12` option in 0004, for the Pi 4's GPU route (V3DRender's TFU reads NV12).
- **h264_reelhw `nv12`** (bool, 0 by default):
  - when set, hwvideo is opened with `layout = HWVIDEO_LAYOUT_NV12`;
  - frames come out as `AV_PIX_FMT_NV12` where the backend gave NV12 (the VideoCore), and as `yuv420p` where it didn't (the ARMX6's VPU);
  - each frame's format follows its own layout, so a frame is never described as the wrong one;
  - with `zero_copy` (the default), `data[0]` and `data[1]` are the decoder's own buffer (from `hwvideo_frame_buffer`); with `zero_copy 0`, the rows are copied into an ordinary NV12 frame;
  - the open line says ", NV12", or "(nv12: this decoder gives YUV420P)";
  - `pix_fmts` lists NV12 too.
- **hwvideo 0.12:** `hwvideo_frame_find` also finds the VideoCore's frames (held, not yet released), so `hwvideo_frame_find(avframe->data[0])` gives the frame for `hwvideo_frame_buffer` on the Pi, as on the ARMX6. `hwvideo_frame_to_rgb_start` still takes only the ARMX6's frames.
- **Tests:**
  - vchiq_test (h264_reelhw) decodes with `nv12` 1, in place and copied. Every frame must be NV12 with the fake's values in Y and the interleaved UV; in place, every frame must come from the pool and be found by `hwvideo_frame_find`.
  - Three mutants, all caught: the option ignored, UV taken from Y's offset, and the VideoCore's frames left out of the find list.
  - The first mutant also showed a frame described with the wrong format could crash, hence each frame's own format.
- Patches 0001–0003 and the HWVideoIPU module are unchanged; 0004 is regenerated.

## devkit 0.2.50 (r100): vcdec 0.4.18, opened at a bigger size than the stream's; VCDecTest 0.3.14

- **The cause of 0.2.49's "1088 oddity", found on the Pi 4.** The VideoCore gave no pictures when vcdec was opened at a size bigger than the stream's but the same once rounded up to the decoder's 16 lines:
  - 1920×1088 or 1920×1084 for a 1080p stream;
  - 640×368 for 360p.

  Its format change then carries a crop (1080) different from the one the output port was set to (the open size), with the same buffer size. vcdec took that as "nothing to set up again" and only noted the crop. On the Pi 4 the decoder waits for the port to be set again first. Sizes that round to a different height (1072, 720, or a different width) already went through the full set-up, so they worked.
- **vcdec 0.4.18:** a format change whose crop differs from the port's is handled as a new format: the port is disabled, set, enabled, and the buffers are given back. That's one more set-up, a few centiseconds, and only when the open size wasn't the stream's own.
- **Who was affected:** a program that opens vcdec with a rounded-up or guessed size. FFmpeg's `h264_vchiq` and `h264_reelhw` pass the stream's own size, so Reel wasn't. HWVTest 0.1.21 was, without a checksum file; it now takes 1080 by default.
- **VCDecTest 0.3.14:** `-y WxH` opens the decoder at that size instead of the MP4's.
- **On the Pi 4 (native):**
  - before the fix: 1080p opened at 1920×1088 (also with `-I`, `-D`, `-I -D`, `-W`) and at 1920×1084, and 360p at 640×368, gave no pictures; 1080, 1072 and 1280×720 were fine;
  - with it: all ten runs decode every picture within rounding of FFmpeg's.
  - Results in `dist/r99/results`.
- **The fake** does as the Pi: a format change to a crop the output port wasn't set to waits until the port is set again. The new vcdec_test case opens 70×42 for a 70×38 stream. The mutant that ignores the crop is caught.

## devkit 0.2.49 (r99): the Pi's frames for the GPU. hwvideo 0.11, vcdec 0.4.17 (NV12), hevcdec 0.1.22, HWVTest 0.1.21

- **Why:** the owner's go (21 Dec) for the GPU YUV design. V3DRender 0.64 presents NV12 on the Pi 4 through the TFU, which can't read I420, and asked which layouts our Pi frames use. EtnaRender's kit 29 has already proved the ARMX6's route with real VPU frames.
- **vcdec 0.4.17:**
  - `VCDEC_OUT_NV12` (16384): the VideoCore writes NV12 (MMAL's `NV12`: Y, then the UV rows at the same pitch). `vcdec_receive_hold` then gives Y and UV as planes 0 and 1, plane 2 NULL, and flags the picture `VCDEC_PIC_NV12`. `vcdec_receive` still gives I420 (the UV rows copied out, then split).
  - The encoding is kept as asked across format changes.
  - `vcdec_hold_buffer(hold, &b)`: a held picture's whole buffer (base, size in whole pages, physical address, id, cached). Pools only; PCI memory is `VCDEC_UNSUPPORTED`.
- **hevcdec 0.1.22:** `hevcdec_frame_buffer(f, &b)`: a frame's buffer (base, whole pages, physical address, id, cached), and its SAND geometry (column stride, where UV starts in a column, 10-bit or not). Native RISC OS only; under ROL it's `HEVCDEC_UNSUPPORTED` (see hevcdec_frame_export).
- **hwvideo 0.11:**
  - `hwvideo_config.layout`: `HWVIDEO_LAYOUT_NV12` asks for NV12 frames where the backend can (`HWVIDEO_FEAT_NV12`: vcdec). Frames say what they are in `info.layout`. The conversions take NV12 as before.
  - `hwvideo_frame_buffer` answers for vcdec's frames (I420 or NV12) and hevcdec's (SAND128/SAND30: `stride[0]` the column stride, `offset[1]` UV's start in a column, `x`/`y` the window), as well as coda's.
  - `hwvideo_buffer` gained `layout`, `x` and `y`, and `hwvideo_config` gained `layout`: **rebuild against the new header.**
- **HWVTest 0.1.21:**
  - `-N` asks for NV12;
  - `-B` works on the Pi, and the hold file says the layout;
  - fixed: an end of stream refused while the VideoCore's input is full is tried again (0.1.20 stopped there, so small clips failed on a Pi);
  - the size, when no checksums give it, is taken as 1920×1080, not 1088. Opened at 1088, the VideoCore gave nothing for the 1080p clip on the Pi 4. Programs pass the stream's own size (FFmpeg's 1080), so they're not affected, but it's noted for vcdec.
- **On the Pi 4 (native RISC OS, 21 Dec):**
  - small, odd and hd were all within rounding of FFmpeg's, as I420 and as NV12;
  - hd 1080p checked at 58.1 (I420) and 58.5 (NV12) a second; unread at 92.5 either way;
  - held frames were NV12 too.
  - `-B -N`: 1080p NV12 in a 3,133,440-byte cacheable pool, physical &02847000, Y stride 1920, UV at +2,088,960 (stride 1920). 426×240: Y stride 448, UV at +107,520.
- **Tests:**
  - the VideoCore fake writes NV12 when its output port is set to it;
  - vcdec_test: whole decodes in NV12 copied out as I420, held NV12 pictures checked plane by plane, `vcdec_hold_buffer` cached and uncached, ids differing;
  - hwvideo_test: NV12 frames through hwvideo, a vcdec frame's buffer matching its planes, an HEVC frame's SAND buffer;
  - hevcdec_test: `hevcdec_frame_buffer` against the fake block's frame geometry.
  - 11 mutants, all caught.
- **Not run on the HEVC block:** hevcdec's buffer values are the ones the block itself is given.

## HWVTest 0.1.20 (r98): a VPU picture held for a GPU driver's test kit

- **Why:** the owner gave the go (21 Dec) for the GPU YUV video design agreed by RISC3D, EtnaRender, riscos-mesa and V3DRender. EtnaRender's first 2D kit wants a real VPU buffer to import and present, and ReelHWAccel offered one.
- **`hwvtest -B file clip [crc]`:**
  - decodes the first picture and keeps it in the VPU's own buffer;
  - writes `file`: where the buffer is (`hwvideo_frame_buffer`), as "name value" lines: layout, width, height, base, size, phys, id, cached, and each plane's offset and stride;
  - writes `file_yuv`: the picture as plain I420, to compare a GPU conversion against;
  - holds the picture until `file` is deleted, or for `HWVTest$HoldSecs` (default 600 s).
  - The ARMX6 only for now: other frames don't say where their buffer is.
- **On the ARMX6:**
  - 1080p: base &5DB64000, 3,133,440 bytes, physical &15000000, not cacheable; Y stride 1920, U at +2,088,960, V at +2,611,200 (strides 960);
  - 360p: 356,352 bytes;
  - both pictures exactly FFmpeg's;
  - deleting the file gave the picture back at once (591 cs into a 60 s hold).
- **Tests:** coda_test runs `-B` on the fake, checking the file against the fake's own buffer and the I420 file against the picture. 3 mutants, all caught. The libraries are unchanged (devkit 0.2.48).

## Release 0.2.48 (2026-12-20)

GitHub main had devkit 0.2.48 (the core 0 check) before v0.2.47 was published, so both are released: v0.2.47 on 00d1c12, for riscos-ffmpeg's `.riscos-deps` (Reel 0.1.33 and FFmpeg 5.1.10-riscos26 are built on devkit 0.2.47), and v0.2.48, the latest. Release notes: `release-notes/v0.2.48.md`.

- **Assets:** devkit 0.2.48 (ab0f04e2…), and the test programs as delivered and tested for v0.2.47 (HWVTest 0.1.19, VCDecTest 0.3.13, VCEncTest 0.1.8, HEVCTest 0.1.20), unchanged.
- **Not yet run on hardware with MWC.** On core 0 the libraries behave as 0.2.47's; the host tests check the worker path.

## devkit 0.2.48: core 0 only, said and checked (hwvideo 0.10, vcdec 0.4.16, vcenc 0.1.10, hevcdec 0.1.21)

- **Why:** Strada (19 Dec) ran Reel's decoder thread on an MWC worker core and it faulted. The libraries reach the hardware in SVC mode (OS_EnterOS), and on a worker MWC forwards OS_EnterOS to core 0 like any other SWI, so the worker stays in user mode and the access faults. Moving them to workers would gain little: the hardware does the work, and their calls cost well under 1% of core 0. So they stay core 0's, and now say so instead of faulting.
- **`common/core0.h`:** each entry point that would touch the hardware first asks MWC which core it's on (`MWC_CurrentCore`, MWC's interface level 9, looked up by name once; answered on the worker itself, so cheap). Without MWC, or with an MWC too old to have it, every call is taken to be on core 0, as before.
- **On a worker, refused:** the library's EINVAL (hevcdec: HEVCDEC_ERROR; NULL from `hevcdec_frame_new`, `hwvideo_rgb_alloc` and `hwvideo_rgb_pollword`), the error saying "called on an MWC worker core: the hardware decoders must be called on core 0". The decoder carries on.
  - hwvideo: probe, open, send, send_eos, flush, drop_before, skip, receive; frame_done, frame_prepare and the conversions of an hevcdec frame not yet prepared; frame_to_rgb_start, rgb_poll, rgb_alloc, rgb_pollword.
  - vcdec: open, poll, send, send_eos, peek, receive, receive_hold, flush, copy_benchmark.
  - vcenc: open, poll, send, send_eos, receive.
  - hevcdec: open, frame_new, decode, frame_wait, finish, frame_done, frame_prepare, frame_export, and the conversions that aren't `_only`.
- **On a worker, done later on core 0:** giving things back is accepted and done at the library's next call on core 0, or at its close_all (and so at exit). That's `hwvideo_frame_release`, `hwvideo_close`, `hwvideo_close_all`, `hwvideo_rgb_stop`, `hwvideo_rgb_free`, `vcdec_release`, `vcdec_close`, `vcdec_close_all`, `vcenc_close`, `vcenc_close_all`, `hevcdec_frame_free`, `hevcdec_close` and `hevcdec_close_all`. So an FFmpeg frame freed on a worker (its buffer's free callback) is fine.
- **Anywhere, as before:** reading a received frame's memory (`hwvideo_frame_planes`, `frame_find`, `frame_buffer`, the conversions of a vcdec, coda or v4l2 frame or a prepared hevcdec one, hevcdec's `_only` conversions), and the stats and error calls.
- **The cost on the hot paths:** without MWC, nothing: the lookup fails once and is remembered, and each call after that is a compare and an atomic load. With MWC, one SWI (`MWC_CurrentCore`) a call, and no more:
  - vcdec's and vcenc's calls poll through an unchecked inner poll, so `vcdec_receive` asks once, not twice;
  - hwvideo over vcdec leaves the asking to vcdec (unless a worker left hwvideo something to do), so `hwvideo_receive` on a Pi asks once;
  - `hwvideo_rgb_poll` asks only while a conversion is under way, so a program polling it at every Wimp poll costs nothing when idle, on the ARMX6 or anywhere else;
  - frames dropped as late inside `hwvideo_receive` are given back without asking again.
  hevcdec frames through hwvideo still ask twice (hwvideo, then hevcdec), but that's once or twice a picture, not a poll.
- **Headers:** hwvideo.h, vcdec.h, vcenc.h and hwhevcdec.h say so at the top; so does the devkit's README.
- **Tests:** the fakes now behave as MWC on the hardware. The coda, VideoCore and HEVC block fakes answer `MWC_CurrentCore` (a worker when a test says so), and complain at any register access or OS_EnterOS made on a worker, as the hardware would fault. coda_test, vcdec_test, vcenc_test and hevcdec_test call every guarded entry point on a "worker" and check the refusal, that nothing reached the hardware, and that releases and closes made there are done at core 0's next call, leaving nothing behind. v4l2_test's fake has no MWC (the "no MWC" case). Each new check was mutation-tested: taking out a guard, a deferral or the drain fails it.

## Release 0.2.47 (2026-12-20)

The first GitHub release since v0.2.21. It covers everything above, from hevcdec 0.1.15 (18 Nov) to hwvideo 0.9: hwvideo and `h264_reelhw`; the ARMX6's VPU (coda) and IPU2 with the HWVideoIPU module; Linux's decoders under ROL (v4l2, and hevcdec on rpivid); and the Pi fixes in between. Release notes: `release-notes/v0.2.47.md`. The README now covers the ARMX6 (including the VPU's firmware and the Reel package's `!VPUFirmware` 1.01, now a desktop window with Accept and Decline) and ROL.

- **Assets, as delivered and tested:**
  - devkit 0.2.47 (5a8f1196…);
  - HWVTest 0.1.19 (48e37580…);
  - VCDecTest 0.3.13;
  - VCEncTest 0.1.8;
  - HEVCTest 0.1.20.
- **Asked for by riscos-ffmpeg:** FFmpeg 5.1.10-riscos26 and Reel 0.1.33 are built on devkit 0.2.47, and their `.riscos-deps` names v0.2.47.

## devkit 0.2.47 (r93): hwvideo 0.9, a frame's whole picture buffer (for EGLImages over the decoder's pictures)

- **Asked by riscos-ffmpeg** (`FFmpeg/handoffs/2026-12-18-ffmpeg-mesa-reelhwaccel-egl-yuv-image-import.md`): ReelEGL would like the GPU to sample the decoder's pictures in place, through a YUV form of riscos-mesa's `EGL_RISCOS_image_memory`, with one EGLImage per picture buffer.
- **`hwvideo_frame_buffer(f, &b)`:** gives the whole buffer a frame is in. On the ARMX6 (coda's frames) only; anything else gets `HWVIDEO_UNSUPPORTED`. The `hwvideo_buffer` has:
  - `base`, 4 KB aligned;
  - `size`, whole pages;
  - `phys`, the physical start: the pages are contiguous and locked (OS_DynamicArea 22 with PAGE_LOCK), as the VPU and IPU2 already need;
  - `cached`, 0 unless `ReelHWAccel$CODACached`;
  - each plane's `offset` from base and `stride` (I420);
  - `id`, which differs for every allocation. A buffer outlives its frames, and even the decoder when it's kept for the next one, but its memory can be given back and other memory put at the same address. So key anything made over a buffer by (base, id).
- vcdec, v4l2 and hevcdec frames: `HWVIDEO_UNSUPPORTED` for now. The ARMX6 comes first, as riscos-ffmpeg suggested.
- **Tests:** coda_test checks the buffer is page aligned and whole pages, that the planes sit at the offsets given with the strides of `hwvideo_frame_planes`, that two buffers' bases and ids differ, and that the same buffer keeps its id. hwvideo_test checks a vcdec frame is refused. Not run on the ARMX6: the values are the ones coda already gives the VPU and IPU2.

## devkit 0.2.46 (r92): HWVideoIPU 0.02 with ROOL's allocations

- **RISC OS Allocations (17 Dec 2026)** reserved HWVideoIPU as a module name and a \*command, and allocated the error block **&824450** ("HWVideoIPU module (ReelHWAccel: i.MX6 IPU2 interrupt)").
- **HWVideoIPU 0.02:** its two errors moved from the provisional &81A5C0–C1 to &824450 (no memory for the workspace) and &824451 (not an i.MX6). Nothing else changed; hwvideo (0.8) is unchanged.
- **Devkit 0.2.46:** the same libraries as 0.2.45, with HWVideoIPU 0.02. HWVTest 0.1.19 is 0.1.18 with HWVideoIPU 0.02 in its zip.

## devkit 0.2.45 (r91): hwvideo 0.8 and the HWVideoIPU module: IPU2's interrupt starts the tiles; HWVTest 0.1.18

- **Asked by riscos-ffmpeg** (Reel null-polls 7,000–14,000 times a second while IPU2 converts), and agreed by the owner.
- **HWVideoIPU** (`hwvideo/ipum/`, in the devkit's `modules/` and HWVTest's zip): a small freestanding module, built as hevchw/module (no relocations).
  - **The interrupt:** it claims IPU2's "sync" interrupt (GIC_SPI 8, ID 40, from Linux's imx6q.dtsi). It finds RISC OS's device number by claiming and enabling each candidate in turn and keeping only the one that turns on ID 40 at the GIC; nothing someone else had enabled is ever disabled. On the ARMX6 that's device 40.
  - **What the handler does:** when both channels of a tile have ended, it carries out the next tile's register writes; after the last tile it gives IPU2 up and sets a poll word.
  - **Hangs:** a ticker (10 cs) gives up a conversion whose tile hasn't ended in a second.
  - `*HWVideoIPU` shows the device number and counts.
  - Not yet allocated by ROOL: the module and command name, and the error numbers &81A5C0–C1 (provisional).
- **hwvideo 0.8:**
  - A conversion is now written out first as a list of register operations, tile by tile (`hwvideo/ipum.h`). With the module loaded (found by OS_Module 18, its magic, version and "ready"), the list is copied into the module's workspace and the module runs it. Without it, `hwvideo_rgb_poll` runs it as before.
  - `hwvideo_rgb_pollword()` gives the module's poll word (in the RMA), for Wimp_Poll with bit 22, or NULL without the module. `hwvideo_rgb_poll` says how a conversion ended and clears the word.
  - `hwvideo_rgb_stop` with the module: finished at the tile's end by the module; reset if it doesn't come.
- **On the ARMX6 (HWVTest 0.1.18, TestAgent2):**
  - The module found device 40.
  - 810 conversions ran by its interrupt (2,610 tiles, 5,217 interrupts, none unexpected, none given up). Every picture was within 4 of floating point, and every decode exactly FFmpeg's.
  - Speeds by interrupt: 1080p to 1920x1080 41.9 ms, to 1280x720 27.3 ms, to 640x360 16.8 ms. With decoding alongside, 15.6–15.7 a second, as when polled.
  - RMKill and RMLoad worked between programs, which fell back to polling while it was out. The desktop was fine throughout.
- **Tests:** the module's core is compiled into coda_test (IPUM_HOST): its interrupt is raised when the fake IPU2 ends a tile with INT_CTRL_1 letting it through, and its ticker runs every ten clock reads. Covered: conversions at 4 sizes with nothing polled (the poll word only), a hang given up by the ticker (IPU2 reset after), a stop, and a module that isn't ready. Mutants caught: finishing at one channel's end, no poll word, no timeout, the word not cleared, INT_CTRL_1 not set, or not cleared at the finish, no reset after a hang, a stop ignored. One survives: the handler not clearing the end bits itself, which the next tile's writes clear anyway.
- **HWVTest 0.1.18:** says whether the tiles were started by HWVideoIPU's interrupt or by polling. The zip has the module (RMLoad it).

## devkit 0.2.44 (r90): hwvideo 0.7.1, IPU2's tiles moved on while the program waits in the decoder; HWVTest 0.1.17

- **Asked by riscos-ffmpeg** (Reel with IPU2 at 1080p: each conversion took 70–104 ms instead of about 35, because Reel's main thread was inside h264_reelhw's receive_frame, which loops while the VPU's input is full, and nothing started the next tile). **hwvideo_send, hwvideo_receive and coda's catch-up wait now move a conversion under way on** (one register read when nothing is due). A hang seen there is kept for the program's next `hwvideo_rgb_poll`.
- **Not done: an EAGAIN-instead-of-waiting option in h264_reelhw.** Tried and dropped: in FFmpeg 5.1 a packet still in the decoder's bitstream filter is thrown away when the program sends the end (`av_bsf_send_packet(NULL)` sets EOF, and `ff_bsf_get_packet_ref` then says EOF before the packet), so a receive_frame that returns EAGAIN while it can't take the next packet loses the last picture (the host test: 47 of 48). And ffmpeg's command line treats EAGAIN from avcodec_send_packet as an error. FFmpeg's own hardware decoders (v4l2_m2m) wait too.
- **Measured on the ARMX6 (HWVTest 0.1.17 `-n -A`, TestAgent2, results in dist/r90/results):** the hd clip decoded alone 23.2 pictures a second (VPU 495 cs); with every picture converted by IPU2 alongside, **15.5–15.7 a second whatever the size** (1920x1080, 1440x810, 1280x720), the VPU now taking 705–778 cs: IPU2's memory traffic slows the VPU. IPU2 itself kept up (4–57 cs waited for it over 150 pictures). One after the other (no overlap) 13.4 a second.
- **HWVTest 0.1.17:** `-A` converts alongside decoding (the frame held, nothing polled until the next picture, as a player), and `-g` now also works with `-n`.
- coda_test: receive alone runs all four tiles of a 1080p conversion; a hang seen in receive is said at the next poll, once; HWVTest `-g` and `-g -A` on the fake. Mutants (no tick in send/receive, the hang not kept) caught.

## devkit 0.2.43 (r89): hwvideo 0.7, frames to RGB on the ARMX6's IPU2; HWVTest 0.1.15

- **`hwvideo_frame_to_rgb_start`** (with `hwvideo_rgb_poll`, `_stop`, `_error`, `_alloc`, `_free`; `HWVIDEO_FEAT_RGB` on coda): a coda frame converted to 32bpp RGB (bytes R, G, B, T: the ARMX6 desktop's "TBGR") and scaled by IPU2's Image Converter while the ARM does something else. BT.601 or BT.709, video or full range; into the screen or any physically contiguous memory (`hwvideo_rgb_alloc`); widths in 8s, heights in 2s, at most 4:1 smaller. Anything it can't take says why (HWVIDEO_UNSUPPORTED): convert in software instead.
  - **Tiles as Linux's ipu-image-convert:** one downsizing for the picture, seams searched from the far edge where the sampling lands nearest a 16-pixel input column, each tile's own resizer step ("closest" but for the last), widths rounded up to 8 both sides. HWVTest's reference follows the tiles' own sampling and the downsizer's averaging: **every size within 4 of floating point** on the ARMX6.
  - **A tile is done when both its channels have ended** (as Linux): starting the next one when only the write had ended stalled the IC when shrinking (1080p to 1280x720, 1024x576, 1368x768; 1600x900 now and then).
  - **IPU2 is reset (the SRC, as Linux at its start) at each program's first conversion and after any that hangs:** a hung IC otherwise stays hung for every program after (seen: IPUProbe's own check then hung too). IPU2 only; the display (IPU1) untouched throughout.
  - `hwvideo_rgb_stop` lets the tile under way finish before giving IPU2 up.
  - **`hwvideo_frame_find(plane0)`:** the coda frame whose Y is at plane0, for a program holding only planes (h264_reelhw's zero-copy AVFrames: `data[0]`).
  - **Measured (HWVTest 0.1.15, ARMX6, TestAgent2):** 1080p to 1920x1080 44 ms, 1600x900 35 ms, 1280x720 29–30 ms, 1024x576 26 ms, 960x540 16 ms; 640x360 to 1920x1080 36 ms, 1280x720 16 ms; every picture still exactly FFmpeg's.
- **HWVTest 0.1.15** `-g WxH` (every picture also converted, timed, the first three checked), `-W file` (the first one's RGB).
- **Fake IPU2** (coda_test): refuses tile widths not in 8s; once hung or stopped part way stays hung until the SRC resets it; the read ends after the write when shrinking. Mutants caught: no reset at the first conversion or after a hang, stop without waiting, waiting for the write only, widths not rounded, one step for every tile.

## devkit 0.2.42 (r88): hwvideo 0.6.1, h264_reelhw's backend `v4l2`; IPUProbe 0.03

- **Devkit 0.2.42:** libhwvideo with the v4l2 backend (RISC OS on Linux, below); h264_reelhw (patch 0004) takes `-backend v4l2`. A program linked with it decodes H.264 under ROL on whatever stateful decoder Linux has, with no change.
- **IPUProbe 0.03** `-s [-K]`: where IPU2's time goes (its clock as the CCM sets it; the light way between tiles, as Linux's; the IDMAC's burst locking; channel priority), and with `-K` the same with IPU2 at 264 MHz (its own divider only, put back after).

## IPUProbe 0.02 (not released): the i.MX6's IPU2 converting and scaling video (16 Dec)

- **`ipuprobe -c`** drives IPU2's Image Converter (post-processing task) as Linux's ipu-image-convert does: memory → IC → memory, NV12 in (IDMAC channel 11), the IC's colour conversion and resizer, 32bpp out (channel 22) with bytes R, G, B, T (the ARMX6 desktop's "32 bpp TBGR"). Tiles of at most 1024 a side (the IC's output limit), one after another, each started when the last has finished. IPU2 only, and only if clocked and unused; IPU1 (the display) isn't touched; a tile not finished in a second is stopped. Every result is checked against a floating-point conversion (bilinear when scaled), with the columns and rows by the tiles' edges counted apart.
- **On the ARMX6 (TestAgent2, quiet):** everything right; IPU2 left as found; the display undisturbed.
  - Colours: BT.601 and BT.709, video and full range, all within 3 of the reference (full range within 1); the byte order is the desktop's (a red square: bytes 254, 1, 0, 0).
  - **No visible seams:** beside the tiles' edges the difference is the same as elsewhere (1080p 2x2 tiles: mean 1.47 against 1.23, none more than 3 out).
  - Speed, the ARM only waiting: **720p 1:1 18.2 ms (55 a second); 720p → 1080p 38.1 ms (26 a second); 1080p 1:1 41.2 ms (24 a second); 1080p → 960x540 13.5 ms (74 a second).** About 50 megapixels a second written.
  - **The ARM is left free:** copying memory at about 1 GB/s alone and the same while IPU2 converts.
- Linux's drivers/gpu/ipu-v3 (6.8, from Ubuntu's linux-source package) was the reference for the registers, the channel parameter memory, the resizer and the conversion tables; none of its code is copied.

## hwvideo 0.6.1 (not released yet): checked on the Pi 4 under ROL (bcm2835-codec); HWVTest 0.1.8

- **Checked on the owner's Pi 4 under ROL (TestAgent, 15–16 Dec; `IXFS:$.riscos.HardDisc4.Test.RHV4`).** HWVTest 0.1.7 (hwvideo 0.6): the device was found (`bcm2835-codec (/dev/video10)`) and 1080p decoded at 88 pictures a second unread, but every checked run got no pictures. Fixed and measured:
  - **No size event when the stream is the size given at the open:** bcm2835-codec sends no V4L2_EVENT_SOURCE_CHANGE then (its pictures' format is already right), and holds the stream until there are pictures to decode into. 0.6 waited for ever (1080p) or, once the driver had taken everything, took the end for an empty stream (360p). Now, once the driver has taken all that was sent, refuses more, or has the end, with no size said, the pictures are set up from G_FMT.
  - **Every size event after set-up sets the pictures up again** (0.6 skipped one with the same coded size): bcm2835-codec ends the pictures before it with an empty LAST buffer, which 0.6 then took for the end (seen with 1920x1088 given for a 1920x1080 stream).
  - Setting the pictures up at the open (as FFmpeg's v4l2_m2m does) was tried and dropped: with a size at the open other than the stream's, bcm2835-codec then sometimes never said the new size (18 of 80 runs got nothing).
  - **The Pi's VideoCore is within rounding of FFmpeg, not exact** (as vcdec on native RISC OS: a few values 1 out). HWVTest 0.1.8 takes block-mean signatures (`expected.sig`, as VCDecTest) and counts such pictures "within rounding"; for a picture that differs it names the FFmpeg picture it's within rounding of.
  - **Result (HWVTest 0.1.8, many runs):** 360p, 426x240, 1080p, 1080p holding three, 1080p fed as a player, three decoders in turn: every picture within rounding, in order. 1080p checked 41–46 pictures a second (the copy out of write-combined pictures), 88 unread; first picture 9–23 cs after the open.
  - **Open (not ours, as far as can be told):** about 2–5% of runs on the short clips lose one of the first six access units: the driver gives back every stream buffer without error, but no picture comes for it, and the pictures after it are wrong until the next keyframe. Unchanged by a barrier after the copy, by starting the pictures before the stream, by using the stream buffers in turn, and by 25-a-second timestamps. Asked of ROL (LinuxCodec drives the same device the same way).
- **Logs:** each set-up (`v4l2: pictures WxH FMT, lines of N, N buffers of N bytes (write-combined|cacheable), visible WxH at X,Y[, without a size event]`) and at close the pictures given, any the driver marked in error or empty, stream buffers back in error, set-ups, and any access unit (of the first 512) whose picture never came.
- **Fake:** bcm2835-codec's ways (no event for the open's size; the stream held until pictures are set up; a late event). Mutants: no fallback, no fallback on a refused send, and skipping same-size events all caught; the fallback taken before every buffer is back survives (it only sets up sooner).
- **HWVTest 0.1.8:** `-w file` (the first picture as I420), `expected.sig`, `-b v4l2`.

## hwvideo 0.6 (not released yet): Linux's own decoders under RISC OS on Linux (v4l2); HWVTest 0.1.7

- **The owner's aim:** under ROL, hardware decoding on whatever machine ROL runs on (Pi 4 and 5, Windows Dev Kit 2023, Pinebooks), not only the Pi 4. So hwvideo now asks Linux, not the board: each `/dev/video*` is asked what it is (QUERYCAP: a memory-to-memory device) and what it takes (ENUM_FMT: H.264 or HEVC on its OUTPUT side, I420 or NV12 on its CAPTURE side).
- **New backend `v4l2`** (`hwvideo/v4l2dec.c`, `HWVIDEO_BACKEND_V4L2`): any V4L2 *stateful* decoder (one that parses the stream itself), through ROL's IXSupport_LinuxSyscall, single- or multi-planar, as Linux's decoder interface (dev-decoder.rst) and ROL's own LinuxCodec module do it. That covers the Pi 3/4's bcm2835-codec (H.264) and Qualcomm's venus/iris (a Windows Dev Kit 2023: H.264 and HEVC), and MediaTek's and Amlogic's. It is tried first for H.264 (ROL has a VCHIQ stand-in, but vcdec's physical addresses mean nothing in a Linux process), and for HEVC after hevcdec (rpivid).
  - the size from V4L2_EVENT_SOURCE_CHANGE; I420 if the driver has it, else NV12; the visible window from G_SELECTION; the driver's minimum pictures plus what the program may hold;
  - pictures read where the driver wrote them (no copy; cacheable when the driver allows cache hints, as hevcdec's frames on ROL);
  - each access unit in one buffer (bcm2835-codec takes a buffer as a picture), or several if bigger; pts kept here, the driver given a count;
  - the end by DECODER_CMD STOP (or an empty buffer on drivers without it), the last picture marked LAST, or the EOS event; a seek restarts both sides; a change of size gives the old size's pictures first, then sets up again;
  - frames held when the decoder closes, or when the size changes, keep their buffers and the device until released.
- **NV12 frames:** `hwvideo_frame_to_i420` and `_half` take them (`info.layout` says which); `hwvideo_frame_planes` stays I420 only.
- **Not here (yet):** *stateless* decoders (they need a parser's work): the Pi 5's HEVC block (hevcdec, to be widened beyond rpivid), Allwinner's cedrus and Rockchip's rkvdec/hantro (Pinebooks: H.264 would need an FFmpeg accelerator, as hevc_hwdec). The Pi 5 has no H.264 block.
- **Tests:** v4l2_test on a fake Linux whose V4L2 stateful decoder behaves as dev-decoder.rst and vb2 say (reorder, SOURCE_CHANGE, LAST then EPIPE, orphaned buffers, cache hints): the device found or why not (not ROL, no IXSupport, no devices, a camera, a stateless device, no I420/NV12, HEVC); whole decodes single- and multi-planar, I420 and NV12, cropped, with and without cache hints, ended by DECODER_CMD, an empty buffer or the EOS event alone; frames held past close; seeks (and the same size said again after one); a change of size with a frame of the old size held, with and without LAST; access units bigger than a buffer; a stalled driver; a picture in error; an empty stream; late frames dropped. 34 mutants: 32 caught; the other 2 are each other's fallback (EPIPE after LAST).
- **HWVTest 0.1.7:** `-b v4l2`; built with hwvideo 0.6.
- A LinuxCodec-module backend (ROL's own SWIs) was written first and dropped before release: LinuxCodec is H.264 and I420 only, and its stateful decoding is what `v4l2` does for every device.

## hwvideo 0.5.3 (not released yet): HEVC offered on RISC OS on Linux; IPUProbe 0.01

- **hwvideo on ROL:** the HEVCDEC backend is offered when Linux's system calls are there (hevcdec drives Linux's rpivid itself, since hevcdec 0.1.15), not only with a Pi's VCHIQ module. Before, hwvideo refused HEVC on ROL ("no VCHIQ module (not a Pi)") although hevcdec could decode it. (FFmpeg's hevc_hwdec, which calls hevcdec directly, was never affected.) hwvideo_test: ROL offers HEVC and still refuses H.264; mutant caught.
- **IPUProbe 0.01** (`tools/ipuprobe`, read only): the i.MX6's IPU clocks, IPU_CONF, IDMAC channels, IC and DP state for each IPU, and VideoOverlay_Create's answers. On the ARMX6: IMXVideo 0.28 implements no overlays (every create: "GraphicsV call failed"); IPU1 drives the screen (DP, DI0, DC, DMFC; channels 23 and 27); **IPU2 is clocked and unused**.

## hwvideo 0.5.2: a hold for more stream can't outlast a full queue (2026-12-15; devkit 0.2.41)

- **Found in ReelEGL on the ARMX6** (owner: Reel used the VPU but ReelEGL said the hardware failed and went to the ARM). ReelEGL's log (its build had hwvideo 0.5, network playback) said "No picture from coda in 5 s", 5 s after it stopped skipping ("caught up"). The close line counted 1,929,540 calls with no run "for want of stream", while 1 MB of stream was buffered.
- **Why:** a run that decodes nothing holds the decoder until more stream is sent (as Linux's `hold`). But when coda's queue was already full (64 access units, or the ring), every send was refused, so nothing cleared the hold and nothing more was decoded. Linux never meets this: its hold is lifted by buffers waiting outside the bitstream ring.
  - In ReelEGL the run that decoded nothing was most likely 0.5's mistake fixed in 0.5.1 (a skipped picture judged by the setting when the run finished, just as skipping was turned off). But any run with nothing decoded while the queue is full would do the same.
- **Now:** the hold applies only while more stream can come in (fewer than 64 access units queued and the ring less than half full).
- **Tests:** coda_test, a run with nothing decoded or shown while the queue is full: 0.5.1 stuck after 66 sent, 0 pictures; 0.5.2 decodes all 100, right. 3 mutants caught.
- **On the ARMX6 (HWVTest 0.1.6 built with 0.5.2):** 1080p with skipping toggled every 3, 10 and 1 access units, 360p toggled, and plain 1080p: every picture exact, in order, with its own pts.

## hwvideo 0.5.1: a run waiting for stream goes on when more is sent (2026-12-15; devkit 0.2.40, HWVTest 0.1.6)

- **Found by riscos-ffmpeg** (Reel mwc23, devkit 0.2.39, 720p on the ARMX6 at full speed, skipping turned on and off as it fell behind and caught up): "coda: the VPU stopped answering (PIC_RUN, PC &AFB)" after 11 s, while Reel was still sending packets.
- **Why (most likely):** hwvideo told the VPU where the stream ended (its write pointer) only when a run started. A run that wanted more than was there then waited for stream it was never told about, then timed out after a second. Linux's coda driver tells the running VPU at every buffer queued (coda_buf_queue), and sets the stream-end flag on a running run.
- **Now (coda):**
  - every send while a run is under way moves the VPU's write pointer;
  - the end of the stream reaches a run under way, and so does a flush or close (no second's wait for a run waiting for stream);
  - the one-second timeout counts from the later of the run's start and the last stream sent;
  - the catch-up wait (0.4.2) doesn't wait on a run that has read everything sent;
  - the timeout's message says how much stream was unread, how many access units were queued, and whether the run was skipping.
- **Tests (coda_test):** the fake VPU waits for stream when a run is short of it, and (if asked) a skipping run needs 2 KB more. Fed a packet at a time with skipping on, 0.5 failed exactly as in Reel ("stopped answering"); 0.5.1 decodes every picture. Also: a flush with a run waiting for stream; HWVTest `-T 3 -F 4`. 5 new mutants: 4 caught, 1 the fake can't see (its read pointer only moves at a run's end).
- **The pts while skipping is turned on and off (the "out of order" pictures in Reel):** whether a -2 was a skipped picture was judged by the skip setting when the run finished, not the one it started with. A player turning skipping on and off with runs under way could leave a skipped picture's pts queued, so every pts after it was one out. Now judged by the bits the run was started with. HWVTest 0.1.6's new pts check found it on the ARMX6: 124 of 132 pictures shown with a neighbour's pts under `-T 3`, 0 after.
- **On the ARMX6 (HWVTest 0.1.6, quiet):** 1080p with skipping toggled every 3, 10 and 1 access units, fed as a player (`-F 4`, `-F 2`): every picture shown exactly FFmpeg's, in order, with its own pts; shown + skipped = 150; no run stopped answering. 360p likewise.
  - The VPU skips less when the setting changes often: 20-39 of the 1080p clip's 59 non-reference pictures, and none of the 360p clip's when toggled, against all of them with skipping on from the start. Skipping kept on for a spell (as Reel does) is what it's for.
- **HWVTest 0.1.6:** `-T n` turns skipping on and off every n access units; `-F n` feeds as a player (n receives per access unit). With `-S` or `-T`, a first decode with nothing skipped learns each picture's pts, and every picture shown must carry its own: 0.1.5 didn't check pts.

## hwvideo 0.5: pictures skipped on the ARMX6's VPU (2026-12-15; devkit 0.2.39, HWVTest 0.1.5)

- **`hwvideo_skip(d, mode)`** (`HWVIDEO_FEAT_SKIP_NONREF`, coda): from the next run, the VPU passes over pictures without decoding them:
  - `HWVIDEO_SKIP_NONREF`: non-reference pictures (nothing refers to them, so every picture shown stays right);
  - `HWVIDEO_SKIP_NONKEY`: all but I pictures;
  - counted in `hwvideo_stats.skipped` and in a close line "coda: N pictures skipped (not decoded)".
- **How:** CMD_DEC_PIC_OPTION's skip-frame bits 3-4 (Linux's `CODA_SKIP_FRAME_MODE`), with NXP's imx-lib values: 2 non-reference, 1 all but I. A skipped picture says decoded frame -2; its access unit and pts are taken off the queue only when skipping is on and the VPU has read past it. The VPU also says -2 for its last runs at the end of a stream (draining), skipping or not, and those consume nothing, as Linux treats them. `ReelHWAccel$CODASkipBits` overrides the non-reference value.
- **On the ARMX6 (HWVTest 0.1.5):** every picture shown exactly FFmpeg's, in order.
  - 1080p `-S n`: 91 shown, 59 skipped (the clip's 59 non-reference pictures). The VPU ran 502 cs for the clip, against 845 cs decoding everything.
  - 1080p `-S k`: 3 shown, 147 skipped; the VPU ran 41 cs.
  - 360p `-S n`: 39 shown, 21 skipped.
  - Decoding everything is unchanged: 150/150.
- **h264_reelhw (patch 0004):** honours `skip_frame`: NONREF and BIDIR skip non-reference pictures; NONINTRA and above skip all but I pictures. vcdec can't skip, decodes every picture as before, and says so at verbose level.
- **Also checked on the ARMX6:** hwvideo 0.4.1's firmware name through a path variable (`HWVT:vpu_fw_imx6q`), and the `Choices:` fallback with !VPUFirmware's install: 60/60 both ways.
- **Tests:** the fake VPU skips by the mode bits (nal_ref_idc 0, or not IDR), says -2 for runs at the end and, if asked, for an idle run mid-stream. coda_test covers: non-reference and all-but-I skipping with pts checked; queued then polled; off; an idle -2 run with skipping on and off; HWVTest `-S n`. The FFmpeg test runs `-skip_frame noref` on vcdec. 9 mutants caught, 1 equivalent.
- **HWVTest 0.1.5:** `-S n|k`. Each picture shown must be one of FFmpeg's, in order, and shown + skipped must be all of them. Test runs 1080p both ways.

## hwvideo 0.4.2: late pictures caught up within a receive again (2026-12-15; devkit 0.2.38)

- **Found by riscos-ffmpeg in Reel on the ARMX6** (devkit 0.2.37): once `drop_before` was set, no picture came out again for the whole file, although the VPU decoded every one.
  - Since hwvideo 0.3, a receive starts a run and returns; the VPU then runs one picture per call. Reel calls about once a picture time (733 runs in 20 s, idle between runs 35 cs), so the decoder kept pace with the clock but never gained on it. Having started 0.88 s behind, every picture was late and dropped.
  - hwvideo 0.2's receive waited for each run, so its drop loop ran pictures back to back until one was on time.
- **Now (coda):** once a picture has been dropped as late, a receive waits for the run under way and goes on to the next, until a picture is on time, or for at most 20 cs a call (then AGAIN, and the next call carries on). Once a picture is given, receive is back to not waiting.
- **Tests (coda_test):** a decoder 30 pictures behind gives the first on-time picture after 15 calls (68 without catching up).

## hwvideo 0.4.1: the firmware found where !VPUFirmware puts it (2026-12-15; devkit 0.2.37, HWVTest 0.1.4)

- **Asked for by riscos-ffmpeg** (their `!VPUFirmware`, in the Reel package, fetches NXP's firmware, shows NXP's licence and installs it in `<Choices$Write>.ReelHWAccel`):
  - with `ReelHWAccel$CODAFirmware` unset, coda uses `Choices:ReelHWAccel.vpu_fw_imx6q` if it's there;
  - the name, either way, is made whole with OS_FSControl 37 first, so a path variable such as `Choices:` works;
  - the refusal says where it looked and names `!VPUFirmware`.
- **Not on a Pi or RISC OS on Linux:** with the firmware there, coda still never looks at the i.MX6's registers when VCHIQ or NativeSupport is loaded.
- **Tests (coda_test):** no variable and nothing in Choices (refused, nothing looked at); the firmware in Choices (chosen, decodes right); a Pi and RISC OS on Linux with the file (refused, nothing looked at). 5 mutants, all caught.
- **HWVTest 0.1.4:** built with hwvideo 0.4.1; the ReadMe points at `!VPUFirmware`.

## hwvideo 0.4: the VPU kept running between decoders (2026-12-14; devkit 0.2.36, HWVTest 0.1.3)

- **Kept between decoders (coda), as Linux keeps it:**
  - The firmware is loaded at a program's first open. At close (after SEQ_END) the VPU is left running and its memory kept: firmware, stream ring, work and parameter buffers, frames, slice buffer and free picture buffers.
  - The next open checks the firmware still answers (FIRMWARE_GET says CODA960), then uses all that. If it doesn't answer (the VPU was reset meanwhile), the firmware is loaded again.
  - Frames and picture buffers are reused when big enough (the smallest that fits). Ones too small are given back.
  - A seek (flush) reuses the frames too, rather than freeing and allocating them again.
  - `hwvideo_close_all` and the program's exit stop the VPU and give everything back, including frames still held after their decoder closed.
  - Nothing is kept after the VPU stopped answering (it may still be writing).
  - `ReelHWAccel$CODAKeep` set to `0`: stopped and given back at every close, as before.
  - The log says how long an open took, whether the firmware was still running, and how many frames were reused.
- **hwvideo 0.3.1 (not released alone):** the close line says where a decode's time went: runs, the VPU running, idle between runs, runs not started for want of stream, and with every picture buffer held.
  - On the ARMX6 at 1080p, decoding alone: 642 cs overall, the VPU running 487 cs, idle between runs 1 cs (the VPU is the limit). Checked: the VPU running 489 cs, idle between runs 780 cs (the program converting and checking).
- **Tests (coda_test):** after each case the program's kept state is given back (`hwvideo_close_all`) before the fake is checked clean.
  - New cases: a second decoder (nothing loaded again, no new memory); a larger stream next (new frames, the small ones given back); a smaller one (the larger reused); a seek reusing the frames; the VPU reset meanwhile (loaded again); `CODAKeep` 0; a hang (nothing kept); HWVTest `-r 3`.
  - 10 new mutants: 9 caught, 1 equivalent (a reused buffer reporting its whole size).
- **On the ARMX6 (HWVTest 0.1.3, 1080p, three decoders in turn, 30 pictures each; ReelEGL and TubeSearch running):** every picture exactly as FFmpeg's in every round.
  - First decoder: opened in 240 cs, frames ready in 248 cs, first picture at 514 cs.
  - Second and third: opened in 0 cs, the 6 frames reused (0 cs), first picture at 43-44 cs.
  - With `CODAKeep` 0, every decoder as the first: first picture at 475-489 cs.
- **HWVTest 0.1.3:** `-r n` runs n decoders in turn and says, each round, how long the open took and the time to the first picture. Test runs 1080p `-r 3` with and without `CODAKeep` (instead of the cached comparison, settled in 0.3).

## hwvideo 0.3: the VPU runs while the program works; cached frames (2026-12-14; devkit 0.2.35, HWVTest 0.1.1)

- **Runs that don't wait (coda):**
  - `hwvideo_receive` starts a PIC_RUN and returns AGAIN. A later call collects it once the busy flag has dropped, or says the VPU stopped answering after 1 s.
  - So the VPU decodes while the program converts or shows the last frame, as hevcdec's pipelined mode does. Before, each call waited for its run.
  - SEQ_INIT, SET_FRAME_BUF and SEQ_END still wait (they're rare). A flush or close first waits for a run under way.
- **Cached picture buffers (coda), only with `ReelHWAccel$CODACached` set:**
  - The output pools are made cacheable (when the kernel's clean-and-invalidate ARMop is there), cleaned and invalidated before the rotator writes each and after.
  - **Measured on the ARMX6, it's a loss, so not the default.** 1080p decoding alone: 18.1 pictures a second cached, 23.8 not cacheable (the cache cleaning costs about 13 ms a picture). With every frame converted and checked: 10.5 a second either way.
  - Kept for trying with a player.
- **Tests (coda_test):**
  - Every command now takes three looks at the busy flag. The results appear only when it drops: reading one earlier, or starting a command over another, is a failure.
  - Cached pools have memory behind the cache, which the CPU sees only after the ARMop.
  - New cases: no ARMop (uncached, still right); a slow VPU (AGAIN without waiting); a flush with a run under way.
  - 22 mutants: 20 caught, 2 equivalent.
- **HWVTest 0.1.1:**
  - `-n` releases frames unread (the decoding alone timed). The time is overall (wall clock), not only inside the library's calls.
  - It stops after 5 s with nothing from the decoder, not after a count of turns: 0.1's count ran out at 1080p once receive stopped waiting.
  - Test also runs 1080p with `-n`, and both 1080p runs again with cached frames.
- **On the ARMX6 (HWVTest 0.1.1, hwvideo 0.3):**
  - every picture exactly as FFmpeg's: 60/60, 30/30, 1080p 150/150 (also held, and cached);
  - 1080p decoding alone 23.8 pictures a second (0.2: about 23.2 inside `receive`).

## hwvideo 0.2: the i.MX6's VPU (coda backend), devkit 0.2.34, HWVTest 0.1 (2026-12-14)

- **`hwvideo/coda.c` (+ `coda.h`, `coda_svc.S`), in libhwvideo.a:** H.264 on the ARMX6's VPU as a stream decoder.
  - **Basis:** CODAProbe 0.02's decode, now fed as packets arrive, as Linux's coda driver:
    - access units are copied into a 4 MB ring, with their ends and pts kept (metas);
    - PIC_RUN only when `coda_job_ready` would allow it: at the end of the stream, or with two queued and the stream more than 512 bytes past the first one's end;
    - a run that neither decoded nor showed anything holds until more arrives;
    - metas wholly read by SEQ_INIT are dropped; the decoded picture takes the next meta's pts;
    - the rotator's copy goes into one of `out_buffers` user-readable pools, which is the frame given (held until released; frames outlive the decoder);
    - a flush is SEQ_END, then a new SEQ_INIT at the next keyframe.
  - **Chosen only when** `ReelHWAccel$CODAFirmware` names a readable file and DIGPROG says i.MX6. No hardware is touched without the variable.
  - **Refuses** when the PU domain is off, or when firmware is already running (another program); it turns the clock on and off as CODAProbe does.
  - **One decoder at a time.**
  - **Polled; the pools aren't cacheable yet.**
- **hwvideo 0.2:** the coda backend through `hwvideo_send`, `_receive`, `_flush`, `_send_eos` and `_close`, and frames with `hwvideo_frame_planes`. h264_reelhw uses it with no change (patch 0004 is the same).
- **Tests:**
  - **`tests/host/coda_test.c`:** a fake i.MX6 and a CODA960 that takes slices from its ring as they arrive. It hangs on a PIC_RUN without a whole slice and 512 bytes past it, as the real one waits. Built with a 64 KB ring, so streams wrap.
  - **Cases:** choosing and refusing, a whole decode, cropping at the left and top, a long stream (600 pictures), held frames (AGAIN until a release; readable after close), a full queue, seeks (including after the end), headers alone first, no SPS first (waits, then starts at the keyframe), drop_before, too big, a hang, firmware already running, the clock.
  - **Mutants:** 18 caught, plus one equivalent (one meta versus the 512-byte rule).
  - `hwvideo_test` and the FFmpeg tests link coda with `tests/host/coda_none.c`.
- **HWVTest 0.1 (`tools/hwvtest`):** feeds an Annex B H.264 stream to hwvideo an access unit at a time, as h264_reelhw does, and checks every picture against FFmpeg's framecrc (`-H` holds frames three at a time; `-b` names a backend; `-m` stops early). It runs on any machine: the VideoCore on a Pi, the VPU on an ARMX6.
  - The kit has CODAProbe's three clips and a Test Obey file, which sets `ReelHWAccel$CODAFirmware` if `vpu_fw_imx6q` is in its directory.
  - It's run on the fake in coda_test.
- **On the ARMX6 (TestAgent2, HWVTest 0.1 with hwvideo 0.2, 14 Dec):** every picture exactly as FFmpeg's, through the coda backend fed an access unit at a time:
  - 640x360 Main with B frames: 60/60;
  - 426x240 Baseline: 30/30;
  - 1920x1080 High: 150/150 (23.2 pictures a second in receive, polled), and again with frames held three at a time.
  - Opening takes 41–141 cs: the firmware load and the pools.

## Devkit 0.2.33: h264_reelhw, H.264 on whichever hardware decoder the machine has (2026-12-14)

- **`ffmpeg/reelhwdec.c` → patch 0004 (`ffmpeg/mkpatch-reelhw.sh`):** FFmpeg's `h264_reelhw` decoder over hwvideo.
  - As `h264_vchiq` otherwise: Annex B in, YUV420P frames out (the decoder's own buffers held by default, else converted), a flush is a seek, ENOSYS at open when no decoder here can take the stream.
  - Options: `backend` (vcdec or coda; else this machine's, or `ReelHWAccel$Backend`), `zero_copy`, `out_buffers`, `drop_before` (given to hwvideo when it changes, again after a flush).
  - The log names the decoder used, or why none could be.
  - `--enable-reelhw`; link `-lhwvideo -lhevcdec -lvcdec`.
  - Applies after 0001, before or after 0002 and 0003 (all four orders checked).
- **hwvideo:**
  - `hwvideo_frame_planes`: a held I420 frame's planes in place, for zero copy.
  - Built with `HWVIDEO_NO_HEVC`, it is H.264 only: the hevcdec calls refuse, and no libhevcdec is needed (the FFmpeg host tests use this).
- **Devkit 0.2.33:** libhwvideo.a, hwvideo.h and patch 0004; the README has an hwvideo / h264_reelhw section.
- **Tests:**
  - `tests/host/ffmpeg/run.sh` builds FFmpeg with 0001 and 0004 and runs `vchiq_test` twice, the second time through `h264_reelhw`. Every case is the same, except that `pci_memory` is h264_vchiq's only.
  - It also runs `ffmpeg -c:v h264_reelhw` whole, with `-ss`, and with `-zero_copy 0` (the checksums as h264_vchiq's).
  - With `ReelHWAccel$Backend=coda` the decoder is refused, and says why.
  - Two mutants caught (the copy path, the flush).

## hwvideo 0.1: one interface over the hardware decoders (2026-12-14)

The owner asked for ReelHWAccel to be hardware-decoder agnostic, "just uses the right one on the right system". The plan is in docs/HWVIDEO.md.

- **`hwvideo/` (libhwvideo.a, hwvideo.h):** a library over vcdec and hevcdec.
  - **Choosing:** `hwvideo_probe` and `hwvideo_open` try each backend for the codec in order. Each is ruled out with a reason: not this codec, too big, not 10-bit, a feature it hasn't, no VCHIQ module (not a Pi), or not in this version (coda). `ReelHWAccel$Backend` or `config.backend` names one.
  - **Stream decoders** (vcdec now; coda next): `hwvideo_send`, `_send_eos`, `_receive` (a held frame), `_flush`. `hwvideo_drop_before` is done here for vcdec: late frames are decoded, released and counted.
  - **Picture decoders** (hevcdec): `hwvideo_hevcdec` gives the decoder to FFmpeg's accelerator, and `hwvideo_frame_from_hevcdec` hands its frames out (window, pts, depth).
  - **Frames, of either kind:** `_info_get`, `_done`, `_prepare` (once; afterwards hevcdec's `_only` conversions, safe on other cores), `_to_i420`, `_to_i420_half` (rounded 2x2 means, edges clamped, as hevcdec's), `_to_i420_16` (10-bit), `_release`. Frames held past close stay readable.
- **Devkit:** libhwvideo.a and hwvideo.h; a program links `-lhwvideo -lhevcdec -lvcdec`, checked by devkit/build.sh. ci/build.sh checks the library, and codaprobe.c and hwvideo.c for unaligned access.
- **Tests:** `tests/host/hwvideo_test.c` uses vcdec's fake, with hevcdec stood in for:
  - choosing, refusing and naming a backend;
  - a whole H.264 decode with frames converted whole and halved;
  - late frames dropped, frames held past `hwvideo_close_all`;
  - hevcdec frames prepared or not, halving at an odd x, and 16-bit from an 8-bit frame refused;
  - the halving's rounding and edges.
  - 15 mutants caught. The fake's OS_Module 18 finds VCHIQ unless told not to.

## CODAProbe 0.02: H.264 decoded by the i.MX6's VPU (2026-12-14)

The owner said "please" to decoding H.264 with the VPU, after CODAProbe 0.01's firmware run worked on the ARMX6 (CODA960, firmware 3.1.1).

- **`-d CLIP`** (with `-f`) decodes an Annex B H.264 stream as Linux's coda-bit.c does (`__coda_decoder_seq_init`, `__coda_start_decoding`, `coda_prepare_decode`, `coda_finish_decode`):
  - the whole clip goes into the stream buffer, with the stream-end flag;
  - SEQ_INIT reports the size, cropping, profile, level and frames needed (at most 19);
  - SET_FRAME_BUF: the frames' Y, Cb, Cr and motion-vector addresses in the parameter buffer, in its 64-bit word order; linear YUV 4:2:0; no on-chip RAM;
  - PIC_RUN until the decoder has no picture left to show. Each run's rotator copies out the picture the run before chose, and that frame is freed (FRM_DIS_FLG) after it's copied;
  - SEQ_END, then the VPU stopped.
- **`-k CRC`** checks every picture against FFmpeg's `-f framecrc` checksums (Adler-32 of the visible picture), and says which of FFmpeg's pictures a wrong one is if it's only out of order. **`-w OUT`** writes the pictures; **`-m N`** stops after N.
- **Memory:** the frames, stream, slice and picture buffers are Physical Memory Pools of contiguous pages, as hevcdec's (common/contig.h: never the program's page at &8000), not cacheable. 1080p needs about 30 MB, more than the ARMX6's PCI_RAMAlloc gives (the first build stopped at its sixth frame). Without pools it falls back to PCI_RAMAlloc; **`-P`** asks for that.
- **Stopping:** as `coda_hw_reset`, the VPU's memory interface (GDI) is stopped before the SRC reset.
- **File names are made whole at the start** (OS_FSControl 37), and the Obey files use their own `CODAProbe$Dir`. In 0.01 the Firmware Obey file failed with "Can't read the firmware <Obey$Dir>.vpu_fw_imx6q": by the time the file was opened, Obey$Dir was another Obey file's. A file that can't be read now says why.
- **The kit** adds clips (640x360 Main with B frames, 426x240 Baseline, 1920x1080 High) with FFmpeg's checksums, and a Decode Obey file (ResultD). The firmware still isn't included.
- **On the ARMX6 (TestAgent2):** every picture of all three clips exactly as FFmpeg's (60/60, 30/30, 150/150); 1080p at 30.1 pictures a second.
- **Tests:** the fake CODA960 now decodes: SEQ_INIT, SET_FRAME_BUF and PIC_RUN are refused unless the registers and buffers are Linux's; a picture is shown some runs late and copied by the rotator a run later; a frame still flagged for display is never reused. Pools, OS_Memory 12 and a PCI_RAMAlloc limit are faked too. New cases: right, cropped, a wrong picture, out of order, `-m`, no SPS, 20 frames, a hang, the memory interface stuck, a failed picture, no clip, little PCI memory, `-P`, pages not contiguous, no pools. 18 mutants caught.

## CODAProbe 0.01: the i.MX6's VPU (CODA960), first look (2026-12-14)

The owner asked about hardware video on the i.MX6 (R-Comp's ARMX6), and said "please" to a probe kit first.

- **What it is:** `tools/codaprobe`, a program that follows Linux's coda driver (`coda_hw_init`, `coda_check_firmware`), with the same registers in the same order.
  - **Look** (no options) only reads. It checks:
    - that this is an i.MX6 (ANATOP DIGPROG);
    - the VPU's clock gate (CCM CCGR6);
    - the PU domain's power (ANATOP VDDPU, GPC);
    - the VPU's run state, PC, busy flag and interrupt status, and so whether firmware is already running;
    - with `-g`, the running firmware's version.
  - **The VPU is never touched while its clock or power is off.** `-c` turns the clock on for the probe and off again.
  - **`-f FILE` loads NXP's firmware:**
    - the "MX" header is skipped, and native order is reordered as Linux does;
    - the first 4 KB goes into the BIT processor's memory, the rest into PCI_RAMAlloc memory, with a 204 KB work buffer;
    - the VPU is reset (SRC) and started, and asked FIRMWARE_GET;
    - then it's stopped, reset again, and the memory given back. `-n` skips the resets; `-F` loads over running firmware.
  - **No interrupts:** the busy flag is polled for up to 1 s.
- **The firmware isn't included:** it's NXP's, under NXP's licence, in their firmware-imx package. linux-firmware doesn't carry it. The ReadMe says where to get it.
- **Tests:** `tests/host/codaprobe_test.c`, a fake i.MX6 (CCM, ANATOP, SRC, GPC) and CODA960. The fake starts only when its own memory and the code in RAM are what Linux would have put there, then answers FIRMWARE_GET. Cases:
  - look only (nothing written), not an i.MX6, unpowered, clock off with and without `-c`;
  - firmware in native order with the header, and in memory order;
  - no answer, the wrong product, firmware already running (`-g`, `-f`, `-F`), no PCI memory, not a firmware file.
  - 8 mutants caught.

## Built with riscos-crossdev 1.15-mwc1 (UnixLib 5.0.3.13-rc18), as a test (2026-12-03)

The owner asked for a rebuild with crossdev's MWC test toolchain (Crossdev-public/handoffs/2026-12-03-mwc-ports-crossdev-1.15-mwc1.md). No source changes.

- **The libraries:** libvcdec.a and libhevcdec.a have the same code as with 1.14 (objdump of every object compared). Neither uses `errno` (`nm`: no ` errno` undefined), so devkit 0.2.32 stays right for programs built with either toolchain. It isn't rebuilt.
- **The test programs** link rc18's UnixLib. Every ELF now has `__errno_location` and no global `errno`. They are delivered as HEVCTest-0.1.20-mwc1, VCDecTest-0.3.13-mwc1 and VCEncTest-0.1.8-mwc1.
- **Checks:** ci/build.sh with RCD_DIR at 1.15-mwc1 (check-all on all 8 ELFs and both libraries, data alignment, unaligned accesses) passes, and so does tests/host/run.sh.
- **On the owner's Pi 4** (MWC 0.14, SharedUnixLibrary 1.16):
  - HEVCTest `-T`: 10-bit 1080p and 4K, every picture exact, checked on another thread;
  - VCDecTest: Reel's 1080p clip, 300 within rounding;
  - VCEncTest: 720p `-d` OK (PSNR 43.5); 360p 850k noise as before (the firmware drops pictures).
- `.riscos-deps` stays at v1.14. 1.15-mwc1 isn't on GitHub, so CI couldn't fetch it. Move when crossdev 1.15 is released.

## devkit 0.2.32: hevcdec 0.1.20, HEVCTest 0.1.20: frames without the clear, and what making them costs (2026-12-02)

For riscos-ffmpeg (FFmpeg/handoffs/2026-12-02-ffmpeg-reelhwaccel-hw-alloc-memset-holds-core0.md): MWC 0.13's sampler put Reel's 1 s+ hold at a 4K open in the `memset` after each frame's pages are claimed.

- **`hevcdec_config.no_clear_frames`** (appended; 0 by default, so a frame is cleared as before). The block writes every sample of a picture it decodes, so only a failed picture would show the memory's old contents. Other buffers are still cleared. Cacheable frames are still cleaned and invalidated once, so no stale lines lie over them.
- **hevc_hwdec `clear_frames`** (bool, default 1). With 0, hevcdec is opened that way and the open line says "frames not cleared when made". Patch 0002 regenerated.
- **HEVCTest `-C`.** The Frames Obey times 4K and 4K 10-bit both ways.
- **On the owner's Pi 4** (native, 10 frames each), clearing isn't where the time goes:
  - 4K: 230 cs cleared, 210 cs not;
  - 4K 10-bit: 286 cs cleared, 278 cs not;
  - not cacheable (`-u`), 4K: 214 cs cleared, 285 cs not (noise).
  - Pictures were exact with `-C` (4K 10-bit, and 1080p pipelined).
  - So making a frame is about 0.2–0.3 s at 4K, almost all of it claiming its pages in the kernel (SVC mode). The clear is a few ms.
- **Tests:** the fake fills uncleared memory with &A5, as memory another program left. Every picture stays exact with `-C`, pipelined too, and in FFmpeg with `-clear_frames 0`. Nothing is left uncleared without it. Both mutants are caught.

## devkit 0.2.31: vcdec 0.4.15: the cause of Reel's "no pictures" (2026-12-02)

riscos-ffmpeg bisected it (FFmpeg/handoffs/2026-12-02-ffmpeg-reelhwaccel-direct-input-no-pictures.md, update 21:58): Reel's 1080p H.264 got the format change and then no pictures with every vcdec from 0.4.12, with direct input on or off; 0.4.11 worked.

- **The cause: STOP_ON_PAR_COLOUR_CHANGE,** which vcdec 0.4.12 set on the control port, as Linux's driver does.
  - With it, the decoder stops at a format change that carries aspect or colour information, and waits for the output port to be taken down and set up again. Linux's driver does that on its source-change event. vcdec doesn't when the size fits.
  - Reel's clip gives its colours in the SPS (BT.709); our test clips don't, so VCDecTest never saw it.
- **On the owner's Pi 4** (VCDecTest 0.3.13, Reel's clip h264_1080p30):
  - default (0.4.15, not set): 300 of 300 pictures, every one within rounding of FFmpeg's, with direct input and output;
  - `-I` (no direct input): the same;
  - **`-P` (set, as 0.4.12–0.4.14): the format change, then nothing: 92 access units sent, 0 pictures.** That's Reel's log exactly.
  - Direct input was not the cause. The imports were at physical &02847000..&0525EFFF, well below 1 GB.
- **vcdec 0.4.15** no longer sets it. `VCDEC_STOP_ON_PAR` (8192) sets it, for tests. VALIDATE_TIMESTAMPS 0 stays: 300 pictures with it on that clip.
- **VCDecTest 0.3.13:** `-P`.
- **Fake:** `colour_tagged`. With the stop set, it gives nothing after the first format change until the output port is enabled again, as the Pi. Tests: a colour-tagged stream decodes by default; `VCDEC_STOP_ON_PAR` sets it; refused, it's done without. The mutant "always set" is caught.
- 0.2.30's 1 GB guard stays (it's right, but it wasn't this).

## devkit 0.2.30: vcdec 0.4.14, vcenc 0.1.9: nothing imported above the VideoCore's 1 GB (2026-12-02)

For riscos-ffmpeg (FFmpeg/handoffs/2026-12-02-ffmpeg-reelhwaccel-direct-input-no-pictures.md): with direct input, Reel's 1080p H.264 stopped after the format change with no pictures, on three builds; vcdec 0.4.11 (direct output only) worked on the same boot.

- **The input buffers are PCI_RAMAlloc memory,** and nothing checked where that is. The VideoCore reaches memory at &C0000000 + the physical address, so only the first 1 GB. The output pools were always taken below 1 GB, but the PCI heap wasn't checked. In a large program like Reel, on a Pi with more memory, it may be higher. Bulk transfers go through VCHIQ, so they didn't depend on it.
- **`vcm_smem_import` now checks** the first and last byte's physical addresses. It refuses memory that isn't contiguous or reaches above 1 GB, and says so ("…above the VideoCore's first 1 GB"). vcdec then sends the stream by bulk transfer, as for any refused import, and vcenc does the same for its pictures.
- **A barrier (DSB) before each buffer is handed over by handle.** PCI memory is bufferable, and the PRM says writes must be complete before another bus master reads it.
- **Logged at open:** "Imported for the VideoCore: physical &…..&…", from vcdec and vcenc, so a report shows where the buffers were.
- **Tests:** the fake's PCI_RAMAlloc can give memory above 1 GB from the n'th call (and returns the physical address in R1, as the PRM says). The 3rd input buffer above 1 GB means no direct input, and the decode is right by bulk. The range is logged. Mutants caught. (The contiguity check has no fake case: PCI memory is contiguous by definition.)
- No patch changes. 0001–0003 are as in 0.2.29.

## devkit 0.2.29: vcdec 0.4.13, vcenc 0.1.8: the SMEM service watched (2026-12-02)

For ReelEdit (ReelEdit/handoffs/2026-12-02-reeledit-reelhwaccel-zero-copy-still-stalls.md): with zero copy, the decoder and encoder in one export went quiet together, and a new program stopped sooner.

- **The SMEM service is read all the time.** Before, its messages were only read just before vcdec or vcenc sent one of their own (imports, at open; frees, at close). A message the VideoCore sent on its own between those sat unread for the whole export. Now every MMAL dequeue that finds nothing also reads the SMEM service.
- **What it finds is counted.** Messages the VideoCore sent unasked (vc-sm-cma marks them with the transaction's top bit) and replies nobody waited for: `smem_unasked` and `smem_stale` in `vcdec_stats` and `vcenc_stats` (appended; the program's totals). The first four are logged with their first words.
- **The encoder's state line** ends with "SMEM: N messages from the VideoCore unasked (the last &... &... &...), M replies late", or "SMEM: nothing unasked", when zero copy is on.
- Patch 0003: the state line's buffer is 512 bytes. 0001 and 0002 are unchanged.
- **VCEncTest 0.1.8:** the same, in its reports.
- **Tests:** the fake's SMEM service sends a message of its own during an encoder stop (counted, in the state line, logged); the chatty SMEM case counts one of its own per import and per free, and a late reply per free. Mutants caught.

## VCEncTest 0.1.7: real pictures, and ReelEdit's 850 kbit/s export (2026-12-02)

For ReelEdit (ReelEdit/handoffs/2026-11-28-reeledit-reelhwaccel-encoder-state-lines.md).

- **`-y FILE`:** real pictures from a raw I420 file of the `-s` size, read
  as they're sent, from the start again if there are fewer than `-n`. Not
  with `-d` (that compares against VCEncTest's own pictures). A file too
  short for one picture is refused before the encoder opens.
- **Stall850:** ReelEdit's export (640x360, 24 a second, 1442 pictures) at
  850 kbit/s, 20 runs: pattern, noise, and noise sent slower (with `-A`).
  **StallReal FILE:** the same on real pictures, 10 runs, 5 sent slower,
  all with `-A`.
- **`-A`:** after a stop, a second encoder in the same program, sent the
  pictures again: "finished" or "STOPPED too", with its state.
- **Tests:** VCEncTest on the fake encoder with `-A` (the second stops too,
  or finishes; none made without a stop) and with `-y`: every picture the
  encoder got is the file's, in turn; `-y` with `-d`, and a short file,
  are refused. Mutants caught.
- **On the owner's Pi 4** (native RISC OS 5.31, gpu_mem 128, 2 Dec), 640x360,
  24 a second, 1442 pictures at 850 kbit/s:
  - **BBB's real pictures as fast as they go:** 15 runs (10 zero copy, 5 by
    bulk transfer) all finished. In every one the firmware dropped picture
    240 (an empty buffer, no packet), and 1 or 2 pictures in all.
  - **Real pictures sent a little slower (`-W 1`):** 2 finished; the third
    stopped at 410 sent, 408 out, `input [BB], output [VVV]`, no receives
    queued: the state ReelEdit saw. The encoder was destroyed normally.
  - **The pattern:** 8 of 8 finished. **Noise:** 8 of 8 finished (about
    655 pictures dropped each). **Noise sent slower:** 2 finished, 2
    stopped (at 1066 sent, 577 out; 421 sent, 220 out), same state.
  - Each new program after a stop worked (18 runs in a row after the
    first stop).
  - During the first `-A` runs (real pictures sent slower), the Pi stopped
    answering. The cause isn't known yet.
- vcenc and the devkit are unchanged.

## devkit 0.2.28: hevc_hwdec `prealloc_frames` (2026-12-01)

riscos-ffmpeg asked for it (FFmpeg/handoffs/2026-12-01-ffmpeg-reelhwaccel-devkit-0.2.27-adopted.md).

- **What it does:** `prealloc_frames N` (default 0) makes N of the block's
  frames as hevcdec opens, rather than as the first pictures need them.
  - **When that is:** at `avcodec_open2` when the stream's SPS is in the
    extradata (MP4, Matroska), otherwise at the first picture.
  - **Why it helps:** each frame claims its pages, about 0.2-0.3 s at 4K. So
    a player can pay the 2-3 s before it starts playing, not in its first
    seconds.
  - **Afterwards:** the frames are kept as `spare_frames` are (the larger of
    the two is used).
  - **If a frame can't be made:** it's said, and the rest are made as needed.
  - **The log** says how many were made and how long that took (verbose).
- **Patch 0002 regenerated;** hevcdec and the other libraries are unchanged.
- **Tests:** the FFmpeg tests decode small and 4K 10-bit with
  `-prealloc_frames 12`. Every picture is FFmpeg's, the line is logged, and
  the frames needed come from those 12 (no more than 12 extra allocations).

## devkit 0.2.27, hevcdec 0.1.19, HEVCTest 0.1.19: frames kept, and what making them costs (2026-12-01)

riscos-ffmpeg passed on Multicore's measurements
(FFmpeg/handoffs/2026-12-01-reelhwaccel-hevc-pagesunsafe-spare-frames.md,
…-hevc-open-pagesunsafe.md). 4K HEVC in Reel ran at about 10 a second,
with thousands of Service_PagesUnsafe a second. Reel now passes its own
`spare_frames`, which brought 4K 8-bit back to 30 a second, but the start
of a clip still took 2-3 s.

- **hevc_hwdec (patch 0002): `spare_frames` defaults to 8, not 2.**
  - **Why 2 hurt:** a player that keeps pictures decoded ahead lets one go
    as each is shown. With 2 spare, nearly every picture gave a frame back
    and made one again, and making a 4K frame costs about 0.2 s.
  - **What 8 costs:** frames are only kept up to what the player already
    held at once, so nothing more is claimed.
  - **Who gains:** ffmpeg, ffplay and Strada, which don't set it.
- **What making frames costs, measured on the Pi 4 (HEVCTest 0.1.19's new
  Frames Obey file and its "frames made in" line):**

  | Size | Ten frames | Per frame | hevcdec_open's own buffers |
  |---|---|---|---|
  | 4K | 2.2-3.4 s | 0.22-0.34 s | 0.85 s |
  | 4K 10-bit | 3.0 s | 0.30 s | 0.85 s |
  | 1080p (17 frames) | 0.95-1.4 s | | 0.2-0.3 s |

  That's about 65-100 µs a page.
- **Not changed: where the pages come from.** Claiming them from the top
  of memory down was tried. The frames landed at &6C000000 and up instead
  of &02800000, but took exactly as long, so the cost is per page claimed
  wherever the pages are, and the search stays as it was.
- **hevcdec 0.1.19:** `stats.phys_low` and `phys_high` give where the
  block's buffers are.
- **HEVCTest 0.1.19:** reports how long its frames took to make, and where
  they are. The new Frames Obey file times 4K, 4K 10-bit and 1080p.

## hevcdec 0.1.18, devkit 0.2.26, HEVCTest 0.1.18: converting on another thread (2026-12-01)

riscos-ffmpeg (FFmpeg/handoffs/2026-12-01-reelhwaccel-hevcdec-convert-off-main-thread.md)
asked for a way to convert the HEVC block's pictures on MWC's worker cores,
off Reel's main thread. hevcdec's conversions poll the block and start its
next phase, and change the decoder's state, so they weren't safe there.

- **hevcdec 0.1.18:**
  - `hevcdec_frame_prepare(d, f)`, on the decoder's thread and without
    waiting, returns 1 once f's picture is decoded and the frame is ready, 0
    while the block is still at it, or HEVCDEC_ERROR. It cleans and
    invalidates the frame's cache by address (DCCIMVAC, to the point of
    coherency), not through the kernel's ARMop: on a multicore Pi that
    reaches every core's caches, whereas an ARMop may clean whole caches by
    set/way for a big range, which reaches only its own core's.
  - `hevcdec_frame_to_i420_only`, `_16_only` and `_half_only` convert a
    prepared frame from any thread while the decoder's thread goes on.
    They read only the frame: no SWIs, no cache maintenance, nothing of the
    decoder's.
  - A frame stops being prepared when it's given to `hevcdec_decode` or
    `hevcdec_frame_free`.
- **HEVCTest 0.1.18:** `-T` checks every picture on a pthread that way, and
  the new Threads Obey file runs it on hd, hd10, slices and 4K.
- **Tests:**
  - hevcdec_test runs `-T` on the fake block (four pictures ahead, the block
    slow, every frame cleaned by address once) and on the fake rpivid. Under
    qemu the pthread is a real host thread, so the conversions run alongside
    the decoding.
  - `-T -p` checks that prepare says "not yet" rather than waiting.
  - HEVCTest's self-checks: refused before prepare and after the frame is
    decoded again, bad windows, 16-bit from an 8-bit decoder.
  - Mutation-checked.

## vcdec 0.4.12, vcenc 0.1.7, hevcdec 0.1.17, devkit 0.2.25: as Linux's drivers do it (2026-11-30)

A look at what Linux's bcm2835-codec and rpivid drivers do that vcdec,
vcenc and hevcdec didn't. These changes bring them into line; they
aren't expected to make much difference to speed, except HEVC on ROL.

- **vcdec 0.4.12:**
  - **Direct input:** the decoder reads the stream straight from vcdec's
    20 input buffers. Each is imported through the shared-memory service
    and MMAL's zero copy is set on the input port, so there's no bulk
    transmit. Linux has always done it this way. If the service, an import
    or the parameter is refused, the stream goes by bulk transfer and the
    log says so. `VCDEC_NO_DIRECT_IN` turns it off; `stats.direct_in`
    says whether it's on.
  - **VIDEO_VALIDATE_TIMESTAMPS 0** on the output (pts kept as given) and
    **STOP_ON_PAR_COLOUR_CHANGE 1** on the control port (a change of
    aspect or colour space is a format change), as Linux sets them. An
    older firmware that refuses either is logged and the decoder carries
    on.
  - **4 output buffers at most by bulk transfer:** VCHIQ queues only 4
    bulk receives per service, and a fifth blocks. Any buffers beyond 4
    (made for direct output, before it was refused) are freed.
  - Turning direct output off no longer frees the input's imports.
- **vcenc 0.1.7: zero copy both ways**, as Linux's driver:
  - Every input and output buffer is imported, and MMAL's zero copy is set
    on both ports. The encoder reads the pictures and writes the packets
    itself, so there are no bulk transfers. A packet back without
    `is_zero_copy` is received as before.
  - If refused, that side goes by bulk transfer and the log says so.
    `VCENC_NO_DIRECT` turns it off. `stats.direct_in`, `direct_out` and
    `direct` (packets that came that way) report it.
  - An encoder that stops answering at the close keeps the buffers it
    has, since it reaches them itself (logged).
  - This takes the bulk receives out of the output path. ReelEdit's
    stalls part way might have been there.
- **hevcdec 0.1.17 (ROL):**
  - A picture's slices go to Linux's rpivid in one request: one buffer,
    the slice parameters as an array (the driver's control is a dynamic
    array of up to 4096), each slice's offsets counted from the buffer's
    start. That's how Linux's own programs send them, and the only way
    the upstream driver takes them.
  - It means one job a picture, not one a slice, and no copy of the
    slices inside the driver.
  - If they don't fit one buffer, or the control isn't an array
    (VIDIOC_QUERY_EXT_CTRL at open), it's one slice a request as before,
    but only if the driver can hold a frame (REQBUFS says so). Otherwise
    the picture is refused with a reason.
  - `hevcdec_config.slice_by_slice` forces the old way. `stats.lx_whole`
    and `lx_by_slice` count each way.
- **VCDecTest 0.3.12:** `-I` (no direct input); every run says "Direct
  input:"; Direct times hd with `-I` too.
- **VCEncTest 0.1.6:** `-D` (no zero copy); every run says "Zero copy:";
  Speed ends with 1080p by bulk transfer.
- **HEVCTest 0.1.17:** `-S` (one slice a request); every result says how
  many pictures went each way; Slices (new) checks the four-slice clips
  both ways and times 1080p both ways.
- **Tests:**
  - The fake decoder takes the new parameters (each can be refused) and
    input zero copy (a transmit is then a failure).
  - The fake encoder does zero copy on both ports, can send some packets
    by bulk all the same, and can stop answering at the close.
  - Every vcenc_test scenario runs both ways.
  - The fake rpivid takes slice arrays and reports its control's shape.
    It can be an older driver (no array) or one without HOLD.
  - New tests were mutation-checked: each change, undone, fails a test
    (except the cache clean at import, which the fakes can't see).

## VCEncTest 0.1.5: hard pictures (2026-11-28)

On the owner's Pi 4 (via TestAgent), VCEncTest 0.1.4's Stall ran ReelEdit's
export 30 times without a stall: 20 single-tasking and 10 in a TaskWindow.
But its pattern was easy, coming out at 0.5 Mbit/s of the 2 asked for.

- **`-x AMP`** adds noise to every sample, so the pictures are as hard to
  encode as real video, or harder. "Largest packet" is now in the report.
- **The Stall2 Obey file:** 20 runs of ReelEdit's export with `-x 40`,
  12 at 2 Mbit/s and 8 at 8 Mbit/s. On the Pi, after a restart, there
  was still no stall: packets up to 178 KB, and 2.02 Mbit/s for the
  2 Mbit/s asked.
- **Pictures skipped:** the firmware skips pictures it can't fit into the
  bit rate. It returns an empty output buffer flagged FRAME_END with that
  picture's pts. It skipped 10 of 1442 at 2 Mbit/s, and about 200 at
  8 Mbit/s, on pictures of about 175 KB each. VCEncTest reports those as
  "pictures are missing"; vcenc handles them correctly.

## vcenc 0.1.6, devkit 0.2.24, VCEncTest 0.1.4: an encoder that stops part way (2026-11-28)

ReelEdit (ReelEdit/handoffs/2026-11-28-reeledit-reelhwaccel-encoder-stalls-part-way.md):
on the owner's Pi 4, about one MP4 export in three through
`h264_encvchiq` stops part way with "No packet from the VideoCore in
5 s", at a different picture each time (252, 402, 578, 786). It does so
whether the pictures come from `h264_vchiq` or the ARM's decoder, and
the next run usually works. The cause isn't known yet, and the fake
can't make it happen, so this release is about seeing it and about the
close afterwards.

- **vcenc 0.1.6:**
  - `vcenc_state()` puts the encoder's state in a line: the input
    buffers it has (B) and the free ones (-); the output buffers with the
    encoder (V), back with data (H) or free (F); whether the first one
    back has had its bulk transfer; the bulk receives queued, done and
    aborted; how long since the encoder last sent anything; and the
    keyframes asked for. That tells a stopped encoder (both inputs B,
    outputs V) from a transfer that never finished (an H waiting).
  - **The close after a stall:** if a bulk receive is still queued when
    the service has closed, the VideoCore might still write into its
    buffer. vcenc now leaves the output buffers (and their pools'
    handler) rather than give that memory back to RISC OS, and logs it.
    That's ReelEdit's worry about a crash in another program afterwards.
    Before, the buffers were freed.
  - `stats.keys_asked` counts the keyframes asked for.
- **h264_encvchiq (patch 0003):** after "No packet from the VideoCore",
  and after any other failure, it logs "The encoder then: ...". The new
  option `log_messages` logs every MMAL message at info level, so
  ReelEdit can turn it on for a run.
- **VCEncTest 0.1.4:**
  - It stops with "the encoder STOPPED part way" and the encoder's state
    when nothing comes back for 5 s. Before, it waited 5 minutes.
  - `-K N` asks for a keyframe every N pictures, and `-W cs` sends the
    pictures more slowly.
  - The **Stall** Obey file runs ReelEdit's export 20 times: 640x360 at
    24 a second, 1442 pictures. 5 of the runs feed it slowly and 5 use 4
    input buffers. It writes ResultStall.
- **Tests:** the fake's encoder can stop part way (`stall_at`) and leave
  bulk receives unfinished (`rx_lost`). vcenc_test, VCEncTest on the
  fake and FFmpeg's vchiqenc_test check the state line, the stop and
  the buffers left. 4 mutants caught.

## Built with riscos-crossdev 1.14: UnixLib's data word aligned (2026-11-26)

UnixLib 5.0.3.12 (UnixLib/handoffs/2026-11-26-all-ports-unixlib-5.0.3.12-data-align.md)
fixes `.data` sections that were byte aligned in UnixLib's own assembler
objects (`_exist.o`, `_riscosify.o`, `_profile.o`, `_signal.o`). On a Pi
with alignment exceptions on, a program whose link put them off a word
boundary aborted before `main`.

- **Were we hit?** Our programs link UnixLib from riscos-crossdev's
  toolchain: 1.8.2 here, and 1.11.2 on GitHub. Both have the old
  library. Every program as built at hevcdec 0.1.16 had those symbols
  word aligned, by luck of the link. The zips that have run on the
  Pi all started, so none we know of was hit.
- **Now:** `.riscos-deps` is riscos-crossdev **v1.14**. Its toolchain,
  as published on GitHub, is built with UnixLib **5.0.3.12** (a test
  build of it before publishing had 5.0.3.11 with crossdev's own fix,
  the same code; both were checked). Its `check-all.sh` now checks every program's data
  alignment, and `ci/build.sh` also checks `libvcdec.a` and
  `libhevcdec.a` with `check-data-align.py`. Every program and both
  libraries pass, and so do all the host tests.
- No library or program changed, so no new versions. Test zips built
  from now on carry the fixed UnixLib.

## hevcdec 0.1.16, devkit 0.2.23, HEVCTest 0.1.16: cacheable frames on RISC OS on Linux (2026-11-19)

HEVCTest 0.1.15 on a Pi 4 under ROL (kernel 6.6.78-17): every picture of
every clip was exactly FFmpeg's, and decoding ran at 85-90% of native
(1080p 194 a second waiting, 286-300 pipelined; 4K 10-bit 50 and 67).
But converting from Linux's write-combined frames was 3-4 times slower
than native: 10 ms a 1080p picture against 2.3, and 124 ms against 31
at 4K 10-bit. At our request, ROL's kernel 6.6.78-18 lets rpivid's
CAPTURE queue take cache hints (handoffs 2026-11-19).

- **hevcdec 0.1.16:**
  - When the CAPTURE queue reports `V4L2_BUF_CAP_SUPPORTS_MMAP_CACHE_HINTS`
    (asked with an empty REQBUFS), every frame is made with
    `V4L2_MEMORY_FLAG_NON_COHERENT`. vb2 fixes that for the whole queue
    at its first buffers. The kernel invalidates each frame at DQBUF.
  - QBUF sets `V4L2_BUF_FLAG_NO_CACHE_CLEAN`: the CPU only reads frames.
  - `stats.cached_frames` is 1 then. `cached_frames = 0` in the config
    (HEVCTest -u) still gives write-combined frames.
  - An older kernel goes on as 0.1.15.
- **The fake:** `cache_hints`. Its cacheable frames keep the CPU's view
  apart from memory: the picture reaches the CPU only through DQBUF's
  invalidate, and a QBUF without NO_CACHE_CLEAN writes back what the
  CPU changed. A differing CREATE_BUFS is refused, as vb2 does.
  hevcdec_test runs each trace with it (plain, pipelined, -u), and
  FFmpeg's hevc_hwdec runs with it (`HEVC_FAKE_ROL_CACHE`). 5 mutants
  caught.
- **HEVCTest 0.1.16** says when the frames are cacheable through cache
  hints.

## hevcdec 0.1.15, devkit 0.2.22, HEVCTest 0.1.15: HEVC on RISC OS on Linux (2026-11-18)

ROL's handoff (handoffs/2026-11-18-rol-hevcdec-linux-backend-rpivid.md):
under RISC OS on Linux the HEVC block, its clock and its interrupt are
Linux's, so hevcdec can't map it. ROL's kernel 6.6.78-17 builds in
Linux's own driver for it, Raspberry Pi's rpivid (a V4L2 stateless
decoder), which runs the same `rpivid_h265.c` as hevcdec does.

- **hevcdec 0.1.15:** a second back end, `hevcdec_linux.c`, behind the
  same API. `hevcdec_open` uses it when RISC OS runs on Linux
  (IXSupport_LinuxSyscall works and NativeSupport is loaded) and a
  `/dev/video*` answers with driver "rpivid"; otherwise the block
  directly, as before. Linux's calls go through `hevcdec_lsys.c`.
  - Each slice is its own request and OUTPUT buffer, every one but a
    picture's last with `V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF`, as hevcdec
    gives `rpivid_h265.c` the slices.
  - Each frame is one of the driver's CAPTURE buffers (CREATE_BUFS, then
    mapped), NV12 or 10-bit in 128-byte columns: the conversions are the
    same. A frame given back keeps its buffer for the next frame made.
  - A picture's number is its timestamp in µs; the DPB's references are
    multiplied by 1000 (the driver's are in ns).
  - Pipelined means pictures queued ahead: the driver overlaps its phases.
  - The flat scaling lists and `bad_picture`'s checks are kept.
  - A frame's buffer is queued only once its first slice is ready, as
    the CAPTURE queue takes buffers in order. A slice refused after
    that, or nothing back for 2 s, stops the decoder; a refused first
    slice fails only its picture.
  - `hevcdec_frame_export`: a frame as a Linux dmabuf, with its DRM
    format and SAND128 modifier, for rol-fb's overlay. Native:
    HEVCDEC_UNSUPPORTED.
  - `hevcdec_stats.backend` (bigger struct: rebuild).
- **Tests:** `tests/host/fake_rpivid.c` fakes the driver at the
  `hevcdec_lsys` seam, with rpivid's formats, the m2m core's choice of
  frames (held, in queued order), requests, references found by
  timestamp in any buffer (as `vb2_find_buffer`), and pictures written
  as the block does. Off by default, so every native test runs as
  before. hevcdec_test runs every trace on it too: plain, pipelined
  with the driver slow, `-P 5 -G`, `-p -w`, a failed picture, a hung
  driver, slices too big, refused slices; open, export, fallback, and
  exit with it open. `hevc_hwdec` in FFmpeg runs five clips on it
  (`HEVC_FAKE_ROL`).
- **HEVCTest 0.1.15** says which way it decoded. Untested on ROL
  hardware: ROL's kernel isn't out yet.

## Release 0.2.21 (2026-10-29)

The GitHub release `v0.2.21`: devkit 0.2.21 (vcdec 0.4.11, vcenc 0.1.5,
hevcdec 0.1.14) and VCDecTest 0.3.11, the same files as in dist/r55,
which riscos-ffmpeg has built with. Everything since v0.2.18 is below:
- no wait at the start (0.4.8, 0.4.9);
- the shorter close when the decoder stops answering (0.4.10);
- a new decoder at every seek with direct output (0.4.11).

The text is `release-notes/v0.2.21.md`. Devkit 0.2.19 and 0.2.20 were
test builds only.

## vcdec 0.4.11, devkit 0.2.21, VCDecTest 0.3.11: a new decoder at every seek with direct output (2026-10-22)

VCDecTest 0.3.10's Reverse on a Pi 4 (gpu_mem=128):

- **Quick closes:** 15 runs on hd, 15 on small and 15 on hd the old way
  (`-W`) re-created the decoder 45 times, and every close took 0–2 cs.
  Reel Edit's 9 s close didn't happen here.
- **A picture from before a seek, after it:** in the first hd run, run
  4 (a seek before the end, so a FLUSH, not a re-create) got a picture
  from run 3 (pts 733333) after the flush. With direct output, a picture
  the decoder had already started can come after the flush has
  returned its buffers. That's the same kind of out-of-order return as
  0.4.7's EOS.

Changes:

- **vcdec (rule 6):** with direct output, a flush after anything was sent
  destroys the decoder and creates a new one, as after an EOS. The log
  says "Flush with direct output: the decoder created again". On the Pi
  this took 1–3 cs, with the first picture 3–7 cs later at 1080p. With
  bulk transfers it still FLUSHes, as Pi-proven.
- **The fake:** `zc_stale_after_flush` fills the first buffer given after
  an output flush with the last picture from before it, and reproduced
  the Pi's extra picture.
- **Tests:**
  - a seek before the end with direct output and with bulk;
  - the FLUSH tests now run with `VCDEC_NO_DIRECT`;
  - VCDecTest `-s 3`, with and without `-D`;
  - h264_vchiq's seek test expects the new decoder;
  - 2 mutants caught.
- **devkit 0.2.21 and VCDecTest 0.3.11.** 0.2.20 and 0.3.10 were only in
  r54.

## vcdec 0.4.10, VCDecTest 0.3.10: Reel Edit's backwards play (2026-10-22)

Reel Edit (ReelEdit/handoffs 2026-10-22-reelhwaccel-reverse-recreates-close-hang.md,
devkit 0.2.18) plays backwards by decoding runs from a keyframe near the
end of a clip: a seek, packets to the end with the end of the stream
sent, some pictures, then the next seek. Every seek re-created the
decoder, and each re-create waited 2 s for its format change (fixed by
0.4.9: buffers are given at every create). After about a dozen, the
close got no reply to its input disable, its component disable or its
destroy: 3 × 300 cs, so the desktop froze for 9 s.

- **vcmmal:**
  - a reply that never comes sets `no_reply`;
  - when closing, `vcm_destroy` then doesn't try the remaining steps
    (each would wait 300 cs too), and logs that the component stopped
    answering. Reel Edit's freeze becomes 3 s instead of 9.
- **vcdec:**
  - if the component is still there after the close, and has direct
    output, the buffers it holds are left to it rather than freed,
    since it could still write a picture into them;
  - the pools' handler stays as well.
- **VCDecTest 0.3.10, `-L n`:**
  - n runs as Reel Edit's: from a keyframe (the last, then each before
    it) to the end, with the EOS sent, taking 20 pictures (or half the
    run), then a flush;
  - then the close, timed: over 50 cs is SLOW;
  - a new Obey file, Reverse (ResultR): hd and small with 15 runs, then
    hd the old way (`-W`).
- **The fake:** `go_quiet_at_close n` leaves a disable or destroy
  unanswered once n decoders have been created.
- **Tests:**
  - `-L 12`, `-W -L 3`, and a decoder that stops answering (one no
    reply, the rest of the close not tried);
  - 2 mutants caught.

## vcdec 0.4.9, devkit 0.2.19, VCDecTest 0.3.9: no 2 s wait at the start (2026-10-22)

VCDecTest 0.3.8's Start on a Pi 4 (gpu_mem=128): with the output buffers
given at once (`-G`), every picture of flat, small, odd and hd was right.
So were hd to the end with a seek after it, and two hd decoders at once.
The first picture came 1-5 cs after the first access unit (12 cs for
the second of two decoders), and decoding was a little faster (hd 58.8
against 56.1 pictures a second, flat 76.9 against 71.9).

Our clips didn't wait even the old way: their format change came 0-2 cs
after the first access unit, with 30-85 sent by then. So it's Reel
Edit's streams (made by h264_encvchiq) whose format change waits for
output buffers, which the fake's `efch_late` models.

- **vcdec (rule 2):**
  - the output buffers go to the decoder as soon as it's created, and
    after every re-create;
  - `VCDEC_OUT_AFTER_EFCH` keeps the old way (after the first format
    change, or 200 cs);
  - `VCDEC_OUT_EARLY` is kept, and does nothing.
- **The fake:** `early_out_ok` is on by default. The old-way tests turn it
  off, so the fake holds them to rule 2.
- **Tests:**
  - the start cases (the old way's wait, at once, at once with bulk);
  - VCDecTest `-W`, the default, `-G` and `-G -M 2`;
  - 2 mutants caught.
- **VCDecTest 0.3.9:** `-W` (the old way). Start runs `-W`, then the
  default.
- **The devkit README** describes the start; its default is now 0.2.19.

## vcdec 0.4.8, VCDecTest 0.3.8: the 2 s start, measured (2026-10-22)

Reel Edit waits about 2 s for the first picture each time it starts a
clip on the VideoCore. Their handoffs are ReelEdit/handoffs 2026-10-20,
10-21 and 10-22. vcdec logs "No format change from the decoder in 200
cs" each time. It does that because of rule 2: the output buffers go to
the decoder only after its first format change, or after 200 cs.

That rule came from MMALDecode 0.5–0.9, which lost the first picture when
buffers were given early. 0.10's notes found the real cause was buffer 0
(client_context 0 means "no buffer" to the firmware), fixed by numbering
from 1 (rule 1). So the rule may not be needed. The fake's `efch_late`
models a decoder that sends its format change only once it has buffers,
which reproduces Reel Edit's wait.

- **vcdec:**
  - **`VCDEC_OUT_EARLY` (a trial):** the output buffers go to the
    decoder as soon as it's created, and again after each re-create;
  - **new `vcdec_stats` fields:** `efch_cs` and `efch_aus` (when the
    first format change came, and how many access units were sent by
    then), `first_cs` (the first picture), and `efch_waits` (how often
    the 200 cs wait ran out);
  - **the log:** says when the format change came. The 200 cs line now
    says how many access units were sent.
- **The fake:** `early_out_ok` lets output buffers come before the format
  change. Without it the fake holds to rule 2.
- **VCDecTest 0.3.8:**
  - `-G` (`VCDEC_OUT_EARLY`);
  - "Start:" lines in every report and for each Multi decoder;
  - a new clip, flat: 1920x1080, one colour, no B frames, as Reel Edit's
    clips;
  - a new Obey file, Start (ResultS): each clip with the wait, then with
    `-G`, then hd `-G -E` and `-G -M 2`, every picture checked.
- **Tests:**
  - the start with the wait and with `-G`, also with bulk transfers;
  - VCDecTest's runs, including `-G -M 2`;
  - 3 mutants caught.

## Release 0.2.18 (2026-10-22)

The GitHub release `v0.2.18`: devkit 0.2.18 (vcdec 0.4.7, vcenc 0.1.5,
hevcdec 0.1.14) and VCDecTest 0.3.7. Everything since v0.2.17 is below:
direct output (SMEMProbe 0.1, vcdec 0.4.5), one shared-memory service per
program (0.4.6), and a picture after the end of the stream (0.4.7). The
devkit README now says up to three 1080p decoders at once. The text is
`release-notes/v0.2.18.md`.

## vcdec 0.4.7: a picture after the end of the stream (2026-10-22)

VCDecTest 0.3.6's Multi on a Pi 4 (gpu_mem=128), with vcdec 0.4.6:

- **Three 1080p decoders at once:** all three decoded all 150 pictures
  right, 60 a second together, every one direct.
- **The small clip with 2, 3 and 4 decoders:** every decoder had direct
  output, so one shared SMEM service works.
- **One picture short:** in the 3- and 4-decoder runs, one decoder reached
  its end with 59 of 60 pictures, none wrong. That never happened with
  bulk transfers, which come in order. With direct output, the empty EOS
  buffer can come back before the last picture, and vcdec ended the
  stream there.

Changes in 0.4.7:

- **vcdec (rule 10):**
  - a picture that comes after the empty EOS is put before it, and
    `stats.after_eos` counts these;
  - with direct output, the end waits up to 20 cs while fewer pictures
    have come back than access units were sent since the last flush or
    create (a stream whose access units don't each make a picture only
    waits that long at its end).
- **The fake:** `zc_eos_early` sends the EOS before the last picture,
  which follows on its own 15 cs later. It reproduced the Pi's 11-of-12.
- **Tests:** the new case, and 4 mutants caught (no reordering, no wait,
  access units not counted, too short a wait). One survives: the counts
  not reset at a flush. That only makes the end wait 20 cs longer.
- **VCDecTest 0.3.7:** Multi lists the missing pictures and says when
  pictures came after the EOS.

## vcdec 0.4.6: one shared-memory service for the program (2026-10-22)

VCDecTest 0.3.5 on a Pi 4 (gpu_mem=128), with vcdec 0.4.5:

- **Direct output works:** every picture of the three clips came direct and
  was right, including holding pictures and seeking after the end.
- **1080p speed, direct against bulk:** 82.4 against 79.7 pictures a
  second copied out, 85.7 against 81.0 held and read. The pictures'
  transfers no longer cost the ARM anything ("queued: 0").
- **Two 1080p decoders now work at once:** 150 pictures each, 58 a second
  together. Before, the second waited for the first to finish. The
  firmware no longer keeps a copy of each decoder's output buffers in
  gpu_mem, and that freed the room. A third still has no room.
- **A third connection to the firmware's SMEM service was refused**
  ("Error status returned by VCHIQ core"). Each decoder opened its own,
  so a program's third and fourth decoders fell back to bulk transfers
  (they still worked).

Changes in 0.4.6:

- **vcmmal:**
  - the program now has one SMEM service, on a VCHIQ connection of its
    own with a 76-byte RMA block for its callback;
  - the first `vcm_smem_open` opens it and the last `vcm_smem_close`
    closes it; imports are the VideoCore's, not a connection's;
  - `vcm` keeps only `smem_open` (its reference) and `smem_handle`.
- **The fake:**
  - it tells the service's RMA block apart from a decoder's by its size;
  - it refuses a second SMEM service in one program;
  - cleaned() checks that the block is freed.
- **Tests:** 3 mutants caught (the service closed at the first close, a
  service for each decoder, the block not freed).
- **VCDecTest 0.3.6:** the ReadMe asks for Multi again.

## vcdec 0.4.5: direct output (2026-10-22)

SMEMProbe 0.1 worked on a Pi 4: through the VideoCore's shared memory
service, the decoder wrote all 30 test pictures straight into ARM memory,
none by bulk transfer, every one within rounding of FFmpeg's. At 1080p it
ran at 96 pictures a second against vcdec's 93 with bulk transfers, so
decoding is the limit. What changes is that 3 MB per 1080p picture no
longer crosses VCHIQ, and the firmware no longer keeps its own copy of
the output buffers in gpu_mem. vcdec now works that way by default.

- **vcmmal (shared by vcdec and vcenc):** the SMEM service, moved here from
  SMEMProbe: `vcm_smem_open`, `vcm_smem_import` (any memory of ours by its
  physical address, imported by the uncached bus alias), `vcm_smem_free`
  (no reply waited for, as Linux), `vcm_smem_close`. Replies are matched
  by transaction, and the VideoCore's own messages are dropped.
  `vcm_param_set` sets a port's 32-bit parameter and says whether it was
  refused.
- **vcdec (rule 9):**
  - each output buffer, pool or PCI memory, is imported when it is made,
    and its import is freed before the memory;
  - `MMAL_PARAMETER_ZERO_COPY` is set on the output port each time the
    component is created (also after the end of a stream and for a seek
    after it);
  - each buffer goes to the decoder with its handle as the data, and a
    picture back with `is_zero_copy` needs no receive;
  - a picture that comes without it is received by bulk transfer, as
    before;
  - with no service, an import refused, or the setting refused, the
    decoder works as before (said in the log);
  - closing frees every import, held pictures' included, then closes the
    service.
- **API:** `VCDEC_NO_DIRECT` turns it off. `vcdec_stats` gains `direct_on`
  and `direct` (pictures that came that way), so rebuild against the new
  header.
- **VCDecTest 0.3.5:**
  - `-D` (no direct output);
  - a "Direct output" line in each report, and a direct count for each
    Multi decoder;
  - a new Obey file, Direct, which checks the three clips, holds hd's
    pictures to the end and seeks after it, then times hd with and
    without direct output (ResultD).
- **SMEMProbe 0.1.1** uses vcmmal's SMEM code instead of its own copy. It
  gives the buffers' memory, not their handles, when zero copy is
  refused.
- **The fake VideoCore:**
  - an SMEM service for each decoder;
  - zero copy reset when a component is created again;
  - `zc_bulk_every` (some pictures by bulk all the same);
  - `smem_chatty` (replies to FREE, and the VideoCore's own messages,
    before an import's reply too);
  - a check that, without zero copy, an output buffer's data is memory;
  - each PCI block's physical address now packed below 1 GB (before,
    blocks after the 32nd were above it).
- **Tests:**
  - every whole-decode case runs twice, with direct output and with bulk
    transfers;
  - new cases: no service, imports refused, zero copy refused, some
    pictures by bulk, a chatty service, zero copy refused by the decoder
    created again for a seek after the end, and direct output through a
    format change and a seek after the end;
  - cleaned() checks that no service or import is left;
  - 8 mutants caught. One survives: dropping the cache clean of a buffer
    before its import, which the fake can't see because it models no
    dirty lines.

## SMEMProbe 0.1: zero copy through the VideoCore's shared memory (2026-10-22)

Linux keeps decoded frames out of the VCHIQ link altogether. Its
vc-sm-cma driver gives the firmware's "SMEM" service ordinary memory by
bus address and gets a handle back. MMAL ports set to zero copy then take
that handle in each buffer's data field: the decoder writes into the
memory itself, and nothing is bulk-transferred. The firmware also keeps no
copy of the buffers in gpu_mem. RISC OS has no client for that service.
The owner chose to try it.

- **`tools/smemprobe`:**
  1. opens "SMEM" (version 1, at least 0) on VCHIQ;
  2. imports 64 KB of a Physical Memory Pool by its uncached bus alias
     (&C0000000 + physical), then frees it;
  3. decodes a 360p clip with `MMAL_PARAMETER_ZERO_COPY` on
     ril.video_decode's output and imported pools as its buffers, every
     picture checked against FFmpeg's (exact or within rounding), saying
     how many came back zero copy and how many by bulk transfer (which it
     also handles, if the firmware ignores the setting);
  4. times a 1080p clip that way, then through vcdec.
- **The SMEM messages** are written from vc-sm-cma's layouts (`vc_sm_defs.h`;
  no code copied): {type, transaction} then the body. IMPORT = 8
  {non-cached, bus address, size, id, allocator, name[32]} gives
  {transaction, handle}. FREE = 4 {handle, 0} has no reply.
- **The fake VideoCore** gains the SMEM service (imports by bus address,
  mapped back to the program's pools), `PORT_PARAMETER_SET` for zero copy,
  and zero-copy output: pictures written into the imported memory, sent
  back with `is_zero_copy` and no bulk transfer. `zc_refuse`,
  `smem_present` and `smem_refuse_import` give the refusals.
- **Tests:** smemprobe_test runs all four steps, a picture within
  rounding, zero copy refused (bulk instead, said), no SMEM service, and
  imports refused. Each run checks everything is freed and closed.
  6 mutants caught: the buffer's address instead of its handle, no cache
  invalidate, the physical address without the alias, no free, bulk
  counted as success, the fake not writing.

## Release 0.2.17 (2026-10-21)

The GitHub release `v0.2.17`: devkit 0.2.17 (vcdec 0.4.4, vcenc 0.1.5,
hevcdec 0.1.14) and VCDecTest 0.3.4. Everything since v0.2.15 is below:
the VideoCore's memory given back (0.2.16), the shared MMAL connection
(0.4.4 / 0.1.5), and the Multi and Exit tests. The text is
`release-notes/v0.2.17.md`.

## vcdec 0.4.4, vcenc 0.1.5: one MMAL connection for both (2026-10-21)

Done for maintainability, at the owner's request (the hot-path review).
Nothing they do changes.

- **What moved:** vcenc began as a copy of vcdec's VCHIQ/MMAL code, and
  the two files shared 517 identical lines. Every fix had to be made
  twice: the exit clean-up was the latest, and copies had begun to drift
  (vcenc's `pmp_free` handled an empty pool, vcdec's didn't). That code
  is now `vcdec/vcmmal.c` and `vcmmal.h`, used by both:
  - the SWIs and the time;
  - the log and failing;
  - PCI memory and Physical Memory Pools;
  - the RMA callback, connecting and closing;
  - messages, replies and bulk transfers, events with long data;
  - the component and its ports.
- **What stayed:** each file keeps what is its own (vcdec: the pictures,
  zero copy, flushes, the end of the stream; vcenc: the encoder's settings,
  pictures in, packets out), and holds a `vcm` for its connection.
  The public API (`vcdec.h`, `vcenc.h`) is unchanged. vcdec.c went from
  1447 to 884 lines and vcenc.c from 1238 to 722; vcmmal.c is 552.
- **What differed** is now a parameter: the component's name in
  messages, the pools' name, whether a pool must be user-writable (vcenc)
  or may be read in SVC mode (vcdec), whether pools are logged, and
  whether they're cacheable.
- **Checked:** vcdec_test's and vcenc_test's whole outputs (every log
  line, through the fake VideoCore) are identical before and after, and
  every host test passes. `libvcdec.a` now holds vcmmal.o too; the build
  scripts, the devkit's check and the host tests' builds include it.

## devkit 0.2.16, vcdec 0.4.3, vcenc 0.1.4, hevcdec 0.1.14, VCDecTest 0.3.4: VideoCore memory given back (2026-10-20)

VCDecTest 0.3.3's Multi on a Pi 4 (gpu_mem=128): a decoder takes its share
of the VideoCore's memory as its stream starts, and one 1080p decoder
fills it. A second opens without an error and then sends nothing until
the first is closed. With four open none started; at six the VideoCore
stopped answering and the machine locked up. Earlier the same day, every
decoder was refused (ENOMEM): memory still held by decoders a program
had left open, which on RISC OS nothing frees until a restart.

- **vcdec 0.4.3, free at the end:** once the end of the stream is taken
  (VCDEC_EOF), the decoder is destroyed, so its memory is free while the
  caller keeps vcdec open. A flush creates it again, as after any EOS
  (`stats.freed_at_end`). An EOS with nothing before it frees nothing (no
  decoder memory was taken).
- **Closed at exit:** vcdec, vcenc and hevcdec register an `atexit`
  handler at their first open that closes whatever is still open, with
  pictures still held. The handlers are `vcdec_close_all`,
  `vcenc_close_all` and `hevcdec_close_all`. They are public, so a
  program can call them from its own handler for the signals that end
  it: UnixLib runs no `atexit` handlers then (Escape, a crash).
- **vcdec's stall message:** with gpu_mem of 128 or more it now says the
  VideoCore has no memory left for the decoder (another decoder open, or
  one left behind). It no longer says "1080p needs gpu_mem=128".
- **VCDecTest 0.3.4:**
  - `-X n` exits after n pictures without closing. The Exit Obey file
    (ResultX) runs three of those, then a whole decode.
  - Multi goes to 3 decoders at 1080p and 4 at 360p (6 at 1080p wedged
    the VideoCore).
- **The fake VideoCore:**
  - With multi, each decoder takes its memory at its format change, and
    `multi_room` have it. One that starts with none left keeps its input
    and sends nothing until one of those is destroyed, as on the Pi.
  - `fake_gpu_mb` sets what the firmware reports.
  - Blocks: 160, closer together in multi.
- **Tests:**
  - Whole decodes check the decoder was destroyed at its end.
  - Multi with room for two (the third starts when the first ends, all
    right).
  - Multi with room for one and four decoders (the fourth waits past 5 s
    and says why).
  - `--exit` runs of vcdec_test (two decoders open, a picture held),
    vcenc_test and hevcdec_test, each checked after the libraries'
    handler.
  - `--exit-app`: VCDecTest `-X`.
  - 8 mutants, all caught.

## VCDecTest 0.3.3: several decoders at once (2026-10-20)

Reel Edit (MLT) keeps several clips open, each with its own `h264_vchiq`
decoder, and asked how many the Pi 4 can have open at once and what each
costs. It has never been measured: every Pi run so far had one decoder.

- **VCDecTest `-M n`:** n decoders open at once, each decoding the whole
  clip: on each turn, each is fed until its input is full and one
  picture is taken from it, held and given back (zero copy, 6 output
  buffers, as `h264_vchiq`). For each decoder: whether it opened, the
  pictures right, wrong and missing, its pools (MB). Then the pictures a
  second together. A decoder that fails is closed, and the others go on.
- **The Multi Obey file** (ResultMulti): 1, 2, 3, 4 and 6 decoders on
  the 1080p clip, then 4 and 8 on the 360p one.
- **The fake VideoCore** (`tests/host/mmaldecode_test.c`) can now be
  several decoders: with `multi`, each RMA stub claimed starts a
  decoder's state, and the SWIs that name a service handle or a stub
  switch to it. The memory, PCI blocks and pools stay shared.
  `multi_room` decoders fit. The ones after either keep their input and
  send nothing (as one 1080p decoder at gpu_mem=64 on the Pi), or have
  their create refused (`multi_full_way`). Which of these the Pi does is
  what Multi will show.
- **Tests:** -M 3, -M 1, the third stalling (closed after vcdec's 5 s,
  the other two right), the third refused at open, and a picture within
  rounding in each of two decoders. The decoders are checked to have
  overlapped. Every mutant was caught: one picture a turn, release,
  checksum, the close on failure, the fake's switch, the fake's full
  decoder, the result.
- vcdec and the devkit are unchanged.

## Built on GitHub with riscos-crossdev (2026-10-17)

- **`.riscos-deps`** pins riscos-crossdev v1.8.1, whose container image
  GitHub builds in.
- **`.github/workflows/riscos-build.yml`** (from riscos-crossdev's `ci/`):
  every push and pull request runs `ci/build.sh` and keeps `dist/`.
- **`.github/workflows/riscos-deps-update.yml`:** once a day, a pull
  request when riscos-crossdev has a newer release, built with it.
- **`ci/build.sh`:** `./build.sh`, then riscos-crossdev's checks on every
  program linked (the tool build scripts keep their ELFs in `KEEP_ELF`)
  and on libvcdec.a and libhevcdec.a, and its unaligned-cast check on our
  sources (`ci/unaligned-safe` lists the casts checked by hand).
- **`common/toolchain.sh`:** every build script finds the RISC OS
  compiler and elf2aif there: `$RISCOS_TOOLCHAIN` (riscos-crossdev), else
  `CROSS`/`ELF2AIF` as before, else `~/gccsdk/env`. No path is assumed.
- **`build.sh`** also builds the devkit, and skips (saying so) the zips
  whose clips need what the image lacks: MMALDecode and VCDecTest
  (libx264), HEVCTest (libx265, `FFMPEG_TARBALL`).

## devkit 0.2.15, hevcdec 0.1.13, HEVCTest 0.1.14: HEVC frames given back to RISC OS (2026-10-13)

Users have been running out of logical address space ("Unable to allocate
logical address space"; see AddrSpace). ReelHWAccel has no heap areas of
its own: the test programs' heaps are in their Wimp slots, and each
hardware buffer is a Physical Memory Pool reserving exactly its size. The
big consumer was `hevc_hwdec`'s frame pool at 4K. Measured on the fake
block (FFmpeg + hevc_hwdec, 4-picture clips), 4K 10-bit is 19 pools and
116 MB: about 50 MB of working buffers, plus 16.6 MB per frame. The pool
made a frame whenever none was free and kept them all until the decoder
closed (up to 32), so a player holding pictures decoded ahead kept its
peak for the whole film: 14 frames at 4K 10-bit is about 280 MB.

- **hevcdec 0.1.13: `hevcdec_frame_free`.** A frame no longer wanted goes
  back to RISC OS without waiting: at once if the block has finished every
  picture given so far, otherwise once it has (counted: pictures given,
  pictures finished), since the picture given last may still read it as a
  reference. Checked at hevcdec_decode, _frame_new, _frame_done and
  _finish. A dead decoder keeps its memory, as at close. `hevcdec_stats`
  gains `frames`, `frames_freed` and `frames_bytes` (rebuild with the new
  header: the struct is bigger).
- **hevc_hwdec (patch 0002): `spare_frames`** (default 2). A frame FFmpeg
  and the caller have let go of goes back to RISC OS when more than that
  many are free; 32 keeps them all, as before. The pool reuses the freed
  places.
- **HEVCTest 0.1.14: `-G`** gives every frame back as soon as no picture
  to come refers to it, before the next picture is given (as FFmpeg
  frees). The GiveBack Obey file (ResultG) does it pipelined, every
  picture checked, at 1080p and 4K, for the Pi.
- **Tests:**
  - The fake block now checks that the references are still there, and
    still the same pictures, when phase 2 finishes, not just when it
    starts (the block reads them throughout).
  - hevcdec_test: `-p -G` and `-P 5 -G` on every trace with a slow
    phase 2.
  - FFmpeg: `-spare_frames 32` against `0` (every picture exact, frames
    remade, no higher peak).
  - hevc_hw_test (output_hw, a 12-picture queue): hevcdec's frames drop
    from 15 to 7 once the queue empties.
  - The fake reports allocations and peak KB.
  - Mutants caught: freeing at once (79 failures), waiting one picture
    too few (18), hevc_hwdec never giving back (6).

## v0.2.14: devkit 0.2.14, vcenc 0.1.3, h264_encvchiq, VCEncTest 0.1.3 (2026-10-12)

riscos-ffmpeg released the encoder in riscos21 / Reel 0.1.28 (their
FFmpeg/handoffs/2026-10-12-reelhwaccel-encoder-released-riscos21). On the
owner's Pi 4, the Convert window converted a 1280x544 trailer with AAC at
3.4x real time with h264_vchiq decoding and the encoder, 2.2x with ARM
decoding, and 0.66x with libx264 veryfast. Every output played.

VCEncTest 0.1.2 on the Pi (ResultC): constant bit rate is refused every
way, at the enables (2 and 4, on new encoders) and on the running encoder
(EINVAL). So `-c` gives variable, the same streams byte for byte. Variable
holds the rate on real content: 1080p30 at 8 Mbit/s gave 8.04, and 720p at
3 Mbit/s gave 3.09.

- The encoder is renamed **`h264_encvchiq`** (riscos-ffmpeg's request; the
  decoder stays `h264_vchiq`): the codec's name, `ff_h264_encvchiq_encoder`,
  `h264_encvchiq_encoder_deps`, CONFIG_H264_ENCVCHIQ_ENCODER and the class.
  The patch is now `0003-avcodec-h264_encvchiq.patch`.
- **Profiles by name:** FFmpeg 5.1's `profile` option names none for H.264
  (`-profile:v main` failed), so the encoder has its own: `baseline`,
  `constrained_baseline`, `main`, `high`, or the numbers.
- **vcenc 0.1.3:** with VCENC_CBR, one encoder: variable at the enables,
  constant (2, else 4) tried on the running encoder. 0.1.2 made three
  encoders first, about 6 cs at open, for nothing on the Pi 4.
- devkit 0.2.14 carries all of this. VCEncTest 0.1.3 links vcenc 0.1.3.
- Tests: the fake refuses rate control on the running encoder by default,
  as the Pi did. The FFmpeg tests use the new name, `-profile:v main` on
  the command line (checked in the SPS the fake made), and
  `profile=constrained_baseline` through libavcodec. Mutant caught: the
  private profile ignored (High came out where Main was asked for).

## vcenc 0.1.2, devkit 0.2.13, VCEncTest 0.1.2: constant bit rate made again each way (2026-10-12)

VCEncTest 0.1.1's Options on the Pi 4: `-i` passes (every keyframe given
its SPS and PPS, 4 of 4), and 2 Mbit/s on its own is fine. `-c` still
failed: after the input's enable was refused with rate control 2, the
encoder refused every enable after it, 4 and then even 1 (variable),
which opens normally on a new encoder.

- vcenc 0.1.2: with VCENC_CBR, each way is tried on a new encoder
  (destroyed and made again after a refused enable): 2 before the
  enables, 4 before them, then 1 before them and 2 (else 4) set once the
  ports are running. `rate_control` says which took, and
  `rate_control_running` whether it was set while running. Without
  VCENC_CBR nothing changes.
- devkit 0.2.13: vcenc 0.1.2 (the patches are as in 0.2.12, apart from
  the wording of rc_constant's help).
- VCEncTest 0.1.2: the report says "set once running"; a CBR Obey file
  (ResultC) runs constant at 360p, 720p and 1080p beside variable at the
  same bit rates, to see whether constant holds the rate.
- Tests: the fake encoder now refuses every enable after a refused one,
  until it's made again (as the Pi), and refuses 4 at the enable too.
  Scenarios: three encoders and constant once running, 4 taken on the
  second encoder, constant refused every way. Mutants caught: no
  fallback, constant never set while running, 4 never tried, the encoder
  not made again.

## vcenc 0.1.1, devkit 0.2.12 (the h264_vchiq encoder), VCEncTest 0.1.1 (2026-10-12)

VCEncTest 0.1 on the Pi 4: every run in Test, Speed and Verbose passed.
Each stream decoded back with vcdec at a luma PSNR of 33 to 52 dB, and
FFmpeg's own decoder plays Stream360 and Stream1080 (High; levels 3.1 and
4.0). 1080p30 encodes at 72.6 frames a second and 720p at 156; copying a
1080p frame in takes 3.6 ms from a pool and 12 ms from PCI memory. The
SPS and PPS come as soon as the output has buffers (CONFIG, with
FRAME_END and pts 0). Two runs in Options failed:

- vcenc 0.1.1: with INLINE_HEADER the firmware sends the SPS and PPS as a
  CONFIG buffer of their own before each later keyframe. vcenc now keeps
  them, and with VCENC_INLINE_HEADERS puts them at the start of every
  keyframe's packet (the first one included); `headers_repeated` counts
  them.
- vcenc 0.1.1: constant bit rate (RATECONTROL 2) made the input's enable
  fail with EINVAL. vcenc now falls back to 4 (constant, skipping frames),
  then 1 (variable); `rate_control` says which it got.
- The h264_vchiq encoder (`ffmpeg/vchiqenc.c`, patch 0003, applied after
  0001, before or after 0002): YUV420P frames to Annex B packets with
  their pts (dts = pts, no B frames). The SPS and PPS are the extradata
  with global headers, otherwise at the start of the first packet. pict_type
  I forces a keyframe. b and g default to 0 (vcenc's 10 Mbit/s and the
  encoder's interval); profile, level, rc_constant, repeat_headers, qp_min,
  qp_max, in_buffers, pci_memory and gpu_mem_check are supported.
  Registered among the hardware encoders, so it's never the default.
- devkit 0.2.12: vcenc in libvcdec.a, vcenc.h, patch 0003, and how to use
  them in the README.
- VCEncTest 0.1.1: reports the rate control it got. Options now runs
  constant and 2 Mbit/s each on their own too, and constant at 720p.
- Tests: the fake encoder (now `tests/host/fake_vcenc.c`, and a library
  for FFmpeg's tests) behaves as the Pi did: CONFIG at the first output
  buffer, again on its own before later keyframes, constant refused at
  the input's enable. `tests/host/ffmpeg/enc_run.sh` builds FFmpeg with
  0001 and 0003. `vchiqenc_test` covers packets, pts, keyframes, headers
  both ways, settings, a slow encoder, an error, a quiet encoder (open
  fails) and sizes refused. The ffmpeg command writes raw YUV to .h264
  (headers first) and to MP4 (an avcC, no start codes). Mutants caught:
  no CBR fallback, or straight to variable; a repeated CONFIG given out;
  headers not put in front; in FFmpeg, a frame dropped when the input is
  full, no headers in front, pict_type ignored, no dts, no extradata, g
  ignored.

## vcenc 0.1, VCEncTest 0.1: H.264 encoding on the VideoCore (2026-10-12)

The next step after decoding: the VideoCore's H.264 encoder, for FFmpeg
(and so for recording or converting video on RISC OS). Not yet tried on a
Pi: VCEncTest 0.1 is its first run there.

- vcenc (`vcdec/vcenc.c`, `vcenc.h`, in libvcdec): the firmware's
  ril.video_encode over VCHIQ and MMAL, with vcdec's Pi-proven transport
  (buffers numbered from 1, each receive queued as its message arrives,
  contiguous cacheable pools or PCI memory, data of up to 128 bytes in the
  message). Set up as Linux's bcm2835-codec sets the encoder: I420 input
  in whole rows (width to 32, height to 16, the edges repeated into the
  padding, the picture's size as the crop), profile and level (the level
  chosen from the size, rate and bit rate unless given), bit rate,
  variable or constant, keyframe period, quantiser limits, SPS and PPS
  before keyframes, timing in the SPS. A program polled from null events
  sends pictures until the input is full and takes packets: whole access
  units in order with their pts, the SPS and PPS first on their own
  (CONFIG), keyframes flagged, a keyframe on request. Up to 1920x1088;
  1080p needs gpu_mem=128.
- VCEncTest 0.1 (`tools/vcenctest`): test pictures encoded as a program
  would, the stream checked (SPS and PPS first, order, pts, keyframes),
  kept with -w, and with -d decoded again by vcdec and compared (luma
  PSNR). Obey files: Verbose (every MMAL message), Test (360p, 720p,
  1080p), Options (each setting), Speed.
- Tests: `tests/host/vcenc_test.c`, a fake ril.video_encode on the fake
  VCHIQ (which now models a write-back cache: a picture not cleaned out
  of a cached pool isn't what the VideoCore reads): every packet's
  picture checked by its Adler-32, edges in the padding, pts, keyframes
  and headers; a slow encoder that holds inputs (input full), late
  receives, units in two pieces with the pts on either, bigger output
  buffers, settings refused, an encoder that goes quiet or reports an
  error, bad calls; VCEncTest on the fake. Mutants caught: no cache clean
  before a transmit, padding not repeated, short data ignored, a packet
  per buffer, pts or key flag lost, no keyframe request, no inline
  headers, no buffer growth, input not marked busy.
- devkit/build.sh (for 0.2.12, not built yet): libvcdec.a with vcenc,
  and vcenc.h.

## hevcdec 0.1.12, HEVCTest 0.1.13: converting into each kind of memory, timed (2026-10-12)

Reel's halved 4K 10-bit conversion straight into its VideoOverlay buffer
takes about 18 ms (riscos-ffmpeg's opt11/opt12 logs, block busy or
idle); HEVCTest -K's into cached memory, 9.3 ms. The overlay's memory is
probably not cacheable, and the conversion writes it column by column:
64-byte pieces of every output row in turn.

- hevcdec_conv_half: row by row too (HEVCDEC_CONV_ROWS: each output row
  written left to right across the columns), and hevcdec_convert_benchmark
  bits 0 for the halved conversion, either way. hevcdec_frame_to_i420_half
  is unchanged (column by column).
- HEVCTest -O (the Memory Obey file, ResultO): the last picture converted
  30 times into cached memory, a dynamic area that isn't cacheable but is
  bufferable, one that's neither, and a VideoOverlay buffer (YV12, as
  Reel makes it; HEVCTest becomes a Wimp task for it): 1:1 to 8-bit (up
  to 1920x1088) and halved, column by column and row by row, and a plain
  copy of the halved picture from cached memory; each checked against the
  cached column-by-column result. -q's line names hevcdec's version as
  such.
- Tests: hevcdec_conv_test now covers the halved row order (random
  windows); hevctest -O on the host (cached, the two areas as ordinary
  memory, no overlay), every way the same pictures. Mutant caught (the
  last chroma row not written row by row).

## devkit 0.2.11: hevc_hwdec honours skip_frame (2026-10-06)

riscos-ffmpeg asked (FFmpeg/handoffs/2026-10-06-reelhwaccel-skip-nonref-request):
at 4K 10-bit 60 fps and about 40 Mbit/s the block only just keeps up, so
once Reel falls behind it can't catch up; drop_before saves the ARM's
conversion but not the block's decoding.

- hevc_hwdec: the caller's skip_frame is passed to the inner HEVC
  decoder before each packet (it wasn't at all: one of the audit's low
  items). At AVDISCARD_NONREF FFmpeg 5.1's decoder drops non-reference
  NAL units (ff_hevc_nal_is_nonref) before parsing, so those pictures
  never reach the block.
- The count: the read-only option "skipped" (non-reference pictures'
  first slices in the packets decoded while skip_frame >= NONREF), and
  "N non-reference pictures skipped (skip_frame)" at close (verbose).
- hevcdec unchanged (0.1.11); HEVCTest unchanged (0.1.12).
- Tests: -skip_frame noref on small and small10: exactly the hevc
  decoder's pictures with the same skip_frame, the fake given only
  those, the count logged; set part way through output_hw (as a player
  behind would): every picture shown or skipped, the count read through
  the option. hevc_hw_test's freed-context check now starts once the
  context is gone (its own closing messages are fine). Mutants caught:
  skip_frame not passed, not counted.

## hevcdec 0.1.11, HEVCTest 0.1.12, devkit 0.2.10: once a picture, and without waiting (2026-10-05)

riscos-ffmpeg asked (FFmpeg/handoffs/2026-10-05-reelhwaccel-cache-invalidate-per-call):
Reel with the stats panel made two or three conversion calls a picture,
each cleaning and invalidating the whole frame; and at 4K 10-bit 60 fps,
once behind, every picture it converted was still in the block.

- hevcdec: a frame is cleaned and invalidated once after the block has
  written it (a flag, cleared when the frame is given to the block
  again), not on every conversion call. The program only reads frames,
  so nothing it caches between conversions goes stale.
- hevcdec_frame_done: whether a picture is decoded, without waiting
  (polling the phases as the other calls do).
- hevcdec_stats: convert_waits and cs_convert_wait (conversions that
  waited for their picture), cache_cleans.
- HEVCTest 0.1.12: says how many cleans and conversion waits there were;
  pipelined runs ask hevcdec_frame_done before each wait and count the
  pictures not yet decoded (-Q, for the host tests: checks a picture it
  called done is then not waited for).
- Host tests: one clean per picture decoded in a checked run (1:1,
  halved, 8-bit); frame_done with slow phases (some not done, none
  waited for after done) and quick ones (some done). Mutants caught: the
  flag not cleared on resubmission (stale pictures through the fake's
  caches), a clean on every call, frame_done always 1, always 0.

## hevcdec 0.1.10, HEVCTest 0.1.11, devkit 0.2.9: fixes from a code audit (2026-10-04)

A code audit of the HEVC side (also reported by riscos-ffmpeg's own
audit: FFmpeg/handoffs/2026-10-04-reelhwaccel-hevc_hwdec-audit) found:

- hevc_hwdec: hevcdec logged through the outer AVCodecContext, which is
  freed before hevcdec closes when a caller keeps output_hw frames (as
  Reel does): a use-after-free on every such close. hevcdec's messages
  now go through the shared object, without a context once the decoder
  is closed.
- hevc_hwdec: fill_dpb_entries took every one of FFmpeg's 32 DPB places
  marked as a reference into V4L2's 16-entry list; a damaged stream could
  overrun it into the decoder's own pointers. More than 16 now refuses
  the picture (AVERROR_INVALIDDATA).
- hevc_hwdec: the slices of a picture whose header failed after
  start_frame stayed for the next end_frame, which could send a freed
  packet's slices with another picture. Slices and end_frame are now
  taken only for start_frame's own picture (by its number); otherwise
  the picture is refused and FFmpeg lets go of its frame. A frame never
  given to the block is flagged, not given out as decoded. Flush resets
  the picture in hand.
- hevc_hwdec: weighted prediction tables filled for 16 references (15).
- hevcdec: rpivid reuses its motion-vector buffers (per frame slot) and
  bitstream copies at the size they were made for; a stream getting
  smaller then bigger again (with the decoder kept: its frames fit) had
  the block write past them. A size change now restarts rpivid after
  the pictures in flight finish, as Linux's driver does.
- hevcdec: the slice buffer ring moved on before a picture was
  accepted, so a picture refused in pipelined mode let the next one take
  the buffer of a picture phase 1 had still to read.
- hevcdec: pictures are checked as Linux's control core would (at most
  16 DPB entries and references, references inside the DPB, slices no
  longer than their data) before rpivid indexes its arrays with them.
- hevcdec: hevcdec_frame_to_i420 (now returning a result) and _16 check
  their window as _half does; _half's check can't overflow; a frame the
  block may still be writing (the decoder stopped) isn't converted.
- hevcdec_conv: halving 10-bit, a 2x2 sum of 4088 or more rounded to
  256 and wrapped to 0 (the brightest pixels black): saturated now
  (VQRSHRN, and a clamp). Halving with an odd height to the frame's last
  chroma row read the row below it (past the frame in the last column):
  that row is used twice.
- Tests: hevcdec_conv_test (from the audit's harness: random windows
  against a reference, NEON under qemu and plain C, frames ending at an
  unreadable page, guard bytes); the fake identifies pictures by all
  their slices and writes the motion vectors phase 2 would; hevcdec_test
  with a slow phase 1 and a refused picture, window and picture checks;
  FFmpeg: a size change part way (new tiny clip), damaged streams, and
  nothing logged through a freed context. Each caught its mutant (the
  old code for the ring and the size change; NEON and scalar wrapping;
  the row below; the log context kept).

## Release 0.2.8 (2026-10-04)

The first release on GitHub: devkit 0.2.8 (vcdec 0.4.2, hevcdec 0.1.9,
patches 0001 and 0002 for FFmpeg 5.1.10), with the Pi test programs
HEVCTest 0.1.10 and VCDecTest 0.3.2. The code is as below; the README
now describes where it has got to, with the Pi 4 figures.

## hevcdec 0.1.9, HEVCTest 0.1.10, devkit 0.2.8: one copy instead of two (output_hw) (2026-10-03)

Agreed with riscos-ffmpeg (FFmpeg/handoffs/2026-10-03-reelhwaccel-devkit-0.2.7-adopted):
Reel converts each picture when it shows it, straight into the overlay,
instead of hevc_hwdec converting it into an AVFrame that Reel copies again
(and halves, at 4K).

- hevc_hwdec `output_hw`: frames given out unconverted (AV_PIX_FMT_HEVCDEC,
  data[3] the hevcdec_frame, the window in the crop fields), not waited
  for. hevcdec and its frames are now reference counted (one reference
  the decoder's, one each frame in use): a caller's frames outlive
  avcodec_free_context, hevcdec closing with the last.
- hevcdec_frame_decoder(f), and hevcdec_frame_to_i420_half: the window
  halved into the caller's 8-bit planes, each sample the rounded mean of a
  2x2 block (as reelcore_halve_plane), 10-bit means rounded to 8 bits;
  NEON (VPADDL/VPADAL for 8-bit luma, VLD4 for chroma's U and V, two
  unpacked rows for 10-bit); polling between columns as the others.
- HEVCTest 0.1.10: every picture's halved conversion checked against the
  2x2 means of its 1:1 one; -K times the halved conversion too.
- Host tests: hevc_hw_test (libavformat and hevc_hwdec with output_hw, a
  queue of 12 frames as Reel's, each converted 1:1 and halved when shown,
  the last after the decoder is closed): 8-bit, 10-bit and 10-bit cropped
  on the left, exactly FFmpeg's pictures and their 2x2 means, nothing
  left. Mutations caught: rounding dropped, U/V mixed (8-bit and
  10-bit), the second row not read, hevcdec closed with frames still
  held, frames never letting go.

## devkit 0.2.7: hevc_hwdec's drop_before (2026-10-03)

riscos-ffmpeg asked (handoff 2026-10-03-reelhwaccel-hevc_hwdec-drop_before-request):
at 4K, Reel fell behind and set skip_frame, so the block was given only
keyframes, when the block wasn't the limit; the ARM's conversion of
pictures that would be thrown away as late was.

- hevc_hwdec: `drop_before` (int64 pts in pkt_timebase, default
  INT64_MIN), as their h264_vchiq patch 0022: a picture with an earlier
  pts is decoded by the block but not converted and not given out (also
  a held pipelined picture that has become late, and at the end of the
  stream); the count is logged at close (verbose).
- Host test: -drop_before at the 8th pts of small: the 13 later pictures
  given out, exactly the hevc decoder's last 13, all 20 decoded by the
  (fake) block, the count logged, pipelined and not; the option ignored
  (mutation) fails it.
- hevcdec unchanged (0.1.8).

## hevcdec 0.1.8, HEVCTest 0.1.9, devkit 0.2.6: the block kept busy during conversion (test zip, 2026-10-03)

The hot paths, looked at (project doc reelhwaccel-hevc-hotpaths.md):
hevcdec saw a phase finish only when the program next called it, so in
a player (hevc_hwdec, pipelined) phase 1 of the next picture finished
early in the conversion of this one, phase 2 didn't start until after
it, and the program then waited all of phase 2: each picture cost the
conversion plus phase 2 rather than the longer of the two. HEVCTest
0.1.8's pipelined checked runs showed it (phase times of 112/126 cs per
60 1080p 10-bit pictures against 11/19 cs unchecked).

- hevcdec: the conversions call back between columns (or every 64
  rows), and hevcdec polls the block there and once before, so the next
  phase starts during the copy. `hevcdec_stats.waits`: how many times
  the program had to wait.
- hevcdec_conv.c rewritten as one function with an order: column by
  column (the default), row by row, column by column with PLD 8 rows
  ahead, or (10-bit) through a row buffer (0.1.7's). Whole 10-bit rows
  are unpacked straight into the planes: luma to 8-bit with VST3 of the
  narrowed fields; chroma with VLD2 of the word pairs (U = a0 a2 b1, V =
  a1 b0 b2) and VST3 into U and V, 16-bit or 8-bit.
- `hevcdec_convert_benchmark` and HEVCTest -K: a picture converted 30
  times each way, timed, each way's output compared with the default's;
  the Convert Obey file (1080p and 4K, 8-bit and 10-bit; ResultC).
  HEVCTest prints how many times the program waited.
- Host tests: pipelined with phases of 2 and 3 polls, the program waits
  at most twice a clip (without the polling, every picture); -K on every
  clip (cropped ones included) gives the same pictures every way.
  Mutations caught: no polling during conversion, V's fields in the
  wrong order, 8-bit luma or chroma narrowed wrongly, row order reading
  the wrong row.

## hevcdec 0.1.7, HEVCTest 0.1.8, devkit 0.2.5: 10-bit and 4K (test zip, 2026-10-03)

- hevcdec: `config.bit_depth` 10 (Main 10). Frames are
  V4L2_PIX_FMT_NV12_10_COL128, as rpivid_video.c sizes them: the same
  128-byte columns, each row 32 little-endian words of three 10-bit
  samples (96 luma, or 48 U,V pairs), the width up to whole columns of 96.
  `hevcdec_frame_to_i420_16` gives 16-bit samples (FFmpeg's YUV420P10);
  `hevcdec_frame_to_i420` from a 10-bit decoder gives each sample's top 8
  bits. NEON: 8 words into 24 samples with VST3, U and V split with VLD2.
  A picture whose depth isn't the decoder's is refused (UNSUPPORTED).
- hevc_hwdec (patch 0002): 10-bit 4:2:0 too (FFmpeg's HEVC get_format
  offers AV_PIX_FMT_HEVCDEC for YUV420P10), out as YUV420P10, or YUV420P
  with `-output_8bit 1`. A depth change part way is refused (ENOSYS),
  said once. 4:2:2, 4:4:4 and 12-bit are still refused.
- 4K: nothing new in the code (sizes up to 4096x4096 were accepted);
  now tested, on the host and in HEVCTest's UHD Obey file.
- The fake HEVC block writes 10-bit frames when CONFIG2 says 10-bit, and
  checks CONFIG2's luma and chroma depths agree. Host clips small10,
  slices10, odd10 (four and a half columns), crop10 (cropped on the left
  by 16: samples split across words), uhd and uhd10 (3840x2160); in
  FFmpeg the 10-bit clips, a 10-bit cropped clip, `-output_8bit 1`
  against FFmpeg's samples' top bits, a depth change part way, 4K, and
  4:2:2 and 12-bit refused. hevcdec_test matches pictures over the
  trace's output window, so cropped clips can be fed whole pictures.
  Mutations caught: the word's samples in the wrong order, U and V
  swapped, the luma or chroma column offset wrong, the 8-bit shift wrong,
  8-bit columns for 10-bit frames, the last chroma row missed, 8-bit V
  from U, 10-bit given out as 8-bit, the depth not compared on reopening.
- HEVCTest 0.1.8: clips small10, slices10, odd10, crop10, hd10 (Test,
  Pipelined, Speed, Dump), and uhd and uhd10 (the new UHD Obey file:
  checked, timed, timed pipelined, ten frames). 10-bit pictures are
  checked as 16-bit against FFmpeg's, and their 8-bit conversion against
  the 16-bit one.

## vcdec 0.4.2, hevcdec 0.1.6, devkit 0.2.4: never the program's page at &8000 (test zips, 2026-10-03)

riscos-unixlib traced the "code 6" EMT trap to our contiguous memory:
OS_Memory 12 may recommend pages an application slot is using, the
running program's own page at &8000 included. Claiming them makes the
kernel copy the program to another page, so its page at &8000 changes
physical address. ARMEABISupport 1.08 finds programs by that address and
has no service handler (it never sees Service_PagesSafe), so it loses
the program: its stacks are never freed, and a later program given the
old page has no abort handlers and traps at its first stack extension.

- `common/contig.h` (new, shared): reads the page at &8000 (OS_Memory 0:
  page number and physical address), and asks OS_Memory 12 for pages
  wholly below it, else wholly above it (R4-R7). A RISC OS before 5.29
  ignores R4-R7, so the recommendation is also checked by page number,
  and refused if it holds the program's page.
- vcdec 0.4.2 (pools) and hevcdec 0.1.6 (all its buffers) use it, and
  count claims after which the page at &8000 moved anyway
  (`vcdec_stats.app_page_moves`, `hevcdec_stats.app_page_moves`: should
  be 0). hevcdec logs why contiguous memory couldn't be had.
- HEVCTest 0.1.7 and VCDecTest 0.3.2 report the program's page at &8000
  at the start and the end of each run; a move is a failure.
- Host tests: the fake RISC OS has an application page that OS_Memory 12
  will recommend and that a claim moves (with page numbers and addresses
  that differ, so mixing them up shows), honours R4-R7 or (as before
  5.29) ignores them. vcdec_test: the page in the way, near the top
  (room only below), an old RISC OS with it in the way (refused) and out
  of the way, and a move counted; VCDecTest fails on a move. Mutations
  caught: one range only, above only, the page-number check
  dropped, above off by one, the count dropped, the move not a failure.

## devkit 0.2.3: hevcdec's header is hwhevcdec.h (2026-10-03)

- `hevcdec.h` renamed `hwhevcdec.h` (guard HWHEVCDEC_H), so it no longer
  shares a name with FFmpeg's `libavcodec/hevcdec.h`. Patch 0002's
  configure check and `hevc_hwdec.c`'s include follow. Nothing else
  changes: the library is still `libhevcdec.a`, the API still `hevcdec_*`,
  hevcdec still 0.1.5.

## hevc_hwdec in FFmpeg 5.1.10, devkit 0.2.2 (2026-10-03)

HEVCTest 0.1.6 on a Pi 4: every picture right; pipelined, 1080p at 352.9
pictures a second (phase 2 bound, about 2.8 ms a picture), against
222-231 waiting for each.

- `ffmpeg/0002-avcodec-hevc_hwdec.patch` (`ffmpeg/hevc_hwdec.c`,
  `--enable-libhevcdec`): the hwaccel `hevc_hwdec` on FFmpeg's HEVC
  decoder (AV_PIX_FMT_HEVCDEC; FFmpeg parses and keeps the DPB, each
  picture goes to hevcdec as V4L2 stateless controls into a frame of
  hevcdec's), and the decoder `hevc_hwdec` around it giving YUV420P with
  the cropping applied. Refused with ENOSYS (so the caller can use `hevc`)
  for other than 8-bit 4:2:0, over 4096x4096, a size growing part way, or
  no block: at open when the extradata has the SPS, else at the first
  picture. A picture the block fails on is flagged as corrupt and
  decoding goes on. Options `pipelined` and `cached_frames` (both on).
- Tests: `tests/host/ffmpeg/hevc_run.sh` builds FFmpeg with 0001 and 0002
  over the fake HEVC block and checks every picture of each clip against
  `hevc` (pipelined and not, cached and not, -ss, a raw stream, a cropped
  stream, a failed picture, 10-bit and no block refused). It found the top
  and left crop applied twice. 10 of 10 mutations caught.
- The fake HEVC block can fail a chosen picture (HEVC_FAKE_FAIL), and its
  picture hash ignores trailing zero bytes (as raw streams' slices end).
- devkit 0.2.2: adds libhevcdec.a, hevcdec.h, hevc_ctrls.h and the 0002
  patch, link-tested.

## hevcdec 0.1.5 and HEVCTest 0.1.6: the two phases overlapped (test zip, 2026-10-02)

HEVCTest 0.1.5 on a Pi 4: all right. The EMT trap on a quick start from
the Filer happens with NoHW too (no HEVC block, no hevcdec): it's
UnixLib's / ARMEABISupport's stack-guard handling at start-up (the abort
is the stack probe in __riscosify), reported to riscos-unixlib.

- hevcdec: the block's phase 1 of one picture can run alongside phase 2
  of another, as rpivid_h265.c is written for. Claims are now queued and
  granted by hevcdec (one phase 1 and one phase 2 at a time, in order;
  phase 1 only while one of the 3 PU/coefficient buffer sets is free,
  phase 2 giving one back), and the polling moves whichever phase
  finished on to the next claim.
- hevcdec_config.pipelined: hevcdec_decode returns once the picture is
  given to the block; hevcdec_frame_wait for a picture, hevcdec_finish
  for all; converting a picture still being decoded waits for it.
  Without it, as before. hevcdec_stats.cs_wait.
- Each picture's phase 1 command list now has its own buffer until rpivid
  unmaps it, and the slices go through a ring of 3 buffers (phase 1
  reads a picture's last slice from there): with one of each, the next
  picture overwrote them while phase 1 still read them.
- HEVCTest: -p (each picture checked while the block decodes the next),
  -P n (n pictures ahead); Obey file Pipelined (ResultP).
- The fake HEVC block runs its phases as the Pi does: started by their
  last register write, finished later, one of each at a time, reading
  its command list and bitstream as it finishes, and checking that no
  phase 1 writes buffers a phase 2 is still to read. Mutations caught:
  no phase 1 allowance, a phase started while busy, one slice buffer,
  one command list, no limit on pictures given, pipelining ignored,
  converting without waiting.

## HEVCTest 0.1.5: whose is the EMT trap? (test zip, 2026-10-02)

HEVCTest 0.1.4 on a Pi 4: every picture right; converting the 60 1080p
pictures 14 cs with cacheable frames against 174 before (2.3 ms a
picture; uncached, with the NEON conversion, 40 cs); 1080p decoding at
222-261 pictures a second; Repeat fine again. But hevctest started from
the Filer straight after another Obey file stopped once more with
"EMT trap", never within one Obey file.

- hevctest -q: starts, writes a line, stops, without the HEVC block; Obey
  file NoHW (ResultN). The ReadMe asks for NoHW after NoHW, NoHW after
  Speed, Speed after Speed: if NoHW after NoHW fails too, it isn't
  hevcdec's.
- On an exception, hevctest prints UnixLib's __ul_errbuf (RISC OS's
  error number, message and pc) before the backtrace.
- hevcdec is unchanged (0.1.4).

## hevcdec 0.1.4 and HEVCTest 0.1.4: cacheable output frames, NEON conversion (test zip, 2026-10-02)

HEVCTest 0.1.3 on a Pi 4: every picture of every clip right; nothing
written past any buffer's end (so the block doesn't overrun them); the
block idle at close (interrupt control &44); Repeat, 13 runs back to
back, without the start-up crash. 1080p decoded at 222-231 pictures a
second, but converting each picture out of the block's format took
29 ms (174 cs for 60): memory that isn't cacheable, read byte by byte for
chroma.

- hevcdec: output frames cacheable (hevcdec_config.cached_frames, on by
  default), as vcdec's pictures: cleaned after they're zeroed and after
  their guard is written, cleaned and invalidated (the kernel's
  Cache_CleanInvalidateRange ARMop, from OS_MMUControl 2, in SVC mode)
  before hevcdec_frame_to_i420 reads one and before a guard is checked.
  Without the ARMop, not cacheable, as before. hevcdec_stats: cs_cache,
  cached_frames.
- hevcdec_conv.c: the conversion column by column (the frame read in
  order), luma 64 and 16 bytes at a time, chroma split by NEON's VLD2
  (built for NEON: the block is only on the Pi 4).
- HEVCTest: -u (frames not cacheable); says which; Obey file Uncached
  (ResultU) to compare the conversion time.
- The fake HEVC block models the caches: the program's view and the
  block's memory apart, brought together only by the cache maintenance;
  what the program wrote and didn't clean is written back after phase 2.
  A missing invalidate or clean fails the tests.

## hevcdec 0.1.3 and HEVCTest 0.1.3: guard areas (test zip, 2026-10-02)

HEVCTest 0.1.2 on a Pi 4: every picture of every clip exactly right
(Test), 1080p at 230 pictures a second. But hevctest run again straight
after itself sometimes stopped at once: "Fatal signal received: EMT
trap" (a RISC OS exception; ARMEABISupport's code 6 is "not one of
mine"), inside UnixLib's filename translation for fopen at start-up,
before hevcdec runs. Code that runs fine every other time faulting
there points at the new program's memory being changed: the previous
run's buffer pages go back to RISC OS and may be given straight to the
next program, so the block writing anything after it's finished, or
past a buffer's end, would show this way.

- hevcdec: every buffer the block uses (frames, the slice buffer, the
  command list, rpivid's PU/coefficient and collocated buffers) has 16K
  of pattern after it, checked as it goes and by hevcdec_get_stats
  (overruns, overrun_max, overrun_what); written into, it's logged.
  hevcdec_close gives the block 2 cs before its memory goes, and logs
  its interrupt control register.
- HEVCTest: says whether the block wrote past any buffer (a FAILED
  result if so); on an exception, prints RISC OS's error before
  UnixLib's backtrace; new Obey file Repeat (ResultR): hevctest 13
  times back to back.
- Host tests: the fake block can write past its frames; caught and
  reported, the pictures still right.

## Licence: GPL version 2, as Linux's drivers (2026-10-02)

At the owner's request (as riscos-ffmpeg already says it): ReelHWAccel is
under the GNU GPL version 2, without "or later", the licence of Linux's
vchiq-mmal driver. vcdec is a new implementation over RISC OS's VCHIQ
module with its own MMAL client, based on the MMAL message formats as
that driver's headers define them (there's no published specification);
it contains none of the driver's code, but having used the driver as its
reference it is treated as derived from it. hevcdec the same with
Linux's rpivid driver; rpivid_h265.c, included unchanged, keeps its own
"version 2 or later".

- Every file's notice, the ReadMes, the README (with the reasoning) and
  the devkit's README now say GPL version 2; h264_vchiq's vchiqdec.c and
  its patch too.
- tools/hevctrace's patch remade: it was missing hevc_trace.c's clearing
  of DPB slots let go of (in the source since hevcdec 0.1). The traces
  it makes for HEVCTest's clips are unchanged.

## hevcdec 0.1.2 and HEVCTest 0.1.2: pictures without scaling lists right (test zip, 2026-10-02)

HEVCTest 0.1.1 on a Pi 4: with flat scaling lists given (Flat, -s) every
picture of every clip was exactly as FFmpeg decodes it, 1080p included
(240 pictures a second). Test without them still failed, the same way it
had after nowpp's lists were loaded; Dump and Verbose, run after Flat,
were right without -s. So the block keeps its scaling factors from one
decoder to the next and uses them for streams without scaling lists too:
SPS1's scaling bit is set anyway by the PCM fields overflowing into it
(FFmpeg gives 255 and 253 without PCM, as rpi-ffmpeg does for Linux), and
rpivid_h265.c only loads the factors when the SPS enables scaling lists.

- hevcdec: a picture without scaling lists is given flat ones (all 16)
  with a copy of its SPS enabling them, so the factors are loaded for
  every picture.
- The fake HEVC block now behaves as the Pi did: a picture whose phase 1
  doesn't load the factors comes out wrong. (Without the fix it fails
  small, slices and odd and passes nowpp, as HEVCTest 0.1 did.)
- HEVCTest: Flat removed (hevcdec does it now); -s and Dump kept.

## hevcdec 0.1.1 and HEVCTest 0.1.1: why the pictures are wrong (test zip, 2026-10-02)

HEVCTest 0.1 on a Pi 4: the block ran every picture through both phases
with no errors or retries, and 1080p went through at 230 pictures a
second (unchecked). The clip with scaling lists (nowpp) was exactly
right, all 12 pictures. Every clip without them (small, slices, odd,
hd) was wrong from its first picture, and differently from run to run.
odd has no WPP either, so the difference is the scaling lists: with
none, rpivid_h265.c doesn't load the block's scaling factors, and the
block may be reading whatever its factor memory holds.

- HEVCTest: -s gives flat scaling lists (all 16, which is what "no
  scaling lists" means) to pictures without any, so the factors are
  loaded; the same pictures should come out. -d file saves every
  picture decoded (8-bit 4:2:0, decoding order) to compare with FFmpeg's.
  New Obey files Flat (ResultS: every clip with -s) and Dump (ResultD;
  DumpSmall twice and DumpOdd). The clips are the same as 0.1's.
- hevcdec: a picture with scaling lists enabled but none given is
  refused (rpivid_h265.c would read through a null pointer).
- Host tests: -s loads flat factors for every picture of odd and leaves
  nowpp's own; -d writes FFmpeg's pictures; the refusal.

## hevcdec 0.1 and HEVCTest 0.1: HEVC on the Pi 4's HEVC block (test zip, 2026-10-02)

The first HEVC decoder, for the first test on a Pi 4.

- hevcdec: a stateless HEVC decoder on the Pi 4's HEVC block. Each
  picture comes as the V4L2 stateless HEVC controls and its slices;
  Raspberry Pi's `rpivid_h265.c` (unchanged, GPL-2.0-or-later, under a
  kernel shim) builds phase 1's command list and phase 2's registers;
  hevcdec runs both, polling the interrupt status (phase 1 run again
  with bigger PU/coefficient buffers when they run out). The block's
  registers mapped with OS_Memory 13 and written in SVC; its clock on at
  its maximum through the firmware (BCMSupport); its memory physically
  contiguous, uncached, from Physical Memory Pools below &FC000000 (bus
  address = physical address on the Pi 4). A phase that never finishes
  is reported and the decoder refuses to go on, its memory left alone.
  8-bit 4:2:0 only, one picture at a time, output NV12 in 128-byte
  columns (hevcdec_frame_to_i420 converts any window of it).
- tools/hevctrace: a patch for FFmpeg 5.1.10's HEVC decoder that writes,
  with HEVC_TRACE=file, each picture's controls and slices (filled as
  Raspberry Pi's FFmpeg fills them for Linux) and Adler-32s of its planes.
  hvtdump.py prints and checks traces.
- HEVCTest 0.1 (tools/hevctest): replays traces through hevcdec on the Pi
  and checks every picture. Test (Result): five clips, 352x288 (WPP,
  B-pictures), 416x240 in 4 slices, 416x240 without WPP and with the
  default scaling lists, 426x240 (cropped), and 1080p 60 pictures.
  Speed (ResultT): the 1080p clip timed without checks. Verbose
  (ResultV): the first 3 pictures of the small clip with every step.
- Host tests: a fake HEVC block that reads the command list (register
  and table addresses, the bitstream, the slices' references), checks
  each reference holds the right picture, and writes FFmpeg's picture in
  128-byte columns; with phases that run out of buffer, never finish,
  and a slice refused mid-picture.

## devkit 0.2.1: h264_vchiq zero-copy (2026-10-02)

VCDecTest 0.3.1 on a Pi 4: every run OK. Every picture was right held in
place (-Z) for small, odd and hd, and for hd holding 4 at a time in 6
buffers through a seek after the end and a close with 4 still held. The
copying runs (Test, Memory, Sync, Seek, SeekEnd, Verbose) were also right.
1080p without checks: copied 82.4 pictures a second with 9.9 ms of each
picture inside vcdec_receive; zero-copy 85.7 with 0.13 ms; zero-copy with
each picture read once (as a player showing it) 84.7, 4 buffers 84.7,
4 held of 6 84.7. So the decoder and its transfers now set the rate
(about 85 a second) and the ARM is left almost all its time.

- devkit 0.2.1: vcdec 0.4.1 and the patch with zero_copy (on by default)
  and out_buffers.

## vcdec 0.4.1 and VCDecTest 0.3.1: zero-copy (test zip, 2026-10-02)

At 82 pictures a second the copy out of vcdec's buffer took 9 ms of each
1080p picture's 12 (1.4 ms on its own): it competes with the VideoCore's
decode and transfers. So the caller can now have the buffer itself.

- vcdec_receive_hold: the next picture's planes in vcdec's own buffer
  (cache cleaned and invalidated first), read only, until vcdec_release.
  VCDEC_UNSUPPORTED (the picture left for vcdec_receive) for PCI memory,
  an SVC-only pool, or when holding it would leave the decoder fewer than
  2 buffers, so a caller holding too many falls back to copies instead of
  stalling the decoder. Held buffers are left alone by flushes, the
  decoder created again, and format changes (grown when released).
- vcdec_close with pictures held: everything but their buffers goes; the
  last vcdec_release frees those, the RMA block and the rest.
- Up to 16 output buffers (was 8). vcdec_stats: holds, held_now.
- h264_vchiq: zero_copy (default on): frames wrap the held buffer
  (av_buffer_create, read only), released when freed, copies when a
  picture can't be held; out_buffers (default 6 with zero_copy, else 3).
  Frames can outlive the decoder.

VCDecTest 0.3.1: -Z (held, checked in place), -H n (n held at a time),
-R (each held picture read once). New Obey file ZeroCopy (ResultZ); Speed
compares the copy with zero-copy.

## devkit 0.2: vcdec 0.4 for FFmpeg, h264_vchiq's pci_memory (2026-10-02)

VCDecTest 0.3 on a Pi 4: every run OK. Every picture right with the
defaults (small, odd, hd; Sync, Seek, SeekEnd and Verbose too) and in PCI
memory copied by LDM 8 (the fallback). 1080p without checks: 82.4 pictures
a second (defaults), 64.6 (0.3's defaults), 66.6 (PCI, LDM 8), 82.8 with
6 buffers, 80.2 with -S.

Where the time goes at 82 a second (12.1 ms a picture): the copy, 9.1 ms
during a decode against 1.4 ms alone; the cache 0.4 ms; messages, queueing
and handing back about nothing; vcdec_send 0.9 ms. With -S the waits for
transfers take 6.9 ms and the copy 4.9 ms. So the copy is slowed by the
VideoCore's own traffic (its decode and the 3 MB bulk transfer of the next
picture, about 7 ms) running at the same time.

- h264_vchiq: `pci_memory` option (default off) for 0.3's PCI memory.
- devkit 0.2: vcdec 0.4 and the patch with that option.
- Host tests: the FFmpeg tests check the pool is used by default and not
  with pci_memory (the fake counts pools made).

## vcdec 0.4 and VCDecTest 0.3 (test zip, 2026-10-02)

VCDecTest 0.2 on a Pi 4 (1080p, no checks): PCI memory with LDM 4 gave 64
pictures a second; PCI with LDM 8, 72; a cacheable pool, 82, every
picture right in the checked runs (so the cache maintenance is right). The
copy on its own: 6.2 ms (PCI, LDM 4), 4.3 (PCI, LDM 8), 1.9 (pool, LDM 4),
1.4 (pool, LDM 8 or NEON); an uncached pool is no better than PCI memory.
More output buffers (4, 6) made no difference. The RAM disc's flags,
&100122, confirm bit 20 as RISC OS 5's PMP flag.

- The defaults are now a cacheable pool and LDM 8. If a pool can't be had
  (no OS_MMUControl 2, pools refused, pages not contiguous below 1 GB),
  PCI memory instead, logged; from then on, for every buffer made. Each
  buffer remembers which it is (freed and copied accordingly).
  VCDEC_OUT_PMP now means a pool or nothing; VCDEC_OUT_PCI and
  VCDEC_COPY_LDM4 ask for 0.3's defaults.
- vcdec_stats: pool_buffers and pci_buffers, and centiseconds spent on
  messages, queueing transfers, handing buffers back, the cache and the
  copy (at 82 a second the copy is under 2 ms of each picture's 12).

VCDecTest 0.3: -m auto (the default), -c ldm8 the default; reports where
the time inside vcdec went and how long vcdec_send took. Memory now checks
PCI memory with LDM 8 (the fallback); Speed compares the defaults with
0.3's.

## vcdec 0.3 and VCDecTest 0.2 (test zip, 2026-10-02)

Three ways that might make vcdec faster, each to be timed on the Pi
before it is used (the defaults are unchanged):

- vcdec_config.out_buffers: 1 to 8 output buffers (3 so far).
- VCDEC_COPY_LDM8 and VCDEC_COPY_NEON: pictures copied out by LDM/STM of
  8 words, or by NEON 64 bytes a loop, instead of 4 words. NEON only in
  USR mode (from a pool): in SVC mode an IRQ could leave the VFP context
  lazily switched off; there it copies by LDM 8.
- VCDEC_OUT_PMP (and VCDEC_OUT_UNCACHED: not cacheable, bufferable):
  pictures arrive in Physical Memory Pools (OS_Memory 12 pages for DMA,
  contiguous below 1 GB, claimed straight after with OS_DynamicArea 21 and
  mapped with 22) instead of PCI_RAMAlloc memory, which the PRM says is
  uncachable and privileged. The pools are removed before the RMA block
  holding their handler is freed (kept if a pool won't go). The pool's pages are checked
  contiguous (OS_Memory 0) and readable from USR mode (OS_Memory 24; if
  not, copied in SVC mode); a cacheable pool is cleaned and invalidated
  over each picture (ARMop 21, Cache_CleanInvalidateRange) before it's read.
- vcdec_copy_benchmark: one picture's copy timed, each way.
- received() reads both callback counters in one SVC copy.

VCDecTest 0.2: -B n, -c ldm4|ldm8|neon, -m pci|pmp|pmpu, -K; the RAM
disc's area flags shown (to confirm RISC OS 5's PMP flag, bit 20). New
Obey file Memory (every picture checked in both pools); Speed times hd
one change at a time.

Host tests: the copy routines on random data (each way, USR and SVC, every
alignment); the fake now has pools, OS_Memory 0/12/24, the ARMop, a cache
that holds stale pictures until it's cleaned, privileged pools, and
aborted receives.

## h264_vchiq for FFmpeg 5.1.10, and devkit 0.1 (2026-10-02)

- ffmpeg/vchiqdec.c and ffmpeg/0001-avcodec-h264_vchiq.patch: FFmpeg's
  h264_vchiq decoder on vcdec (`--enable-vchiq`, GPL; asked for by name).
  Packets through h264_mp4toannexb; the SPS and PPS of Annex B extradata
  put in front of keyframes that haven't their own; pictures as YUV420P
  frames with their pts. receive_frame waits only while the VideoCore's
  input is full or at the end; flush is a seek. Streams it can't take
  give AVERROR(ENOSYS) at open (profile, bit depth, size, gpu_mem, no
  VCHIQ), so a player can open h264 instead; a failure part way gives
  AVERROR_EXTERNAL, then the packets are taken to the end.
- vcdec 0.2: an EOS with nothing sent before it is the end at once (the
  VideoCore isn't told, and a flush after it needs no new decoder).
- tests/host/ffmpeg: FFmpeg 5.1.10 built for arm-linux with the patch and
  linked with vcdec and the fake (tests/host/fake_vc.c, the fake as a
  library); libavcodec's API (whole, seeks before and after the end, a
  slow decoder with its input full, refusals, Annex B extradata, an
  error) and the ffmpeg command (framecrc, whole and with -ss). Run when
  FFMPEG_TARBALL is set. The fake gained in_slow (input buffers taken one
  every so many polls) and an mvhd and tkhd in its MP4.
- devkit/build.sh: riscos-reelhwaccel-devkit-0.1.tgz (libvcdec.a,
  vcdec.h, the patch, README).

## vcdec 0.1 and VCDecTest 0.1 (test zip, 2026-10-02)

On a Pi 4 (gpu_mem=128) every run was OK: every picture of the three
clips right (within rounding), in display order with its own pts.

- Test: 640x360 400 pictures a second, 426x240 273, 1080p 45.3 (each
  picture copied out and checksummed). Sync (each receive waited for):
  375, 250, 41.6, so letting the receives run on is worth about 10%.
- Speed (no checksums): 1080p 64.6 pictures a second with each copied
  into the caller's planes (58.3 with -S; MMALDecode 0.17: 58-59).
- Seek: flush in 3 cs, the 3 pictures already decoded dropped, all 20
  from the keyframe on.
- SeekEnd: after the EOS the decoder is created again (1-2 cs) and all
  20 (small) and 50 (hd) pictures from the keyframe come back; the new
  component sends its format change again. The fake's fresh decoder is
  the Pi's.
- open and close: 0-1 cs.

vcdec, the library Reel and FFmpeg will use for H.264 on the VideoCore,
built on what MMALDecode 0.12 to 0.17 found on a Pi 4:

- vcdec_open (checks the size, up to 1920x1088, and gpu_mem: 1080p needs
  128 MB), vcdec_send (one Annex B access unit with its pts and dts;
  VCDEC_AGAIN when the 20 input buffers are full, never half sent; the
  SPS's profile checked: Baseline, Main or High), vcdec_send_eos,
  vcdec_peek and vcdec_receive (the next picture in display order,
  copied by LDM/STM into the caller's three planes), vcdec_flush,
  vcdec_close, vcdec_poll. VCDEC_UNSUPPORTED says "decode it in
  software".
- The pictures' bulk transfers are queued as their messages arrive and
  run on while vcdec carries on, counted by the RMA callback;
  VCDEC_SYNC_RECEIVE waits for each instead, as MMALDecode did.
- A flush before the end of the stream is FLUSH of both ports (0.17's
  Seek); after the end (EOS sent) the component is destroyed and created
  again, since a flush alone loses the last pictures at the next EOS.
- A format change to another size is acted on between calls; pictures
  not yet taken keep their layout, and their buffers grow when taken.
- A decoder that says nothing after the first input (gpu_mem too small)
  or after the EOS is reported, not waited for.
- The copy routines (vcdec_copy.S) run in SVC mode, as PCI memory needs:
  32 bytes a loop by LDM/STM, then words, then bytes, exact lengths, any
  alignment.

VCDecTest drives it as a player would (send until full, take what's
ready) and checks every picture against FFmpeg's: Test, Sync, Seek,
SeekEnd (a seek after the end: the decoder created again), Speed,
Verbose. The clips are MMALDecode 0.17's.

Host tests: tests/host/vcdec_test.c against the same fake, which now
also refuses output buffers before its format change, can finish
receives late, makes a fresh decoder when the component is created
again, and can change format
part way or during a flush.

## MMALDecode 0.17 (test zip, 2026-10-02)

On a Pi 4: Seek and SeekD (EOS held back) kept all 60 pictures, the
EOS buffer's pts 2400000; SeekE (EOS before the flush) lost the last
two. So a flush is clean as long as no EOS reached the decoder before
it; after an EOS, the decoder doesn't drain at the next one.

0.16 on a Pi 4: DISCONTINUITY (echoed back on the first picture, flags
&1C), a component disable/enable, and mmaldec's disable-flush-enable all
lost the same two pictures. In every seek run so far the whole clip and
its EOS had been sent before the flush (60 samples, 20 buffers ahead):
the decoder lost its last pictures at the second EOS. Without a seek,
EOS always drained.

- -s holds EOS back until after the seek (as a player seeking before the
  end), when the seek point is at least 8 samples from the end; -E sends
  it early as before. Obey files Seek, SeekD (-F) and SeekE (-E);
  SeekDC, SeekC and SeekM removed (the options stay).
- The fake loses the waiting pictures only after a flush that followed
  an EOS, which fits every Pi run; a flush before any EOS is assumed to
  drain (Seek checks it).

## MMALDecode 0.16 (test zip, 2026-10-02)

0.15 on a Pi 4: every MP4 check OK; 1080p 36.5 pictures a second with
checksums, 59.2 timed (one LDM/STM copy each). EOS on its own buffer
didn't save Seek: after a flush or a disable, EOS (either way) comes
back without the last two pictures (the decoder's reorder delay), its
pts the last picture's plus one frame. SeekE lost the same two.

- Seek variants: -D marks the first buffer after the seek DISCONTINUITY;
  -C disables and enables the component after the flush; -M does what
  FFmpeg's mmaldec does (ports disabled, flushed, enabled). Obey files
  SeekDC, SeekC and SeekM; SeekD and SeekE (settled) removed.
- The fake loses the waiting pictures after any flush, either EOS, as
  the Pi; 0.15 fails against it.

## MMALDecode 0.15 (test zip, 2026-10-02)

0.14 on a Pi 4: every MP4 check OK (pts back with each picture, in
display order; 1080p 22.3 pictures a second with checksums). The
LDM/STM copy out of PCI memory runs at 506-559 MB/s, 4x the word copy
(1080p: 6.2 ms a picture, not 23.8). Seek and SeekD lost the last two
pictures: after a flush, EOS on the last access unit's buffer came back
at once, with that unit's pts.

- MP4: EOS goes on its own empty buffer after the last access unit, as
  FFmpeg's mmaldec sends it; -e keeps 0.14's way (new Obey file SeekE,
  to confirm the cause).
- Each picture is copied out of PCI memory by LDM/STM.
- The fake decoder loses the pictures still waiting when EOS comes on an
  access unit's buffer after a flush, as the Pi: 0.14 fails against it.

## MMALDecode 0.14 (test zip, 2026-10-02)

0.13 on a Pi 4 (gpu_mem=128): every picture came back with its own pts,
in display order, within rounding of FFmpeg's (checked from the dumps);
FLUSH and disable/enable both seek cleanly (no new format change after
them); 1080p from MP4 doesn't stall. But every MP4 run failed: FFmpeg's
pts were read with sscanf's %lld, and UnixLib fills only its low word.

- FFmpeg's list read without sscanf (run.sh now rejects a scanf %ll).
- -t never stops at a picture; it times the copy out of PCI memory word
  by word (0.13: 130 MB/s, 24 ms for a 1080p picture) and by LDM/STM.
- The fake decoder sets FRAME_END, and KEYFRAME on an IDR's picture, and
  gives the EOS buffer a pts, as the Pi does.

## MMALDecode 0.13 (test zip, 2026-10-02)

- MP4 input: the H.264 track's samples (avcC, stts/ctts/elst, stss,
  stsz/stsc/stco or co64) sent one access unit a buffer, converted to
  Annex B as FFmpeg's h264_mp4toannexb does, each with its pts and dts
  (microseconds), FRAME_START/FRAME_END and KEYFRAME; padded with zero
  bytes to whole words.
- Each picture from an MP4 is matched to FFmpeg's by its pts, so the
  report says whether the pts come back with their pictures, in display
  order. Raw H.264 is checked in order, as before.
- `-s N` flushes both ports after N pictures (`-F`: disable and enable
  them instead) and goes on from the last keyframe; every picture from
  there must come back.
- `-t` times without checksums: receive time, copy time, and one copy
  timed on its own.
- `-x` (host check) writes the Annex B stream and sample times;
  tests/host/mp4_check.sh compares them with FFmpeg's for five x264 MP4s.
- New Obey files: Seek, SeekD, Speed. Test adds the MP4s. The clips are
  encoded to MP4 (small has a keyframe every 20), and the raw streams
  come from the same bitstream.
- The fake decoder learns MP4 access units, a DPB that gives pictures out
  in pts order, FLUSH, and needing an IDR after a flush (to be checked
  against the Pi).
- hevchw: the module build takes MODULE_CROSS, so the top-level build's
  CROSS (GCCSDK's) no longer reaches it.

## Unreleased: moved out of riscos-ffmpeg (2026-10-01)

ReelHWAccel began in riscos-ffmpeg (`reelhwaccel/` and `tools/`), and
moves here with its history: the HEVCHW module (`hevchw/`, earlier
`hwhevc/`), the test tools VCHIQProbe, MMALProbe, MMALDecode and
HEVCProbe, and their host tests. Each tool's history is in `git log`.

Test zips so far (riscos-ffmpeg's `dist/`): HEVCProbe 0.1, HEVCHW 0.1
(module 0.01), VCHIQProbe 0.1, MMALProbe 0.1, MMALDecode 0.1 to 0.12.
Their versions carry on here.
