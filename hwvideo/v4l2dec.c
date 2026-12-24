/*
 * v4l2dec.c - (hwvideo 0.6) hwvideo's backend for RISC OS on Linux (ROL):
 * Linux's own V4L2 stateful decoder for the codec, whichever it is, found
 * by asking each /dev/video* (QUERYCAP: a memory-to-memory device; ENUM_FMT:
 * H.264 or HEVC taken on its OUTPUT side, I420 or NV12 given on its CAPTURE
 * side). So one backend for every machine ROL runs on that has one: the
 * Pi 3 and 4's bcm2835-codec (H.264), Qualcomm's venus or iris (a Windows
 * Dev Kit 2023: H.264 and HEVC), MediaTek's, Amlogic's, ... Stateless
 * decoders (the Pi 4 and 5's HEVC block, Allwinner's cedrus, Rockchip's
 * rkvdec and hantro) take a parser's work, not a stream: not here.
 *
 * Linux is called through ROL's IXSupport_LinuxSyscall SWI, with the
 * structures as a 32-bit program passes them (as ROL's own LinuxCodec
 * module, whose stateful decoding this follows), single- or multi-planar.
 * As Linux's stateful decoder interface (dev-decoder.rst):
 *  - the OUTPUT side streams from the open; each packet (an access unit)
 *    goes in one buffer (bcm2835-codec takes a buffer as one picture), or
 *    in several if bigger than one; its timestamp a count (tv_sec), the
 *    pts kept here, as the driver copies the timestamp to the picture;
 *  - V4L2_EVENT_SOURCE_CHANGE says the stream's size: the CAPTURE side is
 *    set up then (or, (0.6) if the driver has taken all that was sent and
 *    said nothing, from G_FMT: bcm2835-codec says nothing when the stream
 *    is the size given at the open) (G_FMT, I420 if it has it else NV12, the visible window
 *    from G_SELECTION, V4L2_CID_MIN_BUFFERS_FOR_CAPTURE plus what the
 *    program may hold), its buffers mapped, queued and streamed. A later
 *    change of size: the pictures before it (to the one marked LAST) are
 *    given, then the CAPTURE side set up again;
 *  - a picture is a CAPTURE buffer, read where the driver wrote it, held
 *    until released (then queued again). Cacheable if the driver allows
 *    cache hints (as hevcdec's frames: the kernel invalidates at DQBUF);
 *  - the end: V4L2_DEC_CMD_STOP (or, if the driver hasn't it, an empty
 *    buffer), then the pictures up to the one marked LAST, or EPIPE;
 *  - a seek: both sides stopped and started again (what was queued goes).
 * Pictures held when their decoder closes, or when the size changes, keep
 * their buffers (vb2 orphans them) and the device until released.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "hwvideo.h"
#include "v4l2dec.h"

/* ---- Linux, through ROL's IXSupport ---- */

#define NR_open   5
#define NR_close  6
#define NR_ioctl  54
#define NR_munmap 91
#define NR_mmap2  192
#define E_NOENT   2
#define E_AGAIN   11
#define E_PIPE    32
#define E_NOSYS   38
#define O_RDWR_     2
#define O_NONBLOCK_ 04000
#define O_CLOEXEC_  02000000

#define OS_Module              0x1E
#define IXSupport_LinuxSyscall 0x59EC0

#ifdef HWVIDEO_HOST
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r);
int (*v4l2dec_host_lsys)(int nr, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f);
static _kernel_oserror *vswi(int n, _kernel_swi_regs *r) { return probe_swi(n, r); }
static int lsys(int nr, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f)
{
    return v4l2dec_host_lsys ? v4l2dec_host_lsys(nr, a, b, c, d, e, f) : -E_NOSYS;
}
#else
static _kernel_oserror *vswi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }
static int lsys(int nr, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f)
{
    _kernel_swi_regs r;
    r.r[0] = (int)a; r.r[1] = (int)b; r.r[2] = (int)c; r.r[3] = (int)d; r.r[4] = (int)e; r.r[5] = (int)f;
    r.r[6] = 0; r.r[7] = nr;
    if (_kernel_swi(IXSupport_LinuxSyscall, &r, &r)) return -E_NOSYS;
    return r.r[0];
}
#endif

#define P(x) ((uint32_t)(uintptr_t)(x))
static int xioctl(int fd, uint32_t req, void *arg) { return lsys(NR_ioctl, (uint32_t)fd, req, P(arg), 0, 0, 0); }
static void xclose(int fd) { if (fd >= 0) lsys(NR_close, (uint32_t)fd, 0, 0, 0, 0, 0); }

/* ---- V4L2, 32-bit layouts (the _TIME32 forms of the buffer and event ioctls) ---- */

struct v_capability { char driver[16], card[32], bus_info[32]; uint32_t version, capabilities, device_caps, reserved[3]; };
struct v_fmtdesc { uint32_t index, type, flags; uint8_t description[32]; uint32_t pixelformat, mbus_code, reserved[3]; };
struct v_pix { uint32_t width, height, pixelformat, field, bytesperline, sizeimage, colorspace, priv, flags, ycbcr_enc, quantization, xfer_func; };
struct v_plane_fmt { uint32_t sizeimage, bytesperline; uint16_t reserved[6]; };
struct v_pix_mp {
    uint32_t width, height, pixelformat, field, colorspace;
    struct v_plane_fmt plane_fmt[8];
    uint8_t num_planes, flags, ycbcr_enc, quantization, xfer_func, reserved[7];
};
struct v_format { uint32_t type; union { struct v_pix pix; struct v_pix_mp mp; uint8_t raw[200]; } fmt; };
struct v_requestbuffers { uint32_t count, type, memory, capabilities; uint8_t flags, reserved[3]; };
struct v_plane { uint32_t bytesused, length, mem_offset, data_offset, reserved[11]; };
struct v_buffer {
    uint32_t index, type, bytesused, flags, field;
    int32_t ts_sec, ts_usec;
    uint32_t timecode[4];
    uint32_t sequence, memory, m, length, reserved2;
    int32_t request_fd;
};
struct v_event_subscription { uint32_t type, id, flags, reserved[5]; };
struct v_event { uint32_t type, pad; uint8_t u[64]; uint32_t pending, sequence; int32_t ts[2]; uint32_t id, reserved[8], pad2; };
struct v_control { uint32_t id; int32_t value; };
struct v_selection { uint32_t type, target, flags; int32_t left, top; uint32_t width, height, reserved[9]; };
struct v_decoder_cmd { uint32_t cmd, flags; uint32_t raw[16]; };

#define V_SIZE_OK(t, n) typedef char t##_size_ok[sizeof(struct t) == (n) ? 1 : -1]
V_SIZE_OK(v_capability, 104);
V_SIZE_OK(v_fmtdesc, 64);
V_SIZE_OK(v_pix_mp, 192);
V_SIZE_OK(v_format, 204);
V_SIZE_OK(v_requestbuffers, 20);
V_SIZE_OK(v_plane, 60);
V_SIZE_OK(v_buffer, 68);
V_SIZE_OK(v_event_subscription, 32);
V_SIZE_OK(v_event, 128);
V_SIZE_OK(v_selection, 64);
V_SIZE_OK(v_decoder_cmd, 72);

#define IOC(dir, nr, size) (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | ((uint32_t)'V' << 8) | (uint32_t)(nr))
#define VIDIOC_QUERYCAP        IOC(2, 0, sizeof(struct v_capability))
#define VIDIOC_ENUM_FMT        IOC(3, 2, sizeof(struct v_fmtdesc))
#define VIDIOC_G_FMT           IOC(3, 4, sizeof(struct v_format))
#define VIDIOC_S_FMT           IOC(3, 5, sizeof(struct v_format))
#define VIDIOC_REQBUFS         IOC(3, 8, sizeof(struct v_requestbuffers))
#define VIDIOC_QUERYBUF        IOC(3, 9, sizeof(struct v_buffer))
#define VIDIOC_QBUF            IOC(3, 15, sizeof(struct v_buffer))
#define VIDIOC_DQBUF           IOC(3, 17, sizeof(struct v_buffer))
#define VIDIOC_STREAMON        IOC(1, 18, 4)
#define VIDIOC_STREAMOFF       IOC(1, 19, 4)
#define VIDIOC_G_CTRL          IOC(3, 27, sizeof(struct v_control))
#define VIDIOC_DQEVENT         IOC(2, 89, sizeof(struct v_event))
#define VIDIOC_SUBSCRIBE_EVENT IOC(1, 90, sizeof(struct v_event_subscription))
#define VIDIOC_G_SELECTION     IOC(3, 94, sizeof(struct v_selection))
#define VIDIOC_DECODER_CMD     IOC(3, 96, sizeof(struct v_decoder_cmd))

#define T_CAPTURE        1
#define T_OUTPUT         2
#define T_CAPTURE_MPLANE 9
#define T_OUTPUT_MPLANE  10
#define CAP_M2M_MPLANE   0x00004000u
#define CAP_M2M          0x00008000u
#define CAP_DEVICE_CAPS  0x80000000u
#define MEMORY_MMAP      1
#define FLAG_ERROR       0x00000040u
#define FLAG_NO_CACHE_CLEAN 0x00001000u
#define FLAG_LAST        0x00100000u
#define BCAP_CACHE_HINTS 0x00000040u
#define MEMORY_FLAG_NON_COHERENT 1u
#define EVENT_EOS        2
#define EVENT_SOURCE_CHANGE 5
#define CID_MIN_BUFFERS_FOR_CAPTURE 0x00980927u
#define SEL_TGT_COMPOSE  0x0100
#define DEC_CMD_STOP     1
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define FMT_H264 FOURCC('H', '2', '6', '4')
#define FMT_HEVC FOURCC('H', 'E', 'V', 'C')
#define FMT_I420 FOURCC('Y', 'U', '1', '2')
#define FMT_NV12 FOURCC('N', 'V', '1', '2')

#define NOUT     6                           /* OUTPUT buffers */
#define OUT_MIN  (512u * 1024u)              /* an OUTPUT buffer's size, at least */
#define MAXCAP   32                          /* CAPTURE buffers at most */
#define NPTS     512                         /* timestamps given, kept (a power of two) */
#define NDEV     64                          /* /dev/video0 to 63 */

/* ---- the device, and sets of pictures, kept while anything uses them ---- */

typedef struct { int fd, refs; } vfd;

struct v4l2set {
    vfd *dev;
    v4l2dec *dec;                            /* its decoder's while current (released pictures queued again) */
    int refs;                                /* pictures held, and 1 while current */
    int n;
    struct { uint8_t *p; uint32_t len; int held; } b[MAXCAP];
};

struct v4l2dec {
    vfd *dev;
    int mp, codec;
    uint32_t out_t, cap_t;
    struct { uint8_t *p; uint32_t len; int busy; } out[NOUT];
    int nout;
    v4l2set *set;                            /* the CAPTURE buffers, once the size is known */
    int state;                               /* 0 waiting for the size, 1 decoding, 2 drained */
    int change;                              /* the size changed: set up again after the LAST picture */
    int eos, stop_sent, stop_empty, eos_event;
    int noncoherent;
    int layout;
    uint32_t pixfmt, coded_w, coded_h, bpl, vis_x, vis_y, vis_w, vis_h;
    int extra;                               /* CAPTURE buffers beyond the driver's minimum (the program's) */
    uint32_t seq;
    uint32_t sent;                           /* access units sent since the open or a seek */
    int sent_event;                          /* the driver has said a size (V4L2_EVENT_SOURCE_CHANGE) */
    int no_event;                            /* the pictures set up without a SOURCE_CHANGE (bcm2835-codec) */
    int refused;                             /* a send refused for want of a buffer since the open or a seek */
    void (*log)(void *, const char *);
    void *log_handle;
    unsigned n_given, n_error, n_empty, n_setups;  /* for the close line */
    unsigned n_out_error;                    /* stream buffers the driver gave back marked in error */
    uint8_t back[NPTS];                      /* a picture has come back with this timestamp (the first NPTS sent) */
    int64_t pts[NPTS];
    int dead;
    char name[64];
    char err[256];
};

static void dev_unref(vfd *v)
{
    if (v && --v->refs == 0) { xclose(v->fd); free(v); }
}

static void set_unref(v4l2set *s)
{
    if (!s || --s->refs > 0) return;
    for (int i = 0; i < s->n; i++) if (s->b[i].p) lsys(NR_munmap, P(s->b[i].p), s->b[i].len, 0, 0, 0, 0);
    dev_unref(s->dev);
    free(s);
}

static int module_here(const char *name)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 18; r.r[1] = (int)(intptr_t)name;
    return vswi(OS_Module, &r) == NULL;
}

static uint32_t codec_fourcc(int codec) { return codec == HWVIDEO_HEVC ? FMT_HEVC : FMT_H264; }

static int has_fmt(int fd, uint32_t type, uint32_t fourcc)
{
    for (uint32_t i = 0; i < 64; i++) {
        struct v_fmtdesc d;
        memset(&d, 0, sizeof d);
        d.index = i; d.type = type;
        if (xioctl(fd, VIDIOC_ENUM_FMT, &d) < 0) return 0;
        if (d.pixelformat == fourcc) return 1;
    }
    return 0;
}

/* 1 single-planar, 2 multi-planar, 0 not a stateful decoder of this */
static int is_decoder(int fd, uint32_t fourcc, char *driver)
{
    struct v_capability c;
    uint32_t caps;
    memset(&c, 0, sizeof c);
    if (xioctl(fd, VIDIOC_QUERYCAP, &c) < 0) return 0;
    caps = c.capabilities & CAP_DEVICE_CAPS ? c.device_caps : c.capabilities;
    memcpy(driver, c.driver, 15); driver[15] = 0;
    if ((caps & CAP_M2M_MPLANE) && has_fmt(fd, T_OUTPUT_MPLANE, fourcc) &&
        (has_fmt(fd, T_CAPTURE_MPLANE, FMT_I420) || has_fmt(fd, T_CAPTURE_MPLANE, FMT_NV12)))
        return 2;
    if ((caps & CAP_M2M) && has_fmt(fd, T_OUTPUT, fourcc) &&
        (has_fmt(fd, T_CAPTURE, FMT_I420) || has_fmt(fd, T_CAPTURE, FMT_NV12)))
        return 1;
    return 0;
}

/* the first device that decodes the codec, open (its fd), else <0 with why */
static int find_device(int codec, int *mp, char *name, size_t namelen, const char **why)
{
    int any = 0;
    if (!module_here("NativeSupport")) { *why = "not RISC OS on Linux (natively)"; return -1; }
    for (int n = 0; n < NDEV; n++) {
        char path[24], driver[16];
        int fd, k;
        snprintf(path, sizeof path, "/dev/video%d", n);
        if ((fd = lsys(NR_open, P(path), O_RDWR_ | O_NONBLOCK_ | O_CLOEXEC_, 0, 0, 0, 0)) < 0) {
            if (fd == -E_NOSYS) { *why = "not RISC OS on Linux (no IXSupport)"; return -1; }
            continue;
        }
        any = 1;
        if ((k = is_decoder(fd, codec_fourcc(codec), driver)) != 0) {
            *mp = k == 2;
            snprintf(name, namelen, "%s (%s)", driver, path);
            return fd;
        }
        xclose(fd);
    }
    *why = any ? "Linux has no stateful decoder for this codec" : "Linux has no video devices (/dev/video*)";
    return -1;
}

const char *v4l2dec_why_not(int codec)
{
    const char *why = NULL;
    char name[64];
    int mp, fd = find_device(codec, &mp, name, sizeof name, &why);
    if (fd < 0) return why;
    xclose(fd);
    return NULL;
}

static int fail(v4l2dec *x, const char *what, int r)
{
    if (!x->err[0]) snprintf(x->err, sizeof x->err, "%s: %s (Linux error %d)", x->name, what, -r);
    x->dead = 1;
    return HWVIDEO_ERROR;
}

/* a buffer (and its one plane, multi-planar) for an ioctl */
static void buf_init(const v4l2dec *x, struct v_buffer *b, struct v_plane *pl, uint32_t type, uint32_t index)
{
    memset(b, 0, sizeof *b);
    memset(pl, 0, sizeof *pl);
    b->index = index; b->type = type; b->memory = MEMORY_MMAP;
    if (x->mp) { b->m = P(pl); b->length = 1; }
}

static void *map_buf(v4l2dec *x, uint32_t type, uint32_t i, uint32_t *len)
{
    struct v_buffer b;
    struct v_plane pl;
    uint32_t off;
    int a;
    buf_init(x, &b, &pl, type, i);
    if (xioctl(x->dev->fd, VIDIOC_QUERYBUF, &b) < 0) return NULL;
    *len = x->mp ? pl.length : b.length;
    off = x->mp ? pl.mem_offset : b.m;
    a = lsys(NR_mmap2, 0, *len, 3 /* PROT_READ | PROT_WRITE */, 1 /* MAP_SHARED */, (uint32_t)x->dev->fd, off >> 12);
    if (a < 0 && a > -4096) return NULL;
    return (void *)(uintptr_t)(uint32_t)a;
}

static int streamon(v4l2dec *x, uint32_t t, int on) { int v = (int)t; return xioctl(x->dev->fd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &v); }

static int qbuf_cap(v4l2dec *x, int i)
{
    struct v_buffer b;
    struct v_plane pl;
    buf_init(x, &b, &pl, x->cap_t, (uint32_t)i);
    if (x->noncoherent) b.flags = FLAG_NO_CACHE_CLEAN;   /* (the CPU only reads them) */
    return xioctl(x->dev->fd, VIDIOC_QBUF, &b);
}

static uint32_t fmt_bpl(const v4l2dec *x, const struct v_format *f) { return x->mp ? f->fmt.mp.plane_fmt[0].bytesperline : f->fmt.pix.bytesperline; }
static int fmt_planes_ok(const v4l2dec *x, const struct v_format *f) { return !x->mp || f->fmt.mp.num_planes == 1; }

/* the CAPTURE side, for the size the decoder found (again, after a change) */
static int setup_capture(v4l2dec *x)
{
    struct v_format f;
    struct v_selection sel;
    struct v_control c;
    struct v_requestbuffers rb;
    v4l2set *s;
    uint32_t want = 4;
    int r;
    memset(&f, 0, sizeof f);
    f.type = x->cap_t;
    if ((r = xioctl(x->dev->fd, VIDIOC_G_FMT, &f)) < 0) return fail(x, "reading the pictures' format", r);
    if ((f.fmt.pix.pixelformat != FMT_I420 && f.fmt.pix.pixelformat != FMT_NV12) || !fmt_planes_ok(x, &f)) {
        static const uint32_t pref[2] = { FMT_I420, FMT_NV12 };
        for (int i = 0; i < 2; i++) {
            f.fmt.pix.pixelformat = pref[i];
            if (x->mp) f.fmt.mp.num_planes = 1;
            if (xioctl(x->dev->fd, VIDIOC_S_FMT, &f) == 0 && f.fmt.pix.pixelformat == pref[i] && fmt_planes_ok(x, &f)) break;
            memset(&f, 0, sizeof f);
            f.type = x->cap_t;
        }
        if (f.fmt.pix.pixelformat != FMT_I420 && f.fmt.pix.pixelformat != FMT_NV12) return fail(x, "neither I420 nor NV12 pictures", -22);
    }
    x->pixfmt = f.fmt.pix.pixelformat;
    x->layout = x->pixfmt == FMT_NV12 ? HWVIDEO_LAYOUT_NV12 : HWVIDEO_LAYOUT_I420;
    x->coded_w = f.fmt.pix.width; x->coded_h = f.fmt.pix.height;
    x->bpl = fmt_bpl(x, &f);
    if (!x->bpl) x->bpl = x->coded_w;
    x->vis_x = x->vis_y = 0; x->vis_w = x->coded_w; x->vis_h = x->coded_h;
    for (int i = 0; i < 2; i++) {               /* (the multi-planar type first, then the single: drivers take either) */
        memset(&sel, 0, sizeof sel);
        sel.type = i ? T_CAPTURE : x->cap_t;
        sel.target = SEL_TGT_COMPOSE;
        if (xioctl(x->dev->fd, VIDIOC_G_SELECTION, &sel) == 0 && sel.width && sel.height &&
            (uint32_t)sel.left + sel.width <= x->coded_w && (uint32_t)sel.top + sel.height <= x->coded_h && sel.left >= 0 && sel.top >= 0) {
            x->vis_x = (uint32_t)sel.left & ~1u; x->vis_y = (uint32_t)sel.top & ~1u;
            x->vis_w = sel.width; x->vis_h = sel.height;
            break;
        }
    }
    c.id = CID_MIN_BUFFERS_FOR_CAPTURE; c.value = 0;
    if (xioctl(x->dev->fd, VIDIOC_G_CTRL, &c) == 0 && c.value > 0) want = (uint32_t)c.value;
    want += (uint32_t)x->extra;
    if (want > MAXCAP) want = MAXCAP;
    /* the buffers there were (any still held stay mapped: vb2 orphans them), and cacheable if the driver allows */
    memset(&rb, 0, sizeof rb);
    rb.type = x->cap_t; rb.memory = MEMORY_MMAP; rb.flags = MEMORY_FLAG_NON_COHERENT;
    if ((r = xioctl(x->dev->fd, VIDIOC_REQBUFS, &rb)) < 0) return fail(x, "freeing the pictures (some held?)", r);
    x->noncoherent = (rb.capabilities & BCAP_CACHE_HINTS) && (rb.flags & MEMORY_FLAG_NON_COHERENT);
    if (x->set) { x->set->dec = NULL; set_unref(x->set); x->set = NULL; }
    memset(&rb, 0, sizeof rb);
    rb.count = want; rb.type = x->cap_t; rb.memory = MEMORY_MMAP;
    if (x->noncoherent) rb.flags = MEMORY_FLAG_NON_COHERENT;
    if ((r = xioctl(x->dev->fd, VIDIOC_REQBUFS, &rb)) < 0) return fail(x, "making the pictures", r);
    if (!rb.count) return fail(x, "making the pictures (none made)", -12);
    if (rb.count > MAXCAP) rb.count = MAXCAP;
    if (!(s = calloc(1, sizeof *s))) return fail(x, "out of memory", -12);
    s->dev = x->dev; x->dev->refs++;
    s->dec = x; s->refs = 1;
    x->set = s;
    for (uint32_t i = 0; i < rb.count; i++) {
        if (!(s->b[i].p = map_buf(x, x->cap_t, i, &s->b[i].len))) return fail(x, "mapping the pictures", -12);
        s->n = (int)i + 1;
        if ((r = qbuf_cap(x, (int)i)) < 0) return fail(x, "queueing the pictures", r);
    }
    if ((r = streamon(x, x->cap_t, 1)) < 0) return fail(x, "starting the pictures", r);
    x->state = 1;
    x->change = 0;
    x->n_setups++;
    if (x->log) {
        char t[200];
        snprintf(t, sizeof t, "v4l2: pictures %ux%u %.4s, lines of %u, %u buffers of %u bytes (%s), visible %ux%u at %u,%u%s",
                 (unsigned)x->coded_w, (unsigned)x->coded_h, (const char *)&x->pixfmt, (unsigned)x->bpl, s->n, (unsigned)s->b[0].len,
                 x->noncoherent ? "cacheable" : "write-combined", (unsigned)x->vis_w, (unsigned)x->vis_h, (unsigned)x->vis_x,
                 (unsigned)x->vis_y, x->state == 1 && !x->sent_event ? ", without a size event" : "");
        x->log(x->log_handle, t);
    }
    return HWVIDEO_OK;
}

int v4l2dec_open(v4l2dec **out, int codec, int width, int height, int out_buffers, void (*log)(void *, const char *), void *log_handle,
                 char *why, size_t whylen)
{
    v4l2dec *x;
    struct v_format f;
    struct v_requestbuffers rb;
    struct v_event_subscription es;
    const char *no = NULL;
    uint32_t size;
    int fd, mp, r;
    *out = NULL;
    if (!(x = calloc(1, sizeof *x))) { snprintf(why, whylen, "out of memory"); return HWVIDEO_ERROR; }
    if ((fd = find_device(codec, &mp, x->name, sizeof x->name, &no)) < 0) { snprintf(why, whylen, "%s", no); free(x); return HWVIDEO_UNSUPPORTED; }
    if (!(x->dev = calloc(1, sizeof *x->dev))) { xclose(fd); free(x); snprintf(why, whylen, "out of memory"); return HWVIDEO_ERROR; }
    x->dev->fd = fd; x->dev->refs = 1;
    x->mp = mp; x->codec = codec;
    x->log = log; x->log_handle = log_handle;
    x->out_t = mp ? T_OUTPUT_MPLANE : T_OUTPUT;
    x->cap_t = mp ? T_CAPTURE_MPLANE : T_CAPTURE;
    x->extra = (out_buffers > 0 ? out_buffers : 2) + 1;
    /* the stream's side: the container's size (a hint), buffers big enough for a picture */
    size = (uint32_t)width * (uint32_t)height * 3 / 4;
    if (size < OUT_MIN) size = OUT_MIN;
    memset(&f, 0, sizeof f);
    f.type = x->out_t;
    f.fmt.pix.width = (uint32_t)width; f.fmt.pix.height = (uint32_t)height;
    f.fmt.pix.pixelformat = codec_fourcc(codec);
    if (mp) { f.fmt.mp.num_planes = 1; f.fmt.mp.plane_fmt[0].sizeimage = size; }
    else f.fmt.pix.sizeimage = size;
    if ((r = xioctl(fd, VIDIOC_S_FMT, &f)) < 0) { fail(x, "setting the stream's format", r); goto refused; }
    memset(&rb, 0, sizeof rb);
    rb.count = NOUT; rb.type = x->out_t; rb.memory = MEMORY_MMAP;
    if ((r = xioctl(fd, VIDIOC_REQBUFS, &rb)) < 0 || !rb.count) { fail(x, "making the stream's buffers", r < 0 ? r : -12); goto refused; }
    x->nout = rb.count > NOUT ? NOUT : (int)rb.count;
    for (int i = 0; i < x->nout; i++)
        if (!(x->out[i].p = map_buf(x, x->out_t, (uint32_t)i, &x->out[i].len))) { fail(x, "mapping the stream's buffers", -12); goto refused; }
    memset(&es, 0, sizeof es);
    es.type = EVENT_SOURCE_CHANGE;
    if ((r = xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &es)) < 0) { fail(x, "asking for size changes", r); goto refused; }
    es.type = EVENT_EOS;
    xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &es);        /* (the LAST flag is enough without it) */
    if ((r = streamon(x, x->out_t, 1)) < 0) { fail(x, "starting the stream", r); goto refused; }
    x->seq = 0;
    x->err[0] = 0; x->dead = 0;
    *out = x;
    return HWVIDEO_OK;
refused:
    snprintf(why, whylen, "%s", x->err);
    v4l2dec_close(x);
    return HWVIDEO_UNSUPPORTED;
}

/* the stream's buffers the driver has finished with */
static void reap_output(v4l2dec *x)
{
    for (;;) {
        struct v_buffer b;
        struct v_plane pl;
        buf_init(x, &b, &pl, x->out_t, 0);
        if (xioctl(x->dev->fd, VIDIOC_DQBUF, &b) < 0) return;
        if (b.flags & FLAG_ERROR) x->n_out_error++;
        if (b.index < (uint32_t)x->nout) x->out[b.index].busy = 0;
    }
}

static int free_out(const v4l2dec *x)
{
    int n = 0;
    for (int i = 0; i < x->nout; i++) n += !x->out[i].busy;
    return n;
}

static int queue_out(v4l2dec *x, const uint8_t *data, uint32_t len, uint32_t ts)
{
    for (int i = 0; i < x->nout; i++) {
        struct v_buffer b;
        struct v_plane pl;
        int r;
        if (x->out[i].busy) continue;
        if (len) memcpy(x->out[i].p, data, len);
        buf_init(x, &b, &pl, x->out_t, (uint32_t)i);
        b.bytesused = len; pl.bytesused = len;
        b.ts_sec = (int32_t)ts;
        if ((r = xioctl(x->dev->fd, VIDIOC_QBUF, &b)) < 0) return r;
        x->out[i].busy = 1;
        return 1;
    }
    return 0;
}

static int events(v4l2dec *x)
{
    for (int i = 0; i < 16; i++) {
        struct v_event e;
        memset(&e, 0, sizeof e);
        if (xioctl(x->dev->fd, VIDIOC_DQEVENT, &e) < 0) break;
        if (e.type == EVENT_EOS) x->eos_event = 1;
        else if (e.type == EVENT_SOURCE_CHANGE) {
            x->sent_event = 1;
            if (x->state == 0) {
                int r = setup_capture(x);
                if (r != HWVIDEO_OK) return r;
            } else
                /* (set up again even for the same format: the visible window may differ, and bcm2835-codec ends the
                   pictures before it with an empty LAST buffer, which must not be taken for the end) */
                x->change = 1;
        }
    }
    return HWVIDEO_OK;
}

int v4l2dec_send(v4l2dec *x, const void *data, size_t len, int64_t pts)
{
    const uint8_t *p = data;
    uint32_t blen, need;
    if (x->dead) return HWVIDEO_ERROR;
    if (x->eos) { snprintf(x->err, sizeof x->err, "sent after the end of the stream"); return HWVIDEO_EINVAL; }
    if (!len) return HWVIDEO_OK;
    reap_output(x);
    blen = x->out[0].len;
    for (int i = 1; i < x->nout; i++) if (x->out[i].len < blen) blen = x->out[i].len;
    need = (uint32_t)((len + blen - 1) / blen);
    if (need > (uint32_t)x->nout) { snprintf(x->err, sizeof x->err, "%s: a packet of %u bytes: more than its buffers hold", x->name, (unsigned)len); return HWVIDEO_ERROR; }
    if ((uint32_t)free_out(x) < need) { x->refused = 1; return HWVIDEO_AGAIN; }
    if (++x->seq == 0) x->seq = 1;              /* (0: no timestamp) */
    x->pts[x->seq & (NPTS - 1)] = pts;
    x->sent++;
    while (len) {
        uint32_t n = len > blen ? blen : (uint32_t)len;
        int r = queue_out(x, p, n, x->seq);
        if (r < 0) return fail(x, "queueing the stream", r);
        p += n; len -= n;
    }
    return HWVIDEO_OK;
}

/* the end of the stream given to the driver: 1 done, 0 not yet (no buffer), <0 failed */
static int give_end(v4l2dec *x)
{
    struct v_decoder_cmd c;
    int r;
    if (x->stop_sent) return 1;
    if (!x->stop_empty) {
        memset(&c, 0, sizeof c);
        c.cmd = DEC_CMD_STOP;
        if (xioctl(x->dev->fd, VIDIOC_DECODER_CMD, &c) == 0) { x->stop_sent = 1; return 1; }
        x->stop_empty = 1;                      /* (a driver without it: an empty buffer, as older drivers took) */
    }
    reap_output(x);
    if ((r = queue_out(x, NULL, 0, 0)) < 0) return fail(x, "queueing the end of the stream", r);
    if (r) x->stop_sent = 1;
    return r;
}

int v4l2dec_send_eos(v4l2dec *x)
{
    if (x->dead) return HWVIDEO_ERROR;
    if (x->eos) return HWVIDEO_OK;
    x->eos = 1;
    return give_end(x) < 0 ? HWVIDEO_ERROR : HWVIDEO_OK;
}

int v4l2dec_receive(v4l2dec *x, v4l2dec_picture *p)
{
    int r;
    if (x->dead) return HWVIDEO_ERROR;
    reap_output(x);
    if (x->eos && !x->stop_sent && give_end(x) < 0) return HWVIDEO_ERROR;
    if ((r = events(x)) != HWVIDEO_OK) return r;
    if (x->state == 2) return HWVIDEO_EOF;
    if (x->state == 0 && x->sent && (free_out(x) == x->nout || x->refused || x->eos)) {
        /* the driver has taken all that was sent, or has no room for more, or has the end, and has said no
           size: bcm2835-codec says none when the stream's size is the one given at the open (the pictures'
           format is already right; it holds the stream until there are pictures to decode into), so set up
           from it, as FFmpeg's v4l2_m2m does at its open */
        struct v_format f;
        memset(&f, 0, sizeof f);
        f.type = x->cap_t;
        if (xioctl(x->dev->fd, VIDIOC_G_FMT, &f) == 0 && f.fmt.pix.width && f.fmt.pix.height) {
            if ((r = setup_capture(x)) != HWVIDEO_OK) return r;
            x->no_event = 1;
        }
    }
    if (x->state == 0) {
        /* (the end before any size: nothing decodable) */
        if (x->stop_sent && (x->eos_event || free_out(x) == x->nout)) { x->state = 2; return HWVIDEO_EOF; }
        return HWVIDEO_AGAIN;
    }
    for (;;) {
        struct v_buffer b;
        struct v_plane pl;
        v4l2set *s = x->set;
        uint32_t used, ts;
        uint8_t *base;
        buf_init(x, &b, &pl, x->cap_t, 0);
        if ((r = xioctl(x->dev->fd, VIDIOC_DQBUF, &b)) < 0) {
            if (r == -E_PIPE) {                 /* (the LAST already given) */
                if (x->change) { streamon(x, x->cap_t, 0); if (setup_capture(x) != HWVIDEO_OK) return HWVIDEO_ERROR; continue; }
                x->state = 2;
                return HWVIDEO_EOF;
            }
            if (r != -E_AGAIN) return fail(x, "taking a picture", r);
            if (x->change) {                    /* (a driver that marks no LAST before a change) */
                streamon(x, x->cap_t, 0);
                if (setup_capture(x) != HWVIDEO_OK) return HWVIDEO_ERROR;
                return HWVIDEO_AGAIN;
            }
            if (x->eos_event && x->stop_sent) { x->state = 2; return HWVIDEO_EOF; }
            return HWVIDEO_AGAIN;
        }
        if (b.index >= (uint32_t)s->n) continue;
        used = x->mp ? pl.bytesused : b.bytesused;
        if (b.flags & FLAG_LAST) {
            if (x->change) {
                if (used && !(b.flags & FLAG_ERROR)) { x->change = 2; goto picture; }   /* (given; set up again next time) */
                streamon(x, x->cap_t, 0);
                if (setup_capture(x) != HWVIDEO_OK) return HWVIDEO_ERROR;
                continue;
            }
            x->state = 2;
            if (!used || (b.flags & FLAG_ERROR)) return HWVIDEO_EOF;
            goto picture;
        }
        if (!used || (b.flags & FLAG_ERROR)) {  /* (nothing to show: straight back) */
            if (b.flags & FLAG_ERROR) x->n_error++; else x->n_empty++;
            if ((r = qbuf_cap(x, (int)b.index)) < 0) return fail(x, "queueing a picture again", r);
            continue;
        }
picture:
        ts = (uint32_t)b.ts_sec;
        base = s->b[b.index].p;
        p->width = (int)x->vis_w; p->height = (int)x->vis_h;
        p->pts = ts && x->seq - ts < NPTS ? x->pts[ts & (NPTS - 1)] : HWVIDEO_NOPTS;
        p->layout = x->layout;
        p->planes[0] = base + x->vis_y * x->bpl + x->vis_x;
        p->strides[0] = (int)x->bpl;
        if (x->layout == HWVIDEO_LAYOUT_NV12) {
            p->planes[1] = base + x->bpl * x->coded_h + (x->vis_y / 2) * x->bpl + x->vis_x;
            p->strides[1] = (int)x->bpl;
            p->planes[2] = NULL; p->strides[2] = 0;
        } else {
            uint32_t cs = x->bpl / 2;
            const uint8_t *u = base + x->bpl * x->coded_h;
            p->planes[1] = u + (x->vis_y / 2) * cs + x->vis_x / 2;
            p->planes[2] = u + cs * ((x->coded_h + 1) / 2) + (x->vis_y / 2) * cs + x->vis_x / 2;
            p->strides[1] = p->strides[2] = (int)cs;
        }
        p->set = s; p->index = (int)b.index;
        x->n_given++;
        if (ts && ts <= NPTS) x->back[ts - 1] = 1;
        s->b[b.index].held = 1;
        s->refs++;
        if (x->change == 2) {                   /* (the last picture of the old size given: the new size now) */
            streamon(x, x->cap_t, 0);
            if (setup_capture(x) != HWVIDEO_OK) { v4l2dec_release(s, (int)b.index); return HWVIDEO_ERROR; }
        }
        return HWVIDEO_OK;
    }
}

void v4l2dec_release(v4l2set *s, int index)
{
    if (!s || index < 0 || index >= s->n || !s->b[index].held) return;
    s->b[index].held = 0;
    if (s->dec && s->dec->set == s && !s->dec->dead) {
        v4l2dec *x = s->dec;
        int r = qbuf_cap(x, index);
        if (r < 0) fail(x, "queueing a picture again", r);
    }
    set_unref(s);
}

int v4l2dec_flush(v4l2dec *x)
{
    int r;
    if (x->dead) return HWVIDEO_ERROR;
    /* what's queued goes: both sides stopped and started again */
    streamon(x, x->out_t, 0);
    for (int i = 0; i < x->nout; i++) x->out[i].busy = 0;
    if ((r = streamon(x, x->out_t, 1)) < 0) return fail(x, "starting the stream again", r);
    x->eos = x->stop_sent = x->stop_empty = x->eos_event = 0;
    x->sent = 0; x->refused = 0;
    if (x->set) {
        streamon(x, x->cap_t, 0);
        if (x->change) return setup_capture(x);
        for (int i = 0; i < x->set->n; i++)
            if (!x->set->b[i].held && (r = qbuf_cap(x, i)) < 0) return fail(x, "queueing the pictures again", r);
        if ((r = streamon(x, x->cap_t, 1)) < 0) return fail(x, "starting the pictures again", r);
        x->state = 1;
    }
    return HWVIDEO_OK;
}

void v4l2dec_no_log(v4l2dec *x) { if (x) __atomic_store_n(&x->log, NULL, __ATOMIC_RELAXED); }

void v4l2dec_close(v4l2dec *x)
{
    if (!x) return;
    if (x->log && x->dev) {
        char t[300];
        int n = snprintf(t, sizeof t, "v4l2: %u pictures given; %u the driver marked in error, %u empty (passed over); %u stream buffers "
                         "back in error; pictures set up %u times", x->n_given, x->n_error, x->n_empty, x->n_out_error, x->n_setups);
        if (x->n_setups == 1 && !x->change) {   /* (access units, by number from 1, whose picture never came: of the first 512) */
            int k = 0;
            for (uint32_t i = 1; i <= x->seq && i <= NPTS && n < (int)sizeof t - 12; i++)
                if (!x->back[i - 1]) n += snprintf(t + n, sizeof t - (size_t)n, "%s%u", k++ ? "," : "; no picture for access unit ", (unsigned)i);
        }
        x->log(x->log_handle, t);
    }
    if (x->dev) {
        streamon(x, x->out_t, 0);
        if (x->set) streamon(x, x->cap_t, 0);
        for (int i = 0; i < x->nout; i++) if (x->out[i].p) lsys(NR_munmap, P(x->out[i].p), x->out[i].len, 0, 0, 0, 0);
    }
    if (x->set) { x->set->dec = NULL; set_unref(x->set); }   /* (its pictures still held keep it, and the device) */
    dev_unref(x->dev);
    free(x);
}

const char *v4l2dec_error(const v4l2dec *x) { return x->err; }
const char *v4l2dec_device(const v4l2dec *x) { return x->name; }
