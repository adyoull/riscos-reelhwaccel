/*
 * ipuprobe - looks (read only) at the i.MX6's Image Processing Units on an
 * R-Comp ARMX6, to see whether video could be converted and scaled by
 * them, as the Pi's HVS does through VideoOverlay:
 *  - VideoOverlay_Create, asked as Reel asks (YV12, scaling) and for NV12
 *    and 32bpp RGB: the overlay type and limits, or the error's text;
 *  - for each IPU whose clock is on (CCM_CCGR3): IPU_CONF (which parts
 *    are enabled: IC, DP, DC, DI0/DI1...), the IDMAC channels enabled,
 *    IPU_DISP_GEN, the IC's tasks (IC_CONF), the DP's foreground plane
 *    (DP_COM_CONF_SYNC). Offsets as Linux's ipu-common.c (ipu_type_imx6q).
 * Nothing is written. An IPU whose clock is off isn't read (it could
 * hang the bus).
 *
 * (0.02) -c: IPU2 converts and scales, as Linux's ipu-image-convert drives
 * the Image Converter's post-processing task (PP), on IPU2 only (the ARMX6's
 * display is IPU1's; IPU2 must be clocked and unused, else nothing is
 * done):
 *  - memory -> IC PP -> memory: IDMAC channel 11 reads NV12, the IC converts
 *    YCbCr to RGB (its CSC1, coefficients as Linux's ipu-ic-csc.c) and
 *    resizes, channel 22 writes 32bpp with bytes R, G, B, T in memory (the
 *    ARMX6 desktop's "32 bpp TBGR"; DRM's XBGR8888);
 *  - the IC's output is at most 1024x1024, so pictures go in tiles (the
 *    resizer per tile, as Linux's), one after another, the ARM starting each
 *    when the last has finished (its end-of-frame flag polled);
 *  - every result checked against a conversion done here in floating point
 *    (the largest difference per channel, and how many are more than 3 out),
 *    and scaled pictures against a bilinear scaling of that, with the
 *    columns and rows beside the tiles' edges counted apart (seams);
 *  - timed: pictures a second with the ARM only waiting, and the ARM's
 *    memory copying rate alone and while IPU2 converts (how much the ARM is
 *    left);
 *  - a tile that doesn't finish in a second is stopped and the run ends.
 * Linux's drivers/gpu/ipu-v3 (ipu-common.c, ipu-cpmem.c, ipu-ic.c,
 * ipu-ic-csc.c, ipu-image-convert.c; GPL-2.0) were the reference, not copied.
 *
 *   ipuprobe [-o file] [-c] [-s [-K]]
 * (0.03) -s: where IPU2's time goes: its clock (from the CCM and ANATOP),
 * and 720p, 1080p and 720p-to-1080p conversions timed the 0.02 way, the
 * light way between tiles (Linux's: the channels given the next tile's
 * addresses, not stopped), with the IDMAC's bursts locked, and with the
 * channels' priority high. -K: then again with IPU2 at 264 MHz from the
 * MMDC clock (its own divider only, gated while changed, put back after).
 * (0.04) -d: the display's side, read only (ipudisp.c): the interface each
 * IPU drives, the display processor's planes, key and conversion, and the
 * IDMAC channels behind them. -w SECS: then IPU1 watched, each change said.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "kernel.h"
#include "../../common/contig.h"

#define IPUPROBE_VERSION "0.04"

uint32_t coda_svc_read(uint32_t addr);     /* (CODAProbe's: a word read in SVC mode) */
void coda_svc_write(uint32_t addr, uint32_t value);
void coda_svc_copy(void *dst, const void *src, uint32_t n);

#define OS_Memory      0x68
#define CCM_PHYS       0x020C4000u
#define CCM_CCGR3      0x74
#define IPU1_PHYS      0x02400000u
#define IPU2_PHYS      0x02800000u
#define IPU_CM         0x00200000u          /* common: IPU_CONF, IDMAC at +0x8000 */
#define IPU_IC         0x00220000u
#define IPU_SRM        0x00340000u          /* the DP's shadow registers (junk unless a driver uses them) */
#define IPU_DP_LIVE    0x00218000u          /* the DP's own (its main flow at +0) */
#define IPU_CONF       0x000
#define IPU_DISP_GEN   0x0C4
#define IDMAC_CONF     0x8000
#define IDMAC_CH_EN_1  0x8004
#define IDMAC_CH_EN_2  0x8008
#define IC_CONF        0x000

static FILE *out2;
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (out2) { va_start(ap, fmt); vfprintf(out2, fmt, ap); va_end(ap); }
}

static uint32_t map_io(uint32_t phys, uint32_t size)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 13; r.r[1] = (int)phys; r.r[2] = (int)size;
    if (_kernel_swi(OS_Memory, &r, &r)) return 0;
    return (uint32_t)r.r[3];
}

static const char *bits(uint32_t v, const char *const names[32])
{
    static char t[400];
    size_t n = 0;
    t[0] = 0;
    for (int i = 0; i < 32; i++)
        if (v >> i & 1) n += (size_t)snprintf(t + n, sizeof t - n, "%s%s", n ? " " : "", names[i] ? names[i] : "?");
    return n ? t : "(none)";
}

static const char *const conf_names[32] = {
    "CSI0_EN", "CSI1_EN", "IC_EN", "IRT_EN", "ISP_EN", "DP_EN", "DI0_EN", "DI1_EN", "SMFC_EN", "DC_EN", "DMFC_EN",
    "SISG_EN", "VDI_EN", NULL, NULL, NULL, "DIAGBUS_MODE", "DIAGBUS_ON", "IDMAC_DISABLE", "ISP_DOUBLE_FLOW",
    "IC_DMFC_SEL", "IC_DMFC_SYNC", "VDI_DMFC_SYNC", "CSI0_DATA_SOURCE", "CSI1_DATA_SOURCE", "IC_INPUT", "CSI_SEL",
    NULL, NULL, NULL, NULL, NULL };
static const char *const ic_names[32] = {
    "PRPENC_EN", "PRPENC_CSC1", "PRPENC_ROT_EN", NULL, NULL, NULL, NULL, NULL, "PRPVF_EN", "PRPVF_CSC1",
    "PRPVF_CSC2", "PRPVF_CMB", "PRPVF_ROT_EN", NULL, NULL, NULL, "PP_EN", "PP_CSC1", "PP_CSC2", "PP_CMB",
    "PP_ROT_EN", NULL, NULL, NULL, NULL, NULL, NULL, NULL, "IC_GLB_LOC_A", "IC_KEY_COLOR_EN", "RWS_EN", "CSI_MEM_WR_EN" };

static void look_ipu(int n, uint32_t phys, int clock_on)
{
    uint32_t cm, ic, srm, conf, ch1, ch2;
    say("\nIPU%d (physical &%08X): clock %s\n", n, (unsigned)phys, clock_on ? "on" : "off (not read)");
    if (!clock_on) return;
    if (!(cm = map_io(phys + IPU_CM, 0x10000)) || !(ic = map_io(phys + IPU_IC, 0x1000)) || !(srm = map_io(phys + IPU_DP_LIVE, 0x1000))) {
        say("  its registers can't be mapped\n");
        return;
    }
    conf = coda_svc_read(cm + IPU_CONF);
    say("  IPU_CONF      &%08X: %s\n", (unsigned)conf, bits(conf, conf_names));
    say("  IPU_DISP_GEN  &%08X\n", (unsigned)coda_svc_read(cm + IPU_DISP_GEN));
    ch1 = coda_svc_read(cm + IDMAC_CH_EN_1);
    ch2 = coda_svc_read(cm + IDMAC_CH_EN_2);
    say("  IDMAC_CONF    &%08X\n", (unsigned)coda_svc_read(cm + IDMAC_CONF));
    say("  IDMAC channels enabled: &%08X &%08X:", (unsigned)ch1, (unsigned)ch2);
    for (int i = 0; i < 64; i++) if ((i < 32 ? ch1 >> i : ch2 >> (i - 32)) & 1) say(" %d", i);
    say("  (23 DP background, 27 DP foreground, 28 DC; 11/12 IC PP in/out, 12... see the RM)\n");
    {
        uint32_t icc = coda_svc_read(ic + IC_CONF);
        say("  IC_CONF       &%08X: %s\n", (unsigned)icc, bits(icc, ic_names));
    }
    {
        uint32_t dp = coda_svc_read(srm + 0);
        say("  DP_COM_CONF (live) &%08X: foreground plane %s (-d says more)\n", (unsigned)dp, dp & 1 ? "ON" : "off");
    }
}

static int swi_number(const char *name)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[1] = (int)(intptr_t)name;
    if (_kernel_swi(0x39 /* OS_SWINumberFromString */, &r, &r)) return -1;
    return r.r[0];
}

/* VideoOverlay_Create as Reel asks (Log2BPP 7 planar, ModeFlags 0x2000 YCbCr | 0x4000 video range,
   NColour = the FourCC, 2 banks, scaling), or another format; destroyed at once if it's given */
static void try_overlay(const char *what, int log2bpp, int modeflags, int ncolour, int scale)
{
    int sel[12], create = swi_number("VideoOverlay_Create"), destroy = swi_number("VideoOverlay_Destroy");
    _kernel_swi_regs r;
    _kernel_oserror *e;
    if (create < 0) { say("  %s: no VideoOverlay module\n", what); return; }
    sel[0] = 1; sel[1] = 1280; sel[2] = 720; sel[3] = log2bpp; sel[4] = -1;
    sel[5] = 0; sel[6] = modeflags;
    sel[7] = 3; sel[8] = ncolour;
    sel[9] = 13; sel[10] = 2;
    sel[11] = -1;
    memset(&r, 0, sizeof r);
    r.r[0] = (int)(intptr_t)sel; r.r[1] = (1280 << 16) | 720; r.r[2] = scale; r.r[3] = 0;
    if ((e = _kernel_swi(create | 0x20000, &r, &r)) != NULL) {
        say("  %s 1280x720%s: refused, error &%X \"%s\"\n", what, scale ? ", scaling" : "", (unsigned)e->errnum, e->errmess);
        return;
    }
    say("  %s 1280x720%s: GIVEN, overlay %d, type %d (0 Z-order, 1 basic), scaling %dx%d to %dx%d\n", what,
        scale ? ", scaling" : "", r.r[0], r.r[1] & 0xFF, r.r[2], r.r[3], r.r[4], r.r[5]);
    if (destroy >= 0) { int id = r.r[0]; memset(&r, 0, sizeof r); r.r[0] = id; _kernel_swi(destroy | 0x20000, &r, &r); }
}

#include "ipuconv.c"
#include "ipudisp.c"

int main(int argc, char **argv)
{
    uint32_t ccm, g;
    int conv = 0, disp = 0, watch = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out2 = fopen(argv[++i], "a");
        else if (!strcmp(argv[i], "-c")) conv = 1;
        else if (!strcmp(argv[i], "-s")) conv = ipu_speed = 1;
        else if (!strcmp(argv[i], "-K")) ipu_clock = 1;
        else if (!strcmp(argv[i], "-d")) disp = 1;
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) { disp = 1; watch = atoi(argv[++i]); }
    }
    if (disp) {
        int r = disp_main(watch);
        if (out2) fclose(out2);
        return r;
    }
    if (conv) {
        int r = convert_main();
        if (out2) fclose(out2);
        return r;
    }
    say("\n==== IPUProbe %s: the i.MX6's IPUs, looked at (nothing written)\n", IPUPROBE_VERSION);
    if (!(ccm = map_io(CCM_PHYS, 0x1000))) { say("The CCM can't be mapped (not an i.MX6?)\n"); return 1; }
    g = coda_svc_read(ccm + CCM_CCGR3);
    say("CCM_CCGR3 &%08X: IPU1 %u, IPU1 DI0 %u, IPU1 DI1 %u, IPU2 %u, IPU2 DI0 %u, IPU2 DI1 %u (0 off, 3 on)\n", (unsigned)g,
        (unsigned)(g & 3), (unsigned)(g >> 2 & 3), (unsigned)(g >> 4 & 3), (unsigned)(g >> 6 & 3), (unsigned)(g >> 8 & 3),
        (unsigned)(g >> 10 & 3));
    look_ipu(1, IPU1_PHYS, (g & 3) != 0);
    look_ipu(2, IPU2_PHYS, (g >> 6 & 3) != 0);
    say("\nVideoOverlay (task handle 0: run from a task window, not a Wimp task):\n");
    try_overlay("YV12 (as Reel)", 7, 0x2000 | 0x4000, 0x32315659, 1);
    try_overlay("YV12, no scaling", 7, 0x2000 | 0x4000, 0x32315659, 0);
    try_overlay("NV12", 7, 0x2000 | 0x4000, 0x3231564E, 1);
    try_overlay("32bpp RGB", 5, 0, -1, 1);
    if (out2) fclose(out2);
    return 0;
}
