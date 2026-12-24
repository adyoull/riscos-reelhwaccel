/*
 * show.h - (hwvideo 0.13) hwvideo_frame_show's ways (show.c), and what it
 * needs of hwvideo.c's frames. Internal to hwvideo.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_SHOW_H
#define HWVIDEO_SHOW_H

#include <stdint.h>
#include "hwvideo.h"
#include "ipu.h"

/* a frame's showing: the way its last show used, and the GPU's fence for it (0: none outstanding) */
typedef struct { int way; uint32_t fence; } hwv_show_state;

/* hwvideo.c's */
hwv_show_state *hwv_frame_show_state(hwvideo_frame *f);
int hwv_frame_ipu_src(const hwvideo_frame *f, ipu_src *s);  /* 1: a coda frame, its planes' physical addresses in s */
int hwv_not_core0(char *err, size_t n);
void hwv_tick(void);                      /* (0.18) the VPU looked at, from calls that wait for something else */

/* show.c's, for hwvideo.c */
void hwv_show_frame_gone(hwvideo_frame *f);  /* before a frame goes back: its GPU job and IPU2 job finished */
void hwv_show_shutdown(void);                /* (hwvideo_close_all, exit) imports released, RISC3D closed */

#endif
