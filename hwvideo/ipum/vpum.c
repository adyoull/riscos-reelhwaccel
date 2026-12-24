/*
 * vpum.c - the VPU's part of the HWVideoIPU module (see ../vpum.h): the
 * interrupt at the end of a PIC_RUN (BIT_INT_ENABLE bit 3, GIC_SPI 12, as
 * Linux's coda driver and imx6qdl.dtsi have it). It keeps the run's results
 * for hwvideo, then starts the next run with the same register writes, in
 * the same order, as coda.c's pic_start; only when that wouldn't have to
 * wait for stream, by coda.c's job_ready. At the end of the stream, and
 * whenever anything is out of the ordinary, it leaves the next run to
 * hwvideo.
 *
 * Built like ipum.c (freestanding, position independent); the host test
 * builds it with the register accesses through the fake.
 *
 * Part of riscos-reelhwaccel (hwvideo). GPL version 2 (see COPYING).
 */
#include <stddef.h>
#include <stdint.h>
#include "../vpum.h"

#ifdef IPUM_HOST
uint32_t hwv_coda_read(uint32_t addr);
void hwv_coda_write(uint32_t addr, uint32_t value);
uint32_t vpum_now(vpum_ws *w);
#define RD(o) hwv_coda_read(w->vpu + (o))
#define WR(o, v) hwv_coda_write(w->vpu + (o), (v))
#define HIDDEN
#define DSB() ((void)0)
#else
#define RD(o) (*(volatile uint32_t *)(uintptr_t)(w->vpu + (o)))
#define WR(o, v) (*(volatile uint32_t *)(uintptr_t)(w->vpu + (o)) = (v))
#define HIDDEN __attribute__((visibility("hidden")))
#define DSB() __asm__ volatile("dsb" ::: "memory")
/* header.s: OS_ReadMonotonicTime from IRQ mode; HAL_CounterRead with its static base */
HIDDEN uint32_t vpum_mono(void);
HIDDEN uint32_t vpum_count(void *fn, void *sb);

/* microseconds, mod 2^32, as coda.c's now_us */
static uint32_t vpum_now(vpum_ws *w)
{
    uint32_t t = vpum_mono() * 10000u, n;
    if (!w->hal_count) return t;
    n = vpum_count(w->hal_count, w->hal_count_sb);
    return n < w->hal_period ? t + (((w->hal_period - 1 - n) * w->hal_scale) >> 16) : t;
}
#endif

static void start(vpum_ws *w)
{
    const vpum_out *q = &w->outq[w->outq_r % VPUM_NOUT];
    uint32_t phys = q->phys, dis = RD(0x150);
    if (w->prev >= 0) dis &= ~(1u << w->prev);          /* (copied out: free again) */
    for (uint32_t i = 0; i < 16; i++) WR(0x1800 + 4 * i, 0x4040);   /* GDI: linear */
    for (uint32_t i = 0; i < 4; i++) WR(0x1840 + 4 * i, 0x4040);
    for (uint32_t i = 0; i < 16; i++) WR(0x1850 + 4 * i, 0x4040);
    WR(0x1890, 0);
    WR(0x184, 19);                                      /* DEC_PIC_ROT_INDEX (coda.c's MAX_FRAMES) */
    WR(0x188, phys);
    WR(0x18c, phys + w->ysize);
    WR(0x190, phys + w->ysize + w->ysize / 4);
    WR(0x1b8, w->w16);
    WR(0x180, 1u << 4);                                 /* ROT_MIR_ENABLE */
    w->run_bits = w->skip_bits;
    WR(0x194, 1u << 10 | w->run_bits << 3);
    WR(0x198, 0);
    WR(0x1a0, 0);
    WR(0x1a4, 0);
    WR(0x140, 0);                                       /* AXI_SRAM_USE */
    WR(0x120, w->bb_phys + (w->outpos & w->bb_mask));
    WR(0x124, w->bb_phys + (w->in & w->bb_mask));
    WR(0x1d8, 0);
    WR(0x1c8, 0);
    w->run_o = q->o;
    w->run_chained = 1;
    w->run_t0 = vpum_now(w);
    w->running = 1;
    w->outq_r++;
    w->chained++;
    WR(0x114, 0);                                       /* STREAM_PARAM (no end of stream here) */
    WR(0x150, dis);
    WR(0x110, 1u << 12);                                /* FRAME_ENABLE_BWB */
    WR(0x104, w->work_phys);
    WR(0x10a0, 1);
    WR(0x10ac, 0);
    WR(0x160, 1);                                       /* BUSY */
    WR(0x168, 0);
    WR(0x16c, 0);
    WR(0x178, 0);
    DSB();
    WR(0x164, 3);                                       /* PIC_RUN */
}

static void run_ended(vpum_ws *w);

/* the interrupt: 0 normally, 1 if the line should be disabled (it keeps coming with nothing of ours) */
HIDDEN int vpum_irq(vpum_ws *w)
{
    w->irqs++;
    if (!w->active || !w->vpu) { w->spurious++; return ++w->storm >= 64; }
    if (w->running && RD(0x160)) {
        /* The VPU raises it just before it says it isn't busy (the ARMX6: taken as not a run's end, as at first here,
           no other ever came). So it's given a moment; not if the run was only just started: then this is the last
           one's, seen twice */
        uint32_t n = 0;
        if (vpum_now(w) - w->run_t0 >= 200)
            while (n < VPUM_BUSY_LOOKS && RD(0x160)) n++;
        if (n > w->looks) w->looks = n;
        if (RD(0x160)) {                                /* (vpum_tick sees to the run, if it has ended) */
            WR(0x00c, 1);
            (void)RD(0x00c);
            w->still_busy++;
            return ++w->storm >= 64;
        }
    }
    WR(0x174, 0);                                       /* INT_REASON, INT_CLEAR; read back, so the line has dropped */
    WR(0x00c, 1);
    (void)RD(0x00c);
    if (!w->running) { w->spurious++; return ++w->storm >= 64; }
    run_ended(w);
    return 0;
}

/* every 10 cs, interrupts off: a run that ended without its interrupt (not busy at two of these in the same run) */
HIDDEN void vpum_tick(vpum_ws *w)
{
    if (!w->active || !w->vpu || !w->running || RD(0x160)) { w->tick_idle = 0; return; }
    if (w->tick_idle++ && w->tick_t0 == w->run_t0) {
        w->tick_idle = 0;
        w->missed++;
        WR(0x174, 0);
        WR(0x00c, 1);
        run_ended(w);
    }
    w->tick_t0 = w->run_t0;
}

static void run_ended(vpum_ws *w)
{
    uint32_t o, end;
    int went = 0, count;
    vpum_res *r;
    w->storm = 0;
    r = &w->res[w->res_w % VPUM_NOUT];
    r->o = w->run_o;
    r->ok = RD(0x1d8);
    r->dis = RD(0x150);
    r->cur = (int32_t)RD(0x1dc);
    r->disp = (int32_t)RD(0x1c4);
    r->rdptr = RD(0x120);
    r->bits = w->run_bits;
    r->t0 = w->run_t0;
    r->t1 = vpum_now(w);
    if ((int32_t)(r->t1 - r->t0) < 0) r->t1 += 10000;   /* (the centisecond's own interrupt still waiting for this one) */
    r->chained = w->run_chained;
    /* where the VPU has read to (coda.c's sync_from_device) */
    o = (w->in & ~w->bb_mask) | (r->rdptr - w->bb_phys);
    if ((int32_t)(o - w->in) > 0) o -= w->bb_mask + 1;
    w->outpos = o;
    /* the access unit it took, as pic_finish decides it */
    count = (int)(w->ends_w - w->ends_r);
    if (r->cur >= 0 && r->cur < (int32_t)w->nframes) { went = 1; if (count > 0) { w->ends_r++; count--; } }
    else if (r->cur == -2 && r->bits && count > 0 && (int32_t)(o - w->ends[w->ends_r % VPUM_NEND]) >= 0) { went = 1; w->ends_r++; count--; }
    if (w->prev >= 0 || (r->disp >= 0 && r->disp < (int32_t)w->nframes)) went = 1;   /* (a picture came out, or will) */
    end = count > 0 ? w->ends[w->ends_r % VPUM_NEND] : 0;
    if (went && w->chain && !w->eos && count >= 2 && (int32_t)(w->in - ((end + 255) & ~255u)) > 512 &&
        w->outq_w != w->outq_r && w->res_w + 1 - w->res_r < VPUM_NOUT)
        start(w);                                       /* (w->prev still the frame this run copied out) */
    else
        w->running = 0;
    w->prev = r->disp;
    DSB();
    w->res_w++;
}
