/*
 * coda.h - hwvideo's backend for the i.MX6's VPU (Chips&Media CODA960, the
 * R-Comp ARMX6): H.264 as a stream decoder, as Linux's coda driver
 * (coda-bit.c) runs it, polled. Internal to hwvideo.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_CODA_H
#define HWVIDEO_CODA_H

#include <stddef.h>
#include <stdint.h>

typedef struct coda coda;

typedef struct {
    int width, height;              /* the visible picture */
    int64_t pts;
    int keyframe;
    const uint8_t *planes[3];       /* I420 in the decoder's buffer (user readable) */
    int strides[3];
    int buf;                        /* for coda_release */
    uint32_t phys[3];
    void *buf_base;                     /* (hwvideo 0.9) the whole picture buffer: logical (4 KB aligned), */
    uint32_t buf_size, buf_phys, buf_gen;   /* its whole pages' bytes, physical start, and which allocation */
    int buf_cached;               /* (hwvideo 0.7) the planes' physical addresses, for the IPU */
} coda_picture;

/* NULL if this looks like an i.MX6 with NXP's firmware named
   (ReelHWAccel$CODAFirmware), else why not: reads nothing of the hardware
   unless the variable is set */
const char *coda_why_not(void);

/* results are hwvideo's (HWVIDEO_OK, _AGAIN, _EOF, _ERROR, _UNSUPPORTED, _EINVAL) */
int coda_open(coda **out, int width, int height, int out_buffers, void (*log)(void *, const char *), void *log_handle,
              char *why, size_t whylen);
int coda_send(coda *c, const void *data, size_t len, int64_t pts, int keyframe);
int coda_send_eos(coda *c);
int coda_receive(coda *c, coda_picture *p);
/* (0.5) pictures the VPU passes over undecoded: CODA_SKIP_NONE, _NONREF (non-reference), _NONKEY (all but I) */
#define CODA_SKIP_NONE   0
#define CODA_SKIP_NONREF 1
#define CODA_SKIP_NONKEY 2
void coda_skip(coda *c, int mode);
uint32_t coda_skipped(const coda *c);
int coda_wait(coda *c, uint32_t cs);       /* (0.4.2) the run under way waited for: 1 if there was one */
/* (hwvideo 0.13) called with a pool's address just before it is freed */
extern void (*coda_pool_freeing)(void *p);
void coda_set_idle(void (*fn)(void));     /* (0.7.1) called while coda_wait waits (hwvideo: IPU2's next tile) */
void coda_release(coda *c, int buf);    /* (after coda_close too: the last release frees it) */
int coda_flush(coda *c);
/* (0.18) for calls that needn't touch the VPU: a run that has ended seen, and the next started. Core 0 */
void coda_tick(void);
void coda_close(coda *c);
void coda_no_log(coda *c);              /* (0.18) nothing more logged: the handle is about to go. Any core */
/* (hwvideo 0.4) the firmware left running and the memory kept by closed decoders, given back */
void coda_release_kept(void);
const char *coda_error(const coda *c);
/* (hwvideo 0.7) physically contiguous memory (not cacheable), for hwvideo_rgb_alloc: NULL and why if none */
void *coda_mem_alloc(uint32_t size, const char **why);
void coda_mem_free(void *p);

#endif
