/*
 * hwvideo.c - one interface for RISC OS's hardware video decoders
 * (hwvideo.h, docs/HWVIDEO.md). The backends' own libraries do the work:
 * vcdec (the VideoCore, H.264) and hevcdec (the Pi 4's HEVC block); coda
 * (the i.MX6's VPU) and (0.6) v4l2 (RISC OS on Linux: Linux's decoders)
 * are here.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "hwvideo.h"
#include "../vcdec/vcdec.h"
#include "../common/core0.h"
#include "coda.h"
#include "v4l2dec.h"
#include "ipu.h"
#include "show.h"
#ifndef HWVIDEO_NO_HEVC
#include "../hevcdec/hwhevcdec.h"
#include "../hevcdec/hevcdec_lsys.h"
#else                                   /* (built without the HEVC block: H.264 only, no libhevcdec needed;
                                           every hevcdec call refuses) */
typedef struct hevcdec hevcdec;
typedef struct hevcdec_frame hevcdec_frame;
typedef struct { int width, height, bit_depth, pipelined; void (*log)(void *, const char *); void *log_handle; } hevcdec_config;
typedef struct { unsigned waits, cs_wait; } hevcdec_stats;
#define HEVCDEC_OK 0
#define HEVCDEC_UNSUPPORTED -2
static void hevcdec_config_init(hevcdec_config *c) { memset(c, 0, sizeof *c); }
static int hevcdec_open(hevcdec **d, const hevcdec_config *c) { (void)d; (void)c; return HEVCDEC_UNSUPPORTED; }
static const char *hevcdec_open_error(void) { return "not in this build (H.264 only)"; }
typedef struct { void *base; uint32_t size, phys, id; int cached; uint32_t col_stride, c_off; int ten; } hevcdec_buffer;
static int hevcdec_frame_buffer(const hevcdec_frame *f, hevcdec_buffer *b) { (void)f; (void)b; return HEVCDEC_UNSUPPORTED; }
static void hevcdec_close(hevcdec *d) { (void)d; }
static void hevcdec_no_log(hevcdec *d) { (void)d; }
static const char *hevcdec_error(const hevcdec *d) { (void)d; return ""; }
static void hevcdec_get_stats(const hevcdec *d, hevcdec_stats *s) { (void)d; memset(s, 0, sizeof *s); }
static hevcdec *hevcdec_frame_decoder(const hevcdec_frame *f) { (void)f; return NULL; }
static int hevcdec_frame_done(hevcdec *d, const hevcdec_frame *f) { (void)d; (void)f; return 1; }
static int hevcdec_frame_prepare(hevcdec *d, const hevcdec_frame *f) { (void)d; (void)f; return -1; }
#define NO_HEVC_CONV(name, T) static int name(hevcdec *d, const hevcdec_frame *f, T *const p[3], const int s[3], int x, int y, int w, \
    int h) { (void)d; (void)f; (void)p; (void)s; (void)x; (void)y; (void)w; (void)h; return HEVCDEC_UNSUPPORTED; }
#define NO_HEVC_ONLY(name, T) static int name(const hevcdec_frame *f, T *const p[3], const int s[3], int x, int y, int w, int h) \
    { (void)f; (void)p; (void)s; (void)x; (void)y; (void)w; (void)h; return HEVCDEC_UNSUPPORTED; }
NO_HEVC_CONV(hevcdec_frame_to_i420, uint8_t)
NO_HEVC_CONV(hevcdec_frame_to_i420_half, uint8_t)
NO_HEVC_CONV(hevcdec_frame_to_i420_16, uint16_t)
NO_HEVC_ONLY(hevcdec_frame_to_i420_only, uint8_t)
NO_HEVC_ONLY(hevcdec_frame_to_i420_half_only, uint8_t)
NO_HEVC_ONLY(hevcdec_frame_to_i420_16_only, uint16_t)
#endif

#ifdef HWVIDEO_HOST
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r);   /* the host tests' fake RISC OS */
static _kernel_oserror *hv_swi(int n, _kernel_swi_regs *r) { return probe_swi(n, r); }
#else
static _kernel_oserror *hv_swi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }
#endif

#define OS_Module 0x1E
#define OS_ReadMonotonicTime 0x42

struct hwvideo {
    hwvideo_config c;
    hwvideo_caps caps;
    vcdec *vc;
    coda *cd;
    v4l2dec *v4;                        /* (0.6) */
    hevcdec *hd;
    int64_t drop_pts;               /* (vcdec) frames before this are released, not given */
    int behind;                     /* (0.4.2) the last picture was dropped as late: catching up */
    hwvideo_stats st;
    char err[256];
    hwvideo *next;                  /* the open decoders (hwvideo_close_all) */
};

struct hwvideo_frame {
    int backend;
    hwvideo_frame_info info;
    /* vcdec: the held picture; coda: its decoder and buffer */
    vcdec_hold *hold;
    coda *cd;
    int cbuf;
    uint32_t phys[3];                   /* (0.7) coda: the planes' physical addresses */
    hwvideo_frame *live_next;           /* (0.7) coda's frames given out and not yet released (hwvideo_frame_find) */
    hwvideo_buffer buf;                 /* (0.9) coda: the whole picture buffer the frame is in */
    v4l2set *vset;                      /* (0.6) v4l2: its set of pictures, and which */
    int vidx;
    uint8_t *p[3];
    int s[3];
    /* hevcdec: the frame (its owner's) and window */
    hevcdec_frame *hf;
    int x, y, prepared;
    hwv_show_state show;                /* (0.13) hwvideo_frame_show's */
};

static hwvideo *open_list;
static char open_err[512];

/* (0.10) core 0 only (common/core0.h): 1 on an MWC worker, with why in err; on core 0, what a worker deferred
   (frames released, decoders closed) is done first */
static core0_job *deferred;
static int exit_set;
static int not_core0(char *err, size_t n) { return core0_refuse(hv_swi, &deferred, err, n); }
int hwv_not_core0(char *err, size_t n) { return not_core0(err, n); }
static hwvideo_frame *live_coda;                /* (0.7) frames given out and not released (hwvideo_frame_find): coda's,
                                                   and (0.11) vcdec's */
static void rgb_tick(void);                     /* (0.7.1) */
/* (0.18) from calls that wait for something else (a picture shown): a VPU run that has ended seen, and the next started,
   unless the VPU's interrupt sees to it. On a worker, nothing: the VPU is core 0's */
void hwv_tick(void) { if (live_coda && live_coda->cd && !core0_on_worker(hv_swi)) coda_tick(); }
static hwvideo_frame *spare_frame;              /* (0.15) hwvideo_receive's, kept from an empty poll */
static void frame_release_(hwvideo_frame *f);   /* (0.10) on core 0 */

void hwvideo_config_init(hwvideo_config *c)
{
    memset(c, 0, sizeof *c);
    c->bit_depth = 8;
}

/* ---- the backends ---- */

typedef struct {
    int backend, codec, kind, max_w, max_h, depth10;
    unsigned features;
    const char *name;
} backend_t;

static const backend_t backends[] = {
    /* (0.6) RISC OS on Linux: whatever stateful decoder Linux has (first: ROL has a VCHIQ stand-in too, but
       vcdec's physical addresses and shared memory mean nothing in a Linux process) */
    { HWVIDEO_BACKEND_V4L2, HWVIDEO_H264, HWVIDEO_KIND_STREAM, 4096, 2304, 0,
      HWVIDEO_FEAT_DROP_BEFORE | HWVIDEO_FEAT_HALF | HWVIDEO_FEAT_DIRECT, "v4l2" },
    /* H.264: the VideoCore, then the i.MX6's VPU */
    { HWVIDEO_BACKEND_VCDEC, HWVIDEO_H264, HWVIDEO_KIND_STREAM, 1920, 1088, 0,
      HWVIDEO_FEAT_DROP_BEFORE | HWVIDEO_FEAT_HALF | HWVIDEO_FEAT_DIRECT | HWVIDEO_FEAT_NV12, "vcdec" },
    { HWVIDEO_BACKEND_CODA, HWVIDEO_H264, HWVIDEO_KIND_STREAM, 1920, 1088, 0,
      HWVIDEO_FEAT_DROP_BEFORE | HWVIDEO_FEAT_HALF | HWVIDEO_FEAT_SKIP_NONREF | HWVIDEO_FEAT_RGB, "coda" },
    /* HEVC: the Pi 4's block (or Linux's rpivid under RISC OS on Linux) */
    { HWVIDEO_BACKEND_HEVCDEC, HWVIDEO_HEVC, HWVIDEO_KIND_PICTURE, 4096, 2304, 1,
      HWVIDEO_FEAT_HALF | HWVIDEO_FEAT_10BIT | HWVIDEO_FEAT_OTHER_CORES | HWVIDEO_FEAT_PREALLOC, "hevcdec" },
    /* (0.6) HEVC on RISC OS on Linux without rpivid: a stateful decoder (a stream, as H.264's) */
    { HWVIDEO_BACKEND_V4L2, HWVIDEO_HEVC, HWVIDEO_KIND_STREAM, 4096, 2304, 0,
      HWVIDEO_FEAT_DROP_BEFORE | HWVIDEO_FEAT_HALF | HWVIDEO_FEAT_DIRECT, "v4l2" },
};
#define NBACKENDS (int)(sizeof backends / sizeof backends[0])

static int module_present(const char *name)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 18; r.r[1] = (long)(uintptr_t)name;
    return hv_swi(OS_Module, &r) == NULL;
}

/* NULL if b could do this here (a cheap look: its open can still refuse), else why not */
static const char *backend_why_not(const backend_t *b, const hwvideo_config *c)
{
    if (b->codec != c->codec) return "not this codec";
    if (c->width > b->max_w || c->height > b->max_h) return "too big";
    if (c->bit_depth > 8 && !b->depth10) return "not 10-bit";
    if (c->features & ~b->features) return "a feature asked for it hasn't";
    switch (b->backend) {
    case HWVIDEO_BACKEND_HEVCDEC:
#ifdef HWVIDEO_NO_HEVC
        return "not in this build (H.264 only)";
#else
        /* (a Pi: the HEVC block, through RISC OS's VCHIQ; or (0.5.3) RISC OS on Linux: Linux's rpivid, which
           hevcdec drives itself; either is checked properly at open) */
        return module_present("VCHIQ") || hevcdec_lsys_available() ? NULL : "neither a Pi's VCHIQ module nor RISC OS on Linux";
#endif
    case HWVIDEO_BACKEND_VCDEC:
        /* (a Pi: the VideoCore's VCHIQ; the HEVC block itself is checked at open) */
        return module_present("VCHIQ") ? NULL : "no VCHIQ module (not a Pi)";
    case HWVIDEO_BACKEND_CODA:
        return coda_why_not();
    case HWVIDEO_BACKEND_V4L2:
        return v4l2dec_why_not(c->codec);
    }
    return "unknown";
}

static int backend_by_name(const char *n)
{
    for (int i = 0; n && i < NBACKENDS; i++) if (!strcmp(n, backends[i].name)) return backends[i].backend;
    return -1;
}

/* the backend wanted: the config's, else ReelHWAccel$Backend's, else 0 (any) */
static int wanted_backend(const hwvideo_config *c)
{
    const char *v;
    if (c->backend) return c->backend;
    v = getenv("ReelHWAccel$Backend");
    if (v && *v) return backend_by_name(v);
    return 0;
}

static void fill_caps(const backend_t *b, hwvideo_caps *caps)
{
    memset(caps, 0, sizeof *caps);
    caps->backend = b->backend;
    caps->name = b->name;
    caps->kind = b->kind;
    caps->max_width = b->max_w;
    caps->max_height = b->max_h;
    caps->features = b->features;
}

static int choose(const hwvideo_config *c, int from, hwvideo_caps *caps, char *why, size_t whylen)
{
    int want = wanted_backend(c), n = 0;
    why[0] = 0;
    if (want < 0) { snprintf(why, whylen, "ReelHWAccel$Backend names no backend"); return -1; }
    for (int i = from; i < NBACKENDS; i++) {
        const char *no;
        if (want && backends[i].backend != want) continue;
        if (backends[i].codec != c->codec) continue;
        if ((no = backend_why_not(&backends[i], c)) == NULL) { fill_caps(&backends[i], caps); return i; }
        n += snprintf(why + n, whylen - (size_t)n, "%s%s: %s", n ? "; " : "", backends[i].name, no);
        if ((size_t)n >= whylen) n = (int)whylen - 1;
    }
    if (!why[0]) snprintf(why, whylen, "no backend for this codec");
    return -1;
}

int hwvideo_probe(const hwvideo_config *c, hwvideo_caps *caps)
{
    static char why[512];
    if (not_core0(NULL, 0)) { memset(caps, 0, sizeof *caps); snprintf(open_err, sizeof open_err, "%s", CORE0_WHY); return HWVIDEO_EINVAL; }
    if (choose(c, 0, caps, why, sizeof why) >= 0) return HWVIDEO_OK;
    memset(caps, 0, sizeof *caps);
    caps->why_not = why;
    return HWVIDEO_UNSUPPORTED;
}

/* ---- open and close ---- */

static int open_backend(hwvideo *d, const backend_t *b, char *why, size_t whylen)
{
    switch (b->backend) {
    case HWVIDEO_BACKEND_VCDEC: {
        vcdec_config vc;
        int r;
        vcdec_config_init(&vc);
        vc.width = d->c.width; vc.height = d->c.height;
        vc.out_buffers = d->c.out_buffers;
        vc.log = d->c.log; vc.log_handle = d->c.log_handle;
        if (d->c.layout == HWVIDEO_LAYOUT_NV12) vc.flags |= VCDEC_OUT_NV12;   /* (0.11) */
        if ((r = vcdec_open(&d->vc, &vc)) != VCDEC_OK) {
            snprintf(why, whylen, "vcdec: %s", vcdec_open_error());
            return r == VCDEC_UNSUPPORTED ? HWVIDEO_UNSUPPORTED : HWVIDEO_ERROR;
        }
        return HWVIDEO_OK;
    }
    case HWVIDEO_BACKEND_CODA: {
        int r = coda_open(&d->cd, d->c.width, d->c.height, d->c.out_buffers ? d->c.out_buffers : 6, d->c.log, d->c.log_handle,
                          why, whylen);
        if (r != HWVIDEO_OK) {
            char t[300];
            snprintf(t, sizeof t, "coda: %s", why);
            snprintf(why, whylen, "%.250s", t);
        }
        return r;
    }
    case HWVIDEO_BACKEND_V4L2: {
        int r = v4l2dec_open(&d->v4, d->c.codec, d->c.width, d->c.height, d->c.out_buffers, d->c.log, d->c.log_handle, why, whylen);
        if (r != HWVIDEO_OK) {
            char t[300];
            snprintf(t, sizeof t, "v4l2: %s", why);
            snprintf(why, whylen, "%.250s", t);
        }
        return r;
    }
    case HWVIDEO_BACKEND_HEVCDEC: {
        hevcdec_config hc;
        int r;
        hevcdec_config_init(&hc);
        hc.width = d->c.width; hc.height = d->c.height;
        hc.bit_depth = d->c.bit_depth > 8 ? 10 : 8;
        hc.pipelined = 1;
        hc.log = d->c.log; hc.log_handle = d->c.log_handle;
        if ((r = hevcdec_open(&d->hd, &hc)) != HEVCDEC_OK) {
            snprintf(why, whylen, "hevcdec: %s", hevcdec_open_error());
            return r == HEVCDEC_UNSUPPORTED ? HWVIDEO_UNSUPPORTED : HWVIDEO_ERROR;
        }
        return HWVIDEO_OK;
    }
    }
    snprintf(why, whylen, "%s: not in this version", b->name);
    return HWVIDEO_UNSUPPORTED;
}

int hwvideo_open(hwvideo **out, const hwvideo_config *c)
{
    hwvideo *d;
    char why[256];
    int i = 0, n = 0, r = HWVIDEO_UNSUPPORTED;
    *out = NULL;
    open_err[0] = 0;
    if (not_core0(open_err, sizeof open_err)) return HWVIDEO_EINVAL;
    if (!c || (c->codec != HWVIDEO_H264 && c->codec != HWVIDEO_HEVC) || c->width <= 0 || c->height <= 0) {
        snprintf(open_err, sizeof open_err, "a codec and a size are needed");
        return HWVIDEO_EINVAL;
    }
    if (!(d = calloc(1, sizeof *d))) { snprintf(open_err, sizeof open_err, "out of memory"); return HWVIDEO_ERROR; }
    d->c = *c;
    if (!d->c.bit_depth) d->c.bit_depth = 8;
    d->drop_pts = HWVIDEO_NOPTS;
    /* each backend that could, in order, until one opens */
    while ((i = choose(&d->c, i, &d->caps, why, sizeof why)) >= 0) {
        if ((r = open_backend(d, &backends[i], why, sizeof why)) == HWVIDEO_OK) break;
        n += snprintf(open_err + n, sizeof open_err - (size_t)n, "%s%s", n ? "; " : "", why);
        if ((size_t)n >= sizeof open_err) n = (int)sizeof open_err - 1;
        i++;
    }
    if (r != HWVIDEO_OK) {
        if (!n) snprintf(open_err, sizeof open_err, "%s", why);
        free(d);
        return r == HWVIDEO_ERROR ? HWVIDEO_ERROR : HWVIDEO_UNSUPPORTED;
    }
    if (!exit_set) { exit_set = 1; atexit(hwvideo_close_all); }   /* (0.18) after the backends' own, so run before them:
                                                       what's open, and closes put off, done while they're still there */
    d->st.backend = d->caps.backend;
    d->next = open_list;
    open_list = d;
    if (d->c.log) {
        char t[160];
        if (d->v4) snprintf(t, sizeof t, "hwvideo %s: %s, %s", HWVIDEO_VERSION, d->caps.name, v4l2dec_device(d->v4));
        else snprintf(t, sizeof t, "hwvideo %s: %s", HWVIDEO_VERSION, d->caps.name);
        d->c.log(d->c.log_handle, t);
    }
    *out = d;
    return HWVIDEO_OK;
}

const char *hwvideo_open_error(void) { return open_err; }
void hwvideo_get_caps(const hwvideo *d, hwvideo_caps *caps) { *caps = d->caps; }

/* (0.18) nothing more logged through the program's handle: it may go before the decoder does */
static void no_log(hwvideo *d)
{
    __atomic_store_n(&d->c.log, NULL, __ATOMIC_RELAXED);
    vcdec_no_log(d->vc);
    coda_no_log(d->cd);
    v4l2dec_no_log(d->v4);
    if (d->hd) hevcdec_no_log(d->hd);
}

static void close_deferred(void *d) { hwvideo_close(d); }
void hwvideo_close(hwvideo *d)
{
    hwvideo **pp;
    if (!d) return;
    if (not_core0(NULL, 0)) {           /* (0.10) done on core 0; (0.18) without the log: the caller frees its handle once
                                           this returns, and core 0 may only come to it at exit (Strada's crash: the
                                           VPU left running, no use to anyone until a restart) */
        no_log(d);
        core0_defer(&deferred, close_deferred, d);
        return;
    }
    for (pp = &open_list; *pp; pp = &(*pp)->next) if (*pp == d) { *pp = d->next; break; }
    if (d->vc) vcdec_close(d->vc);      /* (frames still held stay readable: vcdec keeps them) */
    if (d->cd) coda_close(d->cd);       /* (and coda) */
    if (d->v4) v4l2dec_close(d->v4);    /* (and v4l2: the device kept until they're released) */
    if (d->hd) hevcdec_close(d->hd);
    free(d);
}

static void close_all_deferred(void *x) { (void)x; hwvideo_close_all(); }
void hwvideo_close_all(void)
{
    if (not_core0(NULL, 0)) { core0_defer(&deferred, close_all_deferred, NULL); return; }
    ipu_stop();                         /* (0.7) a conversion under way abandoned, IPU2 given up */
    hwv_show_shutdown();                /* (0.13) the GPU's imports let go, RISC3D closed */
    while (open_list) { no_log(open_list); hwvideo_close(open_list); }   /* (at exit the handles may have gone) */
    coda_release_kept();                /* (hwvideo 0.4) the VPU's firmware left running, and memory kept */
    free(spare_frame); spare_frame = NULL;
}

const char *hwvideo_error(const hwvideo *d)
{
    if (d->err[0]) return d->err;
    if (d->vc) return vcdec_error(d->vc);
    if (d->cd) return coda_error(d->cd);
    if (d->v4) return v4l2dec_error(d->v4);
    if (d->hd) return hevcdec_error(d->hd);
    return "";
}

void hwvideo_get_stats(const hwvideo *d, hwvideo_stats *s)
{
    *s = d->st;
    if (d->hd) {
        hevcdec_stats h;
        hevcdec_get_stats(d->hd, &h);
        s->waits = h.waits;
        s->cs_wait = h.cs_wait;
    }
    if (d->cd) s->skipped = coda_skipped(d->cd);
}

/* ---- stream decoders ---- */

static int not_stream(hwvideo *d)
{
    /* (0.10) One MWC_CurrentCore a call: vcdec checks for itself (and touches nothing before it), so hwvideo asks
       only for the other backends, or when there's work a worker left it to do */
    if (d->vc && !__atomic_load_n(&deferred, __ATOMIC_ACQUIRE)) d->err[0] = 0;   /* (vcdec_error says why, then) */
    else if (not_core0(d->err, sizeof d->err)) return 1;
    if (d->caps.kind == HWVIDEO_KIND_STREAM) return 0;
    snprintf(d->err, sizeof d->err, "%s is a picture decoder: pictures go through its own API", d->caps.name);
    return 1;
}

static int from_vcdec(int r) { return r; }   /* (the same numbers) */

int hwvideo_send(hwvideo *d, const void *data, size_t len, int64_t pts, int64_t dts, unsigned flags)
{
    int r;
    if (not_stream(d)) return HWVIDEO_EINVAL;
    rgb_tick();
    if (d->cd) r = coda_send(d->cd, data, len, pts, (flags & HWVIDEO_KEYFRAME) != 0);
    else if (d->v4) r = v4l2dec_send(d->v4, data, len, pts);
    else r = from_vcdec(vcdec_send(d->vc, data, len, pts, dts,
                              (flags & HWVIDEO_KEYFRAME ? VCDEC_KEYFRAME : 0) | (flags & HWVIDEO_DISCONTINUITY ? VCDEC_DISCONTINUITY : 0)));
    if (r == HWVIDEO_OK) d->st.frames_in++;
    return r;
}

int hwvideo_send_eos(hwvideo *d)
{
    if (not_stream(d)) return HWVIDEO_EINVAL;
    if (d->cd) return coda_send_eos(d->cd);
    if (d->v4) return v4l2dec_send_eos(d->v4);
    return from_vcdec(vcdec_send_eos(d->vc));
}

int hwvideo_flush(hwvideo *d)
{
    if (not_stream(d)) return HWVIDEO_EINVAL;
    d->drop_pts = HWVIDEO_NOPTS;
    d->behind = 0;
    if (d->cd) return coda_flush(d->cd);
    if (d->v4) return v4l2dec_flush(d->v4);
    return from_vcdec(vcdec_flush(d->vc));
}

int hwvideo_drop_before(hwvideo *d, int64_t pts)
{
    if (not_stream(d)) return HWVIDEO_EINVAL;
    d->drop_pts = pts;
    return HWVIDEO_OK;
}

/* (0.4.2) how long one receive may spend catching up on late pictures
   (coda): its runs one after another, as hwvideo 0.2's did; without it the
   VPU runs a picture a call, and a program calling at about the picture
   rate never catches up, so every picture stays late */
#define CATCH_UP_CS 20

int hwvideo_skip(hwvideo *d, int mode)
{
    if (not_stream(d) || mode < HWVIDEO_SKIP_NONE || mode > HWVIDEO_SKIP_NONKEY) return HWVIDEO_EINVAL;
    if (!d->cd) return mode == HWVIDEO_SKIP_NONE ? HWVIDEO_OK : HWVIDEO_UNSUPPORTED;
    coda_skip(d->cd, mode == HWVIDEO_SKIP_NONREF ? CODA_SKIP_NONREF : mode == HWVIDEO_SKIP_NONKEY ? CODA_SKIP_NONKEY : CODA_SKIP_NONE);
    return HWVIDEO_OK;
}

/* (0.15) one frame structure kept back from an empty poll, so a program polling (or catching up) doesn't make and free
   one each time */
static hwvideo_frame *frame_new(void)
{
    hwvideo_frame *f = spare_frame;
    if (!f) return calloc(1, sizeof *f);
    spare_frame = NULL;
    memset(f, 0, sizeof *f);
    return f;
}
static void frame_spare(hwvideo_frame *f) { if (spare_frame) free(f); else spare_frame = f; }

int hwvideo_receive(hwvideo *d, hwvideo_frame **out)
{
    uint32_t t0 = 0;
    int timed = 0;
    *out = NULL;
    if (not_stream(d)) return HWVIDEO_EINVAL;
    rgb_tick();
    for (;;) {
        hwvideo_frame *f = frame_new();
        vcdec_picture pic;
        int r, layout = HWVIDEO_LAYOUT_I420;
        if (!f) { snprintf(d->err, sizeof d->err, "out of memory"); return HWVIDEO_ERROR; }
        if (d->cd) {
            coda_picture cp;
            if ((r = coda_receive(d->cd, &cp)) == HWVIDEO_AGAIN && d->behind) {
                _kernel_swi_regs t;
                memset(&t, 0, sizeof t);
                hv_swi(OS_ReadMonotonicTime, &t);
                if (!timed) { t0 = (uint32_t)t.r[0]; timed = 1; }
                if ((uint32_t)t.r[0] - t0 < CATCH_UP_CS && coda_wait(d->cd, CATCH_UP_CS - ((uint32_t)t.r[0] - t0))) { frame_spare(f); continue; }
            }
            if (r != HWVIDEO_OK) { frame_spare(f); return r; }
            f->cd = d->cd; f->cbuf = cp.buf;
            for (int i = 0; i < 3; i++) f->phys[i] = cp.phys[i];
            for (int i = 0; i < 3; i++) { f->p[i] = (uint8_t *)cp.planes[i]; f->s[i] = cp.strides[i]; }
            f->buf.base = cp.buf_base; f->buf.size = cp.buf_size; f->buf.phys = cp.buf_phys; f->buf.id = cp.buf_gen;
            f->buf.cached = cp.buf_cached;
            for (int i = 0; i < 3; i++) { f->buf.offset[i] = (uint32_t)((const uint8_t *)cp.planes[i] - (const uint8_t *)cp.buf_base); f->buf.stride[i] = cp.strides[i]; }
            pic.width = cp.width; pic.height = cp.height; pic.pts = cp.pts;
            pic.flags = cp.keyframe ? VCDEC_PIC_KEYFRAME : 0;
            f->backend = HWVIDEO_BACKEND_CODA;
            f->live_next = live_coda; live_coda = f;
        } else if (d->v4) {
            v4l2dec_picture vp;
            if ((r = v4l2dec_receive(d->v4, &vp)) != HWVIDEO_OK) { frame_spare(f); return r; }
            f->vset = vp.set; f->vidx = vp.index;
            for (int i = 0; i < 3; i++) { f->p[i] = (uint8_t *)vp.planes[i]; f->s[i] = vp.strides[i]; }
            pic.width = vp.width; pic.height = vp.height; pic.pts = vp.pts;
            pic.flags = 0;
            layout = vp.layout;
            f->backend = HWVIDEO_BACKEND_V4L2;
        } else {
            r = vcdec_receive_hold(d->vc, &pic, f->p, f->s, &f->hold);
            if (r != VCDEC_OK) { frame_spare(f); return from_vcdec(r); }
            f->backend = HWVIDEO_BACKEND_VCDEC;
            if (pic.flags & VCDEC_PIC_NV12) layout = HWVIDEO_LAYOUT_NV12;   /* (0.11) */
            f->live_next = live_coda; live_coda = f;
        }
        f->info.width = pic.width;
        f->info.height = pic.height;
        f->info.pts = pic.pts;
        f->info.flags = pic.flags & VCDEC_PIC_KEYFRAME ? HWVIDEO_FRAME_KEYFRAME : 0;
        f->info.layout = layout;
        f->info.bit_depth = 8;
        if (d->drop_pts != HWVIDEO_NOPTS && pic.pts != VCDEC_NOPTS && pic.pts < d->drop_pts) {
            d->st.dropped++;            /* late: decoded, not given */
            d->behind = 1;
            frame_release_(f);          /* (checked on core 0 above) */
            continue;
        }
        d->behind = 0;
        d->st.frames_out++;
        *out = f;
        return HWVIDEO_OK;
    }
}

/* ---- picture decoders ---- */

hevcdec *hwvideo_hevcdec(hwvideo *d) { return d->hd; }

hwvideo_frame *hwvideo_frame_from_hevcdec(hevcdec_frame *hf, int x, int y, int w, int h, int bit_depth, int64_t pts,
                                          unsigned flags)
{
    hwvideo_frame *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->backend = HWVIDEO_BACKEND_HEVCDEC;
    f->hf = hf;
    f->x = x; f->y = y;
    f->info.width = w; f->info.height = h;
    f->info.pts = pts;
    f->info.flags = flags;
    f->info.bit_depth = bit_depth > 8 ? 10 : 8;
    f->info.layout = bit_depth > 8 ? HWVIDEO_LAYOUT_SAND30 : HWVIDEO_LAYOUT_SAND128;
    return f;
}

/* ---- frames ---- */

void hwvideo_frame_info_get(const hwvideo_frame *f, hwvideo_frame_info *info) { *info = f->info; }

int hwvideo_frame_planes(const hwvideo_frame *f, const uint8_t *planes[3], int strides[3])
{
    if ((!f->hold && !f->cd && !f->vset) || f->info.layout != HWVIDEO_LAYOUT_I420) return HWVIDEO_UNSUPPORTED;
    for (int i = 0; i < 3; i++) { planes[i] = f->p[i]; strides[i] = f->s[i]; }
    return HWVIDEO_OK;
}

int hwvideo_frame_done(hwvideo_frame *f)
{
    if (f->hf && not_core0(NULL, 0)) return HWVIDEO_EINVAL;
    if (f->hf) return hevcdec_frame_done(hevcdec_frame_decoder(f->hf), f->hf);
    return 1;                           /* (vcdec: a received picture is there) */
}

int hwvideo_frame_prepare(hwvideo_frame *f)
{
    int r;
    if (!f->hf) return 1;
    if (f->prepared) return 1;
    if (not_core0(NULL, 0)) return HWVIDEO_EINVAL;
    r = hevcdec_frame_prepare(hevcdec_frame_decoder(f->hf), f->hf);
    if (r == 1) f->prepared = 1;
    return r;
}

static void copy_plane(uint8_t *dst, int ds, const uint8_t *src, int ss, int w, int h)
{
    for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * ds, src + (size_t)y * ss, (size_t)w);
}

/* (0.6) the same, the source's samples step bytes apart (NV12's U or V: 2) */
static void half_plane_step(uint8_t *dst, int ds, const uint8_t *src, int ss, int step, int sw, int sh, int ow, int oh)
{
    for (int y = 0; y < oh; y++) {
        const uint8_t *r0 = src + (size_t)(2 * y < sh ? 2 * y : sh - 1) * ss;
        const uint8_t *r1 = src + (size_t)(2 * y + 1 < sh ? 2 * y + 1 : sh - 1) * ss;
        for (int x = 0; x < ow; x++) {
            int x0 = (2 * x < sw ? 2 * x : sw - 1) * step, x1 = (2 * x + 1 < sw ? 2 * x + 1 : sw - 1) * step;
            dst[(size_t)y * ds + x] = (uint8_t)((r0[x0] + r0[x1] + r1[x0] + r1[x1] + 2) >> 2);
        }
    }
}

/* (0.6) NV12's interleaved U and V, w x h pairs, apart */
static void split_uv(uint8_t *u, int us, uint8_t *v, int vs, const uint8_t *src, int ss, int w, int h)
{
    for (int y = 0; y < h; y++) {
        const uint8_t *s = src + (size_t)y * ss;
        uint8_t *du = u + (size_t)y * us, *dv = v + (size_t)y * vs;
        for (int x = 0; x < w; x++) { du[x] = s[2 * x]; dv[x] = s[2 * x + 1]; }
    }
}

/* 2x2 rounded means of a w x h plane into (w/2) x (h/2) (the last column
   and row taken twice when odd: the edge clamped, as hevcdec's halving) */
#ifndef HWVIDEO_HOST
static
#endif
void half_plane(uint8_t *dst, int ds, const uint8_t *src, int ss, int sw, int sh, int ow, int oh)
{
    half_plane_step(dst, ds, src, ss, 1, sw, sh, ow, oh);
}

static int hevc_result(int r) { return r == HEVCDEC_OK ? HWVIDEO_OK : r == HEVCDEC_UNSUPPORTED ? HWVIDEO_UNSUPPORTED : HWVIDEO_ERROR; }

int hwvideo_frame_to_i420(hwvideo_frame *f, uint8_t *const planes[3], const int strides[3])
{
    int w = f->info.width, h = f->info.height;
    if (f->hf) {
        if (f->prepared) return hevc_result(hevcdec_frame_to_i420_only(f->hf, planes, strides, f->x, f->y, w, h));
        if (not_core0(NULL, 0)) return HWVIDEO_EINVAL;   /* (unprepared: hevcdec polls the block; prepare on core 0 first) */
        return hevc_result(hevcdec_frame_to_i420(hevcdec_frame_decoder(f->hf), f->hf, planes, strides, f->x, f->y, w, h));
    }
    copy_plane(planes[0], strides[0], f->p[0], f->s[0], w, h);
    if (f->info.layout == HWVIDEO_LAYOUT_NV12) {
        split_uv(planes[1], strides[1], planes[2], strides[2], f->p[1], f->s[1], (w + 1) / 2, (h + 1) / 2);
        return HWVIDEO_OK;
    }
    copy_plane(planes[1], strides[1], f->p[1], f->s[1], (w + 1) / 2, (h + 1) / 2);
    copy_plane(planes[2], strides[2], f->p[2], f->s[2], (w + 1) / 2, (h + 1) / 2);
    return HWVIDEO_OK;
}

int hwvideo_frame_to_i420_half(hwvideo_frame *f, uint8_t *const planes[3], const int strides[3])
{
    int w = f->info.width, h = f->info.height, ow = w / 2, oh = h / 2;
    if (f->hf) {
        if (f->x & 3) return HWVIDEO_UNSUPPORTED;   /* (hevcdec's: x a multiple of 4) */
        if (f->prepared) return hevc_result(hevcdec_frame_to_i420_half_only(f->hf, planes, strides, f->x, f->y, ow, oh));
        if (not_core0(NULL, 0)) return HWVIDEO_EINVAL;
        return hevc_result(hevcdec_frame_to_i420_half(hevcdec_frame_decoder(f->hf), f->hf, planes, strides, f->x, f->y, ow, oh));
    }
    if (ow <= 0 || oh <= 0) return HWVIDEO_UNSUPPORTED;
    half_plane(planes[0], strides[0], f->p[0], f->s[0], w, h, ow, oh);
    if (f->info.layout == HWVIDEO_LAYOUT_NV12) {
        for (int i = 0; i < 2; i++)
            half_plane_step(planes[1 + i], strides[1 + i], f->p[1] + i, f->s[1], 2, (w + 1) / 2, (h + 1) / 2, (ow + 1) / 2, (oh + 1) / 2);
        return HWVIDEO_OK;
    }
    for (int i = 1; i < 3; i++) half_plane(planes[i], strides[i], f->p[i], f->s[i], (w + 1) / 2, (h + 1) / 2, (ow + 1) / 2, (oh + 1) / 2);
    return HWVIDEO_OK;
}

int hwvideo_frame_to_i420_16(hwvideo_frame *f, uint16_t *const planes[3], const int strides[3])
{
    if (!f->hf || f->info.bit_depth <= 8) return HWVIDEO_UNSUPPORTED;
    if (f->prepared)
        return hevc_result(hevcdec_frame_to_i420_16_only(f->hf, planes, strides, f->x, f->y, f->info.width, f->info.height));
    if (not_core0(NULL, 0)) return HWVIDEO_EINVAL;
    return hevc_result(hevcdec_frame_to_i420_16(hevcdec_frame_decoder(f->hf), f->hf, planes, strides, f->x, f->y,
                                                f->info.width, f->info.height));
}

static void release_deferred(void *f) { hwvideo_frame_release(f); }
void hwvideo_frame_release(hwvideo_frame *f)
{
    if (!f) return;
    if (not_core0(NULL, 0)) { core0_defer(&deferred, release_deferred, f); return; }   /* (0.10) given back on core 0 */
    frame_release_(f);
}

static void frame_release_(hwvideo_frame *f)
{
    hwv_show_frame_gone(f);             /* (0.13) the GPU or IPU2 still showing it: finished first */
    if (f->backend == HWVIDEO_BACKEND_CODA || f->backend == HWVIDEO_BACKEND_VCDEC)
        for (hwvideo_frame **pp = &live_coda; *pp; pp = &(*pp)->live_next) if (*pp == f) { *pp = f->live_next; break; }
    if (f->hold) vcdec_release(f->hold);
    if (f->cd) coda_release(f->cd, f->cbuf);
    if (f->vset) v4l2dec_release(f->vset, f->vidx);
    free(f);
}

/* ---- (0.7) RGB in hardware: the ARMX6's IPU2 ---- */

int hwvideo_frame_buffer(const hwvideo_frame *f, hwvideo_buffer *b)
{
    if (!f || !b) return HWVIDEO_EINVAL;
    if (f->cd) {
        if (!f->buf.base || f->info.layout != HWVIDEO_LAYOUT_I420) return HWVIDEO_UNSUPPORTED;
        *b = f->buf;
        b->layout = HWVIDEO_LAYOUT_I420; b->x = b->y = 0;
        return HWVIDEO_OK;
    }
    if (f->hold) {                      /* (0.11) the VideoCore's: a held picture in one of vcdec's pools */
        vcdec_buffer vb;
        int planes = f->info.layout == HWVIDEO_LAYOUT_NV12 ? 2 : 3;
        if (vcdec_hold_buffer(f->hold, &vb) != VCDEC_OK) return HWVIDEO_UNSUPPORTED;
        memset(b, 0, sizeof *b);
        b->base = vb.base; b->size = vb.size; b->phys = vb.phys; b->id = vb.id; b->cached = vb.cached;
        for (int i = 0; i < planes; i++) { b->offset[i] = (uint32_t)(f->p[i] - (uint8_t *)vb.base); b->stride[i] = f->s[i]; }
        b->layout = f->info.layout;
        return HWVIDEO_OK;
    }
    if (f->hf) {                        /* (0.11) the Pi 4 HEVC block's: SAND */
        hevcdec_buffer hb;
        if (hevcdec_frame_buffer(f->hf, &hb) != HEVCDEC_OK) return HWVIDEO_UNSUPPORTED;
        memset(b, 0, sizeof *b);
        b->base = hb.base; b->size = hb.size; b->phys = hb.phys; b->id = hb.id; b->cached = hb.cached;
        b->offset[1] = hb.c_off;
        b->stride[0] = b->stride[1] = (int)hb.col_stride;
        b->layout = hb.ten ? HWVIDEO_LAYOUT_SAND30 : HWVIDEO_LAYOUT_SAND128;
        b->x = f->x; b->y = f->y;
        return HWVIDEO_OK;
    }
    return HWVIDEO_UNSUPPORTED;
}

/* (0.13) for show.c */
hwv_show_state *hwv_frame_show_state(hwvideo_frame *f) { return &f->show; }
int hwv_frame_ipu_src(const hwvideo_frame *f, ipu_src *s)
{
    if (!f->cd || f->info.layout != HWVIDEO_LAYOUT_I420) return 0;
    s->y = f->phys[0]; s->u = f->phys[1]; s->v = f->phys[2];
    s->ystride = (uint32_t)f->s[0]; s->uvstride = (uint32_t)f->s[1];
    s->w = (uint32_t)f->info.width; s->h = (uint32_t)f->info.height;
    return 1;
}

hwvideo_frame *hwvideo_frame_find(const void *plane0)
{
    for (hwvideo_frame *f = live_coda; f; f = f->live_next) if (plane0 && (const void *)f->p[0] == plane0) return f;
    return NULL;
}

static char rgb_err[200];
static int rgb_exit_set;
static int rgb_failed;                          /* (0.7.1) a hang seen by rgb_tick, for the next hwvideo_rgb_poll */
static void rgb_exit(void) { ipu_stop(); }

int hwvideo_frame_to_rgb_start(hwvideo_frame *f, void *dest, int dest_stride, int w, int h, unsigned flags)
{
    ipu_src s;
    int r;
    rgb_err[0] = 0;
    if (not_core0(rgb_err, sizeof rgb_err)) return HWVIDEO_EINVAL;
    rgb_failed = 0;
    if (!f || !dest || w <= 0 || h <= 0 || dest_stride <= 0) { snprintf(rgb_err, sizeof rgb_err, "bad arguments"); return HWVIDEO_EINVAL; }
    if (!f->cd || f->info.layout != HWVIDEO_LAYOUT_I420) {
        snprintf(rgb_err, sizeof rgb_err, "only the ARMX6's frames (coda's) are converted in hardware");
        return HWVIDEO_UNSUPPORTED;
    }
    s.y = f->phys[0]; s.u = f->phys[1]; s.v = f->phys[2];
    s.ystride = (uint32_t)f->s[0]; s.uvstride = (uint32_t)f->s[1];
    s.w = (uint32_t)f->info.width; s.h = (uint32_t)f->info.height;
    if (!rgb_exit_set) { rgb_exit_set = 1; atexit(rgb_exit); coda_set_idle(rgb_tick); }
    r = ipu_start(&s, dest, (uint32_t)dest_stride, (uint32_t)w, (uint32_t)h, flags, rgb_err, sizeof rgb_err);
    return r;
}

/* (0.7.1) a conversion moved on from inside hwvideo's own calls too (send, receive and the waits in them), so a
   program waiting in the decoder (FFmpeg's receive_frame looping while the VPU's input is full) doesn't stall
   the tiles. A failure seen here is kept for the program's next hwvideo_rgb_poll */
static void rgb_tick(void)
{
    if (ipu_busy() && ipu_poll() == HWVIDEO_ERROR) rgb_failed = 1;
}

int hwvideo_rgb_poll(void)
{
    if (!rgb_failed && !ipu_busy()) return 1;   /* (0.10) nothing under way (every Wimp poll, on a Pi too): no need to ask */
    if (not_core0(rgb_err, sizeof rgb_err)) return HWVIDEO_EINVAL;
    int r = rgb_failed ? HWVIDEO_ERROR : ipu_poll();
    rgb_failed = 0;
    if (r == HWVIDEO_ERROR) snprintf(rgb_err, sizeof rgb_err, "IPU2 stopped answering: the conversion abandoned");
    return r;
}

static void stop_deferred(void *x) { (void)x; ipu_stop(); }
void hwvideo_rgb_stop(void) { if (not_core0(NULL, 0)) core0_defer(&deferred, stop_deferred, NULL); else ipu_stop(); }
volatile const uint32_t *hwvideo_rgb_pollword(void) { return not_core0(rgb_err, sizeof rgb_err) ? NULL : ipu_pollword(); }
const char *hwvideo_rgb_error(void) { return rgb_err; }

void *hwvideo_rgb_alloc(size_t size)
{
    const char *no = NULL;
    void *p;
    if (not_core0(rgb_err, sizeof rgb_err)) return NULL;
    p = size ? coda_mem_alloc((uint32_t)size, &no) : NULL;
    if (!p) snprintf(rgb_err, sizeof rgb_err, "no contiguous memory: %s", no ? no : "size 0");
    return p;
}

static void free_deferred(void *p) { coda_mem_free(p); }
void hwvideo_rgb_free(void *p) { if (not_core0(NULL, 0)) core0_defer(&deferred, free_deferred, p); else coda_mem_free(p); }
