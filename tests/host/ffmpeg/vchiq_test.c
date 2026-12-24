/*
 * FFmpeg's h264_vchiq decoder (ffmpeg/vchiqdec.c, built into FFmpeg
 * 5.1.10 by ffmpeg/0001-*.patch) through libavformat and libavcodec's own
 * API, against vcdec and the fake VCHIQ module and MMAL decoder
 * (fake_vc.c), under qemu:
 *   - the fake MP4 decoded whole: every picture right, its pts, then EOF;
 *   - a seek before the end (avcodec_flush_buffers: FLUSH) and after it
 *     (the decoder created again): every picture from the keyframe;
 *   - streams it refuses with AVERROR(ENOSYS), so a player can use the h264
 *     decoder instead, without touching VCHIQ: High 10, 2048 wide, 1080p
 *     with gpu_mem under 128 MB, no size; and no PCI memory (an error);
 *   - Annex B packets with the SPS and PPS only in extradata: put in front
 *     of the first keyframe, and again after a flush;
 *   - a decoder slower than the packets: its input fills and receive_frame
 *     waits; a seek then (the waiting packet dropped);
 *   - a decoder error: reported, then the packets taken until the end;
 *   - each run: everything closed and freed.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdio.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include "fake_vc.h"
#include "hwvideo.h"                         /* (hwvideo 0.11) hwvideo_frame_find on h264_reelhw's NV12 frames */

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int got[64], ngot, wrong, from_pool;
static AVFrame *kept[8];                     /* (decode: the last `keep` frames kept, as a player's queue) */
static int keep;

/* a frame from the fake: 70x38, Y = value, U +1, V +2 */
static int nv12_frames, nv12_found;           /* (hwvideo 0.11) h264_reelhw -nv12: NV12 frames, and ones hwvideo_frame_find finds */
static void take_frame(const AVFrame *f, int64_t frames_pts)
{
    int k = (int)frames_pts, v = fake_vc_value(k), ok = f->width == fake_vc_width() && f->height == fake_vc_height() &&
        (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_NV12);
    if (ok && f->format == AV_PIX_FMT_NV12) {   /* Y, then U and V side by side */
        for (int y = 0; y < f->height && ok; y++)
            for (int x = 0; x < f->width && ok; x++) ok = f->data[0][y * f->linesize[0] + x] == (uint8_t)v;
        for (int y = 0; y < (f->height + 1) / 2 && ok; y++)
            for (int x = 0; x < (f->width + 1) / 2 && ok; x++)
                ok = f->data[1][y * f->linesize[1] + 2 * x] == (uint8_t)(v + 1) && f->data[1][y * f->linesize[1] + 2 * x + 1] == (uint8_t)(v + 2);
        nv12_frames++;
        if (hwvideo_frame_find(f->data[0])) nv12_found++;
        if (!ok) wrong++;
        if (fake_vc_in_pool(f->data[0])) from_pool++;
        if (ngot < 64) got[ngot++] = k;
        return;
    }
    for (int p = 0; p < 3 && ok; p++) {
        int w = p ? (f->width + 1) / 2 : f->width, h = p ? (f->height + 1) / 2 : f->height;
        for (int y = 0; y < h && ok; y++)
            for (int x = 0; x < w && ok; x++) ok = f->data[p][y * f->linesize[p] + x] == (uint8_t)(v + p);
    }
    if (!ok) wrong++;
    if (fake_vc_in_pool(f->data[0])) from_pool++;
    if (ngot < 64) got[ngot++] = k;
}

static int got_is(int from, int n)
{
    if (ngot != n) return 0;
    for (int i = 0; i < n; i++) if (got[i] != from + i) return 0;
    return 1;
}

typedef struct { AVFormatContext *fmt; AVCodecContext *dec; AVPacket *pkt; AVFrame *frame; int tb_frame; } run_t;

static int pci_option;                       /* open_file: -pci_memory 1 (h264_vchiq's only) */
static const char *dec_name = "h264_vchiq";  /* (hwvideo 0.1) or h264_reelhw: the same cases through hwvideo */
static int reelhw;
static int copy_option;                      /* open_file: -zero_copy 0 */
static int nv12_option;                      /* open_file: -nv12 1 (h264_reelhw's) */
static int open_file(run_t *r)
{
    const AVCodec *c = avcodec_find_decoder_by_name(dec_name);
    int e;
    memset(r, 0, sizeof *r);
    if (!c) { printf("FAIL: no %s decoder\n", dec_name); fails++; return -1; }
    if ((e = avformat_open_input(&r->fmt, "/tmp/mmaldecode_test.mp4", NULL, NULL)) < 0 ||
        (e = avformat_find_stream_info(r->fmt, NULL)) < 0) return e;
    r->dec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(r->dec, r->fmt->streams[0]->codecpar);
    r->dec->pkt_timebase = r->fmt->streams[0]->time_base;
    r->tb_frame = r->fmt->streams[0]->time_base.den / 25;
    r->pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    if (pci_option) av_opt_set_int(r->dec->priv_data, "pci_memory", 1, 0);
    if (copy_option) av_opt_set_int(r->dec->priv_data, "zero_copy", 0, 0);
    if (nv12_option) av_opt_set_int(r->dec->priv_data, "nv12", 1, 0);
    return avcodec_open2(r->dec, c, NULL);
}

static void close_file(run_t *r)
{
    avcodec_free_context(&r->dec);
    avformat_close_input(&r->fmt);
    av_packet_free(&r->pkt);
    av_frame_free(&r->frame);
}

/* reads and decodes; stops after `stop` frames (0: to the end). The last
   avcodec result. */
static int decode(run_t *r, int stop)
{
    int e = 0, eof = 0;
    for (;;) {
        while ((e = avcodec_receive_frame(r->dec, r->frame)) == 0) {
            take_frame(r->frame, r->frame->pts / r->tb_frame);
            if (keep) {
                av_frame_free(&kept[keep - 1]);
                memmove(kept + 1, kept, sizeof kept[0] * (size_t)(keep - 1));
                kept[0] = av_frame_clone(r->frame);
            }
            av_frame_unref(r->frame);
            if (stop && ngot == stop) return 0;
        }
        if (e == AVERROR_EOF) return e;
        if (e != AVERROR(EAGAIN)) return e;
        if (eof) return -9999;               /* EAGAIN after the end: wrong */
        if (av_read_frame(r->fmt, r->pkt) < 0) {
            eof = 1;
            e = avcodec_send_packet(r->dec, NULL);
        } else {
            e = avcodec_send_packet(r->dec, r->pkt);
            av_packet_unref(r->pkt);
        }
        if (e < 0 && e != AVERROR(EAGAIN)) return e;
    }
}

/* a decoder opened for these parameters only (no file) */
static int open_bare(AVCodecContext **dec, int w, int h, int profile, const uint8_t *extra, int extra_size)
{
    const AVCodec *c = avcodec_find_decoder_by_name(dec_name);
    *dec = avcodec_alloc_context3(c);
    (*dec)->width = w;
    (*dec)->height = h;
    (*dec)->profile = profile;
    if (extra) {
        (*dec)->extradata = av_mallocz(extra_size + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy((*dec)->extradata, extra, extra_size);
        (*dec)->extradata_size = extra_size;
    }
    return avcodec_open2(*dec, c, NULL);
}

/* access unit k of the twelve as Annex B, with no SPS or PPS */
static int make_au(uint8_t *b, int k)
{
    static const int pts[12] = { 0, 3, 1, 2, 5, 4, 6, 9, 7, 8, 11, 10 };
    int n = 0;
    b[n++] = 0; b[n++] = 0; b[n++] = 0; b[n++] = 1;
    b[n++] = k % 6 == 0 ? 0x65 : 0x41;
    b[n++] = (uint8_t)fake_vc_value(pts[k]);
    memset(b + n, 0xAA, 41 + 13 * k);
    return n + 41 + 13 * k;
}

int main(int argc, char **argv)
{
    run_t r;
    int e;
    const char *me = "vchiq_test";

    if (argc > 1) { dec_name = argv[1]; reelhw = !strcmp(dec_name, "h264_reelhw"); me = "vchiq_test h264_reelhw"; }

    av_log_set_level(getenv("VCHIQ_TEST_VERBOSE") ? AV_LOG_VERBOSE : AV_LOG_QUIET);
    fake_vc_make_mp4();

    /* the whole file */
    fake_vc_reset();
    ngot = wrong = from_pool = 0;
    e = open_file(&r);
    CHECK(e == 0, "open: %d", e);
    if (!e) {
        e = decode(&r, 0);
        CHECK(e == AVERROR_EOF && got_is(0, 12) && !wrong && *fake_vc_var("aus") == 12,
              "whole file: %d, %d frames, %d wrong", e, ngot, wrong);
        CHECK(avcodec_receive_frame(r.dec, r.frame) == AVERROR_EOF, "EOF again");
        CHECK(*fake_vc_var("pmp_invalidates") >= 12, "whole file: pictures not from a cached pool (%d cleans)",
              *fake_vc_var("pmp_invalidates"));
        CHECK(from_pool == 12, "whole file: %d of 12 frames zero-copy", from_pool);
    }
    close_file(&r);
    CHECK(fake_vc_cleaned("whole file"), "whole file: not cleaned up");

    /* -zero_copy 0: every frame a copy */
    fake_vc_reset();
    ngot = wrong = from_pool = 0;
    copy_option = 1;
    e = open_file(&r);
    copy_option = 0;
    if (!e) {
        e = decode(&r, 0);
        CHECK(e == AVERROR_EOF && got_is(0, 12) && !wrong && !from_pool, "zero_copy 0: %d, %d frames, %d wrong, %d from the pool",
              e, ngot, wrong, from_pool);
    }
    close_file(&r);
    CHECK(fake_vc_cleaned("zero_copy 0"), "zero_copy 0: not cleaned up");

    if (reelhw) {   /* (hwvideo 0.11) -nv12 1: NV12 frames from the VideoCore, in place (found by hwvideo_frame_find) and copied */
        for (int cp = 0; cp < 2; cp++) {
            fake_vc_reset();
            ngot = wrong = from_pool = nv12_frames = nv12_found = 0;
            nv12_option = 1; copy_option = cp;
            e = open_file(&r);
            nv12_option = copy_option = 0;
            CHECK(!e && r.dec->pix_fmt == AV_PIX_FMT_NV12, "nv12%s: open %d, pix_fmt %d", cp ? ", zero_copy 0" : "", e, e ? -1 : (int)r.dec->pix_fmt);
            if (!e) {
                e = decode(&r, 0);
                CHECK(e == AVERROR_EOF && got_is(0, 12) && !wrong && nv12_frames == 12 && from_pool == (cp ? 0 : 12) && nv12_found == (cp ? 0 : 12),
                      "nv12%s: %d, %d frames, %d wrong, %d NV12, %d from the pool, %d found", cp ? ", zero_copy 0" : "", e, ngot, wrong,
                      nv12_frames, from_pool, nv12_found);
            }
            close_file(&r);
            CHECK(fake_vc_cleaned("nv12"), "nv12: not cleaned up");
        }
    }

    /* frames kept (three at a time, as a player's queue; with the one being taken, the four that
       out_buffers 6 lets be held): still held, not written over; past
       avcodec_free_context too, the decoder's memory going with the last of them */
    fake_vc_reset();
    ngot = wrong = from_pool = 0;
    keep = 3;
    e = open_file(&r);
    if (!e) {
        e = decode(&r, 0);
        CHECK(e == AVERROR_EOF && got_is(0, 12) && !wrong && from_pool == 12, "three kept: %d, %d frames, %d wrong, %d zero-copy",
              e, ngot, wrong, from_pool);
    }
    close_file(&r);
    CHECK(*fake_vc_var("pmp_live") == 3, "three kept past close: %d pools left", *fake_vc_var("pmp_live"));
    wrong = 0;
    for (int i = 0; i < 3; i++) {
        if (!kept[i]) { wrong++; continue; }
        take_frame(kept[i], kept[i]->pts / r.tb_frame);
        CHECK(got[ngot - 1] == 11 - i, "kept frame %d is picture %d", i, got[ngot - 1]);
    }
    CHECK(!wrong, "frames kept past close changed (%d)", wrong);
    for (int i = 0; i < 3; i++) av_frame_free(&kept[i]);
    keep = 0;
    CHECK(fake_vc_cleaned("three kept"), "three kept: not cleaned up");

    /* -pci_memory 1: PCI memory, as vcdec 0.3 (no pools) */
    fake_vc_reset();
    ngot = wrong = 0;
    pci_option = 1;
    e = open_file(&r);
    pci_option = 0;
    CHECK(e == 0, "open, pci_memory: %d", e);
    if (!e) {
        e = decode(&r, 0);
        CHECK(e == AVERROR_EOF && got_is(0, 12) && !wrong && (reelhw || (!*fake_vc_var("pmp_invalidates") && !*fake_vc_var("pmp_made"))),
              "pci_memory: %d, %d frames, %d wrong, %d cleans, %d pools", e, ngot, wrong, *fake_vc_var("pmp_invalidates"),
              *fake_vc_var("pmp_made"));
    }
    close_file(&r);
    CHECK(fake_vc_cleaned("pci_memory"), "pci_memory: not cleaned up");

    /* a seek before the end: three frames, then on from the keyframe at 6 */
    for (int late = 0; late < 2; late++) {
        fake_vc_reset();
        *fake_vc_var("rx_late") = late;
        ngot = wrong = 0;
        if (open_file(&r) == 0) {
            decode(&r, 3);
            CHECK(av_seek_frame(r.fmt, 0, 6 * r.tb_frame, AVSEEK_FLAG_BACKWARD) >= 0, "seek");
            avcodec_flush_buffers(r.dec);
            ngot = 0;
            e = decode(&r, 0);
            /* (vcdec 0.4.11: direct output, so the seek makes a new decoder rather than FLUSH) */
            CHECK(e == AVERROR_EOF && got_is(6, 6) && !wrong && !*fake_vc_var("flushes") &&
                  *fake_vc_var("recreated") == 1 && !*fake_vc_var("eos_lost"),
                  "seek before the end (late %d): %d, %d frames from %d, %d flushes", late, e, ngot, ngot ? got[0] : -1,
                  *fake_vc_var("flushes"));
        }
        close_file(&r);
        CHECK(fake_vc_cleaned("seek"), "seek: not cleaned up");
    }

    /* a seek after the end: the decoder created again, nothing lost; twice */
    fake_vc_reset();
    ngot = wrong = 0;
    if (open_file(&r) == 0) {
        decode(&r, 0);
        for (int round = 1; round <= 2; round++) {
            av_seek_frame(r.fmt, 0, 6 * r.tb_frame, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(r.dec);
            ngot = 0;
            e = decode(&r, 0);
            CHECK(e == AVERROR_EOF && got_is(6, 6) && !wrong && *fake_vc_var("recreated") == round &&
                  !*fake_vc_var("eos_lost"), "seek after the end (%d): %d, %d frames, %d created again, %d lost", round,
                  e, ngot, *fake_vc_var("recreated"), *fake_vc_var("eos_lost"));
        }
    }
    close_file(&r);
    CHECK(fake_vc_cleaned("seek after the end"), "seek after the end: not cleaned up");

    /* refused, so the caller can use h264: VCHIQ not touched */
    {
        AVCodecContext *d;
        fake_vc_reset();
        e = open_bare(&d, 640, 360, FF_PROFILE_H264_HIGH_10, NULL, 0);
        CHECK(e == AVERROR(ENOSYS), "High 10: %d", e);
        avcodec_free_context(&d);
        e = open_bare(&d, 2048, 1080, FF_PROFILE_UNKNOWN, NULL, 0);
        CHECK(e == AVERROR(ENOSYS), "2048 wide: %d", e);
        avcodec_free_context(&d);
        e = open_bare(&d, 1920, 1080, FF_PROFILE_H264_HIGH, NULL, 0);   /* (the fake has 76 MB) */
        CHECK(e == AVERROR(ENOSYS), "1080p at 76 MB: %d", e);
        avcodec_free_context(&d);
        e = open_bare(&d, 0, 0, FF_PROFILE_UNKNOWN, NULL, 0);
        CHECK(e == AVERROR(EINVAL), "no size: %d", e);
        avcodec_free_context(&d);
        {
            static const uint8_t avcc_high10[] = { 1, 110, 0, 30, 0xFF, 0xE0, 0 };
            e = open_bare(&d, 640, 360, FF_PROFILE_UNKNOWN, avcc_high10, sizeof avcc_high10);
            CHECK(e == AVERROR(ENOSYS), "avcC High 10: %d", e);
            avcodec_free_context(&d);
        }
        CHECK(*fake_vc_var("opens") == 0, "VCHIQ opened for a refused stream");
        *fake_vc_var("no_pci_mem") = 1;
        e = open_bare(&d, 70, 38, FF_PROFILE_UNKNOWN, NULL, 0);
        CHECK(e == AVERROR_EXTERNAL, "no PCI memory: %d", e);
        avcodec_free_context(&d);
        *fake_vc_var("no_pci_mem") = 0;
    }

    /* Annex B packets, the SPS and PPS only in extradata: in front of the
       first keyframe (the fake insists on them before an IDR), and after a
       flush */
    {
        static const uint8_t ps[] = { 0, 0, 0, 1, 0x67, 0x4D, 0x00, 0x1E, 0xAB, 0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80 };
        static const int pts[12] = { 0, 3, 1, 2, 5, 4, 6, 9, 7, 8, 11, 10 };
        AVCodecContext *d;
        AVPacket *p = av_packet_alloc();
        AVFrame *f = av_frame_alloc();
        fake_vc_reset();
        e = open_bare(&d, 70, 38, FF_PROFILE_UNKNOWN, ps, sizeof ps);
        CHECK(e == 0, "Annex B open: %d", e);
        for (int pass = 0; pass < 2 && !e; pass++) {
            int from = pass ? 6 : 0;
            ngot = wrong = 0;
            for (int k = from; k <= 12; k++) {
                if (k < 12) {
                    av_new_packet(p, 200);
                    p->size = make_au(p->data, k);
                    p->pts = pts[k];
                    p->dts = k;
                    p->flags = k % 6 == 0 ? AV_PKT_FLAG_KEY : 0;
                    e = avcodec_send_packet(d, p);
                    av_packet_unref(p);
                } else {
                    e = avcodec_send_packet(d, NULL);
                }
                CHECK(e == 0, "Annex B send %d: %d", k, e);
                while ((e = avcodec_receive_frame(d, f)) == 0) { take_frame(f, f->pts); av_frame_unref(f); }
            }
            CHECK(e == AVERROR_EOF && got_is(from, 12 - from) && !wrong, "Annex B, pass %d: %d, %d frames", pass, e, ngot);
            avcodec_flush_buffers(d);
            e = 0;
        }
        CHECK(fake_vc_fails() == 0, "the fake objected (an IDR without SPS and PPS?)");
        avcodec_free_context(&d);
        av_packet_free(&p);
        av_frame_free(&f);
        CHECK(fake_vc_cleaned("Annex B"), "Annex B: not cleaned up");
    }

    /* a decoder slower than the packets come (its input buffers back late):
       48 access units (four rounds of the twelve), so the input fills and
       receive_frame waits; then a seek with the input full (the packet that
       was waiting for room is dropped: nothing from before the seek after it) */
    for (int at = 18; at <= 23; at++) {   /* (at several points: a packet waits at some) */
        static const uint8_t ps[] = { 0, 0, 0, 1, 0x67, 0x4D, 0x00, 0x1E, 0xAB, 0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80 };
        static const int pts[12] = { 0, 3, 1, 2, 5, 4, 6, 9, 7, 8, 11, 10 };
        AVCodecContext *d;
        AVPacket *p = av_packet_alloc();
        AVFrame *f = av_frame_alloc();
        int i = 0, again = 0, seeked = 0, before = 0;
        fake_vc_reset();
        *fake_vc_var("in_slow") = 40;
        *fake_vc_var("rx_late") = 1;        /* (a picture can finish arriving while the input is full) */
        e = open_bare(&d, 70, 38, FF_PROFILE_UNKNOWN, ps, sizeof ps);
        ngot = wrong = 0;
        while (!e && i <= 48) {
            if (i < 48) {
                int k = i % 12, fp = pts[k] + 12 * (i / 12);
                av_new_packet(p, 200);
                p->size = make_au(p->data, k);
                p->data[5] = (uint8_t)fake_vc_value(fp);
                p->pts = fp;
                p->dts = i;
                p->flags = k % 6 == 0 ? AV_PKT_FLAG_KEY : 0;
                e = avcodec_send_packet(d, p);
                av_packet_unref(p);
            } else {
                e = avcodec_send_packet(d, NULL);
            }
            if (e == AVERROR(EAGAIN)) again++;
            else if (e < 0) break;
            else i++;
            /* (straight after the 20th frame, while a packet still waits for room) */
            while ((seeked || ngot < at) && (e = avcodec_receive_frame(d, f)) == 0) {
                take_frame(f, f->pts);
                av_frame_unref(f);
            }
            if (e == AVERROR_EOF) break;
            e = 0;
            if (!seeked && ngot >= at) {     /* the seek: on from the keyframe at 36 */
                before = ngot;
                avcodec_flush_buffers(d);
                seeked = 1;
                i = 36;
            }
        }
        {
            int ok = before == at && ngot == before + 12 && !wrong;
            for (int j = 0; ok && j < before; j++) ok = got[j] == j;
            for (int j = 0; ok && j < 12; j++) ok = got[before + j] == 36 + j;
            CHECK(e == AVERROR_EOF && ok, "a slow decoder, seek at %d: %d, %d frames before the seek, %d in all, %d wrong",
                  at, e, before, ngot, wrong);
        }
        CHECK(*fake_vc_var("slow_max") >= 20 && *fake_vc_var("idr_dropped") == 0,
              "a slow decoder, seek at %d: its input never full (%d), or old packets after the seek (%d dropped)",
              at, *fake_vc_var("slow_max"), *fake_vc_var("idr_dropped"));
        avcodec_free_context(&d);
        av_packet_free(&p);
        av_frame_free(&f);
        CHECK(fake_vc_cleaned("slow decoder"), "slow decoder: not cleaned up");
        (void)again;
    }

    /* (0.2.58) a player that sends until it's refused, then takes two pictures: with both given, the packet that
       waited has gone to the decoder, so there's room for another (h264_reelhw takes a waiting packet at each call,
       a picture ready or not). The end is sent once there's nothing more to take: before that, FFmpeg's bitstream
       filter forgets the packet that waits */
    if (reelhw) {
        static const uint8_t ps[] = { 0, 0, 0, 1, 0x67, 0x4D, 0x00, 0x1E, 0xAB, 0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80 };
        static const int pts[12] = { 0, 3, 1, 2, 5, 4, 6, 9, 7, 8, 11, 10 };
        AVCodecContext *d;
        AVPacket *p = av_packet_alloc();
        AVFrame *f = av_frame_alloc();
        int i = 0, both = 0, refused = 0, tried = 0, dry = 0, ok = 1;
        fake_vc_reset();
        *fake_vc_var("in_slow") = 40;         /* (slow at first, so that pictures then come faster than they're taken) */
        e = open_bare(&d, 70, 38, FF_PROFILE_UNKNOWN, ps, sizeof ps);
        ngot = wrong = 0;
        for (int go = 0; !e && go < 400; go++) {
            for (int n = 0; i < 48 || (i == 48 && dry); n++) {
                if (i < 48) {
                    int k = i % 12, fp = pts[k] + 12 * (i / 12);
                    av_new_packet(p, 200);
                    p->size = make_au(p->data, k);
                    p->data[5] = (uint8_t)fake_vc_value(fp);
                    p->pts = fp;
                    p->dts = i;
                    p->flags = k % 6 == 0 ? AV_PKT_FLAG_KEY : 0;
                    e = avcodec_send_packet(d, p);
                    av_packet_unref(p);
                } else
                    e = avcodec_send_packet(d, NULL);
                if (!n && both) { tried++; refused += e == AVERROR(EAGAIN); }
                if (e < 0) break;
                if (++i == 10) *fake_vc_var("in_slow") = 0;
            }
            if (e < 0 && e != AVERROR(EAGAIN)) break;
            for (both = 0; both < 2 && (e = avcodec_receive_frame(d, f)) == 0; both++) {
                take_frame(f, f->pts);
                av_frame_unref(f);
            }
            both = both == 2;
            dry = e == AVERROR(EAGAIN);
            if (dry) e = 0;
        }
        for (int j = 0; ok && j < 48; j++) ok = got[j] == j;
        CHECK(e == AVERROR_EOF && ngot == 48 && ok && !wrong, "a packet that waits: %d, %d frames, %d wrong", e, ngot, wrong);
        CHECK(tried >= 5 && !refused, "a packet that waits, a picture ready: not taken %d times of %d", refused, tried);
        avcodec_free_context(&d);
        av_packet_free(&p);
        av_frame_free(&f);
        CHECK(fake_vc_cleaned("a packet that waits"), "a packet that waits: not cleaned up");
    }

    /* a decoder error: said, then the packets taken to the end */
    fake_vc_reset();
    *fake_vc_var("error_event") = 1;
    ngot = 0;
    if (open_file(&r) == 0) {
        e = decode(&r, 0);
        CHECK(e == AVERROR_EXTERNAL, "error event: %d", e);
        for (int spins = 0; spins < 1000 && (e = avcodec_receive_frame(r.dec, r.frame)) != AVERROR_EOF; spins++) {
            if (e == AVERROR(EAGAIN) || e == AVERROR_EXTERNAL) {
                if (av_read_frame(r.fmt, r.pkt) < 0) avcodec_send_packet(r.dec, NULL);
                else { avcodec_send_packet(r.dec, r.pkt); av_packet_unref(r.pkt); }
            } else break;
        }
        CHECK(e == AVERROR_EOF, "after the error, the end: %d", e);
    }
    close_file(&r);
    *fake_vc_var("error_event") = 0;
    CHECK(fake_vc_cleaned("error"), "error: not cleaned up");

    CHECK(fake_vc_fails() == 0, "the fake reported %d failures", fake_vc_fails());
    if (fails) printf("%s: %d failures\n", me, fails);
    else printf("%s: all passed\n", me);
    return fails != 0;
}
