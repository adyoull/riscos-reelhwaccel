/*
 * hwvtest - hwvideo (riscos-reelhwaccel's one interface over the hardware
 * decoders) on the machine it runs on: an H.264 stream (Annex B) fed to
 * hwvideo an access unit at a time, as FFmpeg's h264_reelhw does, every
 * picture checked against FFmpeg's checksums. The decoder used is the
 * machine's own: the VideoCore on a Pi, the VPU on an ARMX6 (with NXP's
 * firmware named by ReelHWAccel$CODAFirmware, or in
 * Choices:ReelHWAccel.vpu_fw_imx6q, where !VPUFirmware puts it), or
 * (0.1.7) under RISC OS on Linux, Linux's own decoder (V4L2).
 *
 *   hwvtest [-o file] [-m n] [-b vcdec|coda|v4l2] [-H] [-n] [-r n] [-S n|k] [-T n] [-F n] [-w file] [-g WxH] [-W file] [-A] [-P WxH [-U] [-Q]] [-B file] [-N] clip.h264 [expected.crc]
 *      -o file   also add the report to file
 *      -m n      stop after n pictures
 *      -b name   that backend only (else this machine's)
 *      -H        hold frames: up to 3 held at once, released oldest first
 *      -n        (0.1.1) frames released unread: the decoding alone timed
 *      -r n      (0.1.3) n rounds, each a new decoder (hwvideo 0.4's coda
 *                keeps the firmware running between them): the time to
 *                open and to the first picture, each round
 *      -S n|k    (0.1.5) skipping (hwvideo_skip): n non-reference pictures,
 *                k all but I pictures; each picture shown must be one of
 *                FFmpeg's, in order, and shown + skipped all of them
 *      -T n      (0.1.6) skipping turned on and off every n access units
 *                sent (as Reel does when behind and caught up)
 *      -w file   (0.1.8) the first picture written to file, as I420
 *      -g WxH    (0.1.9) every picture also converted to WxH RGB in hardware
 *      -W file   (0.1.10) with -g: the first picture's RGB written to file (WxH words, red in the low byte)
 *      -A        (0.1.16) with -g: each conversion left running while decoding goes on (as a player: the frame
 *                held, nothing polled until the next picture), so the time is the two together
 *                (hwvideo_frame_to_rgb_start: the ARMX6's IPU2), timed, the
 *                first three checked against floating point
 *      -B file   (0.1.20) the first picture held for another program (a GPU driver's test kit): where its
 *                buffer is (hwvideo_frame_buffer: base, size, physical address, id, the planes) written
 *                to file as "name value" lines, the picture as I420 to file_yuv (for a CPU conversion
 *                to compare against); held until file is deleted (at most HWVTest$HoldSecs, else 600 s),
 *                then given back. Only one picture is decoded (as -m 1). (0.1.21) The ARMX6's and the
 *                VideoCore's frames (with -N, NV12: u_ is the UV plane, v_ 0)
 *      -N        (0.1.21) NV12 frames asked for (hwvideo_config.layout: the VideoCore gives them; the
 *                checks and -w still see I420, converted)
 *      -P WxH    (0.1.22) every picture shown on the screen by hwvideo_frame_show (the best way there is:
 *                the GPU, IPU2 or the ARM), scaled to WxH (0x0: its own size), its top left at screen
 *                pixel (64, 64); held as a player does (frame N given back once N+1 is on the screen);
 *                each show timed from the call to hwvideo_show_done, the ways counted, and the first
 *                picture on the screen compared with the ARM's nearest-pixel conversion. The screen is
 *                redrawn at the end (Wimp_ForceRedraw)
 *      -U        (0.1.22) with -P: two rectangles (the top and bottom halves), as a window partly covered
 *      -Q        (0.1.22) with -P: hwvideo_show_done polled until it says done (else hwvideo_show_wait)
 *      -F n      (0.1.6) fed as a player: n receives for each access unit
 *                sent (else one), so little is queued
 *      -R F,C    (0.1.27) as a player of F pictures a second that looks in every C centiseconds and does nothing with
 *                hwvideo between: each look takes the pictures due, then fills its queue of three (each copied out
 *                and given back, unless -n), sending no more than 12 access units ahead. How many weren't there when
 *                they were due, and how long it all took
 *      -X n      (0.1.27) after n pictures the program ends without closing anything, not even its exit handlers, as
 *                one that crashes: the next program to open the VPU should take it over
 *      (0.1.6) with -S or -T, a first decode with nothing skipped learns
 *      each picture's pts, and every picture shown must have its own
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel.h"
#include "../../hwvideo/hwvideo.h"
#include "../../hwvideo/ipu.h"

#define HWVTEST_VERSION "0.1.27"

#ifdef PROBE_TEST
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r);
#else
static _kernel_oserror *probe_swi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }
#endif

static FILE *out2;
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (out2) { va_start(ap, fmt); vfprintf(out2, fmt, ap); va_end(ap); }
}

static uint32_t now_cs(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    probe_swi(0x42, &r);                  /* OS_ReadMonotonicTime */
    return (uint32_t)r.r[0];
}

static void hv_log(void *h, const char *t)
{
    (void)h;
    if (getenv("HWVTest$Verbose") || strstr(t, " runs; the VPU running") || strstr(t, "opened in") ||
        strstr(t, "frames ready in") || !strncmp(t, "v4l2:", 5) || strstr(t, "skipped") || strstr(t, "skipping on")) say("  (%s)\n", t);   /* (0.1.2: where the time went, always) */
}

static uint32_t adler(uint32_t a, const uint8_t *p, size_t n)
{
    uint32_t s1 = a & 0xFFFF, s2 = a >> 16;
    while (n) {
        size_t k = n < 5552 ? n : 5552;
        n -= k;
        while (k--) { s1 += *p++; s2 += s1; }
        s1 %= 65521; s2 %= 65521;
    }
    return s2 << 16 | s1;
}

/* the stream's access units: each starts at an access unit delimiter, SPS,
   PPS or SEI after a slice, or at a slice whose first_mb_in_slice is 0 */
static size_t *au_off;
static int nau;
static int split(const uint8_t *s, size_t n)
{
    int cap = 0, slice = 0;
    nau = 0;
    for (size_t i = 0; i + 4 < n; i++) {
        int t, first;
        if (s[i] || s[i + 1] || s[i + 2] != 1) continue;
        t = s[i + 3] & 31;
        first = (t == 1 || t == 5) && (s[i + 4] & 0x80);
        if (nau == 0 || (slice && (t == 9 || t == 7 || t == 8 || t == 6 || first))) {
            size_t at = i > 0 && !s[i - 1] ? i - 1 : i;   /* (a four-byte start code) */
            if (nau == cap && !(au_off = realloc(au_off, (size_t)(cap = cap ? cap * 2 : 256) * sizeof *au_off))) return -1;
            au_off[nau] = nau == 0 ? 0 : at;
            nau++;
            slice = 0;
        }
        if (t == 1 || t == 5) slice = 1;
        i += 2;
    }
    if (nau == cap && !(au_off = realloc(au_off, (size_t)(cap + 1) * sizeof *au_off))) return -1;
    au_off[nau] = n;
    return 0;
}

static uint32_t *want;
static int nwant, want_w, want_h;
static int read_crc(const char *name)
{
    FILE *f = fopen(name, "r");
    char line[256];
    int cap = 0;
    nwant = want_w = want_h = 0;
    if (!f) { say("Can't read the checksums %s (%s)\n", name, strerror(errno)); return -1; }
    while (fgets(line, sizeof line, f)) {
        char *x;
        if (line[0] == '#') { sscanf(line, "#dimensions 0: %dx%d", &want_w, &want_h); continue; }
        if (!(x = strstr(line, "0x"))) continue;
        if (nwant == cap && !(want = realloc(want, (size_t)(cap = cap ? cap * 2 : 256) * sizeof *want))) { fclose(f); return -1; }
        want[nwant++] = (uint32_t)strtoul(x, NULL, 16);
    }
    fclose(f);
    return 0;
}

/* (0.1.8) signatures, as VCDecTest's: FFmpeg's pictures as block means (an 8x8 grid of Y, 4x4 of U and of
   V: 96 numbers a picture, tools/mmaldecode/mksig.py). The Pi's VideoCore isn't always bit-exact with
   FFmpeg (a few values 1 out), so a picture whose checksum differs is "within rounding" if no block mean
   differs by more than 1.0 */
#define SIGN 96
static float (*sig)[SIGN];
static int nsig;

static int read_sigs(const char *name)
{
    FILE *f = fopen(name, "r");
    int cap = 0;
    float v[SIGN];
    nsig = 0;
    if (!f) { say("Can't read the signatures %s (%s)\n", name, strerror(errno)); return -1; }
    for (;;) {
        int k;
        for (k = 0; k < SIGN; k++) if (fscanf(f, "%f", &v[k]) != 1) break;
        if (k < SIGN) break;
        if (nsig == cap && !(sig = realloc(sig, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *sig))) { fclose(f); return -1; }
        memcpy(sig[nsig++], v, sizeof v);
    }
    fclose(f);
    return 0;
}

static void grid(const uint8_t *p, uint32_t w, uint32_t h, int n, float *out)
{
    for (int gy = 0; gy < n; gy++)
        for (int gx = 0; gx < n; gx++) {
            uint32_t y0 = h * (uint32_t)gy / (uint32_t)n, y1 = h * (uint32_t)(gy + 1) / (uint32_t)n;
            uint32_t x0 = w * (uint32_t)gx / (uint32_t)n, x1 = w * (uint32_t)(gx + 1) / (uint32_t)n;
            double sum = 0;
            for (uint32_t y = y0; y < y1; y++)
                for (uint32_t x = x0; x < x1; x++) sum += p[y * w + x];
            *out++ = (float)(sum / (double)((y1 - y0) * (x1 - x0)));
        }
}

/* the picture (packed I420, w x h) within rounding of FFmpeg's picture j */
static int close_to(const uint8_t *p, int w, int h, int j)
{
    uint32_t cw = (uint32_t)(w + 1) / 2, ch = (uint32_t)(h + 1) / 2;
    float g[SIGN], m = 0;
    if (j < 0 || j >= nsig) return 0;
    grid(p, (uint32_t)w, (uint32_t)h, 8, g);
    grid(p + (size_t)w * (size_t)h, cw, ch, 4, g + 64);
    grid(p + (size_t)w * (size_t)h + cw * ch, cw, ch, 4, g + 80);
    for (int k = 0; k < SIGN; k++) { float d = g[k] > sig[j][k] ? g[k] - sig[j][k] : sig[j][k] - g[k]; if (d > m) m = d; }
    return m <= 1.0f;
}


/* (0.1.22) -P: shown by hwvideo_frame_show, as a player: the frame before given back once this one is on the screen */
static int show_poll, show_w = -1, show_h, show_split, show_n, show_ways[4], show_refused, show_checked;
static hwvideo_frame *show_prev;
static uint32_t show_cs, show_polls, show_call_cs;   /* (show_call_cs: (0.1.25) of show_cs, in the call itself) */
static double show_mean;
static int show_worst;
static char show_why[300];
static int show_check(hwvideo_frame *fr, const uint8_t *i420, int iw, int ih, int sw, int sh)
{
    int in[] = { 0, 6, 9, 148, -1 }, out[4], cw = (iw + 1) / 2, ch = (ih + 1) / 2, worst = 0;
    double sum = 0, n = 0;
    _kernel_swi_regs r;
    (void)fr;
    memset(&r, 0, sizeof r);
    r.r[0] = (long)(uintptr_t)in; r.r[1] = (long)(uintptr_t)out;
    if (probe_swi(0x31, &r) || out[2] != 5) return -1;
    for (int y = 0; y < sh; y += 3)
        for (int x = 0; x < sw; x += 3) {
            const uint8_t *o = (const uint8_t *)(uintptr_t)(uint32_t)out[3] + (size_t)(64 + y) * (size_t)out[1] + (size_t)(64 + x) * 4;
            int sx = (int)(((2LL * x + 1) * iw) / (2LL * sw)), sy = (int)(((2LL * y + 1) * ih) / (2LL * sh));
            double Y = (i420[sy * iw + sx] - 16) * 255.0 / 219, U = (i420[(size_t)iw * ih + (sy / 2) * cw + sx / 2] - 128) * 255.0 / 224,
                   V = (i420[(size_t)iw * ih + (size_t)cw * ch + (sy / 2) * cw + sx / 2] - 128) * 255.0 / 224, rgb[3];
            rgb[0] = Y + 1.402 * V; rgb[1] = Y - 0.344136 * U - 0.714136 * V; rgb[2] = Y + 1.772 * U;
            for (int c = 0; c < 3; c++) {
                double e = rgb[c] < 0 ? 0 : rgb[c] > 255 ? 255 : rgb[c];
                int d = (int)o[(out[0] >> 14 & 1) ? 2 - c : c] - (int)(e + 0.5);
                if (d < 0) d = -d;
                sum += d; n++;
                if (d > worst) worst = d;
            }
        }
    show_mean = n ? sum / n : 0;
    return worst;
}

/* (0.1.27) -R */
static int play_fps, play_cs;
static int die_after;               /* -X */

/* EOF or an error; *shown, *right (checksums, if asked) */
static int play(hwvideo *d, const uint8_t *s, uint8_t *pic, int noread, int check, int *shown, int *right)
{
    int k = 0, eos = 0, r = 0, have = 0, taken = 0, missed = 0, looks = 0, worst = 0, was_due = 0;   /* (pictures ready, and taken by the player) */
    uint32_t t_start = 0, t_look = now_cs(), t_last = t_look;
    *shown = *right = 0;
    for (;;) {
        uint32_t t = now_cs();
        int due;
        if ((int32_t)(t - t_look) < 0) continue;       /* (away) */
        t_look = t + (uint32_t)play_cs;
        looks++;
        if (!t_start && (have >= 3 || r == HWVIDEO_EOF)) t_start = t;
        due = t_start ? (int)((uint64_t)(t - t_start) * (unsigned)play_fps / 100) + 1 : 0;
        while (taken < due && have > 0) {
            have--;
            if (taken++ < was_due) missed++;           /* (it was due at the last look, and wasn't there) */
        }
        if (due > taken && r != HWVIDEO_EOF && due - taken > worst) worst = due - taken;
        was_due = due;
        if (r == HWVIDEO_EOF && !have) break;
        while (have < 3 && r != HWVIDEO_EOF) {
            hwvideo_frame *fr;
            if ((r = hwvideo_receive(d, &fr)) == HWVIDEO_OK) {
                hwvideo_frame_info in;
                hwvideo_frame_info_get(fr, &in);
                if (!noread) {
                    size_t y = (size_t)in.width * (size_t)in.height, uv = (size_t)((in.width + 1) / 2) * (size_t)((in.height + 1) / 2);
                    uint8_t *pl[3] = { pic, pic + y, pic + y + uv };
                    int st[3] = { in.width, (in.width + 1) / 2, (in.width + 1) / 2 };
                    hwvideo_frame_to_i420(fr, pl, st);
                    if (check && *shown < nwant && adler(0, pic, y + 2 * uv) == want[*shown]) ++*right;
                }
                hwvideo_frame_release(fr);
                ++*shown; have++; t_last = now_cs();
            } else if (r == HWVIDEO_AGAIN) {
                int q;
                if (now_cs() - t_last > 500) { say("Nothing from the decoder in 5 s\n"); return r; }
                if (k >= nau) {
                    if (!eos && hwvideo_send_eos(d) == HWVIDEO_OK) { eos = 1; continue; }
                    break;
                }
                if (k - *shown >= 12) break;
                q = hwvideo_send(d, s + au_off[k], au_off[k + 1] - au_off[k], (int64_t)k * 1000, k, 0);
                if (q == HWVIDEO_OK) k++;
                else if (q != HWVIDEO_AGAIN) return q;
                else break;
            } else if (r != HWVIDEO_EOF) return r;
        }
    }
    {
        uint32_t cs = now_cs() - t_start;
        say("Player: %d pictures at %d a second, a look every %d cs (%d looks): %d not there when due (the latest %d pictures behind); "
            "%u cs, %u a second (it should be %u cs)\n", *shown, play_fps, play_cs, looks, missed, worst, (unsigned)cs,
            (unsigned)(cs ? (uint32_t)*shown * 100 / cs : 0), (unsigned)*shown * 100 / (unsigned)play_fps);
    }
    return r;
}

/* 1 if the frame is kept (given back at the next show, or at the end) */
static int show_one(hwvideo_frame *fr, const uint8_t *i420)
{
    hwvideo_frame_info in;
    hwvideo_rect rc[2];
    uint32_t t0;
    int sw, sh, n = 1, r;
    if (show_w < 0 || show_refused) return 0;
    hwvideo_frame_info_get(fr, &in);
    sw = show_w ? show_w : in.width; sh = show_h ? show_h : in.height;
    rc[0].x = 64; rc[0].y = 64; rc[0].w = sw; rc[0].h = sh; rc[0].sx = rc[0].sy = 0;
    if (show_split) {
        rc[0].h = sh / 2;
        rc[1] = rc[0]; rc[1].y = 64 + sh / 2; rc[1].sy = sh / 2; rc[1].h = sh - sh / 2;
        n = 2;
    }
    t0 = now_cs();
    r = hwvideo_frame_show(fr, rc, n, sw, sh, 0);
    show_call_cs += now_cs() - t0;
    if (r != HWVIDEO_OK) { say("Show: picture %d not shown: %s\n", show_n, hwvideo_show_why()); show_refused = 1; return 0; }
    if (!show_why[0] && hwvideo_show_why()[0]) snprintf(show_why, sizeof show_why, "%s", hwvideo_show_why());
    show_ways[hwvideo_show_way()]++;
    if (show_poll) while (!hwvideo_show_done(fr)) show_polls++;
    else while (!hwvideo_show_wait(fr, 100)) show_polls++;
    show_cs += now_cs() - t0;
    if (show_n++ == 0 && i420) { show_worst = show_check(fr, i420, in.width, in.height, sw, sh); show_checked = 1; }
    if (show_prev) hwvideo_frame_release(show_prev);
    show_prev = fr;
    return 1;
}

static void show_end(void)
{
    _kernel_swi_regs r;
    if (show_prev) { hwvideo_frame_release(show_prev); show_prev = NULL; }
    if (show_w < 0 || !show_n) return;
    say("Shown (hwvideo_frame_show at (64, 64)%s): %d pictures, %d by the GPU, %d by IPU2, %d by the ARM; %u.%u ms each from the call to on the screen (%u %s)\n",
        show_split ? ", two rectangles" : "", show_n, show_ways[1], show_ways[2], show_ways[3], (unsigned)(show_cs * 10 / (uint32_t)show_n),
        (unsigned)(show_cs * 100 / (uint32_t)show_n % 10), (unsigned)show_polls,
        show_poll ? "polls of hwvideo_show_done" : "waits of a second timed out (hwvideo_show_wait)");
    say("Shown: %u.%u ms of that in the call, the rest waiting for it to be done\n", (unsigned)(show_call_cs * 10 / (uint32_t)show_n),
        (unsigned)(show_call_cs * 100 / (uint32_t)show_n % 10));
    if (show_why[0]) say("Shown: not the GPU or not IPU2 because %s\n", show_why);
    if (show_checked && show_worst >= 0)
        say("Shown: the first picture on the screen against the ARM's nearest-pixel conversion: mean %.2f out, worst %d (the GPU and IPU2 filter: a guide)\n",
            show_mean, show_worst);
    memset(&r, 0, sizeof r);
    r.r[0] = -1; r.r[1] = 0; r.r[2] = 0; r.r[3] = 0x10000; r.r[4] = 0x10000;
    probe_swi(0x400D1, &r);                       /* (Wimp_ForceRedraw: the desktop drawn again over what was shown) */
    memset(show_ways, 0, sizeof show_ways); show_n = 0; show_cs = show_polls = show_call_cs = 0; show_why[0] = 0; show_checked = 0;
}

/* (0.1.9) -g: every picture also converted to RGB by hwvideo_frame_to_rgb_start (the ARMX6's IPU2), timed,
   and the first three checked against floating point (BT.601 video range; bilinear across the picture) */
static int rgb_w, rgb_h, rgb_n, rgb_checked, rgb_worst, rgb_refused, rgb_wx, rgb_wy, rgb_wc, rgb_got, rgb_want;
static const char *rgb_dump;
static int rgb_along;                         /* (0.1.16) -A */
static int rgb_by_module;                     /* (0.1.18) HWVideoIPU's poll word there at the first start */
static hwvideo_frame *rgb_held;               /* (-A) the frame being converted */
static uint32_t rgb_wait_cs;                  /* (-A) time spent waiting for IPU2 to finish */
static uint32_t rgb_cs, rgb_polls;
static uint32_t *rgb_mem;

/* worst difference from floating point, as the IC works: the chroma made 4:4:4 by repeating it (so a sharp edge in
   colour stays sharp), halved by averaging as the downsizer does, then bilinear where each tile samples (its own
   step, as Linux's: a hair from x * (iw - 1) / (ow - 1), which at a hard edge is far out). Also counted: the mean,
   and the share more than 16 out */
static double rgb_sum, rgb_cnt, rgb_far, *rgb_px, *rgb_py;
static uint32_t rgb_dx, rgb_dy;
static int rgb_compare(const uint8_t *i420, int iw, int ih, const uint32_t *out, int ow, int oh)
{
    int cw = (iw + 1) / 2, ch = (ih + 1) / 2, worst = 0, hw, hh, nx, ny;
    const uint8_t *pl[3] = { i420, i420 + (size_t)iw * ih, i420 + (size_t)iw * ih + (size_t)cw * ch };
    float *hp;
    if (!rgb_px) {
        rgb_px = malloc(sizeof *rgb_px * (size_t)ow); rgb_py = malloc(sizeof *rgb_py * (size_t)oh);
        if (!rgb_px || !rgb_py || !ipu_positions((uint32_t)iw, (uint32_t)ow, 1, rgb_px, &rgb_dx) ||
            !ipu_positions((uint32_t)ih, (uint32_t)oh, 0, rgb_py, &rgb_dy)) {
            free(rgb_px); free(rgb_py); rgb_px = rgb_py = NULL;
            return 999;
        }
    }
    nx = 1 << rgb_dx; ny = 1 << rgb_dy; hw = iw >> rgb_dx; hh = ih >> rgb_dy;
    if (!(hp = malloc(sizeof *hp * 3 * (size_t)hw * hh))) return 999;
    for (int p = 0; p < 3; p++) {                 /* the planes, 4:4:4 and halved */
        int sh = p ? 1 : 0, st = p ? cw : iw;
        for (int y = 0; y < hh; y++)
            for (int x = 0; x < hw; x++) {
                int sum = 0;
                for (int j = 0; j < ny; j++) for (int i = 0; i < nx; i++) sum += pl[p][((y * ny + j) >> sh) * st + ((x * nx + i) >> sh)];
                hp[((size_t)p * hh + y) * hw + x] = (float)sum / (nx * ny);
            }
    }
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            double sxp = rgb_px[x], syp = rgb_py[y], yuv[3], rgb[3], fx, fy;
            int x0, y0, x1, y1;
            if (sxp > hw - 1) sxp = hw - 1;
            if (syp > hh - 1) syp = hh - 1;
            x0 = (int)sxp; y0 = (int)syp; x1 = x0 + 1 < hw ? x0 + 1 : x0; y1 = y0 + 1 < hh ? y0 + 1 : y0;
            fx = sxp - x0; fy = syp - y0;
            for (int p = 0; p < 3; p++) {
                const float *q = hp + (size_t)p * hh * hw;
                yuv[p] = (q[y0 * hw + x0] * (1 - fx) + q[y0 * hw + x1] * fx) * (1 - fy) + (q[y1 * hw + x0] * (1 - fx) + q[y1 * hw + x1] * fx) * fy;
            }
            {
                double Y = (yuv[0] - 16) * 255 / 219, U = (yuv[1] - 128) * 255 / 224, V = (yuv[2] - 128) * 255 / 224;
                uint32_t px = out[(size_t)y * ow + x];
                rgb[0] = Y + 1.402 * V; rgb[1] = Y - 0.344136 * U - 0.714136 * V; rgb[2] = Y + 1.772 * U;
                for (int c = 0; c < 3; c++) {
                    double e = rgb[c] < 0 ? 0 : rgb[c] > 255 ? 255 : rgb[c];
                    int d = (int)(px >> (8 * c) & 0xff) - (int)(e + 0.5);
                    if (d < 0) d = -d;
                    rgb_sum += d; rgb_cnt++;
                    if (d > 16) rgb_far++;
                    if (d > worst) {
                        worst = d;
                        if (worst > rgb_worst) { rgb_wx = x; rgb_wy = y; rgb_wc = c; rgb_got = (int)(px >> (8 * c) & 0xff); rgb_want = (int)(e + 0.5); }
                    }
                }
            }
        }
    free(hp);
    return worst;
}

/* (-A) the conversion under way waited for and its frame given back: 0, or -1 if it failed */
static int rgb_finish(void)
{
    uint32_t t0 = now_cs();
    int r;
    if (!rgb_held) return 0;
    while ((r = hwvideo_rgb_poll()) == 0) rgb_polls++;
    rgb_wait_cs += now_cs() - t0;
    hwvideo_frame_release(rgb_held);
    rgb_held = NULL;
    if (r != 1) { say("RGB: picture %d: %s\n", rgb_n, hwvideo_rgb_error()); rgb_refused = 1; return -1; }
    rgb_n++;
    return 0;
}

/* 1 if the frame is kept (-A: given back once converted) */
static int rgb_one(hwvideo_frame *fr, const uint8_t *i420, int iw, int ih)
{
    uint32_t t0;
    int r;
    if (!rgb_w || rgb_refused) return 0;
    if (rgb_along) {
        if (rgb_finish() < 0) return 0;
        if (!rgb_mem && !(rgb_mem = hwvideo_rgb_alloc((size_t)rgb_w * rgb_h * 4))) {
            say("RGB: no memory for it (%s)\n", hwvideo_rgb_error()); rgb_refused = 1; return 0;
        }
        if (!rgb_n && !rgb_held) rgb_by_module = hwvideo_rgb_pollword() != NULL;
        if ((r = hwvideo_frame_to_rgb_start(fr, rgb_mem, rgb_w * 4, rgb_w, rgb_h, 0)) != HWVIDEO_OK) {
            say("RGB: not in hardware (%d: %s)\n", r, hwvideo_rgb_error()); rgb_refused = 1; return 0;
        }
        rgb_held = fr;
        return 1;
    }
    if (!rgb_mem && !(rgb_mem = hwvideo_rgb_alloc((size_t)rgb_w * rgb_h * 4))) {
        say("RGB: no memory for it (%s)\n", hwvideo_rgb_error()); rgb_refused = 1; return 0;
    }
    t0 = now_cs();
    if (!rgb_n) rgb_by_module = hwvideo_rgb_pollword() != NULL;
    if ((r = hwvideo_frame_to_rgb_start(fr, rgb_mem, rgb_w * 4, rgb_w, rgb_h, 0)) != HWVIDEO_OK) {
        say("RGB: not in hardware (%d: %s)\n", r, hwvideo_rgb_error()); rgb_refused = 1; return 0;
    }
    while ((r = hwvideo_rgb_poll()) == 0) rgb_polls++;
    rgb_cs += now_cs() - t0;
    if (r != 1) { say("RGB: picture %d: %s\n", rgb_n, hwvideo_rgb_error()); rgb_refused = 1; return 0; }
    if (!rgb_n && rgb_dump) {
        FILE *df = fopen(rgb_dump, "wb");
        if (!df || fwrite(rgb_mem, 4, (size_t)rgb_w * rgb_h, df) != (size_t)rgb_w * rgb_h) say("RGB: can't write %s\n", rgb_dump);
        if (df) fclose(df);
    }
    if (rgb_checked < 3 && i420) {
        int w = rgb_compare(i420, iw, ih, rgb_mem, rgb_w, rgb_h);
        if (w > rgb_worst) rgb_worst = w;
        rgb_checked++;
    }
    rgb_n++;
    return 0;
}

static const char *lname(int l)
{
    return l == HWVIDEO_LAYOUT_NV12 ? "NV12" : l == HWVIDEO_LAYOUT_SAND128 ? "SAND128" : l == HWVIDEO_LAYOUT_SAND30 ? "SAND30" : "I420";
}

/* (0.1.20) -B: the frame held for another program; 0, or 1 if its buffer can't be said */
static int hold_for_kit(hwvideo_frame *fr, const char *file, const uint8_t *i420, int w, int h)
{
    hwvideo_buffer b;
    char yuv[256];
    FILE *f;
    int r, secs = getenv("HWVTest$HoldSecs") ? atoi(getenv("HWVTest$HoldSecs")) : 600;
    uint32_t t0;
    size_t n = (size_t)w * h + 2 * (size_t)((w + 1) / 2) * ((h + 1) / 2);
    if ((r = hwvideo_frame_buffer(fr, &b)) != HWVIDEO_OK) {
        say("Hold: hwvideo_frame_buffer %d (the frame doesn't say where its buffer is)\n", r);
        return 1;
    }
    snprintf(yuv, sizeof yuv, "%s_yuv", file);
    if (!(f = fopen(yuv, "wb")) || fwrite(i420, 1, n, f) != n) { say("Hold: can't write %s\n", yuv); if (f) fclose(f); return 1; }
    fclose(f);
    if (!(f = fopen(file, "w"))) { say("Hold: can't write %s\n", file); return 1; }
    fprintf(f, "layout %s\nwidth %d\nheight %d\nbase &%08X\nsize %u\nphys &%08X\nid %u\ncached %d\n", lname(b.layout), w, h,
            (unsigned)(uintptr_t)b.base, (unsigned)b.size, (unsigned)b.phys, (unsigned)b.id, b.cached);
    if (b.layout != HWVIDEO_LAYOUT_I420) fprintf(f, "x %d\ny %d\n", b.x, b.y);
    for (int i = 0; i < 3; i++) fprintf(f, "%c_offset %u\n%c_stride %u\n", "yuv"[i], (unsigned)b.offset[i], "yuv"[i], (unsigned)b.stride[i]);
    fprintf(f, "yuv %s\n", yuv);
    fclose(f);
    say("Hold: %dx%d %s picture held in its buffer: base &%08X, %u bytes, physical &%08X, id %u, %s; Y +%u (stride %u), U +%u (%u), "
        "V +%u (%u)\n", w, h, lname(b.layout), (unsigned)(uintptr_t)b.base, (unsigned)b.size, (unsigned)b.phys, (unsigned)b.id,
        b.cached ? "cacheable" : "not cacheable", (unsigned)b.offset[0], (unsigned)b.stride[0], (unsigned)b.offset[1],
        (unsigned)b.stride[1], (unsigned)b.offset[2], (unsigned)b.stride[2]);
    say("Hold: written to %s (the picture as I420: %s); delete %s to give it back (else in %d s)\n", file, yuv, file, secs);
    t0 = now_cs();
    for (;;) {
        FILE *g = fopen(file, "r");
        if (!g) break;
        fclose(g);
        if ((int)(now_cs() - t0) >= secs * 100) { say("Hold: not deleted in %d s: given back anyway\n", secs); break; }
        { uint32_t t1 = now_cs(); while (now_cs() - t1 < 10) {} }   /* (a tenth of a second) */
    }
    say("Hold: given back after %u cs\n", (unsigned)(now_cs() - t0));
    return 0;
}

int probe_main(int argc, char **argv)
{
    const char *report = NULL, *clip = NULL, *crc = NULL, *backend = NULL, *dump = NULL, *sigs = NULL, *kit = NULL;
    int nv12 = 0;
    int skip = HWVIDEO_SKIP_NONE, last_j = -1, rounds = 1, round, bad = 0, maxpics = 0, hold = 0, noread = 0, ret = 1, shown = 0, right = 0, wrong = 0, k = 0, eos = 0, r = 0;
    uint32_t last_progress;
    uint8_t *s = NULL, *pic = NULL;
    long len = 0;
    FILE *f;
    hwvideo *d = NULL;
    hwvideo_config c;
    hwvideo_caps caps;
    hwvideo_frame *held[3];
    int nheld = 0;
    int near = 0, anynear = 0, nskipped = 0, toggle = 0, feed = 1, ptscheck = 0, ptswrong = 0, tog_on = 0, iter = 0, skipping;
    int64_t *ref_pts = NULL;
    uint32_t t0, t_open, cs_send = 0, cs_recv = 0, t_all = 0, cs_all;
    out2 = NULL; want = NULL; au_off = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *n = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-o") && n) { report = n; i++; }
        else if (!strcmp(a, "-m") && n) { maxpics = atoi(n); i++; }
        else if (!strcmp(a, "-b") && n) { backend = n; i++; }
        else if (!strcmp(a, "-w") && n) { dump = n; i++; }
        else if (!strcmp(a, "-W") && n) { rgb_dump = n; i++; }
        else if (!strcmp(a, "-A")) rgb_along = 1;
        else if (!strcmp(a, "-P") && n) { if (sscanf(n, "%dx%d", &show_w, &show_h) != 2) show_w = show_h = 0; i++; }
        else if (!strcmp(a, "-U")) show_split = 1;
        else if (!strcmp(a, "-Q")) show_poll = 1;
        else if (!strcmp(a, "-g") && n) { if (sscanf(n, "%dx%d", &rgb_w, &rgb_h) != 2) rgb_w = rgb_h = 0; i++; }
        else if (!strcmp(a, "-H")) hold = 1;
        else if (!strcmp(a, "-B") && n) { kit = n; i++; }
        else if (!strcmp(a, "-N")) nv12 = 1;
        else if (!strcmp(a, "-n")) noread = 1;
        else if (!strcmp(a, "-X") && n) { die_after = atoi(n); i++; }
        else if (!strcmp(a, "-R") && n) { if (sscanf(n, "%d,%d", &play_fps, &play_cs) != 2 || play_fps < 1 || play_cs < 1) play_fps = 0; i++; }
        else if (!strcmp(a, "-S") && n) { skip = n[0] == 'k' ? HWVIDEO_SKIP_NONKEY : HWVIDEO_SKIP_NONREF; i++; }
        else if (!strcmp(a, "-T") && n) { toggle = atoi(n) < 1 ? 1 : atoi(n); i++; }
        else if (!strcmp(a, "-F") && n) { feed = atoi(n) < 1 ? 1 : atoi(n); i++; }
        else if (!strcmp(a, "-r") && n) { rounds = atoi(n) < 1 ? 1 : atoi(n) > 50 ? 50 : atoi(n); i++; }
        else if (!clip) clip = a;
        else if (!crc) crc = a;
        else if (!sigs) sigs = a;
        else { printf("Usage: hwvtest [-o file] [-m n] [-b vcdec|coda|v4l2] [-H] [-n] [-r n] [-S n|k] [-T n] [-F n] [-w file] [-g WxH] [-W file] [-A] [-P WxH [-U] [-Q]] [-B file] [-N] clip.h264 [expected.crc [expected.sig]]\n"); return 2; }
    }
    if (kit) maxpics = 1;
    if (noread) crc = NULL;
    if (!clip) { printf("Usage: hwvtest [-o file] [-m n] [-b vcdec|coda|v4l2] [-H] [-n] [-r n] [-S n|k] [-T n] [-F n] [-w file] [-g WxH] [-W file] [-A] [-P WxH [-U] [-Q]] [-B file] [-N] clip.h264 [expected.crc [expected.sig]]\n"); return 2; }
    if (report) out2 = fopen(report, "a");
    say("\n==== HWVTest %s (hwvideo %s): %s%s%s%s%s\n", HWVTEST_VERSION, HWVIDEO_VERSION, clip, hold ? ", -H" : "", noread ? ", -n" : "",
        nv12 ? ", -N (NV12 frames asked for)" : "",
        skip == HWVIDEO_SKIP_NONREF ? ", -S n (non-reference pictures skipped)" : skip == HWVIDEO_SKIP_NONKEY ? ", -S k (all but I pictures skipped)" : "");
    if (!(f = fopen(clip, "rb")) || fseek(f, 0, SEEK_END) || (len = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET) ||
        !(s = malloc((size_t)len)) || fread(s, 1, (size_t)len, f) != (size_t)len) {
        say("Can't read %s (%s)\n\nResult: not decoded\n", clip, f ? "short" : strerror(errno));
        if (f) fclose(f);
        goto out;
    }
    fclose(f);
    if (split(s, (size_t)len) || nau < 1) { say("Not an H.264 stream\n\nResult: not decoded\n"); goto out; }
    if (crc && read_crc(crc)) goto out;
    if (crc && sigs && read_sigs(sigs)) goto out;
    hwvideo_config_init(&c);
    c.codec = HWVIDEO_H264;
    c.width = want_w ? want_w : 1920;
    c.height = want_h ? want_h : 1080;   /* (0.1.21: 1080, not 1088: the VideoCore opened at 1088 for a 1080p stream
                                              gave nothing on the Pi) */
    c.out_buffers = hold || show_w >= 0 ? 6 : 0;   /* (0.1.23: -P holds the picture shown until the next is on the screen) */
    c.log = hv_log;
    if (nv12) c.layout = HWVIDEO_LAYOUT_NV12;
    if (backend) c.backend = !strcmp(backend, "coda") ? HWVIDEO_BACKEND_CODA : !strcmp(backend, "v4l2") ? HWVIDEO_BACKEND_V4L2 :
                             HWVIDEO_BACKEND_VCDEC;
    say("Stream: %ld bytes, %d access units%s\n", len, nau, crc ? "" : " (no checksums: not checked)");
    if (hwvideo_probe(&c, &caps) != HWVIDEO_OK) {
        say("No hardware decoder: %s\n\nResult: no decoder here\n", caps.why_not);
        goto out;
    }
    pic = malloc((size_t)1920 * 1088 * 2);     /* (0.1.26: the largest, as a stream may grow part way) */
    if (toggle || feed > 1) say("Fed: %d receives an access unit%s\n", feed, toggle ? "; skipping turned on and off every" : "");
    if (toggle) say("  %d access units\n", toggle);
    ptscheck = crc && (skip || toggle) && (ref_pts = calloc((size_t)nwant + 1, sizeof *ref_pts)) != NULL;
    for (round = ptscheck ? 0 : 1; round <= rounds; round++) {
        skipping = round > 0 && (skip || toggle);
        shown = right = near = wrong = k = eos = iter = ptswrong = tog_on = 0;
        nskipped = 0;
        last_j = -1;
        if (round == 0) say("\n-- First, every picture decoded, for the pts\n");
        cs_send = cs_recv = 0;
        if (rounds > 1 && round > 0) say("\n-- Round %d of %d\n", round, rounds);
        t_open = t0 = now_cs();
        if ((r = hwvideo_open(&d, &c)) != HWVIDEO_OK) {
            say("Open: %d, %s\n\nResult: not opened\n", r, hwvideo_open_error());
            ret = 1;
            goto out;
        }
        hwvideo_get_caps(d, &caps);
        say("Decoder: %s, opened in %u cs\n", caps.name, (unsigned)(now_cs() - t0));
        if (round > 0 && skip && !toggle) tog_on = 1;
        if (round > 0 && skip && !toggle && (r = hwvideo_skip(d, skip)) != HWVIDEO_OK) { say("Skipping: %d, this decoder can't\n\nResult: not decoded\n", r); ret = 1; goto out; }
        t_all = last_progress = now_cs();
        if (play_fps) {
            r = play(d, s, pic, noread, crc != NULL && !noread, &shown, &right);
            if (r != HWVIDEO_EOF) say("Decode: %d, %s\n", r, hwvideo_error(d));
            wrong = crc && !noread ? shown - right : 0;
        } else for (;;) {
            hwvideo_frame *fr;
            if (k < nau && round > 0 && iter++ % feed) {
                /* (-F: this turn, only a receive) */
            } else if (k < nau) {                  /* the next access unit, while there's room */
                t0 = now_cs();
                r = hwvideo_send(d, s + au_off[k], au_off[k + 1] - au_off[k], (int64_t)k * 1000, k, 0);
                cs_send += now_cs() - t0;
                if (r == HWVIDEO_OK) {
                    k++; last_progress = now_cs();
                    if (round > 0 && toggle && k % toggle == 0) {   /* (-T: on, off, on...) */
                        tog_on = !tog_on;
                        if (hwvideo_skip(d, tog_on ? (skip ? skip : HWVIDEO_SKIP_NONREF) : HWVIDEO_SKIP_NONE) != HWVIDEO_OK) {
                            say("Skipping: this decoder can't\n"); r = HWVIDEO_UNSUPPORTED; break;
                        }
                    }
                }
                else if (r != HWVIDEO_AGAIN) { say("Send %d: %d, %s\n", k, r, hwvideo_error(d)); break; }
            } else if (!eos) {
                if ((r = hwvideo_send_eos(d)) == HWVIDEO_AGAIN) {}   /* (0.1.21: the VideoCore's input full: again) */
                else if (r != HWVIDEO_OK) { say("End of stream: %d, %s\n", r, hwvideo_error(d)); break; }
                else eos = 1;
            }
            t0 = now_cs();
            r = hwvideo_receive(d, &fr);
            cs_recv += now_cs() - t0;
            if (r == HWVIDEO_AGAIN && now_cs() - last_progress > 500) { say("Nothing from the decoder in 5 s\n"); break; }
            if (r == HWVIDEO_OK && noread) {
                last_progress = now_cs();
                if (shown == 0) { hwvideo_frame_info in; hwvideo_frame_info_get(fr, &in); say("First picture: %dx%d, %u cs after the open began\n", in.width, in.height, (unsigned)(now_cs() - t_open)); }
                shown++;
                if (die_after && shown >= die_after) { say("Ending here, nothing closed (-X)\n"); if (out2) fclose(out2); fflush(stdout); _exit(0); }
                if (!rgb_one(fr, NULL, 0, 0) && !show_one(fr, NULL)) hwvideo_frame_release(fr);   /* (0.1.16: -g with -n too, unchecked) */
                if (maxpics && shown >= maxpics) { r = HWVIDEO_EOF; break; }
            } else if (r == HWVIDEO_OK) {
                hwvideo_frame_info in;
                uint8_t *pl[3];
                int st[3];
                size_t ysz;
                uint32_t a;
                last_progress = now_cs();
                hwvideo_frame_info_get(fr, &in);
                ysz = (size_t)in.width * (size_t)in.height;
                pl[0] = pic; pl[1] = pic + ysz; pl[2] = pl[1] + (size_t)((in.width + 1) / 2) * (size_t)((in.height + 1) / 2);
                st[0] = in.width; st[1] = st[2] = (in.width + 1) / 2;
                if (hwvideo_frame_to_i420(fr, pl, st) != HWVIDEO_OK) { say("Picture %d: not converted\n", shown); wrong++; }
                a = adler(0, pic, ysz + 2 * (size_t)st[1] * (size_t)((in.height + 1) / 2));
                if (dump && shown == 0 && round <= 1) {   /* (0.1.8) the first picture, as I420, for a look */
                    FILE *w = fopen(dump, "wb");
                    if (w) { fwrite(pic, 1, ysz + 2 * (size_t)st[1] * (size_t)((in.height + 1) / 2), w); fclose(w); }
                }
                if (crc && round == 0 && shown < nwant && a == want[shown]) { right++; ref_pts[shown] = in.pts; }
                else if (crc && skipping) {      /* (skipping: one of FFmpeg's, after the last one matched, with its own pts) */
                    int j = -1;
                    for (int q = last_j + 1; q < nwant && j < 0; q++) if (want[q] == a) j = q;
                    if (j >= 0) {
                        right++; last_j = j;
                        if (ptscheck && in.pts != ref_pts[j] && ptswrong++ < 5)
                            say("Picture %d (FFmpeg's %d): pts %lld, should be %lld\n", shown, j, (long long)in.pts, (long long)ref_pts[j]);
                    }
                    else if (wrong++ < 10) say("Picture %d (%dx%d): checksum &%08X, none of FFmpeg's after its picture %d\n", shown, in.width,
                                               in.height, (unsigned)a, last_j);
                } else if (crc && shown < nwant && a == want[shown]) right++;
                else if (crc && !skipping && close_to(pic, in.width, in.height, shown)) near++;
                else if (crc) {
                    int j = -1;
                    for (int q = 0; q < nwant && j < 0; q++) if (want[q] == a) j = q;
                    if (wrong++ < 10) {
                        if (j >= 0) say("Picture %d: FFmpeg's picture %d (out of order)\n", shown, j);
                        else {
                            int c = -1;     /* (0.1.8) with signatures: the FFmpeg picture it's within rounding of, if any */
                            for (int q = 0; nsig && q < nwant && c < 0; q++) if (close_to(pic, in.width, in.height, q)) c = q;
                            say("Picture %d (%dx%d): checksum &%08X, FFmpeg's &%08X%s", shown, in.width, in.height, (unsigned)a,
                                (unsigned)(shown < nwant ? want[shown] : 0), nsig ? "" : "\n");
                            if (nsig && c >= 0) say("; within rounding of FFmpeg's picture %d\n", c);
                            else if (nsig) say("; not within rounding of any of FFmpeg's\n");
                        }
                    }
                }
                if (shown == 0) say("First picture: %dx%d, %u cs after the open began\n", in.width, in.height, (unsigned)(now_cs() - t_open));
                if (kit && shown == 0 && round > 0 && hold_for_kit(fr, kit, pic, in.width, in.height)) bad = 1;
                if (rgb_one(fr, pic, in.width, in.height) || show_one(fr, pic)) { shown++; if (maxpics && shown >= maxpics) { r = HWVIDEO_EOF; break; } continue; }
                shown++;
                if (hold) {                       /* (up to three held, the oldest released) */
                    if (nheld == 3) { hwvideo_frame_release(held[0]); memmove(held, held + 1, 2 * sizeof held[0]); nheld--; }
                    held[nheld++] = fr;
                } else hwvideo_frame_release(fr);
                if (maxpics && shown >= maxpics) { r = HWVIDEO_EOF; break; }
            } else if (r == HWVIDEO_EOF) break;
            else if (r != HWVIDEO_AGAIN) { say("Receive: %d, %s\n", r, hwvideo_error(d)); break; }
        }
        rgb_finish();                             /* (-A: the last one) */
        show_end();                               /* (0.1.22 -P) */
        cs_all = now_cs() - t_all;
        while (nheld) hwvideo_frame_release(held[--nheld]);
        if (skipping) {
            hwvideo_stats st;
            hwvideo_get_stats(d, &st);
            nskipped = (int)st.skipped;
            say("Skipped: %d pictures (not decoded)\n", nskipped);
        }
        if (rgb_w && rgb_n)
            say("RGB: the tiles started by %s\n", rgb_by_module ? "HWVideoIPU's interrupt (IPU2's end of frame)" : "polling (no HWVideoIPU)");
        if (rgb_w && rgb_n && rgb_along)
            say("RGB (IPU2, alongside decoding): %d pictures converted to %dx%d; %u cs in all waiting for IPU2 to finish (%u polls)\n",
                rgb_n, rgb_w, rgb_h, (unsigned)rgb_wait_cs, (unsigned)rgb_polls);
        else if (rgb_w && rgb_n) say("RGB (IPU2): %d pictures converted to %dx%d, %u.%u ms each from start to done (%u polls), the first %d against floating point: mean %.2f out, %.3f%% more than 16 out, worst %d\n",
                                rgb_n, rgb_w, rgb_h, (unsigned)(rgb_cs * 10 / (uint32_t)rgb_n), (unsigned)(rgb_cs * 100 / (uint32_t)rgb_n % 10),
                                (unsigned)rgb_polls, rgb_checked, rgb_cnt ? rgb_sum / rgb_cnt : 0.0, rgb_cnt ? rgb_far * 100 / rgb_cnt : 0.0, rgb_worst);
        if (rgb_w && rgb_checked && rgb_worst > 6) bad = 1;   /* (the ARMX6: within 4) */
        if (rgb_w && rgb_worst > 6)
            say("RGB: worst at (%d, %d), %s %d, should be %d\n", rgb_wx, rgb_wy, rgb_wc == 0 ? "red" : rgb_wc == 1 ? "green" : "blue", rgb_got, rgb_want);
        say("Decoded: %d pictures in %u cs overall, %s (%u.%u pictures a second); %u cs in send, "
            "%u cs in receive\n", shown, (unsigned)cs_all, noread ? "not read" : "each converted to I420 and checked", cs_all ? (unsigned)(shown * 100 / cs_all) : 0u,
            cs_all ? (unsigned)(shown * 1000 / cs_all % 10) : 0u, (unsigned)cs_send, (unsigned)cs_recv);
        if (crc && nsig) say("FFmpeg's: %d pictures; exactly the same: %d, within rounding: %d, different: %d, missing: %d\n", nwant, right,
                             near, wrong, !maxpics && shown + nskipped < nwant ? nwant - shown - nskipped : 0);
        else if (crc) say("FFmpeg's: %d pictures; exactly the same: %d, different: %d, missing: %d\n", nwant, right, wrong,
                          !maxpics && shown + nskipped < nwant ? nwant - shown - nskipped : 0);
        anynear += near;
        if (ptscheck && round > 0) say("pts: %d of the pictures shown not their own\n", ptswrong);
        ret = r != HWVIDEO_EOF || ptswrong || (crc && (wrong || (!maxpics && shown + nskipped != nwant) || right + near != shown));
        hwvideo_close(d);
        d = NULL;
        if (ret) { bad = 1; break; }
    }
    ret = bad;
    say("\nResult: %s\n", r != HWVIDEO_EOF ? "the decode went wrong (see above)" : !crc ? "OK - decoded (not checked)" :
        ret ? "pictures differ from FFmpeg's (see above)" : (skip || toggle) ? "OK - every picture shown exactly one of FFmpeg's, in order, with its own pts" : rounds > 1 ? (anynear ? "OK - every picture as FFmpeg's (some within rounding), every round" : "OK - every picture exactly as FFmpeg's, every round") :
        anynear ? "OK - every picture as FFmpeg's (some within rounding)" :
        "OK - every picture exactly as FFmpeg's");
out:
    hwvideo_close(d);
    free(pic); free(s); free(want); free(au_off); free(ref_pts); free(sig); sig = NULL; nsig = 0;
    hwvideo_rgb_free(rgb_mem); rgb_mem = NULL; rgb_w = rgb_h = rgb_n = rgb_checked = rgb_worst = rgb_refused = 0; rgb_cs = rgb_polls = 0;
    rgb_wait_cs = 0; rgb_along = 0;
    show_w = -1; show_split = 0; show_refused = 0; show_poll = 0;
    rgb_sum = rgb_cnt = rgb_far = 0;
    free(rgb_px); free(rgb_py); rgb_px = rgb_py = NULL;
    want = NULL; au_off = NULL;
    if (out2) fclose(out2);
    out2 = NULL;
    return ret;
}

#ifndef PROBE_TEST
int main(int argc, char **argv) { atexit(hwvideo_close_all); return probe_main(argc, argv); }
#endif
