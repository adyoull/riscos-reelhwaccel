/*
 * ipu.c - (hwvideo 0.7) the i.MX6's IPU2 converting a frame (I420, where the
 * VPU wrote it) to 32bpp RGB with bytes R, G, B, T (the ARMX6 desktop's
 * "32 bpp TBGR"), scaled, into memory the program gives: the screen, or
 * any physically contiguous memory. As IPUProbe 0.02/0.03 measured it on
 * the ARMX6, and as Linux's ipu-image-convert drives it:
 *  - the Image Converter's post-processing task: IDMAC channel 11 reads the
 *    planes, the IC converts (CSC1: Linux's ipu-ic-csc.c tables) and
 *    resizes, channel 22 writes;
 *  - in tiles: the IC writes at most 1024 a side and shrinks at most 4:1;
 *    one resizer setting for the whole picture and the seams where its
 *    sampling meets an input edge (as Linux's), so no seams show; the IC
 *    stopped and set up again for each tile (Linux's lighter way between
 *    tiles of the same size gained 1% on the ARMX6, and seams placed this
 *    way rarely give two the same);
 *  - polled: ipu_poll starts the next tile when one has finished (its end
 *    of frame flag), so the ARM is free in between; a tile that hasn't
 *    finished in a second stops the conversion;
 *  - IPU2 only (IPU1 drives the display), and only when nobody else has it:
 *    taken at the start of a conversion and given up at its end.
 * IPU2 runs at 264 MHz and writes about 50 megapixels a second (IPUProbe 0.03):
 * 720p 18 ms, 1080p 41 ms, 1080p halved 13.5 ms.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "kernel.h"
#include "hwvideo.h"
#include "ipu.h"
#include "ipum.h"

uint32_t hwv_coda_read(uint32_t addr);       /* (coda_svc.S: SVC mode, DSB) */
void hwv_coda_write(uint32_t addr, uint32_t value);
void hwv_coda_copy(void *dst, const void *src, uint32_t n);

#ifdef HWVIDEO_HOST
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r);
static _kernel_oserror *iswi(int n, _kernel_swi_regs *r) { return probe_swi(n, r); }
#else
static _kernel_oserror *iswi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }
#endif

#define OS_Module            0x1E
#define OS_Memory            0x68
#define OS_ReadMonotonicTime 0x42

#define CCM_PHYS     0x020C4000u
#define CCM_CCGR3    0x74
#define SRC_PHYS     0x020D8000u              /* the reset controller: SRC_SCR bit 12 resets IPU2 (Linux's imx_src_reset_module) */
#define SRC_SCR_IPU2_RST (1u << 12)
#define IPU2_PHYS    0x02800000u
#define IPU_CM       0x00200000u
#define IPU_IC       0x00220000u
#define IPU_CPMEM    0x00300000u
#define IPU_TPM      0x00360000u
/* the common registers (Linux's ipu-prv.h) */
#define IPU_CONF        0x000
#define IPU_MEM_RST     0x0dc
#define IPU_GPR         0x0e4
#define IPU_CHA_DB_MODE_SEL 0x150
#define IPU_INT_CTRL0   0x03c                  /* (IPU_INT_CTRL_1: which of INT_STAT0's bits raise the sync interrupt) */
#define IPU_INT_STAT0   0x200
#define IPU_CHA_CUR_BUF 0x23c
#define IPU_CHA_BUF0_RDY 0x268
#define IDMAC_CHA_EN    0x8004
#define IPU_CONF_IC_EN  (1u << 2)
/* the IC's (Linux's ipu-ic.c) */
#define IC_CONF         0x000
#define IC_PP_RSC       0x00c
#define IC_IDMAC_1      0x018
#define IC_IDMAC_2      0x01c
#define IC_IDMAC_3      0x020
#define IC_CONF_PP_EN   (1u << 16)
#define IC_CONF_PP_CSC1 (1u << 17)
#define TPM_PP_CSC1     0x6060u
#define CH_IN  11                             /* MEM -> IC PP */
#define CH_OUT 22                             /* IC PP -> MEM */
#define CH_MASK ((1u << CH_IN) | (1u << CH_OUT))

static uint32_t cm, ic, cp, tp, ccm, src;     /* IPU2's (and the CCM's, the SRC's) registers, mapped (0: not yet) */
static int fresh;                              /* IPU2 reset and its memories cleared: once a program, and after a hang */
static uint32_t rd(uint32_t a) { return hwv_coda_read(a); }
static void wr(uint32_t a, uint32_t v) { hwv_coda_write(a, v); }

/* (0.8) a conversion is written out first as a list of register operations, tile by tile (ipum.h), then carried
   out: by the HWVideoIPU module's interrupt handler when it's loaded, else from ipu_poll as before */
static ipum_op ops[IPUM_MAX_OPS];
static uint32_t nops, first[IPUM_MAX_TILES + 2];
static void op(uint32_t a, uint32_t clear, uint32_t set)
{
    if (nops < IPUM_MAX_OPS) { ops[nops].addr = a; ops[nops].clear = clear; ops[nops].set = set; }
    nops++;
}
static void ow(uint32_t a, uint32_t v) { op(a, 0xFFFFFFFFu, v); }
static void run_ops(uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to; i++)
        wr(ops[i].addr, ops[i].clear == 0xFFFFFFFFu ? ops[i].set : (rd(ops[i].addr) & ~ops[i].clear) | ops[i].set);
}

static uint32_t now_cs(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    iswi(OS_ReadMonotonicTime, &r);
    return (uint32_t)r.r[0];
}

static uint32_t map_io(uint32_t phys, uint32_t size)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 13; r.r[1] = (long)phys; r.r[2] = (long)size;
    if (iswi(OS_Memory, &r)) return 0;
    return (uint32_t)r.r[3];
}

/* ---- the tiles ---- */

static uint32_t round_up(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

/* Linux's find_best_seam: the seam between tile index-1 and index, given the right/bottom edges so far */
static int best_seam(uint32_t index, uint32_t in_edge, uint32_t out_edge, uint32_t in_align, uint32_t out_align, uint32_t out_burst,
                     uint32_t d, uint32_t rz, uint32_t *in_seam, uint32_t *out_seam)
{
    int64_t out_start = (int64_t)out_edge - 1024 > (int64_t)(index * out_align) ? (int64_t)out_edge - 1024 : (int64_t)(index * out_align);
    uint32_t out_end = out_edge < index * 1024 + 1 ? out_edge : index * 1024 + 1;
    int64_t in_start = (int64_t)in_edge - (1024 << d) > (int64_t)(index * in_align) ? (int64_t)in_edge - (1024 << d) : (int64_t)(index * in_align);
    uint32_t in_end = in_edge < index * (1024u << d) + 1 ? in_edge : index * (1024u << d) + 1;
    uint64_t min_diff = ~0ull;
    int found = 0;
    for (uint32_t op = round_up((uint32_t)out_start, out_align); op < out_end; op += out_align) {
        uint64_t in_pos = ((uint64_t)op * rz) << d, a = (uint64_t)8192 * in_align, aligned = (in_pos + a / 2) / a * a, diff;
        uint32_t rounded = (uint32_t)(aligned / 8192);
        if (out_burst > 1 && (out_edge - op) % out_burst) continue;
        if ((int64_t)rounded < in_start) continue;
        if (rounded >= in_end) break;
        diff = in_pos > aligned ? in_pos - aligned : aligned - in_pos;
        if (diff < min_diff) { min_diff = diff; *in_seam = rounded; *out_seam = op; found = 1; }
    }
    return found;
}

int ipu_plan(uint32_t in, uint32_t out, uint32_t in_align, uint32_t out_align, uint32_t last_out, uint32_t in_round, uint32_t out_round,
             ipu_span s[IPU_MAX_TILES], uint32_t *down)
{
    uint32_t d = 0, din = in, rz, n, in_right = in, out_right = out;
    if (in < 2 || out < 2) return 0;
    while (din >= out * 2) { din >>= 1; d++; }
    if (d > 2 || in > out * 4) return 0;     /* (more than 4:1 smaller: as promised, though the IC could go a little further) */
    rz = 8192 * (din - 1) / (out - 1);
    if (rz > 0x3fff) return 0;
    n = ((din > out ? din : out) + 1023) / 1024;
    if (n > IPU_MAX_TILES) return 0;
    *down = d;
    for (uint32_t k = n - 1; k > 0; k--) {     /* the seams, from the far edge */
        uint32_t is, os;
        if (!best_seam(k, in_right, out_right, in_align, out_align, k < n - 1 ? 1 : last_out, d, rz, &is, &os)) return 0;
        s[k].ix = is; s[k].iw = in_right - is; s[k].ox = os; s[k].ow = out_right - os;
        in_right = is; out_right = os;
    }
    s[0].ix = 0; s[0].iw = in_right; s[0].ox = 0; s[0].ow = out_right;
    for (uint32_t k = 0; k < n; k++) {         /* each tile's step and sizes */
        int closest = k < n - 1;
        uint32_t dw = s[k].iw >> d, ow = s[k].ow, last, iw;
        if (dw < 2 || ow < 2) return 0;
        s[k].rsz = closest ? (8192 * dw + ow / 2) / ow : 8192 * (dw - 1) / (ow - 1);
        ow = round_up(ow, out_round);
        last = ow - 1;
        if (closest && (last * s[k].rsz) % 8192) last++;
        iw = round_up((((last * s[k].rsz) + 8191) / 8192 + 1) << d, in_round);
        if (ow > 1024 || (iw >> d) > 1024 || iw > 4096 || s[k].rsz > 0x3fff) return 0;
        s[k].ow = ow; s[k].iw = iw;
    }
    return (int)n;
}

/* the tiles for I420 to 32bpp, as Linux's: input columns start on 16 pixels (the chroma planes' addresses on 8 bytes)
   and read in 8s; output columns start on 2 and are written in 8s; rows on 2 both sides */
static int plan_axis(uint32_t in, uint32_t out, int cols, ipu_span s[IPU_MAX_TILES], uint32_t *down)
{
    return cols ? ipu_plan(in, out, 16, 2, 8, 8, 8, s, down) : ipu_plan(in, out, 2, 2, 2, 2, 2, s, down);
}

int ipu_positions(uint32_t in, uint32_t out, int cols, double *pos, uint32_t *down)
{
    ipu_span s[IPU_MAX_TILES];
    int n = plan_axis(in, out, cols, s, down);
    for (int k = 0; k < n; k++)
        for (uint32_t o = s[k].ox; o < s[k].ox + s[k].ow && o < out; o++)
            pos[o] = (double)(s[k].ix >> *down) + (double)(o - s[k].ox) * s[k].rsz / 8192;
    return n > 0;
}

/* ---- the channel parameter memory: two 160-bit words a channel (Linux's ipu-cpmem.c) ---- */

#define F(word, ofs, size) ((((word) * 160u + (ofs)) << 8) | (size))
#define F_UBO  F(0, 46, 22)
#define F_VBO  F(0, 68, 22)
#define F_BPP  F(0, 107, 3)
#define F_FW   F(0, 125, 13)
#define F_FH   F(0, 138, 12)
#define F_EBA0 F(1, 0, 29)
#define F_EBA1 F(1, 29, 29)
#define F_NPB  F(1, 78, 7)
#define F_PFS  F(1, 85, 4)
#define F_ID   F(1, 93, 2)
#define F_SLY  F(1, 102, 14)
#define F_WID0 F(1, 116, 3)
#define F_WID1 F(1, 119, 3)
#define F_WID2 F(1, 122, 3)
#define F_WID3 F(1, 125, 3)
#define F_SLUV F(1, 128, 14)
#define F_OFS0 F(1, 128, 5)
#define F_OFS1 F(1, 133, 5)
#define F_OFS2 F(1, 138, 5)
#define F_OFS3 F(1, 143, 5)

typedef struct { uint32_t w[16]; } chparam;   /* word 0: w[0..4], word 1: w[8..12] */

static void field(chparam *c, uint32_t wbs, uint32_t v)
{
    uint32_t bit = (wbs >> 8) % 160, size = wbs & 0xff, word = (wbs >> 8) / 160;
    uint32_t i = bit / 32, ofs = bit % 32, mask = (1u << size) - 1;
    uint32_t *d = &c->w[word * 8];
    v &= mask;
    d[i] = (d[i] & ~(mask << ofs)) | (v << ofs);
    if ((bit + size - 1) / 32 > i) {
        uint32_t sh = ofs ? 32 - ofs : 0;
        d[i + 1] = (d[i + 1] & ~(mask >> sh)) | (v >> sh);
    }
}

static void cpmem(int ch, const chparam *c)
{
    for (int k = 0; k < 16; k++) ow(cp + (uint32_t)ch * 64 + (uint32_t)k * 4, c->w[k]);
}

static uint32_t burst(uint32_t w) { return w % 16 ? 8 : 16; }

/* the input tile: I420 planar (Linux's YUV420: PFS 2), U and V counted from the tile's Y */
static void chan_in(uint32_t y, uint32_t u, uint32_t v, uint32_t ys, uint32_t uvs, uint32_t w, uint32_t h)
{
    chparam c;
    memset(&c, 0, sizeof c);
    field(&c, F_FW, w - 1); field(&c, F_FH, h - 1);
    field(&c, F_SLY, ys - 1);
    field(&c, F_PFS, 2);
    field(&c, F_SLUV, uvs - 1);
    field(&c, F_UBO, (u - y) / 8); field(&c, F_VBO, (v - y) / 8);
    field(&c, F_EBA0, y >> 3); field(&c, F_EBA1, y >> 3);
    field(&c, F_NPB, burst(w) - 1);
    field(&c, F_ID, 1);
    cpmem(CH_IN, &c);
}

/* the output tile: 32bpp, red at bit 0 of the word (the IDMAC counts offsets from the top): bytes R, G, B, T */
static void chan_out(uint32_t o, uint32_t stride, uint32_t w, uint32_t h)
{
    chparam c;
    memset(&c, 0, sizeof c);
    field(&c, F_FW, w - 1); field(&c, F_FH, h - 1);
    field(&c, F_SLY, stride - 1);
    field(&c, F_WID0, 7); field(&c, F_OFS0, 24);
    field(&c, F_WID1, 7); field(&c, F_OFS1, 16);
    field(&c, F_WID2, 7); field(&c, F_OFS2, 8);
    field(&c, F_WID3, 7); field(&c, F_OFS3, 0);
    field(&c, F_BPP, 0);
    field(&c, F_PFS, 7);
    field(&c, F_EBA0, o >> 3); field(&c, F_EBA1, o >> 3);
    field(&c, F_NPB, burst(w) - 1);
    field(&c, F_ID, 1);
    cpmem(CH_OUT, &c);
}

/* ---- the colour conversion: Linux's YCbCr to full-range RGB tables (out = 2^(scale-1) * (c.x / 256 + a / 4)) ---- */

typedef struct { int16_t c[3][3]; int16_t a[3]; uint32_t scale; } csc_t;
static const csc_t cscs[4] = {
    { { { 75, 0, 102 }, { 75, -25, -52 }, { 75, 129, 0 } }, { -223, 136, -277 }, 3 },     /* BT.601, video range */
    { { { 75, 0, 115 }, { 75, -14, -34 }, { 75, 135, 0 } }, { -248, 77, -289 }, 3 },      /* BT.709, video range */
    { { { 128, 0, 179 }, { 128, -44, -91 }, { 128, 227, 0 } }, { -359, 271, -454 }, 2 }, /* BT.601, full range */
    { { { 128, 0, 202 }, { 128, -24, -60 }, { 128, 238, 0 } }, { -403, 168, -475 }, 2 }, /* BT.709, full range */
};

static void csc(const csc_t *k)
{
    uint32_t c[3][3], a[3], b = tp + TPM_PP_CSC1;
    for (int i = 0; i < 3; i++) { a[i] = (uint16_t)k->a[i]; for (int j = 0; j < 3; j++) c[i][j] = (uint16_t)k->c[i][j]; }
    wr(b + 0, ((a[0] & 0x1fu) << 27) | ((c[0][0] & 0x1ffu) << 18) | ((c[1][1] & 0x1ffu) << 9) | (c[2][2] & 0x1ffu));
    wr(b + 4, ((a[0] & 0x1fe0u) >> 5) | (k->scale << 8));
    wr(b + 8, ((a[1] & 0x1fu) << 27) | ((c[0][1] & 0x1ffu) << 18) | ((c[1][0] & 0x1ffu) << 9) | (c[2][0] & 0x1ffu));
    wr(b + 12, (a[1] & 0x1fe0u) >> 5);
    wr(b + 16, ((a[2] & 0x1fu) << 27) | ((c[0][2] & 0x1ffu) << 18) | ((c[1][2] & 0x1ffu) << 9) | (c[2][1] & 0x1ffu));
    wr(b + 20, (a[2] & 0x1fe0u) >> 5);
}

/* ---- a conversion ---- */

static struct {
    int running;
    ipu_src s;
    uint32_t dest, stride;                     /* the destination's physical address */
    ipu_span xs[IPU_MAX_TILES], ys[IPU_MAX_TILES];
    int nx, ny, k;                             /* tiles; the one running */
    uint32_t dh, dv;                           /* the resizer's halvings (each tile's step in its span) */
    uint32_t t0;                               /* when it started */
    uint32_t mod;                              /* (0.8) the HWVideoIPU module's workspace, if it does the tiles */
} job;

/* (0.8) the HWVideoIPU module's workspace, if it's loaded, ours and its interrupt works: 0 otherwise */
static uint32_t module_ws(void)
{
    _kernel_swi_regs r;
    uint32_t w;
    memset(&r, 0, sizeof r);
    r.r[0] = 18; r.r[1] = (long)(uintptr_t)IPUM_NAME;
    if (iswi(OS_Module, &r) || !(w = (uint32_t)r.r[4])) return 0;
    if (rd(w + offsetof(ipum_ws, magic)) != IPUM_MAGIC || rd(w + offsetof(ipum_ws, version)) != IPUM_VERSION ||
        rd(w + offsetof(ipum_ws, ready)) != 1 || rd(w + offsetof(ipum_ws, state)) != IPUM_IDLE)
        return 0;
    return w;
}
#define MW(field) (job.mod + (uint32_t)offsetof(ipum_ws, field))

/* a contiguous destination's physical address, or 0: every page looked up at every start (no cache: memory freed
   and claimed again can be the same logical address over other pages) */
static uint32_t dest_phys(uint32_t log, uint32_t len)
{
    uint32_t first = log & ~0xfffu, pages = ((log + len - 1) >> 12) - (log >> 12) + 1, phys0 = 0, *l;
    _kernel_swi_regs r;
    if (!(l = malloc(pages * 12))) return 0;
    for (uint32_t i = 0; i < pages; i++) { l[3 * i] = 0; l[3 * i + 1] = first + (i << 12); l[3 * i + 2] = 0; }
    memset(&r, 0, sizeof r);
    r.r[0] = 0x2200; r.r[1] = (long)(uintptr_t)l; r.r[2] = (long)pages;   /* (logical in, physical out) */
    if (!iswi(OS_Memory, &r)) {
        phys0 = l[2];
        for (uint32_t i = 1; i < pages && phys0; i++) if (l[3 * i + 2] != phys0 + (i << 12)) phys0 = 0;
    }
    free(l);
    if (!phys0) return 0;
    return phys0 + (log & 0xfffu);
}

static void chan_off(int ch)
{
    uint32_t m = 1u << ch;
    op(cm + IDMAC_CHA_EN, m, 0);
    ow(cm + IPU_CHA_CUR_BUF, m);
    ow(cm + IPU_GPR, 0xf0000000u);
    ow(cm + IPU_CHA_BUF0_RDY, m);              /* (write one to clear, while IPU_GPR says so: none left ready) */
    ow(cm + IPU_GPR, 0);
    op(cm + IPU_CHA_DB_MODE_SEL, m, 0);
}

static void ic_stop(void)
{
    op(ic + IC_CONF, IC_CONF_PP_EN | IC_CONF_PP_CSC1, 0);
    chan_off(CH_IN);
    chan_off(CH_OUT);
}

/* the addresses of tile k's planes and output */
static void tile_addr(int k, uint32_t *y, uint32_t *u, uint32_t *v, uint32_t *o)
{
    const ipu_span *x = &job.xs[k % job.nx], *t = &job.ys[k / job.nx];
    *y = job.s.y + t->ix * job.s.ystride + x->ix;
    *u = job.s.u + (t->ix / 2) * job.s.uvstride + x->ix / 2;
    *v = job.s.v + (t->ix / 2) * job.s.uvstride + x->ix / 2;
    *o = job.dest + t->ox * job.stride + x->ox * 4;
}

/* tile k's operations */
static void tile_ops(int k)
{
    const ipu_span *x = &job.xs[k % job.nx], *t = &job.ys[k / job.nx];
    uint32_t y, u, v, o, rsc = (job.dv << 30) | (t->rsz << 16) | (job.dh << 14) | x->rsz, i1 = 0;
    tile_addr(k, &y, &u, &v, &o);
    if (k) ic_stop();
    ow(ic + IC_PP_RSC, rsc);
    chan_in(y, u, v, job.s.ystride, job.s.uvstride, x->iw, t->iw);
    chan_out(o, job.stride, x->ow, t->ow);
    if (burst(x->ow) == 16) i1 |= 1u << 2;      /* (CB2: the output's bursts of 16) */
    if (burst(x->iw) == 16) i1 |= 1u << 5;      /* (CB5: the input's) */
    op(ic + IC_IDMAC_1, (1u << 2) | (1u << 5) | (1u << 22), i1);
    op(ic + IC_IDMAC_2, 0x3ffu << 20, (t->ow - 1) << 20);
    op(ic + IC_IDMAC_3, 0x3ffu << 20, (x->ow - 1) << 20);
    op(cm + IPU_CHA_DB_MODE_SEL, CH_MASK, 0);
    ow(cm + IPU_CHA_CUR_BUF, CH_MASK);
    ow(cm + IPU_INT_STAT0, CH_MASK);
    ow(cm + IPU_CHA_BUF0_RDY, 1u << CH_IN);
    ow(cm + IPU_CHA_BUF0_RDY, 1u << CH_OUT);
    op(cm + IDMAC_CHA_EN, 0, CH_MASK);
    op(ic + IC_CONF, 0, IC_CONF_PP_EN | IC_CONF_PP_CSC1);
}

/* the finish: IPU2 given up (the IC stopped and switched off, so another program can have it) */
static void finish_ops(void)
{
    ic_stop();
    op(cm + IPU_CONF, IPU_CONF_IC_EN, 0);
    op(cm + IPU_INT_CTRL0, CH_MASK, 0);
}

static void give_up(void)
{
    run_ops(first[job.nx * job.ny], first[job.nx * job.ny + 1]);
    job.running = 0;
}

/* IPU2 reset by the SRC, as Linux at its start (a hung IC stays hung, for every program after, until this: the
   ARMX6 showed it), then its internal memories cleared. IPU2 alone: the display is IPU1's. 0 if it didn't finish */
static int ipu2_reset(void)
{
    uint32_t t0;
    fresh = 0;
    if (!src && !(src = map_io(SRC_PHYS, 0x1000))) return 0;
    wr(src, rd(src) | SRC_SCR_IPU2_RST);
    t0 = now_cs();
    while (rd(src) & SRC_SCR_IPU2_RST) if (now_cs() - t0 > 10) return 0;
    wr(cm + IPU_MEM_RST, 0x807FFFFFu);
    t0 = now_cs();
    while (rd(cm + IPU_MEM_RST) & 0x80000000u) if (now_cs() - t0 > 10) return 0;
    fresh = 1;
    return 1;
}

const char *ipu_why_not(void)
{
    if (!ccm && !(ccm = map_io(CCM_PHYS, 0x1000))) return "the i.MX6's clock controller can't be mapped";
    if ((rd(ccm + CCM_CCGR3) >> 6 & 3) == 0) return "IPU2's clock is off";
    if (!cm && (!(cm = map_io(IPU2_PHYS + IPU_CM, 0x10000)) || !(ic = map_io(IPU2_PHYS + IPU_IC, 0x1000)) ||
                !(cp = map_io(IPU2_PHYS + IPU_CPMEM, 0x1000)) || !(tp = map_io(IPU2_PHYS + IPU_TPM, 0x8000)))) {
        cm = 0;
        return "IPU2's registers can't be mapped";
    }
    if (job.running) return NULL;
    if (rd(cm + IPU_CONF) || rd(cm + IDMAC_CHA_EN) || rd(cm + IDMAC_CHA_EN + 4) || rd(ic + IC_CONF)) return "IPU2 is in use";
    return NULL;
}

int ipu_start(const ipu_src *src, void *dest, uint32_t dest_stride, uint32_t w, uint32_t h, unsigned flags, char *why, unsigned whylen)
{
    const char *no;
    uint32_t phys;
    if (!src || !dest || w < 2 || h < 2 || dest_stride < w * 4) { snprintf(why, whylen, "bad arguments"); return HWVIDEO_EINVAL; }
    if (job.running) { snprintf(why, whylen, "a conversion is under way"); return HWVIDEO_AGAIN; }
    if ((w & 7) || (h & 1)) { snprintf(why, whylen, "%ux%u: IPU2 writes widths in 8s and heights in 2s", (unsigned)w, (unsigned)h); return HWVIDEO_UNSUPPORTED; }
    if (((uintptr_t)dest & 7) || (dest_stride & 7)) { snprintf(why, whylen, "the destination isn't 8-byte aligned"); return HWVIDEO_UNSUPPORTED; }
    if ((src->y | src->u | src->v | src->ystride | src->uvstride) & 7) { snprintf(why, whylen, "the frame isn't 8-byte aligned"); return HWVIDEO_UNSUPPORTED; }
    if ((no = ipu_why_not()) != NULL) { snprintf(why, whylen, "%s", no); return HWVIDEO_UNSUPPORTED; }
    if (!(phys = dest_phys((uint32_t)(uintptr_t)dest, dest_stride * (h - 1) + w * 4))) {
        snprintf(why, whylen, "the destination isn't physically contiguous memory");
        return HWVIDEO_UNSUPPORTED;
    }
    memset(&job, 0, sizeof job);
    job.s = *src;
    job.dest = phys; job.stride = dest_stride;
    job.nx = plan_axis(src->w, w, 1, job.xs, &job.dh);
    job.ny = plan_axis(src->h, h, 0, job.ys, &job.dv);
    if (!job.nx || !job.ny) {
        snprintf(why, whylen, "IPU2 can't scale %ux%u to %ux%u (more than 4:1 smaller?)", (unsigned)src->w, (unsigned)src->h, (unsigned)w,
                 (unsigned)h);
        return HWVIDEO_UNSUPPORTED;
    }
    if (!fresh && !ipu2_reset()) { snprintf(why, whylen, "IPU2's reset didn't finish"); return HWVIDEO_UNSUPPORTED; }
    job.mod = module_ws();
    nops = 0;                                  /* the operations, tile by tile, then the finish */
    for (int k = 0; k < job.nx * job.ny; k++) {
        first[k] = nops;
        if (!k && job.mod) op(cm + IPU_INT_CTRL0, 0, CH_MASK);   /* (the tiles' ends raise IPU2's sync interrupt) */
        tile_ops(k);
    }
    first[job.nx * job.ny] = nops;
    finish_ops();
    first[job.nx * job.ny + 1] = nops;
    if (nops > IPUM_MAX_OPS) { snprintf(why, whylen, "too many tiles"); return HWVIDEO_UNSUPPORTED; }
    wr(cm + IPU_CONF, rd(cm + IPU_CONF) | IPU_CONF_IC_EN);
    csc(&cscs[(flags & HWVIDEO_RGB_BT709 ? 1 : 0) + (flags & HWVIDEO_RGB_FULL_RANGE ? 2 : 0)]);
    if (job.mod) {                             /* the module's: everything but tile 0, which is started here */
        hwv_coda_copy((void *)(uintptr_t)MW(ops), ops, nops * (uint32_t)sizeof ops[0]);
        hwv_coda_copy((void *)(uintptr_t)MW(first), first, (uint32_t)sizeof first);
        wr(MW(ntiles), (uint32_t)(job.nx * job.ny));
        wr(MW(stat), cm + IPU_INT_STAT0);
        wr(MW(ctrl), cm + IPU_INT_CTRL0);
        wr(MW(mask), CH_MASK);
        wr(MW(timeout_ticks), 10);             /* (a second for one tile) */
        wr(MW(tile), 0); wr(MW(seen), 0); wr(MW(ticks), 0);
        wr(MW(result), IPUM_NONE); wr(MW(pollword), 0);
        wr(MW(state), IPUM_RUNNING);
    }
    job.running = 1;
    run_ops(first[0], first[1]);
    job.t0 = now_cs();
    return HWVIDEO_OK;
}

/* (0.8) the module's poll word (1 when a conversion ends), or NULL without the module */
volatile uint32_t *ipu_pollword(void)
{
    uint32_t w = job.running ? job.mod : module_ws();
    return w ? (volatile uint32_t *)(uintptr_t)(w + offsetof(ipum_ws, pollword)) : NULL;
}

int ipu_busy(void) { return job.running; }

int ipu_poll(void)
{
    if (!job.running) return 1;
    if (job.mod) {                             /* (the module starts the tiles; it gives up a hung one itself) */
        uint32_t result;
        if (rd(MW(state)) != IPUM_IDLE) return 0;
        result = rd(MW(result));
        wr(MW(pollword), 0);
        job.running = 0;
        if (result == IPUM_HUNG) { ipu2_reset(); return HWVIDEO_ERROR; }
        return 1;
    }
    /* a tile is done when both channels have ended, as Linux (the read can end after the write when shrinking: the next
       tile started before it does stalls the IC, on the ARMX6 as Linux found) */
    if ((rd(cm + IPU_INT_STAT0) & CH_MASK) != CH_MASK) {
        if (now_cs() - job.t0 > 100) { give_up(); ipu2_reset(); return HWVIDEO_ERROR; }   /* (a second for one tile: it has stopped) */
        return 0;
    }
    if (++job.k == job.nx * job.ny) { give_up(); return 1; }
    run_ops(first[job.k], first[job.k + 1]);
    job.t0 = now_cs();
    return 0;
}

/* the tile under way left to finish (the IC stopped part way may hang, as Linux never does it), then IPU2 given up */
void ipu_stop(void)
{
    uint32_t t0 = now_cs();
    if (!job.running) return;
    if (job.mod) {                             /* (the module finishes at the tile's end) */
        if (rd(MW(state)) == IPUM_RUNNING) wr(MW(state), IPUM_STOPPING);
        while (rd(MW(state)) != IPUM_IDLE)
            if (now_cs() - t0 > 10) {          /* (it didn't end: taken back, given up here, reset) */
                wr(MW(state), IPUM_IDLE);
                give_up();
                ipu2_reset();
                wr(MW(pollword), 0);
                return;
            }
        wr(MW(pollword), 0);
        job.running = 0;
        return;
    }
    while ((rd(cm + IPU_INT_STAT0) & CH_MASK) != CH_MASK)
        if (now_cs() - t0 > 10) { give_up(); ipu2_reset(); return; }
    give_up();
}
