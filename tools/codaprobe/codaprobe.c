/*
 * codaprobe - the i.MX6's video processing unit (Chips&Media CODA960) from
 * RISC OS: the first steps towards hardware video on the R-Comp ARMX6.
 *
 *   codaprobe [-o file] [-c] [-g] [-f firmware [-n] [-F] [-d clip [-k crc] [-w out] [-m n]]]
 *      (none)    look only: is this an i.MX6, are the VPU's clock and power
 *                on, and what state is the VPU in (nothing is written)
 *      -o file   also add the report to file
 *      -c        turn the VPU's clock gate on for the probe if it's off
 *                (CCM CCGR6), and off again at the end
 *      -g        if firmware is already running, ask it its version
 *      -f file   load this firmware (NXP's vpu_fw_imx6q.bin, or
 *                vpu_fw_imx6d.bin on a Dual/Solo), start the VPU, ask the
 *                firmware its version, then stop the VPU again and give
 *                the memory back
 *      -n        with -f: no reset of the VPU (SRC) before and after
 *      -F        with -f: load even if firmware seems to be running
 *      -d clip   (0.02) with -f: decode this H.264 stream (Annex B, as
 *                ffmpeg -f h264 writes it, up to 1920x1088) before stopping
 *      -k crc    with -d: FFmpeg's checksums of the same stream (ffmpeg
 *                -f framecrc -pix_fmt yuv420p): every picture is checked
 *      -w out    with -d: also write the pictures to out (raw I420)
 *      -m n      with -d: stop after n pictures
 *      -P        with -d: the big buffers from PCI_RAMAlloc, not pools
 *
 * As Linux's coda driver (drivers/media/platform/chips-media/coda,
 * coda_hw_init and coda_check_firmware; for -d coda-bit.c's
 * __coda_decoder_seq_init, __coda_start_decoding, coda_prepare_decode and
 * coda_finish_decode, with linear YUV 4:2:0 out of the rotator and no
 * on-chip RAM): the register sequence is Linux's. Nothing waits on
 * interrupts: the VPU's interrupt stays disabled and the busy flag is
 * polled, for at most a second.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include "kernel.h"
#include "../../common/contig.h"

#define CODAPROBE_VERSION "0.04"

#define OS_ReadMonotonicTime 0x42
#define OS_Memory            0x68
#define OS_SWINumberFromString 0x39
#define OS_FSControl         0x29
#define OS_Module            0x1E
#define OS_DynamicArea       0x66
#define OS_SynchroniseCodeAreas 0x6E
#define DA_NOT_DRAGGABLE     (1u << 7)
#define DA_SPECIFIC_PAGES    (1u << 8)
#define DA_PMP               (1u << 20)
#define PAGE_NOT_CACHEABLE   (1u << 5)
#define PAGE_LOCK            (1u << 15)

/* the i.MX6's blocks (imx6qdl.dtsi) */
#define CCM_PHYS     0x020C4000u
#define ANATOP_PHYS  0x020C8000u
#define SRC_PHYS     0x020D8000u
#define GPC_PHYS     0x020DC000u
#define VPU_PHYS     0x02040000u
#define VPU_SIZE     0x3C000u

#define CCM_CBCMR    0x018
#define CCM_CSCDR1   0x024
#define CCM_CCGR6    0x080          /* bits 15:14: vpu_axi (Linux's "per" clock) */
#define CCGR6_VPU    (3u << 14)
#define ANATOP_PMU_REG_CORE 0x140   /* bits 13:9: REG1 (VDDPU) target, 0 = off */
#define ANATOP_DIGPROG      0x260   /* &63xxxx i.MX6Quad/Dual, &61xxxx DualLite/Solo */
#define SRC_SCR      0x000
#define SRC_SCR_VPU  (1u << 2)      /* sw_vpu_rst: self-clearing */
#define GPC_CNTR     0x000
#define GPC_PGC_GPU_CTRL 0x260      /* the PU domain (GPU and VPU) */

/* the CODA's registers (coda_regs.h) */
#define BIT_CODE_RUN       0x000
#define BIT_CODE_DOWN      0x004
#define BIT_INT_CLEAR      0x00c
#define BIT_INT_STATUS     0x010
#define BIT_CODE_RESET     0x014
#define BIT_CUR_PC         0x018
#define BIT_CODE_BUF_ADDR  0x100
#define BIT_STREAM_CTRL    0x10c
#define BIT_FRAME_MEM_CTRL 0x110
#define BIT_BIT_STREAM_PARAM 0x114
#define BIT_TEMP_BUF_ADDR  0x118
#define BIT_AXI_SRAM_USE   0x140
#define BIT_BUSY           0x160
#define BIT_RUN_COMMAND    0x164
#define BIT_RUN_INDEX      0x168
#define BIT_RUN_COD_STD    0x16c
#define BIT_INT_ENABLE     0x170
#define BIT_INT_REASON     0x174
#define CMD_FIRMWARE_VERNUM 0x1c0
#define CMD_FIRMWARE_CODE_REV 0x1c4
#define COMMAND_FIRMWARE_GET 0xf
#define CODA_960           0xf020
#define ISRAM_HALFWORDS    2048     /* CODA_ISRAM_SIZE / 2 */
#define TEMPBUF_SIZE       (204 * 1024)

/* (0.02) decoding: coda_regs.h's names, CODA960's addresses */
#define BIT_WORK_BUF_ADDR  0x104
#define BIT_PARA_BUF_ADDR  0x108
#define BIT_RD_PTR         0x120     /* instance 0 */
#define BIT_WR_PTR         0x124
#define BIT_FRM_DIS_FLG    0x150
#define BIT_RUN_AUX_STD    0x178
#define BUSY_FLAG          1
#define COMMAND_SEQ_INIT   1
#define COMMAND_SEQ_END    2
#define COMMAND_PIC_RUN    3
#define COMMAND_SET_FRAME_BUF 4
#define MODE_DECODE_H264   0
#define STREAM_END_FLAG    (1u << 2)
#define DEC_SEQ_INIT_ESCAPE (1u << 0)
#define FRAME_ENABLE_BWB   (1u << 12)
#define DEC_SEQ_BB_START   0x180
#define DEC_SEQ_BB_SIZE    0x184
#define DEC_SEQ_OPTION     0x188
#define REORDER_ENABLE     (1u << 1)
#define DEC_SEQ_X264_MV_EN 0x19c
#define DEC_SEQ_SPP_CHUNK_SIZE 0x1a0
#define RET_DEC_SEQ_SUCCESS 0x1c0
#define RET_DEC_SEQ_SRC_SIZE 0x1c4
#define RET_DEC_SEQ_FRAME_NEED 0x1cc
#define RET_DEC_SEQ_CROP_LEFT_RIGHT 0x1d8
#define RET_DEC_SEQ_CROP_TOP_BOTTOM 0x1dc
#define RET_DEC_SEQ_ERR_REASON 0x1e0
#define RET_DEC_SEQ_HEADER_REPORT 0x1ec
#define SET_FRAME_BUF_NUM  0x180
#define SET_FRAME_BUF_STRIDE 0x184
#define SET_FRAME_SLICE_BB_START 0x188
#define SET_FRAME_SLICE_BB_SIZE 0x18c
#define SET_FRAME_AXI_BIT_ADDR 0x190
#define SET_FRAME_AXI_IPACDC_ADDR 0x194
#define SET_FRAME_AXI_DBKY_ADDR 0x198
#define SET_FRAME_AXI_DBKC_ADDR 0x19c
#define SET_FRAME_AXI_OVL_ADDR 0x1a0
#define SET_FRAME_AXI_BTP_ADDR 0x1a4
#define SET_FRAME_CACHE_SIZE 0x1a8
#define SET_FRAME_CACHE_CONFIG 0x1ac
#define SET_FRAME_MAX_DEC_SIZE 0x1b8
#define SET_FRAME_DELAY    0x1bc
#define DEC_PIC_ROT_MODE   0x180
#define DEC_PIC_ROT_INDEX  0x184
#define DEC_PIC_ROT_ADDR_Y 0x188
#define DEC_PIC_ROT_ADDR_CB 0x18c
#define DEC_PIC_ROT_ADDR_CR 0x190
#define DEC_PIC_ROT_STRIDE 0x1b8
#define ROT_MIR_ENABLE     (1u << 4)
#define DEC_PIC_OPTION     0x194
#define DEC_PIC_SKIP_NUM   0x198
#define DEC_PIC_BB_START   0x1a0
#define DEC_PIC_START_BYTE 0x1a4
#define RET_DEC_PIC_SIZE   0x1bc
#define RET_DEC_PIC_FRAME_NUM 0x1c0
#define RET_DEC_PIC_FRAME_IDX 0x1c4
#define RET_DEC_PIC_ERR_MB 0x1c8
#define RET_DEC_PIC_TYPE   0x1cc
#define RET_DEC_PIC_SUCCESS 0x1d8
#define RET_DEC_PIC_CUR_IDX 0x1dc
#define GDI_WPROT_ERR_CLR  0x10a0
#define GDI_WPROT_RGN_EN   0x10ac
#define GDI_BUS_CTRL       0x10f0
#define GDI_BUS_STATUS     0x10f4
#define GDI_XY2_CAS_0      0x1800
#define GDI_XY2_BA_0       0x1840
#define GDI_XY2_RAS_0      0x1850
#define GDI_XY2_RBC_CONFIG 0x1890
#define XY2_ZERO_ZERO      0x4040    /* XY2(ZERO, 0, ZERO, 0) */
#define MAX_FRAMES         19        /* CODA_MAX_FRAMEBUFFERS */
#define PARA_BUF_SIZE      (10 * 1024)
#define WORK_BUF_SIZE      (80 * 1024 + 512 * 1024)   /* CODA960's, + CODA9_PS_SAVE_SIZE for H.264 */

#ifdef PROBE_TEST
_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r);   /* the host tests' fake RISC OS */
#else
static _kernel_oserror *probe_swi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }
#endif
uint32_t coda_svc_read(uint32_t addr);
void coda_svc_write(uint32_t addr, uint32_t value);
void coda_svc_copy(void *dst, const void *src, uint32_t n);

static FILE *out2;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (out2) {
        va_start(ap, fmt);
        vfprintf(out2, fmt, ap);
        va_end(ap);
    }
}

static uint32_t now_cs(void)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    probe_swi(OS_ReadMonotonicTime, &r);
    return (uint32_t)r.r[0];
}

/* a device's registers mapped (OS_Memory 13: not cacheable, not bufferable,
   kept), or 0 */
static uint32_t map_io(uint32_t phys, uint32_t size)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    r.r[0] = 13; r.r[1] = (long)phys; r.r[2] = (long)size;
    if (probe_swi(OS_Memory, &r)) return 0;
    return (uint32_t)r.r[3];
}

static uint32_t ccm, anatop, src, gpc, vpu;
static uint32_t rd(uint32_t base, uint32_t off) { return coda_svc_read(base + off); }
static void wr(uint32_t base, uint32_t off, uint32_t v) { coda_svc_write(base + off, v); }

/* PCI_RAMAlloc: physically contiguous, not cacheable (bufferable), not user
   accessible */
static uint32_t swi_alloc, swi_free;
typedef struct { void *p; uint32_t phys, size, area, pages; } buf_t;   /* (area: a pool's, else PCI_RAMAlloc's) */

static int pci_alloc(buf_t *b, uint32_t size)
{
    _kernel_swi_regs r;
    memset(b, 0, sizeof *b);
    if (!swi_alloc) {
        memset(&r, 0, sizeof r);
        r.r[1] = (long)(uintptr_t)"PCI_RAMAlloc";
        if (probe_swi(OS_SWINumberFromString, &r)) return -1;
        swi_alloc = (uint32_t)r.r[0];
        r.r[1] = (long)(uintptr_t)"PCI_RAMFree";
        if (probe_swi(OS_SWINumberFromString, &r)) return -1;
        swi_free = (uint32_t)r.r[0];
    }
    memset(&r, 0, sizeof r);
    r.r[0] = (long)size; r.r[1] = 4096;
    if (probe_swi((int)swi_alloc, &r) || !r.r[0]) return -1;
    b->p = (void *)(uintptr_t)(uint32_t)r.r[0];
    b->phys = (uint32_t)r.r[1];
    b->size = size;
    return 0;
}

/* (0.02) the big buffers (frames, stream, slice, picture: 1080p needs about
   30 MB, more than the ARMX6's PCI_RAMAlloc gives) from a Physical Memory
   Pool of contiguous pages, as hevcdec's: OS_Memory 12's pages claimed
   straight away, never the program's own page at &8000 (common/contig.h),
   mapped not cacheable (bufferable), as PCI_RAMAlloc's */
static uint32_t pool_stub;            /* RMA: the pools' handler (MOV PC, R14) */
static int pools_made, pools_stuck;
static const char *pool_why;

static _kernel_oserror *probe_swi_c(int n, _kernel_swi_regs *r) { return probe_swi(n, r); }

static void pool_free(buf_t *b)
{
    _kernel_swi_regs r;
    uint32_t *l = b->pages ? malloc(b->pages * 12) : NULL;
    if (l) {
        for (uint32_t j = 0; j < b->pages; j++) { l[3 * j] = j; l[3 * j + 1] = 0xFFFFFFFFu; l[3 * j + 2] = 0; }
        memset(&r, 0, sizeof r);
        r.r[0] = 22; r.r[1] = (long)b->area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)b->pages;
        probe_swi(OS_DynamicArea, &r);           /* unmapped, */
        r.r[0] = 21; r.r[1] = (long)b->area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)b->pages;
        probe_swi(OS_DynamicArea, &r);           /* released, */
        free(l);
    }
    memset(&r, 0, sizeof r);
    r.r[0] = 1; r.r[1] = (long)b->area;
    if (probe_swi(OS_DynamicArea, &r)) pools_stuck = 1;   /* removed (else the handler stays) */
    memset(b, 0, sizeof *b);
}

static int pool_alloc(buf_t *b, uint32_t size, const char *name)
{
    _kernel_swi_regs r;
    uint32_t pages = (size + 4095) >> 12, first, *l, phys[2];
    contig_app_page app = contig_read_app_page(probe_swi_c);
    memset(b, 0, sizeof *b);
    pool_why = "out of memory";
    contig_look look;                            /* (0.03: a run nobody is using, contig.h) */
    if (!pool_stub) {
        memset(&r, 0, sizeof r);
        r.r[0] = 6; r.r[3] = 8;
        if (probe_swi(OS_Module, &r)) { pool_why = "no RMA"; return -1; }
        pool_stub = (uint32_t)r.r[2];
        coda_svc_write(pool_stub, 0xe1a0f00eu);  /* (SVC mode: the RMA isn't user writable everywhere) */
        coda_svc_write(pool_stub + 4, 0xe1a0f00eu);
        memset(&r, 0, sizeof r);
        r.r[0] = 1; r.r[1] = (long)pool_stub; r.r[2] = (long)(pool_stub + 4);
        probe_swi(OS_SynchroniseCodeAreas, &r);
    }
    if (!pages || !(l = malloc(pages * 12))) return -1;
    memset(&look, 0, sizeof look);
    memset(&r, 0, sizeof r);                     /* the pool, no pages yet */
    r.r[0] = 0; r.r[1] = -1; r.r[2] = 0; r.r[3] = -1;
    r.r[4] = (long)(DA_SPECIFIC_PAGES | DA_PMP | DA_NOT_DRAGGABLE);
    r.r[5] = (long)(pages << 12); r.r[6] = (long)pool_stub; r.r[7] = 0;
    r.r[8] = (long)(uintptr_t)name; r.r[9] = (long)pages;
    if (probe_swi(OS_DynamicArea, &r)) { free(l); pool_why = "no Physical Memory Pool"; return -1; }
    b->area = (uint32_t)r.r[1];
    b->p = (void *)(uintptr_t)(uint32_t)r.r[3];
    pools_made++;
    if ((pool_why = contig_recommend(probe_swi_c, pages, 0xFFFFFFFFu, 0, &app, l, &look, &first)) != NULL) { free(l); pool_free(b); return -1; }
    for (uint32_t j = 0; j < pages; j++) { l[3 * j] = j; l[3 * j + 1] = first + j; l[3 * j + 2] = PAGE_LOCK; }
    memset(&r, 0, sizeof r);
    r.r[0] = 21; r.r[1] = (long)b->area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)pages;
    if (probe_swi(OS_DynamicArea, &r)) { free(l); pool_why = "its pages couldn't be claimed"; pool_free(b); return -1; }
    b->pages = pages;
    for (uint32_t j = 0; j < pages; j++) { l[3 * j] = j; l[3 * j + 1] = j; l[3 * j + 2] = PAGE_LOCK | PAGE_NOT_CACHEABLE; }
    memset(&r, 0, sizeof r);
    r.r[0] = 22; r.r[1] = (long)b->area; r.r[2] = (long)(uintptr_t)l; r.r[3] = (long)pages;
    if (probe_swi(OS_DynamicArea, &r)) { free(l); pool_why = "its pages couldn't be mapped"; pool_free(b); return -1; }
    free(l);
    for (int k = 0; k < 2; k++) {                /* contiguous? (the first and last pages) */
        uint32_t blk[3] = { 0, (uint32_t)(uintptr_t)b->p + (k ? (pages - 1) << 12 : 0), 0 };
        memset(&r, 0, sizeof r);
        r.r[0] = 0x2200; r.r[1] = (long)(uintptr_t)blk; r.r[2] = 1;
        if (probe_swi(OS_Memory, &r)) { pool_why = "OS_Memory 0 refused"; pool_free(b); return -1; }
        phys[k] = blk[2];
    }
    if (phys[1] != phys[0] + ((pages - 1) << 12)) { pool_why = "the pages weren't contiguous"; pool_free(b); return -1; }
    b->phys = phys[0];
    b->size = size;
    return 0;
}

static int pci_alloc(buf_t *b, uint32_t size);
static int use_pools = 1, pool_said;
/* a big buffer: a pool, else PCI_RAMAlloc (said once) */
static int big_alloc(buf_t *b, uint32_t size, const char *name)
{
    if (use_pools && !pool_alloc(b, size, name)) return 0;
    if (use_pools && !pool_said++) say("No pool (%s): PCI_RAMAlloc memory instead\n", pool_why);
    return pci_alloc(b, size);
}

static void pci_free(buf_t *b)
{
    _kernel_swi_regs r;
    if (!b->p) return;
    if (b->area) { pool_free(b); return; }
    memset(&r, 0, sizeof r);
    r.r[0] = (long)(uintptr_t)b->p;
    probe_swi((int)swi_free, &r);
    b->p = NULL;
}

/* the firmware image as the BIT processor reads it from memory (Linux's
   coda_copy_firmware): a 16-byte "MX" header skipped; native order (the
   first instruction &E40E) reordered, each group of four halfwords
   reversed; else taken as it is */
static uint32_t *fw_image(const uint8_t *buf, size_t size, uint32_t *words, int *native)
{
    const uint8_t *s = buf;
    uint32_t n, *dst;
    if (size >= 2 && buf[0] == 'M' && buf[1] == 'X') { s += 16; size -= 16; }
    n = (uint32_t)(size / 4) & ~1u;
    if (n < ISRAM_HALFWORDS / 2 || !(dst = malloc((size_t)n * 4))) return NULL;
    *native = s[0] == 0x0e && s[1] == 0xe4;
    for (uint32_t i = 0; i < n; i += 2) {
        uint32_t a, b;
        memcpy(&a, s + 4 * i, 4);
        memcpy(&b, s + 4 * i + 4, 4);
        if (*native) {
            dst[i] = (b << 16) | (b >> 16);
            dst[i + 1] = (a << 16) | (a >> 16);
        } else {
            dst[i] = a;
            dst[i + 1] = b;
        }
    }
    *words = n;
    return dst;
}

static int wait_not_busy(void)
{
    uint32_t t0 = now_cs();
    while (rd(vpu, BIT_BUSY)) if (now_cs() - t0 > 100) return -1;
    return 0;
}

static void wait_cs(uint32_t cs)
{
    uint32_t t0 = now_cs();
    while (now_cs() - t0 < cs) {}
}

/* SRC's VPU reset, as Linux's reset controller (src.c): the bit clears
   itself when done */
static int vpu_reset(void)
{
    uint32_t t0;
    wr(src, SRC_SCR, rd(src, SRC_SCR) | SRC_SCR_VPU);
    t0 = now_cs();
    while (rd(src, SRC_SCR) & SRC_SCR_VPU) if (now_cs() - t0 > 10) return -1;
    return 0;
}

/* FIRMWARE_GET: the running firmware's product and version (coda_check_firmware) */
static int firmware_get(uint32_t *vernum, uint32_t *rev)
{
    wr(vpu, CMD_FIRMWARE_VERNUM, 0);
    wr(vpu, BIT_BUSY, 1);
    wr(vpu, BIT_RUN_INDEX, 0);
    wr(vpu, BIT_RUN_COD_STD, 0);
    wr(vpu, BIT_RUN_COMMAND, COMMAND_FIRMWARE_GET);
    if (wait_not_busy()) return -1;
    *vernum = rd(vpu, CMD_FIRMWARE_VERNUM);
    *rev = rd(vpu, CMD_FIRMWARE_CODE_REV);
    wr(vpu, BIT_INT_REASON, 0);
    wr(vpu, BIT_INT_CLEAR, 1);
    return 0;
}

static void say_version(uint32_t vernum, uint32_t rev)
{
    uint32_t product = vernum >> 16;
    say("Firmware: product &%04X (%s), version %u.%u.%u, code revision %u\n", (unsigned)product,
        product == CODA_960 ? "CODA960" : "not a CODA960", (unsigned)(vernum >> 12 & 15), (unsigned)(vernum >> 8 & 15),
        (unsigned)(vernum & 255), (unsigned)rev);
}

/* (with -f) the VPU stopped again, so that it doesn't run from memory
   about to be given back */
static int vpu_running_ours;
static int reset_ok = 1;
static void vpu_stop(void)
{
    uint32_t v, t0;
    if (!vpu_running_ours) return;
    /* (0.02) as coda_hw_reset: the VPU's memory interface stopped first,
       so that no transfer is cut by the reset */
    wr(vpu, GDI_BUS_CTRL, 0x11);
    t0 = now_cs();
    while (rd(vpu, GDI_BUS_STATUS) != 0x77)
        if (now_cs() - t0 > 10) { say("The VPU's memory interface didn't stop (GDI status &%X)\n", (unsigned)rd(vpu, GDI_BUS_STATUS)); break; }
    wr(vpu, BIT_CODE_RUN, 0);
    v = rd(vpu, BIT_CODE_RESET);
    wr(vpu, BIT_CODE_RESET, v | 1);
    wait_cs(1);
    wr(vpu, BIT_CODE_RESET, v & ~1u);
    if (reset_ok && vpu_reset()) say("The VPU's reset (SRC) didn't finish\n");
    wr(vpu, GDI_BUS_CTRL, 0);
    vpu_running_ours = 0;
}

/* ---- (0.02) decoding H.264, as coda-bit.c ---- */

static uint32_t adler(uint32_t a, const uint8_t *p, size_t n)
{
    uint32_t s1 = a & 0xFFFF, s2 = a >> 16;
    while (n) {
        size_t k = n < 5552 ? n : 5552;
        n -= k;
        while (k--) { s1 += *p++; s2 += s1; }
        s1 %= 65521; s2 %= 65521;
    }
    return s2 << 16 | s1;
}

/* a whole file in memory, or NULL (and why said) */
static uint8_t *read_file(const char *what, const char *name, long *len)
{
    FILE *f = fopen(name, "rb");
    uint8_t *p = NULL;
    int e = errno;
    *len = 0;
    if (f && !fseek(f, 0, SEEK_END) && (*len = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET) && (p = malloc((size_t)*len)) &&
        fread(p, 1, (size_t)*len, f) == (size_t)*len) {
        fclose(f);
        return p;
    }
    say("Can't read the %s %s (%s)\n", what, name,
        !f ? strerror(e) : *len <= 0 ? "empty" : !p ? "no memory" : "short read");
    free(p);
    if (f) fclose(f);
    return NULL;
}

/* FFmpeg's framecrc: the checksums in order, and the size */
static uint32_t *want;
static int nwant, want_w, want_h;
static int read_crc(const char *name)
{
    FILE *f = fopen(name, "r");
    char line[256];
    int cap = 0;
    if (!f) { say("Can't read the checksums %s (%s)\n", name, strerror(errno)); return -1; }
    while (fgets(line, sizeof line, f)) {
        char *x;
        if (line[0] == '#') { sscanf(line, "#dimensions 0: %dx%d", &want_w, &want_h); continue; }
        if (!(x = strstr(line, "0x"))) continue;
        if (nwant == cap) {
            uint32_t *w2 = realloc(want, (size_t)(cap = cap ? cap * 2 : 256) * sizeof *want);
            if (!w2) { fclose(f); return -1; }
            want = w2;
        }
        want[nwant++] = (uint32_t)strtoul(x, NULL, 16);
    }
    fclose(f);
    return 0;
}

static int run_command(uint32_t param, uint32_t dis_flg, uint32_t work, uint32_t cmd)
{
    /* coda_command_async: the context's registers, then the command */
    wr(vpu, BIT_BIT_STREAM_PARAM, param);
    wr(vpu, BIT_FRM_DIS_FLG, dis_flg);
    wr(vpu, BIT_FRAME_MEM_CTRL, FRAME_ENABLE_BWB);
    wr(vpu, BIT_WORK_BUF_ADDR, work);
    wr(vpu, GDI_WPROT_ERR_CLR, 1);
    wr(vpu, GDI_WPROT_RGN_EN, 0);
    wr(vpu, BIT_BUSY, BUSY_FLAG);
    wr(vpu, BIT_RUN_INDEX, 0);
    wr(vpu, BIT_RUN_COD_STD, MODE_DECODE_H264);
    wr(vpu, BIT_RUN_AUX_STD, 0);
    wr(vpu, BIT_RUN_COMMAND, cmd);
    if (wait_not_busy()) return -1;
    wr(vpu, BIT_INT_REASON, 0);
    wr(vpu, BIT_INT_CLEAR, 1);
    return 0;
}

static const char *pic_type(uint32_t t) { t &= 7; return t == 0 ? "I" : t == 1 ? "P" : "B"; }

/* the decoder's buffers (static: the PCI blocks are given back at the end
   of decode) */
static buf_t bb, work, para, slice, out, fb[MAX_FRAMES];
static uint32_t para_w[PARA_BUF_SIZE / 4];

static void decode_free(void)
{
    for (int i = 0; i < MAX_FRAMES; i++) pci_free(&fb[i]);
    pci_free(&out); pci_free(&slice); pci_free(&para); pci_free(&work); pci_free(&bb);
}

static int decode(const char *clip, const char *crc, const char *outname, int maxpics)
{
    uint8_t *s = NULL, *pic = NULL, *vis = NULL;
    long len = 0;
    FILE *wf = NULL;
    uint32_t bbsize, v, w, h, w16, h16, ysize, nframes = 0, dis = 0, t0, cs = 0, lr, tb;
    int ret = 1, display_prev = -1, shown = 0, right = 0, wrong = 0, failed = 0, runs = 0, err_mb = 0, said = 0;
    int left, top, vw, vh;
    memset(&bb, 0, sizeof bb); memset(&work, 0, sizeof work); memset(&para, 0, sizeof para);
    memset(&slice, 0, sizeof slice); memset(&out, 0, sizeof out); memset(fb, 0, sizeof fb);
    nwant = want_w = want_h = 0;
    if (!(s = read_file("clip", clip, &len))) goto out;
    if (crc && read_crc(crc)) goto out;
    for (bbsize = 64 * 1024; bbsize < (uint32_t)len + 4096; bbsize <<= 1) {}
    if (big_alloc(&bb, bbsize, "CODAProbe stream") || pci_alloc(&work, WORK_BUF_SIZE) || pci_alloc(&para, PARA_BUF_SIZE)) {
        say("No memory for the stream (%u bytes) and the decoder's buffers\n", (unsigned)bbsize);
        goto out;
    }
    say("Clip: %s, %ld bytes; stream buffer at physical &%08X (%u KB)\n", clip, len, (unsigned)bb.phys, (unsigned)(bbsize / 1024));
    {   /* the whole clip into the stream buffer, the rest zero */
        uint8_t *z = calloc(1, bbsize);
        if (!z) { say("No memory\n"); goto out; }
        memcpy(z, s, (size_t)len);
        coda_svc_copy(bb.p, z, bbsize);
        free(z);
    }
    /* __coda_decoder_seq_init */
    wr(vpu, BIT_RD_PTR, bb.phys);
    wr(vpu, BIT_WR_PTR, bb.phys + (uint32_t)len);
    wr(vpu, BIT_FRAME_MEM_CTRL, FRAME_ENABLE_BWB);
    wr(vpu, BIT_FRM_DIS_FLG, 0);
    wr(vpu, DEC_SEQ_BB_START, bb.phys);
    wr(vpu, DEC_SEQ_BB_SIZE, bbsize / 1024);
    wr(vpu, DEC_SEQ_OPTION, REORDER_ENABLE);
    wr(vpu, DEC_SEQ_X264_MV_EN, 0);
    wr(vpu, DEC_SEQ_SPP_CHUNK_SIZE, 512);
    t0 = now_cs();
    if (run_command(DEC_SEQ_INIT_ESCAPE, 0, work.phys, COMMAND_SEQ_INIT)) {
        say("No answer to SEQ_INIT in 1 s (busy &%X, PC &%X)\n", (unsigned)rd(vpu, BIT_BUSY), (unsigned)rd(vpu, BIT_CUR_PC));
        goto out;
    }
    if (!rd(vpu, RET_DEC_SEQ_SUCCESS)) {
        say("SEQ_INIT failed: error &%X\n", (unsigned)rd(vpu, RET_DEC_SEQ_ERR_REASON));
        goto out;
    }
    v = rd(vpu, RET_DEC_SEQ_SRC_SIZE);
    w = v >> 16 & 0xffff; h = v & 0xffff;
    w16 = (w + 15) & ~15u; h16 = (h + 15) & ~15u;
    nframes = rd(vpu, RET_DEC_SEQ_FRAME_NEED);
    lr = rd(vpu, RET_DEC_SEQ_CROP_LEFT_RIGHT);
    tb = rd(vpu, RET_DEC_SEQ_CROP_TOP_BOTTOM);
    left = (int)(lr >> 10 & 0x3ff); top = (int)(tb >> 10 & 0x3ff);
    vw = (int)w16 - left - (int)(lr & 0x3ff);
    vh = (int)h16 - top - (int)(tb & 0x3ff);
    v = rd(vpu, RET_DEC_SEQ_HEADER_REPORT);
    say("SEQ_INIT in %u cs: %ux%u (shown %dx%d at %d,%d), profile %u, level %u, %u frames needed\n", (unsigned)(now_cs() - t0),
        (unsigned)w, (unsigned)h, vw, vh, left, top, (unsigned)(v & 0xff), (unsigned)(v >> 8 & 0x7f), (unsigned)nframes);
    if (!w || !h || w > 1920 || h > 1088 || vw <= 0 || vh <= 0 || (left & 1) || (top & 1)) { say("A size the decoder can't do\n"); goto out; }
    if (!nframes || nframes > MAX_FRAMES) { say("%u frames needed: at most %d\n", (unsigned)nframes, MAX_FRAMES); goto out; }
    if (crc && (want_w != vw || want_h != vh)) say("FFmpeg's pictures are %dx%d\n", want_w, want_h);
    /* __coda_start_decoding: the frames (Y, Cb, Cr, then H.264's co-located
       motion vectors) in the parameter buffer, in 64-bit word order */
    ysize = w16 * h16;
    if (big_alloc(&slice, (w16 / 16) * (h16 / 16) * 3200 / 8 + 512, "CODAProbe slices") ||
        big_alloc(&out, ysize * 3 / 2, "CODAProbe picture")) {
        say("No memory for the slice and picture buffers\n");
        goto out;
    }
    memset(para_w, 0, sizeof para_w);
    for (uint32_t i = 0; i < nframes; i++) {
        uint32_t y;
        if (big_alloc(&fb[i], ysize + ysize / 2 + ysize / 4, "CODAProbe frame")) {
            say("No memory for frame %u of %u (%u bytes each)\n", (unsigned)i + 1, (unsigned)nframes,
                (unsigned)(ysize + ysize / 2 + ysize / 4));
            goto out;
        }
        y = fb[i].phys;
        para_w[(i * 3 + 0) ^ 1] = y;
        para_w[(i * 3 + 1) ^ 1] = y + ysize;
        para_w[(i * 3 + 2) ^ 1] = y + ysize + ysize / 4;
        para_w[(96 + i) ^ 1] = y + ysize + ysize / 2;
    }
    say("Memory: %u frames of %u KB from &%08X (%s), picture out at &%08X\n", (unsigned)nframes,
        (unsigned)((ysize + ysize / 2 + ysize / 4) / 1024), (unsigned)fb[0].phys, fb[0].area ? "pools" : "PCI_RAMAlloc",
        (unsigned)out.phys);
    coda_svc_copy(para.p, para_w, PARA_BUF_SIZE);
    wr(vpu, BIT_PARA_BUF_ADDR, para.phys);
    wr(vpu, SET_FRAME_BUF_NUM, nframes);
    wr(vpu, SET_FRAME_BUF_STRIDE, w16);
    wr(vpu, SET_FRAME_AXI_BIT_ADDR, 0);          /* no on-chip RAM (coda_setup_iram with none) */
    wr(vpu, SET_FRAME_AXI_IPACDC_ADDR, 0);
    wr(vpu, SET_FRAME_AXI_DBKY_ADDR, 0);
    wr(vpu, SET_FRAME_AXI_DBKC_ADDR, 0);
    wr(vpu, SET_FRAME_AXI_OVL_ADDR, 0);
    wr(vpu, SET_FRAME_AXI_BTP_ADDR, 0);
    wr(vpu, SET_FRAME_DELAY, 0xffffffffu);
    wr(vpu, SET_FRAME_CACHE_SIZE, 0x20262024);   /* coda9_set_frame_cache: linear, YUV 4:2:0 */
    wr(vpu, SET_FRAME_CACHE_CONFIG, 2u << 24 | 32u << 16 | 8u << 8 | 8u);
    wr(vpu, SET_FRAME_SLICE_BB_START, slice.phys);
    wr(vpu, SET_FRAME_SLICE_BB_SIZE, slice.size / 1024);
    wr(vpu, SET_FRAME_MAX_DEC_SIZE, (120u * 68) << 16 | 120u << 8 | 68u);
    if (run_command(0, 0, work.phys, COMMAND_SET_FRAME_BUF)) {
        say("No answer to SET_FRAME_BUF in 1 s\n");
        goto out;
    }
    if (!(pic = malloc(ysize * 3 / 2)) || !(vis = malloc((size_t)vw * vh + 2 * (size_t)((vw + 1) / 2) * ((vh + 1) / 2)))) {
        say("No memory\n");
        goto out;
    }
    if (outname && !(wf = fopen(outname, "wb"))) say("Can't write %s (%s)\n", outname, strerror(errno));
    /* the pictures: every PIC_RUN decodes one and the rotator copies out the
       one the run before said was next to show (coda_finish_decode) */
    for (;;) {
        int cur, disp;
        uint32_t ok;
        if (++runs > 4 * (nwant + 64)) { say("Still pictures after %d runs: stopped\n", runs - 1); failed = 1; break; }
        for (int i = 0; i < 16; i++) wr(vpu, GDI_XY2_CAS_0 + 4 * (uint32_t)i, XY2_ZERO_ZERO);   /* coda_set_gdi_regs: linear */
        for (int i = 0; i < 4; i++) wr(vpu, GDI_XY2_BA_0 + 4 * (uint32_t)i, XY2_ZERO_ZERO);
        for (int i = 0; i < 16; i++) wr(vpu, GDI_XY2_RAS_0 + 4 * (uint32_t)i, XY2_ZERO_ZERO);
        wr(vpu, GDI_XY2_RBC_CONFIG, 0);
        wr(vpu, DEC_PIC_ROT_INDEX, MAX_FRAMES);
        wr(vpu, DEC_PIC_ROT_ADDR_Y, out.phys);
        wr(vpu, DEC_PIC_ROT_ADDR_CB, out.phys + ysize);
        wr(vpu, DEC_PIC_ROT_ADDR_CR, out.phys + ysize + ysize / 4);
        wr(vpu, DEC_PIC_ROT_STRIDE, w16);
        wr(vpu, DEC_PIC_ROT_MODE, ROT_MIR_ENABLE);
        wr(vpu, DEC_PIC_OPTION, 1u << 10);
        wr(vpu, DEC_PIC_SKIP_NUM, 0);
        wr(vpu, DEC_PIC_BB_START, 0);
        wr(vpu, DEC_PIC_START_BYTE, 0);
        wr(vpu, BIT_AXI_SRAM_USE, 0);
        wr(vpu, BIT_RD_PTR, rd(vpu, BIT_RD_PTR));
        wr(vpu, BIT_WR_PTR, bb.phys + (uint32_t)len);
        wr(vpu, RET_DEC_PIC_SUCCESS, 0);
        wr(vpu, RET_DEC_PIC_ERR_MB, 0);
        t0 = now_cs();
        if (run_command(STREAM_END_FLAG, dis, work.phys, COMMAND_PIC_RUN)) {
            say("No answer to PIC_RUN %d in 1 s (busy &%X, PC &%X)\n", runs, (unsigned)rd(vpu, BIT_BUSY), (unsigned)rd(vpu, BIT_CUR_PC));
            failed = 1;
            break;
        }
        cs += now_cs() - t0;
        ok = rd(vpu, RET_DEC_PIC_SUCCESS);
        err_mb += (int)rd(vpu, RET_DEC_PIC_ERR_MB);
        dis = rd(vpu, BIT_FRM_DIS_FLG);
        if (display_prev >= 0) dis &= ~(1u << display_prev);   /* copied out: free again */
        cur = (int)rd(vpu, RET_DEC_PIC_CUR_IDX);
        disp = (int)rd(vpu, RET_DEC_PIC_FRAME_IDX);
        if (said < 3 || !(ok & 1)) {
            say("Run %d: success &%X, decoded %d (%s), next to show %d, errors in %u macroblocks\n", runs, (unsigned)ok, cur,
                cur >= 0 ? pic_type(rd(vpu, RET_DEC_PIC_TYPE)) : "-", disp, (unsigned)rd(vpu, RET_DEC_PIC_ERR_MB));
            said++;
        }
        if (!(ok & 1) && ++failed > 3) { say("Stopped: decoding failed\n"); break; }
        if (display_prev >= 0 && display_prev < (int)nframes) {
            /* the picture copied out: its visible part as FFmpeg's yuv420p */
            uint8_t *d = vis;
            uint32_t a;
            int cw = (vw + 1) / 2, ch = (vh + 1) / 2;
            coda_svc_copy(pic, out.p, ysize * 3 / 2);
            for (int y = 0; y < vh; y++, d += vw) memcpy(d, pic + (size_t)(top + y) * w16 + left, (size_t)vw);
            for (int pl = 0; pl < 2; pl++)
                for (int y = 0; y < ch; y++, d += cw)
                    memcpy(d, pic + ysize + (size_t)pl * (ysize / 4) + (size_t)(top / 2 + y) * (w16 / 2) + left / 2, (size_t)cw);
            a = adler(0, vis, (size_t)(d - vis));
            if (wf) fwrite(vis, 1, (size_t)(d - vis), wf);
            if (shown < nwant) {
                if (a == want[shown]) right++;
                else {
                    int j = -1;
                    for (int k = 0; k < nwant && j < 0; k++) if (want[k] == a) j = k;
                    if (wrong++ < 10) {
                        if (j >= 0) say("Picture %d: FFmpeg's picture %d (out of order)\n", shown, j);
                        else say("Picture %d: checksum &%08X, FFmpeg's &%08X\n", shown, (unsigned)a, (unsigned)want[shown]);
                    }
                }
            } else if (crc) wrong++;
            shown++;
        }
        display_prev = disp;
        if (disp == -1 || (maxpics && shown >= maxpics)) break;   /* no more to show */
    }
    say("Decoded: %d runs, %d pictures shown in %u cs of decoding (%u.%u a second)%s\n", runs, shown, (unsigned)cs,
        cs ? (unsigned)(shown * 100 / cs) : 0u, cs ? (unsigned)(shown * 1000 / cs % 10) : 0u, err_mb ? "; macroblock errors reported" : "");
    if (crc) say("FFmpeg's: %d pictures; exactly the same: %d, different: %d, missing: %d\n", nwant, right, wrong,
                 !maxpics && shown < nwant ? nwant - shown : 0);
    if (!failed && shown) {
        if (run_command(0, dis, work.phys, COMMAND_SEQ_END)) say("No answer to SEQ_END in 1 s\n");
        ret = crc ? !(wrong == 0 && right == shown && (maxpics || shown == nwant)) : 0;
    }
out:
    if (wf) fclose(wf);
    vpu_stop();                                  /* before the memory goes */
    decode_free();
    free(pic); free(vis); free(s); free(want);
    want = NULL;
    return ret;
}

static const char *clip, *clip_crc, *clip_out;
static int clip_max, decoded;

static int load_firmware(const char *name, int do_reset, int force)
{
    uint8_t *raw = NULL;
    uint32_t *img = NULL, words = 0, vernum = 0, rev = 0, t0;
    long len;
    int native = 0, ok = 0, started = 0;
    decoded = 0;
    buf_t code, temp;
    memset(&code, 0, sizeof code);
    memset(&temp, 0, sizeof temp);
    if (!(raw = read_file("firmware", name, &len))) goto out;
    if (!(img = fw_image(raw, (size_t)len, &words, &native))) {
        say("%s doesn't look like CODA firmware (%ld bytes)\n", name, len);
        goto out;
    }
    say("Firmware file: %s, %ld bytes, %s\n", name, len, native ? "native order (reordered here)" : "already in memory order");
    if (rd(vpu, BIT_CUR_PC) && !force) {
        say("Firmware seems to be running already (PC &%X): not loading (-F to load all the same)\n",
            (unsigned)rd(vpu, BIT_CUR_PC));
        goto out;
    }
    if (pci_alloc(&code, words * 4) || pci_alloc(&temp, TEMPBUF_SIZE)) {
        say("No PCI_RAMAlloc memory for the code (%u bytes) and work buffer (%u bytes)\n", (unsigned)(words * 4),
            (unsigned)TEMPBUF_SIZE);
        goto out;
    }
    say("Memory: code at physical &%08X (%u bytes), work at &%08X (%u bytes)\n", (unsigned)code.phys, (unsigned)code.size,
        (unsigned)temp.phys, (unsigned)temp.size);
    coda_svc_copy(code.p, img, words * 4);
    reset_ok = do_reset;
    if (do_reset && vpu_reset()) { say("The VPU's reset (SRC) didn't finish\n"); goto out; }
    /* coda_hw_init: the first 4 KB into the BIT processor's own memory, in its order */
    {
        const uint16_t *p = (const uint16_t *)img;
        for (uint32_t i = 0; i < ISRAM_HALFWORDS; i++)
            wr(vpu, BIT_CODE_DOWN, (i << 16) | p[(i & ~3u) + 3 - (i & 3)]);
    }
    for (int i = 0; i < 64; i++) wr(vpu, BIT_CODE_BUF_ADDR + 4 * (uint32_t)i, 0);
    wr(vpu, BIT_TEMP_BUF_ADDR, temp.phys);
    wr(vpu, BIT_BIT_STREAM_PARAM, 0);
    wr(vpu, BIT_CODE_BUF_ADDR, code.phys);
    wr(vpu, BIT_CODE_RUN, 0);
    wr(vpu, BIT_STREAM_CTRL, 1u << 3);           /* CODA7_STREAM_BUF_PIC_FLUSH */
    wr(vpu, BIT_FRAME_MEM_CTRL, 1u << 12);       /* CODA9_FRAME_ENABLE_BWB */
    wr(vpu, BIT_AXI_SRAM_USE, 0);
    wr(vpu, BIT_INT_ENABLE, 0);                  /* (Linux enables it: polled here) */
    {
        uint32_t v = rd(vpu, BIT_CODE_RESET);
        wr(vpu, BIT_CODE_RESET, v | 1);
        wait_cs(1);
        wr(vpu, BIT_CODE_RESET, v & ~1u);
    }
    vpu_running_ours = started = 1;
    t0 = now_cs();
    wr(vpu, BIT_CODE_RUN, 1);
    say("Started: the BIT processor's PC &%X\n", (unsigned)rd(vpu, BIT_CUR_PC));
    if (firmware_get(&vernum, &rev)) {
        say("No answer to FIRMWARE_GET in 1 s (busy &%X, PC &%X)\n", (unsigned)rd(vpu, BIT_BUSY),
            (unsigned)rd(vpu, BIT_CUR_PC));
    } else {
        say("FIRMWARE_GET answered in %u cs\n", (unsigned)(now_cs() - t0));
        say_version(vernum, rev);
        ok = (vernum >> 16) == CODA_960;
        if (ok && clip) {
            say("\n");
            ok = decode(clip, clip_crc, clip_out, clip_max) == 0;
            decoded = 1;
        }
    }
out:
    vpu_stop();
    if (started) say("Stopped: PC &%X, run %u\n", (unsigned)rd(vpu, BIT_CUR_PC), (unsigned)rd(vpu, BIT_CODE_RUN));
    pci_free(&code);
    pci_free(&temp);
    free(img);
    free(raw);
    return ok ? 0 : 1;
}

/* the pools' handler given back (unless a pool couldn't be removed) */
static void pools_end(void)
{
    _kernel_swi_regs r;
    if (!pool_stub || pools_stuck) return;
    memset(&r, 0, sizeof r);
    r.r[0] = 7; r.r[2] = (long)pool_stub;
    probe_swi(OS_Module, &r);
    pool_stub = 0;
}

/* (0.02) a file name made whole at the start (OS_FSControl 37), so that a
   system variable in it (<Obey$Dir>) is read now, not when the file is
   opened (by then another Obey file may have changed it) */
static char *canon(const char *name)
{
    _kernel_swi_regs r;
    char *b = malloc(1024);
    if (!b) return (char *)name;
    memset(&r, 0, sizeof r);
    r.r[0] = 37; r.r[1] = (long)(uintptr_t)name; r.r[2] = (long)(uintptr_t)b; r.r[5] = 1024;
    if (probe_swi(OS_FSControl, &r) || r.r[5] <= 0) { free(b); return (char *)name; }
    return b;
}

static uint32_t gate_was;
static int gate_ours;
static void gate_restore(void)
{
    if (!gate_ours) return;
    wr(ccm, CCM_CCGR6, (rd(ccm, CCM_CCGR6) & ~CCGR6_VPU) | gate_was);
    gate_ours = 0;
}

int probe_main(int argc, char **argv)
{
    const char *report = NULL, *fw = NULL;
    int clock = 0, ask = 0, do_reset = 1, force = 0, ret = 1;
    clip = clip_crc = clip_out = NULL;
    clip_max = decoded = 0;
    uint32_t digprog, ccgr6, core, pu_targ;
    out2 = NULL; ccm = anatop = src = gpc = vpu = 0;
    vpu_running_ours = gate_ours = 0;
    swi_alloc = swi_free = 0;
    pools_made = pools_stuck = pool_said = 0; use_pools = 1;
    reset_ok = 1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *n = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-o") && n) { report = n; i++; }
        else if (!strcmp(a, "-c")) clock = 1;
        else if (!strcmp(a, "-g")) ask = 1;
        else if (!strcmp(a, "-f") && n) { fw = n; i++; }
        else if (!strcmp(a, "-n")) do_reset = 0;
        else if (!strcmp(a, "-F")) force = 1;
        else if (!strcmp(a, "-d") && n) { clip = n; i++; }
        else if (!strcmp(a, "-k") && n) { clip_crc = n; i++; }
        else if (!strcmp(a, "-w") && n) { clip_out = n; i++; }
        else if (!strcmp(a, "-m") && n) { clip_max = atoi(n); i++; }
        else if (!strcmp(a, "-P")) use_pools = 0;
        else {
            printf("Usage: codaprobe [-o file] [-c] [-g] [-f firmware [-n] [-F] [-d clip [-k crc] [-w out] [-m n] [-P]]]\n");
            return 2;
        }
    }
    if (report) report = canon(report);
    if (fw) fw = canon(fw);
    if (clip) clip = canon(clip);
    if (clip_crc) clip_crc = canon(clip_crc);
    if (clip_out) clip_out = canon(clip_out);
    if (report) out2 = fopen(report, "a");
    say("\n==== CODAProbe %s: the i.MX6's VPU (CODA960)%s%s%s%s\n", CODAPROBE_VERSION, clock ? ", -c" : "",
        ask ? ", -g" : "", fw ? ", -f" : "", clip ? ", -d" : "");
    if (!(ccm = map_io(CCM_PHYS, 0x4000)) || !(anatop = map_io(ANATOP_PHYS, 0x1000)) || !(src = map_io(SRC_PHYS, 0x4000)) ||
        !(gpc = map_io(GPC_PHYS, 0x1000))) {
        say("OS_Memory 13 refused to map the i.MX6's registers\n\nResult: not looked at\n");
        goto out;
    }
    digprog = rd(anatop, ANATOP_DIGPROG);
    if ((digprog >> 16) != 0x63 && (digprog >> 16) != 0x61) {
        say("DIGPROG &%08X: not an i.MX6 Quad/Dual (&63xxxx) or DualLite/Solo (&61xxxx)\n\nResult: not an i.MX6\n",
            (unsigned)digprog);
        goto out;
    }
    say("Chip: i.MX6 %s, silicon revision 1.%u (DIGPROG &%08X)\n", (digprog >> 16) == 0x63 ? "Quad/Dual" : "DualLite/Solo",
        (unsigned)(digprog & 0xff), (unsigned)digprog);
    ccgr6 = rd(ccm, CCM_CCGR6);
    core = rd(anatop, ANATOP_PMU_REG_CORE);
    pu_targ = core >> 9 & 0x1f;
    say("Clocks: CCGR6 &%08X (the VPU's gate %s), CBCMR &%08X (vpu_axi_sel %u), CSCDR1 &%08X (vpu_axi_podf %u)\n",
        (unsigned)ccgr6, (ccgr6 & CCGR6_VPU) == CCGR6_VPU ? "on" : (ccgr6 & CCGR6_VPU) ? "on in run mode" : "OFF",
        (unsigned)rd(ccm, CCM_CBCMR), (unsigned)(rd(ccm, CCM_CBCMR) >> 14 & 3), (unsigned)rd(ccm, CCM_CSCDR1),
        (unsigned)(rd(ccm, CCM_CSCDR1) >> 25 & 7));
    say("Power: PMU_REG_CORE &%08X (VDDPU %s), GPC_CNTR &%08X, PGC_GPU_CTRL &%08X\n", (unsigned)core,
        !pu_targ ? "OFF" : pu_targ == 0x1f ? "bypassed (on)" : "on", (unsigned)rd(gpc, GPC_CNTR),
        (unsigned)rd(gpc, GPC_PGC_GPU_CTRL));
    if (!pu_targ) {
        say("The PU domain (the GPU's and VPU's) is unpowered: not touching the VPU\n\nResult: VPU unpowered\n");
        goto out;
    }
    if (!(ccgr6 & CCGR6_VPU)) {
        if (!clock) {
            say("The VPU's clock is off, and reading its registers then could hang the bus: run again with -c\n"
                "\nResult: VPU clock off\n");
            goto out;
        }
        gate_was = ccgr6 & CCGR6_VPU;
        gate_ours = 1;
        wr(ccm, CCM_CCGR6, ccgr6 | CCGR6_VPU);
        say("The VPU's clock turned on for the probe\n");
    }
    if (!(vpu = map_io(VPU_PHYS, VPU_SIZE))) {
        say("OS_Memory 13 refused to map the VPU\n\nResult: not looked at\n");
        goto out;
    }
    {
        uint32_t pc = rd(vpu, BIT_CUR_PC);
        say("VPU: run &%X, PC &%X, busy &%X, interrupt status &%X, enabled &%X, reset &%X\n",
            (unsigned)rd(vpu, BIT_CODE_RUN), (unsigned)pc, (unsigned)rd(vpu, BIT_BUSY), (unsigned)rd(vpu, BIT_INT_STATUS),
            (unsigned)rd(vpu, BIT_INT_ENABLE), (unsigned)rd(vpu, BIT_CODE_RESET));
        say("Firmware %s\n", pc ? "is running (something has loaded it)" : "isn't running");
        if (pc && ask) {
            uint32_t vernum, rev;
            if (rd(vpu, BIT_BUSY)) say("It's busy: not asked\n");
            else if (firmware_get(&vernum, &rev)) say("No answer to FIRMWARE_GET in 1 s\n");
            else say_version(vernum, rev);
        }
        if (!fw) {
            say("\nResult: OK - looked at%s\n", pc ? " (firmware already running)" : "");
            ret = 0;
            goto out;
        }
    }
    ret = load_firmware(fw, do_reset, force);
    if (clip && decoded)
        say("\nResult: %s\n", ret ? "the decode went wrong (see above); the VPU is stopped again" :
            clip_crc ? "OK - every picture exactly as FFmpeg's; the VPU is stopped again" : "OK - decoded (not checked); the VPU is stopped again");
    else
        say("\nResult: %s\n", ret ? "the firmware didn't start (see above)" : "OK - the firmware ran and answered; the VPU is stopped again");
out:
    vpu_stop();
    if (ccm) gate_restore();
    pools_end();
    if (out2) fclose(out2);
    out2 = NULL;
    return ret;
}

#ifndef PROBE_TEST
static void at_exit(void) { vpu_stop(); decode_free(); if (ccm) gate_restore(); pools_end(); }
int main(int argc, char **argv) { atexit(at_exit); return probe_main(argc, argv); }
#endif
