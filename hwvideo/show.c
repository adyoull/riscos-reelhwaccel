/*
 * show.c - (hwvideo 0.13) hwvideo_frame_show: a frame onto the screen the
 * best way there is. The GPU through RISC3D's YUV present (on the ARMX6,
 * EtnaRender's GC320), else the i.MX6's IPU2, else the ARM.
 *
 * RISC3D's calls are used as its client header lib/r3d_gpu.h (RISC3D
 * client 0.17-1, MIT licence) describes them: the SWI numbers, blocks and
 * Linux errno results below follow that interface; none of its code is
 * copied.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "hwvideo.h"
#include "show.h"
#include "ipu.h"
#include "coda.h"
#include "../vcdec/vcdec.h"

#ifdef HWVIDEO_HOST
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r);
static _kernel_oserror *sswi(int n, _kernel_swi_regs *r) { return probe_swi(n, r); }
#else
static _kernel_oserror *sswi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }
#endif

#define OS_ReadVduVariables  0x31
#define OS_ReadMonotonicTime 0x42

/* ---- RISC3D (lib/r3d_gpu.h's interface) ---- */
#define RISC3D_Open    0x5AF82
#define RISC3D_Close   0x5AF83
#define RISC3D_Present 0x5AF8A
#define RISC3D_Import  0x5AF8C
#define RISC3D_Wait    0x5AF8D
#define RISC3D_GPUCaps 0x5AF8E
#define RISC3D_Release 0x5AF8F

#define R3D_EIO        5
#define R3D_EBADF      9
#define R3D_ENODEV     19
#define R3D_ENOTTY     25
#define R3D_EOPNOTSUPP 95
#define R3D_ETIMEDOUT  110

typedef struct { int32_t dst_x, dst_y, width, height, src_x, src_y; } r3d_rect;
typedef struct {
    uint32_t size, handle, format, layout, pitch, width, height, flags, scaled_width, scaled_height, rect_count;
    const r3d_rect *rects;
    uint32_t in_sync, out_sync, pitch2, fence;
    uint32_t plane1, plane2;            /* (the YUV present's: size 72) */
} r3d_present_yuv;
typedef struct {
    uint32_t size, layouts, formats, present_flags;
    uint16_t align_x, align_y;
    uint32_t src_rows, src_pitch_align, page, features, max_rects, convert_layouts;
} r3d_caps;

#define R3D_FMT_I420 0x32315559u        /* 'YU12' */
#define R3D_FMT_NV12 0x3231564Eu        /* 'NV12' */
#define R3D_CAPS_FMT_I420 32u
#define R3D_CAPS_FMT_NV12 64u
#define R3D_PRESENT_SCALE      2u
#define R3D_PRESENT_BILINEAR   4u
#define R3D_PRESENT_FENCE      16u
#define R3D_PRESENT_BT709      64u
#define R3D_PRESENT_FULL_RANGE 128u
#define R3D_CAPS_FENCE_WAIT 4u
#define R3D_CAPS_IMPORT     8u
#define R3D_CAPS_SCALE_LINEAR 64u
#define R3D_CAPS_2D_GONE    1024u
#define R3D_IMPORT_NO_CPU_WRITES 2u
#define R3D_IMPORT_ALL_OFF  7u           /* uncached, no CPU writes, no CPU reads: no cache work */

/* a RISC3D call: r0 = ctx, r1-r3 as given; 0 or minus a Linux errno; an error from the SWI itself is ENOTTY (not
   offered, or RISC3D too old) or EBADF (not a context), as the client header's wrappers give them */
static int r3d(int swi, uint32_t ctx, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t *o1, uint32_t *o2)
{
    _kernel_swi_regs r;
    _kernel_oserror *e;
    memset(&r, 0, sizeof r);
    r.r[0] = (long)ctx; r.r[1] = (long)a1; r.r[2] = (long)a2; r.r[3] = (long)a3;
    if ((e = sswi(swi, &r)) != NULL) return e->errnum == 0x823D02 ? -R3D_EBADF : -R3D_ENOTTY;
    if (o1) *o1 = (uint32_t)r.r[1];
    if (o2) *o2 = (uint32_t)r.r[2];
    return (int)r.r[0];
}

static uint32_t now_cs(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    sswi(OS_ReadMonotonicTime, &r);
    return (uint32_t)r.r[0];
}

/* ---- state ---- */
static int last_way;
static char why[300];
static void why_add(const char *way, const char *text)
{
    size_t n = strlen(why);
    snprintf(why + n, sizeof why - n, "%s%s: %s", n ? "; " : "", way, text);
}

static struct {
    int state;                          /* 0 not asked, 1 usable, -1 not (asked again after 2 s) */
    int open;
    uint32_t ctx, asked;
    r3d_caps caps;
    char no[120];
} gpu;

#define NIMP 32
static struct { void *base; uint32_t size, id, handle, fence; int live; } imp[NIMP];
static int exit_set;

static struct { hwvideo_frame *f; int w, h; unsigned flags; uint8_t *buf; uint32_t cap; } rgbc;   /* IPU2's copy */
static hwvideo_frame *ipu_job;          /* the frame IPU2 is showing straight onto the screen */
static uint8_t *tmp; static size_t tmp_cap;   /* the ARM's way: the frame as I420 in cached memory */

/* ---- the screen ---- */
typedef struct { uint8_t *base; int stride, w, h, bpp, rgb; } screen;
static int screen_get(screen *s)
{
    int in[] = { 0, 6, 9, 11, 12, 148, -1 }, out[6];
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = (long)(uintptr_t)in; r.r[1] = (long)(uintptr_t)out;
    if (sswi(OS_ReadVduVariables, &r)) return 0;
    s->rgb = (out[0] >> 14) & 1;        /* (ModeFlags bit 14: red in the low byte's place swapped: &00RRGGBB) */
    s->stride = out[1]; s->bpp = 1 << out[2];
    s->w = out[3] + 1; s->h = out[4] + 1;
    s->base = (uint8_t *)(uintptr_t)(uint32_t)out[5];
    return s->base && s->stride > 0;
}

/* ---- the GPU ---- */
static void imp_drop(int i)
{
    if (imp[i].fence) r3d(RISC3D_Wait, gpu.ctx, imp[i].fence, 20, 0, NULL, NULL);
    r3d(RISC3D_Release, gpu.ctx, imp[i].handle, 0, 0, NULL, NULL);
    memset(&imp[i], 0, sizeof imp[i]);
}

static void pool_freeing(void *p)
{
    for (int i = 0; i < NIMP; i++) if (imp[i].live && imp[i].base == p) imp_drop(i);
}

static void show_exit(void) { hwv_show_shutdown(); }

static int gpu_ready(int nv12, int scale, int full, int n)
{
    uint32_t filled = 0, want;
    if (gpu.state > 0 && now_cs() - gpu.asked < 200) goto asked;   /* (asked again every 2 s, and 2 s after a refusal) */
    if (gpu.state < 0 && now_cs() - gpu.asked < 200) return 0;
    gpu.asked = now_cs();
    gpu.state = -1;
    if (!gpu.open) {
        _kernel_swi_regs r;
        memset(&r, 0, sizeof r);
        if (sswi(RISC3D_Open, &r)) { snprintf(gpu.no, sizeof gpu.no, "RISC3D isn't loaded, or has no driver"); return 0; }
        gpu.ctx = (uint32_t)r.r[0]; gpu.open = 1;
        if (!exit_set) { exit_set = 1; atexit(show_exit); }
        coda_pool_freeing = pool_freeing;
        vcdec_set_pool_freeing(pool_freeing);   /* (0.14) the VideoCore's pools too */
    }
    memset(&gpu.caps, 0, sizeof gpu.caps);
    if (r3d(RISC3D_GPUCaps, gpu.ctx, (uint32_t)(uintptr_t)&gpu.caps, sizeof gpu.caps, 0, NULL, &filled) < 0 || filled < 40) {
        snprintf(gpu.no, sizeof gpu.no, "the GPU's driver is older than RISC3D 0.17's calls");
        return 0;
    }
    want = R3D_CAPS_FENCE_WAIT | R3D_CAPS_IMPORT;
    if ((gpu.caps.features & want) != want) { snprintf(gpu.no, sizeof gpu.no, "the GPU's driver has no import or fences"); return 0; }
    if (gpu.caps.features & R3D_CAPS_2D_GONE) { snprintf(gpu.no, sizeof gpu.no, "the GPU's 2D core is held by another owner"); return 0; }
    if (!(gpu.caps.formats & (nv12 ? R3D_CAPS_FMT_NV12 : R3D_CAPS_FMT_I420))) {
        snprintf(gpu.no, sizeof gpu.no, "the GPU doesn't show %s (on the ARMX6: tick \"Use the 2D core for video\")", nv12 ? "NV12" : "I420");
        return 0;
    }
    gpu.state = 1;
asked:
    if (scale && !(gpu.caps.present_flags & R3D_PRESENT_SCALE)) { snprintf(gpu.no, sizeof gpu.no, "the GPU doesn't scale"); return 0; }
    if (full && !(gpu.caps.present_flags & R3D_PRESENT_FULL_RANGE)) { snprintf(gpu.no, sizeof gpu.no, "the GPU takes video range only"); return 0; }
    if (gpu.caps.max_rects && (uint32_t)n > gpu.caps.max_rects) { snprintf(gpu.no, sizeof gpu.no, "too many rectangles for the GPU"); return 0; }
    return 1;
}

static int gpu_show(hwvideo_frame *f, const hwvideo_frame_info *in, const hwvideo_rect *rc, int n, int sw, int sh, unsigned flags)
{
    static r3d_rect rr[256];
    hwvideo_buffer b;
    r3d_present_yuv p;
    hwv_show_state *st = hwv_frame_show_state(f);
    int i, k = -1, nv12, scale = sw != in->width || sh != in->height, r;
    unsigned iflags;
    /* (0.14) any frame whose buffer hwvideo_frame_buffer describes as I420 or NV12: the ARMX6's (coda) and the
       VideoCore's held pictures (vcdec); not yet the Pi's HEVC (SAND: no GPU driver takes it yet) */
    if (hwvideo_frame_buffer(f, &b) != HWVIDEO_OK || b.offset[0] != 0 || (b.layout != HWVIDEO_LAYOUT_I420 && b.layout != HWVIDEO_LAYOUT_NV12) ||
        (b.layout == HWVIDEO_LAYOUT_I420 && b.stride[1] != b.stride[2])) {
        why_add("gpu", b.layout == HWVIDEO_LAYOUT_SAND128 || b.layout == HWVIDEO_LAYOUT_SAND30 ? "no GPU driver takes the HEVC block's SAND frames yet"
                : "the frame's buffer isn't one the GPU can read");
        return 0;
    }
    nv12 = b.layout == HWVIDEO_LAYOUT_NV12;
    if (nv12 && (in->width & 15) && !getenv("ReelHWAccel$GPUAnyWidth")) {   /* (0.14) the Pi 4: V3DRender 0.64 showed a 426-wide NV12
                                                                           picture wrong (asked of it); the variable lets them through */
        why_add("gpu", "an NV12 picture not a multiple of 16 wide (the Pi's GPU shows those wrong for now)");
        return 0;
    }
    if (!gpu_ready(nv12, scale, (flags & HWVIDEO_SHOW_FULL_RANGE) != 0, n)) { why_add("gpu", gpu.no); return 0; }
    for (i = 0; i < NIMP; i++) if (imp[i].live && imp[i].base == b.base) {
        if (imp[i].id == b.id && imp[i].size == b.size) k = i;
        else imp_drop(i);                   /* (other memory at the same address now) */
        break;
    }
    if (k < 0) {
        uint32_t h = 0;
        for (i = 0; i < NIMP && imp[i].live; i++) ;
        if (i == NIMP) { imp_drop(0); i = 0; }
        /* uncached memory: no cache work at all; cacheable (the VideoCore's pools): the CPU never writes it, so nothing to
           clean (it may read it: the GPU only reads too) */
        iflags = b.cached ? R3D_IMPORT_NO_CPU_WRITES : R3D_IMPORT_ALL_OFF;
        if ((r = r3d(RISC3D_Import, gpu.ctx, (uint32_t)(uintptr_t)b.base, b.size, iflags, &h, NULL)) < 0 || !h) {
            char t[60];
            snprintf(t, sizeof t, "the frame's buffer not imported (%d)", r);
            why_add("gpu", t);
            return 0;
        }
        imp[i].base = b.base; imp[i].size = b.size; imp[i].id = b.id; imp[i].handle = h; imp[i].fence = 0; imp[i].live = 1;
        k = i;
    }
    for (i = 0; i < n; i++) {
        rr[i].dst_x = rc[i].x; rr[i].dst_y = rc[i].y; rr[i].width = rc[i].w; rr[i].height = rc[i].h;
        rr[i].src_x = rc[i].sx; rr[i].src_y = rc[i].sy;
    }
    memset(&p, 0, sizeof p);
    p.size = sizeof p; p.handle = imp[k].handle;
    p.format = nv12 ? R3D_FMT_NV12 : R3D_FMT_I420;
    p.pitch = (uint32_t)b.stride[0]; p.pitch2 = (uint32_t)b.stride[1];
    p.plane1 = b.offset[1]; p.plane2 = nv12 ? 0 : b.offset[2];
    p.width = (uint32_t)in->width; p.height = (uint32_t)in->height;
    p.flags = R3D_PRESENT_FENCE;
    if (scale) {
        p.flags |= R3D_PRESENT_SCALE;
        if (gpu.caps.present_flags & R3D_PRESENT_BILINEAR) p.flags |= R3D_PRESENT_BILINEAR;
        p.scaled_width = (uint32_t)sw; p.scaled_height = (uint32_t)sh;
    }
    if (flags & HWVIDEO_SHOW_BT709) p.flags |= R3D_PRESENT_BT709;
    if (flags & HWVIDEO_SHOW_FULL_RANGE) p.flags |= R3D_PRESENT_FULL_RANGE;
    p.rect_count = (uint32_t)n; p.rects = rr;
    r = r3d(RISC3D_Present, gpu.ctx, (uint32_t)(uintptr_t)&p, 0, 0, NULL, NULL);
    if (r < 0) {
        char t[80];
        snprintf(t, sizeof t, "the present refused (%d)%s", r, r == -R3D_ENODEV ? ": the 2D core off or taken" : "");
        if (r == -R3D_ENODEV || r == -R3D_ENOTTY || r == -R3D_EOPNOTSUPP) {   /* (asked again in 2 s, saying why meanwhile) */
            gpu.state = -1; gpu.asked = now_cs();
            snprintf(gpu.no, sizeof gpu.no, "%s", t);
        }
        why_add("gpu", t);
        return 0;
    }
    st->fence = p.fence; imp[k].fence = p.fence;
    return 1;
}

/* ---- IPU2 ---- */
static int ipu_wait(int cs)
{
    uint32_t t0 = now_cs();
    int r;
    while ((r = ipu_poll()) == 0 && now_cs() - t0 < (uint32_t)cs) ;
    return r;
}

static void copy_rects(const screen *s, const uint8_t *src, int sstride, const hwvideo_rect *rc, int n)
{
    for (int i = 0; i < n; i++)
        for (int y = 0; y < rc[i].h; y++)
            memcpy(s->base + (size_t)(rc[i].y + y) * (size_t)s->stride + (size_t)rc[i].x * 4,
                   src + (size_t)(rc[i].sy + y) * (size_t)sstride + (size_t)rc[i].sx * 4, (size_t)rc[i].w * 4);
}

static int ipu_show(hwvideo_frame *f, const screen *s, const hwvideo_rect *rc, int n, int sw, int sh, unsigned flags)
{
    ipu_src src;
    const char *no;
    char t[200];
    unsigned rf = (flags & HWVIDEO_SHOW_BT709 ? HWVIDEO_RGB_BT709 : 0) | (flags & HWVIDEO_SHOW_FULL_RANGE ? HWVIDEO_RGB_FULL_RANGE : 0);
    if (!hwv_frame_ipu_src(f, &src)) { why_add("ipu2", "only the ARMX6's frames"); return 0; }
    if (s->bpp != 32 || s->rgb) { why_add("ipu2", "the screen isn't 32bpp TBGR"); return 0; }
    if ((sw & 7) || (sh & 1)) { why_add("ipu2", "the scaled width isn't a multiple of 8, or the height odd"); return 0; }
    if (ipu_busy()) {                    /* (the last show's still going, or the program's own conversion) */
        if (ipu_wait(100) == 0) { why_add("ipu2", "busy"); return 0; }
        ipu_job = NULL;
    }
    if ((no = ipu_why_not()) != NULL) { why_add("ipu2", no); return 0; }
    if (n == 1 && rc[0].sx == 0 && rc[0].sy == 0 && rc[0].w == sw && rc[0].h == sh && !(rc[0].x & 1) && !(s->stride & 7)) {
        uint8_t *dest = s->base + (size_t)rc[0].y * (size_t)s->stride + (size_t)rc[0].x * 4;
        if (ipu_start(&src, dest, (uint32_t)s->stride, (uint32_t)sw, (uint32_t)sh, rf, t, sizeof t) == HWVIDEO_OK) {
            ipu_job = f;
            if (rgbc.f == f) rgbc.f = NULL;
            return 1;
        }
        why_add("ipu2 onto the screen", t);
    }
    if (rgbc.f != f || rgbc.w != sw || rgbc.h != sh || rgbc.flags != rf) {
        uint32_t need = (uint32_t)sw * (uint32_t)sh * 4;
        rgbc.f = NULL;
        if (rgbc.cap < need) {
            const char *nomem = NULL;
            if (rgbc.buf) coda_mem_free(rgbc.buf);
            rgbc.cap = 0;
            if (!(rgbc.buf = coda_mem_alloc(need, &nomem))) { snprintf(t, sizeof t, "no contiguous memory: %s", nomem ? nomem : ""); why_add("ipu2", t); return 0; }
            rgbc.cap = need;
        }
        if (ipu_start(&src, rgbc.buf, (uint32_t)sw * 4, (uint32_t)sw, (uint32_t)sh, rf, t, sizeof t) != HWVIDEO_OK) { why_add("ipu2", t); return 0; }
        if (ipu_wait(100) != 1) { ipu_stop(); why_add("ipu2", "the conversion didn't finish"); return 0; }
        rgbc.f = f; rgbc.w = sw; rgbc.h = sh; rgbc.flags = rf;
    }
    copy_rects(s, rgbc.buf, sw * 4, rc, n);
    return 1;
}

/* ---- the ARM ---- */
static int cpu_show(hwvideo_frame *f, const hwvideo_frame_info *in, const screen *s, const hwvideo_rect *rc, int n, int sw, int sh, unsigned flags)
{
    static int *xs;                        /* ((0.15) the columns' source pixels, kept between calls) */
    static int xs_cap;
    int W = in->width, H = in->height, cw = (W + 1) / 2, ch = (H + 1) / 2, st[3] = { W, cw, cw };
    size_t need = (size_t)W * H + 2 * (size_t)cw * ch;
    const uint8_t *pl[3];
    hwvideo_buffer b;
    int kr, kgu, kgv, kb, ys, yo, full = (flags & HWVIDEO_SHOW_FULL_RANGE) != 0, rs = s->rgb ? 16 : 0, bs = s->rgb ? 0 : 16;
    if (s->bpp != 32) { why_add("cpu", "the screen isn't 32 bits a pixel"); return 0; }
    /* (0.15) an I420 frame in cacheable memory read where it is; otherwise (uncached, where byte reads are slow, or
       another layout) made I420 in cached memory first */
    if (hwvideo_frame_buffer(f, &b) == HWVIDEO_OK && b.cached && b.layout == HWVIDEO_LAYOUT_I420 && hwvideo_frame_planes(f, pl, st) == HWVIDEO_OK) {
    } else {
        uint8_t *t[3];
        st[0] = W; st[1] = st[2] = cw;
        if (tmp_cap < need) { free(tmp); tmp_cap = 0; if (!(tmp = malloc(need))) { why_add("cpu", "no memory"); return 0; } tmp_cap = need; }
        t[0] = tmp; t[1] = tmp + (size_t)W * H; t[2] = t[1] + (size_t)cw * ch;
        if (hwvideo_frame_to_i420(f, t, st) != HWVIDEO_OK) { why_add("cpu", "the frame couldn't be read"); return 0; }
        pl[0] = t[0]; pl[1] = t[1]; pl[2] = t[2];
    }
    /* the matrix in 1/256s (video range: Y scaled 255/219, chroma 255/224) */
    if (flags & HWVIDEO_SHOW_BT709) { kr = full ? 403 : 459; kgu = full ? 48 : 55; kgv = full ? 120 : 136; kb = full ? 475 : 541; }
    else { kr = full ? 359 : 409; kgu = full ? 88 : 100; kgv = full ? 183 : 208; kb = full ? 454 : 516; }
    ys = full ? 256 : 298; yo = full ? 0 : 16;
    for (int i = 0; i < n; i++) {
        if (xs_cap < rc[i].w) {
            int *nx = realloc(xs, sizeof(int) * (size_t)rc[i].w);
            if (!nx) continue;
            xs = nx; xs_cap = rc[i].w;
        }
        for (int x = 0; x < rc[i].w; x++) xs[x] = (int)(((2LL * (rc[i].sx + x) + 1) * W) / (2LL * sw));
        for (int y = 0; y < rc[i].h; y++) {
            int sy = (int)(((2LL * (rc[i].sy + y) + 1) * H) / (2LL * sh));
            const uint8_t *Y = pl[0] + (size_t)sy * (size_t)st[0], *U = pl[1] + (size_t)(sy / 2) * (size_t)st[1], *V = pl[2] + (size_t)(sy / 2) * (size_t)st[2];
            uint32_t *o = (uint32_t *)(void *)(s->base + (size_t)(rc[i].y + y) * (size_t)s->stride + (size_t)rc[i].x * 4);
            for (int x = 0; x < rc[i].w; x++) {
                int sx = xs[x], yy = (Y[sx] - yo) * ys, u = U[sx / 2] - 128, v = V[sx / 2] - 128;
                int R = (yy + kr * v + 128) >> 8, G = (yy - kgu * u - kgv * v + 128) >> 8, B = (yy + kb * u + 128) >> 8;
                R = R < 0 ? 0 : R > 255 ? 255 : R; G = G < 0 ? 0 : G > 255 ? 255 : G; B = B < 0 ? 0 : B > 255 ? 255 : B;
                o[x] = (uint32_t)R << rs | (uint32_t)G << 8 | (uint32_t)B << bs;
            }
        }
    }
    return 1;
}

/* ---- the call ---- */
/* ReelHWAccel$Show's ways left out: (0.15) read again only once a second, not every picture */
static int env_way(void)
{
    static int way, read_once;
    static uint32_t when;
    uint32_t t = now_cs();
    if (!read_once || t - when >= 100) {
        const char *e = getenv("ReelHWAccel$Show");
        way = !e || !*e ? 0 : !strcmp(e, "cpu") ? (int)(HWVIDEO_SHOW_NO_GPU | HWVIDEO_SHOW_NO_IPU)
              : !strcmp(e, "ipu") || !strcmp(e, "ipu2") ? (int)HWVIDEO_SHOW_NO_GPU : 0;
        when = t; read_once = 1;
    }
    return way;
}

int hwvideo_frame_show(hwvideo_frame *f, const hwvideo_rect *rects, int n, int scaled_w, int scaled_h, unsigned flags)
{
    static hwvideo_rect rc[256];
    hwvideo_frame_info in;
    hwv_show_state *st;
    screen s;
    int k = 0;
    why[0] = 0;
    last_way = HWVIDEO_SHOW_NONE;
    if (hwv_not_core0(why, sizeof why)) return HWVIDEO_EINVAL;
    if (!f || !rects || n < 1 || n > 256 || scaled_w < 0 || scaled_h < 0) { snprintf(why, sizeof why, "bad arguments"); return HWVIDEO_EINVAL; }
    hwvideo_frame_info_get(f, &in);
    if (!scaled_w) scaled_w = in.width;
    if (!scaled_h) scaled_h = in.height;
    if (!screen_get(&s)) { snprintf(why, sizeof why, "the screen couldn't be read"); return HWVIDEO_UNSUPPORTED; }
    flags |= (unsigned)env_way();
    for (int i = 0; i < n; i++) {           /* clipped to the screen and to the scaled picture */
        hwvideo_rect r = rects[i];
        int d;
        if (r.x < 0) { r.sx -= r.x; r.w += r.x; r.x = 0; }
        if (r.y < 0) { r.sy -= r.y; r.h += r.y; r.y = 0; }
        if (r.sx < 0) { r.x -= r.sx; r.w += r.sx; r.sx = 0; }
        if (r.sy < 0) { r.y -= r.sy; r.h += r.sy; r.sy = 0; }
        if ((d = r.x + r.w - s.w) > 0) r.w -= d;
        if ((d = r.y + r.h - s.h) > 0) r.h -= d;
        if ((d = r.sx + r.w - scaled_w) > 0) r.w -= d;
        if ((d = r.sy + r.h - scaled_h) > 0) r.h -= d;
        if (r.w > 0 && r.h > 0) rc[k++] = r;
    }
    st = hwv_frame_show_state(f);
    if (!k) { st->way = HWVIDEO_SHOW_NONE; return HWVIDEO_OK; }
    if (st->way == HWVIDEO_SHOW_IPU2 && ipu_job == f && ipu_wait(100) != 0) ipu_job = NULL;   /* (its last show finished first) */
    if (!(flags & HWVIDEO_SHOW_NO_GPU) && gpu_show(f, &in, rc, k, scaled_w, scaled_h, flags)) last_way = HWVIDEO_SHOW_GPU;
    else if (!(flags & HWVIDEO_SHOW_NO_IPU) && ipu_show(f, &s, rc, k, scaled_w, scaled_h, flags)) last_way = HWVIDEO_SHOW_IPU2;
    else if (cpu_show(f, &in, &s, rc, k, scaled_w, scaled_h, flags)) last_way = HWVIDEO_SHOW_CPU;
    st->way = last_way;
    return last_way ? HWVIDEO_OK : HWVIDEO_UNSUPPORTED;
}

int hwvideo_show_done(hwvideo_frame *f)
{
    hwv_show_state *st;
    if (!f) return 1;
    st = hwv_frame_show_state(f);
    if (st->fence) {
        int r = r3d(RISC3D_Wait, gpu.ctx, st->fence, 0, 0, NULL, NULL);
        if (r == -R3D_ETIMEDOUT) { hwv_tick(); return 0; }
        st->fence = 0;                      /* (done, or lost in a GPU reset: either way the frame is free) */
    }
    if (ipu_job == f) {
        if (hwv_not_core0(NULL, 0)) return 0;
        if (ipu_poll() == 0) return 0;
        ipu_job = NULL;
    }
    return 1;
}

/* waits up to cs centiseconds (-1: until done) for what was shown of f: 1 done, 0 not yet */
int hwvideo_show_wait(hwvideo_frame *f, int cs)
{
    hwv_show_state *st;
    if (!f) return 1;
    st = hwv_frame_show_state(f);
    if (st->fence) {
        int r = r3d(RISC3D_Wait, gpu.ctx, st->fence, (uint32_t)cs, 0, NULL, NULL);
        if (r == -R3D_ETIMEDOUT || r == -4) return 0;     /* (timed out, or interrupted: ask again) */
        st->fence = 0;
    }
    if (ipu_job == f) {
        if (hwv_not_core0(NULL, 0)) return 0;
        if (ipu_wait(cs < 0 ? 100 : cs) == 0) return 0;
        ipu_job = NULL;
    }
    return 1;
}

void hwv_show_frame_gone(hwvideo_frame *f)
{
    hwv_show_state *st = hwv_frame_show_state(f);
    if (st->fence) { r3d(RISC3D_Wait, gpu.ctx, st->fence, 20, 0, NULL, NULL); st->fence = 0; }
    if (ipu_job == f) { if (ipu_wait(20) == 0) ipu_stop(); ipu_job = NULL; }
    if (rgbc.f == f) rgbc.f = NULL;
}

void hwv_show_shutdown(void)
{
    if (ipu_job) { if (ipu_wait(20) == 0) ipu_stop(); ipu_job = NULL; }
    rgbc.f = NULL;
    if (rgbc.buf) { coda_mem_free(rgbc.buf); rgbc.buf = NULL; rgbc.cap = 0; }
    free(tmp); tmp = NULL; tmp_cap = 0;
    if (gpu.open) {
        for (int i = 0; i < NIMP; i++) if (imp[i].live) imp_drop(i);
        { _kernel_swi_regs r; memset(&r, 0, sizeof r); r.r[0] = (long)gpu.ctx; sswi(RISC3D_Close, &r); }
    }
    memset(&gpu, 0, sizeof gpu);
}

int hwvideo_show_way(void) { return last_way; }
const char *hwvideo_show_way_name(int way)
{
    return way == HWVIDEO_SHOW_GPU ? "gpu" : way == HWVIDEO_SHOW_IPU2 ? "ipu2" : way == HWVIDEO_SHOW_CPU ? "cpu" : "none";
}
const char *hwvideo_show_why(void) { return why; }
