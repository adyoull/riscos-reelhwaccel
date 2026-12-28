/*
 * hevcdec.c - hevcdec's glue: the decoder, its frames and memory around
 * Raspberry Pi's rpivid_h265.c (kept as it is), and the polling that
 * stands in for the block's interrupts. See hwhevcdec.h.
 *
 * rpivid_h265.c is driven as the V4L2 stateless request API would: for
 * each slice, setup (the slice's commands added) then trigger; after the
 * last slice of a picture, trigger starts phase 1 at once (claims are
 * granted at once here). Phase 1's and phase 2's completions are seen in
 * the interrupt control register (polled), and the callbacks rpivid_h265.c
 * left run then: phase 1's starts phase 2, phase 2's marks the frame done.
 *
 * (0.1.15) On RISC OS on Linux, hevcdec_linux.c drives Linux's own rpivid
 * driver instead (chosen at hevcdec_open): the checks, the frames' shape
 * and the conversions here are the same for both.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hevcdec_int.h"
#include "hevcdec_conv.h"
#define CORE0_NO_SWI
#include "../common/core0.h"

static char open_err[256];
static core0_job *deferred;   /* (0.1.21) frames freed and decoders closed on a worker, done on core 0 (common/core0.h) */
#define ON_WORKER(err) core0_refuse_if(hevcdec_hw_on_worker(), &deferred, err, sizeof err)
static void reap(hevcdec *d);
static hevcdec *cur;                     /* (one block, one decoder: for kshim's calls) */

/* ---- log ---- */

static void vlogf_(hevcdec *d, const char *fmt, va_list ap)
{
    char b[256];
    void (*log)(void *, const char *);
    if (!d || !(log = __atomic_load_n(&d->cfg.log, __ATOMIC_RELAXED))) return;   /* (a close put off by a worker clears it) */
    vsnprintf(b, sizeof b, fmt, ap);
    log(d->cfg.log_handle, b);
}

static void logf_(hevcdec *d, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlogf_(d, fmt, ap);
    va_end(ap);
}

void hevcdec_logf(hevcdec *d, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlogf_(d, fmt, ap);
    va_end(ap);
}

void hevcdec_klog(int level, const char *fmt, ...)
{
    char b[256];
    va_list ap;
    size_t n;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    n = strlen(b);
    while (n && b[n - 1] == '\n') b[--n] = 0;
    if (level == 0 && cur && !cur->err[0]) snprintf(cur->err, sizeof cur->err, "%s", b);
    if (cur) logf_(cur, "%s%s", level == 0 ? "rpivid error: " : level == 1 ? "rpivid: " : "rpivid: ", b);
}

static int vfail(hevcdec *d, const char *fmt, va_list ap)
{
    vsnprintf(d->err, sizeof d->err, fmt, ap);
    logf_(d, "%s", d->err);
    return HEVCDEC_ERROR;
}

static int fail(hevcdec *d, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = vfail(d, fmt, ap);
    va_end(ap);
    return r;
}

int hevcdec_fail(hevcdec *d, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = vfail(d, fmt, ap);
    va_end(ap);
    return r;
}

/* ---- kshim's DMA memory ---- */

static const char frame_what[] = "an output frame";

/* Every buffer the block uses has GUARD bytes of a pattern after it: the
   block writing past a buffer's end (into whatever memory follows) shows,
   and does no harm. Checked as each buffer goes and by hevcdec_get_stats. */
static void guard_check(hevcdec *d, int k)
{
    const uint8_t *g = (const uint8_t *)d->guarded[k].p + d->guarded[k].size;
    size_t n = GUARD;
    if (d->guarded[k].cached) hevcdec_hw_cache_clean_inv(d->hw, g, GUARD);   /* (what's in memory) */
    while (n && g[n - 1] == GUARD_BYTE) n--;
    if (n && !d->guarded[k].reported) {
        d->guarded[k].reported = 1;
        d->overruns++;
        if (n > d->overrun_max) { d->overrun_max = (unsigned)n; d->overrun_what = d->guarded[k].what; }
        logf_(d, "The block wrote past the end of %s (%u bytes; up to %u bytes after it)", d->guarded[k].what,
              (unsigned)d->guarded[k].size, (unsigned)n);
    }
}

/* ---- (0.1.24) buffers kept for the next decoder ---- */

/* Claiming memory page by page is most of what opening a decoder costs
   (4K: 6 s with its frames), so a program can have the buffers a decoder
   is done with kept (hevcdec_keep_buffers) and used again. Only buffers
   the block has finished with come here (dma_put; never a dead decoder's),
   and only on core 0. */
#define MAX_KEPT 128
static struct { void *p; uint64_t bus; size_t bytes; int cached, frame; unsigned opens; } kept[MAX_KEPT];
static size_t keep_max, kept_total;
static unsigned opens;                       /* decoders opened: which one a kept buffer was last used by */

static size_t whole_pages(size_t n) { return (n + 4095) & ~(size_t)4095; }

static void kept_drop(int k)
{
    hevcdec_hw_free(cur ? cur->hw : NULL, kept[k].p);
    kept_total -= kept[k].bytes;
    kept[k].p = NULL;
}

/* given back until at most max bytes are kept: 1 if any were */
static int kept_trim(size_t max)
{
    int any = 0;
    for (int k = 0; k < MAX_KEPT && kept_total > max; k++) if (kept[k].p) { kept_drop(k); any = 1; }
    return any;
}

/* one of exactly these pages, cleared unless asked not to be: NULL if there's none */
static void *kept_take(hevcdec *d, size_t size, uint64_t *bus, int flags)
{
    size_t bytes = whole_pages(size);
    for (int k = 0; k < MAX_KEPT; k++) {
        void *p = kept[k].p;
        if (!p || kept[k].bytes != bytes || kept[k].cached != (flags & HEVCDEC_HW_CACHED)) continue;
        kept[k].p = NULL;
        kept_total -= bytes;
        hevcdec_hw_keep(d->hw, p, 0);
        if (!(flags & HEVCDEC_HW_NO_CLEAR)) memset(p, 0, bytes);
        if (flags & HEVCDEC_HW_CACHED) hevcdec_hw_cache_clean_inv(d->hw, p, bytes);   /* (as hevcdec_hw_alloc) */
        *bus = kept[k].bus;
        return p;
    }
    return NULL;
}

/* 1 if it's kept */
static int kept_put(hevcdec *d, void *p, uint64_t bus, size_t size, int cached, int frame)
{
    size_t bytes = whole_pages(size);
    int k;
    if (d->dead || bytes > keep_max || kept_total > keep_max - bytes) return 0;
    for (k = 0; k < MAX_KEPT && kept[k].p; k++) {}
    if (k == MAX_KEPT) return 0;
    hevcdec_hw_keep(d->hw, p, 1);
    kept[k].p = p; kept[k].bus = bus; kept[k].bytes = bytes; kept[k].cached = cached; kept[k].frame = frame;
    kept[k].opens = opens;
    kept_total += bytes;
    return 1;
}

static void *dma_get(hevcdec *d, size_t size, uint64_t *bus, const char *what, int cached)
{
    int k;
    void *p;
    for (k = 0; k < MAX_GUARDED && d->guarded[k].p; k++) {}
    if (k == MAX_GUARDED) return NULL;
    size = (size + 63) & ~(size_t)63;
    if (!(p = kept_take(d, size + GUARD, bus, cached)))
        p = hevcdec_hw_alloc(d->hw, size + GUARD, bus, cached);   /* (0.1.20: cached may carry HEVCDEC_HW_NO_CLEAR) */
    if (!p && kept_trim(0)) p = hevcdec_hw_alloc(d->hw, size + GUARD, bus, cached);   /* (what's kept may be what's missing) */
    if (!p) {
        logf_(d, "No contiguous memory for %s (%u bytes): %s", what, (unsigned)size, hevcdec_hw_why(d->hw));
        return NULL;
    }
    memset((uint8_t *)p + size, GUARD_BYTE, GUARD);
    if (cached & HEVCDEC_HW_CACHED) hevcdec_hw_cache_clean_inv(d->hw, (uint8_t *)p + size, GUARD);   /* (out to memory) */
    d->guarded[k].p = p; d->guarded[k].size = size; d->guarded[k].what = what; d->guarded[k].reported = 0;
    d->guarded[k].cached = cached & HEVCDEC_HW_CACHED;
    d->guarded[k].bus = *bus;
    return p;
}

static void dma_put(hevcdec *d, void *p)
{
    if (!p) return;
    for (int k = 0; k < MAX_GUARDED; k++)
        if (d->guarded[k].p == p) {
            guard_check(d, k);
            d->guarded[k].p = NULL;
            if (kept_put(d, p, d->guarded[k].bus, d->guarded[k].size + GUARD, d->guarded[k].cached,
                         d->guarded[k].what == frame_what)) return;
            break;
        }
    hevcdec_hw_free(d->hw, p);
}

void *hevcdec_dma_alloc(size_t size, dma_addr_t *addr)
{
    uint64_t bus = 0;
    void *p = cur ? dma_get(cur, size, &bus, "a buffer of rpivid's (PU, coefficients, bitstream or collocated)", 0) : NULL;
    *addr = p ? bus : 0;
    return p;
}

void hevcdec_dma_free(void *ptr)
{
    if (ptr && cur) dma_put(cur, ptr);
}

/* phase 1's command list (malloc'd by rpivid_h265.c) copied where the
   block can read it */
dma_addr_t hevcdec_dma_map(const void *ptr, size_t size)
{
    hevcdec *d = cur;
    int k;
    if (!d) return 0;
    for (k = 0; k < RPIVID_DEC_ENV_COUNT && d->cmds[k].mapped; k++) {}
    if (k == RPIVID_DEC_ENV_COUNT) { hevcdec_klog(0, "No command list free (%d mapped)", k); return 0; }
    if (size > d->cmds[k].cap) {
        size_t cap = size < 65536 ? 65536 : size * 2;
        if (d->cmds[k].p) dma_put(d, d->cmds[k].p);
        d->cmds[k].cap = 0;
        if (!(d->cmds[k].p = dma_get(d, cap, &d->cmds[k].bus, "a phase 1 command list", 0))) return 0;
        d->cmds[k].cap = cap;
    }
    memcpy(d->cmds[k].p, ptr, size);
    d->cmds[k].mapped = 1;
    return d->cmds[k].bus;
}

void hevcdec_dma_unmap(dma_addr_t a)
{
    for (int k = 0; cur && k < RPIVID_DEC_ENV_COUNT; k++)
        if (cur->cmds[k].mapped && cur->cmds[k].bus == a) { cur->cmds[k].mapped = 0; return; }
}

/* ---- kshim's videobuf2 / mem2mem: the picture being decoded ---- */

dma_addr_t hevcdec_vb_addr(struct vb2_buffer *vb) { return ((struct vb2_v4l2_buffer *)vb)->addr; }
void *hevcdec_vb_vaddr(struct vb2_buffer *vb) { return ((struct vb2_v4l2_buffer *)vb)->vaddr; }
struct vb2_queue *hevcdec_get_vq(struct v4l2_m2m_ctx *m2m, int type) { (void)m2m; (void)type; return cur ? &cur->vq : NULL; }

struct vb2_buffer *hevcdec_find_buffer(struct vb2_queue *q, uint64_t timestamp)
{
    (void)q;
    for (int i = 0; cur && i < MAX_FRAMES; i++)
        if (cur->frames[i] && cur->frames[i]->used && cur->frames[i]->vb.timestamp == timestamp)
            return &cur->frames[i]->vb.vb2_buf;
    return NULL;
}

void hevcdec_buf_done(struct vb2_v4l2_buffer *vb, enum vb2_buffer_state state)
{
    if (!vb) return;
    vb->state = (int)state;
    if (cur)                                               /* (0.1.13) a frame's picture: finished */
        for (int i = 0; i < MAX_FRAMES; i++)
            if (cur->frames[i] && &cur->frames[i]->vb == vb && cur->frames[i]->submitted) cur->pics_done++;
    if (state == VB2_BUF_STATE_ERROR && cur)               /* (a frame: why, kept with it) */
        for (int i = 0; i < MAX_FRAMES; i++)
            if (cur->frames[i] && &cur->frames[i]->vb == vb)
                snprintf(cur->frames[i]->err, sizeof cur->frames[i]->err, "%.150s",
                         cur->err[0] ? cur->err : "The block failed the picture");
}
void hevcdec_job_done(struct v4l2_m2m_ctx *m2m, enum vb2_buffer_state state) { (void)m2m; if (cur) cur->job_state = (int)state; }
struct vb2_v4l2_buffer *hevcdec_src_remove(struct v4l2_m2m_ctx *m2m) { (void)m2m; return cur ? cur->cur_src : NULL; }
struct vb2_v4l2_buffer *hevcdec_dst_remove(struct v4l2_m2m_ctx *m2m) { (void)m2m; return cur ? cur->cur_dst : NULL; }

/* ---- the decoder ---- */

void hevcdec_config_init(hevcdec_config *c)
{
    memset(c, 0, sizeof *c);
    c->bit_depth = 8;
    c->cached_frames = 1;
}

const char *hevcdec_open_error(void) { return open_err; }
const char *hevcdec_error(const hevcdec *d) { return d ? d->err : open_err; }
void hevcdec_get_stats(const hevcdec *d, hevcdec_stats *s)
{
    hevcdec *w = (hevcdec *)d;                   /* (the guards checked now) */
    for (int k = 0; k < MAX_GUARDED; k++) if (w->guarded[k].p) guard_check(w, k);
    *s = d->stats;
    s->cached_frames = d->cached_frames;
    s->overruns = d->overruns;
    s->overrun_max = d->overrun_max;
    s->overrun_what = d->overrun_what;
    s->app_page_moves = d->hw ? hevcdec_hw_app_page_moves(d->hw) : 0;
    s->backend = d->lx ? HEVCDEC_BACKEND_LINUX : HEVCDEC_BACKEND_BLOCK;
    s->phys_low = s->phys_high = 0;
    if (d->hw) hevcdec_hw_phys_range(d->hw, &s->phys_low, &s->phys_high);   /* (0.1.19) */
    s->frames = 0;
    s->frames_bytes = 0;
    for (int i = 0; i < MAX_FRAMES; i++)
        if (d->frames[i]) { s->frames++; s->frames_bytes += d->frames[i]->vb.planes[0].length; }
}

static void claim_said(void *d, const char *t) { logf_(d, "A buffer: %s", t); }

int hevcdec_open(hevcdec **out, const hevcdec_config *c)
{
    hevcdec *d;
    struct v4l2_pix_format_mplane *f;
    *out = NULL;
    open_err[0] = 0;
    if (ON_WORKER(open_err)) return HEVCDEC_ERROR;
    if (cur) { snprintf(open_err, sizeof open_err, "The HEVC block is in use"); return HEVCDEC_ERROR; }
    if (c->width <= 0 || c->height <= 0 || c->width > 4096 || c->height > 4096) {
        snprintf(open_err, sizeof open_err, "%dx%d isn't a size the block decodes (up to 4096x4096)", c->width, c->height);
        return HEVCDEC_UNSUPPORTED;
    }
    if (c->bit_depth != 8 && c->bit_depth != 10) {
        snprintf(open_err, sizeof open_err, "%d-bit isn't a depth the block decodes (8 or 10)", c->bit_depth);
        return HEVCDEC_UNSUPPORTED;
    }
    {
        static int exit_set;
        if (!exit_set) { atexit(hevcdec_close_all); exit_set = 1; }
    }
    if (!(d = calloc(1, sizeof *d))) { snprintf(open_err, sizeof open_err, "Out of memory"); return HEVCDEC_ERROR; }
    memset(&d->flat, 16, sizeof d->flat);
    d->cfg = *c;
    {   /* (0.1.15) on RISC OS on Linux, Linux's rpivid (the block is Linux's there) */
        int r = hevcdec_lx_open(d, open_err, sizeof open_err);
        if (r < 0) { free(d); return HEVCDEC_ERROR; }
        if (r == 0) {
            cur = d;
            logf_(d, "hevcdec %s: Linux's rpivid (RISC OS on Linux): frames %ux%u (%s, 128-byte columns of %u lines), "
                  "%u bytes each, %s", HEVCDEC_VERSION, d->ctx.dst_fmt.width, d->ctx.dst_fmt.height,
                  c->bit_depth == 10 ? "10-bit NV12, 3 samples a word" : "NV12", d->ctx.dst_fmt.plane_fmt[0].bytesperline,
                  d->ctx.dst_fmt.plane_fmt[0].sizeimage, d->cached_frames ? "cacheable (cache hints)" : "write-combined");
            *out = d;
            return HEVCDEC_OK;
        }
        open_err[0] = 0;
    }
    if (hevcdec_hw_open(&d->hw, open_err, sizeof open_err)) { free(d); return HEVCDEC_ERROR; }
    hevcdec_hw_say(d->hw, claim_said, d);
    cur = d;
    d->dev.hw = d->hw;
    d->dev.cache_align = 64;
    d->dev.enable1 = RPIVID_P2BUF_COUNT;     /* (phase 1 ahead of phase 2 by as many PU/coefficient buffer sets) */
    d->ctx.dev = &d->dev;
    d->ctx.fh.m2m_ctx = &d->m2m;
    /* the output: NV12 in 128-byte columns (V4L2_PIX_FMT_NV12_COL128): width
       up to whole columns, height to 16, each column holding the luma rows
       then the chroma rows (rpivid_video.c's shape, the smallest it takes).
       10-bit (V4L2_PIX_FMT_NV12_10_COL128): three samples a 32-bit word, so
       96 a column's row; the width (in samples) up to whole columns */
    f = &d->ctx.dst_fmt;
    f->height = ALIGN((unsigned)c->height, 16);
    f->plane_fmt[0].bytesperline = f->height * 3 / 2;
    if (c->bit_depth == 10) {
        f->pixelformat = V4L2_PIX_FMT_NV12_10_COL128;
        f->width = ALIGN(((unsigned)c->width + 2) / 3, 32) * 3;
        f->plane_fmt[0].sizeimage = f->plane_fmt[0].bytesperline * f->width * 4 / 3;
    } else {
        f->pixelformat = V4L2_PIX_FMT_NV12_COL128;
        f->width = ALIGN((unsigned)c->width, 128);
        f->plane_fmt[0].sizeimage = f->plane_fmt[0].bytesperline * f->width;
    }
    d->ctx.dst_fmt_set = 1;
    opens++;                                 /* (0.1.24) frames kept that aren't this film's size: given back now */
    for (int k = 0; k < MAX_KEPT; k++)
        if (kept[k].p && kept[k].frame && kept[k].bytes != whole_pages(((f->plane_fmt[0].sizeimage + 63) & ~63u) + GUARD)) kept_drop(k);
    /* (the block's interrupts: both phases' bits latched, any pending cleared) */
    hevcdec_hw_ictrl_write(d->hw, ARG_IC_ICTRL_ACTIVE1_EN_SET | ARG_IC_ICTRL_ACTIVE2_EN_SET);
    hevcdec_hw_ictrl_write(d->hw, hevcdec_hw_ictrl(d->hw) & ~ARG_IC_ICTRL_SET_ZERO_MASK);
    if (rpivid_dec_ops_h265.start(&d->ctx)) {
        snprintf(open_err, sizeof open_err, "%s", d->err[0] ? d->err : "No memory for the block's buffers");
        hevcdec_close(d);
        return HEVCDEC_ERROR;
    }
    d->started = 1;
    d->cached_frames = c->cached_frames && hevcdec_hw_can_cache(d->hw);
    logf_(d, "hevcdec %s: frames %ux%u (%s, 128-byte columns of %u lines), %u bytes each, %s%s", HEVCDEC_VERSION,
          f->width, f->height, c->bit_depth == 10 ? "10-bit NV12, 3 samples a word" : "NV12", f->plane_fmt[0].bytesperline, f->plane_fmt[0].sizeimage,
          d->cached_frames ? "cacheable" : c->cached_frames ? "not cacheable (no cache maintenance)" : "not cacheable",
          c->no_clear_frames ? ", not cleared when made" : "");
    *out = d;
    return HEVCDEC_OK;
}

hevcdec_frame *hevcdec_frame_new(hevcdec *d)
{
    hevcdec_frame *fr;
    int i;
    if (ON_WORKER(d->err)) return NULL;
    reap(d);
    for (i = 0; i < MAX_FRAMES && d->frames[i]; i++) {}
    if (i == MAX_FRAMES) { fail(d, "More than %d frames", MAX_FRAMES); return NULL; }
    if (!(fr = calloc(1, sizeof *fr))) { fail(d, "Out of memory"); return NULL; }
    fr->vb.vb2_buf.index = (unsigned)i;
    fr->d = d;
    fr->vb.vb2_buf.num_planes = 1;
    fr->vb.planes[0].length = d->ctx.dst_fmt.plane_fmt[0].sizeimage;
    fr->cached = d->cached_frames;
    fr->cap = -1;
    if (d->lx) {                             /* (0.1.15) one of the driver's CAPTURE buffers */
        if (hevcdec_lx_frame_new(d, fr)) { free(fr); return NULL; }
        d->frames[i] = fr;
        return fr;
    }
    if (!(fr->vb.vaddr = dma_get(d, fr->vb.planes[0].length, &fr->vb.addr, frame_what,
                                 (fr->cached ? HEVCDEC_HW_CACHED : 0) | (d->cfg.no_clear_frames ? HEVCDEC_HW_NO_CLEAR : 0)))) {
        free(fr);
        fail(d, "No contiguous memory for a %u byte frame", (unsigned)d->ctx.dst_fmt.plane_fmt[0].sizeimage);
        return NULL;
    }
    {                                        /* (0.1.22) for hevcdec_frame_buffer */
        static uint32_t gen;
        fr->gen = ++gen;
        fr->b_col = d->ctx.dst_fmt.plane_fmt[0].bytesperline * 128u;
        fr->b_coff = d->ctx.dst_fmt.height * 128u;
        fr->b_ten = d->cfg.bit_depth == 10;
    }
    d->frames[i] = fr;
    return fr;
}

int hevcdec_frame_buffer(const hevcdec_frame *f, hevcdec_buffer *b)
{
    if (!f || !b) return HEVCDEC_ERROR;
    if (!f->d || f->d->lx || !f->vb.vaddr) return HEVCDEC_UNSUPPORTED;   /* (Linux's rpivid: its own memory) */
    b->base = f->vb.vaddr;
    b->size = (uint32_t)((((f->vb.planes[0].length + 63) & ~(size_t)63) + GUARD + 4095) & ~(size_t)4095);
    b->phys = (uint32_t)f->vb.addr;
    b->id = f->gen;
    b->cached = f->cached;
    b->col_stride = f->b_col;
    b->c_off = f->b_coff;
    b->ten = f->b_ten;
    return HEVCDEC_OK;
}

/* (0.1.13) frees the frames hevcdec_frame_free left for later, once every
   picture given to the block before then has finished (it may have been a
   reference of one of them, or that picture's destination), or the block
   has nothing at all. Not while the decoder is dead: the block may still
   be at work, as for hevcdec_close. */
static int idle(const hevcdec *d);
static void reap(hevcdec *d)
{
    if (!d->frees_pending || d->dead) return;
    for (int i = 0; i < MAX_FRAMES; i++) {
        hevcdec_frame *f = d->frames[i];
        if (!f || !f->free_pending || ((int)(d->pics_done - f->free_after) < 0 && !idle(d))) continue;
        if (d->lx) hevcdec_lx_frame_gone(d, f);   /* (0.1.15: its buffer kept for the next frame_new) */
        else dma_put(d, f->vb.vaddr);
        free(f);
        d->frames[i] = NULL;
        d->frees_pending--;
        d->stats.frames_freed++;
    }
}

static void frame_free_deferred(void *f) { hevcdec_frame_free(((hevcdec_frame *)f)->d, f); }
int hevcdec_frame_free(hevcdec *d, hevcdec_frame *f)
{
    int i;
    if (!d || !f) return HEVCDEC_OK;
    for (i = 0; i < MAX_FRAMES && d->frames[i] != f; i++) {}
    if (i == MAX_FRAMES || f->free_pending) return fail(d, "hevcdec_frame_free: not one of this decoder's frames, or freed already");
    if (hevcdec_hw_on_worker()) {            /* (0.1.21) freed on core 0 */
        if (core0_defer(&deferred, frame_free_deferred, f)) return fail(d, "hevcdec_frame_free: no memory to free it on core 0");
        return HEVCDEC_OK;
    }
    f->free_pending = 1;
    f->prepared = 0;                         /* (0.1.18) */
    f->free_after = d->pics_given;
    d->frees_pending++;
    reap(d);
    return HEVCDEC_OK;
}

/* ---- the two phases: claims, completions (polled), waiting ---- */

static void kick(struct rpivid_dev *dev, int ph)
{
    for (;;) {
        struct rpivid_hw_irq_ent **q = ph == 1 ? &dev->q1 : &dev->q2, *e = *q;
        int *busy = ph == 1 ? &dev->busy1 : &dev->busy2;
        if (*busy || !e || (ph == 1 && dev->enable1 <= 0)) return;
        *q = e->next;
        *busy = 1;
        if (ph == 1) dev->enable1--;
        if (ph == 1) { dev->p1_cb = NULL; dev->t1 = hevcdec_hw_now_cs(); }
        else { dev->p2_cb = NULL; dev->t2 = hevcdec_hw_now_cs(); }
        e->cb(dev, e->v);                                /* (starts the phase, arming its callback) */
        if (!(ph == 1 ? dev->p1_cb : dev->p2_cb)) *busy = 0;   /* (didn't start: let go of) */
    }
}

void hevcdec_claim(struct rpivid_dev *dev, int phase, struct rpivid_hw_irq_ent *ient, rpivid_irq_callback cb, void *v)
{
    struct rpivid_hw_irq_ent **q = phase == 1 ? &dev->q1 : &dev->q2;
    ient->cb = cb;
    ient->v = v;
    ient->next = NULL;
    while (*q) q = &(*q)->next;
    *q = ient;
    kick(dev, phase);
}

void hevcdec_enable1(struct rpivid_dev *dev, int n)
{
    dev->enable1 += n;
    kick(dev, 1);
}

/* a phase seen finished: its callback (which may start it again: phase 1
   with bigger buffers), then the next claim */
static void finished(hevcdec *d, int ph)
{
    struct rpivid_dev *dev = &d->dev;
    rpivid_irq_callback cb = ph == 1 ? dev->p1_cb : dev->p2_cb;
    void *v = ph == 1 ? dev->p1_v : dev->p2_v;
    uint32_t now = hevcdec_hw_now_cs();
    if (ph == 1) { dev->p1_cb = NULL; d->stats.cs_phase1 += now - dev->t1; }
    else { dev->p2_cb = NULL; d->stats.cs_phase2 += now - dev->t2; }
    cb(dev, v);
    if (ph == 1 && dev->p1_cb) { d->stats.phase1_retries++; dev->t1 = hevcdec_hw_now_cs(); return; }
    if (ph == 2 && dev->p2_cb) { dev->t2 = hevcdec_hw_now_cs(); return; }
    if (ph == 1) dev->busy1 = 0; else dev->busy2 = 0;
    kick(dev, ph);
}

/* what's finished, done with; 0, or -1 if a phase has run too long (the
   decoder is then dead: the block may still be at work, and writing to
   memory, so nothing more is given to it and nothing it has is freed) */
static int poll_phases(hevcdec *d)
{
    struct rpivid_dev *dev = &d->dev;
    uint32_t ictrl = hevcdec_hw_ictrl(d->hw), now;
    if (ictrl & (ARG_IC_ICTRL_ACTIVE1_INT_SET | ARG_IC_ICTRL_ACTIVE2_INT_SET))
        hevcdec_hw_ictrl_write(d->hw, ictrl & ~ARG_IC_ICTRL_SET_ZERO_MASK);   /* (the latched bits cleared) */
    if ((ictrl & ARG_IC_ICTRL_ACTIVE2_INT_SET) && dev->p2_cb) finished(d, 2);
    if ((ictrl & ARG_IC_ICTRL_ACTIVE1_INT_SET) && dev->p1_cb) finished(d, 1);
    now = hevcdec_hw_now_cs();
    if ((dev->p1_cb && now - dev->t1 > WAIT_CS) || (dev->p2_cb && now - dev->t2 > WAIT_CS)) {
        int p1 = dev->p1_cb && now - dev->t1 > WAIT_CS;
        d->dead = 1;
        dev->p1_cb = dev->p2_cb = NULL;
        fail(d, "Phase %d didn't finish in %d cs (ictrl &%08X, status &%08X): restart the machine before "
             "decoding again", p1 ? 1 : 2, WAIT_CS, (unsigned)ictrl,
             (unsigned)hevcdec_hw_read(d->hw, p1 ? RPI_STATUS : RPI_STATUS2));
        return -1;
    }
    return 0;
}

/* (0.1.15) what's finished, seen: the block's phases, or the driver's buffers back */
static int poll_any(hevcdec *d)
{
    return d->lx ? hevcdec_lx_poll(d) : poll_phases(d);
}

static int idle(const hevcdec *d)
{
    if (d->lx) return hevcdec_lx_idle(d);
    return !d->dev.busy1 && !d->dev.busy2 && !d->dev.q1 && !d->dev.q2;
}

/* polls until done(d, arg); HEVCDEC_OK, or HEVCDEC_ERROR (d->err) */
static int wait_for(hevcdec *d, int (*done)(hevcdec *, void *), void *arg)
{
    uint32_t t0 = hevcdec_hw_now_cs();
    int r = HEVCDEC_OK;
    if (!done(d, arg)) d->stats.waits++;
    while (!done(d, arg)) {
        if (d->dead || poll_phases(d)) { r = HEVCDEC_ERROR; break; }
        if (!done(d, arg) && idle(d)) { r = fail(d, "The decode stopped: no phase running"); break; }
    }
    d->stats.cs_wait += hevcdec_hw_now_cs() - t0;
    return r;
}

static int frame_finished(hevcdec *d, void *f) { (void)d; return !((hevcdec_frame *)f)->submitted || ((hevcdec_frame *)f)->vb.state; }
static int room_for_one(hevcdec *d, void *a) { (void)a; return atomic_read(&d->ctx.p1out) < RPIVID_P1BUF_COUNT; }
static int all_done(hevcdec *d, void *a) { (void)a; return idle(d); }

int hevcdec_frame_wait(hevcdec *d, hevcdec_frame *f)
{
    if (ON_WORKER(d->err)) return HEVCDEC_ERROR;
    if ((d->lx ? hevcdec_lx_wait(d, f) : wait_for(d, frame_finished, f)) != HEVCDEC_OK) return HEVCDEC_ERROR;
    if (!f->submitted) return HEVCDEC_OK;
    if (f->vb.state != VB2_BUF_STATE_DONE) return fail(d, "%s", f->err[0] ? f->err : "The block failed the picture");
    return HEVCDEC_OK;
}

int hevcdec_finish(hevcdec *d)
{
    int r;
    if (ON_WORKER(d->err)) return HEVCDEC_ERROR;
    r = d->lx ? hevcdec_lx_wait(d, NULL) : wait_for(d, all_done, NULL);
    reap(d);
    return r;
}

/* (0.1.10) What Linux's control core and the V4L2 request API check
   before rpivid sees a picture (rpivid indexes 16-entry arrays with these,
   and reads each slice's bytes): NULL, or why the picture is refused */
static const char *bad_picture(const hevcdec_picture *pic)
{
    static char why[96];
    const struct v4l2_ctrl_hevc_decode_params *dec = pic->dec;
    if (dec->num_active_dpb_entries > V4L2_HEVC_DPB_ENTRIES_NUM_MAX || dec->num_poc_st_curr_before > V4L2_HEVC_DPB_ENTRIES_NUM_MAX ||
        dec->num_poc_st_curr_after > V4L2_HEVC_DPB_ENTRIES_NUM_MAX || dec->num_poc_lt_curr > V4L2_HEVC_DPB_ENTRIES_NUM_MAX) {
        snprintf(why, sizeof why, "%u references (DPB entries; at most %d)", dec->num_active_dpb_entries,
                 V4L2_HEVC_DPB_ENTRIES_NUM_MAX);
        return why;
    }
    for (unsigned i = 0; i < pic->nslices; i++) {
        const struct v4l2_ctrl_hevc_slice_params *sp = pic->slices[i].params;
        unsigned n0 = sp->num_ref_idx_l0_active_minus1 + 1u, n1 = sp->num_ref_idx_l1_active_minus1 + 1u;
        /* (a data_byte_offset past bit_size rpivid refuses itself) */
        if (!pic->slices[i].data || (sp->bit_size + 7) / 8 > pic->slices[i].size) {
            snprintf(why, sizeof why, "slice %u: %u bits in %u bytes", i, (unsigned)sp->bit_size,
                     (unsigned)pic->slices[i].size);
            return why;
        }
        if (sp->slice_type == V4L2_HEVC_SLICE_TYPE_I) continue;
        if (n0 > V4L2_HEVC_DPB_ENTRIES_NUM_MAX || n1 > V4L2_HEVC_DPB_ENTRIES_NUM_MAX ||
            sp->collocated_ref_idx >= V4L2_HEVC_DPB_ENTRIES_NUM_MAX) {
            snprintf(why, sizeof why, "slice %u: %u and %u references (at most %d)", i, n0, n1, V4L2_HEVC_DPB_ENTRIES_NUM_MAX);
            return why;
        }
        for (unsigned k = 0; k < n0 || (sp->slice_type == V4L2_HEVC_SLICE_TYPE_B && k < n1); k++)
            if ((k < n0 && sp->ref_idx_l0[k] >= dec->num_active_dpb_entries) ||
                (sp->slice_type == V4L2_HEVC_SLICE_TYPE_B && k < n1 && sp->ref_idx_l1[k] >= dec->num_active_dpb_entries)) {
                snprintf(why, sizeof why, "slice %u: a reference not among the %u DPB entries", i, dec->num_active_dpb_entries);
                return why;
            }
    }
    return NULL;
}

int hevcdec_decode(hevcdec *d, const hevcdec_picture *pic, hevcdec_frame *f, uint64_t number)
{
    struct vb2_v4l2_buffer *src;
    size_t *cap_p;
    const struct v4l2_ctrl_hevc_sps *sps = pic->sps;
    const struct v4l2_ctrl_hevc_scaling_matrix *scaling = pic->scaling;
    if (ON_WORKER(d->err)) return HEVCDEC_ERROR;
    if (d->dead)
        return fail(d, d->lx ? "Linux's rpivid stopped: close the decoder and open another"
                             : "The block didn't finish a picture: restart the machine before decoding again");
    d->err[0] = 0;
    reap(d);
    if (sps->chroma_format_idc != 1 || sps->bit_depth_luma_minus8 != sps->bit_depth_chroma_minus8 ||
        sps->bit_depth_luma_minus8 + 8 != d->cfg.bit_depth)
        return fail(d, "Chroma format %u, %u-bit (chroma %u-bit): this decoder is for %d-bit 4:2:0", sps->chroma_format_idc,
                    sps->bit_depth_luma_minus8 + 8u, sps->bit_depth_chroma_minus8 + 8u, d->cfg.bit_depth),
               HEVCDEC_UNSUPPORTED;
    if (sps->pic_width_in_luma_samples > d->ctx.dst_fmt.width || sps->pic_height_in_luma_samples > d->ctx.dst_fmt.height)
        return fail(d, "%ux%u is bigger than the frames (%ux%u)", sps->pic_width_in_luma_samples,
                    sps->pic_height_in_luma_samples, d->ctx.dst_fmt.width, d->ctx.dst_fmt.height), HEVCDEC_UNSUPPORTED;
    if (!pic->nslices) return fail(d, "A picture with no slices");
    {
        const char *why = bad_picture(pic);
        if (why) return fail(d, "Not a picture the block can be given: %s", why);
    }
    if ((sps->flags & V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED) && !pic->scaling)
        return fail(d, "Scaling lists enabled but none given");
    if (!(sps->flags & V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED)) {
        d->sps_flat = *sps;
        d->sps_flat.flags |= V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED;
        sps = &d->sps_flat;
        scaling = &d->flat;
    }
    f->prepared = 0;                         /* (0.1.18: given to be decoded again: not for the _only conversions) */
    if (d->lx) return hevcdec_lx_decode(d, pic, sps, scaling, f, number);   /* (0.1.15) */
    /* the frame finished with (if it was being decoded), and room for one
       more picture (as Linux's driver: each of rpivid's bitstream copies,
       and so each of our slice buffers, free again) */
    if (hevcdec_frame_wait(d, f) != HEVCDEC_OK && d->dead) return HEVCDEC_ERROR;
    if (d->pic_w && (sps->pic_width_in_luma_samples != d->pic_w || sps->pic_height_in_luma_samples != d->pic_h)) {
        /* (0.1.10) a new picture size (at an IRAP picture: nothing earlier is referred to): rpivid's
           buffers for the motion vectors and the bitstream copies are sized for the size they were
           made at, and reused, so it's restarted - as Linux's driver is (streaming off and on) */
        if (hevcdec_finish(d) != HEVCDEC_OK) return HEVCDEC_ERROR;
        logf_(d, "The picture size changed (%ux%u to %ux%u): rpivid restarted", d->pic_w, d->pic_h,
              (unsigned)sps->pic_width_in_luma_samples, (unsigned)sps->pic_height_in_luma_samples);
        rpivid_dec_ops_h265.stop(&d->ctx);
        d->started = 0;
        if (rpivid_dec_ops_h265.start(&d->ctx))
            return fail(d, "%s", d->err[0] ? d->err : "No memory for the block's buffers"), HEVCDEC_ERROR;
        d->started = 1;
    }
    d->pic_w = sps->pic_width_in_luma_samples;
    d->pic_h = sps->pic_height_in_luma_samples;
    if (wait_for(d, room_for_one, NULL) != HEVCDEC_OK) return HEVCDEC_ERROR;
    d->err[0] = 0;
    src = &d->srcs[d->src_next];             /* (the next slot only once this picture is the block's: a */
    cap_p = &d->src_caps[d->src_next];       /* picture refused here never reaches phase 1, so keeps none) */
    f->used = 1;
    f->submitted = 0;
    f->clean = 0;                            /* (the block writes it again: invalidated before it's next read) */
    f->clean_all_cores = 0;
    f->err[0] = 0;
    f->vb.timestamp = number;
    f->vb.state = 0;
    for (unsigned i = 0; i < pic->nslices; i++) {
        const hevcdec_slice *sl = &pic->slices[i];
        struct rpivid_run run;
        if (sl->size > *cap_p) {
            size_t cap = sl->size < 65536 ? 65536 : sl->size * 2;
            if (src->vaddr) dma_put(d, src->vaddr);
            *cap_p = 0;
            if (!(src->vaddr = dma_get(d, cap, &src->addr, "a slice buffer", 0)))
                return fail(d, "No contiguous memory for a %u byte slice", (unsigned)sl->size);
            *cap_p = cap;
        }
        memcpy(src->vaddr, sl->data, sl->size);
        src->vb2_buf.num_planes = 1;
        src->planes[0].length = (unsigned)*cap_p;
        src->planes[0].bytesused = (unsigned)sl->size;
        src->flags = i + 1 < pic->nslices ? V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF : 0;
        src->state = 0;
        memset(&run, 0, sizeof run);
        run.src = src;
        run.dst = &f->vb;
        run.h265.slice_ents = 1;
        run.h265.sps = sps;
        run.h265.pps = pic->pps;
        run.h265.dec = pic->dec;
        run.h265.slice_params = sl->params;
        run.h265.scaling_matrix = scaling;
        d->cur_src = src;
        d->cur_dst = &f->vb;
        d->job_state = 0;
        rpivid_dec_ops_h265.setup(&d->ctx, &run);
        rpivid_dec_ops_h265.trigger(&d->ctx);
        if (d->job_state == VB2_BUF_STATE_ERROR || f->vb.state == VB2_BUF_STATE_ERROR) {
            char why[256];
            snprintf(why, sizeof why, "%s", d->err[0] ? d->err : "refused");
            if (src->flags) {                   /* (a slice before the last: the picture ended, so its */
                src->flags = 0;                 /* decode environment is let go of, not left for the next) */
                rpivid_dec_ops_h265.setup(&d->ctx, &run);
                rpivid_dec_ops_h265.trigger(&d->ctx);
            }
            return fail(d, "Slice %u: %s", i, why);
        }
    }
    f->submitted = 1;
    d->pics_given++;
    d->src_next = (d->src_next + 1) % RPIVID_P1BUF_COUNT;
    d->stats.pictures++;
    if (d->cfg.pipelined) return poll_phases(d) ? HEVCDEC_ERROR : HEVCDEC_OK;
    return hevcdec_frame_wait(d, f);
}

/* (NV12 in 128-byte columns: column k holds x 128k..128k+127; its luma
   rows, 128 bytes each, then from row height (the frames' 16-aligned
   height) its chroma rows, U and V interleaved.) A cacheable frame is
   cleaned and invalidated first: the block wrote it behind the cache,
   which may hold lines of what was there before (read, or fetched
   ahead). The copying is hevcdec_conv.c's (NEON). */
/* the frame ready to read: its picture decoded, the caches cleaned and invalidated */
static const uint8_t *frame_ready_(hevcdec *d, const hevcdec_frame *f, int all_cores)
{
    const uint8_t *b = f->vb.vaddr;
    hevcdec_frame *fw = (hevcdec_frame *)f;
    if (f->submitted && !f->vb.state) {      /* (still being decoded: waited for, and counted) */
        uint32_t t0 = hevcdec_hw_now_cs();
        hevcdec_frame_wait(d, fw);
        d->stats.convert_waits++;
        d->stats.cs_convert_wait += hevcdec_hw_now_cs() - t0;
    }
    if (f->submitted && !f->vb.state) {      /* (0.1.10) the decoder stopped with the block still at it: the */
        fail(d, "The picture wasn't finished: not converted");   /* frame may still be being written */
        return NULL;
    }
    if (f->cached && !f->clean) {            /* (0.1.11) once after the block wrote it, not every conversion: the */
        uint32_t t0 = hevcdec_hw_now_cs();   /* program only reads the frame, so nothing it caches goes stale */
        if (all_cores) hevcdec_hw_cache_clean_inv_all_cores(d->hw, b, f->vb.planes[0].length);
        else hevcdec_hw_cache_clean_inv(d->hw, b, f->vb.planes[0].length);
        d->stats.cs_cache += hevcdec_hw_now_cs() - t0;
        d->stats.cache_cleans++;
        fw->clean = 1;
    }
    return b;
}

static const uint8_t *frame_ready(hevcdec *d, const hevcdec_frame *f) { return frame_ready_(d, f, 0); }

int hevcdec_frame_done(hevcdec *d, const hevcdec_frame *f)
{
    if (ON_WORKER(d->err)) return HEVCDEC_ERROR;
    if (!d->dead) { poll_any(d); reap(d); }
    return !f->submitted || f->vb.state != 0 || d->dead;
}

/* (0.1.18) for converting on another thread: on the decoder's own thread, f's picture finished
   (without waiting), the cache cleaned and invalidated, and the geometry kept in the frame */
int hevcdec_frame_prepare(hevcdec *d, const hevcdec_frame *f)
{
    hevcdec_frame *fw = (hevcdec_frame *)f;
    if (d && ON_WORKER(d->err)) return HEVCDEC_ERROR;
    if (!d || !f || f->d != d || f->free_pending) return fail(d, "hevcdec_frame_prepare: not one of this decoder's frames"),
                                                         HEVCDEC_ERROR;
    if (!f->used) return fail(d, "hevcdec_frame_prepare: nothing decoded into this frame"), HEVCDEC_ERROR;
    if (!hevcdec_frame_done(d, f)) return 0;
    if (f->vb.state == VB2_BUF_STATE_ERROR) return fail(d, "%s", f->err[0] ? f->err : "The block failed the picture"),
                                                   HEVCDEC_ERROR;
    /* (done, so no wait. The clean by address: another core may read it. One already cleaned the
       ordinary way (a conversion here first) is cleaned again, as another core may hold old lines) */
    if (f->cached && f->clean && !f->clean_all_cores) fw->clean = 0;
    if (!frame_ready_(d, f, 1)) return HEVCDEC_ERROR;
    fw->clean_all_cores = 1;
    fw->p_col = (size_t)d->ctx.dst_fmt.plane_fmt[0].bytesperline * 128;
    fw->p_coff = (size_t)d->ctx.dst_fmt.height * 128;
    fw->p_ten = d->cfg.bit_depth == 10;
    fw->p_w = (int)d->ctx.dst_fmt.width;
    fw->p_h = (int)d->ctx.dst_fmt.height;
    __sync_synchronize();                    /* (all of that seen before prepared is) */
    fw->prepared = 1;
    return 1;
}

/* (0.1.18) the conversions for any thread: a prepared frame, nothing of the decoder touched */
static int only(const hevcdec_frame *f, void *const planes[3], const int strides[3], int bits, int x0, int y0, int w,
                int h, int halved)
{
    const long long k = halved ? 2 : 1;
    if (!f || !f->prepared) return HEVCDEC_ERROR;
    __sync_synchronize();
    if (x0 < 0 || y0 < 0 || w < 1 || h < 1 || (x0 & (halved ? 3 : 1)) || (y0 & 1) || x0 + k * w > f->p_w ||
        y0 + k * h > f->p_h || (bits == 16 && !f->p_ten))
        return HEVCDEC_UNSUPPORTED;
    if (halved) hevcdec_conv_half(f->vb.vaddr, f->p_col, f->p_coff, f->p_ten, (uint8_t *const *)planes, strides, x0, y0, w,
                                  h, NULL);
    else hevcdec_conv(f->vb.vaddr, f->p_col, f->p_coff, f->p_ten, planes, strides, bits, x0, y0, w, h, NULL);
    return HEVCDEC_OK;
}

int hevcdec_frame_to_i420_only(const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x, int y, int w,
                               int h)
{
    void *p[3] = { planes[0], planes[1], planes[2] };
    return only(f, p, strides, 8, x, y, w, h, 0);
}

int hevcdec_frame_to_i420_16_only(const hevcdec_frame *f, uint16_t *const planes[3], const int strides[3], int x, int y,
                                  int w, int h)
{
    void *p[3] = { planes[0], planes[1], planes[2] };
    return only(f, p, strides, 16, x, y, w, h, 0);
}

int hevcdec_frame_to_i420_half_only(const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x, int y,
                                    int w, int h)
{
    void *p[3] = { planes[0], planes[1], planes[2] };
    return only(f, p, strides, 8, x, y, w, h, 1);
}

/* (between columns of a conversion: a phase that has finished is seen, and
   the next one started, so the block works on while the program copies) */
static void conv_tick(void *arg)
{
    hevcdec *d = arg;
    if (!d->dead) poll_any(d);
}

/* (0.1.10) the window inside the frame: x, y even (halved: x a multiple of
   4), w x h (halved: 2w x 2h) from it; 0, or HEVCDEC_UNSUPPORTED (said) */
static int window_bad(hevcdec *d, int x0, int y0, int w, int h, int half)
{
    const long long fw = d->ctx.dst_fmt.width, fh = d->ctx.dst_fmt.height, k = half ? 2 : 1;   /* (64-bit: no wrapping) */
    if (x0 < 0 || y0 < 0 || w < 1 || h < 1 || (x0 & (half ? 3 : 1)) || (y0 & 1) || x0 + k * w > fw || y0 + k * h > fh)
        return fail(d, "%s %dx%d from %d,%d: outside the %lldx%lld frame, or not from an even place (halving: x a "
                    "multiple of 4)", half ? "Halving" : "Converting", w, h, x0, y0, fw, fh), HEVCDEC_UNSUPPORTED;
    return 0;
}

static int convert(hevcdec *d, const hevcdec_frame *f, void *const planes[3], const int strides[3], int bits, int x0,
                   int y0, int w, int h, int way)
{
    const size_t col = (size_t)d->ctx.dst_fmt.plane_fmt[0].bytesperline * 128, c_off = (size_t)d->ctx.dst_fmt.height * 128;
    hevcdec_conv_opts o;
    const uint8_t *b;
    if (ON_WORKER(d->err)) return HEVCDEC_ERROR;
    if (window_bad(d, x0, y0, w, h, 0)) return HEVCDEC_UNSUPPORTED;
    if (!(b = frame_ready(d, f))) return HEVCDEC_ERROR;
    o.way = way;
    o.tick = conv_tick;
    o.arg = d;
    if (!d->dead) poll_any(d);
    hevcdec_conv(b, col, c_off, d->cfg.bit_depth == 10, planes, strides, bits, x0, y0, w, h, &o);
    return HEVCDEC_OK;
}

int hevcdec_frame_to_i420(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x0,
                          int y0, int w, int h)
{
    void *p[3] = { planes[0], planes[1], planes[2] };
    return convert(d, f, p, strides, 8, x0, y0, w, h, HEVCDEC_CONV_COLUMNS);
}

int hevcdec_frame_to_i420_16(hevcdec *d, const hevcdec_frame *f, uint16_t *const planes[3], const int strides[3], int x0,
                             int y0, int w, int h)
{
    void *p[3] = { planes[0], planes[1], planes[2] };
    if (d->cfg.bit_depth != 10) return fail(d, "16-bit samples are for a 10-bit decoder"), HEVCDEC_UNSUPPORTED;
    return convert(d, f, p, strides, 16, x0, y0, w, h, HEVCDEC_CONV_COLUMNS);
}

hevcdec *hevcdec_frame_decoder(const hevcdec_frame *f) { return f ? f->d : NULL; }

int hevcdec_frame_export(hevcdec *d, const hevcdec_frame *f, hevcdec_export *e)
{
    if (ON_WORKER(d->err)) return HEVCDEC_ERROR;
    if (!d->lx) return fail(d, "Frames are Linux dmabufs only with Linux's rpivid (RISC OS on Linux)"), HEVCDEC_UNSUPPORTED;
    if (hevcdec_frame_wait(d, (hevcdec_frame *)f) != HEVCDEC_OK) return HEVCDEC_ERROR;
    return hevcdec_lx_export(d, f, e);
}

static int half(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x0, int y0, int w,
                int h, int way);

int hevcdec_frame_to_i420_half(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x0,
                               int y0, int w, int h)
{
    return half(d, f, planes, strides, x0, y0, w, h, HEVCDEC_CONV_COLUMNS);
}

static int half(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x0, int y0, int w,
                int h, int way)
{
    const size_t col = (size_t)d->ctx.dst_fmt.plane_fmt[0].bytesperline * 128, c_off = (size_t)d->ctx.dst_fmt.height * 128;
    hevcdec_conv_opts o;
    const uint8_t *b;
    if (ON_WORKER(d->err)) return HEVCDEC_ERROR;
    if (window_bad(d, x0, y0, w, h, 1)) return HEVCDEC_UNSUPPORTED;
    if (!(b = frame_ready(d, f))) return HEVCDEC_ERROR;
    o.way = way;
    o.tick = conv_tick;
    o.arg = d;
    if (!d->dead) poll_any(d);
    hevcdec_conv_half(b, col, c_off, d->cfg.bit_depth == 10, planes, strides, x0, y0, w, h, &o);
    return HEVCDEC_OK;
}

int hevcdec_convert_benchmark(hevcdec *d, const hevcdec_frame *f, void *const planes[3], const int strides[3], int bits,
                              int x0, int y0, int w, int h, int way, int n, unsigned *cs)
{
    uint32_t t0;
    int r;
    if (way < 0 || way >= HEVCDEC_CONV_WAYS || (way == HEVCDEC_CONV_TEMP && d->cfg.bit_depth != 10) ||
        (bits != 0 && bits != 8 && bits != 16) || (bits == 16 && d->cfg.bit_depth != 10) || n < 1 ||
        (bits == 0 && way != HEVCDEC_CONV_COLUMNS && way != HEVCDEC_CONV_ROWS))
        return HEVCDEC_UNSUPPORTED;
    hevcdec_frame_wait(d, (hevcdec_frame *)f);
    t0 = hevcdec_hw_now_cs();
    for (int i = 0; i < n; i++)
        if ((r = bits ? convert(d, f, planes, strides, bits, x0, y0, w, h, way)
                      : half(d, f, (uint8_t *const *)planes, strides, x0, y0, w, h, way)) != HEVCDEC_OK)
            return r;
    *cs = hevcdec_hw_now_cs() - t0;
    return HEVCDEC_OK;
}

/* (0.1.14) the decoder still open (there is at most one) closed, its
   frames with it: run at exit (atexit, from the first hevcdec_open), or by
   a program's own handler for the signals that end it */
static void close_all_deferred(void *x) { (void)x; hevcdec_close_all(); }
void hevcdec_close_all(void)
{
    size_t max = keep_max;
    if (ON_WORKER(open_err)) { core0_defer(&deferred, close_all_deferred, NULL); return; }
    keep_max = 0;                            /* (0.1.24) what's kept goes too: nothing else would free it */
    if (cur) {
        cur->cfg.log = NULL;                 /* (its handle may be gone) */
        hevcdec_close(cur);
    }
    kept_trim(0);
    keep_max = max;
}

int hevcdec_keep_buffers(size_t max_bytes)
{
    if (ON_WORKER(open_err)) return HEVCDEC_ERROR;
    keep_max = max_bytes;
    kept_trim(max_bytes);
    return HEVCDEC_OK;
}

size_t hevcdec_kept_bytes(void) { return kept_total; }

static void close_deferred(void *d) { hevcdec_close(d); }
void hevcdec_no_log(hevcdec *d) { if (d) __atomic_store_n(&d->cfg.log, NULL, __ATOMIC_RELAXED); }

void hevcdec_close(hevcdec *d)
{
    if (!d) return;
    if (hevcdec_hw_on_worker()) { hevcdec_no_log(d); core0_defer(&deferred, close_deferred, d); return; }   /* (0.1.21) closed on core 0;
                                                 (0.1.24) no log: its handle may be gone by then */
    if (d->lx) {                             /* (0.1.15) Linux's driver: its buffers go with its files */
        hevcdec_lx_close(d);
        for (int i = 0; i < MAX_FRAMES; i++) free(d->frames[i]);
        if (cur == d) cur = NULL;
        free(d);
        return;
    }
    if (!d->dead && !idle(d)) hevcdec_finish(d);   /* (pictures still being decoded: finished first) */
    if (d->dead) {                           /* (the block may still write to its buffers: they stay) */
        logf_(d, "Closed after a phase didn't finish: the block's memory is left (restart the machine)");
        kept_trim(0);                        /* (0.1.24) kept before it died: finished with, and no use now */
        hevcdec_hw_close(d->hw, 1);
        if (cur == d) cur = NULL;
        free(d);
        return;
    }
    {                                        /* (2 cs for anything the block still has in flight) */
        uint32_t t0 = hevcdec_hw_now_cs();
        while (hevcdec_hw_now_cs() - t0 < 2) {}
        logf_(d, "Closing: interrupt control &%08X", (unsigned)hevcdec_hw_ictrl(d->hw));
    }
    if (d->started) rpivid_dec_ops_h265.stop(&d->ctx);
    for (int i = 0; i < MAX_FRAMES; i++)
        if (d->frames[i]) {
            dma_put(d, d->frames[i]->vb.vaddr);
            free(d->frames[i]);
        }
    for (int i = 0; i < RPIVID_P1BUF_COUNT; i++) if (d->srcs[i].vaddr) dma_put(d, d->srcs[i].vaddr);
    for (int k = 0; k < RPIVID_DEC_ENV_COUNT; k++) if (d->cmds[k].p) dma_put(d, d->cmds[k].p);
    for (int k = 0; k < MAX_KEPT; k++)       /* (0.1.24) kept from before it, and no use to it: given back */
        if (kept[k].p && kept[k].opens != opens) kept_drop(k);
    hevcdec_hw_close(d->hw, 0);
    if (cur == d) cur = NULL;
    free(d);
}
