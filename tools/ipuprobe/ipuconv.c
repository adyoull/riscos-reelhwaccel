/*
 * ipuconv.c - IPUProbe 0.02's -c: IPU2's Image Converter converting and
 * scaling NV12 to 32bpp RGB, checked and timed (see ipuprobe.c). Included
 * by ipuprobe.c.
 *
 * Part of riscos-reelhwaccel (tools/ipuprobe). GPL version 2.
 */

#define OS_ReadMonotonicTime   0x42
#define OS_Module              0x1E
#define OS_DynamicArea         0x66
#define OS_SynchroniseCodeAreas 0x6E
#define DA_NOT_DRAGGABLE       (1u << 7)
#define DA_SPECIFIC_PAGES      (1u << 8)
#define DA_PMP                 (1u << 20)
#define PAGE_NOT_CACHEABLE     (1u << 5)
#define PAGE_LOCK              (1u << 15)

/* IPU2's parts (Linux's ipu_type_imx6q offsets) */
#define IPU_CPMEM      0x00300000u
#define IPU_TPM        0x00360000u
/* the common registers (Linux's ipu-prv.h) */
#define IPU_FS_PROC_FLOW1 0x0a8
#define IPU_FS_PROC_FLOW2 0x0ac
#define IPU_MEM_RST    0x0dc
#define IPU_GPR        0x0e4
#define IPU_CHA_DB_MODE_SEL 0x150            /* (channels 0-31: + 4 * (ch / 32)) */
#define IPU_INT_STAT0  0x200
#define IPU_CHA_CUR_BUF 0x23c
#define IPU_CHA_BUF0_RDY 0x268
#define IDMAC_CHA_EN   0x8004
#define IDMAC_CHA_PRI  0x8014
#define IDMAC_CH_LOCK_EN_1 0x8024
#define IDMAC_CHA_BUSY 0x8100
#define IPU_CONF_IC_EN (1u << 2)
/* the IC's (Linux's ipu-ic.c) */
#define IC_PP_RSC      0x00c
#define IC_IDMAC_1     0x018
#define IC_IDMAC_2     0x01c
#define IC_IDMAC_3     0x020
#define IC_CONF_PP_EN   (1u << 16)
#define IC_CONF_PP_CSC1 (1u << 17)
#define TPM_PP_CSC1    0x6060u
/* the PP task's channels */
#define CH_IN  11                            /* IPUV3_CHANNEL_MEM_IC_PP */
#define CH_OUT 22                            /* IPUV3_CHANNEL_IC_PP_MEM */

static uint32_t i2cm, i2ic, i2cp, i2tp;     /* IPU2's registers, mapped */
static int speed_bad;
int ipu_speed, ipu_clock;                    /* (0.03) -s, -K */
static uint32_t rdr(uint32_t a) { return coda_svc_read(a); }
static void wrr(uint32_t a, uint32_t v) { coda_svc_write(a, v); }

static uint32_t now_cs(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    _kernel_swi(OS_ReadMonotonicTime, &r, &r);
    return (uint32_t)r.r[0];
}

/* ---- contiguous memory: a Physical Memory Pool, not cacheable (as CODAProbe's) ---- */

typedef struct { void *p; uint32_t phys, size, area, pages; } buf_t;
static uint32_t pool_stub;
static const char *pool_why;
static _kernel_oserror *swi_c(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }

static void pool_free(buf_t *b)
{
    _kernel_swi_regs r;
    uint32_t *l;
    if (!b->area) return;
    if (b->pages && (l = malloc(b->pages * 12)) != NULL) {
        for (uint32_t j = 0; j < b->pages; j++) { l[3 * j] = j; l[3 * j + 1] = 0xFFFFFFFFu; l[3 * j + 2] = 0; }
        memset(&r, 0, sizeof r);
        r.r[0] = 22; r.r[1] = (int)b->area; r.r[2] = (int)(uintptr_t)l; r.r[3] = (int)b->pages;
        _kernel_swi(OS_DynamicArea, &r, &r);
        r.r[0] = 21; r.r[1] = (int)b->area; r.r[2] = (int)(uintptr_t)l; r.r[3] = (int)b->pages;
        _kernel_swi(OS_DynamicArea, &r, &r);
        free(l);
    }
    memset(&r, 0, sizeof r);
    r.r[0] = 1; r.r[1] = (int)b->area;
    _kernel_swi(OS_DynamicArea, &r, &r);
    memset(b, 0, sizeof *b);
}

static int pool_alloc(buf_t *b, uint32_t size, const char *name)
{
    _kernel_swi_regs r;
    uint32_t pages = (size + 4095) >> 12, first, *l, phys[2];
    contig_app_page app = contig_read_app_page(swi_c);
    memset(b, 0, sizeof *b);
    pool_why = "out of memory";
    if (!pool_stub) {
        memset(&r, 0, sizeof r);
        r.r[0] = 6; r.r[3] = 8;
        if (_kernel_swi(OS_Module, &r, &r)) { pool_why = "no RMA"; return -1; }
        pool_stub = (uint32_t)r.r[2];
        coda_svc_write(pool_stub, 0xe1a0f00eu);
        coda_svc_write(pool_stub + 4, 0xe1a0f00eu);
        memset(&r, 0, sizeof r);
        r.r[0] = 1; r.r[1] = (int)pool_stub; r.r[2] = (int)(pool_stub + 4);
        _kernel_swi(OS_SynchroniseCodeAreas, &r, &r);
    }
    if (!(l = malloc(pages * 12))) return -1;
    memset(&r, 0, sizeof r);
    r.r[0] = 0; r.r[1] = -1; r.r[2] = 0; r.r[3] = -1;
    r.r[4] = (int)(DA_SPECIFIC_PAGES | DA_PMP | DA_NOT_DRAGGABLE);
    r.r[5] = (int)(pages << 12); r.r[6] = (int)pool_stub; r.r[7] = 0;
    r.r[8] = (int)(uintptr_t)name; r.r[9] = (int)pages;
    if (_kernel_swi(OS_DynamicArea, &r, &r)) { free(l); pool_why = "no Physical Memory Pool"; return -1; }
    b->area = (uint32_t)r.r[1];
    b->p = (void *)(uintptr_t)(uint32_t)r.r[3];
    if ((pool_why = contig_recommend(swi_c, pages, 0xFFFFFFFFu, &app, &first)) != NULL) { free(l); pool_free(b); return -1; }
    for (uint32_t j = 0; j < pages; j++) { l[3 * j] = j; l[3 * j + 1] = first + j; l[3 * j + 2] = PAGE_LOCK; }
    memset(&r, 0, sizeof r);
    r.r[0] = 21; r.r[1] = (int)b->area; r.r[2] = (int)(uintptr_t)l; r.r[3] = (int)pages;
    if (_kernel_swi(OS_DynamicArea, &r, &r)) { free(l); pool_why = "its pages couldn't be claimed"; pool_free(b); return -1; }
    b->pages = pages;
    for (uint32_t j = 0; j < pages; j++) { l[3 * j] = j; l[3 * j + 1] = j; l[3 * j + 2] = PAGE_LOCK | PAGE_NOT_CACHEABLE; }
    memset(&r, 0, sizeof r);
    r.r[0] = 22; r.r[1] = (int)b->area; r.r[2] = (int)(uintptr_t)l; r.r[3] = (int)pages;
    if (_kernel_swi(OS_DynamicArea, &r, &r)) { free(l); pool_why = "its pages couldn't be mapped"; pool_free(b); return -1; }
    free(l);
    for (int k = 0; k < 2; k++) {
        uint32_t blk[3] = { 0, (uint32_t)(uintptr_t)b->p + (k ? (pages - 1) << 12 : 0), 0 };
        memset(&r, 0, sizeof r);
        r.r[0] = 0x2200; r.r[1] = (int)(uintptr_t)blk; r.r[2] = 1;
        if (_kernel_swi(OS_Memory, &r, &r)) { pool_why = "OS_Memory 0 refused"; pool_free(b); return -1; }
        phys[k] = blk[2];
    }
    if (phys[1] != phys[0] + ((pages - 1) << 12)) { pool_why = "the pages weren't contiguous"; pool_free(b); return -1; }
    b->phys = phys[0];
    b->size = size;
    return 0;
}

/* ---- the channel parameter memory (CPMEM): two 160-bit words a channel (Linux's ipu-cpmem.c) ---- */

#define F(word, ofs, size) ((((word) * 160u + (ofs)) << 8) | (size))
#define F_UBO   F(0, 46, 22)
#define F_VBO   F(0, 68, 22)
#define F_SLY   F(1, 102, 14)
#define F_SLUV  F(1, 128, 14)
#define F_BPP   F(0, 107, 3)
#define F_FW    F(0, 125, 13)
#define F_FH    F(0, 138, 12)
#define F_EBA0  F(1, 0, 29)
#define F_EBA1  F(1, 29, 29)
#define F_NPB   F(1, 78, 7)
#define F_PFS   F(1, 85, 4)
#define F_ID    F(1, 93, 2)
#define F_WID0  F(1, 116, 3)
#define F_WID1  F(1, 119, 3)
#define F_WID2  F(1, 122, 3)
#define F_WID3  F(1, 125, 3)
#define F_OFS0  F(1, 128, 5)
#define F_OFS1  F(1, 133, 5)
#define F_OFS2  F(1, 138, 5)
#define F_OFS3  F(1, 143, 5)

typedef struct { uint32_t w[16]; } chparam;  /* word 0: w[0..4] (w[5..7] reserved), word 1: w[8..12] */

static void field(chparam *c, uint32_t wbs, uint32_t v)
{
    uint32_t bit = (wbs >> 8) % 160, size = wbs & 0xff, word = (wbs >> 8) / 160;
    uint32_t i = bit / 32, ofs = bit % 32, mask = size >= 32 ? 0xFFFFFFFFu : (1u << size) - 1;
    uint32_t *d = &c->w[word * 8];
    v &= mask;
    d[i] = (d[i] & ~(mask << ofs)) | (v << ofs);
    if ((bit + size - 1) / 32 > i) {
        uint32_t sh = ofs ? 32 - ofs : 0;
        d[i + 1] = (d[i + 1] & ~(mask >> sh)) | (v >> sh);
    }
}

static void cpmem_write(int ch, const chparam *c)
{
    for (int k = 0; k < 16; k++) wrr(i2cp + (uint32_t)ch * 64 + (uint32_t)k * 4, c->w[k]);
}

/* the IC's input: NV12, the tile's Y at phys, its CbCr uv bytes on */
static void chan_nv12(int ch, uint32_t w, uint32_t h, uint32_t stride, uint32_t phys, uint32_t uv, uint32_t burst)
{
    chparam c;
    memset(&c, 0, sizeof c);
    field(&c, F_FW, w - 1); field(&c, F_FH, h - 1);
    field(&c, F_SLY, stride - 1);
    field(&c, F_PFS, 4);                         /* (NV12) */
    field(&c, F_SLUV, stride - 1);
    field(&c, F_UBO, uv / 8); field(&c, F_VBO, 0);
    field(&c, F_EBA0, phys >> 3); field(&c, F_EBA1, phys >> 3);
    field(&c, F_NPB, burst - 1);
    field(&c, F_ID, 1);
    cpmem_write(ch, &c);
}

/* the IC's output: 32bpp, bytes R, G, B, T (red at bit 0 of the word: the IDMAC's offsets count from the top) */
static void chan_rgb32(int ch, uint32_t w, uint32_t h, uint32_t stride, uint32_t phys, uint32_t burst)
{
    chparam c;
    memset(&c, 0, sizeof c);
    field(&c, F_FW, w - 1); field(&c, F_FH, h - 1);
    field(&c, F_SLY, stride - 1);
    field(&c, F_WID0, 7); field(&c, F_OFS0, 32 - 8 - 0);     /* red, at bit 0 */
    field(&c, F_WID1, 7); field(&c, F_OFS1, 32 - 8 - 8);     /* green, bit 8 */
    field(&c, F_WID2, 7); field(&c, F_OFS2, 32 - 8 - 16);    /* blue, bit 16 */
    field(&c, F_WID3, 7); field(&c, F_OFS3, 32 - 8 - 24);    /* T, bit 24 */
    field(&c, F_BPP, 0);
    field(&c, F_PFS, 7);                         /* (RGB) */
    field(&c, F_EBA0, phys >> 3); field(&c, F_EBA1, phys >> 3);
    field(&c, F_NPB, burst - 1);
    field(&c, F_ID, 1);
    cpmem_write(ch, &c);
}

/* ---- colour conversion: Linux's ipu-ic-csc.c's YCbCr to full-range RGB tables ---- */

typedef struct { const char *name; int16_t c[3][3]; int16_t a[3]; int scale; double ky, kr, kgu, kgv, kb; int limited; } csc_t;
static const csc_t cscs[4] = {
    { "BT.601, video range", { { 75, 0, 102 }, { 75, -25, -52 }, { 75, 129, 0 } }, { -223, 136, -277 }, 3,
      255.0 / 219.0, 1.402 * 255 / 224, 0.344136 * 255 / 224, 0.714136 * 255 / 224, 1.772 * 255 / 224, 1 },
    { "BT.709, video range", { { 75, 0, 115 }, { 75, -14, -34 }, { 75, 135, 0 } }, { -248, 77, -289 }, 3,
      255.0 / 219.0, 1.5748 * 255 / 224, 0.187324 * 255 / 224, 0.468124 * 255 / 224, 1.8556 * 255 / 224, 1 },
    { "BT.601, full range", { { 128, 0, 179 }, { 128, -44, -91 }, { 128, 227, 0 } }, { -359, 271, -454 }, 2,
      1.0, 1.402, 0.344136, 0.714136, 1.772, 0 },
    { "BT.709, full range", { { 128, 0, 202 }, { 128, -24, -60 }, { 128, 238, 0 } }, { -403, 168, -475 }, 2,
      1.0, 1.5748, 0.187324, 0.468124, 1.8556, 0 },
};

static void csc_write(const csc_t *k)
{
    const uint16_t *a = (const uint16_t *)k->a;
    uint16_t c[3][3];
    uint32_t b = i2tp + TPM_PP_CSC1;
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) c[i][j] = (uint16_t)k->c[i][j];
    wrr(b + 0, ((a[0] & 0x1fu) << 27) | ((c[0][0] & 0x1ffu) << 18) | ((c[1][1] & 0x1ffu) << 9) | (c[2][2] & 0x1ffu));
    wrr(b + 4, ((a[0] & 0x1fe0u) >> 5) | ((uint32_t)k->scale << 8) | (0u << 10));
    wrr(b + 8, ((a[1] & 0x1fu) << 27) | ((c[0][1] & 0x1ffu) << 18) | ((c[1][0] & 0x1ffu) << 9) | (c[2][0] & 0x1ffu));
    wrr(b + 12, (a[1] & 0x1fe0u) >> 5);
    wrr(b + 16, ((a[2] & 0x1fu) << 27) | ((c[0][2] & 0x1ffu) << 18) | ((c[1][2] & 0x1ffu) << 9) | (c[2][1] & 0x1ffu));
    wrr(b + 20, (a[2] & 0x1fe0u) >> 5);
}

static uint8_t clip8(double v) { return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5); }

static void yuv_rgb(const csc_t *k, int y, int u, int v, uint8_t *o)
{
    double Y = k->limited ? (y - 16) * k->ky : y, U = u - 128, V = v - 128;
    o[0] = clip8(Y + k->kr * V);
    o[1] = clip8(Y - k->kgu * U - k->kgv * V);
    o[2] = clip8(Y + k->kb * U);
}

/* ---- the resizer (Linux's calc_resize_coeffs) ---- */

static int rsc_coeffs(uint32_t in, uint32_t out, uint32_t *resize, uint32_t *down)
{
    uint32_t t = in, d = 0;
    if (in > 4096 || out > 1024 || (out << 2) < in) return -1;
    while ((t > 1024 || t >= out * 2) && d < 2) { t >>= 1; d++; }
    *down = d;
    *resize = (uint32_t)((8192u * (t - 1)) / (out - 1));
    if (*resize >= 16384) *resize = 0x3FFF;
    return 0;
}

/* ---- one tile: start, wait for its end, stop ---- */

static void chan_off(int ch)
{
    uint32_t m = 1u << ch;
    wrr(i2cm + IDMAC_CHA_EN, rdr(i2cm + IDMAC_CHA_EN) & ~m);
    wrr(i2cm + IPU_CHA_CUR_BUF, m);
    wrr(i2cm + IPU_GPR, 0xf0000000u);
    if (rdr(i2cm + IPU_CHA_BUF0_RDY) & m) wrr(i2cm + IPU_CHA_BUF0_RDY, m);
    wrr(i2cm + IPU_GPR, 0);
    wrr(i2cm + IPU_CHA_DB_MODE_SEL, rdr(i2cm + IPU_CHA_DB_MODE_SEL) & ~m);
}

static void tile_stop(void)
{
    wrr(i2ic + IC_CONF, rdr(i2ic + IC_CONF) & ~(IC_CONF_PP_EN | IC_CONF_PP_CSC1));
    chan_off(CH_IN);
    chan_off(CH_OUT);
}

typedef struct {
    uint32_t in_phys, in_stride, in_h;         /* the NV12 picture: Y, then CbCr at in_stride * in_h */
    uint32_t out_phys, out_stride;
    uint32_t iw, ih, ow, oh;                   /* the whole pictures */
    int cols, rows;
} job_t;

static int tile_start(const job_t *j, int tx, int ty)
{
    uint32_t tiw = j->iw / (uint32_t)j->cols, tih = j->ih / (uint32_t)j->rows, tow = j->ow / (uint32_t)j->cols, toh = j->oh / (uint32_t)j->rows;
    uint32_t y = j->in_phys + (uint32_t)ty * tih * j->in_stride + (uint32_t)tx * tiw;
    uint32_t uv = j->in_phys + j->in_stride * j->in_h + (uint32_t)ty * (tih / 2) * j->in_stride + (uint32_t)tx * tiw;
    uint32_t o = j->out_phys + (uint32_t)ty * toh * j->out_stride + (uint32_t)tx * tow * 4;
    uint32_t rv, dv, rh, dh, i1;
    if (rsc_coeffs(tih, toh, &rv, &dv) || rsc_coeffs(tiw, tow, &rh, &dh)) return -1;
    wrr(i2ic + IC_PP_RSC, (dv << 30) | (rv << 16) | (dh << 14) | rh);
    chan_nv12(CH_IN, tiw, tih, j->in_stride, y, uv - y, tiw % 16 ? 8 : 16);
    chan_rgb32(CH_OUT, tow, toh, j->out_stride, o, tow % 16 ? 8 : 16);
    i1 = rdr(i2ic + IC_IDMAC_1) & ~((1u << 2) | (1u << 5) | (1u << 22));
    if (!(tow % 16)) i1 |= 1u << 2;            /* (CB2: the output's bursts of 16) */
    if (!(tiw % 16)) i1 |= 1u << 5;            /* (CB5: the input's) */
    wrr(i2ic + IC_IDMAC_1, i1);
    wrr(i2ic + IC_IDMAC_2, (rdr(i2ic + IC_IDMAC_2) & ~(0x3ffu << 20)) | ((toh - 1) << 20));
    wrr(i2ic + IC_IDMAC_3, (rdr(i2ic + IC_IDMAC_3) & ~(0x3ffu << 20)) | ((tow - 1) << 20));
    wrr(i2cm + IPU_CHA_DB_MODE_SEL, rdr(i2cm + IPU_CHA_DB_MODE_SEL) & ~((1u << CH_IN) | (1u << CH_OUT)));
    wrr(i2cm + IPU_CHA_CUR_BUF, (1u << CH_IN) | (1u << CH_OUT));
    wrr(i2cm + IPU_INT_STAT0, 1u << CH_OUT);   /* (its end of frame, cleared) */
    wrr(i2cm + IPU_CHA_BUF0_RDY, 1u << CH_IN);
    wrr(i2cm + IPU_CHA_BUF0_RDY, 1u << CH_OUT);
    wrr(i2cm + IDMAC_CHA_EN, rdr(i2cm + IDMAC_CHA_EN) | (1u << CH_IN) | (1u << CH_OUT));
    wrr(i2ic + IC_CONF, rdr(i2ic + IC_CONF) | IC_CONF_PP_EN | IC_CONF_PP_CSC1);
    return 0;
}

static int tile_done(void) { return (rdr(i2cm + IPU_INT_STAT0) >> CH_OUT) & 1; }

/* (0.03) the next tile the light way, as Linux's ipu-image-convert does between tiles of the same size: the
   channels left enabled (paused at their end of frame), given the tile's addresses and made ready again */
static int opt_light, opt_lock, opt_pri;
static void tile_next(const job_t *j, int tx, int ty)
{
    uint32_t tiw = j->iw / (uint32_t)j->cols, tih = j->ih / (uint32_t)j->rows, tow = j->ow / (uint32_t)j->cols, toh = j->oh / (uint32_t)j->rows;
    uint32_t y = j->in_phys + (uint32_t)ty * tih * j->in_stride + (uint32_t)tx * tiw;
    uint32_t uv = j->in_phys + j->in_stride * j->in_h + (uint32_t)ty * (tih / 2) * j->in_stride + (uint32_t)tx * tiw;
    uint32_t o = j->out_phys + (uint32_t)ty * toh * j->out_stride + (uint32_t)tx * tow * 4;
    chan_nv12(CH_IN, tiw, tih, j->in_stride, y, uv - y, tiw % 16 ? 8 : 16);
    chan_rgb32(CH_OUT, tow, toh, j->out_stride, o, tow % 16 ? 8 : 16);
    wrr(i2cm + IPU_INT_STAT0, 1u << CH_OUT);
    wrr(i2cm + IPU_CHA_BUF0_RDY, 1u << CH_IN);
    wrr(i2cm + IPU_CHA_BUF0_RDY, 1u << CH_OUT);
}

static int hung;                               /* a tile didn't finish: stop everything */

/* a whole picture, tile by tile; work(n) is the ARM's, run while waiting (0: just poll) */
static int convert(const job_t *j, void (*work)(void))
{
    for (int ty = 0; ty < j->rows; ty++)
        for (int tx = 0; tx < j->cols; tx++) {
            uint32_t t0 = now_cs();
            if (opt_light && (tx || ty)) tile_next(j, tx, ty);
            else if (tile_start(j, tx, ty)) { say("  tile %d,%d: the resizer can't do this size\n", tx, ty); tile_stop(); return -1; }
            while (!tile_done()) {
                if (work) work();
                if (now_cs() - t0 > 100) {
                    say("  tile %d,%d didn't finish in a second (IDMAC busy &%08X, IC_CONF &%08X, INT_STAT0 &%08X): stopped\n", tx, ty,
                        (unsigned)rdr(i2cm + IDMAC_CHA_BUSY), (unsigned)rdr(i2ic + IC_CONF), (unsigned)rdr(i2cm + IPU_INT_STAT0));
                    tile_stop();
                    hung = 1;
                    return -1;
                }
            }
            if (!opt_light) tile_stop();
        }
    if (opt_light) tile_stop();
    return 0;
}

/* ---- the ARM's own work while IPU2 converts: copying memory ---- */

static uint8_t *ma, *mb;
static uint32_t copied;                        /* KB */
static void arm_copy(void) { memcpy(mb, ma, 64 * 1024); memcpy(ma, mb, 64 * 1024); copied += 128; }

/* ---- the test picture: smooth, with a red square at the top left (for the byte order) ---- */

static void make_nv12(uint8_t *p, uint32_t w, uint32_t h, int limited)
{
    uint8_t *uv = p + w * h;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            int v = (int)(((x + y) * 200) / (w + h));
            p[y * w + x] = (uint8_t)(limited ? 16 + v * 219 / 200 : v * 255 / 200);
        }
    for (uint32_t y = 0; y < h / 2; y++)
        for (uint32_t x = 0; x < w / 2; x++) {
            uv[y * w + 2 * x] = (uint8_t)(128 + (int)(90.0 * cos(6.2831853 * x / (w / 2))));
            uv[y * w + 2 * x + 1] = (uint8_t)(128 + (int)(90.0 * sin(6.2831853 * y / (h / 2))));
        }
    for (uint32_t y = 0; y < 32; y++)            /* red (BT.601): Y 81, Cb 90, Cr 240 video range */
        for (uint32_t x = 0; x < 32; x++) {
            p[y * w + x] = limited ? 81 : 76;
            if (!(y & 1) && !(x & 1)) { uv[(y / 2) * w + x] = limited ? 90 : 85; uv[(y / 2) * w + x + 1] = limited ? 240 : 255; }
        }
}

/* the reference: every output pixel from the floating point conversion, bilinear when scaled */
static void reference(const csc_t *k, const uint8_t *nv, uint32_t iw, uint32_t ih, uint8_t *rgb, uint32_t ow, uint32_t oh)
{
    uint8_t *full = malloc((size_t)iw * ih * 3);
    if (!full) return;
    for (uint32_t y = 0; y < ih; y++)
        for (uint32_t x = 0; x < iw; x++) {
            const uint8_t *c = nv + iw * ih + (y / 2) * iw + (x & ~1u);
            yuv_rgb(k, nv[y * iw + x], c[0], c[1], full + ((size_t)y * iw + x) * 3);
        }
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++) {
            double sx = ow > 1 ? (double)x * (iw - 1) / (ow - 1) : 0, sy = oh > 1 ? (double)y * (ih - 1) / (oh - 1) : 0;
            uint32_t x0 = (uint32_t)sx, y0 = (uint32_t)sy, x1 = x0 + 1 < iw ? x0 + 1 : x0, y1 = y0 + 1 < ih ? y0 + 1 : y0;
            double fx = sx - x0, fy = sy - y0;
            for (int c = 0; c < 3; c++) {
                double a = full[((size_t)y0 * iw + x0) * 3 + c] * (1 - fx) + full[((size_t)y0 * iw + x1) * 3 + c] * fx;
                double b = full[((size_t)y1 * iw + x0) * 3 + c] * (1 - fx) + full[((size_t)y1 * iw + x1) * 3 + c] * fx;
                rgb[((size_t)y * ow + x) * 3 + c] = clip8(a * (1 - fy) + b * fy);
            }
        }
    free(full);
}

/* the result against the reference: the largest differences, how many more than 3 out, and by the tiles' edges */
static int check(const uint32_t *out, const uint8_t *ref, const job_t *j)
{
    int maxd[3] = { 0, 0, 0 };
    uint32_t over = 0, n = 0, seam_over = 0, seam_n = 0;
    double sum = 0, seam_sum = 0;
    uint32_t tw = j->ow / (uint32_t)j->cols, th = j->oh / (uint32_t)j->rows;
    for (uint32_t y = 0; y < j->oh; y++)
        for (uint32_t x = 0; x < j->ow; x++) {
            uint32_t px = out[y * (j->out_stride / 4) + x];
            int seam = (j->cols > 1 && (x % tw < 2 || x % tw >= tw - 2) && x > 1 && x < j->ow - 2) ||
                       (j->rows > 1 && (y % th < 2 || y % th >= th - 2) && y > 1 && y < j->oh - 2);
            int worst = 0;
            for (int c = 0; c < 3; c++) {
                int d = (int)(px >> (8 * c) & 0xff) - (int)ref[((size_t)y * j->ow + x) * 3 + c];
                if (d < 0) d = -d;
                if (d > maxd[c]) maxd[c] = d;
                if (d > worst) worst = d;
            }
            if (seam) { seam_n++; seam_sum += worst; seam_over += worst > 3; }
            else { n++; sum += worst; over += worst > 3; }
        }
    say("    against the reference: largest difference R %d, G %d, B %d; mean %.2f; more than 3 out: %u of %u",
        maxd[0], maxd[1], maxd[2], n ? sum / n : 0.0, (unsigned)over, (unsigned)n);
    if (seam_n) say("; beside the tiles' edges: mean %.2f, more than 3 out %u of %u", seam_sum / seam_n, (unsigned)seam_over, (unsigned)seam_n);
    say("\n");
    return over > n / 100;
}

/* ---- the runs ---- */

static int run_case(const char *what, const csc_t *k, int limited, uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh, buf_t *in, buf_t *out,
                    int timed)
{
    job_t j;
    uint8_t *nv = malloc((size_t)iw * ih * 3 / 2), *ref = malloc((size_t)ow * oh * 3);
    uint32_t *res = malloc((size_t)ow * oh * 4);
    int bad = 0;
    if (!nv || !ref || !res) { say("  %s: out of memory\n", what); free(nv); free(ref); free(res); return 1; }
    memset(&j, 0, sizeof j);
    j.in_phys = in->phys; j.in_stride = iw; j.in_h = ih;
    j.out_phys = out->phys; j.out_stride = ow * 4;
    j.iw = iw; j.ih = ih; j.ow = ow; j.oh = oh;
    j.cols = (int)((ow + 1023) / 1024); j.rows = (int)((oh + 1023) / 1024);
    say("\n  %s: %ux%u NV12 to %ux%u, %s; %d x %d tiles of %ux%u\n", what, (unsigned)iw, (unsigned)ih, (unsigned)ow, (unsigned)oh, k->name,
        j.cols, j.rows, (unsigned)(ow / (uint32_t)j.cols), (unsigned)(oh / (uint32_t)j.rows));
    make_nv12(nv, iw, ih, limited);
    coda_svc_copy(in->p, nv, iw * ih * 3 / 2);
    {   /* the output cleared to &55 (so anything not written shows) */
        memset(res, 0x55, (size_t)ow * oh * 4);
        coda_svc_copy(out->p, res, ow * oh * 4);
    }
    csc_write(k);
    if (convert(&j, NULL)) { bad = 1; goto done; }
    coda_svc_copy(res, out->p, ow * oh * 4);
    say("    the red square's pixel (8,8): bytes %u %u %u %u (word &%08X)\n", res[8 * ow + 8] & 0xff, res[8 * ow + 8] >> 8 & 0xff,
        res[8 * ow + 8] >> 16 & 0xff, res[8 * ow + 8] >> 24, (unsigned)res[8 * ow + 8]);
    reference(k, nv, iw, ih, ref, ow, oh);
    bad = check(res, ref, &j);
    if (timed && !hung) {
        uint32_t t0, t, n = 0, alone, during, pics;
        t0 = now_cs();
        while ((t = now_cs() - t0) < 100 && !hung) { if (convert(&j, NULL)) break; n++; }
        if (hung) { bad = 1; goto done; }
        say("    timed, the ARM only waiting: %u pictures in %u cs: %.1f ms a picture, %.1f a second\n", (unsigned)n, (unsigned)t,
            n ? t * 10.0 / n : 0.0, t ? n * 100.0 / t : 0.0);
        copied = 0; t0 = now_cs();
        while (now_cs() - t0 < 100) arm_copy();
        alone = copied;
        copied = 0; pics = 0; t0 = now_cs();
        while ((t = now_cs() - t0) < 100 && !hung) { if (convert(&j, arm_copy)) break; pics++; }
        during = copied;
        say("    the ARM copying memory meanwhile: %u MB/s alone, %u MB/s while IPU2 converts (%u%% left); IPU2 then %.1f ms a picture\n",
            (unsigned)(alone / 1024), (unsigned)(during * 100 / (t ? t : 1) / 1024), alone ? (unsigned)(during * 100ull * 100 / (t ? t : 1) / alone) : 0,
            pics ? t * 10.0 / pics : 0.0);
    }
done:
    free(nv); free(ref); free(res);
    return bad;
}

/* ---- (0.03) -s: where IPU2's time goes ---- */

static uint32_t anatop;
static double ipu2_mhz(uint32_t ccm, char *t, size_t tn)
{
    uint32_t cbcdr = rdr(ccm + 0x14), cbcmr = rdr(ccm + 0x18), cscdr3 = rdr(ccm + 0x3c);
    uint32_t pfd480 = anatop ? rdr(anatop + 0xf0) : 0, pfd528 = anatop ? rdr(anatop + 0x100) : 0;
    double pll2 = 528, pll3 = 480, f2_0 = (pfd528 & 0x3f) ? pll2 * 18 / (pfd528 & 0x3f) : 0, f2_2 = (pfd528 >> 16 & 0x3f) ? pll2 * 18 / (pfd528 >> 16 & 0x3f) : 0;
    double f3_1 = (pfd480 >> 8 & 0x3f) ? pll3 * 18 / (pfd480 >> 8 & 0x3f) : 0, periph, mmdc, src[4], f;
    if (cbcdr >> 25 & 1) {
        static const double p2[4] = { 480, 24, 528, 0 };
        periph = p2[cbcmr >> 12 & 3] / ((cbcdr >> 27 & 7) + 1);
    } else {
        const double pre[4] = { pll2, f2_2, f2_0, f2_2 / 2 };
        periph = pre[cbcmr >> 18 & 3];
    }
    mmdc = periph / ((cbcdr >> 19 & 7) + 1);
    src[0] = mmdc; src[1] = f2_2; src[2] = 120; src[3] = f3_1;
    f = src[cscdr3 >> 14 & 3] / ((cscdr3 >> 16 & 7) + 1);
    snprintf(t, tn, "CSCDR3 &%08X: IPU2 from %s (%.0f MHz) / %u = %.0f MHz (IPU1: from source %u / %u); MMDC ch0 AXI %.0f MHz",
             (unsigned)cscdr3, (cscdr3 >> 14 & 3) == 0 ? "the MMDC ch0 AXI clock" : (cscdr3 >> 14 & 3) == 1 ? "PLL2 PFD2" :
             (cscdr3 >> 14 & 3) == 2 ? "PLL3 / 4 (120 MHz)" : "PLL3 PFD1", src[cscdr3 >> 14 & 3], (unsigned)((cscdr3 >> 16 & 7) + 1), f,
             (unsigned)(cscdr3 >> 9 & 3), (unsigned)((cscdr3 >> 11 & 7) + 1), mmdc);
    return f;
}

static double time_job(const job_t *j)
{
    uint32_t t0 = now_cs(), t, n = 0;
    while ((t = now_cs() - t0) < 100 && !hung) { if (convert(j, NULL)) return 0; n++; }
    return n ? t * 10.0 / n : 0;
}

static void speed_runs(buf_t *in, buf_t *out)
{
    static const struct { const char *name; int light, lock, pri; } v[4] = {
        { "as 0.02 (the IC stopped and started for each tile)", 0, 0, 0 },
        { "the light way between tiles (as Linux)", 1, 0, 0 },
        { "light, and the IDMAC's bursts locked (8)", 1, 1, 0 },
        { "light, locked, and the channels' priority high", 1, 1, 1 } };
    static const uint32_t sz[3][4] = { { 1280, 720, 1280, 720 }, { 1920, 1080, 1920, 1080 }, { 1280, 720, 1920, 1080 } };
    uint32_t lock0 = rdr(i2cm + IDMAC_CH_LOCK_EN_1), pri0 = rdr(i2cm + IDMAC_CHA_PRI);
    uint8_t *nv = malloc(1920 * 1080 * 3 / 2);
    if (!nv) return;
    for (int c = 0; c < 3 && !hung; c++) {
        job_t j;
        memset(&j, 0, sizeof j);
        j.in_phys = in->phys; j.in_stride = sz[c][0]; j.in_h = sz[c][1];
        j.out_phys = out->phys; j.out_stride = sz[c][2] * 4;
        j.iw = sz[c][0]; j.ih = sz[c][1]; j.ow = sz[c][2]; j.oh = sz[c][3];
        j.cols = (int)((j.ow + 1023) / 1024); j.rows = (int)((j.oh + 1023) / 1024);
        make_nv12(nv, j.iw, j.ih, 1);
        coda_svc_copy(in->p, nv, j.iw * j.ih * 3 / 2);
        csc_write(&cscs[0]);
        say("  %ux%u to %ux%u (%d x %d tiles):\n", (unsigned)j.iw, (unsigned)j.ih, (unsigned)j.ow, (unsigned)j.oh, j.cols, j.rows);
        for (int k = 0; k < 4 && !hung; k++) {
            double ms;
            opt_light = v[k].light; opt_lock = v[k].lock; opt_pri = v[k].pri;
            wrr(i2cm + IDMAC_CH_LOCK_EN_1, opt_lock ? (lock0 & ~((3u << 2) | (3u << 14))) | (3u << 2) | (3u << 14) : lock0);
            wrr(i2cm + IDMAC_CHA_PRI, opt_pri ? pri0 | (1u << CH_IN) | (1u << CH_OUT) : pri0);
            ms = time_job(&j);
            say("    %-55s %5.1f ms a picture (%.1f a second; %.0f megapixels a second out)\n", v[k].name, ms, ms ? 1000 / ms : 0.0,
                ms ? j.ow * (double)j.oh / ms / 1000 : 0.0);
        }
    }
    {   /* the light way's pictures still right? */
        job_t j;
        uint8_t *ref = malloc((size_t)1920 * 1080 * 3);
        uint32_t *res = malloc((size_t)1920 * 1080 * 4);
        if (ref && res && !hung) {
            memset(&j, 0, sizeof j);
            j.in_phys = in->phys; j.in_stride = 1920; j.in_h = 1080; j.out_phys = out->phys; j.out_stride = 1920 * 4;
            j.iw = 1920; j.ih = 1080; j.ow = 1920; j.oh = 1080; j.cols = 2; j.rows = 2;
            make_nv12(nv, 1920, 1080, 1);
            coda_svc_copy(in->p, nv, 1920 * 1080 * 3 / 2);
            memset(res, 0x55, (size_t)1920 * 1080 * 4);
            coda_svc_copy(out->p, res, 1920 * 1080 * 4);
            if (!convert(&j, NULL)) {
                coda_svc_copy(res, out->p, 1920 * 1080 * 4);
                reference(&cscs[0], nv, 1920, 1080, ref, 1920, 1080);
                say("  1080p the last way, checked:\n");
                if (check(res, ref, &j)) speed_bad = 1;
            }
        }
        free(ref); free(res);
    }
    opt_light = opt_lock = opt_pri = 0;
    wrr(i2cm + IDMAC_CH_LOCK_EN_1, lock0);
    wrr(i2cm + IDMAC_CHA_PRI, pri0);
    free(nv);
}

static int convert_main(void)
{
    uint32_t ccm, g, base = IPU2_PHYS, t0;
    buf_t in, out;
    int bad = 0;
    say("\n==== IPUProbe %s -c: IPU2's Image Converter: NV12 to 32bpp RGB (bytes R, G, B, T), scaled, checked, timed\n", IPUPROBE_VERSION);
    if (!(ccm = map_io(CCM_PHYS, 0x1000))) { say("The CCM can't be mapped (not an i.MX6?)\n\nResult: not run\n"); return 1; }
    g = coda_svc_read(ccm + CCM_CCGR3);
    if ((g >> 6 & 3) == 0) { say("IPU2's clock is off (CCM_CCGR3 &%08X): not run\n\nResult: not run\n", (unsigned)g); return 1; }
    if (!(i2cm = map_io(base + IPU_CM, 0x10000)) || !(i2ic = map_io(base + IPU_IC, 0x1000)) || !(i2cp = map_io(base + IPU_CPMEM, 0x1000)) ||
        !(i2tp = map_io(base + IPU_TPM, 0x8000))) { say("IPU2's registers can't be mapped\n\nResult: not run\n"); return 1; }
    if (rdr(i2cm + IPU_CONF) || rdr(i2cm + IDMAC_CHA_EN) || rdr(i2cm + IDMAC_CHA_EN + 4) || rdr(i2ic + IC_CONF)) {
        say("IPU2 is in use (IPU_CONF &%08X, channels &%08X &%08X, IC_CONF &%08X): not touched\n\nResult: not run\n",
            (unsigned)rdr(i2cm + IPU_CONF), (unsigned)rdr(i2cm + IDMAC_CHA_EN), (unsigned)rdr(i2cm + IDMAC_CHA_EN + 4), (unsigned)rdr(i2ic + IC_CONF));
        return 1;
    }
    say("IPU2: clocked and unused; FS_PROC_FLOW1 &%08X, FLOW2 &%08X (the PP task reads and writes memory when 0)\n",
        (unsigned)rdr(i2cm + IPU_FS_PROC_FLOW1), (unsigned)rdr(i2cm + IPU_FS_PROC_FLOW2));
    wrr(i2cm + IPU_MEM_RST, 0x807FFFFFu);      /* (its internal memories cleared, as Linux at its start) */
    t0 = now_cs();
    while (rdr(i2cm + IPU_MEM_RST) & 0x80000000u) if (now_cs() - t0 > 100) { say("IPU2's memory reset didn't finish\n\nResult: not run\n"); return 1; }
    if (pool_alloc(&in, 1920 * 1088 * 3 / 2, "IPUProbe in") || pool_alloc(&out, 1920 * 1088 * 4, "IPUProbe out")) {
        say("No contiguous memory: %s\n\nResult: not run\n", pool_why);
        pool_free(&in);
        return 1;
    }
    if (!(ma = malloc(64 * 1024)) || !(mb = malloc(64 * 1024))) { say("Out of memory\n"); return 1; }
    memset(ma, 1, 64 * 1024);
    say("Memory: in at physical &%08X, out at &%08X (not cacheable)\n", (unsigned)in.phys, (unsigned)out.phys);
    wrr(i2cm + IPU_CONF, rdr(i2cm + IPU_CONF) | IPU_CONF_IC_EN);
    if (ipu_speed) {
        char t[300];
        uint32_t cscdr3 = rdr(ccm + 0x3c), ccgr3 = rdr(ccm + CCM_CCGR3);
        double f;
        anatop = map_io(0x020C8000u, 0x1000);
        f = ipu2_mhz(ccm, t, sizeof t);
        say("\nIPU2's clock: %s\n", t);
        speed_runs(&in, &out);
        if (ipu_clock && !hung) {
            /* IPU2 from the MMDC ch0 AXI clock, undivided (264 MHz, as Linux's default), only if that's no faster than 270 MHz;
               its clock gated while the mux and divider change (the CCM's rule), then the old setting put back at the end */
            uint32_t want = cscdr3 & ~((3u << 14) | (7u << 16));
            char t2[300];
            wrr(ccm + CCM_CCGR3, ccgr3 & ~(3u << 6));
            wrr(ccm + 0x3c, want);
            wrr(ccm + CCM_CCGR3, ccgr3);
            f = ipu2_mhz(ccm, t2, sizeof t2);
            if (f > 270 || f < 1) {
                say("\nIPU2 at %.0f MHz would be too fast: put back\n", f);
                wrr(ccm + CCM_CCGR3, ccgr3 & ~(3u << 6)); wrr(ccm + 0x3c, cscdr3); wrr(ccm + CCM_CCGR3, ccgr3);
            } else {
                say("\nIPU2's clock changed: %s\n", t2);
                speed_runs(&in, &out);
                wrr(ccm + CCM_CCGR3, ccgr3 & ~(3u << 6)); wrr(ccm + 0x3c, cscdr3); wrr(ccm + CCM_CCGR3, ccgr3);
                ipu2_mhz(ccm, t2, sizeof t2);
                say("IPU2's clock put back: %s\n", t2);
            }
        }
        (void)f;
        goto finish;
    }
    bad |= run_case("720p, 1:1", &cscs[0], 1, 1280, 720, 1280, 720, &in, &out, 1);
    for (int c = 1; c < 4 && !hung; c++) bad |= run_case("720p, 1:1", &cscs[c], c < 2, 1280, 720, 1280, 720, &in, &out, 0);
    if (!hung) bad |= run_case("720p to 1080p", &cscs[0], 1, 1280, 720, 1920, 1080, &in, &out, 1);
    if (!hung) bad |= run_case("1080p, 1:1", &cscs[1], 1, 1920, 1080, 1920, 1080, &in, &out, 1);
    if (!hung) bad |= run_case("1080p to 960x540 (halved)", &cscs[1], 1, 1920, 1080, 960, 540, &in, &out, 1);
finish:
    tile_stop();
    wrr(i2cm + IPU_CONF, rdr(i2cm + IPU_CONF) & ~IPU_CONF_IC_EN);
    pool_free(&in); pool_free(&out);
    bad |= speed_bad;
    say("\nIPU2 left: IPU_CONF &%08X, channels &%08X, IC_CONF &%08X\n", (unsigned)rdr(i2cm + IPU_CONF), (unsigned)rdr(i2cm + IDMAC_CHA_EN),
        (unsigned)rdr(i2ic + IC_CONF));
    say("\nResult: %s\n", hung ? "IPU2 STOPPED part way (see above)" : bad ? "converted, but differs from the reference (see above)" :
        "OK - converted and scaled, within 3 of the reference");
    return hung || bad;
}
