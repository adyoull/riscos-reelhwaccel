/*
 * coda.c - hwvideo's backend for the i.MX6's VPU (Chips&Media CODA960) on
 * RISC OS (the R-Comp ARMX6): H.264 as a stream decoder.
 *
 * As Linux's coda driver (drivers/media/platform/chips-media/coda:
 * coda_hw_init, coda_check_firmware, and coda-bit.c's decoder), and as
 * CODAProbe 0.02, which decoded every picture of three clips exactly as
 * FFmpeg on an ARMX6, now fed as packets arrive:
 *  - access units are copied into a ring (the stream buffer) and their
 *    ends and pts kept ("metas", as Linux's);
 *  - a picture is run (PIC_RUN) only when Linux's coda_job_ready would:
 *    at the end of the stream, or with two access units queued and the
 *    stream more than 512 bytes past the first one's end; a run that
 *    neither decoded nor showed anything holds until more arrives;
 *  - the decoded picture takes the first meta's pts; the rotator copies
 *    out the picture the run before chose, into one of out_buffers
 *    user-readable buffers, which is the frame given (held until
 *    released); a frame copied out is freed in FRM_DIS_FLG;
 *  - a flush ends the sequence (SEQ_END) and starts again at the next
 *    keyframe's SPS.
 * Polled (the busy flag, at most a second a command); the firmware
 * (NXP's vpu_fw_imx6q, named by ReelHWAccel$CODAFirmware, else (0.4.1)
 * Choices:ReelHWAccel.vpu_fw_imx6q, where the Reel package's !VPUFirmware
 * installs it) is loaded at the first open. One decoder at a time.
 *
 * (hwvideo 0.4) As Linux, which loads the firmware once and keeps the VPU
 * running: at close the firmware is left running and the memory kept
 * (firmware, stream, work, frames, picture buffers) for the program's
 * next decoder, or the same one's after a seek, which reuses what is big
 * enough; all of it is given back by hwvideo_close_all and at exit.
 * ReelHWAccel$CODAKeep set to 0: stopped and given back at close, as
 * before.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "hwvideo.h"
#include "coda.h"
#include "../common/contig.h"
#include "ipum.h"
#include "vpum.h"

#ifdef HWVIDEO_HOST
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r);
static _kernel_oserror *cswi(int n, _kernel_swi_regs *r) { return probe_swi(n, r); }
#else
static _kernel_oserror *cswi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }
#endif
uint32_t hwv_coda_read(uint32_t addr);
void hwv_coda_write(uint32_t addr, uint32_t value);
void hwv_coda_call(uint32_t fn, uint32_t r0, uint32_t r1);
void hwv_coda_copy(void *dst, const void *src, uint32_t n);

#define OS_ReadMonotonicTime 0x42
#define OS_Memory            0x68
#define OS_Hardware          0x7A
#define OS_SetVarVal         0x24
#define Wimp_ReadSysInfo     0x400F2
#define TaskManager_EnumerateTasks 0x42681
#define OS_Module            0x1E
#define OS_DynamicArea       0x66
#define OS_SynchroniseCodeAreas 0x6E
#define OS_MMUControl        0x6B
#define OS_FSControl         0x29
#define CHOICES_FIRMWARE     "Choices:ReelHWAccel.vpu_fw_imx6q"   /* (hwvideo 0.4.1: where !VPUFirmware puts it) */
#define ARMOP_CACHE_CLEAN_INVALIDATE_RANGE 21
#define DA_NOT_DRAGGABLE     (1u << 7)
#define DA_SPECIFIC_PAGES    (1u << 8)
#define DA_PMP               (1u << 20)
#define PAGE_NOT_CACHEABLE   (1u << 5)
#define PAGE_LOCK            (1u << 15)

/* the i.MX6 (imx6qdl.dtsi) */
#define CCM_PHYS     0x020C4000u
#define ANATOP_PHYS  0x020C8000u
#define SRC_PHYS     0x020D8000u
#define VPU_PHYS     0x02040000u
#define VPU_SIZE     0x3C000u
#define CCM_CCGR6    0x080
#define CCGR6_VPU    (3u << 14)
#define ANATOP_PMU_REG_CORE 0x140
#define ANATOP_DIGPROG      0x260
#define SRC_SCR      0x000
#define SRC_SCR_VPU  (1u << 2)

/* the CODA960 (coda_regs.h) */
#define BIT_CODE_RUN       0x000
#define BIT_CODE_DOWN      0x004
#define BIT_INT_CLEAR      0x00c
#define BIT_CODE_RESET     0x014
#define BIT_CUR_PC         0x018
#define BIT_CODE_BUF_ADDR  0x100
#define BIT_WORK_BUF_ADDR  0x104
#define BIT_PARA_BUF_ADDR  0x108
#define BIT_STREAM_CTRL    0x10c
#define BIT_FRAME_MEM_CTRL 0x110
#define BIT_BIT_STREAM_PARAM 0x114
#define BIT_TEMP_BUF_ADDR  0x118
#define BIT_RD_PTR         0x120
#define BIT_WR_PTR         0x124
#define BIT_AXI_SRAM_USE   0x140
#define BIT_FRM_DIS_FLG    0x150
#define BIT_BUSY           0x160
#define BIT_RUN_COMMAND    0x164
#define BIT_RUN_INDEX      0x168
#define BIT_RUN_COD_STD    0x16c
#define BIT_INT_ENABLE     0x170
#define BIT_INT_REASON     0x174
#define BIT_RUN_AUX_STD    0x178
#define CMD_FIRMWARE_VERNUM 0x1c0
#define COMMAND_SEQ_INIT   1
#define COMMAND_SEQ_END    2
#define COMMAND_PIC_RUN    3
#define COMMAND_SET_FRAME_BUF 4
#define COMMAND_FIRMWARE_GET 0xf
#define STREAM_END_FLAG    (1u << 2)
#define DEC_SEQ_INIT_ESCAPE 1u
#define FRAME_ENABLE_BWB   (1u << 12)
#define CODA_960           0xf020
#define ISRAM_HALFWORDS    2048
#define TEMPBUF_SIZE       (204 * 1024)
#define MAX_FRAMES         19
#define MAX_OUT            16
#define PARA_BUF_SIZE      (10 * 1024)
#define WORK_BUF_SIZE      (80 * 1024 + 512 * 1024)
#ifndef CODA_BB_SIZE
#define CODA_BB_SIZE       (4u << 20)       /* the stream ring: a power of two (the host tests use a small one) */
#endif
#define BB_SIZE            CODA_BB_SIZE
#define NMETA              64
#define GDI_WPROT_ERR_CLR  0x10a0
#define GDI_WPROT_RGN_EN   0x10ac
#define GDI_BUS_CTRL       0x10f0
#define GDI_BUS_STATUS     0x10f4
/* (hwvideo 0.5) CMD_DEC_PIC_OPTION's skip-frame mode, bits 3-4 (Linux's
   coda_regs.h: CODA_SKIP_FRAME_MODE (0x3 << 3)); its values as NXP's
   imx-lib's DecParam.skipframeMode: 1 every picture but I (IDR), 2
   non-reference pictures. A skipped picture says decoded frame -2.
   ReelHWAccel$CODASkipBits overrides the value used for non-reference
   skipping, for trying on the ARMX6 */
#define DEC_PIC_SKIP_SHIFT 3
#define SKIP_MODE_NONKEY   1u
#define SKIP_MODE_NONREF   2u
#define CUR_IDX_SKIPPED    (-2)

typedef struct { void *p; uint32_t phys, size, cap, area, pages, gen; int cached; } buf_t;   /* (size: as asked; cap: the pages'; gen: (0.9) which allocation) */
static uint32_t gen_count;                  /* (hwvideo 0.9) allocations so far: a buffer's gen, so a program can tell new memory at an old address */
typedef struct { uint32_t end; int64_t pts; int key; } meta_t;

struct coda {
    uint32_t ccm, anatop, src, vpu;
    uint32_t gate_was;
    int gate_ours, running, dead, closed, held;
    int skip_bits_env;                         /* (0.15) ReelHWAccel$CODASkipBits as read at the open, or -1 */
    buf_t code, temp, bb, work, para, slice, fb[MAX_FRAMES], out[MAX_OUT];
    int nout, out_state[MAX_OUT];           /* 0 free, 1 ready (not yet received), 2 held, 3 the rotator's (a run under way) */
    int64_t out_pts[MAX_OUT];
    int out_key[MAX_OUT];
    int ready[MAX_OUT], nready;             /* received in this order */
    uint32_t in, outpos;                    /* stream bytes written, and read by the VPU (mod 2^32) */
    meta_t meta[NMETA];
    int mhead, mcount;
    int64_t frame_pts[MAX_FRAMES];
    int frame_key[MAX_FRAMES];
    int seq, framebufs, nframes, hold, eos, eof;
    uint32_t hold_in, dis;
    int display_prev;
    int run_out;                            /* (hwvideo 0.3) the output buffer of the PIC_RUN under way, or -1 */
    int warm;                               /* (hwvideo 0.4) opened with the firmware left running */
    uint32_t t_open;
    /* (hwvideo 0.18) with the HWVideoIPU module, the VPU's interrupt starts the next run (vpum.h) */
    uint32_t vm;                            /* the module's workspace for the VPU, or 0: none, or not for this decoder */
    int vm_on;                              /* active: runs end in the module */
    uint32_t vm_res_r, vm_outq_w, vm_outq_r, vm_ends_w;
    uint32_t run_t0, run_us;                /* the run under way started: centiseconds, and microseconds */
    /* (hwvideo 0.3.1) where the time goes, logged at close */
    uint32_t runs, run_end, starved, all_held, chained, empty;
    uint64_t us_running, us_between, us_unseen;   /* (0.18) in runs; between them; from a run's end to the program seeing it */
    uint32_t armop_cci;                     /* the cache maintenance for cached picture buffers, or 0 (uncached) */
    int skip;                               /* (hwvideo 0.5) CODA_SKIP_...: pictures the VPU passes over undecoded */
    uint32_t skipped, skip_odd;             /* (0.5) pictures skipped; runs with skipping on that said neither (logged once) */
    uint32_t run_fed;                       /* (0.5.1) when stream last came for the run under way */
    uint32_t run_bits;                      /* (0.5.1) the skip bits the run under way was started with */
    uint32_t sps_key;                       /* (hwvideo 0.17) what the sequence's SPS says that its frames depend on, or 0 */
    int changing;                           /* (0.17) an SPS saying otherwise came: draining, before it's taken */
    int w, h, w16, h16, vw, vh, left, top;  /* (w, h: the size asked for; w16, h16 the stream's) */
    void (*log)(void *, const char *);
    void *log_handle;
    char err[256];
    coda *znext;                            /* (closed, with frames still held) */
};

static int busy;                            /* (one decoder at a time) */

/* (hwvideo 0.4) what a closed decoder leaves for the program's next one */
enum { K_FRAME, K_SLICE, K_OUT };
#define MAX_SPARE (MAX_FRAMES + 2 * MAX_OUT + 2)
static struct {
    int live;                               /* the firmware loaded and running, ours */
    uint32_t ccm, anatop, src, vpu, gate_was;
    int gate_ours;
    buf_t code, temp, bb, work, para;
    buf_t spare[MAX_SPARE];
    int kind[MAX_SPARE];
} kept;
static coda *current, *zombies;
static int exit_set;

static int keeping(void)
{
    const char *k = getenv("ReelHWAccel$CODAKeep");
    return !(k && k[0] == '0');
}

static void coda_log(coda *c, const char *fmt, ...)
{
    char t[256];
    va_list ap;
    void (*log)(void *, const char *) = __atomic_load_n(&c->log, __ATOMIC_RELAXED);   /* (a close put off by a worker clears it) */
    if (!log) return;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    log(c->log_handle, t);
}

static int fail(coda *c, int r, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err, sizeof c->err, fmt, ap);
    va_end(ap);
    coda_log(c, "coda: %s", c->err);
    if (r == HWVIDEO_ERROR) c->dead = 1;
    return r;
}

static uint32_t now_cs(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    cswi(OS_ReadMonotonicTime, &r);
    return (uint32_t)r.r[0];
}

/* (0.18) microseconds, mod 2^32: the monotonic time, and within its centisecond the HAL's counter (UnixLib's way) */
static uint32_t now_us(void)
{
    static uint32_t period;
    static int looked;
    _kernel_swi_regs r;
    uint32_t t, t2, n = 0;
    if (!looked) {
        looked = 1;
        memset(&r, 0, sizeof r);
        r.r[8] = 0; r.r[9] = 20;               /* HAL_CounterPeriod */
        if (!cswi(OS_Hardware, &r) && (uint32_t)r.r[0] - 1u < 100000000u) period = (uint32_t)r.r[0];
    }
    t = now_cs();
    if (!period) return t * 10000u;
    for (int i = 0; i < 4; i++, t = t2) {      /* (both from the same centisecond) */
        memset(&r, 0, sizeof r);
        r.r[8] = 0; r.r[9] = 21;               /* HAL_CounterRead: down to 0 */
        if (cswi(OS_Hardware, &r)) return t * 10000u;
        n = (uint32_t)r.r[0];
        if ((t2 = now_cs()) == t) break;
    }
    return t * 10000u + (n < period ? (uint32_t)((uint64_t)(period - 1 - n) * 10000u / period) : 0);
}

static uint32_t map_io(uint32_t phys, uint32_t size)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 13; r.r[1] = (long)phys; r.r[2] = (long)size;
    if (cswi(OS_Memory, &r)) return 0;
    return (uint32_t)r.r[3];
}

static uint32_t rd(uint32_t base, uint32_t off) { return hwv_coda_read(base + off); }
static void wr(uint32_t base, uint32_t off, uint32_t v) { hwv_coda_write(base + off, v); }

/* ---- memory: Physical Memory Pools of contiguous pages, user readable
   and writable, not cacheable (as hevcdec's; common/contig.h) ---- */

static uint32_t pool_stub;
static int pools_live;

static _kernel_oserror *cswi_c(int n, _kernel_swi_regs *r) { return cswi(n, r); }

/* the handler given back once no pool needs it */
static void stub_check(void)
{
    _kernel_swi_regs r;
    if (pools_live || !pool_stub) return;
    memset(&r, 0, sizeof r);
    r.r[0] = 7; r.r[2] = (long)pool_stub;
    cswi(OS_Module, &r);
    pool_stub = 0;
}

/* an area's pages unmapped and given back, and it removed: 0 done */
static int area_free(uint32_t area, uint32_t pages)
{
    _kernel_swi_regs r;
    uint32_t *l = pages ? malloc(pages * 12) : NULL;
    if (l) {
        for (uint32_t j = 0; j < pages; j++) { l[3 * j] = j; l[3 * j + 1] = 0xFFFFFFFFu; l[3 * j + 2] = 0; }
        memset(&r, 0, sizeof r);
        r.r[0] = 22; r.r[1] = (long)area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)pages;
        cswi(OS_DynamicArea, &r);
        r.r[0] = 21; r.r[1] = (long)area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)pages;
        cswi(OS_DynamicArea, &r);
        free(l);
    }
    memset(&r, 0, sizeof r);
    r.r[0] = 1; r.r[1] = (long)area;
    return cswi(OS_DynamicArea, &r) ? -1 : 0;
}

void (*coda_pool_freeing)(void *p);       /* (hwvideo 0.13) told before a pool goes: the GPU's import of it let go first */

static void pool_free(buf_t *b)
{
    if (!b->p) return;
    if (coda_pool_freeing) coda_pool_freeing(b->p);
    area_free(b->area, b->pages);
    memset(b, 0, sizeof *b);
    pools_live--;
    stub_check();
}

static coda *pool_for;                      /* (0.20) whose log a claim's note goes to, or NULL */

static const char *pool_alloc(buf_t *b, uint32_t size, const char *name, int cached)
{
    contig_look look;
    _kernel_swi_regs r;
    uint32_t pages = (size + 4095) >> 12, first, *l, phys[2];
    contig_app_page app = contig_read_app_page(cswi_c);
    const char *no;
    memset(b, 0, sizeof *b);
    if (!pool_stub) {
        memset(&r, 0, sizeof r);
        r.r[0] = 6; r.r[3] = 8;
        if (cswi(OS_Module, &r)) return "no RMA";
        pool_stub = (uint32_t)r.r[2];
        hwv_coda_write(pool_stub, 0xe1a0f00eu);   /* MOV PC, R14 (twice), in SVC mode */
        hwv_coda_write(pool_stub + 4, 0xe1a0f00eu);
        memset(&r, 0, sizeof r);
        r.r[0] = 1; r.r[1] = (long)pool_stub; r.r[2] = (long)(pool_stub + 4);
        cswi(OS_SynchroniseCodeAreas, &r);
    }
    if (!(l = malloc(pages * 12))) return "out of memory";
    memset(&r, 0, sizeof r);
    r.r[0] = 0; r.r[1] = -1; r.r[2] = 0; r.r[3] = -1;
    r.r[4] = (long)(DA_SPECIFIC_PAGES | DA_PMP | DA_NOT_DRAGGABLE);
    r.r[5] = (long)(pages << 12); r.r[6] = (long)pool_stub; r.r[7] = 0;
    r.r[8] = (long)(uintptr_t)name; r.r[9] = (long)pages;
    if (cswi(OS_DynamicArea, &r)) { free(l); stub_check(); return "no Physical Memory Pool"; }
    b->area = (uint32_t)r.r[1];
    b->p = (void *)(uintptr_t)(uint32_t)r.r[3];
    pools_live++;
    if ((no = contig_recommend(cswi_c, pages, 0xFFFFFFFFu, 0, &app, l, &look, &first)) != NULL) { free(l); pool_free(b); return no; }
    if (pool_for && (no = contig_said(cswi_c, &look, pages)) != NULL) coda_log(pool_for, "coda: %s: %s", name, no);
    for (uint32_t j = 0; j < pages; j++) { l[3 * j] = j; l[3 * j + 1] = first + j; l[3 * j + 2] = PAGE_LOCK; }
    memset(&r, 0, sizeof r);
    r.r[0] = 21; r.r[1] = (long)b->area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)pages;
    if (cswi(OS_DynamicArea, &r)) { free(l); pool_free(b); return "its pages couldn't be claimed"; }
    b->pages = pages;
    for (uint32_t j = 0; j < pages; j++) { l[3 * j] = j; l[3 * j + 1] = j; l[3 * j + 2] = PAGE_LOCK | (cached ? 0 : PAGE_NOT_CACHEABLE); }
    memset(&r, 0, sizeof r);
    r.r[0] = 22; r.r[1] = (long)b->area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)pages;
    if (cswi(OS_DynamicArea, &r)) { free(l); pool_free(b); return "its pages couldn't be mapped"; }
    free(l);
    for (int k = 0; k < 2; k++) {
        uint32_t blk[3] = { 0, (uint32_t)(uintptr_t)b->p + (k ? (pages - 1) << 12 : 0), 0 };
        memset(&r, 0, sizeof r);
        r.r[0] = 0x2200; r.r[1] = (long)(uintptr_t)blk; r.r[2] = 1;
        if (cswi(OS_Memory, &r)) { pool_free(b); return "OS_Memory 0 refused"; }
        phys[k] = blk[2];
    }
    if (phys[1] != phys[0] + ((pages - 1) << 12)) { pool_free(b); return "the pages weren't contiguous"; }
    b->phys = phys[0];
    b->size = size;
    b->cap = pages << 12;
    b->gen = ++gen_count;
    b->cached = cached;
    return NULL;
}

static int alloc_c(coda *c, buf_t *b, uint32_t size, const char *name, int cached)
{
    const char *no;
    pool_for = c;
    no = pool_alloc(b, size, name, cached);
    pool_for = NULL;
    if (no) return fail(c, HWVIDEO_UNSUPPORTED, "no memory for the %s (%u KB): %s", name, (unsigned)(size >> 10), no);
    return HWVIDEO_OK;
}
static int alloc(coda *c, buf_t *b, uint32_t size, const char *name) { return alloc_c(c, b, size, name, 0); }

/* (hwvideo 0.4) a buffer kept for later (or given back if not keeping) */
static void park(buf_t *b, int kind)
{
    if (!b->p) return;
    if (keeping())
        for (int i = 0; i < MAX_SPARE; i++)
            if (!kept.spare[i].p) { kept.spare[i] = *b; kept.kind[i] = kind; memset(b, 0, sizeof *b); return; }
    pool_free(b);
}

/* a kept buffer big enough (the smallest), else a new one; *reused counted.
   Kept ones of the kind too small (or cached when not, or not when) given back */
static int take(coda *c, buf_t *b, uint32_t size, int kind, const char *name, int cached, int *reused)
{
    int best = -1;
    for (int i = 0; i < MAX_SPARE; i++)
        if (kept.spare[i].p && kept.kind[i] == kind && kept.spare[i].cached == cached && kept.spare[i].cap >= size &&
            (best < 0 || kept.spare[i].cap < kept.spare[best].cap)) best = i;
    if (best >= 0) {
        *b = kept.spare[best];
        b->size = size;
        memset(&kept.spare[best], 0, sizeof kept.spare[best]);
        if (reused) ++*reused;
    }
    for (int i = 0; i < MAX_SPARE; i++)
        if (kept.spare[i].p && kept.kind[i] == kind && (kept.spare[i].cap < size || kept.spare[i].cached != cached)) pool_free(&kept.spare[i]);
    return best >= 0 ? HWVIDEO_OK : alloc_c(c, b, size, name, cached);
}

/* (hwvideo 0.3) a cached picture buffer's lines cleaned and invalidated:
   before the rotator writes it (nothing of the CPU's written back over
   it later) and after (no line read before the VPU wrote it) */
static void cci(coda *c, const buf_t *b)
{
    if (c->armop_cci && b->p) hwv_coda_call(c->armop_cci, (uint32_t)(uintptr_t)b->p, (uint32_t)(uintptr_t)b->p + b->size);
}

static uint32_t skip_bits(const coda *c);

/* ---- (hwvideo 0.18) the VPU's interrupt, through the HWVideoIPU module (vpum.h) ---- */

#define VO(f) ((uint32_t)offsetof(vpum_ws, f))
static void vw(coda *c, uint32_t off, uint32_t v) { hwv_coda_write(c->vm + off, v); }
static uint32_t vr(coda *c, uint32_t off) { return hwv_coda_read(c->vm + off); }

/* the module's workspace for the VPU, or 0: no module, an old one, or no interrupt */
static uint32_t vm_there(void)
{
    _kernel_swi_regs r;
    uint32_t w;
    memset(&r, 0, sizeof r);
    r.r[0] = 18; r.r[1] = (long)(uintptr_t)IPUM_NAME;
    if (cswi(OS_Module, &r) || !r.r[4]) return 0;
    w = (uint32_t)r.r[4];
    if (rd(w, offsetof(ipum_ws, magic)) != IPUM_MAGIC || rd(w, offsetof(ipum_ws, version)) != IPUM_VERSION ||
        rd(w, offsetof(ipum_ws, vpu_magic)) != VPUM_MAGIC || !(w = rd(w, offsetof(ipum_ws, vpu)))) return 0;
    if (rd(w, VO(magic)) != VPUM_MAGIC || rd(w, VO(version)) != VPUM_VERSION || rd(w, VO(ready)) != 1) return 0;
    return w;
}

/* ... to use: 0 too with ReelHWAccel$CODAInterrupt 0 */
static uint32_t vm_find(void)
{
    const char *v = getenv("ReelHWAccel$CODAInterrupt");
    return v && v[0] == '0' ? 0 : vm_there();
}

/* a sequence's frames are made: its runs are to end in the module */
static void vm_start(coda *c)
{
    if (!c->vm) return;
    vw(c, VO(active), 0);
    vw(c, VO(vpu), c->vpu);
    vw(c, VO(bb_phys), c->bb.phys); vw(c, VO(bb_mask), c->bb.size - 1); vw(c, VO(work_phys), c->work.phys);
    vw(c, VO(w16), (uint32_t)c->w16); vw(c, VO(ysize), (uint32_t)(c->w16 * c->h16)); vw(c, VO(nframes), (uint32_t)c->nframes);
    for (int k = 0; k < c->mcount; k++) vw(c, VO(ends) + 4 * (uint32_t)k, c->meta[(c->mhead + k) % NMETA].end);
    vw(c, VO(ends_r), 0); vw(c, VO(ends_w), c->vm_ends_w = (uint32_t)c->mcount);
    vw(c, VO(in), c->in); vw(c, VO(outpos), c->outpos);
    vw(c, VO(outq_r), 0); vw(c, VO(outq_w), c->vm_outq_w = 0);
    vw(c, VO(res_w), 0); vw(c, VO(res_r), c->vm_res_r = 0);
    vw(c, VO(running), 0); vw(c, VO(prev), 0xffffffffu); vw(c, VO(storm), 0);
    vw(c, VO(eos), (uint32_t)c->eos); vw(c, VO(skip_bits), skip_bits(c)); vw(c, VO(chain), 1);
    wr(c->vpu, BIT_INT_CLEAR, 1);
    vw(c, VO(active), 1);
    wr(c->vpu, BIT_INT_ENABLE, 1u << 3);       /* (the end of a PIC_RUN) */
    c->vm_on = 1;
}

/* the module let go: nothing of this decoder's is touched by it from here */
static void vm_stop(coda *c)
{
    if (!c->vm_on) return;
    wr(c->vpu, BIT_INT_ENABLE, 0);
    vw(c, VO(chain), 0);
    vw(c, VO(active), 0);
    wr(c->vpu, BIT_INT_CLEAR, 1);
    c->vm_on = 0;
    for (int i = 0; i < c->nout; i++) if (c->out_state[i] == 4) c->out_state[i] = 0;
}

/* ---- the VPU ---- */

static int wait_not_busy(coda *c)
{
    uint32_t t0 = now_cs();
    while (rd(c->vpu, BIT_BUSY)) if (now_cs() - t0 > 100) return -1;
    return 0;
}

/* (0.18) Whose the running firmware is: a program that dies without its exit handlers leaves the VPU running, and
   every open after that refused, until a restart. So ReelHWAccel$VPUOwner holds the task handle of the program that
   started it (0: not a Wimp task, so there's no telling), unset when it's stopped. (0.19) After it, the address of that
   program's pool handler: a piece of RMA of its own, never given back while it has a pool, so the areas with that
   handler are its own and nobody else's, and can be freed with it gone. */
#define OWNER_VAR "ReelHWAccel$VPUOwner"
static uint32_t my_task(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 5;
    return cswi(Wimp_ReadSysInfo, &r) ? 0 : (uint32_t)r.r[0];
}

static void owner_set(int mine)
{
    char t[24];
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    snprintf(t, sizeof t, "%08X %08X", (unsigned)(mine ? my_task() : 0), (unsigned)pool_stub);
    r.r[0] = (long)(uintptr_t)OWNER_VAR; r.r[1] = (long)(uintptr_t)t; r.r[2] = mine ? (long)strlen(t) : -1;
    cswi(OS_SetVarVal, &r);
}

/* 1 if the program that left the VPU running has gone: its task was named, and is no longer there */
static int owner_gone(void)
{
    const char *v = getenv(OWNER_VAR);
    uint32_t h = v ? (uint32_t)strtoul(v, NULL, 16) : 0, buf[4 * 16];
    _kernel_swi_regs r;
    if (!h) return 0;
    memset(&r, 0, sizeof r);
    for (int n = 0; n < 1000; n++) {
        r.r[1] = (long)(uintptr_t)buf; r.r[2] = sizeof buf;
        if (cswi(TaskManager_EnumerateTasks, &r)) return 0;
        for (uint32_t *p = buf; p < (uint32_t *)(uintptr_t)(uint32_t)r.r[1]; p += 4) if (p[0] == h) return 0;
        if ((int32_t)r.r[0] < 0) return 1;
    }
    return 0;
}

/* (0.19) its pool handler's address; 0: hwvideo 0.18's, which didn't say */
static uint32_t owner_stub(void)
{
    const char *v = getenv(OWNER_VAR);
    v = v ? strchr(v, ' ') : NULL;
    return v ? (uint32_t)strtoul(v, NULL, 16) : 0;
}

/* (0.19) the pools of a program that has gone (29 MB each time, for 960x540 or so), found by their handler:
   once the VPU is stopped nothing writes to them. IPU2 may be converting into one still, if the module had tiles left:
   then it's waited for, and with no end in a second they're all left */
static void owner_pools_free(coda *c, uint32_t stub)
{
    _kernel_swi_regs r;
    uint32_t w = 0, t0 = now_cs(), kb = 0;
    int n = 0, left = 0;
    int32_t a = -1, next;
    if (!stub || stub == pool_stub) return;
    memset(&r, 0, sizeof r);
    r.r[0] = 18; r.r[1] = (long)(uintptr_t)IPUM_NAME;
    if (!cswi(OS_Module, &r)) w = (uint32_t)r.r[4];
    if (w && rd(w, offsetof(ipum_ws, magic)) == IPUM_MAGIC)
        while (rd(w, offsetof(ipum_ws, state)) != IPUM_IDLE)
            if (now_cs() - t0 > 100) { coda_log(c, "coda: its memory left: IPU2 hasn't finished with it"); return; }
    for (int i = 0; i < 100000; i++) {          /* (the next one asked for before this one goes) */
        memset(&r, 0, sizeof r);
        r.r[0] = 3; r.r[1] = a;
        if (cswi(OS_DynamicArea, &r)) break;
        next = (int32_t)r.r[1];
        if (a != -1) {
            memset(&r, 0, sizeof r);
            r.r[0] = 2; r.r[1] = a;
            if (!cswi(OS_DynamicArea, &r) && (uint32_t)r.r[6] == stub && ((uint32_t)r.r[4] & DA_PMP)) {
                uint32_t size = (uint32_t)r.r[2];
                if (area_free((uint32_t)a, size >> 12)) left++;
                else { n++; kb += size >> 10; }
            }
        }
        if (next == -1) break;
        a = next;
    }
    if (n && !left) {                           /* and the handler */
        memset(&r, 0, sizeof r);
        r.r[0] = 7; r.r[2] = (long)stub;
        cswi(OS_Module, &r);
    }
    if (n || left) coda_log(c, "coda: %d of its buffers freed (%u KB)%s", n, (unsigned)kb, left ? ", some couldn't be" : "");
}

static int src_reset(coda *c)
{
    uint32_t t0;
    wr(c->src, SRC_SCR, rd(c->src, SRC_SCR) | SRC_SCR_VPU);
    t0 = now_cs();
    while (rd(c->src, SRC_SCR) & SRC_SCR_VPU) if (now_cs() - t0 > 10) return -1;
    return 0;
}

/* as coda_hw_reset: the memory interface stopped first; then the BIT
   processor and the VPU reset */
static int vpu_stop(coda *c)                   /* 0; -1: it may not have stopped (its memory best left alone) */
{
    uint32_t v, t0;
    int bad = 0;
    vm_stop(c);
    if (!c->running) return 0;
    wr(c->vpu, GDI_BUS_CTRL, 0x11);
    t0 = now_cs();
    while (rd(c->vpu, GDI_BUS_STATUS) != 0x77) if (now_cs() - t0 > 10) { coda_log(c, "coda: the VPU's memory interface didn't stop"); bad = -1; break; }
    wr(c->vpu, BIT_CODE_RUN, 0);
    v = rd(c->vpu, BIT_CODE_RESET);
    wr(c->vpu, BIT_CODE_RESET, v | 1);
    wr(c->vpu, BIT_CODE_RESET, v & ~1u);
    if (src_reset(c)) { coda_log(c, "coda: the VPU's reset (SRC) didn't finish"); bad = -1; }
    wr(c->vpu, GDI_BUS_CTRL, 0);
    c->running = 0;
    owner_set(0);
    return bad;
}

static void command_start(coda *c, uint32_t param, uint32_t cmd)
{
    wr(c->vpu, BIT_BIT_STREAM_PARAM, param);
    wr(c->vpu, BIT_FRM_DIS_FLG, c->dis);
    wr(c->vpu, BIT_FRAME_MEM_CTRL, FRAME_ENABLE_BWB);
    wr(c->vpu, BIT_WORK_BUF_ADDR, c->work.phys);
    wr(c->vpu, GDI_WPROT_ERR_CLR, 1);
    wr(c->vpu, GDI_WPROT_RGN_EN, 0);
    wr(c->vpu, BIT_BUSY, 1);
    wr(c->vpu, BIT_RUN_INDEX, 0);
    wr(c->vpu, BIT_RUN_COD_STD, 0);         /* H.264 decode */
    wr(c->vpu, BIT_RUN_AUX_STD, 0);
    wr(c->vpu, BIT_RUN_COMMAND, cmd);
}

static void command_done(coda *c)
{
    wr(c->vpu, BIT_INT_REASON, 0);
    wr(c->vpu, BIT_INT_CLEAR, 1);
}

static int command(coda *c, uint32_t param, uint32_t cmd)
{
    command_start(c, param, cmd);
    if (wait_not_busy(c)) return fail(c, HWVIDEO_ERROR, "the VPU stopped answering (command %u, PC &%X)", (unsigned)cmd,
                                      (unsigned)rd(c->vpu, BIT_CUR_PC));
    command_done(c);
    return HWVIDEO_OK;
}

static void collect(coda *c);
static void pump(coda *c);

/* (hwvideo 0.3) a PIC_RUN under way finished, waited for (flush, close) */
static int run_wait(coda *c)
{
    if (c->vm_on) {                            /* (0.18) no more started; the one under way ended; then the module let go */
        vw(c, VO(chain), 0);
        collect(c);
        if (c->run_out >= 0) {
            uint32_t t0 = now_cs();
            wr(c->vpu, BIT_BIT_STREAM_PARAM, STREAM_END_FLAG);
            while (c->run_out >= 0 && now_cs() - t0 <= 100) collect(c);
        }
        vm_stop(c);
    }
    if (c->run_out < 0) return HWVIDEO_OK;
    wr(c->vpu, BIT_BIT_STREAM_PARAM, STREAM_END_FLAG);   /* (0.5.1) a run waiting for stream: none is coming */
    if (wait_not_busy(c)) return fail(c, HWVIDEO_ERROR, "the VPU stopped answering (PIC_RUN, PC &%X)", (unsigned)rd(c->vpu, BIT_CUR_PC));
    return HWVIDEO_OK;
}

/* the firmware: as coda_hw_init (CODAProbe -f) */
static int load_firmware(coda *c, const char *name)
{
    FILE *f = fopen(name, "rb");
    uint8_t *raw = NULL;
    uint32_t n, *img, vernum;
    long len = 0;
    int native, r = HWVIDEO_OK;
    if (!f || fseek(f, 0, SEEK_END) || (len = ftell(f)) < 4096 || fseek(f, 0, SEEK_SET) || !(raw = malloc((size_t)len)) ||
        fread(raw, 1, (size_t)len, f) != (size_t)len) {
        r = fail(c, HWVIDEO_UNSUPPORTED, "can't read the firmware %s (%s)", name, f ? "too short" : strerror(errno));
        free(raw);
        if (f) fclose(f);
        return r;
    }
    fclose(f);
    {   /* an "MX" header skipped; native order reordered (Linux's coda_copy_firmware) */
        const uint8_t *s = raw;
        size_t sz = (size_t)len;
        if (s[0] == 'M' && s[1] == 'X') { s += 16; sz -= 16; }
        n = (uint32_t)(sz / 4) & ~1u;
        native = s[0] == 0x0e && s[1] == 0xe4;
        if ((r = alloc(c, &c->code, n * 4, "VPU firmware")) != HWVIDEO_OK) { free(raw); return r; }
        img = c->code.p;
        for (uint32_t i = 0; i < n; i += 2) {
            uint32_t a, b;
            memcpy(&a, s + 4 * i, 4);
            memcpy(&b, s + 4 * i + 4, 4);
            if (native) { img[i] = (b << 16) | (b >> 16); img[i + 1] = (a << 16) | (a >> 16); }
            else { img[i] = a; img[i + 1] = b; }
        }
        free(raw);
    }
    if ((r = alloc(c, &c->temp, TEMPBUF_SIZE, "VPU work")) != HWVIDEO_OK) return r;
    if (src_reset(c)) return fail(c, HWVIDEO_ERROR, "the VPU's reset (SRC) didn't finish");
    {
        const uint16_t *p = c->code.p;
        for (uint32_t i = 0; i < ISRAM_HALFWORDS; i++) wr(c->vpu, BIT_CODE_DOWN, (i << 16) | p[(i & ~3u) + 3 - (i & 3)]);
    }
    for (int i = 0; i < 64; i++) wr(c->vpu, BIT_CODE_BUF_ADDR + 4 * (uint32_t)i, 0);
    wr(c->vpu, BIT_TEMP_BUF_ADDR, c->temp.phys);
    wr(c->vpu, BIT_BIT_STREAM_PARAM, 0);
    wr(c->vpu, BIT_CODE_BUF_ADDR, c->code.phys);
    wr(c->vpu, BIT_CODE_RUN, 0);
    wr(c->vpu, BIT_STREAM_CTRL, 1u << 3);
    wr(c->vpu, BIT_FRAME_MEM_CTRL, FRAME_ENABLE_BWB);
    wr(c->vpu, BIT_AXI_SRAM_USE, 0);
    wr(c->vpu, BIT_INT_ENABLE, 0);
    {
        uint32_t v = rd(c->vpu, BIT_CODE_RESET);
        wr(c->vpu, BIT_CODE_RESET, v | 1);
        wr(c->vpu, BIT_CODE_RESET, v & ~1u);
    }
    c->running = 1;
    owner_set(1);
    wr(c->vpu, BIT_CODE_RUN, 1);
    wr(c->vpu, CMD_FIRMWARE_VERNUM, 0);
    if ((r = command(c, 0, COMMAND_FIRMWARE_GET)) != HWVIDEO_OK) return r;
    vernum = rd(c->vpu, CMD_FIRMWARE_VERNUM);
    if (vernum >> 16 != CODA_960) return fail(c, HWVIDEO_UNSUPPORTED, "the firmware says product &%04X, not a CODA960", (unsigned)(vernum >> 16));
    coda_log(c, "coda: CODA960, firmware %u.%u.%u", (unsigned)(vernum >> 12 & 15), (unsigned)(vernum >> 8 & 15), (unsigned)(vernum & 255));
    return HWVIDEO_OK;
}

/* (hwvideo 0.4.1) the firmware's file, made whole (OS_FSControl 37, so a
   path variable such as Choices: is read now): ReelHWAccel$CODAFirmware's,
   else Choices:ReelHWAccel.vpu_fw_imx6q if it's there; NULL if neither */
static const char *firmware_name(int *named)
{
    static char whole[1024];
    const char *fw = getenv("ReelHWAccel$CODAFirmware");
    _kernel_swi_regs r;
    FILE *f;
    *named = fw && *fw;
    if (!*named) fw = CHOICES_FIRMWARE;
    memset(&r, 0, sizeof r);
    r.r[0] = 37; r.r[1] = (long)(uintptr_t)fw; r.r[2] = (long)(uintptr_t)whole; r.r[5] = sizeof whole;
    if (cswi(OS_FSControl, &r) || r.r[5] <= 0) snprintf(whole, sizeof whole, "%s", fw);
    if (!*named) {
        if (!(f = fopen(whole, "rb"))) return NULL;
        fclose(f);
    }
    return whole;
}

static int module_here(const char *name)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 18; r.r[1] = (long)(uintptr_t)name;
    return cswi(OS_Module, &r) == NULL;
}

const char *coda_why_not(void)
{
    static char why[1100];
    const char *fw;
    FILE *f;
    int named;
    uint32_t anatop, digprog;
    if (!(fw = firmware_name(&named)))
        return "ReelHWAccel$CODAFirmware isn't set, and there's no " CHOICES_FIRMWARE " (NXP's firmware, on an ARMX6: "
               "!VPUFirmware in the Reel package fetches it)";
    if (!(f = fopen(fw, "rb"))) { snprintf(why, sizeof why, "can't read the firmware %s", fw); return why; }
    fclose(f);
    /* (0.4.1) not a Pi, nor RISC OS on Linux: the i.MX6's addresses aren't looked at there */
    if (module_here("VCHIQ")) return "a Raspberry Pi (VCHIQ), not an i.MX6";
    if (module_here("NativeSupport")) return "RISC OS on Linux, not an i.MX6";
    if (!(anatop = map_io(ANATOP_PHYS, 0x1000))) return "the i.MX6's registers can't be mapped";
    digprog = rd(anatop, ANATOP_DIGPROG);
    if (digprog >> 16 != 0x63 && digprog >> 16 != 0x61) { snprintf(why, sizeof why, "not an i.MX6 (DIGPROG &%08X)", (unsigned)digprog); return why; }
    return NULL;
}

/* the frames: kept for the next sequence (unless the VPU failed: it may
   still be writing them) */
static void free_frames(coda *c)
{
    for (int i = 0; i < MAX_FRAMES; i++) if (c->dead) pool_free(&c->fb[i]); else park(&c->fb[i], K_FRAME);
    if (c->dead) pool_free(&c->slice); else park(&c->slice, K_SLICE);
    c->framebufs = 0;
}

/* everything but the output buffers still held: the VPU stopped, the
   memory given back, the clock as it was */
static void release_hw(coda *c)
{
    vpu_stop(c);
    free_frames(c);
    pool_free(&c->bb); pool_free(&c->work); pool_free(&c->para);
    pool_free(&c->code); pool_free(&c->temp);
    if (c->gate_ours) { wr(c->ccm, CCM_CCGR6, (rd(c->ccm, CCM_CCGR6) & ~CCGR6_VPU) | c->gate_was); c->gate_ours = 0; }
}

static void free_all(coda *c)
{
    for (coda **z = &zombies; *z; z = &(*z)->znext) if (*z == c) { *z = c->znext; break; }
    for (int i = 0; i < MAX_OUT; i++) if (c->dead) pool_free(&c->out[i]); else park(&c->out[i], K_OUT);
    free(c);
}

/* (hwvideo 0.4) the firmware left running and its memory kept, for the next open */
static void keep_hw(coda *c)
{
    free_frames(c);
    kept.ccm = c->ccm; kept.anatop = c->anatop; kept.src = c->src; kept.vpu = c->vpu;
    kept.gate_was = c->gate_was; kept.gate_ours = c->gate_ours;
    kept.code = c->code; kept.temp = c->temp; kept.bb = c->bb; kept.work = c->work; kept.para = c->para;
    memset(&c->code, 0, sizeof c->code); memset(&c->temp, 0, sizeof c->temp); memset(&c->bb, 0, sizeof c->bb);
    memset(&c->work, 0, sizeof c->work); memset(&c->para, 0, sizeof c->para);
    c->gate_ours = 0; c->running = 0;
    kept.live = 1;
}

/* the kept firmware's: back into c (which then owns the VPU and that memory) */
static void adopt(coda *c)
{
    c->gate_was = kept.gate_was; c->gate_ours = kept.gate_ours;
    c->code = kept.code; c->temp = kept.temp; c->bb = kept.bb; c->work = kept.work; c->para = kept.para;
    memset(&kept.code, 0, sizeof kept.code); memset(&kept.temp, 0, sizeof kept.temp); memset(&kept.bb, 0, sizeof kept.bb);
    memset(&kept.work, 0, sizeof kept.work); memset(&kept.para, 0, sizeof kept.para);
    c->running = 1;
    kept.live = 0;
}

/* everything kept given back: the VPU stopped, the clock as it was */
void coda_release_kept(void)
{
    if (kept.live) {
        coda t;
        memset(&t, 0, sizeof t);
        t.ccm = kept.ccm; t.anatop = kept.anatop; t.src = kept.src; t.vpu = kept.vpu;
        adopt(&t);
        release_hw(&t);
    }
    for (int i = 0; i < MAX_SPARE; i++) pool_free(&kept.spare[i]);
}

/* (hwvideo 0.7) contiguous memory for others (hwvideo_rgb_alloc): a pool as the frames', not cacheable */
#define MAX_EXTRA 8
static buf_t extra[MAX_EXTRA];
static int extra_exit;
static void coda_exit(void);

void *coda_mem_alloc(uint32_t size, const char **why)
{
    for (int i = 0; i < MAX_EXTRA; i++)
        if (!extra[i].p) {
            const char *no = pool_alloc(&extra[i], size, "hwvideo RGB", 0);
            if (no) { if (why) *why = no; return NULL; }
            if (!extra_exit) { extra_exit = 1; atexit(coda_exit); }
            return extra[i].p;
        }
    if (why) *why = "too many";
    return NULL;
}

void coda_mem_free(void *p)
{
    for (int i = 0; p && i < MAX_EXTRA; i++) if (extra[i].p == p) pool_free(&extra[i]);
}

/* at exit: the decoder still open closed, frames still held given back, and what's kept */
static void coda_exit(void)
{
    for (int i = 0; i < MAX_EXTRA; i++) pool_free(&extra[i]);
    if (current) { coda_no_log(current); coda_close(current); }   /* (0.18: at exit its handle may have gone) */
    while (zombies) {
        coda *z = zombies;
        zombies = z->znext;
        for (int i = 0; i < MAX_OUT; i++) pool_free(&z->out[i]);
        free(z);
    }
    coda_release_kept();
}

int coda_open(coda **out, int width, int height, int out_buffers, void (*log)(void *, const char *), void *log_handle,
              char *why, size_t whylen)
{
    coda *c;
    const char *no = coda_why_not();
    int r, named;
    *out = NULL;
    if (no) { snprintf(why, whylen, "%s", no); return HWVIDEO_UNSUPPORTED; }
    if (busy) { snprintf(why, whylen, "the VPU is in use by another decoder"); return HWVIDEO_UNSUPPORTED; }
    if (width > 1920 || height > 1088) { snprintf(why, whylen, "%dx%d: at most 1920x1088", width, height); return HWVIDEO_UNSUPPORTED; }
    if (!(c = calloc(1, sizeof *c))) { snprintf(why, whylen, "out of memory"); return HWVIDEO_ERROR; }
    c->log = log; c->log_handle = log_handle;
    {
        const char *v = getenv("ReelHWAccel$CODASkipBits");
        c->skip_bits_env = v && *v >= '0' && *v <= '3' ? *v - '0' : -1;
    }
    c->w = width; c->h = height;
    c->nout = out_buffers < 2 ? 2 : out_buffers > MAX_OUT ? MAX_OUT : out_buffers;
    c->display_prev = -1;
    c->run_out = -1;
    {   /* cached picture buffers, if the cache can be cleaned (else not cacheable) */
        _kernel_swi_regs r;
        memset(&r, 0, sizeof r);
        r.r[0] = 2 | ARMOP_CACHE_CLEAN_INVALIDATE_RANGE << 8;
        /* (only when ReelHWAccel$CODACached is set: on the ARMX6, cleaning 3 MB twice a picture cost more than
           reading it uncached; 1080p decoding alone 18.1 pictures a second cached, 23.8 not cacheable) */
        if (getenv("ReelHWAccel$CODACached") && !cswi(OS_MMUControl, &r)) c->armop_cci = (uint32_t)r.r[0];
    }
    if (!(c->ccm = map_io(CCM_PHYS, 0x4000)) || !(c->anatop = map_io(ANATOP_PHYS, 0x1000)) || !(c->src = map_io(SRC_PHYS, 0x4000)) ||
        !(c->vpu = map_io(VPU_PHYS, VPU_SIZE))) {
        snprintf(why, whylen, "the VPU's registers can't be mapped");
        free(c);
        return HWVIDEO_UNSUPPORTED;
    }
    if (!exit_set) { atexit(coda_exit); exit_set = 1; }
    c->vm = c->armop_cci ? 0 : vm_find();      /* (0.18; cached picture buffers need the program before each run) */
    c->t_open = now_cs();
    if (kept.live) {                           /* (hwvideo 0.4) the firmware left running: still answering? */
        uint32_t vernum = 0;
        adopt(c);
        if (rd(c->vpu, BIT_CUR_PC)) {
            wr(c->vpu, CMD_FIRMWARE_VERNUM, 0);
            if (command(c, 0, COMMAND_FIRMWARE_GET) == HWVIDEO_OK) vernum = rd(c->vpu, CMD_FIRMWARE_VERNUM);
        }
        if (vernum >> 16 == CODA_960) c->warm = 1;
        else {
            coda_log(c, "coda: the firmware left running isn't answering (PC &%X): loaded again", (unsigned)rd(c->vpu, BIT_CUR_PC));
            c->dead = 0; c->err[0] = 0;
            release_hw(c);                      /* (stopped, and back to as it was) */
        }
    }
    if (!c->warm && !(rd(c->anatop, ANATOP_PMU_REG_CORE) >> 9 & 0x1f)) {
        snprintf(why, whylen, "the VPU's power domain (PU) is off");
        free(c);
        return HWVIDEO_UNSUPPORTED;
    }
    if (!c->warm) {
        uint32_t g = rd(c->ccm, CCM_CCGR6);
        if (!(g & CCGR6_VPU)) { c->gate_was = g & CCGR6_VPU; c->gate_ours = 1; wr(c->ccm, CCM_CCGR6, g | CCGR6_VPU); }
    }
    if (!c->warm && rd(c->vpu, BIT_CUR_PC) && owner_gone()) {
        /* (its buffers are still claimed, so whatever the VPU writes until it stops goes where it always did) */
        coda_log(c, "coda: the program that left the VPU running has gone: the VPU taken over");
        /* the module forgets it first, whether this decoder will use the module or not: else its tick takes the dead
           program's run as ended, and starts the next one it had queued on the new firmware */
        uint32_t w = vm_there(), stub = owner_stub();   /* (vpu_stop unsets the variable) */
        wr(c->vpu, BIT_INT_ENABLE, 0);
        if (w) { wr(w, VO(active), 0); wr(w, VO(running), 0); }
        wr(c->vpu, BIT_INT_CLEAR, 1);
        c->running = 1;
        if (!vpu_stop(c) && !rd(c->vpu, BIT_CUR_PC)) owner_pools_free(c, stub);
    }
    if (!c->warm && rd(c->vpu, BIT_CUR_PC)) {
        snprintf(why, whylen, "firmware is already running in the VPU (another program's, perhaps one keeping it: ReelHWAccel$CODAKeep)");
        release_hw(c);
        free(c);
        return HWVIDEO_UNSUPPORTED;
    }
    busy = 1;
    if (!c->warm &&
        ((r = load_firmware(c, firmware_name(&named))) != HWVIDEO_OK ||
         (r = alloc(c, &c->bb, BB_SIZE, "stream")) != HWVIDEO_OK || (r = alloc(c, &c->work, WORK_BUF_SIZE, "work")) != HWVIDEO_OK ||
         (r = alloc(c, &c->para, PARA_BUF_SIZE, "parameters")) != HWVIDEO_OK)) {
        snprintf(why, whylen, "%s", c->err);
        release_hw(c);
        free_all(c);
        busy = 0;
        return r;
    }
    {   /* the output buffers, for the largest picture asked for */
        uint32_t w16 = ((uint32_t)width + 15) & ~15u, h16 = ((uint32_t)height + 15) & ~15u;
        int reused = 0;
        for (int i = 0; i < c->nout; i++)
            if ((r = take(c, &c->out[i], w16 * h16 * 3 / 2, K_OUT, "picture", c->armop_cci != 0, &reused)) != HWVIDEO_OK) {
                snprintf(why, whylen, "%s", c->err);
                release_hw(c);
                free_all(c);
                busy = 0;
                return r;
            }
    }
    if (c->warm) coda_log(c, "coda: the firmware still running, opened in %u cs", (unsigned)(now_cs() - c->t_open));
    else coda_log(c, "coda: opened in %u cs", (unsigned)(now_cs() - c->t_open));
    c->err[0] = 0;
    current = c;
    *out = c;
    return HWVIDEO_OK;
}

/* ---- the stream ---- */

/* (hwvideo 0.17) an access unit's SPS, as far as its size: a bit reader over the NAL, its emulation prevention
   bytes left out */
typedef struct { const uint8_t *p, *end; int zeros, bit, bad; } bits_t;
static uint32_t bit(bits_t *b)
{
    uint32_t v;
    if (b->p >= b->end) { b->bad = 1; return 0; }
    v = *b->p >> (7 - b->bit) & 1;
    if (++b->bit == 8) {
        b->bit = 0;
        b->zeros = *b->p ? 0 : b->zeros + 1;
        b->p++;
        if (b->zeros >= 2 && b->p < b->end && *b->p == 3) { b->p++; b->zeros = 0; }
    }
    return v;
}
static uint32_t bits(bits_t *b, int n) { uint32_t v = 0; while (n--) v = v << 1 | bit(b); return v; }
static uint32_t ue(bits_t *b)
{
    int n = 0;
    while (!b->bad && !bit(b)) if (++n > 31) { b->bad = 1; return 0; }
    return b->bad ? 0 : (1u << n) - 1 + bits(b, n);
}
static int32_t se(bits_t *b) { uint32_t v = ue(b); return v & 1 ? (int32_t)(v / 2 + 1) : -(int32_t)(v / 2); }

static uint32_t mix(uint32_t h, uint32_t v) { for (int i = 0; i < 4; i++, v >>= 8) h = (h ^ (v & 255)) * 16777619u; return h; }

/* the SPS at p (after its NAL header) to end: its profile, level, size, cropping and number of reference frames, as
   one number (its VUI, which doesn't change the frames' size, left out). If it can't be read, all its bytes */
static uint32_t sps_mix(uint32_t h, const uint8_t *p, const uint8_t *end)
{
    bits_t b = { p, end, 0, 0, 0 };
    uint32_t profile = bits(&b, 8), v = bits(&b, 16) & 0xff, k = mix(mix(h, profile), v), n;   /* (the constraint flags left out) */
    ue(&b);
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 ||
        profile == 118 || profile == 128) {
        uint32_t chroma = ue(&b);
        k = mix(k, chroma);
        if (chroma == 3) bit(&b);
        ue(&b); ue(&b); bit(&b);
        if (bit(&b))                           /* the scaling lists */
            for (int i = 0; i < (chroma == 3 ? 12 : 8) && !b.bad; i++)
                if (bit(&b))
                    for (int j = 0, last = 8, next = 8; j < (i < 6 ? 16 : 64) && !b.bad; j++) {
                        if (next) next = (last + se(&b)) & 255;
                        if (next) last = next;
                    }
    }
    ue(&b);
    v = ue(&b);                                /* pic_order_cnt_type */
    if (v == 0) ue(&b);
    else if (v == 1) { bit(&b); se(&b); se(&b); for (n = ue(&b); n && !b.bad; n--) se(&b); }
    k = mix(k, ue(&b));                        /* reference frames */
    bit(&b);
    k = mix(k, ue(&b));                        /* the width and height, in macroblocks (or pairs) */
    k = mix(k, ue(&b));
    v = bit(&b);
    k = mix(k, v);
    if (!v) bit(&b);
    bit(&b);
    if (bit(&b)) for (int i = 0; i < 4; i++) k = mix(k, ue(&b));   /* cropping */
    if (!b.bad) return k;
    while (p < end) h = (h ^ *p++) * 16777619u;
    return h;
}

/* an access unit's SPSs (there's usually one or none), so: 0 if it has none. They come before its first slice, so
   the rest of the picture isn't looked through */
static uint32_t sps_key(const uint8_t *p, size_t len)
{
    uint32_t h = 2166136261u;
    int any = 0;
    for (size_t i = 0; i + 3 < len; i++) {
        int t;
        size_t e;
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        t = p[i + 3] & 31;
        if (t >= 1 && t <= 5) break;
        i += 3;
        if (t != 7) continue;
        for (e = i + 1; e < len && !(e + 2 < len && !p[e] && !p[e + 1] && p[e + 2] <= 1); e++) {}
        h = sps_mix(h, p + i + 1, p + e);
        any = 1;
        i = e - 1;
    }
    return any ? (h ? h : 1) : 0;
}

int coda_send(coda *c, const void *data, size_t len, int64_t pts, int keyframe)
{
    uint32_t mask = c->bb.size - 1, at;
    uint32_t key;
    if (c->dead) return HWVIDEO_ERROR;
    if (c->changing) return HWVIDEO_AGAIN;     /* (until the pictures before the change have all been received) */
    if (c->eos) { snprintf(c->err, sizeof c->err, "sent after the end of the stream"); return HWVIDEO_EINVAL; }
    if (len + 1024 > c->bb.size) { snprintf(c->err, sizeof c->err, "an access unit of %u bytes: too big", (unsigned)len); return HWVIDEO_EINVAL; }
    /* (hwvideo 0.17) an SPS with another size (or needing other frames) than the sequence's: the VPU would go on with
       the frames it was given, writing a bigger picture past their ends (iPlayer in Strada, its quality going up:
       green, torn pictures, and whatever memory was after them). So what's before it is drained as at the end of a
       stream, and coda_receive starts a new sequence; until then this isn't taken */
    if ((key = sps_key(data, len)) != 0 && c->sps_key && key != c->sps_key) {
        c->changing = 1;
        coda_log(c, "coda: the stream's SPS changed: a new sequence after the pictures before it");
        coda_send_eos(c);
        return HWVIDEO_AGAIN;
    }
    if ((c->in - c->outpos) + len + 512 >= c->bb.size || c->mcount == NMETA) return HWVIDEO_AGAIN;
    if (key) c->sps_key = key;
    at = c->in & mask;
    if (at + len <= c->bb.size) memcpy((uint8_t *)c->bb.p + at, data, len);
    else {
        memcpy((uint8_t *)c->bb.p + at, data, c->bb.size - at);
        memcpy(c->bb.p, (const uint8_t *)data + (c->bb.size - at), len - (c->bb.size - at));
    }
    c->in += (uint32_t)len;
    c->meta[(c->mhead + c->mcount) % NMETA] = (meta_t){ c->in, pts, keyframe };
    c->mcount++;
    c->hold = 0;
    if (c->vm_on) {                            /* (0.18) for the interrupt: the unit's end before the count that names it */
        vw(c, VO(ends) + 4 * (c->vm_ends_w % VPUM_NEND), c->in);
        vw(c, VO(in), c->in);
        vw(c, VO(ends_w), ++c->vm_ends_w);
        wr(c->vpu, BIT_WR_PTR, c->bb.phys + (c->in & mask));   /* (whichever run is under way) */
        c->run_fed = now_cs();
        pump(c);
        return HWVIDEO_OK;
    }
    /* (hwvideo 0.5.1) a run under way told of it, as Linux's coda_buf_queue does: a run that wants more
       stream than was there when it started (skipping, on the ARMX6, read further on) waits for it, and
       goes on once it's there (0.5 left it waiting: "stopped answering" after a second, in Reel) */
    if (c->run_out >= 0) { wr(c->vpu, BIT_WR_PTR, c->bb.phys + (c->in & mask)); c->run_fed = now_cs(); }
    pump(c);                                   /* (0.18) a run that has ended seen now, not at the next receive */
    return HWVIDEO_OK;
}

int coda_send_eos(coda *c)
{
    if (c->dead) return HWVIDEO_ERROR;
    if (c->changing && c->eos) return HWVIDEO_AGAIN;   /* (0.17: the program's own, with a change under way: after it) */
    c->eos = 1;
    c->hold = 0;
    if (c->vm_on) { vw(c, VO(eos), 1); collect(c); }   /* (0.18: the interrupt starts no more) */
    if (c->run_out >= 0) wr(c->vpu, BIT_BIT_STREAM_PARAM, STREAM_END_FLAG);   /* (0.5.1) a run under way: no more is coming */
    return HWVIDEO_OK;
}

/* the read pointer back from the VPU (coda_kfifo_sync_from_device) */
/* (0.5.1) where the VPU has read to, now (for the timeout's message) */
static uint32_t read_pos(coda *c)
{
    uint32_t rdp = rd(c->vpu, BIT_RD_PTR), mask = c->bb.size - 1;
    uint32_t o = (c->in & ~mask) | (rdp - c->bb.phys);
    if ((int32_t)(o - c->in) > 0) o -= c->bb.size;
    return o;
}

static void sync_from_rdptr(coda *c, uint32_t rdp)
{
    uint32_t mask = c->bb.size - 1;
    uint32_t o = (c->in & ~mask) | (rdp - c->bb.phys);
    if ((int32_t)(o - c->in) > 0) o -= c->bb.size;
    c->outpos = o;
    if (c->eos && (int32_t)(c->in - c->outpos) < 0) c->outpos = c->in;   /* (overshoot at the end: up to 512) */
}

static void sync_from_device(coda *c) { sync_from_rdptr(c, rd(c->vpu, BIT_RD_PTR)); }

static void sync_to_device(coda *c)
{
    uint32_t mask = c->bb.size - 1;
    wr(c->vpu, BIT_RD_PTR, c->bb.phys + (c->outpos & mask));
    wr(c->vpu, BIT_WR_PTR, c->bb.phys + (c->in & mask));
}

/* coda_job_ready */
static int job_ready(coda *c)
{
    /* (0.5.2) held for more stream only while more can come in: with the queue full (64 access units, or
       half the ring) a send is refused, nothing would clear the hold, and nothing more would be decoded
       (ReelEGL on the ARMX6: "No picture from coda in 5 s") */
    if (c->hold && c->mcount < NMETA && c->in - c->outpos < c->bb.size / 2) return 0;
    if (c->eos) return 1;
    if (c->mcount < 2) return 0;
    return (int32_t)(c->in - ((c->meta[c->mhead].end + 255) & ~255u)) > 512;
}

static int seq_init(coda *c)
{
    uint32_t v, lr, tb;
    int r;
    sync_to_device(c);
    wr(c->vpu, BIT_FRAME_MEM_CTRL, FRAME_ENABLE_BWB);
    c->dis = 0;
    wr(c->vpu, BIT_FRM_DIS_FLG, 0);
    wr(c->vpu, 0x180, c->bb.phys);           /* DEC_SEQ_BB_START */
    wr(c->vpu, 0x184, c->bb.size / 1024);    /* DEC_SEQ_BB_SIZE */
    wr(c->vpu, 0x188, 1u << 1);              /* DEC_SEQ_OPTION: REORDER_ENABLE */
    wr(c->vpu, 0x19c, 0);                    /* DEC_SEQ_X264_MV_EN */
    wr(c->vpu, 0x1a0, 512);                  /* DEC_SEQ_SPP_CHUNK_SIZE */
    if ((r = command(c, DEC_SEQ_INIT_ESCAPE | (c->eos ? STREAM_END_FLAG : 0), COMMAND_SEQ_INIT)) != HWVIDEO_OK) return r;
    sync_from_device(c);
    while (c->mcount && (int32_t)(c->outpos - c->meta[c->mhead].end) >= 0) { c->mhead = (c->mhead + 1) % NMETA; c->mcount--; }
    if (!rd(c->vpu, 0x1c0)) {                /* RET_DEC_SEQ_SUCCESS */
        if (c->eos && c->changing) { c->eof = 1; return HWVIDEO_AGAIN; }   /* (0.17: nothing in it, before the change) */
        if (c->eos) return fail(c, HWVIDEO_ERROR, "SEQ_INIT failed: error &%X", (unsigned)rd(c->vpu, 0x1e0));
        c->hold = 1;                         /* (not enough of the stream yet) */
        return HWVIDEO_AGAIN;
    }
    v = rd(c->vpu, 0x1c4);
    c->w16 = (int)((v >> 16 & 0xffff) + 15) & ~15;
    c->h16 = (int)((v & 0xffff) + 15) & ~15;
    c->nframes = (int)rd(c->vpu, 0x1cc);
    lr = rd(c->vpu, 0x1d8); tb = rd(c->vpu, 0x1dc);
    c->left = (int)(lr >> 10 & 0x3ff); c->top = (int)(tb >> 10 & 0x3ff);
    c->vw = c->w16 - c->left - (int)(lr & 0x3ff);
    c->vh = c->h16 - c->top - (int)(tb & 0x3ff);
    coda_log(c, "coda: %dx%d (shown %dx%d), %d frames, picture buffers %s", c->w16, c->h16, c->vw, c->vh, c->nframes,
             c->armop_cci ? "cached" : "not cacheable");
    /* (0.17) larger than was asked for at the open: the picture buffers made bigger as they're used (out_fits) */
    if (c->w16 > 1920 || c->h16 > 1088 || c->vw <= 0 || c->vh <= 0 || (c->left & 1) || (c->top & 1))
        return fail(c, HWVIDEO_UNSUPPORTED, "the stream is %dx%d (shown %dx%d): at most 1920x1088", c->w16, c->h16, c->vw, c->vh);
    if (c->nframes <= 0 || c->nframes > MAX_FRAMES) return fail(c, HWVIDEO_UNSUPPORTED, "%d frames needed: at most %d", c->nframes, MAX_FRAMES);
    c->seq = 1;
    return HWVIDEO_OK;
}

static int start_decoding(coda *c)
{
    uint32_t ysize = (uint32_t)(c->w16 * c->h16), *pw, t0 = now_cs();
    int r, reused = 0;
    if ((r = take(c, &c->slice, (uint32_t)(c->w16 / 16) * (uint32_t)(c->h16 / 16) * 3200 / 8 + 512, K_SLICE, "slices", 0, NULL)) != HWVIDEO_OK)
        return c->dead = 1, r;
    pw = c->para.p;
    memset(pw, 0, PARA_BUF_SIZE);
    for (int i = 0; i < c->nframes; i++) {
        uint32_t y;
        if ((r = take(c, &c->fb[i], ysize + ysize / 2 + ysize / 4, K_FRAME, "frame", 0, &reused)) != HWVIDEO_OK) return c->dead = 1, r;
        y = c->fb[i].phys;
        pw[(i * 3 + 0) ^ 1] = y;
        pw[(i * 3 + 1) ^ 1] = y + ysize;
        pw[(i * 3 + 2) ^ 1] = y + ysize + ysize / 4;
        pw[(96 + i) ^ 1] = y + ysize + ysize / 2;
    }
    wr(c->vpu, BIT_PARA_BUF_ADDR, c->para.phys);
    wr(c->vpu, 0x180, (uint32_t)c->nframes);   /* SET_FRAME_BUF_NUM */
    wr(c->vpu, 0x184, (uint32_t)c->w16);       /* SET_FRAME_BUF_STRIDE */
    for (uint32_t a = 0x190; a <= 0x1a4; a += 4) wr(c->vpu, a, 0);   /* no on-chip RAM */
    wr(c->vpu, 0x1bc, 0xffffffffu);            /* SET_FRAME_DELAY */
    wr(c->vpu, 0x1a8, 0x20262024);             /* frame cache: linear, YUV 4:2:0 */
    wr(c->vpu, 0x1ac, 2u << 24 | 32u << 16 | 8u << 8 | 8u);
    wr(c->vpu, 0x188, c->slice.phys);          /* SET_FRAME_SLICE_BB_START */
    wr(c->vpu, 0x18c, c->slice.size / 1024);
    wr(c->vpu, 0x1b8, (120u * 68) << 16 | 120u << 8 | 68u);
    if ((r = command(c, 0, COMMAND_SET_FRAME_BUF)) != HWVIDEO_OK) return r;
    c->framebufs = 1;
    c->display_prev = -1;
    vm_start(c);
    coda_log(c, "coda: %d frames ready in %u cs (%d kept from before)", c->nframes, (unsigned)(now_cs() - t0), reused);
    return HWVIDEO_OK;
}

/* (hwvideo 0.5) the skip-frame mode for the next run */
static uint32_t skip_bits(const coda *c)
{
    const char *v;
    if (c->skip == CODA_SKIP_NONKEY) return SKIP_MODE_NONKEY;
    if (c->skip != CODA_SKIP_NONREF) return 0;
    if (c->skip_bits_env >= 0) return (uint32_t)c->skip_bits_env;   /* ((0.15) read at the open, not every run) */
    (void)v;
    return SKIP_MODE_NONREF;
}

/* (hwvideo 0.3) a PIC_RUN into output buffer o started; not waited for */
static void pic_start(coda *c, int o)
{
    uint32_t ysize = (uint32_t)(c->w16 * c->h16);
    for (int i = 0; i < 16; i++) wr(c->vpu, 0x1800 + 4 * (uint32_t)i, 0x4040);   /* GDI: linear */
    for (int i = 0; i < 4; i++) wr(c->vpu, 0x1840 + 4 * (uint32_t)i, 0x4040);
    for (int i = 0; i < 16; i++) wr(c->vpu, 0x1850 + 4 * (uint32_t)i, 0x4040);
    wr(c->vpu, 0x1890, 0);
    wr(c->vpu, 0x184, MAX_FRAMES);             /* DEC_PIC_ROT_INDEX */
    wr(c->vpu, 0x188, c->out[o].phys);         /* the rotator's output: I420, stride w16 */
    wr(c->vpu, 0x18c, c->out[o].phys + ysize);
    wr(c->vpu, 0x190, c->out[o].phys + ysize + ysize / 4);
    wr(c->vpu, 0x1b8, (uint32_t)c->w16);
    wr(c->vpu, 0x180, 1u << 4);                /* ROT_MIR_ENABLE */
    c->run_bits = skip_bits(c);
    wr(c->vpu, 0x194, 1u << 10 | c->run_bits << DEC_PIC_SKIP_SHIFT);
    wr(c->vpu, 0x198, 0);
    wr(c->vpu, 0x1a0, 0);
    wr(c->vpu, 0x1a4, 0);
    wr(c->vpu, BIT_AXI_SRAM_USE, 0);
    sync_to_device(c);
    wr(c->vpu, 0x1d8, 0);                      /* RET_DEC_PIC_SUCCESS */
    wr(c->vpu, 0x1c8, 0);
    cci(c, &c->out[o]);
    c->out_state[o] = 3;                       /* (the rotator's, until the run ends) */
    c->run_out = o;
    c->run_t0 = c->run_fed = now_cs();
    c->run_us = now_us();
    if (c->vm_on) {                            /* (0.18: none is running, so the interrupt can't come until the command) */
        vw(c, VO(outpos), c->outpos);
        vw(c, VO(run_o), (uint32_t)o);
        vw(c, VO(run_bits), c->run_bits);
        vw(c, VO(run_t0), c->run_us);
        vw(c, VO(run_chained), 0);
        vw(c, VO(prev), (uint32_t)c->display_prev);
        vw(c, VO(running), 1);
    }
    command_start(c, c->eos ? STREAM_END_FLAG : 0, COMMAND_PIC_RUN);
}

/* a PIC_RUN that has ended, from its results: 1 if a picture came out, 0 if not */
static int pic_ended(coda *c, const vpum_res *v)
{
    uint32_t ok = v->ok, run_bits = v->bits;
    int cur = v->cur, disp = v->disp, shown = 0, o = (int)v->o;
    c->out_state[o] = 0;
    if (c->runs++ && c->run_end && (int32_t)(v->t0 - c->run_end) > 0) c->us_between += v->t0 - c->run_end;
    if ((int32_t)(v->t1 - v->t0) > 0) c->us_running += v->t1 - v->t0;   /* (the clock can be a few microseconds out) */
    c->run_end = v->t1;
    c->chained += v->chained;
    sync_from_rdptr(c, v->rdptr);
    c->dis = v->dis;
    if (c->display_prev >= 0) c->dis &= ~(1u << c->display_prev);   /* copied out: free again */
    if (!(ok & 1)) coda_log(c, "coda: a picture failed (success &%X)", (unsigned)ok);
    /* (0.5) -2, nothing decoded: a picture skipped, when skipping is on and the VPU has read past the
       first access unit queued (its pts goes with it); otherwise (as at the end, draining, skipping or
       not: 5 runs at the end of the ARMX6's 1080p clip) nothing consumed, as Linux's coda_finish_decode */
    /* (0.5.1) by the skip bits the run was started with, not the setting now: a player turns skipping on and
       off while runs are under way (0.5 judged by the setting now, so a skipped picture's pts could stay
       and every pts after it be one out, as on the ARMX6 with HWVTest -T) */
    if (cur == CUR_IDX_SKIPPED && run_bits && c->mcount && (int32_t)(c->outpos - c->meta[c->mhead].end) >= 0) {
        c->mhead = (c->mhead + 1) % NMETA; c->mcount--;
        c->skipped++;
    } else if (cur == CUR_IDX_SKIPPED && !run_bits) {
        /* (as 0.4.2: below, a run with nothing decoded or shown holds for more stream) */
    } else if (run_bits && cur < CUR_IDX_SKIPPED && !c->skip_odd++)   /* (-1 and an idle -2 are ordinary) */
        coda_log(c, "coda: with skipping on, a run said decoded frame %d", cur);
    if (cur < 0) c->empty++;
    if (cur >= 0 && cur < c->nframes) {        /* the decoded picture takes the first meta's pts */
        if (c->mcount) {
            c->frame_pts[cur] = c->meta[c->mhead].pts;
            c->frame_key[cur] = c->meta[c->mhead].key;
            c->mhead = (c->mhead + 1) % NMETA; c->mcount--;
        } else {
            c->frame_pts[cur] = HWVIDEO_NOPTS;
            c->frame_key[cur] = 0;
        }
    }
    if (c->display_prev >= 0 && c->display_prev < c->nframes) {   /* the rotator's copy: a frame */
        cci(c, &c->out[o]);                    /* (what the VPU wrote, seen) */
        c->out_pts[o] = c->frame_pts[c->display_prev];
        c->out_key[o] = c->frame_key[c->display_prev];
        c->out_state[o] = 1;
        c->ready[c->nready++] = o;
        shown = 1;
    }
    if (disp == -1 && c->eos) c->eof = 1;      /* nothing more to show */
    else if (cur < 0 && !(cur == CUR_IDX_SKIPPED && run_bits) && !shown && !(disp >= 0 && disp < c->nframes) && !c->eos) c->hold = 1;   /* more stream needed */
    c->display_prev = disp;
    return shown;
}

/* the PIC_RUN under way, once the VPU isn't busy (without the module, or when it's let go) */
static int pic_finish(coda *c)
{
    vpum_res v;
    v.t1 = now_us();                           /* (when it's noticed: it may have ended before) */
    v.t0 = c->run_us;
    command_done(c);
    v.o = (uint32_t)c->run_out; v.bits = c->run_bits; v.chained = 0;
    v.ok = rd(c->vpu, 0x1d8);
    v.dis = rd(c->vpu, BIT_FRM_DIS_FLG);
    v.cur = (int32_t)rd(c->vpu, 0x1dc);
    v.disp = (int32_t)rd(c->vpu, 0x1c4);
    v.rdptr = rd(c->vpu, BIT_RD_PTR);
    c->run_out = -1;
    return pic_ended(c, &v);
}

/* an output buffer nobody has, or -1 */
static int free_out(const coda *c)
{
    for (int i = 0; i < c->nout; i++) if (!c->out_state[i]) return i;
    return -1;
}

/* (0.17) output buffer o, which nobody has, big enough for this sequence's pictures */
static int out_fits(coda *c, int o)
{
    uint32_t need = (uint32_t)(c->w16 * c->h16) * 3 / 2;
    if (c->out[o].cap >= need) { c->out[o].size = need; return HWVIDEO_OK; }
    pool_free(&c->out[o]);
    return take(c, &c->out[o], need, K_OUT, "picture", c->armop_cci != 0, NULL);
}

/* (0.18) the runs that have ended taken in: the module's results, or, without it, the one the program started, if the
   VPU isn't busy. run_out is then the run under way, or -1 */
static void collect(coda *c)
{
    if (!c->vm_on) {
        if (c->run_out >= 0 && !rd(c->vpu, BIT_BUSY)) pic_finish(c);
        return;
    }
    for (;;) {
        uint32_t s[(offsetof(vpum_ws, outq_r) + 4) / 4];
        vpum_res v;
        hwv_coda_copy(s, (const void *)(uintptr_t)c->vm, sizeof s);
#define SN(f) s[offsetof(vpum_ws, f) / 4]
        if (SN(res_w) == c->vm_res_r) {        /* (none since "running" was read, so that's how things are) */
            c->run_out = SN(running) ? (int)SN(run_o) : -1;
            c->vm_outq_r = SN(outq_r);
            return;
        }
        hwv_coda_copy(&v, (const void *)(uintptr_t)(c->vm + VO(res) + (uint32_t)sizeof v * (c->vm_res_r % VPUM_NOUT)), sizeof v);
        vw(c, VO(res_r), ++c->vm_res_r);
        { uint32_t late = now_us() - v.t1; if ((int32_t)late > 0) c->us_unseen += late; }
        c->run_fed = now_cs();
        pic_ended(c, &v);
    }
}

/* the next run started, if none is under way and it wouldn't wait for stream; and with the module, every picture buffer
   nobody has queued for the runs after it: HWVIDEO_OK, or why one couldn't be made */
static int start_next(coda *c)
{
    int o, r = HWVIDEO_OK;
    if (c->vm_on) {
        for (int i = 0; i < c->nout; i++)
            if (!c->out_state[i]) {
                uint32_t q = VO(outq) + (uint32_t)sizeof(vpum_out) * (c->vm_outq_w % VPUM_NOUT);
                if ((r = out_fits(c, i)) != HWVIDEO_OK) break;
                vw(c, q, (uint32_t)i); vw(c, q + 4, c->out[i].phys);
                vw(c, VO(outq_w), ++c->vm_outq_w);
                c->out_state[i] = 4;
            }
        collect(c);                            /* (one may have ended, and the next not started for want of a buffer) */
    }
    if (c->run_out >= 0 || c->eof || !job_ready(c)) return r;
    if (c->vm_on) {
        if (c->vm_outq_r == c->vm_outq_w) return r;
        o = (int)vr(c, VO(outq) + (uint32_t)sizeof(vpum_out) * (c->vm_outq_r % VPUM_NOUT));
        vw(c, VO(outq_r), ++c->vm_outq_r);
    } else {
        if ((o = free_out(c)) < 0) return r;
        if ((r = out_fits(c, o)) != HWVIDEO_OK) return r;
    }
    pic_start(c, o);
    return HWVIDEO_OK;
}

/* (0.18) called wherever the program calls hwvideo: a run that has ended seen, and the next started */
static void pump(coda *c)
{
    if (c->dead || !c->seq || !c->framebufs || c->eof) return;
    collect(c);
    if (!c->eof) start_next(c);
}
void coda_tick(void) { if (current && !current->vm_on) pump(current); }   /* (the interrupt sees to it) */

int coda_receive(coda *c, coda_picture *p)
{
    for (;;) {
        int r;
        if (c->nready) {
            int b = c->ready[0];
            uint32_t ysize = (uint32_t)(c->w16 * c->h16);
            const uint8_t *base = c->out[b].p;
            memmove(c->ready, c->ready + 1, (size_t)--c->nready * sizeof c->ready[0]);
            c->out_state[b] = 2;
            c->held++;
            p->width = c->vw; p->height = c->vh;
            p->pts = c->out_pts[b];
            p->keyframe = c->out_key[b];
            p->planes[0] = base + (size_t)c->top * (size_t)c->w16 + (size_t)c->left;
            p->planes[1] = base + ysize + (size_t)(c->top / 2) * (size_t)(c->w16 / 2) + (size_t)(c->left / 2);
            p->planes[2] = base + ysize + ysize / 4 + (size_t)(c->top / 2) * (size_t)(c->w16 / 2) + (size_t)(c->left / 2);
            p->strides[0] = c->w16; p->strides[1] = p->strides[2] = c->w16 / 2;
            for (int i = 0; i < 3; i++) p->phys[i] = c->out[b].phys + (uint32_t)(p->planes[i] - base);
            p->buf = b;
            p->buf_base = c->out[b].p; p->buf_size = c->out[b].cap; p->buf_phys = c->out[b].phys;
            p->buf_gen = c->out[b].gen; p->buf_cached = c->out[b].cached;
            /* (0.16) the next run started before this picture is given, so the VPU decodes while the program shows it
               (it stood idle for exactly the time a picture took to show: 170 of 392 cs on the ARMX6) */
            pump(c);
            return HWVIDEO_OK;
        }
        if (c->dead) return HWVIDEO_ERROR;
        if (c->seq) collect(c);                /* the run under way: done yet? */
        if (c->nready) continue;
        if (c->run_out >= 0) {
            /* (0.5.1) a second with nothing more sent: a run waiting for stream goes on while the program sends */
            if (now_cs() - c->run_fed > 100) {
                if (c->vm_on && !rd(c->vpu, BIT_BUSY)) {   /* (0.18) ended, and the interrupt never came: without it */
                    coda_log(c, "coda: the VPU's interrupt didn't come: the module isn't used");
                    c->run_bits = vr(c, VO(run_bits)); c->run_us = vr(c, VO(run_t0));
                    vm_stop(c);
                    c->vm = 0;
                    c->run_fed = now_cs();
                    continue;
                }
                return fail(c, HWVIDEO_ERROR, "the VPU stopped answering (PIC_RUN, PC &%X; %u bytes of stream not read, %d access units "
                            "queued%s)", (unsigned)rd(c->vpu, BIT_CUR_PC), (unsigned)(c->in - read_pos(c)), c->mcount,
                            c->run_bits ? ", skipping" : "");
            }
            if (c->vm_on && !c->eof) start_next(c);   /* (buffers released since: queued for the interrupt) */
            return HWVIDEO_AGAIN;
        }
        if (c->eof && c->changing) {           /* (0.17) everything before the change given: ready for the new sequence */
            r = coda_flush(c);
            return r == HWVIDEO_OK ? HWVIDEO_AGAIN : r;
        }
        if (c->eof) return HWVIDEO_EOF;
        if (!job_ready(c)) { if (c->seq && !c->eos) c->starved++; return HWVIDEO_AGAIN; }
        if (!c->seq) {
            if ((r = seq_init(c)) != HWVIDEO_OK) return r == HWVIDEO_AGAIN ? HWVIDEO_AGAIN : r;
            if ((r = start_decoding(c)) != HWVIDEO_OK) return r;
            continue;
        }
        if ((r = start_next(c)) != HWVIDEO_OK) return r;
        if (c->run_out < 0 && !c->nready && !c->eof) { c->all_held++; return HWVIDEO_AGAIN; }   /* every picture buffer held: release some */
    }
}

/* (hwvideo 0.4.2) the run under way waited for, at most cs centiseconds:
   1 if one was under way (finished now, or still going after cs), 0 if
   none (more stream or a released buffer is what's needed), or (0.5.1)
   when the VPU has read everything sent: then the program's next packet is
   what's needed, and waiting would only hold it back */
static void (*idle_fn)(void);
void coda_set_idle(void (*fn)(void)) { idle_fn = fn; }

int coda_wait(coda *c, uint32_t cs)
{
    uint32_t t0 = now_cs();
    if (c->dead || c->run_out < 0) return 0;
    if (!c->eos && read_pos(c) == c->in) return 0;   /* (0.5.1) it has read everything sent: more stream is what it needs */
    while (now_cs() - t0 < cs) {
        if (c->vm_on ? vr(c, VO(res_w)) != c->vm_res_r : !rd(c->vpu, BIT_BUSY)) break;
        if (idle_fn) idle_fn();
    }
    return 1;
}

void coda_skip(coda *c, int mode)
{
    c->skip = mode;
    if (c->vm_on) vw(c, VO(skip_bits), skip_bits(c));
}
uint32_t coda_skipped(const coda *c) { return c->skipped; }

void coda_release(coda *c, int buf)
{
    if (!c || buf < 0 || buf >= MAX_OUT || c->out_state[buf] != 2) return;
    c->out_state[buf] = 0;
    if (--c->held == 0 && c->closed) free_all(c);
    else if (!c->closed) pump(c);              /* (0.18: it may be what the next run was waiting for) */
}

/* a seek: the sequence ended, everything sent forgotten; the next keyframe
   (with its SPS) starts again */
int coda_flush(coda *c)
{
    int r = HWVIDEO_OK;
    if (c->dead) return HWVIDEO_ERROR;
    if (run_wait(c) != HWVIDEO_OK) return HWVIDEO_ERROR;
    if (c->run_out >= 0) { command_done(c); c->out_state[c->run_out] = 0; c->run_out = -1; }   /* (its picture forgotten) */
    if (c->seq) r = command(c, 0, COMMAND_SEQ_END);
    free_frames(c);
    for (int i = 0; i < c->nready; i++) c->out_state[c->ready[i]] = 0;
    c->nready = 0;
    c->in = c->outpos = 0;
    c->mhead = c->mcount = 0;
    c->seq = c->hold = c->eos = c->eof = 0;
    c->changing = 0;
    c->sps_key = 0;
    c->dis = 0;
    c->display_prev = -1;
    return r;
}

void coda_close(coda *c)
{
    if (!c) return;
    if (c->runs) {
        uint32_t a = (uint32_t)(c->us_running / c->runs);
        char n[96];
        if (c->chained || c->vm_on || c->us_unseen)
            snprintf(n, sizeof n, "%u started by its interrupt; each seen by the program %u.%u ms after it ended", (unsigned)c->chained,
                     (unsigned)(c->us_unseen / c->runs / 1000), (unsigned)(c->us_unseen / c->runs / 100 % 10));
        else snprintf(n, sizeof n, "that includes the time until the program looked: no interrupt (HWVideoIPU 0.03)");
        coda_log(c, "coda: %u runs; the VPU running %u cs (%u.%u ms a run), idle between runs %u cs (%s)", (unsigned)c->runs,
                 (unsigned)(c->us_running / 10000), (unsigned)(a / 1000), (unsigned)(a / 100 % 10), (unsigned)(c->us_between / 10000), n);
        coda_log(c, "coda: %u runs decoded nothing; no run for want of stream %u times, with every picture buffer held %u times",
                 (unsigned)c->empty, (unsigned)c->starved, (unsigned)c->all_held);
    }
    if (c->skipped) coda_log(c, "coda: %u pictures skipped (not decoded)", (unsigned)c->skipped);
    if (!c->dead && run_wait(c) == HWVIDEO_OK && c->run_out >= 0) { command_done(c); c->run_out = -1; }
    if (c->seq && !c->dead) command(c, 0, COMMAND_SEQ_END);
    if (!c->dead && keeping()) keep_hw(c);     /* (hwvideo 0.4) left running for the next */
    else release_hw(c);
    busy = 0;
    current = NULL;
    for (int i = 0; i < MAX_OUT; i++) if (c->out_state[i] == 1 || c->out_state[i] >= 3) c->out_state[i] = 0;
    c->closed = 1;
    coda_no_log(c);                            /* (0.18: frames may be held past here, and the log handle not) */
    if (!c->held) free_all(c);                 /* (else the last release does) */
    else { c->znext = zombies; zombies = c; }
}

void coda_no_log(coda *c) { if (c) __atomic_store_n(&c->log, NULL, __ATOMIC_RELAXED); }
const char *coda_error(const coda *c) { return c->err; }
