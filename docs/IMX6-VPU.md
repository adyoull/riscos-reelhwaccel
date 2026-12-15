# Hardware video on the i.MX6 (R-Comp ARMX6): the plan

## The hardware
- **The VPU** is a Chips&Media CODA960 at &02040000 (size &3C000).
  - **Interrupts:** SPI 12, "bit" (GIC 44); SPI 3, "jpeg".
  - **Clocks:** "per" = vpu_axi, gated by CCM CCGR6 bits 15:14; "ahb" = mmdc_ch0_axi, always on.
  - **Power:** the PU domain, shared with the GC2000 GPU (VDDPU = ANATOP PMU_REG_CORE bits 13:9; GPC PGC_GPU at &260).
  - **Reset:** SRC_SCR bit 2, which clears itself.
  - **Memory:** OCRAM (&900000) as the optional "iram".
- **What it does:**
  - decodes H.264 up to 1080p, MPEG-2, MPEG-4/H.263, VC-1 and MJPEG;
  - encodes H.264, MPEG-4 and JPEG;
  - no HEVC or VP9.
- **Linux's driver** is `drivers/media/platform/chips-media/coda` (GPL-2.0), a V4L2 stateful mem2mem device.
- **Firmware:** NXP's `vpu_fw_imx6q.bin` (`vpu_fw_imx6d.bin` on a DualLite or Solo). Users get it with `!VPUFirmware` (in the Reel package: it fetches NXP's package and shows NXP's licence), which puts it in `Choices:ReelHWAccel.vpu_fw_imx6q`; hwvideo looks there when `ReelHWAccel$CODAFirmware` is unset.
  - It isn't in linux-firmware (Ubuntu's linux-firmware-misc has only imx/sdma). It's in NXP's firmware-imx package, under NXP's licence.
  - So it isn't shipped here.
  - Linux accepts versions 2.1.5, 2.1.9, 2.3.10 and 3.1.1 (product &F020).

## The design (only the probe is built)
- **RISC3D-style.** The CODA is driven entirely by the ARM: power, clocks, firmware, bitstream buffers, interrupts, hang recovery and clean-up. That's module work, unlike the Pi's firmware-side VCHIQ decoder.
- **The pieces:**
  1. **A driver module** speaking Linux's V4L2 mem2mem ioctls, as EtnaRender speaks DRM.
  2. **A thin front module** where drivers register, as RISC3D. On RISC OS on Linux it can pass V4L2 straight to Linux.
  3. **FFmpeg's own v4l2_m2m codecs,** through a libv4l2-style shim (open/ioctl/mmap/poll → SWIs), like riscos-mesa's libdrm layer.
- **The Pi's vcdec and hevcdec stay as they are.**
- **Unknowns:**
  - the shim needs poll, events and dma-buf;
  - whether IMXVideo has an overlay for zero copy to the screen;
  - the firmware's licence for packaging.

## CODAProbe (`tools/codaprobe`)
- **Look** reads only: DIGPROG, CCGR6, VDDPU and GPC, then the VPU's registers. It never touches the VPU while its clock or power is off.
- **`-c`** turns the clock on for the probe.
- **`-g`** asks running firmware its version.
- **`-f FILE`** follows coda_hw_init and coda_check_firmware: load, reset, start, FIRMWARE_GET, stop, give back.
- **(0.02) `-d CLIP -k CRC`** decodes an Annex B H.264 stream as coda-bit.c does: the whole clip in the stream buffer with the end flag, SEQ_INIT, SET_FRAME_BUF (frames in the parameter buffer, linear YUV 4:2:0, no on-chip RAM), then PIC_RUN until no picture is left; the rotator copies out the picture the run before chose, which is checked against FFmpeg's framecrc. Frames, stream, slice and picture buffers are Physical Memory Pools of contiguous pages (common/contig.h); PCI_RAMAlloc can't give the ~30 MB 1080p needs on the ARMX6. A hang stops the VPU's memory interface (GDI) before the reset, as coda_hw_reset.

## ARMX6 results (14 Dec 2026)
- **Look:** i.MX6 Quad/Dual rev 1.5; VPU clock and VDDPU on; firmware not running.
- **Firmware:** NXP's vpu_fw_imx6q.bin (firmware-imx-8.11): CODA960 (&F020), firmware 3.1.1, revision 46076.
- **Decode (0.02):** every picture exactly as FFmpeg's: 640x360 Main with B frames 60/60, 426x240 Baseline (cropped) 30/30, 1920x1080 High 4.1 150/150, at 30.1 pictures a second (polled, one run at a time).

## Next
1. A driver module: the CODA run by interrupt (SPI 12), a stream ring buffer fed as packets arrive, several instances, and the V4L2 mem2mem interface.
2. Then the front module and the FFmpeg shim.
