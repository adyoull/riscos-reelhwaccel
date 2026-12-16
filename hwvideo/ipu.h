/*
 * ipu.h - (hwvideo 0.7) the i.MX6's IPU2 converting I420 frames to 32bpp
 * RGB and scaling them, asynchronously (hwvideo_frame_to_rgb_start). Internal
 * to hwvideo.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_IPU_H
#define HWVIDEO_IPU_H

#include <stdint.h>

typedef struct {
    uint32_t y, u, v;                  /* the planes' physical addresses (the visible picture's top left) */
    uint32_t ystride, uvstride;
    uint32_t w, h;                     /* the visible picture */
} ipu_src;

/* one axis of the tiling: tile k reads [ix, ix + iw) and writes [ox, ox + ow) with resizer step rsz/8192 */
typedef struct { uint32_t ix, iw, ox, ow, rsz; } ipu_span;
#define IPU_MAX_TILES 8                /* a side */
/* the tiles for in -> out pixels, as Linux's ipu-image-convert (find_seams, calc_tile_resize_coefficients): *down
   halvings for the whole axis; seams searched from the far edge where the sampling lands nearest an input edge on
   in_align (and the last tile's output a multiple of last_out); each tile's step its own (the "closest" step but for
   the last, so tiles meet), its output rounded up to out_round and its input to what its samples need, rounded up to
   in_round (reading a little past its edge, as the IC's bursts do). The number of tiles, or 0 if it can't be done */
int ipu_plan(uint32_t in, uint32_t out, uint32_t in_align, uint32_t out_align, uint32_t last_out, uint32_t in_round, uint32_t out_round,
             ipu_span s[IPU_MAX_TILES], uint32_t *down);

/* for checking the result: *down, the halvings along an axis (the IC's downsizer averages 2^down pixels), and where
   each of out pixels samples that halved input, as the conversion's tiles step. 0 if it can't be done */
int ipu_positions(uint32_t in, uint32_t out, int cols, double *pos, uint32_t *down);

/* NULL if IPU2 is here and free (an i.MX6, clocked, nobody's), else why not */
const char *ipu_why_not(void);
/* results are hwvideo's: OK started; UNSUPPORTED (not here, busy, the destination not contiguous memory, a
   size it can't do: convert in software); AGAIN (one is running); EINVAL */
int ipu_start(const ipu_src *src, void *dest, uint32_t dest_stride, uint32_t w, uint32_t h, unsigned flags, char *why, unsigned whylen);
/* 1 done, 0 not yet (the next tile started when one finishes), HWVIDEO_ERROR (IPU2 stopped answering: stopped) */
int ipu_poll(void);
int ipu_busy(void);                      /* (0.7.1) a conversion under way */
volatile uint32_t *ipu_pollword(void);   /* (0.8) the HWVideoIPU module's poll word, NULL without it */
void ipu_stop(void);                    /* (a conversion under way abandoned; IPU2 given up) */

#endif
