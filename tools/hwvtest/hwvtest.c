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
 *   hwvtest [-o file] [-m n] [-b vcdec|coda|v4l2] [-H] [-n] [-r n] [-S n|k] [-T n] [-F n] [-w file] clip.h264 [expected.crc]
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
 *      -F n      (0.1.6) fed as a player: n receives for each access unit
 *                sent (else one), so little is queued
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
#include "kernel.h"
#include "../../hwvideo/hwvideo.h"

#define HWVTEST_VERSION "0.1.8"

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

int probe_main(int argc, char **argv)
{
    const char *report = NULL, *clip = NULL, *crc = NULL, *backend = NULL, *dump = NULL, *sigs = NULL;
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
        else if (!strcmp(a, "-H")) hold = 1;
        else if (!strcmp(a, "-n")) noread = 1;
        else if (!strcmp(a, "-S") && n) { skip = n[0] == 'k' ? HWVIDEO_SKIP_NONKEY : HWVIDEO_SKIP_NONREF; i++; }
        else if (!strcmp(a, "-T") && n) { toggle = atoi(n) < 1 ? 1 : atoi(n); i++; }
        else if (!strcmp(a, "-F") && n) { feed = atoi(n) < 1 ? 1 : atoi(n); i++; }
        else if (!strcmp(a, "-r") && n) { rounds = atoi(n) < 1 ? 1 : atoi(n) > 50 ? 50 : atoi(n); i++; }
        else if (!clip) clip = a;
        else if (!crc) crc = a;
        else if (!sigs) sigs = a;
        else { printf("Usage: hwvtest [-o file] [-m n] [-b vcdec|coda|v4l2] [-H] [-n] [-r n] [-S n|k] [-T n] [-F n] [-w file] clip.h264 [expected.crc [expected.sig]]\n"); return 2; }
    }
    if (noread) crc = NULL;
    if (!clip) { printf("Usage: hwvtest [-o file] [-m n] [-b vcdec|coda|v4l2] [-H] [-n] [-r n] [-S n|k] [-T n] [-F n] [-w file] clip.h264 [expected.crc [expected.sig]]\n"); return 2; }
    if (report) out2 = fopen(report, "a");
    say("\n==== HWVTest %s (hwvideo %s): %s%s%s%s\n", HWVTEST_VERSION, HWVIDEO_VERSION, clip, hold ? ", -H" : "", noread ? ", -n" : "",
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
    c.height = want_h ? want_h : 1088;
    c.out_buffers = hold ? 6 : 0;
    c.log = hv_log;
    if (backend) c.backend = !strcmp(backend, "coda") ? HWVIDEO_BACKEND_CODA : !strcmp(backend, "v4l2") ? HWVIDEO_BACKEND_V4L2 :
                             HWVIDEO_BACKEND_VCDEC;
    say("Stream: %ld bytes, %d access units%s\n", len, nau, crc ? "" : " (no checksums: not checked)");
    if (hwvideo_probe(&c, &caps) != HWVIDEO_OK) {
        say("No hardware decoder: %s\n\nResult: no decoder here\n", caps.why_not);
        goto out;
    }
    pic = malloc((size_t)c.width * (size_t)c.height * 2);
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
        for (;;) {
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
                if ((r = hwvideo_send_eos(d)) != HWVIDEO_OK) { say("End of stream: %d, %s\n", r, hwvideo_error(d)); break; }
                eos = 1;
            }
            t0 = now_cs();
            r = hwvideo_receive(d, &fr);
            cs_recv += now_cs() - t0;
            if (r == HWVIDEO_AGAIN && now_cs() - last_progress > 500) { say("Nothing from the decoder in 5 s\n"); break; }
            if (r == HWVIDEO_OK && noread) {
                last_progress = now_cs();
                if (shown == 0) { hwvideo_frame_info in; hwvideo_frame_info_get(fr, &in); say("First picture: %dx%d, %u cs after the open began\n", in.width, in.height, (unsigned)(now_cs() - t_open)); }
                shown++;
                hwvideo_frame_release(fr);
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
                shown++;
                if (hold) {                       /* (up to three held, the oldest released) */
                    if (nheld == 3) { hwvideo_frame_release(held[0]); memmove(held, held + 1, 2 * sizeof held[0]); nheld--; }
                    held[nheld++] = fr;
                } else hwvideo_frame_release(fr);
                if (maxpics && shown >= maxpics) { r = HWVIDEO_EOF; break; }
            } else if (r == HWVIDEO_EOF) break;
            else if (r != HWVIDEO_AGAIN) { say("Receive: %d, %s\n", r, hwvideo_error(d)); break; }
        }
        cs_all = now_cs() - t_all;
        while (nheld) hwvideo_frame_release(held[--nheld]);
        if (skipping) {
            hwvideo_stats st;
            hwvideo_get_stats(d, &st);
            nskipped = (int)st.skipped;
            say("Skipped: %d pictures (not decoded)\n", nskipped);
        }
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
    want = NULL; au_off = NULL;
    if (out2) fclose(out2);
    out2 = NULL;
    return ret;
}

#ifndef PROBE_TEST
int main(int argc, char **argv) { atexit(hwvideo_close_all); return probe_main(argc, argv); }
#endif
