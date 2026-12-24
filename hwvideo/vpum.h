/*
 * vpum.h - (hwvideo 0.18) what hwvideo and the HWVideoIPU module share for
 * the i.MX6's VPU: when a PIC_RUN ends, the VPU's interrupt has the module
 * keep the run's results and start the next run at once, so the VPU isn't
 * idle until the program's next call. Everything a run needs is here before
 * it's wanted: the stream's bytes (written by coda_send), where each access
 * unit ends, and picture buffers nobody holds.
 *
 * Found through the module's ipum_ws (vpu_magic, vpu). Without it (or an
 * older module) hwvideo runs the VPU itself, from the program's calls.
 *
 * Who writes what, while active: the program in, ends, ends_w, outq,
 * outq_w, res_r, eos, skip_bits, chain; the interrupt the rest. The program
 * starts a run itself only when none is running (then no interrupt can
 * come), so the two never start one at the same time. Counters go up for
 * ever (mod 2^32); a ring's place is the counter mod its size.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_VPUM_H
#define HWVIDEO_VPUM_H

#include <stdint.h>

#define VPUM_MAGIC   0x4D555056u            /* "VPUM" */
#define VPUM_VERSION 1u
#define VPUM_BUSY_LOOKS 2000                /* (each a read of a VPU register: some hundreds of microseconds in all) */
#define VPUM_NEND    64                     /* (coda.c's NMETA) */
#define VPUM_NOUT    16                     /* (coda.c's MAX_OUT) */

typedef struct { uint32_t o, phys; } vpum_out;

typedef struct {                            /* a run that has ended */
    uint32_t o;                             /* the output buffer it was given */
    uint32_t ok, dis;                       /* RET_DEC_PIC_SUCCESS; BIT_FRM_DIS_FLG as the VPU left it */
    int32_t cur, disp;                      /* the frame decoded, the frame to show next */
    uint32_t rdptr, bits;                   /* BIT_RD_PTR; the skip bits it was started with */
    uint32_t t0, t1;                        /* microseconds (mod 2^32): started, ended */
    uint32_t chained;                       /* 1: started by the interrupt */
} vpum_res;

typedef struct {
    /* read together by hwvideo at each poll */
    uint32_t magic, version;
    uint32_t ready;                         /* 1: the VPU's interrupt is claimed */
    volatile uint32_t active;               /* 1: hwvideo has it (set and cleared by hwvideo) */
    volatile uint32_t running, run_o, run_t0;
    volatile uint32_t res_w, outq_r;
    /* set by hwvideo before active */
    uint32_t vpu;                           /* the registers (logical, for everyone) */
    uint32_t bb_phys, bb_mask, work_phys;
    uint32_t w16, ysize, nframes;
    /* the stream and what's queued */
    volatile uint32_t in, ends_w, outq_w, res_r, eos, skip_bits, chain;
    /* the interrupt's */
    volatile uint32_t outpos, ends_r, run_bits, run_chained;
    volatile int32_t prev;                  /* the frame the run under way copies out, or < 0 */
    volatile uint32_t irqs, spurious, chained, storm;
    volatile uint32_t still_busy, looks, missed;   /* interrupts with the VPU still busy; the most looks one waited; runs whose
                                               interrupt never came (vpum_tick) */
    uint32_t tick_idle, tick_t0;
    uint32_t device, claimed;
    void *hal_clear, *hal_disable, *hal_sb; /* (the veneer's) */
    void *hal_count, *hal_count_sb;         /* HAL_CounterRead */
    uint32_t hal_period, hal_scale;         /* its period; 10000 * 65536 / period */
    uint32_t ends[VPUM_NEND];
    vpum_out outq[VPUM_NOUT];
    vpum_res res[VPUM_NOUT];
} vpum_ws;

#endif
