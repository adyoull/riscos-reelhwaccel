/*
 * hwvideo_test - hwvideo (one interface for the hardware decoders) on the
 * fake VCHIQ + MMAL decoder that vcdec's tests use (vcdec_test.c, whose
 * helpers are included here): the backend chosen, refused and named; a
 * whole H.264 decode through hwvideo_send / hwvideo_receive with frames
 * held, converted whole and halved, and late ones dropped. hevcdec is
 * stood in for here (its own tests are hevcdec_test's): its frames as
 * hwvideo frames, prepared or not.
 *
 * Part of riscos-reelhwaccel (tests/host). GPL version 2.
 */
#define main vcdec_test_main
#include "vcdec_test.c"
#undef main
#include "../../hwvideo/hwvideo.h"
#include "../../hevcdec/hwhevcdec.h"

/* ---- hevcdec stood in for ---- */
struct hevcdec { int open; };
struct hevcdec_frame { int done, prepared_by_dec, i420, i420_only, half, half_only, i16, i16_only; int x, y, w, h; };
static struct hevcdec the_hd;
static int hd_refuse, hd_closed, hd_depth;
void hevcdec_config_init(hevcdec_config *c) { memset(c, 0, sizeof *c); c->bit_depth = 8; c->cached_frames = 1; }
int hevcdec_open(hevcdec **out, const hevcdec_config *c)
{
    if (hd_refuse) return HEVCDEC_UNSUPPORTED;
    hd_depth = c->bit_depth;
    the_hd.open = 1; *out = &the_hd;
    return HEVCDEC_OK;
}
const char *hevcdec_open_error(void) { return "no HEVC block (stand-in)"; }
static int fake_lsys;                   /* (0.5.3) RISC OS on Linux: Linux's system calls there */
int hevcdec_lsys_available(void) { return fake_lsys; }
void hevcdec_close(hevcdec *d) { d->open = 0; hd_closed++; }
void hevcdec_no_log(hevcdec *d) { (void)d; }
const char *hevcdec_error(const hevcdec *d) { (void)d; return ""; }
void hevcdec_get_stats(const hevcdec *d, hevcdec_stats *s) { (void)d; memset(s, 0, sizeof *s); s->cs_wait = 7; }
hevcdec *hevcdec_frame_decoder(const hevcdec_frame *f) { (void)f; return &the_hd; }
int hevcdec_frame_done(hevcdec *d, const hevcdec_frame *f) { (void)d; return f->done; }
int hevcdec_frame_buffer(const hevcdec_frame *f, hevcdec_buffer *b)   /* (hwvideo 0.11) a SAND frame's buffer */
{ memset(b, 0, sizeof *b); b->base = (void *)0x20400000; b->size = 0x300000; b->phys = 0x08000000; b->id = 77 + (f->x & 1);
  b->cached = 1; b->col_stride = 1632 * 128; b->c_off = 1088 * 128; b->ten = hd_depth == 10; return HEVCDEC_OK; }
int hevcdec_frame_prepare(hevcdec *d, const hevcdec_frame *f) { (void)d; if (f->done) ((hevcdec_frame *)f)->prepared_by_dec++; return f->done; }
#define WIN(f) ((hevcdec_frame *)(f))->x = x, ((hevcdec_frame *)(f))->y = y, ((hevcdec_frame *)(f))->w = w, ((hevcdec_frame *)(f))->h = h
int hevcdec_frame_to_i420(hevcdec *d, const hevcdec_frame *f, uint8_t *const p[3], const int s[3], int x, int y, int w, int h)
{ (void)d; (void)p; (void)s; WIN(f); ((hevcdec_frame *)f)->i420++; return HEVCDEC_OK; }
int hevcdec_frame_to_i420_only(const hevcdec_frame *f, uint8_t *const p[3], const int s[3], int x, int y, int w, int h)
{ (void)p; (void)s; WIN(f); ((hevcdec_frame *)f)->i420_only++; return HEVCDEC_OK; }
int hevcdec_frame_to_i420_half(hevcdec *d, const hevcdec_frame *f, uint8_t *const p[3], const int s[3], int x, int y, int w, int h)
{ (void)d; (void)p; (void)s; WIN(f); ((hevcdec_frame *)f)->half++; return HEVCDEC_OK; }
int hevcdec_frame_to_i420_half_only(const hevcdec_frame *f, uint8_t *const p[3], const int s[3], int x, int y, int w, int h)
{ (void)p; (void)s; WIN(f); ((hevcdec_frame *)f)->half_only++; return HEVCDEC_OK; }
int hevcdec_frame_to_i420_16(hevcdec *d, const hevcdec_frame *f, uint16_t *const p[3], const int s[3], int x, int y, int w, int h)
{ (void)d; (void)p; (void)s; WIN(f); ((hevcdec_frame *)f)->i16++; return HEVCDEC_OK; }
int hevcdec_frame_to_i420_16_only(const hevcdec_frame *f, uint16_t *const p[3], const int s[3], int x, int y, int w, int h)
{ (void)p; (void)s; WIN(f); ((hevcdec_frame *)f)->i16_only++; return HEVCDEC_OK; }

/* ---- the tests ---- */
static void cfg(hwvideo_config *c, int codec, int w, int h, int depth)
{
    hwvideo_config_init(c);
    c->codec = codec; c->width = w; c->height = h; c->bit_depth = depth;
    c->log = cap_log;
}

static void choosing(void)
{
    hwvideo_config c;
    hwvideo_caps k;
    int r;
    reset_fake(); fake_no_vchiq = 0; unsetenv("ReelHWAccel$Backend"); unsetenv("ReelHWAccel$CODAFirmware");
    cfg(&c, HWVIDEO_H264, 1920, 1080, 8);
    r = hwvideo_probe(&c, &k);
    CHECK(r == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_VCDEC && !strcmp(k.name, "vcdec") && k.kind == HWVIDEO_KIND_STREAM &&
          (k.features & HWVIDEO_FEAT_DROP_BEFORE), "H.264 on a Pi: %d %s", r, k.name ? k.name : "-");
    /* not a Pi: both H.264 backends say why */
    fake_no_vchiq = 1;
    r = hwvideo_probe(&c, &k);
    CHECK(r == HWVIDEO_UNSUPPORTED && k.why_not && strstr(k.why_not, "vcdec: no VCHIQ module") && strstr(k.why_not, "coda: ReelHWAccel$CODAFirmware isn't set"),
          "not a Pi: %d %s", r, k.why_not ? k.why_not : "-");
    fake_no_vchiq = 0;
    /* too big, 10-bit, a feature it hasn't */
    cfg(&c, HWVIDEO_H264, 3840, 2160, 8);
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "vcdec: too big"), "4K H.264: %s", k.why_not);
    cfg(&c, HWVIDEO_H264, 1280, 720, 10);
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "vcdec: not 10-bit"), "10-bit H.264: %s", k.why_not);
    cfg(&c, HWVIDEO_H264, 1280, 720, 8); c.features = HWVIDEO_FEAT_SKIP_NONREF;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "a feature"), "skip nonref: %s", k.why_not);
    /* HEVC: the block, a picture decoder, 10-bit to 4K */
    cfg(&c, HWVIDEO_HEVC, 3840, 2160, 10);
    r = hwvideo_probe(&c, &k);
    CHECK(r == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_HEVCDEC && k.kind == HWVIDEO_KIND_PICTURE, "4K HEVC: %d", r);
    /* named: by ReelHWAccel$Backend, a wrong name, and the config over the variable */
    cfg(&c, HWVIDEO_H264, 640, 360, 8);
    setenv("ReelHWAccel$Backend", "coda", 1);
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "coda: ReelHWAccel$CODAFirmware isn't set") && !strstr(k.why_not, "vcdec"),
          "named coda: %s", k.why_not);
    setenv("ReelHWAccel$Backend", "bogus", 1);
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "names no backend"), "bogus name: %s", k.why_not);
    setenv("ReelHWAccel$Backend", "coda", 1);
    c.backend = HWVIDEO_BACKEND_VCDEC;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_VCDEC, "config over the variable");
    unsetenv("ReelHWAccel$Backend");
    /* bad calls */
    {
        hwvideo *d = (hwvideo *)1;
        cfg(&c, 7, 640, 360, 8);
        CHECK(hwvideo_open(&d, &c) == HWVIDEO_EINVAL && !d, "a bad codec");
    }
}

/* receives every frame there is; checks each (whole, and halved) */
static int hv_take(hwvideo *d, int half)
{
    hwvideo_frame *f;
    int r;
    while ((r = hwvideo_receive(d, &f)) == HWVIDEO_OK) {
        hwvideo_frame_info in;
        int k;
        hwvideo_frame_info_get(f, &in);
        k = (int)(in.pts / 40000);
        CHECK(in.width == W && in.height == H && in.layout == HWVIDEO_LAYOUT_I420 && in.bit_depth == 8 && hwvideo_frame_done(f) == 1 &&
              hwvideo_frame_prepare(f) == 1, "frame %dx%d layout %d", in.width, in.height, in.layout);
        if (hwvideo_frame_to_i420(f, planes, strides) != HWVIDEO_OK || !picture_right(mp4_val(k))) wrong_pics++;
        if (half) {                          /* a flat picture halves to the same values, W/2 x H/2 */
            static uint8_t hb[3][40 * 40];
            uint8_t *hp[3] = { hb[0], hb[1], hb[2] };
            int hs[3] = { 40, 40, 40 }, ok = hwvideo_frame_to_i420_half(f, hp, hs) == HWVIDEO_OK;
            for (int i = 0; i < 3 && ok; i++)
                for (int y = 0; y < (i ? (H / 2 + 1) / 2 : H / 2); y++)
                    for (int x = 0; x < (i ? (W / 2 + 1) / 2 : W / 2); x++) ok &= hb[i][y * 40 + x] == (uint8_t)(mp4_val(k) + i);
            if (!ok) wrong_pics++;
        }
        hwvideo_frame_release(f);
        if (ngot < 64) got[ngot++] = k;
    }
    return r;
}

static int hv_feed(hwvideo *d, int half)
{
    int k = 0, r = HWVIDEO_OK, spins = 0;
    while (k < 12 && spins++ < 10000) {
        size_t n = make_au(k, 100);
        r = hwvideo_send(d, aubuf, n, (int64_t)mp4_pts[k] * 40000, (int64_t)k * 40000, k % 6 == 0 ? HWVIDEO_KEYFRAME : 0);
        if (r == HWVIDEO_OK) k++;
        else if (r != HWVIDEO_AGAIN) return r;
        if ((r = hv_take(d, half)) < 0) return r;
    }
    while ((r = hwvideo_send_eos(d)) == HWVIDEO_AGAIN && spins++ < 10000) hv_take(d, half);
    while ((r = hv_take(d, half)) == HWVIDEO_AGAIN && spins++ < 10000) {}
    return r;
}


/* ---- (hwvideo 0.14) a fake RISC3D as V3DRender's on the Pi 4 (NV12 presents only) and a screen, through swi_hook ---- */
static struct { int opened, presents, imports, releases, live, iflags, fmt, p1, p2, pitch, pitch2, n; } v3d;
static uint32_t v3d_screen[64 * 64];
static int v3d_hook(int n, _kernel_swi_regs *r, _kernel_oserror **e)
{
    uint32_t *b = (uint32_t *)(uintptr_t)r->r[1];
    *e = NULL;
    switch (n) {
    case 0x31: {                              /* OS_ReadVduVariables: 64x64 at 32bpp */
        const int *in = (const int *)(uintptr_t)r->r[0];
        int *out = (int *)(uintptr_t)r->r[1];
        for (; *in != -1; in++, out++)
            *out = *in == 0 ? 0 : *in == 6 ? 256 : *in == 9 ? 5 : *in == 11 || *in == 12 ? 63 : *in == 148 ? (int)(uintptr_t)v3d_screen : -1;
        return 1;
    }
    case 0x5AF82: v3d.opened = 1; r->r[0] = 9; return 1;
    case 0x5AF83: v3d.opened = 0; return 1;
    case 0x5AF8E: memset(b, 0, (size_t)r->r[2]); b[0] = 44; b[2] = 64; b[3] = 2 | 4 | 16 | 64; b[8] = 4 | 8 | 64; b[9] = 256; r->r[0] = 0; r->r[2] = 44; return 1;
    case 0x5AF8C: v3d.imports++; v3d.live++; v3d.iflags = (int)r->r[3]; r->r[0] = 0; r->r[1] = v3d.imports; r->r[2] = 0; return 1;
    case 0x5AF8F: v3d.releases++; v3d.live--; r->r[0] = 0; return 1;
    case 0x5AF8D: r->r[0] = 0; return 1;
    case 0x5AF8A:
        v3d.presents++; v3d.fmt = (int)b[2]; v3d.pitch = (int)b[4]; v3d.pitch2 = (int)b[14]; v3d.p1 = (int)b[16]; v3d.p2 = (int)b[17]; v3d.n = (int)b[10];
        b[15] = (uint32_t)v3d.presents; r->r[0] = 0; return 1;
    }
    return 0;
}

static void decoding(void)
{
    hwvideo_config c;
    hwvideo *d = NULL;
    hwvideo_stats s;
    int r;
    /* a whole decode on the VideoCore, through hwvideo */
    cfg(&c, HWVIDEO_H264, W, H, 8);
    logbuf[0] = 0;
    reset_fake(); mp4_mode = 1;
    setup_planes(0, 0);
    ngot = wrong_pics = 0;
    r = hwvideo_open(&d, &c);
    CHECK(r == HWVIDEO_OK && d && strstr(logbuf, "hwvideo 0.19: vcdec"), "open: %d %s", r, hwvideo_open_error());
    if (!d) return;
    r = hv_feed(d, 1);
    hwvideo_get_stats(d, &s);
    CHECK(r == HWVIDEO_EOF && got_is(0, 12) && !wrong_pics && s.frames_in == 12 && s.frames_out == 12 && !s.dropped &&
          s.backend == HWVIDEO_BACKEND_VCDEC, "decode: %d, %d frames (%d wrong), in %u out %u", r, ngot, wrong_pics,
          (unsigned)s.frames_in, (unsigned)s.frames_out);
    /* a picture decoder's calls refused on a stream decoder, and the other way */
    CHECK(hwvideo_hevcdec(d) == NULL, "no hevcdec in vcdec");
    hwvideo_close(d);
    mp4_mode = 0;
    cleaned("hwvideo decode");

    /* late frames dropped: everything before picture 5 decoded but not given */
    reset_fake(); mp4_mode = 1;
    ngot = wrong_pics = 0;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_OK, "open 2");
    hwvideo_drop_before(d, 5 * 40000);
    r = hv_feed(d, 0);
    hwvideo_get_stats(d, &s);
    CHECK(r == HWVIDEO_EOF && got_is(5, 7) && s.dropped == 5 && !wrong_pics, "drop_before: %d frames from %d, %u dropped", ngot,
          ngot ? got[0] : -1, (unsigned)s.dropped);
    hwvideo_close(d);
    mp4_mode = 0;
    cleaned("hwvideo drop_before");

    /* (0.10) on an MWC worker, through vcdec: refused by vcdec (one MWC_CurrentCore a call, not two); a frame
       released there given back at the next call on core 0 */
    reset_fake(); mp4_mode = 1;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_OK, "open (MWC)");
    {
        hwvideo_frame *f = NULL, *f2 = NULL;
        int k = 0, spins = 0, asks;
        while (!f && spins++ < 1000) {
            if (k < 12 && hwvideo_send(d, aubuf, make_au(k, 100), (int64_t)mp4_pts[k] * 40000, (int64_t)k * 40000,
                                       k % 6 == 0 ? HWVIDEO_KEYFRAME : 0) == HWVIDEO_OK) k++;
            hwvideo_receive(d, &f);
        }
        CHECK(f != NULL, "MWC: a frame on core 0");
        fake_worker = 1;
        asks = fake_mwc_asks;
        CHECK(hwvideo_receive(d, &f2) == HWVIDEO_EINVAL && !f2 && strstr(hwvideo_error(d), "core 0") && fake_mwc_asks == asks + 1,
              "MWC: receive on a worker: %s (asked %d times)", hwvideo_error(d), fake_mwc_asks - asks);
        hwvideo_frame_release(f);
        fake_worker = 0;
        hwvideo_get_stats(d, &s);
        asks = fake_mwc_asks;
        CHECK(hwvideo_send(d, aubuf, make_au(k, 100), (int64_t)mp4_pts[k] * 40000, (int64_t)k * 40000, 0) != HWVIDEO_EINVAL,
              "MWC: send on core 0: %s", hwvideo_error(d));
        CHECK(fake_mwc_asks > asks + 1, "MWC: the release left by a worker not done at core 0's next call");
        asks = fake_mwc_asks;
        hwvideo_receive(d, &f2);
        CHECK(fake_mwc_asks == asks + 1, "MWC: a receive on core 0 asked %d times", fake_mwc_asks - asks);
        hwvideo_frame_release(f2);
    }
    hwvideo_close(d);
    mp4_mode = 0;
    cleaned("hwvideo on an MWC worker");

    /* frames held past close are still readable and given back after it */
    reset_fake(); mp4_mode = 1;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_OK, "open 3");
    {
        hwvideo_frame *f = NULL;
        int k = 0, spins = 0;
        while (!f && spins++ < 1000) {
            if (k < 12 && hwvideo_send(d, aubuf, make_au(k, 100), (int64_t)mp4_pts[k] * 40000, (int64_t)k * 40000,
                                       k % 6 == 0 ? HWVIDEO_KEYFRAME : 0) == HWVIDEO_OK) k++;
            hwvideo_receive(d, &f);
        }
        hwvideo_close_all();                 /* (as at exit) */
        CHECK(f && hwvideo_frame_to_i420(f, planes, strides) == HWVIDEO_OK && picture_right(mp4_val(0)), "held past close");
        {   /* (0.11) a vcdec frame's buffer: its pool, I420, the planes inside it (held past close too) */
            hwvideo_buffer hb;
            const uint8_t *pp[3]; int ps[3];
            CHECK(f && hwvideo_frame_buffer(f, &hb) == HWVIDEO_OK && hwvideo_frame_planes(f, pp, ps) == HWVIDEO_OK && hb.layout == HWVIDEO_LAYOUT_I420 &&
                  !((uintptr_t)hb.base & 4095) && !(hb.size & 4095) && hb.phys && hb.id && pp[0] == (const uint8_t *)hb.base + hb.offset[0] &&
                  pp[1] == (const uint8_t *)hb.base + hb.offset[1] && pp[2] == (const uint8_t *)hb.base + hb.offset[2] &&
                  hb.stride[0] == ps[0] && hb.stride[2] == ps[2] && hb.offset[2] + (uint32_t)hb.stride[2] * (H / 2) <= hb.size,
                  "(0.11) a vcdec frame's buffer: layout %d base %p size %u phys &%X id %u", f ? hb.layout : 0, f ? hb.base : NULL,
                  f ? (unsigned)hb.size : 0u, f ? (unsigned)hb.phys : 0u, f ? (unsigned)hb.id : 0u);
            if (f) {   /* (0.14) I420 on the Pi: the GPU (V3DRender) shows NV12 only, there's no IPU2: the ARM, said why */
                hwvideo_rect rc = { 0, 0, 64, 32, 0, 0 };
                memset(&v3d, 0, sizeof v3d);
                swi_hook = v3d_hook;
                CHECK(hwvideo_frame_show(f, &rc, 1, 64, 32, 0) == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_CPU && !v3d.presents &&
                      strstr(hwvideo_show_why(), "doesn't show I420"), "I420 on the Pi: way %s why '%s'", hwvideo_show_way_name(hwvideo_show_way()),
                      hwvideo_show_why());
                hwvideo_close_all();
                swi_hook = NULL;
            }
        }
        hwvideo_frame_release(f);
    }
    mp4_mode = 0;
    cleaned("hwvideo held past close");

    /* (0.11) NV12 frames asked for: the VideoCore's, two planes; converted to I420 right; the buffer says so */
    reset_fake(); mp4_mode = 1;
    c.layout = HWVIDEO_LAYOUT_NV12;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_OK && out_nv12, "open, NV12: the VideoCore asked for NV12 (%d)", out_nv12);
    c.layout = 0;
    if (d) {
        hwvideo_frame *f = NULL;
        hwvideo_frame_info in;
        hwvideo_caps k;
        int kk = 0, spins = 0;
        while (!f && spins++ < 1000) {
            if (kk < 12 && hwvideo_send(d, aubuf, make_au(kk, 100), (int64_t)mp4_pts[kk] * 40000, (int64_t)kk * 40000,
                                        kk % 6 == 0 ? HWVIDEO_KEYFRAME : 0) == HWVIDEO_OK) kk++;
            hwvideo_receive(d, &f);
        }
        hwvideo_get_caps(d, &k);
        CHECK(k.features & HWVIDEO_FEAT_NV12, "vcdec without HWVIDEO_FEAT_NV12");
        if (f) {
            hwvideo_buffer hb;
            const uint8_t *pp[3]; int ps[3];
            hwvideo_frame_info_get(f, &in);
            CHECK(in.layout == HWVIDEO_LAYOUT_NV12 && hwvideo_frame_planes(f, pp, ps) == HWVIDEO_UNSUPPORTED,
                  "NV12 frame: layout %d", in.layout);
            CHECK(hwvideo_frame_to_i420(f, planes, strides) == HWVIDEO_OK && picture_right(mp4_val(0)), "NV12 frame to I420");
            CHECK(hwvideo_frame_buffer(f, &hb) == HWVIDEO_OK && hb.layout == HWVIDEO_LAYOUT_NV12 && hb.offset[0] == 0 &&
                  hb.stride[0] >= W && hb.offset[1] >= (uint32_t)hb.stride[0] * H && hb.stride[1] == hb.stride[0] && !hb.offset[2] &&
                  !hb.stride[2] && ((const uint8_t *)hb.base)[hb.offset[1]] == (uint8_t)(mp4_val(0) + 1) &&
                  ((const uint8_t *)hb.base)[hb.offset[1] + 1] == (uint8_t)(mp4_val(0) + 2),
                  "NV12 frame's buffer: layout %d, Y +%u/%d, UV +%u/%d", hb.layout, (unsigned)hb.offset[0], hb.stride[0],
                  (unsigned)hb.offset[1], hb.stride[1]);
            {   /* (0.14) shown by the Pi's GPU (a fake V3DRender: NV12 only): the held picture's pool imported (cacheable:
                   no CPU writes), presented as NV12 with its UV plane */
                hwvideo_rect rc = { 0, 0, 64, 32, 0, 0 };
                memset(&v3d, 0, sizeof v3d);
                swi_hook = v3d_hook;
                CHECK(hwvideo_frame_show(f, &rc, 1, 64, 32, 0) == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_CPU && !v3d.presents &&
                      strstr(hwvideo_show_why(), "multiple of 16"), "NV12 70 wide on the Pi: way %s why '%s'", hwvideo_show_way_name(hwvideo_show_way()),
                      hwvideo_show_why());
                setenv("ReelHWAccel$GPUAnyWidth", "1", 1);
                CHECK(hwvideo_frame_show(f, &rc, 1, 64, 32, 0) == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_GPU && v3d.fmt == 0x3231564E &&
                      v3d.p1 == (int)hb.offset[1] && v3d.p2 == 0 && v3d.pitch == hb.stride[0] && v3d.pitch2 == hb.stride[1] && v3d.iflags == 2 &&
                      v3d.imports == 1 && hwvideo_show_done(f), "the Pi's GPU: way %s (%s), format &%X, UV +%d/%d, import flags %d",
                      hwvideo_show_way_name(hwvideo_show_way()), hwvideo_show_why(), (unsigned)v3d.fmt, v3d.p1, v3d.pitch2, v3d.iflags);
            }
            unsetenv("ReelHWAccel$GPUAnyWidth");
            hwvideo_frame_release(f);
        } else CHECK(0, "NV12: no frame");
        hwvideo_close(d);
        CHECK(v3d.live == 0 && v3d.releases == v3d.imports, "the Pi's GPU: %d imports still live after the decoder closed", v3d.live);
        hwvideo_close_all();
        CHECK(!v3d.opened, "the Pi's GPU: RISC3D not closed");
        swi_hook = NULL;
    }
    mp4_mode = 0;
    cleaned("hwvideo NV12");

    /* no VCHIQ: open says why */
    fake_no_vchiq = 1;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_UNSUPPORTED && !d && strstr(hwvideo_open_error(), "no VCHIQ"), "open, not a Pi: %s",
          hwvideo_open_error());
    fake_no_vchiq = 0;
}

static void hevc_frames(void)
{
    hwvideo_config c;
    hwvideo *d = NULL;
    hwvideo_frame *f;
    hevcdec_frame hf;
    hwvideo_frame_info in;
    hwvideo_stats s;
    uint8_t *p[3] = { pic_mem, pic_mem, pic_mem };
    uint16_t *p16[3] = { (uint16_t *)pic_mem, (uint16_t *)pic_mem, (uint16_t *)pic_mem };
    int st[3] = { 64, 32, 32 };
    reset_fake();
    cfg(&c, HWVIDEO_HEVC, 3840, 2160, 10);
    {   /* (0.5.3) RISC OS on Linux: no VCHIQ, but Linux's rpivid through hevcdec: HEVC offered; H.264 still refused */
        hwvideo_caps kk;
        hwvideo_config h;
        fake_no_vchiq = 1; fake_lsys = 1;
        CHECK(hwvideo_probe(&c, &kk) == HWVIDEO_OK && kk.backend == HWVIDEO_BACKEND_HEVCDEC, "ROL: HEVC offered (%s)",
              kk.why_not ? kk.why_not : "");
        cfg(&h, HWVIDEO_H264, 1920, 1080, 8);
        CHECK(hwvideo_probe(&h, &kk) == HWVIDEO_UNSUPPORTED && strstr(kk.why_not, "vcdec: no VCHIQ"), "ROL: H.264 not (%s)", kk.why_not);
        fake_lsys = 0;
        CHECK(hwvideo_probe(&c, &kk) == HWVIDEO_UNSUPPORTED && strstr(kk.why_not, "hevcdec: neither a Pi's VCHIQ module nor RISC OS on Linux"),
              "neither: %s", kk.why_not);
        fake_no_vchiq = 0;
    }
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_OK && d && hwvideo_hevcdec(d) == &the_hd && hd_depth == 10, "HEVC open (%d-bit)", hd_depth);
    if (!d) return;
    CHECK(hwvideo_send(d, aubuf, 10, 0, 0, 0) == HWVIDEO_EINVAL && strstr(hwvideo_error(d), "picture decoder"), "send to HEVC");
    memset(&hf, 0, sizeof hf);
    f = hwvideo_frame_from_hevcdec(&hf, 4, 2, 3840, 2160, 10, 1234, HWVIDEO_FRAME_KEYFRAME);
    hwvideo_frame_info_get(f, &in);
    CHECK(in.width == 3840 && in.layout == HWVIDEO_LAYOUT_SAND30 && in.pts == 1234 && in.bit_depth == 10, "HEVC frame info");
    /* not decoded yet: not done, not prepared; converted on the decoder's thread */
    CHECK(hwvideo_frame_done(f) == 0 && hwvideo_frame_prepare(f) == 0, "not done");
    CHECK(hwvideo_frame_to_i420(f, p, st) == HWVIDEO_OK && hf.i420 == 1 && hf.x == 4 && hf.y == 2 && hf.w == 3840 && hf.h == 2160,
          "converted unprepared (window %d,%d %dx%d)", hf.x, hf.y, hf.w, hf.h);
    /* decoded, prepared: the conversions that may run on another core */
    hf.done = 1;
    CHECK(hwvideo_frame_done(f) == 1 && hwvideo_frame_prepare(f) == 1 && hwvideo_frame_prepare(f) == 1 && hf.prepared_by_dec == 1,
          "prepared once (%d)", hf.prepared_by_dec);
    CHECK(hwvideo_frame_to_i420(f, p, st) == HWVIDEO_OK && hf.i420_only == 1 &&
          hwvideo_frame_to_i420_half(f, p, st) == HWVIDEO_OK && hf.half_only == 1 && hf.w == 1920 && hf.h == 1080 &&
          hwvideo_frame_to_i420_16(f, p16, st) == HWVIDEO_OK && hf.i16_only == 1, "prepared conversions");
    {   /* (0.11) its buffer: SAND30 (10-bit), the columns, the window */
        hwvideo_buffer hb;
        CHECK(hwvideo_frame_buffer(f, &hb) == HWVIDEO_OK && hb.layout == HWVIDEO_LAYOUT_SAND30 && hb.base == (void *)0x20400000 &&
              hb.size == 0x300000 && hb.phys == 0x08000000 && hb.id == 77 && hb.cached && hb.offset[0] == 0 &&
              hb.offset[1] == 1088 * 128 && hb.stride[0] == 1632 * 128 && hb.stride[1] == hb.stride[0] && hb.x == 4 && hb.y == 2,
              "(0.11) an HEVC frame's buffer: layout %d, stride %d, UV +%u, window %d,%d", hb.layout, hb.stride[0], (unsigned)hb.offset[1],
              hb.x, hb.y);
    }
    hwvideo_frame_release(f);
    /* halving needs x a multiple of 4; 16-bit needs 10-bit */
    f = hwvideo_frame_from_hevcdec(&hf, 2, 0, 1920, 1080, 8, 0, 0);
    CHECK(hwvideo_frame_to_i420_half(f, p, st) == HWVIDEO_UNSUPPORTED && hwvideo_frame_to_i420_16(f, p16, st) == HWVIDEO_UNSUPPORTED,
          "half at x 2, 16-bit from 8");
    hwvideo_frame_release(f);
    hwvideo_get_stats(d, &s);
    CHECK(s.cs_wait == 7 && s.backend == HWVIDEO_BACKEND_HEVCDEC, "HEVC stats");
    hwvideo_close(d);
    CHECK(hd_closed == 1, "hevcdec closed");
    /* the block refusing: open says why */
    hd_refuse = 1;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_open_error(), "hevcdec: no HEVC block"), "refused: %s",
          hwvideo_open_error());
    hd_refuse = 0;
}

/* the halving (vcdec frames are flat in the fake, so checked here): odd
   sizes clamped at the edge, means rounded */
void half_plane(uint8_t *dst, int ds, const uint8_t *src, int ss, int sw, int sh, int ow, int oh);
static void halving(void)
{
    uint8_t src[5 * 3], dst[6] = { 0 };
    int ok;
    for (int i = 0; i < 15; i++) src[i] = (uint8_t)(i * 17 + 1);   /* 5 x 3: rows 1,18,35,52,69 / 86.. / 171.. */
    half_plane(dst, 2, src, 5, 5, 3, 2, 1);
    ok = dst[0] == (1 + 18 + 86 + 103 + 2) / 4 && dst[1] == (35 + 52 + 120 + 137 + 2) / 4;
    CHECK(ok, "halved %u %u", dst[0], dst[1]);
    half_plane(dst, 3, src, 5, 5, 3, 3, 2);   /* (the last column and row clamped) */
    CHECK(dst[2] == (69 + 69 + 154 + 154 + 2) / 4 && dst[3] == (171 + 188 + 171 + 188 + 2) / 4, "clamped %u %u", dst[2], dst[3]);
}

int main(void)
{
    halving();
    choosing();
    decoding();
    hevc_frames();
    printf("hwvideo_test: %s (%d failures)\n", fails ? "FAILED" : "all passed", fails);
    return fails != 0;
}
