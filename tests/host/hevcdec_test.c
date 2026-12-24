/*
 * hevcdec_test.c - hevcdec (hevcdec/, with Raspberry Pi's rpivid_h265.c)
 * and tools/hevctest against the fake HEVC block (fake_hevc.c).
 *
 *   hevcdec_test TRACE RAW WxH [TRACE2 RAW2 WxH2 ...]
 * Each TRACE comes from tools/hevctrace (FFmpeg's HEVC decoder) and RAW is
 * FFmpeg's decode of the same clip (I420, display order: 8-bit, or for a
 * 10-bit trace yuv420p10le). The fake
 * "decodes" a picture by writing FFmpeg's (found by its slices'
 * bitstream), so hevctest's check passes only if everything between -
 * the slices' bytes, the frames, the references, the 128-byte column
 * format and its conversion - is right.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "hwhevcdec.h"
#include "fake_hevc.h"
#include "fake_rpivid.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

int probe_main(int argc, char **argv);          /* tools/hevctest */

static uint32_t rd32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static uint32_t adler(const uint8_t *p, size_t n)
{
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) { a = (a + p[i]) % 65521; b = (b + a) % 65521; }
    return b << 16 | a;
}

/* ---- the pictures, by their slices' bitstream ---- */
#define MAXP 512
static struct { uint32_t hash; const uint8_t *y, *u, *v; } map[MAXP];
static int nmap, map_w, map_h, map_bytes;
static uint8_t *raw;

static int picture(uint32_t hash, const void **y, const void **u, const void **v, int *w, int *h, int *bytes)
{
    for (int i = 0; i < nmap; i++)
        if (map[i].hash == hash) {
            *y = map[i].y; *u = map[i].u; *v = map[i].v; *w = map_w; *h = map_h; *bytes = map_bytes;
            return 0;
        }
    return -1;
}

/* Adler-32 of a w x h rectangle (bytes a row: wb) at p, rows stride apart */
static uint32_t adler_rect(const uint8_t *p, size_t wb, int h, size_t stride)
{
    uint32_t a = 1, b = 0;
    for (int y = 0; y < h; y++, p += stride)
        for (size_t i = 0; i < wb; i++) { a = (a + p[i]) % 65521; b = (b + a) % 65521; }
    return b << 16 | a;
}

/* the trace's pictures matched to RAW's by their Adler-32s over the
   output window (RAW: whole pictures, the coded size, so the fake can
   write them as the block would; for an uncropped clip the window is the
   whole picture); the hash of each picture's slices' data (as phase 1 is
   given it) noted */
static int load(const char *trace, const char *rawname, int w, int h)
{
    FILE *f;
    long n, rn;
    uint8_t *d;
    size_t o = 28, fs, yn, cn;
    size_t s_sps, s_pps, s_sp, s_dec, s_sm;
    int matched = 0, pics = 0, bytes = 1;
    nmap = 0;
    map_w = w; map_h = h;
    free(raw);
    if (!(f = fopen(rawname, "rb"))) return -1;
    fseek(f, 0, SEEK_END); rn = ftell(f); fseek(f, 0, SEEK_SET);
    raw = malloc((size_t)rn);
    if (fread(raw, 1, (size_t)rn, f) != (size_t)rn) { fclose(f); return -1; }
    fclose(f);
    if (!(f = fopen(trace, "rb"))) return -1;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    d = malloc((size_t)n);
    if (fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); return -1; }
    fclose(f);
    s_sps = rd32(d + 8); s_pps = rd32(d + 12); s_sp = rd32(d + 16); s_dec = rd32(d + 20); s_sm = rd32(d + 24);
    if (o + 48 <= (size_t)n && rd32(d + o + 20) > 8) bytes = 2;      /* (the first picture's depth) */
    map_bytes = bytes;
    yn = (size_t)w * h * bytes; cn = (size_t)((w + 1) / 2) * ((h + 1) / 2) * bytes; fs = yn + 2 * cn;
    while (o + 48 <= (size_t)n) {
        uint32_t nsl = rd32(d + o + 24), has_sm = rd32(d + o + 28), hash = 2166136261u, crc[3];
        int wl = (int)rd32(d + o + 32), wt = (int)rd32(d + o + 36), ww = (int)rd32(d + o + 40), wh = (int)rd32(d + o + 44);
        o += 48 + s_sps + s_pps + s_dec + (has_sm ? s_sm : 0);
        for (uint32_t i = 0; i < nsl; i++) {
            const uint8_t *sp = d + o;
            uint32_t bits = rd32(sp), off = rd32(sp + 4), len;
            o += s_sp;
            len = rd32(d + o); o += 4;
            hash = (hash ^ fake_hevc_hash(d + o + off, (bits + 7) / 8 - off)) * 16777619u;   /* (every slice's, as the fake's) */
            o += (len + 3) & ~3u;
        }
        for (int k = 0; k < 3; k++) { crc[k] = rd32(d + o); o += 4; }
        pics++;
        for (size_t k = 0; k * fs + fs <= (size_t)rn && nmap < MAXP; k++) {
            const uint8_t *y = raw + k * fs, *u = y + yn, *v = u + cn;
            size_t cs = (size_t)((w + 1) / 2) * bytes, ys = (size_t)w * bytes;
            size_t cwb = (size_t)((ww + 1) / 2) * bytes, coff = (size_t)(wt / 2) * cs + (size_t)(wl / 2) * bytes;
            if (adler_rect(y + (size_t)wt * ys + (size_t)wl * bytes, (size_t)ww * bytes, wh, ys) == crc[0] &&
                adler_rect(u + coff, cwb, (wh + 1) / 2, cs) == crc[1] && adler_rect(v + coff, cwb, (wh + 1) / 2, cs) == crc[2]) {
                map[nmap].hash = hash; map[nmap].y = y; map[nmap].u = u; map[nmap].v = v; nmap++;
                matched++;
                break;
            }
        }
    }
    free(d);
    printf("%s: %d pictures (%d-bit), %d matched in %s\n", trace, pics, bytes == 2 ? 10 : 8, matched, rawname);
    return matched == pics && pics ? 0 : -1;
}

static char outbuf[1 << 16];
static char *run_app(int *ret, const char *trace, const char *opts)
{
    char *argv[16], o[256];
    int n = 0;
    FILE *f;
    size_t got;
    argv[n++] = "hevctest"; argv[n++] = "-o"; argv[n++] = "/tmp/hevcdec_test.out";
    snprintf(o, sizeof o, "%s", opts ? opts : "");
    for (char *t = strtok(o, " "); t && n < 12; t = strtok(NULL, " ")) argv[n++] = t;
    argv[n++] = (char *)trace;
    argv[n] = NULL;
    remove("/tmp/hevcdec_test.out");
    *ret = probe_main(n, argv);
    f = fopen("/tmp/hevcdec_test.out", "r");
    got = f ? fread(outbuf, 1, sizeof outbuf - 1, f) : 0;
    outbuf[got] = 0;
    if (f) fclose(f);
    return outbuf;
}

static void cleaned(const char *what)
{
    CHECK(fake_hevc_live() == 0, "%s: %d buffers not freed", what, fake_hevc_live());
    CHECK(fake_hevc.opens == fake_hevc.closes && !fake_hevc.left, "%s: block opened %d, closed %d%s", what,
          fake_hevc.opens, fake_hevc.closes, fake_hevc.left ? ", memory left" : "");
    CHECK(fake_hevc.fails == 0, "%s: %d complaints from the fake block", what, fake_hevc.fails);
    CHECK(fake_rpivid_live() == 0, "%s: %d of Linux's files or mappings left", what, fake_rpivid_live());
    CHECK(fake_rpivid.fails == 0, "%s: %d complaints from the fake rpivid", what, fake_rpivid.fails);
}

/* (0.1.15) RISC OS on Linux: the fake rpivid there (the block never touched) */
static void lx_reset(void)
{
    fake_hevc_reset();
    fake_rpivid.present = 1;
    fake_rpivid_reset();
}

static void lx_cleaned(const char *what)
{
    CHECK(fake_hevc.opens == 0, "%s: the block opened on Linux", what);
    cleaned(what);
    fake_rpivid.present = 0;
    fake_rpivid_reset();
}

/* hevcdec on Linux's rpivid (the fake), on a trace: as on the block, every
   picture exactly FFmpeg's, references found by timestamp, (0.1.17) each
   picture's slices in one request (the slice parameters an array), or one
   request each (all but the last holding the frame) when they don't fit,
   the driver's control isn't an array, or -S; pipelined (pictures queued
   ahead), frames given back, pictures failed, a driver that stops, slices
   too big or refused */
static void linux_tests(const char *trace, int w)
{
    int ret, nsl, multi = strstr(trace, "slices") != NULL, biggest_slice = 0;
    char *o, line[120];
    lx_reset();
    o = run_app(&ret, trace, w >= 3840 ? "-f 6" : NULL);
    nsl = fake_rpivid.slices;
    snprintf(line, sizeof line, "hevcdec: %d pictures given to Linux's rpivid whole (all their slices in one request), 0 slice "
             "by slice\n", nmap);
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, "decoding with Linux's rpivid driver") &&
          strstr(o, "not cacheable (Linux's, write-combined)") && !strstr(o, "phase 1 ran") && strstr(o, line) &&
          fake_rpivid.pictures == nmap && !fake_rpivid.ref_errors && !fake_rpivid.unknown_pictures &&
          fake_rpivid.requests == nmap && !fake_rpivid.held && fake_rpivid.multi_requests == (multi ? nmap : 0) &&
          (!multi || (nsl == 4 * nmap && fake_rpivid.max_request_slices == 4)) &&
          fake_rpivid.max_ahead == 1 && fake_rpivid.scaling_sent == nmap &&
          (strstr(trace, "nowpp") || !fake_rpivid.scaling_not_flat) && fake_rpivid.streamons == 2,
          "Linux: hevctest %s (%d): %d pictures, %d slices in %d requests (%d of several, %d held), %d references wrong, "
          "%d unknown, %d ahead, %d scaling (%d not flat):\n%s", trace, ret, fake_rpivid.pictures, nsl, fake_rpivid.requests,
          fake_rpivid.multi_requests, fake_rpivid.held, fake_rpivid.ref_errors, fake_rpivid.unknown_pictures,
          fake_rpivid.max_ahead, fake_rpivid.scaling_sent, fake_rpivid.scaling_not_flat, o);
    lx_cleaned("Linux");
    {   /* (0.1.17) one slice a request: -S, or a driver whose slice parameters aren't an array; the same
           pictures, every slice but each picture's last holding its frame */
        for (int k = 0; k < 2; k++) {
            lx_reset();
            fake_rpivid.no_array = k;
            fake_rpivid.ticks = 3;
            o = run_app(&ret, trace, k ? (w >= 3840 ? "-p -f 6" : "-p") : (w >= 3840 ? "-S -f 6" : "-S"));
            snprintf(line, sizeof line, "hevcdec: %d pictures given to Linux's rpivid whole (all their slices in one request), "
                     "%d slice by slice%s\n", multi ? 0 : nmap, multi ? nmap : 0, k ? "" : " (-S)");   /* (one slice: whole) */
            CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, line) && fake_rpivid.pictures == nmap &&
                  !fake_rpivid.ref_errors && fake_rpivid.requests == fake_rpivid.slices && !fake_rpivid.multi_requests &&
                  fake_rpivid.held == fake_rpivid.slices - nmap && (!multi || fake_rpivid.slices == 4 * nmap) &&
                  fake_rpivid.scaling_sent == fake_rpivid.slices,
                  "Linux, one slice a request (%s), hevctest %s (%d): %d slices, %d requests, %d held:\n%s",
                  k ? "no array" : "-S", trace, ret, fake_rpivid.slices, fake_rpivid.requests, fake_rpivid.held, o);
            if (!k) biggest_slice = (int)fake_rpivid.max_bytesused;
            lx_cleaned("Linux, one slice a request");
        }
        lx_reset();                             /* (an upstream driver: no HOLD, no array: nothing it can take) */
        fake_rpivid.no_array = fake_rpivid.no_hold = 1;
        o = run_app(&ret, trace, NULL);
        CHECK(ret == 1 && strstr(o, "taking a picture's slices (neither in one request nor one at a time)") && !fake_rpivid.slices,
              "Linux, no array and no HOLD (%d):\n%s", ret, o);
        lx_cleaned("Linux, no array and no HOLD");
        lx_reset();                             /* (no HOLD: whole pictures only, as upstream's driver) */
        fake_rpivid.no_hold = 1;
        o = run_app(&ret, trace, w >= 3840 ? "-f 6" : NULL);
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !fake_rpivid.holds_ignored &&
              fake_rpivid.requests == nmap, "Linux, no HOLD (%d): %d requests, %d holds ignored:\n%s", ret,
              fake_rpivid.requests, fake_rpivid.holds_ignored, o);
        lx_cleaned("Linux, no HOLD");
    }
    {   /* (0.1.16) a driver allowing cache hints: frames cacheable, each invalidated as it comes back
           (the fake's CPU sees only what DQBUF brought back), never cleaned; -u: not asked for */
        static const char *const copts[3] = { "", "-p", "-u" };
        for (int k = 0; k < (w >= 3840 ? 2 : 3); k++) {
            char opt[24];
            snprintf(opt, sizeof opt, "%s%s", copts[k], w >= 3840 ? " -f 6" : "");
            lx_reset();
            fake_rpivid.cache_hints = 1;
            fake_rpivid.ticks = k == 1 ? 20 : 1;
            o = run_app(&ret, trace, opt[0] ? opt : NULL);
            CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !fake_rpivid.ref_errors &&
                  !fake_rpivid.unknown_pictures && (k == 2 ? strstr(o, "not cacheable (-u)") && !fake_rpivid.cacheable_frames &&
                  !fake_rpivid.invalidates : strstr(o, "cacheable (Linux's, with cache hints") &&
                  fake_rpivid.cacheable_frames == fake_rpivid.creates && fake_rpivid.invalidates == fake_rpivid.pictures &&
                  fake_rpivid.cleans_skipped == fake_rpivid.pictures),
                  "Linux, cache hints, hevctest %s %s (%d): %d cacheable of %d, %d invalidated, %d cleans skipped, %d pictures:\n%s",
                  opt, trace, ret, fake_rpivid.cacheable_frames, fake_rpivid.creates, fake_rpivid.invalidates,
                  fake_rpivid.cleans_skipped, fake_rpivid.pictures, o);
            lx_cleaned("Linux, cache hints");
        }
    }
    lx_reset();                                 /* (0.1.18) each picture checked on another thread (-T) */
    fake_rpivid.ticks = 7;
    o = run_app(&ret, trace, w >= 3840 ? "-T -P 3 -f 6" : "-T -P 4");
    snprintf(line, sizeof line, "-T: %d pictures checked on another thread", nmap);
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, line) &&
          strstr(o, "-T: 0 self-checks wrong") && !fake_rpivid.ref_errors,
          "Linux -T, hevctest %s (%d):\n%s", trace, ret, o);
    lx_cleaned("Linux -T");
    lx_reset();                                 /* pipelined, the driver slow: pictures queued ahead */
    fake_rpivid.ticks = 40;
    o = run_app(&ret, trace, w >= 3840 ? "-p -f 6" : "-p");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && fake_rpivid.pictures == nmap &&
          !fake_rpivid.ref_errors && !fake_rpivid.unknown_pictures && fake_rpivid.max_ahead >= 2,
          "Linux: hevctest -p %s (%d): %d pictures, %d references wrong, %d ahead:\n%s", trace, ret, fake_rpivid.pictures,
          fake_rpivid.ref_errors, fake_rpivid.max_ahead, o);
    lx_cleaned("Linux -p");
    if (w >= 3840) return;
    {
        static const char *const opts[] = { "-P 5 -G", "-p -w", "-p -G -f 6", "-u -c 4" };
        for (int k = 0; k < 4; k++) {
            unsigned back = 0;
            const char *at;
            lx_reset();
            fake_rpivid.ticks = 9;
            o = run_app(&ret, trace, opts[k]);
            for (at = strstr(o, "hevcdec: "); at && !sscanf(at, "hevcdec: %u frames given back", &back); at = strstr(at + 1, "hevcdec: ")) {}
            CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !fake_rpivid.ref_errors &&
                  !fake_rpivid.unknown_pictures && (k != 2 || back > 0) &&
                  fake_rpivid.creates <= (k == 2 ? 6 : 17),
                  "Linux: hevctest %s %s (%d): %d references wrong, %d unknown, %u given back, %d frames made:\n%s",
                  opts[k], trace, ret, fake_rpivid.ref_errors, fake_rpivid.unknown_pictures, back, fake_rpivid.creates, o);
            lx_cleaned(opts[k]);
        }
    }
    lx_reset();                                 /* the driver fails picture 3: said, and the rest decoded (-n) */
    fake_rpivid.fail_pic = 3;
    o = run_app(&ret, trace, "-n");
    CHECK(ret == 1 && strstr(o, "Linux's rpivid failed the picture") && fake_rpivid.errors_given == 1 &&
          strstr(o, "checked against FFmpeg: 1 wrong"), "Linux: picture 3 failed (%d):\n%s", ret, o);
    lx_cleaned("Linux, a picture failed");
    lx_reset();                                 /* the driver never finishes: said, not hung, all closed */
    fake_rpivid.hang = 1;
    o = run_app(&ret, trace, "-p -c 4");
    CHECK(ret == 1 && strstr(o, "Linux's rpivid gave nothing back in"), "Linux: the driver hangs (%d):\n%s", ret, o);
    lx_cleaned("Linux, the driver hangs");
    lx_reset();                                 /* slices bigger than its buffers: refused before anything's given */
    fake_rpivid.out_size = 256;
    o = run_app(&ret, trace, "-c 2");
    CHECK(ret == 1 && strstr(o, "more than Linux's rpivid takes (256)") && fake_rpivid.slices == 0,
          "Linux: slices too big (%d):\n%s", ret, o);
    lx_cleaned("Linux, slices too big");
    if (strstr(trace, "slices")) {
        lx_reset();                             /* (0.1.17) a picture's request refused: that picture fails, the rest go on */
        fake_rpivid.refuse_slice = 2;           /* (picture 2's: its 4 slices) */
        fake_rpivid.quiet = 1;                  /* (later pictures refer to it: those fail too, as the driver's would) */
        o = run_app(&ret, trace, "-n");
        CHECK(ret == 1 && strstr(o, "Slices 0-3: Linux's rpivid refused them") && !strstr(o, "decoder stopped") &&
              strstr(o, "11 checked against FFmpeg") && fake_rpivid.pictures == 11,
              "Linux: a picture's slices refused (%d):\n%s", ret, o);
        lx_cleaned("Linux, a picture's slices refused");
        lx_reset();                             /* (0.1.17) the slices too big for one buffer together: one a request */
        fake_rpivid.out_size = 0;
        fake_rpivid.out_size = (unsigned)biggest_slice + 1;   /* (just bigger than the largest slice: no picture's 4 fit) */
        o = run_app(&ret, trace, NULL);
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && fake_rpivid.held > 0 &&
              fake_rpivid.held == fake_rpivid.requests - nmap && fake_rpivid.requests < fake_rpivid.slices,   /* (the small ones fit) */
              "Linux: slices not fitting together (%d): %d requests, %d slices, %d held:\n%s", ret, fake_rpivid.requests,
              fake_rpivid.slices, fake_rpivid.held, o);
        lx_cleaned("Linux, slices not fitting together");
        lx_reset();                             /* ... and no HOLD either: said */
        fake_rpivid.out_size = 0;
        fake_rpivid.out_size = (unsigned)biggest_slice + 1;
        fake_rpivid.no_hold = 1;
        o = run_app(&ret, trace, NULL);
        CHECK(ret == 1 && strstr(o, "and it can't take them one at a time") && !fake_rpivid.holds_ignored,
              "Linux: slices not fitting together, no HOLD (%d):\n%s", ret, o);
        lx_cleaned("Linux, slices not fitting together, no HOLD");
        lx_reset();                             /* one a request: a picture's first slice refused: that picture fails */
        fake_rpivid.no_array = 1;
        fake_rpivid.refuse_slice = 5;           /* (picture 2's first: 4 slices a picture) */
        fake_rpivid.quiet = 1;
        o = run_app(&ret, trace, "-n");
        CHECK(ret == 1 && strstr(o, "Slice 0: Linux's rpivid refused it") && !strstr(o, "decoder stopped") &&
              strstr(o, "11 checked against FFmpeg") && fake_rpivid.pictures == 11,
              "Linux: a first slice refused (%d):\n%s", ret, o);
        lx_cleaned("Linux, a first slice refused");
        lx_reset();                             /* a later slice refused: the frame is the driver's, so the decoder stops */
        fake_rpivid.no_array = 1;
        fake_rpivid.refuse_slice = 6;
        o = run_app(&ret, trace, "-n");
        CHECK(ret == 1 && strstr(o, "Slice 1: Linux's rpivid refused it") && strstr(o, "decoder stopped") &&
              strstr(o, "Linux's rpivid stopped: close the decoder and open another"),
              "Linux: a second slice refused (%d):\n%s", ret, o);
        lx_cleaned("Linux, a second slice refused");
        lx_reset();                             /* a slice the driver's setup refuses: its picture fails */
        fake_rpivid.ticks = 4;
        o = run_app(&ret, trace, "-p -n -x 2");
        CHECK(ret == 1 && fake_rpivid.slices_refused == 1 && strstr(o, "Linux's rpivid failed the picture") &&
              strstr(o, "11 checked against FFmpeg: 1 wrong"), "Linux: -x 2 (%d):\n%s", ret, o);
        lx_cleaned("Linux -x 2");
    }
}

static void trace_tests(const char *trace, const char *rawname, const char *size)
{
    int w = 0, h = 0, ret;
    char *o;
    sscanf(size, "%dx%d", &w, &h);
    if (load(trace, rawname, w, h)) { CHECK(0, "%s: the pictures don't match %s", trace, rawname); return; }
    fake_hevc_set_pictures(picture);

    linux_tests(trace, w);                      /* (0.1.15) */
    if (w >= 3840) {                            /* 4K: frames of 12-17 MB, so a few of them, and the main runs only */
        static const char *const opts[] = { "-f 6", "-p -f 6" };
        for (int k = 0; k < 2; k++) {
            fake_hevc_reset();
            fake_hevc.p2_ticks = k ? 4 : 1;
            o = run_app(&ret, trace, opts[k]);
            printf("%s", o);
            CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !fake_hevc.ref_errors &&
                  !fake_hevc.unknown_pictures && fake_hevc.phase2s == nmap && (!k || fake_hevc.overlaps > 0),
                  "hevctest %s %s (%d): %d references wrong, %d unknown, %d phase 2s", opts[k], trace, ret,
                  fake_hevc.ref_errors, fake_hevc.unknown_pictures, fake_hevc.phase2s);
            cleaned(trace);
        }
        return;
    }

    fake_hevc_reset();
    o = run_app(&ret, trace, NULL);
    printf("%s", o);
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !fake_hevc.ref_errors && !fake_hevc.factors_wrong &&
          strstr(o, "hevcdec: nothing written past any buffer's end") && strstr(o, "hevcdec: output frames cacheable (") &&
          fake_hevc.cached_allocs > 0 && fake_hevc.cache_ops > 0 && !fake_hevc.evictions &&
          !fake_hevc.unknown_pictures && fake_hevc.phase2s == nmap,
          "hevctest %s (%d): %d references wrong, %d pictures unknown, %d phase 2s", trace, ret, fake_hevc.ref_errors,
          fake_hevc.unknown_pictures, fake_hevc.phase2s);
    cleaned(trace);

    {   /* (0.1.18) each picture checked on another thread (-T): prepared here, converted there with the
           _only calls, while this thread keeps the block going; the cached frames cleaned once each */
        char line[96];
        fake_hevc_reset();
        fake_hevc.p2_ticks = 6;
        o = run_app(&ret, trace, "-T -P 4");
        snprintf(line, sizeof line, "-T: %d pictures checked on another thread", nmap);
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, line) &&
              strstr(o, "-T: 0 self-checks wrong") && !fake_hevc.ref_errors && !fake_hevc.evictions &&
              fake_hevc.phase2s == nmap && fake_hevc.cache_ops_mva == nmap,
              "hevctest -T %s (%d): %d references wrong, %d phase 2s, %d cleans (%d by address):\n%s", trace, ret,
              fake_hevc.ref_errors, fake_hevc.phase2s, fake_hevc.cache_ops, fake_hevc.cache_ops_mva, o);
        cleaned(trace);
        fake_hevc_reset();                      /* (prepare doesn't wait: one ahead, the block slow, it's polled */
        fake_hevc.p2_ticks = 6;                 /* until the picture is done) */
        o = run_app(&ret, trace, "-T -p");
        {
            const char *at = strstr(o, "(prepared here first: ");
            unsigned spins = 0;
            if (at) sscanf(at, "(prepared here first: %u", &spins);
            CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, line) && spins > 0,
                  "hevctest -T -p %s (%d): hevcdec_frame_prepare said \"not yet\" %u times:\n%s", trace, ret, spins, o);
        }
        cleaned(trace);
    }
    fake_hevc_reset();                          /* (0.1.19) the frames' making timed, and where they are */
    o = run_app(&ret, trace, "-c 2");
    CHECK(ret == 0 && strstr(o, " frames made in ") && strstr(o, "the buffers so far at physical &40000000-&50000000"),
          "hevctest -c 2 %s (%d): no frames line:\n%s", trace, ret, o);
    cleaned(trace);
    fake_hevc_reset();                          /* the fewest frames: a reference would be overwritten */
    fake_hevc.quiet = 1;
    o = run_app(&ret, trace, "-f 2 -n");
    CHECK(ret == 1 && (strstr(o, "no free frame") || fake_hevc.ref_errors), "hevctest -f 2 %s (%d):\n%s", trace, ret, o);
    fake_hevc.fails = 0;
    cleaned("-f 2");

    fake_hevc_reset();                          /* phase 1 runs out of PU buffer once: grown, run again */
    fake_hevc.p1_exhaust = 1;
    o = run_app(&ret, trace, "-c 3");
    CHECK(ret == 0 && strstr(o, "run again (buffers grown) 1 times") && strstr(o, "Result: OK"),
          "hevctest, PU exhausted once (%d):\n%s", ret, o);
    cleaned("PU exhausted");

    fake_hevc_reset();                          /* phase 2 never finishes: said, not hung */
    o = run_app(&ret, trace, "-k 512");         /* (0.1.24) decoded twice, the second time in the buffers kept */
    CHECK(ret == 0 && fake_hevc.takes > 0 && fake_hevc.takes == fake_hevc.keeps / 2 && fake_hevc.opens == 2 && !hevcdec_kept_bytes(),
          "hevctest -k 512 (%d, %d kept, %d used again):\n%s", ret, fake_hevc.keeps, fake_hevc.takes, o);
    cleaned("hevctest -k");
    fake_hevc_reset();
    fake_hevc.p2_hang = 1;                      /* (0.1.24) a dead decoder's: left, never kept */
    o = run_app(&ret, trace, "-k 512 -c 3 -n");
    CHECK(ret == 1 && fake_hevc.left && fake_hevc_live() > 0 && !fake_hevc.keeps && !hevcdec_kept_bytes(),
          "hevctest -k, phase 2 hangs (%d, %d kept):\n%s", ret, fake_hevc.keeps, o);
    fake_hevc_reset();
    fake_hevc.p2_hang = 1;                      /* (then nothing more given to the block, its memory left) */
    o = run_app(&ret, trace, "-c 3 -n");
    CHECK(ret == 1 && strstr(o, "Phase 2 didn't finish") && strstr(o, "restart the machine before decoding again\n") &&
          fake_hevc.phase1s == 1 && fake_hevc.left && fake_hevc_live() > 0,
          "hevctest, phase 2 hangs (%d, %d phase 1s, left %d, %d buffers):\n%s", ret, fake_hevc.phase1s, fake_hevc.left,
          fake_hevc_live(), o);

    fake_hevc_reset();
    fake_hevc.p1_hang = 1;
    o = run_app(&ret, trace, "-c 2");
    CHECK(ret == 1 && strstr(o, "Phase 1 didn't finish") && fake_hevc.left, "hevctest, phase 1 hangs (%d):\n%s", ret, o);
    fake_hevc_reset();

    if (strstr(trace, "slices")) {              /* a picture's second slice refused: only that picture lost */
        fake_hevc_reset();
        int ndone = -1, nall = -1;
        const char *q;
        fake_hevc.quiet = 1;
        o = run_app(&ret, trace, "-n -x 2");
        q = strstr(o, " pictures decoded in");
        if (q) { while (q > o && q[-1] != '\n') q--; sscanf(q, "%d of %d", &ndone, &nall); }
        /* (the pictures that use it as their collocated reference are refused too, as by Linux's
           driver, up to the next IRAP picture; then all is well again) */
        CHECK(ret == 1 && strstr(o, "Picture 2 (poc") && strstr(o, "Slice 1:") && !strstr(o, "free decode env") &&
              nall == 12 && ndone >= 12 - 5, "hevctest, a slice refused (%d, %d of %d):\n%s", ret, ndone, nall, o);
        fake_hevc.fails = 0;
        cleaned("a slice refused");
    }

    if (strstr(trace, "odd")) {                 /* no scaling lists: hevcdec loads flat factors, as -s does */
        int plain, plain_nf;
        fake_hevc_reset();
        o = run_app(&ret, trace, "-n");
        plain = fake_hevc.scaling_writes; plain_nf = fake_hevc.scaling_not_flat;
        CHECK(ret == 0 && plain == 8 * 4064 / 4 && plain_nf == 0 && !fake_hevc.factors_wrong,
              "odd: %d scaling writes, %d not flat, %d pictures with stale factors:\n%s", plain, plain_nf,
              fake_hevc.factors_wrong, o);
        fake_hevc_reset();
        o = run_app(&ret, trace, "-s");
        CHECK(ret == 0 && strstr(o, "Flat scaling lists given to 8 pictures (-s)") &&
              strstr(o, "Result: OK - every picture exactly") &&
              fake_hevc.scaling_writes == 8 * 4064 / 4 && fake_hevc.scaling_not_flat == 0,
              "hevctest -s (%d, %d then %d scaling writes, %d not flat):\n%s", ret, plain, fake_hevc.scaling_writes,
              fake_hevc.scaling_not_flat, o);
        cleaned("-s");
        fake_hevc_reset();                      /* the flag without the lists: refused, not a crash */
        o = run_app(&ret, trace, "-z");
        CHECK(ret == 1 && strstr(o, "Scaling lists enabled but none given") && fake_hevc.phase1s == 0,
              "scaling lists enabled without lists (%d):\n%s", ret, o);
        cleaned("-z");
    }
    if (strstr(trace, "nowpp")) {               /* -s leaves a clip's own lists alone */
        fake_hevc_reset();
        o = run_app(&ret, trace, "-s");
        CHECK(ret == 0 && strstr(o, "Flat scaling lists given to 0 pictures") && fake_hevc.scaling_writes > 0 &&
              fake_hevc.scaling_not_flat > 0, "hevctest -s, nowpp (%d):\n%s", ret, o);
        cleaned("-s nowpp");
    }

    fake_hevc_reset();                          /* frames not cacheable: asked for (-u), or no cache maintenance */
    o = run_app(&ret, trace, "-u");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, "output frames not cacheable (-u)") &&
          fake_hevc.cached_allocs == 0, "hevctest -u (%d, %d cached):\n%s", ret, fake_hevc.cached_allocs, o);
    cleaned("-u");
    fake_hevc_reset();                          /* (0.1.20) frames not cleared: memory as another program left it */
    o = run_app(&ret, trace, "-C");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, "(not cleared: -C)") &&
          fake_hevc.not_cleared > 0, "hevctest -C (%d, %d not cleared):\n%s", ret, fake_hevc.not_cleared, o);
    cleaned("-C");
    fake_hevc_reset();
    o = run_app(&ret, trace, "-C -p");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && fake_hevc.not_cleared > 0,
          "hevctest -C -p (%d, %d not cleared):\n%s", ret, fake_hevc.not_cleared, o);
    cleaned("-C -p");
    fake_hevc_reset();
    o = run_app(&ret, trace, "");
    CHECK(fake_hevc.not_cleared == 0, "hevctest: %d allocations not cleared without -C", fake_hevc.not_cleared);
    cleaned("cleared");
    fake_hevc_reset();
    fake_hevc.no_cache = 1;
    o = run_app(&ret, trace, "");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") &&
          strstr(o, "output frames not cacheable (no cache maintenance)") && fake_hevc.cached_allocs == 0,
          "no cache maintenance (%d):\n%s", ret, o);
    cleaned("no cache maintenance");

    fake_hevc_reset();                          /* the block writing past a frame: caught by its guard, reported */
    fake_hevc.overrun = 2048;
    o = run_app(&ret, trace, "-c 3");
    CHECK(ret == 1 && strstr(o, "hevcdec: the block wrote past the end of 3 buffers, at most 2048 bytes past an output frame") &&
          strstr(o, "Result: FAILED") && strstr(o, "3 checked against FFmpeg: 0 wrong"),
          "a block writing past the frames (%d):\n%s", ret, o);
    cleaned("overrun");

    fake_hevc_reset();                          /* the stream's depth isn't the decoder's: refused, said */
    fake_hevc.quiet = 1;
    o = run_app(&ret, trace, map_bytes == 2 ? "-c 2 -D 8" : "-c 2 -D 10");
    CHECK(ret == 1 && strstr(o, map_bytes == 2 ? "10-bit (chroma 10-bit): this decoder is for 8-bit" :
                                                 "8-bit (chroma 8-bit): this decoder is for 10-bit") &&
          fake_hevc.phase1s == 0, "hevctest, %d-bit trace, the other depth's decoder (%d):\n%s", map_bytes == 2 ? 10 : 8,
          ret, o);
    fake_hevc.fails = 0;
    cleaned("other depth");

    if (!strstr(trace, "crop")) {
    fake_hevc_reset();                          /* -d: the pictures as decoded, in decoding order */
    remove("/tmp/hevcdec_test.dump");
    o = run_app(&ret, trace, "-c 3 -d /tmp/hevcdec_test.dump");
    {
        FILE *f = fopen("/tmp/hevcdec_test.dump", "rb");
        size_t fs = ((size_t)w * h + 2 * (size_t)((w + 1) / 2) * ((h + 1) / 2)) * map_bytes, got = 0, ok = 0;
        uint8_t *b = malloc(3 * fs + 1);
        if (f && b) { got = fread(b, 1, 3 * fs + 1, f); fclose(f); }
        if (got == 3 * fs && nmap) ok = !memcmp(b, map[0].y, (size_t)w * h * map_bytes);   /* picture 1: FFmpeg's first */
        CHECK(ret == 0 && got == 3 * fs && ok, "hevctest -d: %zu bytes (%zu a picture), first picture %s:\n%s", got, fs,
              ok ? "right" : "wrong", o);
        free(b);
        remove("/tmp/hevcdec_test.dump");
    }
    cleaned("-d");
    }

    /* pipelined (-p): pictures given without waiting, phase 1 of one
       alongside phase 2 of another (phase 2 made slow here) */
    fake_hevc_reset();
    fake_hevc.p2_ticks = 6;
    o = run_app(&ret, trace, "-p");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && strstr(o, "(pipelined: -p)") &&
          !fake_hevc.ref_errors && !fake_hevc.unknown_pictures && fake_hevc.phase2s == nmap && fake_hevc.overlaps > 0 &&
          !fake_hevc.evictions, "hevctest -p %s (%d): %d references wrong, %d unknown, %d phase 2s, %d overlaps:\n%s",
          trace, ret, fake_hevc.ref_errors, fake_hevc.unknown_pictures, fake_hevc.phase2s, fake_hevc.overlaps, o);
    cleaned("-p");
    fake_hevc_reset();                          /* five pictures given ahead, phase 2 slow: more pictures */
    fake_hevc.p2_ticks = 9;                     /* through phase 1 than PU/coefficient buffer sets */
    o = run_app(&ret, trace, "-P 5");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !fake_hevc.ref_errors &&
          fake_hevc.phase2s == nmap && fake_hevc.overlaps > 0,
          "hevctest -P 5 %s (%d): %d references wrong, %d phase 2s, %d overlaps:\n%s", trace, ret, fake_hevc.ref_errors,
          fake_hevc.phase2s, fake_hevc.overlaps, o);
    cleaned("-P 5");
    {   /* (0.1.13) frames given back as soon as no picture to come refers to them (-G), with phase 2
           slow: the picture before may still be reading one; it goes once the block is past it */
        static const char *const gopts[2] = { "-p -G", "-P 5 -G" };
        for (int g = 0; g < 2; g++) {
            unsigned back = 0;
            const char *at;
            fake_hevc_reset();
            fake_hevc.p2_ticks = 9;
            o = run_app(&ret, trace, gopts[g]);
            for (at = strstr(o, "hevcdec: "); at && !sscanf(at, "hevcdec: %u frames given back", &back); at = strstr(at + 1, "hevcdec: ")) {}
            CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !fake_hevc.ref_errors &&
                  !fake_hevc.unknown_pictures && fake_hevc.phase2s == nmap && (g || back > 0),
                  "hevctest %s %s (%d): %d references wrong, %d unknown, %u given back:\n%s", gopts[g], trace, ret,
                  fake_hevc.ref_errors, fake_hevc.unknown_pictures, back, o);
            cleaned(gopts[g]);
        }
    }
    fake_hevc_reset();                          /* converting a picture still being decoded waits for it */
    fake_hevc.p2_ticks = 6;
    o = run_app(&ret, trace, "-p -w");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly"), "hevctest -p -w (%d):\n%s", ret, o);
    cleaned("-p -w");
    fake_hevc_reset();                          /* and phase 1 slow */
    fake_hevc.p1_ticks = 5;
    fake_hevc.p2_ticks = 2;
    o = run_app(&ret, trace, "-p -t");
    CHECK(ret == 0 && strstr(o, "OK - timed") && fake_hevc.phase2s == nmap, "hevctest -p -t (%d, %d phase 2s):\n%s", ret,
          fake_hevc.phase2s, o);
    cleaned("-p -t");
    fake_hevc_reset();                          /* phase 1 runs out of buffer once, pipelined */
    fake_hevc.p1_exhaust = 1;
    fake_hevc.p2_ticks = 4;
    o = run_app(&ret, trace, "-p -c 5");
    CHECK(ret == 0 && strstr(o, "run again (buffers grown) 1 times") && strstr(o, "Result: OK"),
          "hevctest -p, PU exhausted once (%d):\n%s", ret, o);
    cleaned("-p PU exhausted");
    fake_hevc_reset();                          /* phase 2 never finishes, pipelined: said, memory left */
    fake_hevc.p2_hang = 1;
    o = run_app(&ret, trace, "-p -c 4 -n");
    CHECK(ret == 1 && strstr(o, "Phase 2 didn't finish") && fake_hevc.left && fake_hevc_live() > 0,
          "hevctest -p, phase 2 hangs (%d, left %d):\n%s", ret, fake_hevc.left, o);
    fake_hevc_reset();
    fake_hevc.p2_ticks = 6;                     /* blocking, with slow phases: as before */
    fake_hevc.p1_ticks = 3;
    o = run_app(&ret, trace, "-c 6");
    CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && fake_hevc.overlaps == 0,
          "hevctest, slow phases, not pipelined (%d, %d overlaps):\n%s", ret, fake_hevc.overlaps, o);
    cleaned("slow phases");
    if (strstr(trace, "slices")) {              /* a slice refused, pipelined */
        int ndone = -1, nall = -1;
        const char *q;
        fake_hevc_reset();
        fake_hevc.quiet = 1;
        fake_hevc.p2_ticks = 4;
        o = run_app(&ret, trace, "-p -n -x 2");
        q = strstr(o, " pictures decoded in");
        if (q) { while (q > o && q[-1] != '\n') q--; sscanf(q, "%d of %d", &ndone, &nall); }
        CHECK(ret == 1 && strstr(o, "Picture 2 (poc") && strstr(o, "Slice 1:") && !strstr(o, "free decode env") &&
              nall == 12 && ndone >= 12 - 5, "hevctest -p, a slice refused (%d, %d of %d):\n%s", ret, ndone, nall, o);
        fake_hevc.fails = 0;
        cleaned("-p a slice refused");
        /* (0.1.10) and with phase 1 slow, so two pictures wait in phase 1 when one is refused: the
           refused one takes no slice buffer, so the next can't take one phase 1 has still to read */
        fake_hevc_reset();
        fake_hevc.quiet = 1;
        fake_hevc.p1_ticks = 40;
        fake_hevc.p2_ticks = 2;
        o = run_app(&ret, trace, "-P 4 -n -x 4");
        CHECK(ret == 1 && strstr(o, "Picture 4 (poc 1, 4 slices): Slice 1:") && !strstr(o, "WRONG") &&
              strstr(o, "11 checked against FFmpeg: 1 wrong"),
              "hevctest -P 4, a slice refused with phase 1 slow (%d; the refused picture's slice buffer taken from "
              "a picture still in phase 1?):\n%s", ret, o);
        fake_hevc.fails = 0;
        cleaned("-p a slice refused, phase 1 slow");
    }

    {                                           /* (0.1.8) the block kept busy while a picture is converted: */
        unsigned waits = 99, cs = 0;            /* the next one decoded meanwhile, so hardly ever waited for */
        const char *q;
        fake_hevc_reset();
        fake_hevc.p1_ticks = 2;
        fake_hevc.p2_ticks = 3;
        o = run_app(&ret, trace, "-p");
        if ((q = strstr(o, "the program waited for the block "))) sscanf(q, "the program waited for the block %u cs (%u times)", &cs, &waits);
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && waits <= 2 && fake_hevc.overlaps > 0,
              "hevctest -p %s, phases noticed while converting: waited %u times (%d pictures):\n%s", trace, waits, nmap, o);
        cleaned("-p busy while converting");
    }

    {                                           /* (0.1.11) each frame cleaned and invalidated once a decode, */
        unsigned cleans = 0, nd = 0, na = 0;   /* however many conversions read it (1:1, halved, 8-bit) */
        int ndone = -1;
        const char *q;
        fake_hevc_reset();
        o = run_app(&ret, trace, "-p");
        if ((q = strstr(o, "of that, "))) sscanf(q, "of that, %u times", &cleans);
        if ((q = strstr(o, " pictures decoded in"))) { while (q > o && q[-1] != '\n') q--; sscanf(q, "%d of", &ndone); }
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && ndone > 0 && cleans == (unsigned)ndone,
              "hevctest -p %s: %u cleans for %d pictures:\n%s", trace, cleans, ndone, o);
        cleaned("-p cleaned once");
        /* hevcdec_frame_done: with slow phases some pictures aren't done when wanted, and every one it
           calls done is converted without a wait; with quick phases and a lag, some are done */
        fake_hevc_reset();
        fake_hevc.p1_ticks = 3;
        fake_hevc.p2_ticks = 8;
        o = run_app(&ret, trace, "-P 2 -Q");
        if ((q = strstr(o, "hevcdec_frame_done: "))) sscanf(q, "hevcdec_frame_done: %u of %u", &nd, &na);
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !strstr(o, "frame_done WRONG") && na > 0 &&
              nd > 0, "hevctest -P 2 -Q %s, slow phases: %u of %u not done:\n%s", trace, nd, na, o);
        cleaned("-P 2 -Q");
        fake_hevc_reset();
        nd = na = 0;
        o = run_app(&ret, trace, "-P 3 -Q -t");
        if ((q = strstr(o, "hevcdec_frame_done: "))) sscanf(q, "hevcdec_frame_done: %u of %u", &nd, &na);
        CHECK(ret == 0 && !strstr(o, "frame_done WRONG") && na > 0 && nd < na,
              "hevctest -P 3 -Q -t %s, quick phases: %u of %u not done:\n%s", trace, nd, na, o);
        cleaned("-P 3 -Q -t");
    }

    fake_hevc_reset();                          /* (0.1.8) -K: every way of converting gives the same pictures */
    o = run_app(&ret, trace, "-K -c 4");
    {
        int lines = 0;
        for (const char *q = o; (q = strstr(q, " ms a picture")); q++) lines++;
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !strstr(o, "WRONG") &&
              lines == (map_bytes == 2 ? 8 : 3) + 1 && strstr(o, "halved to 8-bit") && strstr(o, "column by column (the default)") && strstr(o, "row by row") &&
              strstr(o, "column by column, preloading") && (map_bytes == 1 || strstr(o, "through a row buffer")),
              "hevctest -K %s (%d, %d ways timed):\n%s", trace, ret, lines, o);
    }
    cleaned("-K");

    fake_hevc_reset();                          /* (0.1.13) -O: into each kind of memory, every way the same */
    o = run_app(&ret, trace, "-O -c 3");
    {
        int lines = 0;
        for (const char *q = o; (q = strstr(q, " ms a picture")); q++) lines++;
        /* (the host: cached, and the two dynamic areas as ordinary memory; no overlay) - per kind 1:1 by
           columns and rows (the clips are small), halved by columns and rows (every clip's window starts at a
           multiple of 4), the copy */
        CHECK(ret == 0 && strstr(o, "Result: OK - every picture exactly") && !strstr(o, "WRONG") &&
              strstr(o, "  cached memory:") && strstr(o, "not cacheable, bufferable:") &&
              strstr(o, "a VideoOverlay buffer: not tried (no VideoOverlay here (host))") &&
              lines == 3 * 5 && strstr(o, "halved, row by row"),
              "hevctest -O %s (%d, %d timed):\n%s", trace, ret, lines, o);
    }
    cleaned("-O");

    fake_hevc_reset();                          /* -q: starts and stops, the block untouched */
    o = run_app(&ret, trace, "-q");
    CHECK(ret == 0 && strstr(o, "started and wrote this (-q") && !strstr(o, "Trace:") && fake_hevc.opens == 0,
          "hevctest -q (%d, %d opens):\n%s", ret, fake_hevc.opens, o);

    fake_hevc_reset();
    o = run_app(&ret, trace, "-t");
    CHECK(ret == 0 && strstr(o, "OK - timed"), "hevctest -t (%d):\n%s", ret, o);
    cleaned("-t");
}

static char logged[4096];
static void log_to(void *h, const char *t)
{
    (void)h;
    if (strlen(logged) + strlen(t) + 2 < sizeof logged) { strcat(logged, t); strcat(logged, "\n"); }
}

/* --exit (0.1.14): a program that exits with the decoder open; hevcdec_close_all
   (atexit) closes it, its buffers and the block with it. Checked after it */
static void exit_check(void)
{
    CHECK(fake_hevc.closes == fake_hevc.opens && fake_hevc_live() == 0 && !fake_hevc.fails,
          "at exit: opens %d closes %d, %d buffers not freed", fake_hevc.opens, fake_hevc.closes, fake_hevc_live());
    CHECK(fake_rpivid_live() == 0 && !fake_rpivid.fails, "at exit: %d of Linux's files or mappings left", fake_rpivid_live());
    printf("hevcdec_test --exit: %s\n", fails ? "FAILED" : "all passed");
    if (fails) _exit(1);
}

static int exit_test(int linux_, int keep)
{
    hevcdec *d = NULL;
    hevcdec_config c;
    fake_hevc_reset();
    if (linux_) lx_reset();                     /* (0.1.15) on Linux: its files and mappings closed */
    atexit(exit_check);
    hevcdec_config_init(&c);
    c.width = 352; c.height = 288; c.bit_depth = 8;
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK && (linux_ ? fake_rpivid_live() : fake_hevc_live()) > 0, "--exit: open: %s",
          hevcdec_open_error());
    if (linux_) {
        hevcdec_export e;
        hevcdec_frame *f = hevcdec_frame_new(d);
        CHECK(f && hevcdec_frame_export(d, f, &e) == HEVCDEC_OK, "--exit-linux: a frame exported");
    }
    if (keep) {                                 /* (0.1.24) some kept, and more to be as it closes: all given back */
        hevcdec_keep_buffers(1u << 30);
        CHECK(hevcdec_frame_new(d) != NULL, "--exit-keep: a frame");
        hevcdec_close(d);
        d = NULL;
        CHECK(hevcdec_kept_bytes() > 0 && hevcdec_open(&d, &c) == HEVCDEC_OK && hevcdec_kept_bytes() > 0, "--exit-keep: opened again");
    }
    printf("hevcdec_test --exit: exiting with the decoder open (%d %s)\n", linux_ ? fake_rpivid_live() : fake_hevc_live(),
           linux_ ? "of Linux's files and mappings" : "buffers");
    exit(0);
}

/* (0.1.24) buffers kept for the next decoder: off unless asked for; the next
   film of the same size makes none; what isn't wanted goes; never past the
   limit; given back when asked, when memory's short and by close_all */
static void fill_frame(hevcdec_frame *f, int v)
{
    hevcdec_buffer b;
    if (f && hevcdec_frame_buffer(f, &b) == HEVCDEC_OK) memset(b.base, v, b.size);
}
static int frame_is(hevcdec_frame *f, int v)
{
    hevcdec_buffer b;
    if (!f || hevcdec_frame_buffer(f, &b) != HEVCDEC_OK) return 0;
    for (uint32_t i = 0; i < 3 * b.col_stride; i++) if (((uint8_t *)b.base)[i] != v) return 0;
    return 1;
}

static void keep_tests(void)
{
    hevcdec *d = NULL;
    hevcdec_config c;
    hevcdec_frame *f[3];
    int n, i;
    size_t was;
    fake_hevc_reset();
    hevcdec_config_init(&c);
    c.width = 352; c.height = 288; c.bit_depth = 8;
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK && hevcdec_frame_new(d), "keep: open");      /* off: as before */
    hevcdec_close(d);
    CHECK(hevcdec_kept_bytes() == 0 && !fake_hevc.keeps, "nothing kept unless asked for");
    cleaned("keep: off");

    fake_hevc_reset();
    CHECK(hevcdec_keep_buffers(1u << 30) == HEVCDEC_OK && hevcdec_open(&d, &c) == HEVCDEC_OK, "keep: open 1");
    for (i = 0; i < 3; i++) { f[i] = hevcdec_frame_new(d); fill_frame(f[i], 0x5A); }
    n = fake_hevc.allocs;
    hevcdec_close(d);
    CHECK(fake_hevc_live() == n && fake_hevc.keeps == n && hevcdec_kept_bytes() == fake_hevc.live_bytes && !fake_hevc.frees,
          "keep: %d of %d kept, %u bytes of %llu", fake_hevc.keeps, n, (unsigned)hevcdec_kept_bytes(), fake_hevc.live_bytes);
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK, "keep: open 2");
    for (i = 0; i < 3; i++) {
        f[i] = hevcdec_frame_new(d);
        CHECK(frame_is(f[i], 0), "keep: frame %d cleared", i);
    }
    CHECK(fake_hevc.allocs == n && fake_hevc.takes == n && hevcdec_kept_bytes() == 0, "keep: the second film made %d buffers, took %d of %d",
          fake_hevc.allocs - n, fake_hevc.takes, n);
    CHECK(hevcdec_frame_new(d) && fake_hevc.allocs == n + 1, "keep: a fourth frame is a new one");
    fill_frame(f[0], 0x5A);
    CHECK(hevcdec_frame_free(d, f[0]) == HEVCDEC_OK && hevcdec_kept_bytes() > 0, "keep: a frame freed is kept");
    f[0] = hevcdec_frame_new(d);
    CHECK(fake_hevc.allocs == n + 1 && frame_is(f[0], 0) && !hevcdec_kept_bytes(), "keep: and is the next one made");
    hevcdec_close(d);

    c.no_clear_frames = 1;                      /* not cleared when that's asked for; the others still are */
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK, "keep: open 3");
    f[0] = hevcdec_frame_new(d);
    fill_frame(f[0], 0x5A);
    hevcdec_frame_free(d, f[0]);
    was = hevcdec_kept_bytes();
    for (n = 0, i = 0; i < 4; i++) n += frame_is(hevcdec_frame_new(d), 0x5A);
    CHECK(n == 1 && hevcdec_kept_bytes() < was, "keep: %d frames as they were left with no_clear_frames", n);
    hevcdec_close(d);
    c.no_clear_frames = 0;

    c.width = 640; c.height = 480;              /* another size: the frames go as it opens, the rest as it closes */
    n = fake_hevc.frees;
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK && fake_hevc.frees >= n + 4, "keep: another size: %d given back", fake_hevc.frees - n);
    CHECK(hevcdec_frame_new(d) != NULL, "keep: its frame");
    hevcdec_close(d);
    CHECK(hevcdec_kept_bytes() == fake_hevc.live_bytes, "keep: only what's kept is left");
    was = hevcdec_kept_bytes();
    c.cached_frames = 0;                        /* the same size, but not cacheable: not that frame */
    n = fake_hevc.allocs;
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK && hevcdec_frame_new(d) && fake_hevc.allocs == n + 1, "keep: uncached: %d made", fake_hevc.allocs - n);
    hevcdec_close(d);
    CHECK(hevcdec_kept_bytes() == was, "keep: the cacheable one, not used, given back: %u bytes, %u before", (unsigned)hevcdec_kept_bytes(), (unsigned)was);
    c.cached_frames = 1;

    CHECK(hevcdec_keep_buffers(was / 2) == HEVCDEC_OK && hevcdec_kept_bytes() <= was / 2, "keep: a smaller limit, at once");
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK && hevcdec_frame_new(d) && hevcdec_frame_new(d), "keep: with a limit");
    hevcdec_close(d);
    CHECK(hevcdec_kept_bytes() && hevcdec_kept_bytes() <= was / 2, "keep: %u bytes kept of at most %u", (unsigned)hevcdec_kept_bytes(), (unsigned)(was / 2));
    fake_hevc.worker = 1;
    CHECK(hevcdec_keep_buffers(0) == HEVCDEC_ERROR && hevcdec_kept_bytes(), "keep: refused on a worker");
    fake_hevc.worker = 0;
    CHECK(hevcdec_keep_buffers(0) == HEVCDEC_OK && !hevcdec_kept_bytes(), "keep: given back with none open");
    cleaned("keep: off again");
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK && hevcdec_frame_new(d), "keep: off again");
    hevcdec_close(d);
    cleaned("keep: off again, a film");

    fake_hevc_reset();                          /* memory short: what's kept makes room */
    hevcdec_keep_buffers(1u << 30);
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK, "keep: memory short, open 1");
    f[0] = hevcdec_frame_new(d); f[1] = hevcdec_frame_new(d);
    hevcdec_close(d);
    fake_hevc.memory_max = fake_hevc.live_bytes;
    c.cached_frames = 0;                        /* (the same size, so those kept are still there, but no use) */
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK && hevcdec_frame_new(d), "keep: memory short, open 2: %s", hevcdec_error(d));
    hevcdec_close(d);
    hevcdec_close_all();                        /* given back; still on for the next */
    CHECK(!hevcdec_kept_bytes(), "keep: close_all gives back what's kept");
    cleaned("keep: close_all");
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_OK, "keep: after close_all");
    hevcdec_close(d);
    CHECK(hevcdec_kept_bytes() > 0, "keep: still on after close_all");
    hevcdec_keep_buffers(0);
    cleaned("keep: the end");
    fake_hevc_reset();
}

int main(int argc, char **argv)
{
    hevcdec *d;
    hevcdec_config c;
    int r, ret;

    if (argc > 1 && !strcmp(argv[1], "--exit")) return exit_test(0, 0);
    if (argc > 1 && !strcmp(argv[1], "--exit-keep")) return exit_test(0, 1);
    if (argc > 1 && !strcmp(argv[1], "--exit-linux")) return exit_test(1, 0);
    /* refusals: not a Pi 4, sizes, depth, no memory */
    fake_hevc_reset();
    fake_hevc.no_block = 1;
    hevcdec_config_init(&c);
    c.width = 352; c.height = 288;
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_ERROR && strstr(hevcdec_open_error(), "can't be mapped"), "no block: %s",
          hevcdec_open_error());
    fake_hevc_reset();
    c.width = 8192;
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_UNSUPPORTED, "8192 wide");
    c.width = 352; c.bit_depth = 12;
    CHECK(hevcdec_open(&d, &c) == HEVCDEC_UNSUPPORTED && strstr(hevcdec_open_error(), "12-bit"), "12-bit: %s",
          hevcdec_open_error());
    c.bit_depth = 10;                           /* (0.1.7) 10-bit: frames 3 samples a word, 96 a column */
    c.log = log_to; logged[0] = 0;
    r = hevcdec_open(&d, &c);
    c.log = NULL;
    CHECK(r == HEVCDEC_OK, "10-bit: %s", hevcdec_open_error());
    if (r == HEVCDEC_OK) {
        /* 352 wide: 4 columns of 96 samples (384); 288 high: columns of 432 rows; 4 * 128 * 432 bytes */
        CHECK(strstr(logged, "frames 384x288 (10-bit NV12, 3 samples a word, 128-byte columns of 432 lines), 221184 bytes"),
              "10-bit frames: %s", logged);
        CHECK(hevcdec_frame_new(d) != NULL, "a 10-bit frame");
        hevcdec_close(d);
        d = NULL;
    }
    cleaned("10-bit open");
    keep_tests();
    fake_hevc_reset();                          /* (0.1.21) on an MWC worker: refused, the block not touched (the fake */
    c.bit_depth = 8;                            /* complains); a frame freed and the decoder closed there done on core 0 */
    r = hevcdec_open(&d, &c);
    CHECK(r == HEVCDEC_OK, "MWC: open on core 0: %s", hevcdec_open_error());
    if (r == HEVCDEC_OK) {
        static uint8_t pl[3][384 * 288];
        uint8_t *p8[3] = { pl[0], pl[1], pl[2] };
        int s8[3] = { 384, 192, 192 };
        hevcdec_frame *f = hevcdec_frame_new(d), *f2 = hevcdec_frame_new(d);
        hevcdec *d2 = NULL;
        hevcdec_picture pic;
        memset(&pic, 0, sizeof pic);
        fake_hevc.worker = 1;
        CHECK(hevcdec_open(&d2, &c) == HEVCDEC_ERROR && !d2 && strstr(hevcdec_open_error(), "on an MWC worker core"),
              "MWC: open on a worker: %s", hevcdec_open_error());
        CHECK(!hevcdec_frame_new(d) && strstr(hevcdec_error(d), "core 0"), "MWC: a frame made on a worker: %s", hevcdec_error(d));
        CHECK(hevcdec_decode(d, &pic, f, 0) == HEVCDEC_ERROR && hevcdec_frame_wait(d, f) == HEVCDEC_ERROR &&
              hevcdec_finish(d) == HEVCDEC_ERROR && hevcdec_frame_done(d, f) == HEVCDEC_ERROR &&
              hevcdec_frame_prepare(d, f) == HEVCDEC_ERROR && hevcdec_frame_to_i420(d, f, p8, s8, 0, 0, 2, 2) == HEVCDEC_ERROR &&
              hevcdec_frame_to_i420_half(d, f, p8, s8, 0, 0, 2, 2) == HEVCDEC_ERROR, "MWC: calls on a worker");
        CHECK(hevcdec_frame_free(d, f2) == HEVCDEC_OK, "MWC: a frame freed on a worker");
        hevcdec_close(d);
        CHECK(fake_hevc.closes == 0 && fake_hevc_live() > 0 && fake_hevc.worker_asks > 0, "MWC: closed on a worker: left for core 0");
        fake_hevc.worker = 0;
        hevcdec_close_all();                    /* (on core 0: the free and the close done first) */
        d = NULL;
    }
    cleaned("MWC: closed from a worker");
    fake_hevc_reset();
    c.bit_depth = 8;
    r = hevcdec_open(&d, &c);
    if (r == HEVCDEC_OK) {                      /* 16-bit samples: a 10-bit decoder's only */
        uint16_t buf[8], *p16[3] = { buf, buf, buf };
        int st[3] = { 0, 0, 0 };
        hevcdec_frame *f = hevcdec_frame_new(d);
        CHECK(f && hevcdec_frame_to_i420_16(d, f, p16, st, 0, 0, 2, 2) == HEVCDEC_UNSUPPORTED, "16-bit from an 8-bit decoder");
        {   /* (0.1.22) where the frame's buffer is: whole pages, SAND128's geometry (384x288: three columns of 432 rows) */
            hevcdec_buffer hb, hb2;
            hevcdec_frame *f2 = hevcdec_frame_new(d);
            CHECK(f && hevcdec_frame_buffer(f, &hb) == HEVCDEC_OK && hb.base && !((uintptr_t)hb.base & 4095) && !(hb.size & 4095) &&
                  hb.size >= 3u * 128u * 432u && hb.phys && hb.id && hb.cached && !hb.ten && hb.c_off == 288u * 128u &&
                  hb.col_stride == 432u * 128u && 2u * hb.col_stride + hb.c_off + 144u * 128u <= hb.size,
                  "hevcdec_frame_buffer: base %p size %u phys &%X id %u cached %d col %u c_off %u", f ? hb.base : NULL, f ? (unsigned)hb.size : 0u,
                  f ? (unsigned)hb.phys : 0u, f ? (unsigned)hb.id : 0u, f ? hb.cached : 0, f ? (unsigned)hb.col_stride : 0u, f ? (unsigned)hb.c_off : 0u);
            CHECK(f2 && hevcdec_frame_buffer(f2, &hb2) == HEVCDEC_OK && hb2.id != hb.id && hb2.base != hb.base, "hevcdec_frame_buffer: a second frame");
            CHECK(hevcdec_frame_buffer(NULL, &hb) == HEVCDEC_ERROR, "hevcdec_frame_buffer: no frame");
            if (f2) hevcdec_frame_free(d, f2);
        }
        if (f) {                                /* (0.1.10) windows checked (the frame: 384x288) */
            static uint8_t pl[3][384 * 288];
            uint8_t *p8[3] = { pl[0], pl[1], pl[2] };
            int s8[3] = { 384, 192, 192 };
            CHECK(hevcdec_frame_to_i420(d, f, p8, s8, 0, 0, 384, 288) == HEVCDEC_OK, "the whole frame: %s", hevcdec_error(d));
            CHECK(hevcdec_frame_to_i420(d, f, p8, s8, 2, 0, 384, 2) == HEVCDEC_UNSUPPORTED, "converting past the right");
            CHECK(hevcdec_frame_to_i420(d, f, p8, s8, 0, 2, 2, 288) == HEVCDEC_UNSUPPORTED, "converting past the bottom");
            CHECK(hevcdec_frame_to_i420(d, f, p8, s8, -2, 0, 2, 2) == HEVCDEC_UNSUPPORTED, "converting from x -2");
            CHECK(hevcdec_frame_to_i420(d, f, p8, s8, 1, 0, 2, 2) == HEVCDEC_UNSUPPORTED, "converting from an odd x");
            CHECK(hevcdec_frame_to_i420_half(d, f, p8, s8, 4, 0, 0x7FFFFFFF, 2) == HEVCDEC_UNSUPPORTED, "halving, w huge");
            CHECK(hevcdec_frame_to_i420_half(d, f, p8, s8, 0, 2, 2, 144) == HEVCDEC_UNSUPPORTED, "halving past the bottom");
            CHECK(hevcdec_frame_to_i420_half(d, f, p8, s8, 0, 0, 192, 144) == HEVCDEC_OK, "halving the whole frame");
        }
        {                                       /* (0.1.10) pictures rpivid would index past its arrays with */
            static struct v4l2_ctrl_hevc_sps sps;
            static struct v4l2_ctrl_hevc_pps pps;
            static struct v4l2_ctrl_hevc_decode_params dec;
            static struct v4l2_ctrl_hevc_slice_params sp;
            static uint8_t data[64];
            hevcdec_slice sl = { &sp, data, sizeof data };
            hevcdec_picture pic = { &sps, &pps, &dec, NULL, 1, &sl };
            sps.chroma_format_idc = 1;
            sps.pic_width_in_luma_samples = 352;
            sps.pic_height_in_luma_samples = 288;
            dec.num_active_dpb_entries = 17;
            CHECK(f && hevcdec_decode(d, &pic, f, 1) == HEVCDEC_ERROR && strstr(hevcdec_error(d), "17 references"),
                  "17 DPB entries: %s", hevcdec_error(d));
            dec.num_active_dpb_entries = 2;
            sp.slice_type = V4L2_HEVC_SLICE_TYPE_P;
            sp.num_ref_idx_l0_active_minus1 = 16;
            CHECK(f && hevcdec_decode(d, &pic, f, 1) == HEVCDEC_ERROR && strstr(hevcdec_error(d), "17 and 1 references"),
                  "17 L0 references: %s", hevcdec_error(d));
            sp.num_ref_idx_l0_active_minus1 = 1;
            sp.ref_idx_l0[1] = 2;
            CHECK(f && hevcdec_decode(d, &pic, f, 1) == HEVCDEC_ERROR && strstr(hevcdec_error(d), "not among the 2"),
                  "a reference past the DPB: %s", hevcdec_error(d));
            sp.ref_idx_l0[1] = 1;
            sp.bit_size = 8 * 65;
            CHECK(f && hevcdec_decode(d, &pic, f, 1) == HEVCDEC_ERROR && strstr(hevcdec_error(d), "520 bits in 64 bytes"),
                  "a slice longer than its data: %s", hevcdec_error(d));
        }
        hevcdec_close(d);
        d = NULL;
    }
    cleaned("16-bit refused");
    fake_hevc_reset();
    fake_hevc.no_memory = 1;
    r = hevcdec_open(&d, &c);
    CHECK(r == HEVCDEC_ERROR && !d, "no memory: %d %s", r, hevcdec_open_error());
    fake_hevc.no_memory = 0;
    cleaned("no memory");
    fake_hevc_reset();
    r = hevcdec_open(&d, &c);
    CHECK(r == HEVCDEC_OK && d, "open: %s", hevcdec_open_error());
    {
        hevcdec *d2;
        CHECK(hevcdec_open(&d2, &c) == HEVCDEC_ERROR && !d2 && strstr(hevcdec_open_error(), "in use"), "opened twice");
    }
    if (r == HEVCDEC_OK) {
        hevcdec_frame *f = NULL;
        for (int i = 0; i < 40 && (f = hevcdec_frame_new(d)); i++) {}
        CHECK(!f && strstr(hevcdec_error(d), "More than"), "frames without end");
    }
    hevcdec_close(d);
    cleaned("open/close");
    {   /* (0.1.15) RISC OS on Linux: Linux's rpivid found and used; its frames' shape, a dmabuf of
           one; no rpivid: the block tried (as not on Linux); a media device missing: said */
        hevcdec_stats st;
        hevcdec_export e;
        hevcdec_frame *f = NULL;
        lx_reset();
        c.bit_depth = 10;
        c.log = log_to; logged[0] = 0;
        r = hevcdec_open(&d, &c);
        c.log = NULL;
        CHECK(r == HEVCDEC_OK && strstr(logged, "Linux's rpivid (RISC OS on Linux): frames 384x288 (10-bit NV12, 3 samples a "
              "word, 128-byte columns of 432 lines), 221184 bytes"), "Linux, 10-bit: %s %s", hevcdec_open_error(), logged);
        if (r == HEVCDEC_OK) {
            hevcdec *d2;
            CHECK(hevcdec_open(&d2, &c) == HEVCDEC_ERROR && strstr(hevcdec_open_error(), "in use"), "Linux: opened twice");
            hevcdec_get_stats(d, &st);
            CHECK(st.backend == HEVCDEC_BACKEND_LINUX && !st.cached_frames, "Linux: stats %d %d", st.backend, st.cached_frames);
            f = hevcdec_frame_new(d);
            memset(&e, 0, sizeof e);
            CHECK(f && hevcdec_frame_export(d, f, &e) == HEVCDEC_OK && e.fd > 2 && e.drm_format == 0x30333050u &&
                  e.modifier == (7ull << 56 | 432ull << 8 | 4) && e.col_height == 432 && e.width == 384 && e.height == 288 &&
                  e.size == 221184 && fake_rpivid.exports == 1, "Linux: a frame exported: fd %d, &%08X, &%llx, %ux%u, %u, %u",
                  e.fd, (unsigned)e.drm_format, (unsigned long long)e.modifier, e.width, e.height, e.col_height, e.size);
            CHECK(f && hevcdec_frame_export(d, f, &e) == HEVCDEC_OK && fake_rpivid.exports == 1, "Linux: exported again");
            CHECK(hevcdec_frame_free(d, f) == HEVCDEC_OK && hevcdec_frame_new(d) && fake_rpivid.creates == 1,
                  "Linux: a frame's buffer used again (%d made)", fake_rpivid.creates);
            for (int i = 0; i < 40 && (f = hevcdec_frame_new(d)); i++) {}
            CHECK(!f && strstr(hevcdec_error(d), "More than") && fake_rpivid.creates == 32, "Linux: frames without end (%d): %s",
                  fake_rpivid.creates, hevcdec_error(d));
            hevcdec_close(d);
        }
        lx_cleaned("Linux open/close");
        lx_reset();                             /* pipelined: a frame decoded into again while the driver still */
        fake_rpivid.ticks = 50;                 /* has it waits for it; finishing waits for everything given */
        c.pipelined = 1;
        c.bit_depth = 8;
        r = hevcdec_open(&d, &c);
        c.pipelined = 0;
        if (r == HEVCDEC_OK) {
            static struct v4l2_ctrl_hevc_sps sps;
            static struct v4l2_ctrl_hevc_pps pps;
            static struct v4l2_ctrl_hevc_decode_params dec;
            static struct v4l2_ctrl_hevc_slice_params sp;
            static uint8_t data[64];
            hevcdec_slice sl = { &sp, data, sizeof data };
            hevcdec_picture pic = { &sps, &pps, &dec, NULL, 1, &sl };
            memset(data, 0x5A, sizeof data);
            sps.chroma_format_idc = 1;
            sps.pic_width_in_luma_samples = 352;
            sps.pic_height_in_luma_samples = 288;
            sp.bit_size = 8 * 64;
            sp.slice_type = V4L2_HEVC_SLICE_TYPE_I;
            f = hevcdec_frame_new(d);
            CHECK(f && hevcdec_decode(d, &pic, f, 1) == HEVCDEC_OK && !hevcdec_frame_done(d, f), "Linux: pipelined, given: %s",
                  hevcdec_error(d));
            CHECK(f && hevcdec_decode(d, &pic, f, 2) == HEVCDEC_OK, "Linux: the same frame again: %s", hevcdec_error(d));
            CHECK(f && hevcdec_finish(d) == HEVCDEC_OK && hevcdec_frame_done(d, f) && fake_rpivid.pictures == 2,
                  "Linux: finished (%d pictures): %s", fake_rpivid.pictures, hevcdec_error(d));
            CHECK(f && hevcdec_decode(d, &pic, f, 0x7FFFFFFFull * 1000000ull + 1) == HEVCDEC_ERROR &&
                  strstr(hevcdec_error(d), "too big for Linux's timestamps"), "Linux: a number too big: %s", hevcdec_error(d));
            hevcdec_get_stats(d, &st);
            CHECK(st.pictures == 2 && st.frames == 1, "Linux: stats %u pictures, %u frames", st.pictures, st.frames);
            hevcdec_close(d);
        }
        fake_rpivid.unknown_pictures = 0;
        lx_cleaned("Linux, a frame again");
        c.bit_depth = 8;
        lx_reset();
        fake_rpivid.no_device = 1;
        fake_hevc.no_block = 1;
        c.log = log_to; logged[0] = 0;
        CHECK(hevcdec_open(&d, &c) == HEVCDEC_ERROR && strstr(hevcdec_open_error(), "can't be mapped") &&
              strstr(logged, "Linux has no rpivid device"), "Linux, no rpivid: %s / %s", hevcdec_open_error(), logged);
        c.log = NULL;
        CHECK(fake_hevc.opens == 0, "Linux, no rpivid: the block opened");  /* (no_block: refused at the map) */
        fake_hevc.no_block = 0;
        fake_rpivid.present = 0;
        cleaned("Linux, no rpivid");
        lx_reset();
        fake_rpivid.no_media = 1;
        CHECK(hevcdec_open(&d, &c) == HEVCDEC_ERROR && strstr(hevcdec_open_error(), "media device"), "Linux, no media: %s",
              hevcdec_open_error());
        lx_cleaned("Linux, no media device");
        fake_hevc_reset();                      /* the block's frames aren't dmabufs */
        r = hevcdec_open(&d, &c);
        if (r == HEVCDEC_OK) {
            f = hevcdec_frame_new(d);
            CHECK(f && hevcdec_frame_export(d, f, &e) == HEVCDEC_UNSUPPORTED, "the block: a frame exported");
            hevcdec_get_stats(d, &st);
            CHECK(st.backend == HEVCDEC_BACKEND_BLOCK, "the block: backend %d", st.backend);
            hevcdec_close(d);
        }
        cleaned("block export");
    }
    {
        char *o = run_app(&ret, "/nonexistent", NULL);
        CHECK(ret == 1 && strstr(o, "Can't open"), "hevctest, no trace");
        o = run_app(&ret, "/tmp/hevcdec_test.out", NULL);
        CHECK(ret == 1, "hevctest, not a trace");
    }

    for (int i = 1; i + 2 < argc; i += 3) trace_tests(argv[i], argv[i + 1], argv[i + 2]);
    if (argc < 4) printf("hevcdec_test: no traces given (only the refusals tested)\n");

    printf("hevcdec_test: %s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
