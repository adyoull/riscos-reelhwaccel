/*
 * v4l2dec.h - (hwvideo 0.6) hwvideo's backend for RISC OS on Linux (ROL):
 * whatever V4L2 stateful decoder Linux has for the codec (a memory-to-
 * memory device that parses the stream itself: bcm2835-codec on a Pi 3
 * or 4, Qualcomm's venus or iris on a Windows Dev Kit 2023, and others),
 * found by asking each /dev/video* what it takes. Internal to hwvideo.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_V4L2DEC_H
#define HWVIDEO_V4L2DEC_H

#include <stddef.h>
#include <stdint.h>

typedef struct v4l2dec v4l2dec;
typedef struct v4l2set v4l2set;              /* (a set of pictures: kept while any is held) */

typedef struct {
    int width, height;                       /* the visible picture */
    int64_t pts;
    int layout;                              /* HWVIDEO_LAYOUT_I420 or _NV12 */
    const uint8_t *planes[3];                /* (NV12: Y, then U and V interleaved; planes[2] NULL) */
    int strides[3];
    v4l2set *set;                            /* for v4l2dec_release */
    int index;
} v4l2dec_picture;

/* NULL if a device here decodes the codec (HWVIDEO_H264, _HEVC), else why not */
const char *v4l2dec_why_not(int codec);

/* results are hwvideo's (HWVIDEO_OK, _AGAIN, _EOF, _ERROR, _UNSUPPORTED, _EINVAL) */
int v4l2dec_open(v4l2dec **out, int codec, int width, int height, int out_buffers, void (*log)(void *, const char *),
                 void *log_handle, char *why, size_t whylen);
int v4l2dec_send(v4l2dec *x, const void *data, size_t len, int64_t pts);
int v4l2dec_send_eos(v4l2dec *x);
int v4l2dec_receive(v4l2dec *x, v4l2dec_picture *p);
void v4l2dec_release(v4l2set *set, int index);   /* (after v4l2dec_close too) */
int v4l2dec_flush(v4l2dec *x);
void v4l2dec_close(v4l2dec *x);
void v4l2dec_no_log(v4l2dec *x);       /* (0.18) nothing more logged. Any core */
const char *v4l2dec_error(const v4l2dec *x);
const char *v4l2dec_device(const v4l2dec *x);    /* "bcm2835-codec (/dev/video10)", for the log */

#ifdef HWVIDEO_HOST
/* the host tests' fake Linux (NULL: there's none, every call -ENOSYS) */
extern int (*v4l2dec_host_lsys)(int nr, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f);
#endif

#endif
