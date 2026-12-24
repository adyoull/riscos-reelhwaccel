/*
 * v4l2_test - hwvideo's v4l2 backend (RISC OS on Linux: Linux's own
 * stateful decoder) on a fake Linux: a fake IXSupport_LinuxSyscall with
 * /dev/video* nodes, one of them a V4L2 stateful decoder that behaves as
 * Linux's interface says (dev-decoder.rst) and as bcm2835-codec and venus
 * do: OUTPUT buffers taken in order, an access unit assembled from one or
 * more of them; the size said by V4L2_EVENT_SOURCE_CHANGE, pictures held
 * until CAPTURE is set up; pictures given in display order (a reorder
 * depth), each with its OUTPUT buffer's timestamp; DECODER_CMD STOP (or
 * an empty buffer) drains, the last picture marked LAST, then EPIPE; a
 * change of size drains the same way first; buffers freed while mapped
 * are orphaned until unmapped (as vb2); cache hints if asked for.
 *
 * The fake stream: each access unit a 16-byte header ('F' 'K' 'P' kind,
 * width, height (16 bits each), display number, length) padded to its
 * length; kind 'E' a picture the driver marks FLAG_ERROR.
 *
 * Part of riscos-reelhwaccel (tests/host). GPL version 2.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "../../hwvideo/hwvideo.h"
#include "../../hwvideo/v4l2dec.h"
#include "../../vcdec/vcdec.h"

/* vcdec stood in for: never reached (no VCHIQ here) */
void vcdec_config_init(vcdec_config *c) { memset(c, 0, sizeof *c); }
int vcdec_open(vcdec **d, const vcdec_config *c) { (void)d; (void)c; return VCDEC_UNSUPPORTED; }
const char *vcdec_open_error(void) { return "stand-in"; }
void vcdec_close(vcdec *d) { (void)d; }
void vcdec_no_log(vcdec *d) { (void)d; }
const char *vcdec_error(const vcdec *d) { (void)d; return ""; }
int vcdec_send(vcdec *d, const void *p, size_t n, int64_t a, int64_t b, unsigned f) { (void)d; (void)p; (void)n; (void)a; (void)b; (void)f; return VCDEC_ERROR; }
int vcdec_send_eos(vcdec *d) { (void)d; return VCDEC_ERROR; }
int vcdec_flush(vcdec *d) { (void)d; return VCDEC_ERROR; }
int vcdec_receive_hold(vcdec *d, vcdec_picture *p, uint8_t *pl[3], int st[3], vcdec_hold **h) { (void)d; (void)p; (void)pl; (void)st; (void)h; return VCDEC_ERROR; }
int vcdec_hold_buffer(const vcdec_hold *h, vcdec_buffer *b) { (void)h; (void)b; return VCDEC_UNSUPPORTED; }
void vcdec_set_pool_freeing(void (*fn)(void *base)) { (void)fn; }
void vcdec_release(vcdec_hold *h) { (void)h; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the fake's settings ---- */
static struct {
    int rol;                    /* NativeSupport there */
    int ixs;                    /* IXSupport answers */
    int dec_node, cam_node;     /* /dev/videoN: the decoder, a camera (-1 none) */
    int mp;
    const char *driver;
    int h264, hevc, stateless;
    uint32_t capfmts[4];        /* CAPTURE formats offered, in order (the first the default) */
    int min_bufs, reorder;
    int hints;                  /* cache hints allowed */
    int no_stop_cmd;            /* no DECODER_CMD: an empty buffer ends the stream */
    int no_last_on_change;
    uint32_t out_len;           /* OUTPUT buffers' size at most */
    int sel_single_only;        /* G_SELECTION takes only the single-planar type */
    int crop_x, crop_y;         /* the visible window's offset in the coded picture */
    int src_change_on_seek;     /* the same size said again after a seek */
    int stall;                  /* the driver takes nothing */
    int bcm;                    /* as bcm2835-codec: no SOURCE_CHANGE when the stream is the size given at S_FMT (the
                                   pictures' format already set from it), and OUTPUT taken while no pictures are set up */
    int late_event;             /* (bcm) the size said a little after the stream is taken (as on the Pi) */
    int no_last_at_end;         /* the end said by V4L2_EVENT_EOS alone (no buffer marked LAST) */
} S;

#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define F_I420 FOURCC('Y', 'U', '1', '2')
#define F_NV12 FOURCC('N', 'V', '1', '2')
#define F_QC08 FOURCC('Q', '0', '8', 'C')

/* ---- V4L2 as the backend passes it (32-bit) ---- */
struct v_capability { char driver[16], card[32], bus_info[32]; uint32_t version, capabilities, device_caps, reserved[3]; };
struct v_fmtdesc { uint32_t index, type, flags; uint8_t description[32]; uint32_t pixelformat, mbus_code, reserved[3]; };
struct v_pix { uint32_t width, height, pixelformat, field, bytesperline, sizeimage, colorspace, priv, flags, ycbcr_enc, quantization, xfer_func; };
struct v_plane_fmt { uint32_t sizeimage, bytesperline; uint16_t reserved[6]; };
struct v_pix_mp { uint32_t width, height, pixelformat, field, colorspace; struct v_plane_fmt plane_fmt[8];
                  uint8_t num_planes, flags, ycbcr_enc, quantization, xfer_func, reserved[7]; };
struct v_format { uint32_t type; union { struct v_pix pix; struct v_pix_mp mp; uint8_t raw[200]; } fmt; };
struct v_requestbuffers { uint32_t count, type, memory, capabilities; uint8_t flags, reserved[3]; };
struct v_plane { uint32_t bytesused, length, mem_offset, data_offset, reserved[11]; };
struct v_buffer { uint32_t index, type, bytesused, flags, field; int32_t ts_sec, ts_usec; uint32_t timecode[4];
                  uint32_t sequence, memory, m, length, reserved2; int32_t request_fd; };
struct v_event_subscription { uint32_t type, id, flags, reserved[5]; };
struct v_event { uint32_t type, pad; uint8_t u[64]; uint32_t pending, sequence; int32_t ts[2]; uint32_t id, reserved[8], pad2; };
struct v_control { uint32_t id; int32_t value; };
struct v_selection { uint32_t type, target, flags; int32_t left, top; uint32_t width, height, reserved[9]; };
struct v_decoder_cmd { uint32_t cmd, flags; uint32_t raw[16]; };

#define NR(req) ((req) & 0xFF)
#define T_CAP 1
#define T_OUT 2
#define T_CAP_MP 9
#define T_OUT_MP 10
#define IS_OUT(t) ((t) == T_OUT || (t) == T_OUT_MP)
#define E_NOENT 2
#define E_AGAIN 11
#define E_INVAL 22
#define E_NOTTY 25
#define E_PIPE 32
#define E_BUSY 16

/* ---- the fake driver ---- */
typedef struct blk { uint8_t *mem; uint32_t len, off; int maps, orphan; struct blk *next; } blk;
static blk *blocks;                     /* every buffer's memory, for mmap2 and leak checks */
static int fds_open, nblocks_live;

typedef struct { blk *b; uint32_t used, flags; int32_t ts; int queued, done; } fbuf;
typedef struct { uint32_t disp; int32_t ts; int err; } pic;

typedef struct {
    int used, node;
    uint32_t cap_pf;
    int have_size, need_setup;          /* the size known; CAPTURE not yet set up for it */
    uint32_t w, h, cw, ch, bpl;         /* visible, coded, line length */
    fbuf out[32]; int nout;
    fbuf cap[32]; int ncap;
    int outq[64], noutq, capq[64], ncapq, capdone[64], ncapdone, outdone[64], noutdone;
    int out_on, cap_on;
    int noncoherent;
    uint8_t asm_[1 << 20]; uint32_t asm_n; int32_t asm_ts; int pkt;   /* an access unit being assembled; pkt: whole */
    pic dpb[16]; int ndpb;
    int stop_req, last_done, last_given;
    int events[16], nev;
    int gen;
    int cap_ncc, cap_cc;                /* CAPTURE QBUFs with and without NO_CACHE_CLEAN */
    int stops, drains;
    int late;                           /* (late_event) work calls until the size is said */
    int kept[64], nkept;                /* (bcm) OUTPUT buffers kept until the pictures are set up */
} ctx;
static ctx C[8];                        /* by fd - 3 */
static int fd_qbuf_twice;

static blk *alloc_blk(uint32_t len, uint32_t off)
{
    blk *b = calloc(1, sizeof *b);
    b->mem = calloc(1, len); b->len = len; b->off = off;
    b->next = blocks; blocks = b;
    nblocks_live++;
    return b;
}
static void free_blk(blk *b)
{
    for (blk **p = &blocks; *p; p = &(*p)->next) if (*p == b) { *p = b->next; break; }
    free(b->mem); free(b);
    nblocks_live--;
}
static void drop_bufs(fbuf *f, int n)   /* REQBUFS 0, or close: mapped ones orphaned (vb2) */
{
    for (int i = 0; i < n; i++) { if (f[i].b->maps) f[i].b->orphan = 1; else free_blk(f[i].b); f[i].b = NULL; }
}

static uint32_t al(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }
static uint8_t px_y(uint32_t d, uint32_t x, uint32_t y) { return (uint8_t)(x * 3 + y * 5 + d * 7); }
static uint8_t px_u(uint32_t d, uint32_t x, uint32_t y) { return (uint8_t)(x + 2 * y + d * 11 + 64); }
static uint8_t px_v(uint32_t d, uint32_t x, uint32_t y) { return (uint8_t)(3 * x + y + d * 13 + 128); }

static uint32_t sizeimage(ctx *c) { return c->bpl * c->ch * 3 / 2; }

/* a picture written into a queued CAPTURE buffer: 0 none free */
static int emit(ctx *c, const pic *p)
{
    int i;
    fbuf *f;
    if (!c->cap_on || c->need_setup || !c->ncapq) return 0;
    i = c->capq[0]; memmove(c->capq, c->capq + 1, sizeof(int) * (size_t)--c->ncapq);
    f = &c->cap[i];
    for (uint32_t y = 0; y < c->ch; y++)
        for (uint32_t x = 0; x < c->cw; x++) f->b->mem[y * c->bpl + x] = px_y(p->disp, x - (uint32_t)S.crop_x, y - (uint32_t)S.crop_y);
    for (uint32_t y = 0; y < c->ch / 2; y++)
        for (uint32_t x = 0; x < c->cw / 2; x++) {
            uint32_t cx = x - (uint32_t)S.crop_x / 2, cy = y - (uint32_t)S.crop_y / 2;
            if (c->cap_pf == F_NV12) {
                uint8_t *uv = f->b->mem + c->bpl * c->ch + y * c->bpl;
                uv[2 * x] = px_u(p->disp, cx, cy); uv[2 * x + 1] = px_v(p->disp, cx, cy);
            } else {
                f->b->mem[c->bpl * c->ch + y * (c->bpl / 2) + x] = px_u(p->disp, cx, cy);
                f->b->mem[c->bpl * c->ch + (c->bpl / 2) * (c->ch / 2) + y * (c->bpl / 2) + x] = px_v(p->disp, cx, cy);
            }
        }
    f->used = sizeimage(c); f->ts = p->ts; f->flags = p->err ? 0x40 : 0; f->queued = 0; f->done = 1;
    c->capdone[c->ncapdone++] = i;
    return 1;
}

/* the smallest display number out of the DPB */
static int emit_one(ctx *c)
{
    int k = 0;
    for (int i = 1; i < c->ndpb; i++) if (c->dpb[i].disp < c->dpb[k].disp) k = i;
    if (!emit(c, &c->dpb[k])) return 0;
    c->dpb[k] = c->dpb[--c->ndpb];
    return 1;
}

/* everything out, the last marked LAST (an empty buffer if it's been taken): 1 done, 0 blocked */
static int drain(ctx *c, int mark)
{
    while (c->ndpb) if (!emit_one(c)) return 0;
    if (mark) {
        if (c->ncapdone) c->cap[c->capdone[c->ncapdone - 1]].flags |= 0x00100000;
        else {
            int i;
            if (!c->cap_on || !c->ncapq) return 0;
            i = c->capq[0]; memmove(c->capq, c->capq + 1, sizeof(int) * (size_t)--c->ncapq);
            c->cap[i].used = 0; c->cap[i].flags = 0x00100000; c->cap[i].ts = 0; c->cap[i].queued = 0; c->cap[i].done = 1;
            c->capdone[c->ncapdone++] = i;
        }
    }
    c->drains++;
    return 1;
}

static void work(ctx *c)
{
    if (S.stall) return;
    for (int guard = 0; guard < 1000; guard++) {
        if (c->ndpb > S.reorder) {
            if (emit_one(c)) continue;
            if (!S.bcm || c->ndpb >= 12) return;
        }
        if (c->pkt) {                   /* a whole access unit */
            uint32_t w = (uint32_t)(c->asm_[4] | c->asm_[5] << 8), h = (uint32_t)(c->asm_[6] | c->asm_[7] << 8);
            uint32_t d; memcpy(&d, c->asm_ + 8, 4);
            if (!c->have_size || w != c->w || h != c->h) {
                if (S.late_event && c->late != 1) { if (!c->late) c->late = 3; c->late--; return; }   /* (not yet) */
                c->late = 0;
                if (c->have_size && c->ncap && !drain(c, !S.no_last_on_change)) return;   /* (a hint at the open only: nothing to drain) */
                c->have_size = 1; c->w = w; c->h = h;
                c->cw = al(w + (uint32_t)S.crop_x, 16); c->ch = al(h + (uint32_t)S.crop_y, 16); c->bpl = al(c->cw, 32);
                c->need_setup = 1;
                c->events[c->nev++] = 5;
            }
            if (c->need_setup && !(S.bcm && c->ndpb < 3)) return;   /* (bcm2835-codec holds a few, then the stream waits) */
            c->dpb[c->ndpb].disp = d; c->dpb[c->ndpb].ts = c->asm_ts; c->dpb[c->ndpb].err = c->asm_[3] == 'E';
            c->ndpb++;
            c->pkt = 0; c->asm_n = 0;
            continue;
        }
        if (c->out_on && c->noutq) {
            int i = c->outq[0];
            fbuf *f = &c->out[i];
            memmove(c->outq, c->outq + 1, sizeof(int) * (size_t)--c->noutq);
            f->queued = 0; f->done = 1;
            if (S.bcm && c->need_setup && !S.late_event) c->kept[c->nkept++] = i;   /* (bcm2835-codec gives them back once it can decode) */
            else c->outdone[c->noutdone++] = i;
            if (!f->used) { c->stop_req = 1; continue; }          /* (an empty buffer: the end, as older drivers) */
            if (!c->asm_n) c->asm_ts = f->ts;
            memcpy(c->asm_ + c->asm_n, f->b->mem, f->used); c->asm_n += f->used;
            if (c->asm_n >= 16) { uint32_t L; memcpy(&L, c->asm_ + 12, 4); if (c->asm_n >= L) c->pkt = 1; }
            continue;
        }
        if (c->stop_req && !c->noutq) {
            if (!drain(c, !S.no_last_at_end)) return;
            c->stop_req = 0; c->last_given = 1; c->stops++;
            c->events[c->nev++] = 2;
            continue;
        }
        return;
    }
}

static int dq(ctx *c, struct v_buffer *b, int out)
{
    int i;
    fbuf *f;
    work(c);
    if (out) {
        if (!c->noutdone) return -E_AGAIN;
        i = c->outdone[0]; memmove(c->outdone, c->outdone + 1, sizeof(int) * (size_t)--c->noutdone);
        f = &c->out[i];
    } else {
        if (!c->cap_on) return -E_INVAL;
        if (!c->ncapdone) return c->last_done ? -E_PIPE : -E_AGAIN;
        i = c->capdone[0]; memmove(c->capdone, c->capdone + 1, sizeof(int) * (size_t)--c->ncapdone);
        f = &c->cap[i];
        if (f->flags & 0x00100000) c->last_done = 1;
    }
    f->done = 0;
    b->index = (uint32_t)i; b->flags = f->flags; b->ts_sec = f->ts; b->ts_usec = 0;
    if (S.mp) ((struct v_plane *)(uintptr_t)b->m)->bytesused = f->used; else b->bytesused = f->used;
    return 0;
}

static int dev_ioctl(ctx *c, uint32_t req, void *arg)
{
    int camera = c->node == S.cam_node;
    uint32_t outt = S.mp ? T_OUT_MP : T_OUT, capt = S.mp ? T_CAP_MP : T_CAP;
    switch (NR(req)) {
    case 0: {
        struct v_capability *k = arg;
        memset(k, 0, sizeof *k);
        snprintf(k->driver, sizeof k->driver, "%s", camera ? "fake-camera" : S.driver);
        k->device_caps = camera ? 0x1 /* VIDEO_CAPTURE */ : S.mp ? 0x4000 : 0x8000;
        k->capabilities = k->device_caps | 0x80000000u;
        return 0;
    }
    case 2: {
        struct v_fmtdesc *d = arg;
        uint32_t l[4]; int n = 0;
        if (camera) return -E_INVAL;
        if (d->type == outt) {
            if (S.stateless) l[n++] = FOURCC('S', '2', '6', '4');
            else { if (S.h264) l[n++] = FOURCC('H', '2', '6', '4'); if (S.hevc) l[n++] = FOURCC('H', 'E', 'V', 'C'); }
        } else if (d->type == capt) { for (int i = 0; i < 4 && S.capfmts[i]; i++) l[n++] = S.capfmts[i]; }
        if (d->index >= (uint32_t)n) return -E_INVAL;
        d->pixelformat = l[d->index];
        return 0;
    }
    case 4: case 5: {
        struct v_format *f = arg;
        if (camera) return -E_INVAL;
        if (f->type == outt) {
            if (NR(req) == 5) {
                uint32_t want = S.mp ? f->fmt.mp.plane_fmt[0].sizeimage : f->fmt.pix.sizeimage;
                if (want > S.out_len) want = S.out_len;
                if (S.mp) { f->fmt.mp.plane_fmt[0].sizeimage = want; f->fmt.mp.num_planes = 1; } else f->fmt.pix.sizeimage = want;
                if (!c->cap_pf) c->cap_pf = S.capfmts[0];
                if (S.bcm && f->fmt.pix.width && f->fmt.pix.height) {
                    c->have_size = 1; c->w = f->fmt.pix.width; c->h = f->fmt.pix.height;
                    c->cw = al(c->w + (uint32_t)S.crop_x, 16); c->ch = al(c->h + (uint32_t)S.crop_y, 16); c->bpl = al(c->cw, 32);
                    c->need_setup = 1;
                }
            }
            return 0;
        }
        if (f->type != capt) return -E_INVAL;
        if (!c->have_size) return -E_INVAL;
        if (NR(req) == 5) {
            uint32_t pf = f->fmt.pix.pixelformat;
            int ok = 0;
            for (int i = 0; i < 4; i++) if (S.capfmts[i] == pf) ok = 1;
            if (ok && (!S.mp || f->fmt.mp.num_planes == 1)) c->cap_pf = pf;
        }
        memset(&f->fmt, 0, sizeof f->fmt);
        f->fmt.pix.width = c->cw; f->fmt.pix.height = c->ch; f->fmt.pix.pixelformat = c->cap_pf;
        if (S.mp) { f->fmt.mp.num_planes = 1; f->fmt.mp.plane_fmt[0].bytesperline = c->bpl; f->fmt.mp.plane_fmt[0].sizeimage = sizeimage(c); }
        else { f->fmt.pix.bytesperline = c->bpl; f->fmt.pix.sizeimage = sizeimage(c); }
        return 0;
    }
    case 8: {
        struct v_requestbuffers *rb = arg;
        int out = IS_OUT(rb->type);
        fbuf *f = out ? c->out : c->cap;
        int *n = out ? &c->nout : &c->ncap;
        if (rb->type != outt && rb->type != capt) return -E_INVAL;
        if (out ? c->out_on : c->cap_on) return -E_BUSY;
        drop_bufs(f, *n); *n = 0;
        rb->capabilities = S.hints ? 0x40 : 0;
        if (!out) { c->noncoherent = S.hints && (rb->flags & 1); rb->flags = c->noncoherent ? 1 : 0; c->ncapq = c->ncapdone = 0; c->gen++; }
        else rb->flags = 0;
        if (!rb->count) return 0;
        if (!out && rb->count < (uint32_t)S.min_bufs) rb->count = (uint32_t)S.min_bufs;
        if (rb->count > 32) rb->count = 32;
        for (uint32_t i = 0; i < rb->count; i++) {
            f[i].b = alloc_blk(out ? S.out_len : sizeimage(c), ((out ? 0x100u : 0x10000u + (uint32_t)c->gen * 0x100u) + i) << 12);
            f[i].queued = f[i].done = 0;
        }
        *n = (int)rb->count;
        if (!out) c->need_setup = 0;
        return 0;
    }
    case 9: case 15: {
        struct v_buffer *b = arg;
        int out = IS_OUT(b->type);
        fbuf *f;
        if (b->type != outt && b->type != capt) return -E_INVAL;
        if (b->index >= (uint32_t)(out ? c->nout : c->ncap)) return -E_INVAL;
        if (S.mp && (b->length != 1 || !b->m)) return -E_INVAL;
        f = &(out ? c->out : c->cap)[b->index];
        if (NR(req) == 9) {
            if (S.mp) { struct v_plane *p = (struct v_plane *)(uintptr_t)b->m; p->length = f->b->len; p->mem_offset = f->b->off; }
            else { b->length = f->b->len; b->m = f->b->off; }
            return 0;
        }
        if (f->queued || f->done) { fd_qbuf_twice++; return -E_INVAL; }
        if (out) {
            f->used = S.mp ? ((struct v_plane *)(uintptr_t)b->m)->bytesused : b->bytesused;
            if (f->used > f->b->len) return -E_INVAL;
            f->ts = b->ts_sec; f->flags = 0;
            c->outq[c->noutq++] = (int)b->index;
        } else {
            if (b->flags & 0x1000) { if (!c->noncoherent) return -E_INVAL; c->cap_ncc++; } else c->cap_cc++;
            c->capq[c->ncapq++] = (int)b->index;
        }
        f->queued = 1;
        return 0;
    }
    case 17: {
        struct v_buffer *b = arg;
        if (b->type != outt && b->type != capt) return -E_INVAL;
        if (S.mp && (b->length != 1 || !b->m)) return -E_INVAL;
        return dq(c, b, IS_OUT(b->type));
    }
    case 18: case 19: {
        uint32_t t = *(uint32_t *)arg;
        int on = NR(req) == 18;
        if (t == outt) {
            if (!on) {                  /* what's queued, and the decoder's state, gone (a seek) */
                for (int i = 0; i < c->nout; i++) c->out[i].queued = c->out[i].done = 0;
                c->noutq = c->noutdone = c->nkept = 0; c->asm_n = 0; c->pkt = 0; c->ndpb = 0; c->stop_req = 0;
                if (c->have_size && S.src_change_on_seek) c->events[c->nev++] = 5;
            }
            c->out_on = on;
        } else if (t == capt) {
            if (on && !c->ncap) return -E_INVAL;
            if (on) { for (int i = 0; i < c->nkept; i++) c->outdone[c->noutdone++] = c->kept[i]; c->nkept = 0; }
            if (!on) { for (int i = 0; i < c->ncap; i++) c->cap[i].queued = c->cap[i].done = 0; c->ncapq = c->ncapdone = 0; c->last_done = 0; }
            c->cap_on = on;
        } else return -E_INVAL;
        return 0;
    }
    case 27: {
        struct v_control *k = arg;
        if (k->id != 0x00980927u) return -E_INVAL;
        k->value = S.min_bufs;
        return 0;
    }
    case 89: {
        struct v_event *e = arg;
        work(c);
        if (!c->nev) return -E_NOENT;
        memset(e, 0, sizeof *e);
        e->type = (uint32_t)c->events[0];
        memmove(c->events, c->events + 1, sizeof(int) * (size_t)--c->nev);
        return 0;
    }
    case 90: return 0;
    case 94: {
        struct v_selection *s = arg;
        if (s->type != T_CAP && (S.sel_single_only || s->type != capt)) return -E_INVAL;
        if (!c->have_size || s->target != 0x100) return -E_INVAL;
        s->left = S.crop_x; s->top = S.crop_y; s->width = c->w; s->height = c->h;
        return 0;
    }
    case 96: {
        struct v_decoder_cmd *d = arg;
        if (S.no_stop_cmd) return -E_NOTTY;
        if (d->cmd != 1) return -E_INVAL;
        c->stop_req = 1;
        return 0;
    }
    }
    return -E_NOTTY;
}

static int fake_lsys(int nr, uint32_t a, uint32_t b, uint32_t cc, uint32_t d, uint32_t e, uint32_t f)
{
    (void)cc; (void)d;
    if (!S.ixs) return -38;
    switch (nr) {
    case 5: {
        int n;
        if (sscanf((const char *)(uintptr_t)a, "/dev/video%d", &n) != 1 || (n != S.dec_node && n != S.cam_node)) return -E_NOENT;
        CHECK((b & 04000) && (b & 3) == 2, "opened without O_RDWR | O_NONBLOCK: %o", (unsigned)b);
        for (int i = 0; i < 8; i++)
            if (!C[i].used) { memset(&C[i], 0, sizeof C[i]); C[i].used = 1; C[i].node = n; fds_open++; return i + 3; }
        return -24;
    }
    case 6:
        if ((int)a < 3 || (int)a >= 11 || !C[a - 3].used) return -9;
        drop_bufs(C[a - 3].out, C[a - 3].nout); drop_bufs(C[a - 3].cap, C[a - 3].ncap);
        C[a - 3].used = 0; fds_open--;
        return 0;
    case 54:
        if ((int)a < 3 || (int)a >= 11 || !C[a - 3].used) return -9;
        return dev_ioctl(&C[a - 3], b, (void *)(uintptr_t)cc);
    case 192:
        for (blk *k = blocks; k; k = k->next)
            if (!k->orphan && k->off == (f << 12) && k->len == b) { CHECK(e >= 3 && C[e - 3].used, "mmap of a closed fd"); k->maps++; return (int)(uint32_t)(uintptr_t)k->mem; }
        return -E_INVAL;
    case 91:
        for (blk *k = blocks; k; k = k->next)
            if ((uint32_t)(uintptr_t)k->mem == a && k->maps) { k->maps--; if (k->orphan && !k->maps) free_blk(k); return 0; }
        CHECK(0, "munmap of what isn't mapped");
        return -E_INVAL;
    }
    return -38;
}

/* ---- RISC OS ---- */
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r)
{
    static _kernel_oserror err = { 1, "fake error" };
    static long now;
    if (n == 0x42) { r->r[0] = now++; return NULL; }
    if (n == 0x1E && r->r[0] == 18) return S.rol && !strcmp((const char *)(uintptr_t)r->r[1], "NativeSupport") ? NULL : &err;
    return &err;
}
uint32_t hwv_coda_read(uint32_t addr) { (void)addr; abort(); }
void hwv_coda_write(uint32_t addr, uint32_t v) { (void)addr; (void)v; abort(); }
void hwv_coda_call(uint32_t fn, uint32_t r0, uint32_t r1) { (void)fn; (void)r0; (void)r1; abort(); }
void hwv_coda_copy(void *dst, const void *src, uint32_t n) { (void)dst; (void)src; (void)n; abort(); }

/* ---- the stream ---- */
static uint8_t *au(int kind, int w, int h, uint32_t disp, uint32_t len)
{
    static uint8_t b[1 << 20];
    memset(b, 0xAA, len);
    b[0] = 'F'; b[1] = 'K'; b[2] = 'P'; b[3] = (uint8_t)kind;
    b[4] = (uint8_t)w; b[5] = (uint8_t)(w >> 8); b[6] = (uint8_t)h; b[7] = (uint8_t)(h >> 8);
    memcpy(b + 8, &disp, 4); memcpy(b + 12, &len, 4);
    return b;
}

static void defaults(void)
{
    memset(&S, 0, sizeof S);
    S.rol = 1; S.ixs = 1; S.dec_node = 10; S.cam_node = 0; S.mp = 1; S.driver = "fake-codec"; S.h264 = 1;
    S.capfmts[0] = F_I420; S.capfmts[1] = F_NV12; S.min_bufs = 3; S.reorder = 2; S.hints = 1; S.out_len = 256 * 1024;
    unsetenv("ReelHWAccel$Backend"); unsetenv("ReelHWAccel$CODAFirmware");
    v4l2dec_host_lsys = fake_lsys;
}

static void cfg(hwvideo_config *c, int codec, int w, int h)
{
    hwvideo_config_init(c);
    c->codec = codec; c->width = w; c->height = h;
}

/* the picture as I420 (whole and halved) against what the fake wrote */
static int check_pic(hwvideo_frame *f, uint32_t disp)
{
    hwvideo_frame_info in;
    int bad = 0;
    hwvideo_frame_info_get(f, &in);
    int w = in.width, h = in.height, cw = (w + 1) / 2, ch = (h + 1) / 2;
    uint8_t *y = malloc((size_t)w * h), *u = malloc((size_t)cw * ch), *v = malloc((size_t)cw * ch);
    uint8_t *const pl[3] = { y, u, v };
    const int st[3] = { w, cw, cw };
    if (hwvideo_frame_to_i420(f, pl, st) != HWVIDEO_OK) bad++;
    for (int j = 0; j < h && !bad; j++) for (int i = 0; i < w; i++) if (y[j * w + i] != px_y(disp, (uint32_t)i, (uint32_t)j)) { bad++; break; }
    for (int j = 0; j < h / 2 && !bad; j++)
        for (int i = 0; i < w / 2; i++)
            if (u[j * cw + i] != px_u(disp, (uint32_t)i, (uint32_t)j) || v[j * cw + i] != px_v(disp, (uint32_t)i, (uint32_t)j)) { bad++; break; }
    /* halved: each a 2x2 mean */
    {
        int ow = w / 2, oh = h / 2, ocw = (ow + 1) / 2, och = (oh + 1) / 2;
        uint8_t *hy = malloc((size_t)ow * oh), *hu = malloc((size_t)ocw * och), *hv = malloc((size_t)ocw * och);
        uint8_t *const hp[3] = { hy, hu, hv };
        const int hs[3] = { ow, ocw, ocw };
        if (hwvideo_frame_to_i420_half(f, hp, hs) != HWVIDEO_OK) bad++;
        for (int j = 0; j < oh && !bad; j++)
            for (int i = 0; i < ow; i++) {
                int m = (y[2 * j * w + 2 * i] + y[2 * j * w + 2 * i + 1] + y[(2 * j + 1) * w + 2 * i] + y[(2 * j + 1) * w + 2 * i + 1] + 2) >> 2;
                if (hy[j * ow + i] != m) { bad++; break; }
            }
        for (int j = 0; j < och - 1 && !bad; j++)
            for (int i = 0; i < ocw - 1; i++) {
                int mu = (u[2 * j * cw + 2 * i] + u[2 * j * cw + 2 * i + 1] + u[(2 * j + 1) * cw + 2 * i] + u[(2 * j + 1) * cw + 2 * i + 1] + 2) >> 2;
                int mv = (v[2 * j * cw + 2 * i] + v[2 * j * cw + 2 * i + 1] + v[(2 * j + 1) * cw + 2 * i] + v[(2 * j + 1) * cw + 2 * i + 1] + 2) >> 2;
                if (hu[j * ocw + i] != mu || hv[j * ocw + i] != mv) { bad++; break; }
            }
        free(hy); free(hu); free(hv);
    }
    free(y); free(u); free(v);
    return bad == 0;
}

/* a stream of n pictures (display order reversed in pairs: B-frame-like), sent as a player does:
   each access unit retried after receives while the decoder says AGAIN. pts = 1000 * display + 7. */
typedef struct { int got, bad, order_bad, eof, again_sends, last_disp, w2, h2, got2; hwvideo_frame *held[8]; int nheld, hold; } run_t;

/* a block of n (even) from base: pairs swapped */
static uint32_t disp_of(int i, int base) { return (uint32_t)(base + ((i - base) ^ 1)); }

static void take(hwvideo *d, run_t *t, int w, int h)
{
    hwvideo_frame *f;
    int r;
    while ((r = hwvideo_receive(d, &f)) == HWVIDEO_OK) {
        hwvideo_frame_info in;
        hwvideo_frame_info_get(f, &in);
        uint32_t disp = (uint32_t)((in.pts - 7) / 1000);
        if (t->w2 && in.width == t->w2 && in.height == t->h2) t->got2++;
        else if (in.width != w || in.height != h) t->bad++;
        if (in.pts % 1000 != 7 || !check_pic(f, disp)) t->bad++;
        if ((int)disp <= t->last_disp) t->order_bad++;
        t->last_disp = (int)disp;
        t->got++;
        if (t->hold && t->nheld < t->hold) t->held[t->nheld++] = f;
        else hwvideo_frame_release(f);
    }
    if (r == HWVIDEO_EOF) t->eof = 1;
    else if (r != HWVIDEO_AGAIN) t->bad += 1000;
}

static void feed(hwvideo *d, run_t *t, int from, int n, int w, int h, uint32_t len)
{
    for (int i = from; i < from + n; i++) {
        uint32_t disp = disp_of(i, from);
        int r, tries = 0;
        while ((r = hwvideo_send(d, au(disp == 13 && len == 999 ? 'E' : 'P', w, h, disp, len), len, 1000 * (int64_t)disp + 7, 0,
                                 i == 0 ? HWVIDEO_KEYFRAME : 0)) == HWVIDEO_AGAIN && tries++ < 100) {
            t->again_sends++;
            take(d, t, w, h);
        }
        if (r != HWVIDEO_OK) t->bad += 100000;
        take(d, t, w, h);
    }
}

static void finish(hwvideo *d, run_t *t, int w, int h)
{
    if (hwvideo_send_eos(d) != HWVIDEO_OK) t->bad += 10000;
    for (int i = 0; i < 200 && !t->eof; i++) take(d, t, w, h);
}

static void leaks_none(const char *what)
{
    CHECK(fds_open == 0, "%s: %d fds left open", what, fds_open);
    CHECK(nblocks_live == 0, "%s: %d buffers left", what, nblocks_live);
    CHECK(fd_qbuf_twice == 0, "%s: a buffer queued twice (%d)", what, fd_qbuf_twice);
    for (blk *k = blocks; k; k = k->next) CHECK(!k->maps, "%s: a buffer left mapped", what);
    while (blocks) free_blk(blocks);
    nblocks_live = 0; fd_qbuf_twice = 0;
}

/* ---- the tests ---- */

static void choosing(void)
{
    hwvideo_config c;
    hwvideo_caps k;
    defaults();
    cfg(&c, HWVIDEO_H264, 1920, 1080);
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_V4L2 && !strcmp(k.name, "v4l2") && k.kind == HWVIDEO_KIND_STREAM,
          "H.264 on ROL with a decoder: %s", k.why_not ? k.why_not : k.name);
    CHECK(fds_open == 0, "the probe left %d open", fds_open);
    S.rol = 0;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "v4l2: not RISC OS on Linux (natively)"), "not ROL: %s", k.why_not);
    S.rol = 1; S.ixs = 0;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "v4l2: not RISC OS on Linux (no IXSupport)"), "no IXSupport: %s", k.why_not);
    S.ixs = 1; S.dec_node = -1; S.cam_node = -1;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "v4l2: Linux has no video devices"), "no devices: %s", k.why_not);
    S.cam_node = 0;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "v4l2: Linux has no stateful decoder"), "a camera only: %s", k.why_not);
    S.dec_node = 10; S.stateless = 1;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "no stateful decoder"), "stateless only: %s", k.why_not);
    S.stateless = 0; S.capfmts[0] = F_QC08; S.capfmts[1] = 0;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED, "no I420 or NV12 pictures: chosen");
    S.capfmts[0] = F_NV12;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK, "NV12 only: refused: %s", k.why_not ? k.why_not : "");
    /* HEVC: a device that takes it (hevcdec isn't in this build) */
    cfg(&c, HWVIDEO_HEVC, 3840, 2160);
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "v4l2: Linux has no stateful decoder"), "HEVC on an H.264 device: %s", k.why_not);
    S.hevc = 1;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_V4L2 && k.kind == HWVIDEO_KIND_STREAM, "HEVC: %s", k.why_not ? k.why_not : "");
    cfg(&c, HWVIDEO_HEVC, 3840, 2160); c.bit_depth = 10;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED, "10-bit HEVC: chosen");
    /* asked for by name */
    cfg(&c, HWVIDEO_H264, 1920, 1080); c.backend = HWVIDEO_BACKEND_V4L2;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_V4L2, "-b v4l2");
    CHECK(fds_open == 0, "probes left %d open", fds_open);
    leaks_none("choosing");
}

static char logged[256];
static void log_to(void *h, const char *t) { (void)h; snprintf(logged, sizeof logged, "%s", t); }

static void whole(int mp, uint32_t pf, int crop, int hints, int no_stop, int sel_single)
{
    hwvideo_config c;
    hwvideo *d;
    run_t t;
    int w = crop ? 426 : 640, h = crop ? 240 : 360;
    defaults();
    S.mp = mp; S.capfmts[0] = F_QC08; S.capfmts[1] = pf; S.capfmts[2] = pf == F_I420 ? F_NV12 : 0;
    S.hints = hints; S.no_stop_cmd = no_stop; S.sel_single_only = sel_single;
    if (crop) { S.crop_x = 4; S.crop_y = 2; }
    cfg(&c, HWVIDEO_H264, w, h); c.log = log_to;
    memset(&t, 0, sizeof t); t.last_disp = -1;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_OK, "open: %s", hwvideo_open_error());
    if (!d) return;
    CHECK(strstr(logged, "hwvideo " HWVIDEO_VERSION ": v4l2, fake-codec (/dev/video10)") != NULL, "log: %s", logged);
    feed(d, &t, 0, 30, w, h, 3000);
    finish(d, &t, w, h);
    CHECK(t.got == 30 && !t.bad && !t.order_bad && t.eof, "mp %d %s crop %d hints %d no_stop %d: %d pictures, %d bad, %d out of order, eof %d",
          mp, pf == F_NV12 ? "NV12" : "I420", crop, hints, no_stop, t.got, t.bad, t.order_bad, t.eof);
    {   /* the planes in place: I420 only */
        hwvideo_frame *f;
        CHECK(hwvideo_receive(d, &f) == HWVIDEO_EOF, "after the end: not EOF");
    }
    {
        ctx *k = NULL;
        for (int i = 0; i < 8; i++) if (C[i].used && C[i].node == S.dec_node) k = &C[i];
        CHECK(k && k->cap_ncc + k->cap_cc > 0 && (hints ? k->cap_cc == 0 : k->cap_ncc == 0), "cache hints %d: %d with no clean, %d without",
              hints, k ? k->cap_ncc : -1, k ? k->cap_cc : -1);
    }
    hwvideo_close(d);
    leaks_none("whole");
}

static void planes_and_layout(void)
{
    hwvideo_config c;
    hwvideo *d;
    hwvideo_frame *f = NULL;
    for (int nv = 0; nv < 2; nv++) {
        int r = HWVIDEO_AGAIN;
        defaults();
        S.capfmts[0] = nv ? F_NV12 : F_I420; S.capfmts[1] = 0; S.reorder = 0;
        cfg(&c, HWVIDEO_H264, 320, 180);
        if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
        hwvideo_send(d, au('P', 320, 180, 0, 100), 100, 7, 0, HWVIDEO_KEYFRAME);
        for (int i = 0; i < 10 && r == HWVIDEO_AGAIN; i++) r = hwvideo_receive(d, &f);
        CHECK(r == HWVIDEO_OK, "%s: no picture", nv ? "NV12" : "I420");
        if (r == HWVIDEO_OK) {
            hwvideo_frame_info in;
            const uint8_t *p[3];
            int s[3];
            hwvideo_frame_info_get(f, &in);
            CHECK(in.layout == (nv ? HWVIDEO_LAYOUT_NV12 : HWVIDEO_LAYOUT_I420) && in.bit_depth == 8, "layout %d", in.layout);
            r = hwvideo_frame_planes(f, p, s);
            CHECK(nv ? r == HWVIDEO_UNSUPPORTED : r == HWVIDEO_OK && p[0][1] == px_y(0, 1, 0) && p[1][1] == px_u(0, 1, 0) && p[2][s[2]] == px_v(0, 0, 1),
                  "%s: planes %d", nv ? "NV12" : "I420", r);
            hwvideo_frame_release(f);
        }
        hwvideo_close(d);
        leaks_none("planes");
    }
}

static void held_past_close(void)
{
    hwvideo_config c;
    hwvideo *d;
    run_t t;
    defaults();
    cfg(&c, HWVIDEO_H264, 640, 360); c.out_buffers = 4;
    if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
    memset(&t, 0, sizeof t); t.last_disp = -1; t.hold = 4;
    feed(d, &t, 0, 12, 640, 360, 2000);
    CHECK(t.nheld == 4 && !t.bad, "held %d, bad %d", t.nheld, t.bad);
    hwvideo_close(d);
    CHECK(fds_open == 1, "closed with frames held: %d fds open (the device should stay)", fds_open);
    for (int i = 0; i < t.nheld; i++) {
        hwvideo_frame_info in;
        hwvideo_frame_info_get(t.held[i], &in);
        CHECK(check_pic(t.held[i], (uint32_t)((in.pts - 7) / 1000)), "frame %d unreadable after close", i);
        hwvideo_frame_release(t.held[i]);
    }
    leaks_none("held past close");
}

static void seeking(void)
{
    hwvideo_config c;
    hwvideo *d;
    run_t t;
    for (int again = 0; again < 2; again++) {
        defaults();
        S.src_change_on_seek = again;
        cfg(&c, HWVIDEO_H264, 640, 360);
        if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
        memset(&t, 0, sizeof t); t.last_disp = -1; t.hold = 1;
        feed(d, &t, 0, 10, 640, 360, 2000);
        int gen = 0;
        for (int i = 0; i < 8; i++) if (C[i].used && C[i].node == S.dec_node) gen = C[i].gen;
        CHECK(hwvideo_flush(d) == HWVIDEO_OK, "flush");
        t.last_disp = 99; t.got = 0;
        feed(d, &t, 100, 20, 640, 360, 2000);
        hwvideo_frame_release(t.held[0]);           /* (held through the seek: queued again now) */
        finish(d, &t, 640, 360);
        (void)gen;
        CHECK(t.got == 20 && !t.bad && !t.order_bad && t.eof, "after a seek%s: %d pictures (20), %d bad, %d out of order", again ? " (size said again)" : "",
              t.got, t.bad, t.order_bad);
        /* a seek after the end, then more */
        CHECK(hwvideo_flush(d) == HWVIDEO_OK, "flush after the end");
        t.last_disp = 199; t.got = 0; t.eof = 0;
        feed(d, &t, 200, 6, 640, 360, 2000);
        finish(d, &t, 640, 360);
        CHECK(t.got == 6 && !t.bad && t.eof, "after the end and a seek: %d pictures (6), %d bad", t.got, t.bad);
        hwvideo_close(d);
        leaks_none("seeking");
    }
}

static void size_change(int no_last)
{
    hwvideo_config c;
    hwvideo *d;
    run_t t;
    defaults();
    S.no_last_on_change = no_last;
    cfg(&c, HWVIDEO_H264, 640, 360);
    if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
    memset(&t, 0, sizeof t); t.last_disp = -1; t.hold = 1;
    feed(d, &t, 0, 10, 640, 360, 2000);
    /* the old size's last pictures are given before any of the new */
    for (int i = 0; i < 20 && t.got < 10; i++) take(d, &t, 640, 360);
    if (!no_last) CHECK(t.got == 8 && !t.bad, "before the change: %d of 8 (the DPB holds 2)", t.got);
    t.got = 0; t.w2 = 640; t.h2 = 360; t.last_disp = -1;
    feed(d, &t, 10, 10, 320, 240, 1500);
    finish(d, &t, 320, 240);
    /* (a driver that marks no LAST before the change: the old size's last two may be lost, never wrong) */
    CHECK(t.eof && !t.bad && t.got - t.got2 == 10 && (no_last ? t.got2 <= 2 : t.got2 == 2),
          "a change of size%s: %d pictures after (%d of the old size), %d bad, eof %d", no_last ? " (no LAST)" : "", t.got, t.got2, t.bad, t.eof);
    {
        hwvideo_frame_info in;
        hwvideo_frame_info_get(t.held[0], &in);
        CHECK(in.width == 640 && check_pic(t.held[0], (uint32_t)((in.pts - 7) / 1000)), "a frame of the old size, held: unreadable");
        hwvideo_frame_release(t.held[0]);
    }
    hwvideo_close(d);
    leaks_none("size change");
}

static void big_and_full(void)
{
    hwvideo_config c;
    hwvideo *d;
    run_t t;
    defaults();
    S.out_len = 4096;
    cfg(&c, HWVIDEO_H264, 640, 360);
    if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
    memset(&t, 0, sizeof t); t.last_disp = -1;
    feed(d, &t, 0, 20, 640, 360, 10000);            /* (three buffers each) */
    finish(d, &t, 640, 360);
    CHECK(t.got == 20 && !t.bad && t.eof, "access units bigger than a buffer: %d pictures, %d bad", t.got, t.bad);
    {   /* the driver taking nothing: sends refused (AGAIN) once its buffers are full, taken once it goes on */
        hwvideo *d3;
        int n = 0, r;
        S.out_len = 256 * 1024; S.stall = 1;
        hwvideo_open(&d3, &c);
        while (d3 && n < 20 && (r = hwvideo_send(d3, au('P', 640, 360, (uint32_t)n, 500), 500, 1000 * n + 7, 0, 0)) == HWVIDEO_OK) n++;
        CHECK(d3 && n == 6 && r == HWVIDEO_AGAIN, "a stalled driver: %d sent before AGAIN (6)", n);
        S.stall = 0;
        memset(&t, 0, sizeof t); t.last_disp = -1;
        take(d3, &t, 640, 360);
        CHECK(d3 && hwvideo_send(d3, au('P', 640, 360, 6, 500), 500, 6007, 0, 0) == HWVIDEO_OK, "after it went on: still refused");
        hwvideo_close(d3);
    }
    {
        hwvideo *d2;
        S.out_len = 4096;
        hwvideo_open(&d2, &c);
        CHECK(d2 && hwvideo_send(d2, au('P', 640, 360, 0, 40000), 40000, 7, 0, 0) == HWVIDEO_ERROR && strstr(hwvideo_error(d2), "more than its buffers hold"),
              "too big for every buffer: %s", d2 ? hwvideo_error(d2) : hwvideo_open_error());
        hwvideo_close(d2);
    }
    hwvideo_close(d);
    leaks_none("big");
}

static void errors_and_empty(void)
{
    hwvideo_config c;
    hwvideo *d;
    run_t t;
    hwvideo_frame *f;
    int r = HWVIDEO_AGAIN;
    defaults();
    cfg(&c, HWVIDEO_H264, 640, 360);
    if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
    memset(&t, 0, sizeof t); t.last_disp = -1;
    feed(d, &t, 0, 20, 640, 360, 999);              /* (display 13 marked an error by the driver) */
    finish(d, &t, 640, 360);
    CHECK(t.got == 19 && !t.bad && t.eof, "a picture in error: %d given (19), %d bad", t.got, t.bad);
    hwvideo_close(d);
    leaks_none("errors");
    /* the end with nothing decodable: EOF, not a wait for ever */
    for (int no_stop = 0; no_stop < 2; no_stop++) {
        defaults(); S.no_stop_cmd = no_stop;
        if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
        hwvideo_send_eos(d);
        for (int i = 0; i < 20 && r != HWVIDEO_EOF; i++) r = hwvideo_receive(d, &f);
        CHECK(r == HWVIDEO_EOF, "an empty stream%s: %d", no_stop ? " (no DECODER_CMD)" : "", r);
        CHECK(hwvideo_send(d, au('P', 640, 360, 0, 100), 100, 7, 0, 0) == HWVIDEO_EINVAL, "sent after the end: taken");
        hwvideo_close(d);
        leaks_none("empty");
        r = HWVIDEO_AGAIN;
    }
}

static void dropping(void)
{
    hwvideo_config c;
    hwvideo *d;
    hwvideo_stats st;
    run_t t;
    defaults();
    cfg(&c, HWVIDEO_H264, 640, 360);
    if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); return; }
    memset(&t, 0, sizeof t); t.last_disp = -1;
    hwvideo_drop_before(d, 10 * 1000 + 7);
    feed(d, &t, 0, 20, 640, 360, 2000);
    finish(d, &t, 640, 360);
    hwvideo_get_stats(d, &st);
    CHECK(t.got == 10 && st.dropped == 10 && !t.bad, "drop before 10: %d given, %d dropped", t.got, (int)st.dropped);
    CHECK(hwvideo_skip(d, HWVIDEO_SKIP_NONREF) == HWVIDEO_UNSUPPORTED && hwvideo_skip(d, HWVIDEO_SKIP_NONE) == HWVIDEO_OK, "skipping: not v4l2's");
    hwvideo_close(d);
    leaks_none("dropping");
}

int main(void)
{
    choosing();
    for (int mp = 0; mp < 2; mp++) {
        whole(mp, F_I420, 0, 1, 0, 0);
        whole(mp, F_NV12, 0, 1, 0, 0);
        whole(mp, F_I420, 1, 0, 0, 1);
        whole(mp, F_NV12, 1, 0, 1, 0);
    }
    planes_and_layout();
    for (int k = 0; k < 4; k++) {   /* bcm2835-codec: the hint the stream's size (no event), another size (an event), all sent first,
                                       a hint of the coded size with the event coming late (the Pi's 1920x1088 for 1920x1080) */
        hwvideo_config c;
        hwvideo *d;
        run_t t;
        defaults(); S.bcm = 1; S.late_event = k == 3;
        cfg(&c, HWVIDEO_H264, k == 1 ? 1920 : 640, k == 1 ? 1088 : k == 3 ? 368 : 360);
        if (hwvideo_open(&d, &c) != HWVIDEO_OK) { CHECK(0, "open"); continue; }
        memset(&t, 0, sizeof t); t.last_disp = -1;
        if (k == 2) {               /* (every access unit sent before any receive, then the end: as HWVTest's small clip) */
            for (int i = 0; i < 6; i++) hwvideo_send(d, au('P', 640, 360, disp_of(i, 0), 2000), 2000, 1000 * (int64_t)disp_of(i, 0) + 7, 0, 0);
            finish(d, &t, 640, 360);
            CHECK(t.got == 6 && !t.bad && t.eof, "bcm2835-codec, all sent first: %d pictures (6), %d bad, eof %d", t.got, t.bad, t.eof);
        } else {
            feed(d, &t, 0, 20, 640, 360, 2000);
            finish(d, &t, 640, 360);
            CHECK(t.got == 20 && !t.bad && !t.order_bad && t.eof, "bcm2835-codec, hint %s: %d pictures, %d bad, eof %d", k ? "another size" : "the stream's",
                  t.got, t.bad, t.eof);
        }
        hwvideo_close(d);
        leaks_none("bcm");
    }
    S.no_last_at_end = 0;
    {   /* a driver that says the end by the EOS event alone */
        hwvideo_config c;
        hwvideo *d;
        run_t t;
        defaults(); S.no_last_at_end = 1;
        cfg(&c, HWVIDEO_H264, 640, 360);
        if (hwvideo_open(&d, &c) == HWVIDEO_OK) {
            memset(&t, 0, sizeof t); t.last_disp = -1;
            feed(d, &t, 0, 10, 640, 360, 2000);
            finish(d, &t, 640, 360);
            CHECK(t.got == 10 && !t.bad && t.eof, "the end by EOS event alone: %d pictures, eof %d", t.got, t.eof);
            hwvideo_close(d);
            leaks_none("eos event");
        } else CHECK(0, "open");
    }
    held_past_close();
    seeking();
    size_change(0);
    size_change(1);
    big_and_full();
    errors_and_empty();
    dropping();
    if (fails) { printf("v4l2_test: %d failed\n", fails); return 1; }
    printf("v4l2_test: all passed\n");
    return 0;
}
