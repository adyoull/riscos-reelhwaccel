/*
 * ipudisp.c - (IPUProbe 0.04, -d) the display's side of an IPU, read only:
 * which interface it drives, the display processor's planes, the IDMAC
 * channels behind them, and (-w) what changes while it's watched, e.g. over
 * a mode change. Asked for by EtnaRender (21 Dec 2026), for a video overlay.
 * The DP's registers are in two places: the live ones (&218000 in the IPU, by
 * NXP's register map) and the shadow in the SRM (&340000), which Linux writes
 * and has copied across. IMXVideo leaves the shadow as it powered up, so the
 * live ones are what's read here.
 * Nothing here writes a register: the display is IMXVideo's.
 * Offsets and fields from Linux's ipu-dp.c, ipu-dc.c, ipu-di.c, ipu-cpmem.c
 * and ipu-prv.h (GPL-2.0; the reference, not copied).
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#define DISP_BG 23
#define DISP_FG 27
#define IPU_DI0_OFS   0x00240000u
#define IPU_DI1_OFS   0x00248000u
#define IPU_DC_OFS    0x00258000u
#define IPU_CPMEM_OFS 0x00300000u
#define IPU_DP_OFS    0x00218000u

typedef struct { uint32_t cm, ic, dp, srm, di[2], dc, cp; } disp_regs;

/* a CPMEM field of a channel (word 0 or 1, its first bit, its size), from the channel's 16 words */
static uint32_t cp_field(const uint32_t w[16], int word, int bit, int size)
{
    const uint32_t *d = w + word * 8 + bit / 32;
    uint64_t v = d[0];
    if (bit % 32 + size > 32) v |= (uint64_t)d[1] << 32;
    return (uint32_t)(v >> (bit % 32)) & (uint32_t)((1ull << size) - 1);
}

static int disp_map(uint32_t phys, disp_regs *r)
{
    r->cm = map_io(phys + IPU_CM, 0x10000);
    r->ic = map_io(phys + IPU_IC, 0x1000);
    r->dp = map_io(phys + IPU_DP_OFS, 0x1000);
    r->srm = map_io(phys + IPU_SRM, 0x1000);
    r->di[0] = map_io(phys + IPU_DI0_OFS, 0x1000);
    r->di[1] = map_io(phys + IPU_DI1_OFS, 0x1000);
    r->dc = map_io(phys + IPU_DC_OFS, 0x1000);
    r->cp = map_io(phys + IPU_CPMEM_OFS, 0x1000);
    return r->cm && r->ic && r->dp && r->srm && r->di[0] && r->di[1] && r->dc && r->cp;
}

#define RD(a) coda_svc_read(a)

static void cp_read(const disp_regs *r, int ch, uint32_t w[16])
{
    for (int i = 0; i < 16; i++) w[i] = RD(r->cp + (uint32_t)ch * 64 + (uint32_t)i * 4);
}

static void disp_channel(const disp_regs *r, int ch, const char *what)
{
    static const char *const bpp[8] = { "32", "24", "18", "16", "12", "8", "4", "?" };
    uint32_t w[16], bit = 1u << (ch % 32), reg = 4u * (uint32_t)(ch / 32), pfs;
    cp_read(r, ch, w);
    pfs = cp_field(w, 1, 85, 4);
    say("  Channel %d (%s): %s, %s, now on buffer %u; ready: buffer 0 %s, 1 %s, 2 %s\n", ch, what,
        RD(r->cm + IDMAC_CH_EN_1 + reg) & bit ? "ENABLED" : "not enabled",
        RD(r->cm + 0x150 + reg) & bit ? "double buffered" : "single buffer",
        (unsigned)((RD(r->cm + 0x23c + reg) & bit) != 0), RD(r->cm + 0x268 + reg) & bit ? "yes" : "no",
        RD(r->cm + 0x270 + reg) & bit ? "yes" : "no", RD(r->cm + 0x288 + reg) & bit ? "yes" : "no");
    say("    %ux%u, %s bits a pixel, pixel format %u (%s), stride %u bytes%s\n", (unsigned)cp_field(w, 0, 125, 13) + 1,
        (unsigned)cp_field(w, 0, 138, 12) + 1, bpp[cp_field(w, 0, 107, 3)], (unsigned)pfs,
        pfs == 7 ? "RGB" : pfs == 6 ? "generic data" : pfs < 6 ? "planar YUV" : "interleaved YUV", (unsigned)cp_field(w, 1, 102, 14) + 1,
        cp_field(w, 0, 113, 1) ? ", interlaced" : "");
    say("    buffer 0 at physical &%08X, buffer 1 at &%08X; scroll %u, %u\n", (unsigned)(cp_field(w, 1, 0, 29) << 3),
        (unsigned)(cp_field(w, 1, 29, 29) << 3), (unsigned)cp_field(w, 0, 0, 10), (unsigned)cp_field(w, 0, 10, 9));
    if (pfs == 7)
        say("    components (bits, from the top): %u at %u, %u at %u, %u at %u, %u at %u\n", (unsigned)cp_field(w, 1, 116, 3) + 1,
            (unsigned)cp_field(w, 1, 128, 5), (unsigned)cp_field(w, 1, 119, 3) + 1, (unsigned)cp_field(w, 1, 133, 5),
            (unsigned)cp_field(w, 1, 122, 3) + 1, (unsigned)cp_field(w, 1, 138, 5), (unsigned)cp_field(w, 1, 125, 3) + 1,
            (unsigned)cp_field(w, 1, 143, 5));
    say("    raw:");
    for (int i = 0; i < 16; i++) if (i % 8 < 5) say(" %08X", (unsigned)w[i]);
    say("\n");
}

static void disp_look(int n, const disp_regs *r)
{
    static const char *const csc[4] = { "none", "both planes", "background only", "foreground only" };
    static const uint32_t dcch[10] = { 0, 0x1c, 0x38, 0x54, 0x58, 0x5c, 0x78, 0, 0x94, 0xb4 };
    uint32_t conf = RD(r->cm + IPU_CONF), ch1 = RD(r->cm + IDMAC_CH_EN_1), ch2 = RD(r->cm + IDMAC_CH_EN_2), v;
    say("\nIPU%d\n  IPU_CONF &%08X: %s\n  IDMAC channels enabled:", n, (unsigned)conf, bits(conf, conf_names));
    for (int i = 0; i < 64; i++) if ((i < 32 ? ch1 >> i : ch2 >> (i - 32)) & 1) say(" %d", i);
    if (!(ch1 | ch2)) say(" none");
    say("\n  IPU_DISP_GEN &%08X, IC_CONF &%08X, IDMAC_CONF &%08X, priority &%08X\n", (unsigned)RD(r->cm + IPU_DISP_GEN),
        (unsigned)RD(r->ic + IC_CONF), (unsigned)RD(r->cm + IDMAC_CONF), (unsigned)RD(r->cm + 0x8014));
    if (!conf && !ch1 && !ch2) { say("  Idle: no part of it enabled, no channel running\n"); return; }
    for (int d = 0; d < 2; d++) {
        if (!(conf >> (6 + d) & 1)) { say("  DI%d: off\n", d); continue; }
        v = RD(r->di[d]);
        say("  DI%d: ON, DI_GENERAL &%08X (clock %s), lines a frame %u (DI_SCR_CONF), DI_POL &%08X\n", d, (unsigned)v,
            v >> 20 & 1 ? "external" : "the IPU's", (unsigned)(RD(r->di[d] + 0x170) & 0xffff) + 1, (unsigned)RD(r->di[d] + 0x164));
    }
    if (conf >> 9 & 1) {
        say("  DC: DC_GEN &%08X;", (unsigned)RD(r->dc + 0xd4));
        for (int c = 0; c < 10; c++) {
            if (c == 3 || c == 4 || c == 7) continue;
            v = RD(r->dc + dcch[c]);
            if (v >> 5 & 7) say(" channel %d runs (&%04X) to DI%u;", c, (unsigned)v, (unsigned)(v >> 2 & 1));
        }
        say("  (5: the DP's main flow, 1: straight from memory)\n");
    }
    v = RD(r->dp);
    say("  DP main flow: DP_COM_CONF &%08X: foreground plane %s; colour conversion: %s\n", (unsigned)v, v & 1 ? "ON" : "off", csc[v >> 8 & 3]);
    say("    alpha and key apply to the %s plane; alpha %s; colour key %s\n", v & 2 ? "foreground" : "background",
        v & 4 ? "global" : "per pixel", v & 8 ? "ON" : "off");
    v = RD(r->dp + 4);
    say("    global alpha %u, key colour &%06X; ", (unsigned)(v >> 24), (unsigned)(v & 0xffffff));
    v = RD(r->dp + 8);
    say("foreground at %u, %u\n", (unsigned)(v >> 16 & 0x7ff), (unsigned)(v & 0x7ff));
    say("    CSC registers:");
    for (uint32_t a = 0x44; a <= 0x58; a += 4) say(" %08X", (unsigned)RD(r->dp + a));
    say("\n    first registers, live:  ");
    for (uint32_t a = 0; a < 0x10; a += 4) say(" %08X", (unsigned)RD(r->dp + a));
    say("\n    first registers, shadow:");
    for (uint32_t a = 0; a < 0x10; a += 4) say(" %08X", (unsigned)RD(r->srm + a));
    say("\n");
    disp_channel(r, DISP_BG, "DP background, the desktop");
    disp_channel(r, DISP_FG, "DP foreground");
    if (ch1 >> 28 & 1) disp_channel(r, 28, "straight to the DC");
}

/* what's watched: enough to see the display reprogrammed, or a buffer flipped */
#define NWATCH 12
static const char *const watch_name[NWATCH] = { "IPU_CONF", "channels 0-31", "DP_COM_CONF", "DP alpha/key", "DP foreground position", "channel 23 size word 3",
    "channel 23 size word 4", "channel 23 buffers", "channel 23 buffer 1", "channel 23 stride", "channel 27 buffers", "DI lines" };
static void watch_read(const disp_regs *r, uint32_t v[NWATCH])
{
    uint32_t bg = r->cp + DISP_BG * 64, fg = r->cp + DISP_FG * 64, conf = RD(r->cm + IPU_CONF);
    v[0] = conf; v[1] = RD(r->cm + IDMAC_CH_EN_1); v[2] = RD(r->dp); v[3] = RD(r->dp + 4); v[4] = RD(r->dp + 8);
    v[5] = RD(bg + 12); v[6] = RD(bg + 16); v[7] = RD(bg + 32); v[8] = RD(bg + 36); v[9] = RD(bg + 44); v[10] = RD(fg + 32);
    v[11] = RD(r->di[conf >> 7 & 1] + 0x170);
}

static uint32_t disp_cs(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    _kernel_swi(0x42 /* OS_ReadMonotonicTime */, &r, &r);
    return (uint32_t)r.r[0];
}

static int disp_main(int secs)
{
    static const uint32_t phys[2] = { IPU1_PHYS, IPU2_PHYS };
    disp_regs r[2];
    uint32_t ccm, g;
    int on[2];
    say("\n==== IPUProbe %s -d: the display's side of the IPUs (read only: nothing written)\n", IPUPROBE_VERSION);
    if (!(ccm = map_io(CCM_PHYS, 0x1000))) { say("The CCM can't be mapped (not an i.MX6?)\n"); return 1; }
    g = RD(ccm + CCM_CCGR3);
    on[0] = (g & 3) != 0; on[1] = (g >> 6 & 3) != 0;
    say("CCM_CCGR3 &%08X: IPU1 %s (its DI0 %u, DI1 %u), IPU2 %s (its DI0 %u, DI1 %u)\n", (unsigned)g, on[0] ? "clocked" : "not clocked",
        (unsigned)(g >> 2 & 3), (unsigned)(g >> 4 & 3), on[1] ? "clocked" : "not clocked", (unsigned)(g >> 8 & 3), (unsigned)(g >> 10 & 3));
    for (int i = 0; i < 2; i++) {
        if (!on[i]) { say("\nIPU%d: not clocked, so not read\n", i + 1); continue; }
        if (!disp_map(phys[i], &r[i])) { say("\nIPU%d: can't be mapped\n", i + 1); on[i] = 0; continue; }
        disp_look(i + 1, &r[i]);
    }
    if (secs > 0 && on[0]) {
        uint32_t was[NWATCH], v[NWATCH], t0 = disp_cs(), t, looks = 0, flips = 0, cur, last = 2;
        int said = 0;
        say("\nIPU1 watched for %d s (change the screen mode now, if that's wanted):\n", secs);
        watch_read(&r[0], was);
        while ((t = disp_cs() - t0) < (uint32_t)secs * 100u) {
            if ((RD(ccm + CCM_CCGR3) & 3) == 0) { say("  %5u cs: its clock went off; stopped watching\n", (unsigned)t); return 0; }
            watch_read(&r[0], v);
            for (int i = 0; i < NWATCH; i++)
                if (v[i] != was[i]) {
                    if (said++ < 200) say("  %5u cs: %s &%08X -> &%08X\n", (unsigned)t, watch_name[i], (unsigned)was[i], (unsigned)v[i]);
                    was[i] = v[i];
                }
            cur = RD(r[0].cm + 0x23c) >> DISP_BG & 1;
            if (last != 2 && cur != last) flips++;
            last = cur; looks++;
        }
        say("  %u looks: %d changes; the desktop's buffer flipped %u times\n", (unsigned)looks, said, (unsigned)flips);
        if (said) disp_look(1, &r[0]);
    }
    return 0;
}
