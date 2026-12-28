/*
 * coda_test - hwvideo's coda backend (the i.MX6's VPU) on a fake i.MX6:
 * CCM, ANATOP, SRC, Physical Memory Pools, and a fake CODA960 that takes
 * the stream from its ring as it arrives. Each slice in the stream is a
 * picture, shown `delay` runs later; the rotator writes the picture the
 * run before said was next (a pattern from its number). A PIC_RUN without
 * a whole slice to decode and without the stream-end flag hangs (the busy
 * flag stays), as the real one would wait for more, so running before
 * Linux's coda_job_ready would is caught. vcdec is stood in for (no
 * VCHIQ here), and hwvideo is built without the HEVC block.
 *
 * Part of riscos-reelhwaccel (tests/host). GPL version 2.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "../../hwvideo/hwvideo.h"
#include "../../hwvideo/ipu.h"
#include "../../vcdec/vcdec.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- vcdec stood in for: never opens ---- */
void vcdec_config_init(vcdec_config *c) { memset(c, 0, sizeof *c); }
int vcdec_open(vcdec **d, const vcdec_config *c) { (void)d; (void)c; return VCDEC_UNSUPPORTED; }
const char *vcdec_open_error(void) { return "stand-in"; }
void vcdec_close(vcdec *d) { (void)d; }
void vcdec_no_log(vcdec *d) { (void)d; }
const char *vcdec_error(const vcdec *d) { (void)d; return ""; }
int vcdec_send(vcdec *d, const void *p, size_t n, int64_t a, int64_t b, unsigned f) { (void)d; (void)p; (void)n; (void)a; (void)b; (void)f; return VCDEC_ERROR; }
int vcdec_send_eos(vcdec *d) { (void)d; return VCDEC_ERROR; }
int vcdec_flush(vcdec *d) { (void)d; return VCDEC_ERROR; }
int vcdec_receive_hold(vcdec *d, vcdec_picture *p, uint8_t *pl[3], int st[3], vcdec_hold **h) { (void)d; (void)p; (void)pl; (void)st; (void)h; return VCDEC_ERROR; }
int vcdec_hold_buffer(const vcdec_hold *h, vcdec_buffer *b) { (void)h; (void)b; return VCDEC_UNSUPPORTED; }
void vcdec_set_pool_freeing(void (*fn)(void *base)) { (void)fn; }
void vcdec_release(vcdec_hold *h) { (void)h; }

/* ---- the fake machine ---- */
#define LOG 0x40000000u                       /* OS_Memory 13's answers: phys + this */
#define STUB 0x07000000u
static struct {
    uint32_t digprog, ccgr6, pmu_core, src_scr;
    uint32_t regs[0x2000 / 4];
    int running, downs, fw_running_before, hang_at, bus_stuck;
    /* decoding */
    uint32_t w, h, crop_lr, crop_tb, need;
    int gdi_stops, starts;
    int busy_delay, countdown, pending;       /* (hwvideo 0.3) BUSY reads a command takes; the command under way */
    int no_armop, ccis, early_reads, overlaps;
    int pi, rol, ixs_looked;                  /* (0.4.1) VCHIQ / NativeSupport present; the i.MX6's registers looked at */
    const char *choices_fw;                   /* (0.4.1) the file Choices:ReelHWAccel.vpu_fw_imx6q is, or NULL */
    int skipped, skip_bits_seen;              /* (0.5) pictures passed over; DEC_PIC_OPTION's skip bits, or'd */
    int idle_at;                              /* (0.5) this run decodes nothing, reads nothing, and says -2 */
    int stream_wait, skip_lookahead, waited;  /* (0.5.1) a run short of stream waits for more (as the VPU); a skip needs the next
                                                 picture whole too; runs that waited */
    int delay, seq_ok, fb_ok, next_pic, shown_pics, pending_disp, nframes_set;
    int frame_pic[32], frame_order[32];       /* the picture each frame holds, and its place in decode order */
    uint32_t fy[32], w16, h16, ysize;
    int seq_inits, seq_ends, set_frames, pic_runs, rot_writes, hung, refused, no_free, early_runs;
    struct { uint8_t sps[64]; int n; uint32_t w, h, tb; } sz[4];   /* (0.17) sizes a stream's SPSs give, for streams whose size changes */
    int nsz, wrong_size;                      /* (0.17) pictures of another size decoded into this sequence's frames: past their ends */
    int smooth;                               /* (hwvideo 0.7) pictures smooth (no wrap), for scaling */
    char why[160];
} m;
static uint32_t now, next_pn;
/* (0.18) --irq: the HWVideoIPU module's VPU part (hwvideo/ipum/vpum.c, as it is) is loaded, and the VPU raises its
   interrupt as a PIC_RUN ends. It comes in wherever the program is: at any look at the clock or the workspace */
static int use_irq, irq_pend, in_irq, irq_lost, irqs_given;
static int busy_tail, busy_after, ticks_too;   /* (as the ARMX6) BUSY still reads 1 for this many looks after the interrupt */
static uint32_t task_me = 0x1230u, tasks_there[8] = { 0x1230u };
static int stub_live, pools_made;
#define DEAD_STUB 0x7770u                      /* (0.19) the pool handler of a program that has gone; and another's */
#define LIVE_STUB 0x8880u
static int dead_stub, src_stuck, area_stuck = -1;
static int mwc_worker, mwc_asks;   /* (hwvideo 0.10) MWC_CurrentCore says a worker core; times asked */
#define MWC_CURRENTCORE 0x5B159     /* (MWC's chunk &5B140, SWI 25) */
#define ON_CORE0(what) CHECK(!mwc_worker, "%s on an MWC worker (OS_EnterOS isn't entered there: faults)", what)
typedef struct { uint8_t *p, *dev; uint32_t size, phys; int live, cached; uint32_t handler; } blk_t;   /* (dev: memory behind the cache) */
static blk_t blks[64];
static int nblk;

static uint8_t *phys_mem(uint32_t phys, uint32_t n)
{
    for (int i = 0; i < nblk; i++)
        if (blks[i].live && blks[i].phys && phys >= blks[i].phys && phys + n <= blks[i].phys + blks[i].size)
            return (blks[i].cached ? blks[i].dev : blks[i].p) + (phys - blks[i].phys);
    return NULL;
}
static int live(void) { int n = 0; for (int i = 0; i < nblk; i++) n += blks[i].live; return n; }

#define R(o) m.regs[(o) / 4]
static void refuse(const char *w) { if (!m.refused++) snprintf(m.why, sizeof m.why, "%s", w); }
static uint8_t pix(int pic, int plane, int x, int y)
{
    if (m.smooth) return (uint8_t)(plane == 0 ? 40 + pic + x / 4 + y / 4 : plane == 1 ? 128 + (x - y) / 6 : 100 + y / 3);
    return (uint8_t)(plane == 0 ? pic * 13 + x * 3 + y * 5 : plane == 1 ? pic * 7 + x + y * 2 : pic * 11 + x * 2 + y);
}

/* the ring: bytes from the read pointer up to the write pointer */
static uint32_t ring_base, ring_size;
static uint8_t ring_at(uint32_t off) { return *phys_mem(ring_base + off % ring_size, 1); }
static uint32_t ring_avail(void) { return (R(0x124) - R(0x120) + ring_size) % ring_size; }

/* the next NAL unit of a type in `types` from read offset k: its start
   code's offset, its type, and its end (the next start code, or the end
   of what's there when `to_end`); -1 if none whole */
static int next_nal(uint32_t k, uint32_t avail, int to_end, uint32_t *start, uint32_t *end, int *type)
{
    uint32_t rdo = R(0x120) - ring_base;
    for (uint32_t i = k; i + 3 < avail; i++) {
        if (ring_at(rdo + i) || ring_at(rdo + i + 1) || ring_at(rdo + i + 2) != 1) continue;
        *start = i; *type = ring_at(rdo + i + 3) & 31;
        for (uint32_t j = i + 3; j + 2 < avail; j++)
            if (!ring_at(rdo + j) && !ring_at(rdo + j + 1) && ring_at(rdo + j + 2) == 1) { *end = j; return 0; }
        if (to_end) { *end = avail; return 0; }
        return -1;
    }
    return -1;
}

static void write_picture(int pic)
{
    uint32_t stride = R(0x1b8);
    uint8_t *y = phys_mem(R(0x188), stride * m.h16), *cb = phys_mem(R(0x18c), stride / 2 * m.h16 / 2),
            *cr = phys_mem(R(0x190), stride / 2 * m.h16 / 2);
    if (!y || !cb || !cr) { refuse("rotator output not in memory"); return; }
    for (uint32_t j = 0; j < m.h16; j++) for (uint32_t i = 0; i < m.w16; i++) y[j * stride + i] = pix(pic, 0, (int)i, (int)j);
    for (uint32_t j = 0; j < m.h16 / 2; j++)
        for (uint32_t i = 0; i < m.w16 / 2; i++) { cb[j * stride / 2 + i] = pix(pic, 1, (int)i, (int)j); cr[j * stride / 2 + i] = pix(pic, 2, (int)i, (int)j); }
    m.rot_writes++;
}

/* (0.17) the size the SPS at ring offset s gives, if it's one of sz[]: its place, else -1 */
static int sps_size(uint32_t s)
{
    uint32_t rdo = R(0x120) - ring_base;
    for (int i = 0; i < m.nsz; i++) {
        int k = 0;
        while (k < m.sz[i].n && ring_at(rdo + s + 3 + (uint32_t)k) == m.sz[i].sps[k]) k++;
        if (k == m.sz[i].n) return i;
    }
    return -1;
}

static void seq_init(void)
{
    uint32_t avail, k = 0, s, e;
    int t, end = (R(0x114) & 4) != 0;
    m.seq_inits++;
    R(0x1c0) = 0;
    ring_base = R(0x180); ring_size = R(0x184) * 1024;
    if (!phys_mem(ring_base, ring_size) || (ring_size & (ring_size - 1))) { refuse("stream ring"); return; }
    if (R(0x188) != 2 || R(0x1a0) != 512 || !(R(0x114) & 1)) { refuse("SEQ_INIT registers"); return; }
    avail = ring_avail();
    while (!next_nal(k, avail, end, &s, &e, &t)) {
        if (t == 7) {                         /* the SPS: past the headers, up to the first slice */
            int z = sps_size(s);
            if (z >= 0) { m.w = (m.sz[z].w + 15) & ~15u; m.h = (m.sz[z].h + 15) & ~15u; m.crop_tb = m.sz[z].tb; }
            while (!next_nal(k, avail, 1, &s, &e, &t) && t != 1 && t != 5) k = e;
            R(0x120) = ring_base + (R(0x120) - ring_base + (t == 1 || t == 5 ? s : k)) % ring_size;
            m.w16 = (m.w + 15) & ~15u; m.h16 = (m.h + 15) & ~15u; m.ysize = m.w16 * m.h16;
            R(0x1c0) = 1; R(0x1c4) = m.w << 16 | m.h; R(0x1cc) = m.need; R(0x1d8) = m.crop_lr; R(0x1dc) = m.crop_tb;
            m.seq_ok = 1; m.next_pic = m.shown_pics = 0; m.pending_disp = -1;
            for (int i = 0; i < 32; i++) m.frame_pic[i] = -1;
            return;
        }
        k = e;
    }
    R(0x1e0) = 0x2000;                        /* no SPS yet */
}

static void set_frame_buf(void)
{
    const uint32_t *pb = (const uint32_t *)phys_mem(R(0x108), 10 * 1024);
    uint32_t n = R(0x180), ys = m.ysize;
    m.set_frames++;
    if (!m.seq_ok || !pb || n < m.need || R(0x184) != m.w16) { refuse("SET_FRAME_BUF"); return; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t y = pb[(i * 3) ^ 1];
        if (!phys_mem(y, ys + ys / 2 + ys / 4) || pb[(i * 3 + 1) ^ 1] != y + ys || pb[(96 + i) ^ 1] != y + ys + ys / 2) { refuse("frame addresses"); return; }
    }
    m.fb_ok = (int)n;
}

static int pic_run(void)                      /* -1: hangs */
{
    uint32_t dis = R(0x150), avail, s = 0, e = 0;
    int end = (R(0x114) & 4) != 0, frame = -1, t = 0, found = 0, show = -1;
    m.pic_runs++;
    R(0x1d8) = 0;
    if (!m.fb_ok) { refuse("PIC_RUN before SET_FRAME_BUF"); return 0; }
    if (m.hang_at && m.pic_runs == m.hang_at) return -1;
    avail = ring_avail();
    {   /* the next slice, whole? */
        uint32_t k = 0;
        while (!next_nal(k, avail, end, &s, &e, &t)) {
            if (t == 1 || t == 5) { found = 1; break; }
            if (t == 7) { int z = sps_size(s); if (z >= 0 && ((m.sz[z].w + 15) & ~15u) != m.w16) m.wrong_size++; }
            k = e;
        }
    }
    /* (it reads ahead in chunks: a slice is only taken with more than 512 bytes past its end, 256-aligned) */
    if (found && !end && (int32_t)(avail - ((e + 255) & ~255u)) <= 512 - 256) found = 0;
    if (!found && !end) {
        if (m.stream_wait) { m.waited++; return -2; }               /* (0.5.1) busy until there's more */
        m.early_runs++; m.hung = 1; return -1;                       /* (it would wait for more) */
    }
    if (found && m.stream_wait && m.skip_lookahead && (R(0x194) >> 3 & 3) && !end &&
        (int32_t)(avail - ((e + 255) & ~255u)) <= 512 + 2048) { m.waited++; return -2; }   /* (skipping reads 2 KB further on) */
    if (m.pending_disp >= 0) write_picture(m.frame_pic[m.pending_disp]);
    m.skip_bits_seen |= (int)(R(0x194) >> 3 & 3);
    if (m.idle_at && m.pic_runs == m.idle_at) {
        R(0x150) = dis; R(0x1dc) = (uint32_t)-2; R(0x1c4) = (uint32_t)-3; R(0x1d8) = 1; m.pending_disp = -3;
        return 0;
    }
    if (found) {   /* (0.5) skip-frame mode, bits 3-4: 2 non-reference pictures (nal_ref_idc 0), 1 all but IDR; -2 said */
        uint32_t mode = R(0x194) >> 3 & 3, hdr = ring_at(R(0x120) - ring_base + s + 3);
        if ((mode == 2 && !(hdr & 0x60)) || (mode == 1 && (hdr & 31) != 5)) {
            R(0x120) = ring_base + (R(0x120) - ring_base + e) % ring_size;
            m.skipped++;
            R(0x150) = dis;
            R(0x1dc) = (uint32_t)-2;
            R(0x1d8) = 1;
            if (m.shown_pics < m.next_pic && m.next_pic - m.shown_pics > m.delay) {
                for (int i = 0; i < m.fb_ok; i++) if ((dis >> i & 1) && m.frame_order[i] == m.shown_pics) { show = i; break; }
                m.shown_pics++;
            } else show = -3;
            R(0x1c4) = (uint32_t)show;
            m.pending_disp = show;
            return 0;
        }
    }
    if (found) {
        for (int i = 0; i < m.fb_ok && frame < 0; i++) if (!(dis >> i & 1)) frame = i;
        if (frame < 0) { m.no_free++; R(0x1dc) = (uint32_t)-1; R(0x1c4) = (uint32_t)-3; R(0x1d8) = 1; m.pending_disp = -3; return 0; }
        m.frame_pic[frame] = (ring_at(R(0x120) - ring_base + s + 4) & 0x7f) - 1;   /* (the number the slice carries) */
        m.frame_order[frame] = m.next_pic++;
        dis |= 1u << frame;
        R(0x120) = ring_base + (R(0x120) - ring_base + e) % ring_size;
    }
    R(0x150) = dis;
    R(0x1dc) = (uint32_t)(found ? frame : -2);   /* (nothing left to decode, at the end: -2, as the ARMX6 says) */
    R(0x1d8) = 1;
    if (m.shown_pics < m.next_pic && (end && !found ? 1 : m.next_pic - m.shown_pics > m.delay)) {
        for (int i = 0; i < m.fb_ok; i++) if ((dis >> i & 1) && m.frame_order[i] == m.shown_pics) { show = i; break; }
        m.shown_pics++;
    } else if (!(end && !found)) show = -3;
    R(0x1c4) = (uint32_t)show;
    m.pending_disp = show;
    return 0;
}

static void irq_deliver(void);
/* the command under way, done (as the busy flag drops) */
static void run_pending(void)
{
    int hang = 0, v = m.pending;
    m.pending = 0;
    if (v == 0xf) R(0x1c0) = 0xf0203101;
    else if (v == 1) seq_init();
    else if (v == 2) { m.seq_ends++; m.seq_ok = m.fb_ok = 0; }
    else if (v == 3) {
        hang = pic_run();
        if (hang == -2) { m.pic_runs--; m.pending = 3; m.countdown = 1; return; }   /* (0.5.1) still waiting for stream: busy */
    }
    else if (v == 4) set_frame_buf();
    if (!hang) R(0x160) = 0;
    if (!hang && v == 3 && (R(0x170) & 8)) { if (irq_lost && !--irq_lost) irq_lost = -1; else if (irq_lost >= 0) irq_pend = 1, busy_after = busy_tail; }
}

static uint32_t vpu_access(uint32_t off, int write, uint32_t v)
{
    if (!write) {
        if (off == 0x160 && busy_after > 0) { busy_after--; return 1; }
        if (off == 0x160 && m.pending && m.countdown && --m.countdown == 0) run_pending();
        if (m.pending && R(0x160) && (off == 0x1c4 || off == 0x1dc || off == 0x1d8 || off == 0x150)) m.early_reads++;
        if (off == 0x10f4) return (R(0x10f0) == 0x11 && !m.bus_stuck) ? 0x77 : 0;
        return off < 0x2000 ? m.regs[off / 4] : 0;
    }
    if (off == 0x004) { m.downs++; return 0; }
    if (off >= 0x2000) return 0;
    m.regs[off / 4] = v;
    if (off == 0x000) { m.running = v & 1; R(0x018) = m.running ? 0x2a4 : 0; m.starts += v & 1; }
    if (off == 0x10f0 && v == 0x11) m.gdi_stops++;
    if (off == 0x164 && m.pending) m.overlaps++;   /* (a command while one is under way: undefined on the VPU) */
    if (off == 0x164 && m.running && R(0x160) == 1) {
        m.pending = (int)v;
        m.countdown = m.busy_delay;
        if (v == 3) R(0x1c4) = R(0x1dc) = R(0x1d8) = 0xdeadbeef;   /* (the results only once it's done) */
        if (!m.countdown) run_pending();
    }
    return 0;
}

/* the ARMop: clean and invalidate [start, end) — here the CPU's view is
   brought up to what the VPU wrote */
void hwv_coda_call(uint32_t fn, uint32_t start, uint32_t end)
{
    ON_CORE0("hwv_coda_call");
    CHECK(fn == 0x7100, "ARMop &%X", (unsigned)fn);
    m.ccis++;
    for (int i = 0; i < nblk; i++)
        if (blks[i].live && blks[i].cached && start >= (uint32_t)(uintptr_t)blks[i].p && end <= (uint32_t)(uintptr_t)blks[i].p + blks[i].size) {
            memcpy(blks[i].p + (start - (uint32_t)(uintptr_t)blks[i].p), blks[i].dev + (start - (uint32_t)(uintptr_t)blks[i].p), end - start);
            return;
        }
    CHECK(0, "a cache operation on &%08X-&%08X, not a cached pool", (unsigned)start, (unsigned)end);
}

/* ---- (hwvideo 0.7) the i.MX6's IPU2, as the hardware does it (Linux's ipu-v3 and IPUProbe on the ARMX6): its
   common registers and IDMAC, the IC, the channel parameter memory and the IC's task parameter memory. The
   post-processing task runs when the IC is on (IPU_CONF), its task enabled (IC_CONF), channels 11 and 22 enabled
   and both made ready; it converts at once (from the CPMEM's fields, the resizer setting and the CSC words) and
   says so (channel 22's end of frame in IPU_INT_STAT0) a few reads later. ---- */
#define IPU2 0x02800000u
static struct {
    uint32_t cm[0x10000 / 4], ic[0x1000 / 4], cpmem[0x1000 / 4], tpm[0x8000 / 4];
    uint32_t ccgr3, gpr;
    int busy, countdown, delay, hang;          /* a tile under way: reads of INT_STAT0 until its end */
    int lag, out_done;                         /* shrinking, the read ends a few looks after the write (as the ARMX6's) */
    int wedged;                                /* (as the ARMX6's) once hung, or stopped part way, it stays hung until the SRC resets it */
    int tiles, full_starts, mem_resets, resets, refused, wrong_order;
    char why[160];
} ip;
#define CM(o) ip.cm[(o) / 4]
#define IC(o) ip.ic[(o) / 4]

static void ip_refuse(const char *w) { if (!ip.refused++) snprintf(ip.why, sizeof ip.why, "%s", w); }

static uint32_t cpf(int ch, uint32_t word, uint32_t bit, uint32_t size)   /* a CPMEM field */
{
    const uint32_t *d = &ip.cpmem[ch * 16 + word * 8];
    uint32_t i = bit / 32, ofs = bit % 32, mask = (1u << size) - 1, v = d[i] >> ofs;
    if (ofs + size > 32) v |= d[i + 1] << (32 - ofs);
    return v & mask;
}

static int sx(uint32_t v, int bits) { return (int)(v << (32 - bits)) >> (32 - bits); }

/* a plane's value at (x, y) of a picture halved d times (means of 2^d x 2^d blocks), bilinear between them */
static double ip_sample(const uint8_t *p, int stride, int w, int h, int d, double x, double y)
{
    int n = 1 << d, dw = w >> d, dh = h >> d, x0 = (int)x, y0 = (int)y;
    double fx = x - x0, fy = y - y0, v[2][2];
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    for (int j = 0; j < 2; j++)
        for (int i = 0; i < 2; i++) {
            int bx = x0 + i < dw ? x0 + i : dw - 1, by = y0 + j < dh ? y0 + j : dh - 1, sum = 0;
            for (int yy = 0; yy < n; yy++) for (int xx = 0; xx < n; xx++) {
                int px = bx * n + xx < w ? bx * n + xx : w - 1, py = by * n + yy < h ? by * n + yy : h - 1;
                sum += p[py * stride + px];
            }
            v[j][i] = (double)sum / (n * n);
        }
    return (v[0][0] * (1 - fx) + v[0][1] * fx) * (1 - fy) + (v[1][0] * (1 - fx) + v[1][1] * fx) * fy;
}

static void ip_run(void)
{
    uint32_t in_w = cpf(11, 0, 125, 13) + 1, in_h = cpf(11, 0, 138, 12) + 1, ys = cpf(11, 1, 102, 14) + 1, uvs = cpf(11, 1, 128, 14) + 1;
    uint32_t y = cpf(11, 1, 0, 29) << 3, u = y + (cpf(11, 0, 46, 22) << 3), v = y + (cpf(11, 0, 68, 22) << 3);
    uint32_t ow = cpf(22, 0, 125, 13) + 1, oh = cpf(22, 0, 138, 12) + 1, os = cpf(22, 1, 102, 14) + 1, o = cpf(22, 1, 0, 29) << 3;
    uint32_t rsc = IC(0x00c), conf = IC(0x000);
    uint8_t *py, *pu, *pv, *po;
    int c[3][3], a[3], scale;
    const uint32_t *t = &ip.tpm[0x6060 / 4];
    if (!(CM(0x000) & 4)) { ip_refuse("the PP task with the IC off (IPU_CONF)"); return; }
    if (cpf(11, 1, 85, 4) != 2 || cpf(22, 1, 85, 4) != 7) { ip_refuse("formats: in not YUV420 planar, or out not RGB"); return; }
    if (cpf(22, 0, 107, 3) != 0 || cpf(22, 1, 116, 3) != 7 || cpf(22, 1, 119, 3) != 7 || cpf(22, 1, 122, 3) != 7) { ip_refuse("out not 32bpp, 8-bit"); return; }
    if (ow > 1024 || oh > 1024) { ip_refuse("an output tile over 1024"); return; }
    if (in_w % 8 || ow % 8) { ip_refuse("a tile width not a multiple of 8 (the IC stops answering)"); return; }
    if ((IC(0x01c) >> 20 & 0x3ff) != oh - 1 || (IC(0x020) >> 20 & 0x3ff) != ow - 1) { ip_refuse("IC_IDMAC_2/3 not the output tile's size"); return; }
    for (int ch = 11, w = (int)in_w; ch <= 22; ch += 11, w = (int)ow) {
        int b16 = ch == 11 ? (IC(0x018) >> 5 & 1) : (IC(0x018) >> 2 & 1), npb = (int)cpf(ch, 1, 78, 7);
        if (npb != (b16 ? 15 : 7) || (b16 && w % 16)) { ip_refuse("bursts: NPB, IC_IDMAC_1 and the width disagree"); return; }
    }
    if (!(py = phys_mem(y, ys * (in_h - 1) + in_w)) || !(pu = phys_mem(u, uvs * ((in_h + 1) / 2 - 1) + (in_w + 1) / 2)) ||
        !(pv = phys_mem(v, uvs * ((in_h + 1) / 2 - 1) + (in_w + 1) / 2)) || !(po = phys_mem(o, os * (oh - 1) + ow * 4))) {
        ip_refuse("DMA outside memory"); return;
    }
    a[0] = sx(((t[0] >> 27) & 0x1f) | ((t[1] & 0xff) << 5), 13); a[1] = sx(((t[2] >> 27) & 0x1f) | ((t[3] & 0xff) << 5), 13);
    a[2] = sx(((t[4] >> 27) & 0x1f) | ((t[5] & 0xff) << 5), 13);
    c[0][0] = sx(t[0] >> 18 & 0x1ff, 9); c[1][1] = sx(t[0] >> 9 & 0x1ff, 9); c[2][2] = sx(t[0] & 0x1ff, 9);
    c[0][1] = sx(t[2] >> 18 & 0x1ff, 9); c[1][0] = sx(t[2] >> 9 & 0x1ff, 9); c[2][0] = sx(t[2] & 0x1ff, 9);
    c[0][2] = sx(t[4] >> 18 & 0x1ff, 9); c[1][2] = sx(t[4] >> 9 & 0x1ff, 9); c[2][1] = sx(t[4] & 0x1ff, 9);
    scale = (int)(t[1] >> 8 & 3);
    {
        int dv = (int)(rsc >> 30), dh = (int)(rsc >> 14 & 3);
        double stv = (rsc >> 16 & 0x3fff) / 8192.0, sth = (rsc & 0x3fff) / 8192.0;
        for (uint32_t j = 0; j < oh; j++)
            for (uint32_t i = 0; i < ow; i++) {
                double X = i * sth, Y = j * stv, yuv[3], out[3];
                uint32_t word = 0;
                yuv[0] = ip_sample(py, (int)ys, (int)in_w, (int)in_h, 0, X * (1 << dh), Y * (1 << dv));
                yuv[1] = ip_sample(pu, (int)uvs, (int)(in_w + 1) / 2, (int)(in_h + 1) / 2, 0, X * (1 << dh) / 2, Y * (1 << dv) / 2);
                yuv[2] = ip_sample(pv, (int)uvs, (int)(in_w + 1) / 2, (int)(in_h + 1) / 2, 0, X * (1 << dh) / 2, Y * (1 << dv) / 2);
                for (int k = 0; k < 3; k++) {
                    double z = conf & (1u << 17) ? (1 << (scale - 1)) * ((c[k][0] * yuv[0] + c[k][1] * yuv[1] + c[k][2] * yuv[2]) / 256.0 + a[k] / 4.0) : yuv[k];
                    out[k] = z < 0 ? 0 : z > 255 ? 255 : z;
                }
                for (int k = 0; k < 3; k++) word |= (uint32_t)(out[k] + 0.5) << (32 - 8 - cpf(22, 1, 128 + 5 * (uint32_t)k, 5));
                memcpy(po + j * os + i * 4, &word, 4);
            }
    }
}

/* the PP task starts when everything is ready */
static void ip_kick(void)
{
    uint32_t chm = (1u << 11) | (1u << 22);
    if (ip.busy || !(IC(0x000) & (1u << 16)) || (CM(0x8004) & chm) != chm || (CM(0x268) & chm) != chm) return;
    CM(0x268) &= ~chm;                         /* (both buffers taken) */
    ip.tiles++;
    ip_run();
    ip.busy = 1;
    ip.out_done = 0;
    ip.countdown = ip.delay;
    ip.lag = cpf(11, 0, 125, 13) > cpf(22, 0, 125, 13) || cpf(11, 0, 138, 12) > cpf(22, 0, 138, 12) ? 3 : 0;
}

static uint32_t ip_read(uint32_t p)
{
    if (p >= IPU2 + 0x200000u && p < IPU2 + 0x210000u) {
        uint32_t o = p - IPU2 - 0x200000u;
        if (o == 0x200 && ip.busy && ip.hang) ip.wedged = 1;
        if (o == 0x200 && ip.busy && !ip.wedged && ip.countdown-- <= 0) {
            if (!ip.out_done) { CM(0x200) |= 1u << 22; ip.out_done = 1; ip.countdown = ip.lag; }   /* (the write's end) */
            if (ip.out_done && ip.countdown <= 0) { CM(0x200) |= 1u << 11; ip.busy = 0; ip.out_done = 0; }   /* (the read's) */
        }
        if (o == 0x8100) return ip.busy ? 1u << 22 : 0;
        return CM(o);
    }
    if (p >= IPU2 + 0x220000u && p < IPU2 + 0x221000u) return IC(p - IPU2 - 0x220000u);
    if (p >= IPU2 + 0x300000u && p < IPU2 + 0x301000u) return ip.cpmem[(p - IPU2 - 0x300000u) / 4];
    if (p >= IPU2 + 0x360000u && p < IPU2 + 0x368000u) return ip.tpm[(p - IPU2 - 0x360000u) / 4];
    CHECK(0, "an IPU2 read of &%08X", (unsigned)p);
    return 0;
}

static void ip_write(uint32_t p, uint32_t v)
{
    if (p >= IPU2 + 0x200000u && p < IPU2 + 0x210000u) {
        uint32_t o = p - IPU2 - 0x200000u;
        switch (o) {
        case 0x0dc: if (v & 0x80000000u) { ip.mem_resets++; memset(ip.cpmem, 0, sizeof ip.cpmem); memset(ip.tpm, 0, sizeof ip.tpm); } return;
        case 0x0e4: ip.gpr = v; return;
        case 0x200: CM(0x200) &= ~v; return;           /* (write one to clear) */
        case 0x23c: return;                            /* (a channel's buffer pointer reset) */
        case 0x268:
            if (ip.gpr & 0x80000000u) CM(0x268) &= ~v; /* (write one to clear while IPU_GPR says so) */
            else { CM(0x268) |= v; ip_kick(); }
            return;
        case 0x8004: CM(o) = v; if (!(v & (1u << 22)) && ip.busy) { ip.busy = 0; ip.wedged = 1; } ip_kick(); return;   /* (stopped part way) */
        }
        CM(o) = v;
        return;
    }
    if (p >= IPU2 + 0x220000u && p < IPU2 + 0x221000u) {
        uint32_t o = p - IPU2 - 0x220000u, was = IC(o);
        if ((o == 0x00c || o == 0x018 || o == 0x01c || o == 0x020) && ip.busy) ip.wrong_order++;
        IC(o) = v;
        if (o == 0 && !(v & (1u << 16)) && ip.busy) { ip.busy = 0; ip.wedged = 1; }   /* (the task stopped part way) */
        if (o == 0 && (v & (1u << 16)) && !(was & (1u << 16))) { ip.full_starts++; ip_kick(); }
        return;
    }
    if (p >= IPU2 + 0x300000u && p < IPU2 + 0x301000u) { if (ip.busy) ip.wrong_order++; ip.cpmem[(p - IPU2 - 0x300000u) / 4] = v; return; }
    if (p >= IPU2 + 0x360000u && p < IPU2 + 0x368000u) { ip.tpm[(p - IPU2 - 0x360000u) / 4] = v; return; }
    CHECK(0, "an IPU2 write of &%X to &%08X", (unsigned)v, (unsigned)p);
}

static void ip_reset(void)
{
    memset(&ip, 0, sizeof ip);
    ip.ccgr3 = 0xffffffffu;
    ip.delay = 3;
    CM(0x8000) = 0x2f;                         /* (IDMAC_CONF as the ARMX6's) */
}

/* ---- (hwvideo 0.8) the HWVideoIPU module's core, as its interrupt handler and ticker would run it: its
   workspace in host memory (reached directly), the interrupt when the fake IPU2 ends a tile with INT_CTRL_1
   letting it through, the ticker every ten looks at the clock (ip_advance: time for the fake, since the program
   then only reads the module's state) ---- */
#define IPUM_HOST
#include "../../hwvideo/ipum/ipum.c"
#undef RD
#undef WR
#undef HIDDEN
#define vpum_start_run vpum_start_run_
#include "../../hwvideo/ipum/vpum.c"
static ipum_ws vbase;                         /* (the module's own workspace: IPU2's interrupt not claimed here) */
static vpum_ws vws;
uint32_t vpum_now(vpum_ws *w) { static uint32_t sub; (void)w; if ((sub += 300) >= 10000) { sub = 0; now++; } return now * 10000u + sub; }
static int in_vws(uint32_t a)
{
    return use_irq && ((a >= (uint32_t)(uintptr_t)&vws && a < (uint32_t)(uintptr_t)(&vws + 1)) ||
                       (a >= (uint32_t)(uintptr_t)&vbase && a < (uint32_t)(uintptr_t)(&vbase + 1)));
}
static void irq_deliver(void)
{
    if (!irq_pend || in_irq) return;
    irq_pend = 0; in_irq = 1; irqs_given++;
    CHECK(!vpum_irq(&vws), "the VPU's interrupt: %u not ours", (unsigned)vws.spurious);
    in_irq = 0;
}
/* time passes for the VPU */
static void vpu_step(void)
{
    if (!use_irq || in_irq) return;
    if (m.pending && m.countdown && --m.countdown == 0) run_pending();
    irq_deliver();
    if (++ticks_too % 60 == 0 && irq_lost >= 0) { in_irq = 1; vpum_tick(&vws); in_irq = 0; }   /* (irq_lost < 0 after a loss: no ticks either) */
}
static ipum_ws *modws;
static int adv_count, stop_advances;          /* (stop_advances: the clock read moves the fake, for a stop's wait) */
static int in_modws(uint32_t a) { return modws && a >= (uint32_t)(uintptr_t)modws && a < (uint32_t)(uintptr_t)modws + sizeof *modws; }
static void ip_advance(void)
{
    if (!modws) return;
    if (++adv_count % 10 == 0) ipum_tick(modws);
    if (ip.busy && ip.hang) ip.wedged = 1;
    if (ip.busy && !ip.wedged && ip.countdown-- <= 0) {
        if (!ip.out_done) { CM(0x200) |= 1u << 22; ip.out_done = 1; ip.countdown = ip.lag; }
        if (ip.out_done && ip.countdown <= 0) { CM(0x200) |= 1u << 11; ip.busy = 0; ip.out_done = 0; }
    }
    if (CM(0x200) & CM(0x03c)) ipum_irq(modws);  /* (the line is level: raised while a bit it lets through is set) */
}

void hwv_coda_copy(void *dst, const void *src, uint32_t n)
{
    ON_CORE0("hwv_coda_copy");
    if (in_vws((uint32_t)(uintptr_t)src)) {   /* (word by word, an interrupt possible between any two) */
        for (uint32_t i = 0; i < n / 4; i++) { ((uint32_t *)dst)[i] = ((const volatile uint32_t *)src)[i]; if (i % 5 == 2) vpu_step(); }
        return;
    }
    CHECK(in_modws((uint32_t)(uintptr_t)dst) && in_modws((uint32_t)(uintptr_t)dst + n - 1), "a copy outside the module's workspace");
    memcpy(dst, src, n);
}

uint32_t hwv_coda_read(uint32_t a)
{
    ON_CORE0("hwv_coda_read");
    uint32_t p = a - LOG;
    if (in_vws(a)) { vpu_step(); return *(volatile uint32_t *)(uintptr_t)a; }
    if (in_modws(a)) return *(volatile uint32_t *)(uintptr_t)a;
    if (p >= 0x02040000u && p < 0x0207C000u) { uint32_t v = vpu_access(p - 0x02040000u, 0, 0); irq_deliver(); return v; }
    if (p == 0x020C4000u + 0x80) return m.ccgr6;
    if (p == 0x020C8000u + 0x140) return m.pmu_core;
    if (p == 0x020C8000u + 0x260) { m.ixs_looked++; return m.digprog; }
    if (p == 0x020D8000u) { uint32_t v = m.src_scr; m.src_scr &= ~((src_stuck ? 0 : 4u) | (1u << 12)); return v; }
    if (p == 0x020C4000u + 0x74) return ip.ccgr3;
    if (p >= IPU2 && p < IPU2 + 0x400000u) return ip_read(p);
    CHECK(0, "a read of &%08X", (unsigned)a);
    return 0;
}

void hwv_coda_write(uint32_t a, uint32_t v)
{
    ON_CORE0("hwv_coda_write");
    uint32_t p = a - LOG;
    if (in_vws(a)) { *(volatile uint32_t *)(uintptr_t)a = v; vpu_step(); return; }
    if (in_modws(a)) { *(volatile uint32_t *)(uintptr_t)a = v; return; }
    if (a == STUB || a == STUB + 4) { CHECK(stub_live && v == 0xe1a0f00eu, "the pools' handler"); return; }
    if (p >= 0x02040000u && p < 0x0207C000u) { vpu_access(p - 0x02040000u, 1, v); return; }
    if (p == 0x020C4000u + 0x80) { m.ccgr6 = v; return; }
    if (p >= IPU2 && p < IPU2 + 0x400000u) { ip_write(p, v); return; }
    if (p == 0x020D8000u) {
        if (v & 4) { uint32_t keep = R(0x018) && m.fw_running_before ? 1 : 0; memset(m.regs, 0, sizeof m.regs); m.running = 0; m.pending = 0; (void)keep; }
        if (v & (1u << 12)) {                  /* IPU2 reset: its registers as at power on, the hang gone */
            uint32_t ccgr3 = ip.ccgr3;
            int t = ip.tiles, fs = ip.full_starts, mr = ip.mem_resets, rs = ip.resets, rf = ip.refused, wo = ip.wrong_order, d = ip.delay, h = ip.hang;
            char why[160];
            memcpy(why, ip.why, sizeof why);
            memset(&ip, 0, sizeof ip);
            ip.ccgr3 = ccgr3; ip.tiles = t; ip.full_starts = fs; ip.mem_resets = mr; ip.resets = rs + 1; ip.refused = rf; ip.wrong_order = wo;
            ip.delay = d; ip.hang = h; memcpy(ip.why, why, sizeof why);
            CM(0x8000) = 0x2f;
        }
        m.src_scr = v;
        return;
    }
    CHECK(0, "a write of &%X to &%08X", (unsigned)v, (unsigned)a);
}


/* ---- (hwvideo 0.13) a fake RISC3D (a GPU with the YUV present, as EtnaRender's GC320) and the screen ---- */
static struct {
    int absent, nodev, no_full, no_scale, opened, closes, presents, imports_made, releases, wait_blocking, lag, gone2d;
    uint32_t fence_next, fence_done, ctx;
    struct { uint32_t addr, size, handle; int live; } imp[64];
    uint32_t last_flags, last_pitch, last_pitch2, last_p1, last_p2, last_fmt, last_sw, last_sh, last_n;
} g3;
static struct { uint8_t *base; int stride, w, h, log2bpp, modeflags; } vdu;
static double nref(const uint8_t *Y, const uint8_t *U, const uint8_t *V, int ys, int cs, int W, int H, int sw, int sh, int X, int Yp,
                   int bt709, int full, int c);
static void g3_paint(const uint32_t *b);
static _kernel_oserror *fake_r3d(int n, _kernel_swi_regs *r)
{
    static _kernel_oserror err = { 1, "SWI not known" };
    uint32_t *b = (uint32_t *)(uintptr_t)r->r[1];
    if (g3.absent) return &err;
    switch (n) {
    case 0x5AF82: CHECK(!g3.opened, "RISC3D opened twice"); g3.opened = 1; g3.ctx = 7; r->r[0] = 7; return NULL;
    case 0x5AF83: CHECK(g3.opened && r->r[0] == 7, "RISC3D closed: not open"); g3.opened = 0; g3.closes++;
        for (int i = 0; i < 64; i++) g3.imp[i].live = 0;
        return NULL;
    }
    CHECK(g3.opened && r->r[0] == 7, "RISC3D call &%X without the context", n);
    switch (n) {
    case 0x5AF8E: {                         /* caps: I420 (and NV12), scale, bilinear, full range unless no_full */
        CHECK(r->r[2] >= 44, "caps buffer %ld", r->r[2]);
        memset(b, 0, (size_t)r->r[2]);
        b[0] = 44; b[2] = 32 | 64; b[3] = (g3.no_scale ? 0 : 2 | 4) | 16 | 64 | (g3.no_full ? 0 : 128);
        b[8] = 4 | 8 | 64 | (g3.gone2d ? 1024u : 0); b[9] = 256;
        r->r[0] = 0; r->r[2] = 44; return NULL;
    }
    case 0x5AF8C: {
        int i;
        for (i = 0; i < 64 && g3.imp[i].live; i++) ;
        CHECK(!(r->r[1] & 4095) && !(r->r[2] & 4095) && r->r[3] == ((getenv("ReelHWAccel$CODACached") && atoi(getenv("ReelHWAccel$CODACached"))) ? 2 : 7),
              "import &%lX %ld flags %ld", r->r[1], r->r[2], r->r[3]);
        g3.imp[i].addr = (uint32_t)r->r[1]; g3.imp[i].size = (uint32_t)r->r[2]; g3.imp[i].handle = (uint32_t)(i + 1); g3.imp[i].live = 1;
        g3.imports_made++;
        r->r[0] = 0; r->r[1] = i + 1; r->r[2] = 0x10000000; return NULL;
    }
    case 0x5AF8F: {
        int h = (int)r->r[1] - 1;
        CHECK(h >= 0 && h < 64 && g3.imp[h].live, "release of %ld", r->r[1]);
        if (h >= 0 && h < 64) g3.imp[h].live = 0;
        g3.releases++; r->r[0] = 0; return NULL;
    }
    case 0x5AF8D:                           /* wait: a fence passes after lag polls, or at once when waited for */
        if (r->r[2] != 0) { g3.wait_blocking++; if (g3.fence_done < (uint32_t)r->r[1]) g3.fence_done = (uint32_t)r->r[1]; }
        else if (g3.fence_done < (uint32_t)r->r[1] && g3.lag-- <= 0) g3.fence_done = (uint32_t)r->r[1];
        r->r[0] = g3.fence_done >= (uint32_t)r->r[1] ? 0 : -110; return NULL;
    case 0x5AF8A:
        if (g3.nodev) { r->r[0] = -19; return NULL; }
        CHECK(b[0] == 72 && (b[7] & 16), "present: size %u flags &%X", b[0], b[7]);
        g3.presents++;
        g3_paint(b);
        b[15] = ++g3.fence_next; g3.lag = 2;
        r->r[0] = 0; return NULL;
    case 0x31: break;
    }
    CHECK(0, "RISC3D &%X", n);
    return &err;
}
/* the present as the GC320 does it, nearest pixel (the test's own reference): the import read as the block says */
static void g3_paint(const uint32_t *b)
{
    int h = (int)b[1] - 1, W = (int)b[5], H = (int)b[6], sw = b[7] & 2 ? (int)b[8] : W, sh = b[7] & 2 ? (int)b[9] : H;
    const uint32_t *rr = (const uint32_t *)(uintptr_t)b[11];
    const uint8_t *base;
    CHECK(h >= 0 && h < 64 && g3.imp[h].live, "present of handle %u", b[1]);
    if (h < 0 || h >= 64 || !g3.imp[h].live) return;
    base = (const uint8_t *)(uintptr_t)g3.imp[h].addr;
    g3.last_flags = b[7]; g3.last_pitch = b[4]; g3.last_pitch2 = b[14]; g3.last_p1 = b[16]; g3.last_p2 = b[17]; g3.last_fmt = b[2];
    g3.last_sw = (uint32_t)sw; g3.last_sh = (uint32_t)sh; g3.last_n = b[10];
    CHECK(b[2] == 0x32315559u && b[16] + b[14] * (uint32_t)((H + 1) / 2) <= g3.imp[h].size && b[17] + b[14] * (uint32_t)((H + 1) / 2) <= g3.imp[h].size,
          "present: format &%X, planes beyond the import", b[2]);
    for (uint32_t k = 0; k < b[10]; k++, rr += 6)
        for (int y = 0; y < (int)rr[3]; y++)
            for (int x = 0; x < (int)rr[2]; x++) {
                uint8_t *o = vdu.base + (size_t)(rr[1] + (uint32_t)y) * (size_t)vdu.stride + (size_t)(rr[0] + (uint32_t)x) * 4;
                for (int c = 0; c < 3; c++)
                    o[c] = (uint8_t)(nref(base, base + b[16], base + b[17], (int)b[4], (int)b[14], W, H, sw, sh, (int)rr[4] + x, (int)rr[5] + y,
                                         (b[7] & 64) != 0, (b[7] & 128) != 0, c) + 0.5);
                o[3] = 0;
            }
}

_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r)
{
    static _kernel_oserror err = { 1, "fake error" };
    uint32_t *b = (uint32_t *)(uintptr_t)r->r[1];
    if (n >= 0x5AF80 && n <= 0x5AF9F) return fake_r3d(n, r);
    switch (n) {
    case 0x400D1: return NULL;                /* (Wimp_ForceRedraw: HWVTest -P at its end) */
    case 0x31: {                              /* OS_ReadVduVariables: the fake screen */
        const int *in = (const int *)(uintptr_t)r->r[0];
        int *out = (int *)(uintptr_t)r->r[1];
        for (; *in != -1; in++, out++)
            *out = *in == 0 ? vdu.modeflags : *in == 6 ? vdu.stride : *in == 9 ? vdu.log2bpp : *in == 11 ? vdu.w - 1 : *in == 12 ? vdu.h - 1
                 : *in == 148 ? (int)(uint32_t)(uintptr_t)vdu.base : -1;
        return NULL;
    }
    case 0x39:                                /* OS_SWINumberFromString: MWC (level 9) is loaded here */
        if (!strcmp((const char *)(uintptr_t)r->r[1], "MWC_CurrentCore")) { r->r[0] = MWC_CURRENTCORE; return NULL; }
        return &err;
    case MWC_CURRENTCORE: mwc_asks++; r->r[0] = mwc_worker ? 2 : 0; return NULL;
    case 0x42: if (stop_advances) ip_advance(); vpu_step(); r->r[0] = (long)(now++); return NULL;
    case 0x7A: return &err;                   /* (no HAL counter: centiseconds) */
    case 0x24:                                /* OS_SetVarVal */
        if (r->r[2] < 0) unsetenv((const char *)(uintptr_t)r->r[0]);
        else setenv((const char *)(uintptr_t)r->r[0], (const char *)(uintptr_t)r->r[1], 1);
        return NULL;
    case 0x400F2: CHECK(r->r[0] == 5, "Wimp_ReadSysInfo %ld", r->r[0]); r->r[0] = (long)task_me; return NULL;
    case 0x42681: {                           /* TaskManager_EnumerateTasks: three an answer */
        uint32_t *o = b;
        long i = r->r[0];
        for (int k = 0; k < 3 && i < 8 && tasks_there[i]; k++, i++, o += 4) o[0] = tasks_there[i];
        r->r[1] = (long)(uintptr_t)o;
        r->r[0] = i < 8 && tasks_there[i] ? i : -1;
        return NULL;
    }
    case 0x1E:
        if (r->r[0] == 18) {                 /* no VCHIQ (not a Pi) nor NativeSupport (not RISC OS on Linux), unless asked */
            const char *nm = (const char *)(uintptr_t)r->r[1];
            if (!modws && use_irq && !strcmp(nm, IPUM_NAME)) { r->r[4] = (long)(uintptr_t)&vbase; return NULL; }
            if (modws && !strcmp(nm, IPUM_NAME)) { r->r[4] = (long)(uintptr_t)modws; return NULL; }
            return (m.pi && !strcmp(nm, "VCHIQ")) || (m.rol && !strcmp(nm, "NativeSupport")) ? NULL : &err;
        }
        if (r->r[0] == 6) { CHECK(!stub_live, "a second handler"); stub_live = 1; r->r[2] = (long)STUB; return NULL; }
        if (r->r[0] == 7 && (uint32_t)r->r[2] == DEAD_STUB) { CHECK(dead_stub, "the dead one's handler freed twice"); dead_stub = 0; return NULL; }
        if (r->r[0] == 7) { CHECK((uint32_t)r->r[2] == STUB, "another's handler freed"); CHECK(stub_live, "handler freed twice"); stub_live = 0; return NULL; }
        break;
    case 0x6E: return NULL;
    case 0x29: {                              /* OS_FSControl 37: Choices: read through, the rest as given */
        const char *nm = (const char *)(uintptr_t)r->r[1];
        CHECK(r->r[0] == 37, "OS_FSControl %ld", r->r[0]);
        if (!strncmp(nm, "Choices:", 8)) { if (!m.choices_fw) return &err; nm = m.choices_fw; }
        snprintf((char *)(uintptr_t)r->r[2], (size_t)r->r[5], "%s", nm);
        r->r[5] = (long)(r->r[5] - (long)strlen(nm) - 1);
        return NULL;
    }
    case 0x6B:                                /* OS_MMUControl 2: the ARMop */
        if (m.no_armop) return &err;
        CHECK(r->r[0] == (2 | 21 << 8), "OS_MMUControl &%lX", r->r[0]);
        r->r[0] = 0x7100;
        return NULL;
    case 0x51: r->r[0] = 4096; r->r[1] = 0x100000; return NULL;      /* OS_ReadMemMapInfo */
    case 0x68:
        if (r->r[0] == 13) { r->r[3] = (long)((uint32_t)r->r[1] + LOG); return NULL; }
        if ((r->r[0] & 0xff) == 12) { r->r[3] = (long)next_pn; next_pn += (uint32_t)r->r[1] >> 12; return NULL; }
        if (r->r[0] == 0x3100) {                 /* (0.20) page numbers to logical and physical: none in use but the pools' */
            for (long e = 0; e < r->r[2]; e++, b += 3) { b[1] = 0xFAFF8000u; b[2] = b[0] << 12; }
            return NULL;
        }
        if (r->r[0] == 0xA00) { if (b[1] != 0x8000) return &err; b[0] = 0x100; return NULL; }
        if (r->r[0] == 0x2200) {                 /* (a list of r2 pages: (page, logical, physical) each) */
            for (long e = 0; e < (r->r[2] ? r->r[2] : 1); e++, b += 3) {
                int found = 0;
                if (b[1] == 0x8000) { b[2] = 0x100000; continue; }
                for (int i = 0; i < nblk && !found; i++)
                    if (blks[i].live && b[1] >= (uint32_t)(uintptr_t)blks[i].p && b[1] < (uint32_t)(uintptr_t)blks[i].p + blks[i].size) {
                        b[2] = blks[i].phys + (b[1] - (uint32_t)(uintptr_t)blks[i].p);
                        found = 1;
                    }
                if (!found) return &err;
            }
            return NULL;
        }
        break;
    case 0x66: {
        uint32_t *l = (uint32_t *)(uintptr_t)r->r[2];
        int k = (int)r->r[1] - 100;
        if (r->r[0] == 0) {
            CHECK(stub_live && (uint32_t)r->r[6] == STUB, "a pool without the handler");
            if (nblk >= 64) return &err;
            blks[nblk].size = (uint32_t)r->r[9] << 12;
            blks[nblk].p = aligned_alloc(4096, blks[nblk].size);
            memset(blks[nblk].p, 0, blks[nblk].size);
            blks[nblk].phys = 0; blks[nblk].handler = STUB;
            blks[nblk].live = 1; blks[nblk].cached = 0; blks[nblk].dev = NULL;
            r->r[1] = 100 + nblk; r->r[3] = (long)(uintptr_t)blks[nblk].p;
            nblk++; pools_made++;
            return NULL;
        }
        if (r->r[0] == 3) {                     /* the next area */
            int i = (int)r->r[1] == -1 ? 0 : k + 1;
            CHECK((int)r->r[1] == -1 || (k >= 0 && k < nblk && blks[k].live), "enumerating from an area that's gone");
            while (i < nblk && !blks[i].live) i++;
            r->r[1] = i < nblk ? 100 + i : -1;
            return NULL;
        }
        if (k < 0 || k >= nblk || !blks[k].live) { CHECK(0, "OS_DynamicArea %d, area %d", (int)r->r[0], (int)r->r[1]); return &err; }
        if (r->r[0] == 2) { r->r[2] = (long)blks[k].size; r->r[4] = (long)(blks[k].handler ? 1u << 20 | 1u << 8 : 0); r->r[6] = (long)blks[k].handler; return NULL; }
        if (r->r[0] == 1 && k == area_stuck) return &err;
        if (r->r[0] == 21) { if (l[1] != 0xFFFFFFFFu) blks[k].phys = l[1] << 12; return NULL; }
        if (r->r[0] == 22) {
            if (l[1] != 0xFFFFFFFFu) {
                for (int j = 0; j < (int)r->r[3]; j++) CHECK(l[3 * j + 2] == (1u << 15 | 1u << 5) || l[3 * j + 2] == (1u << 15), "mapping flags");
                if (l[2] == (1u << 15)) {           /* cacheable: the memory behind the cache apart */
                    blks[k].cached = 1;
                    blks[k].dev = malloc(blks[k].size);
                    memcpy(blks[k].dev, blks[k].p, blks[k].size);
                }
            }
            return NULL;
        }
        if (r->r[0] == 1) { blks[k].live = 0; free(blks[k].p); free(blks[k].dev); blks[k].dev = NULL; return NULL; }
        break;
    }
    }
    CHECK(0, "SWI &%X (R0 %ld)", n, r->r[0]);
    return &err;
}

static void reset_machine(void)
{
    hwvideo_close_all();                      /* (hwvideo 0.4: what the last test's decoder kept given back first) */
    for (int i = 0; i < nblk; i++) if (blks[i].live) { free(blks[i].p); free(blks[i].dev); blks[i].live = 0; }
    nblk = 0;
    memset(&m, 0, sizeof m);
    m.digprog = 0x00630005; m.ccgr6 = 0xffffffff; m.pmu_core = 0x16u << 9;
    m.w = 64; m.h = 48; m.need = 4; m.delay = 2;
    m.busy_delay = 3;                         /* (every command takes three looks at the busy flag) */
    next_pn = 0x30000;
    ip_reset();
    setenv("ReelHWAccel$CODAFirmware", "/tmp/coda_test_fw", 1);
    setenv("ReelHWAccel$CODACached", "1", 1);   /* (cached frames, the cache model's way, unless a test says not) */
    irq_pend = in_irq = irq_lost = irqs_given = busy_after = ticks_too = 0;
    busy_tail = 3;
    if (use_irq) {
        unsetenv("ReelHWAccel$CODACached");   /* (cached buffers need the program before each run) */
        memset(&vbase, 0, sizeof vbase); memset(&vws, 0, sizeof vws);
        vbase.magic = IPUM_MAGIC; vbase.version = IPUM_VERSION; vbase.vpu_magic = VPUM_MAGIC; vbase.vpu = (uint32_t)(uintptr_t)&vws;
        vws.magic = VPUM_MAGIC; vws.version = VPUM_VERSION; vws.ready = 1;
    }
}

/* ---- streams: access units as Annex B; the first of each GOP with an SPS and PPS ---- */
static uint8_t au[2048];
static int nonref_every;   /* (0.5) every n'th picture (not a GOP's first) non-reference (nal_ref_idc 0), or 0 */
static size_t make_au(int k, int gop)
{
    static const uint8_t ps[] = { 0, 0, 0, 1, 0x67, 0x64, 0, 0x28, 0xac, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80 };
    size_t n = 0, fill = 60 + (size_t)(k * 37) % 400;
    if (k % gop == 0) { memcpy(au, ps, sizeof ps); n = sizeof ps; }
    au[n++] = 0; au[n++] = 0; au[n++] = 0; au[n++] = 1;
    au[n++] = k % gop == 0 ? 0x65 : nonref_every && k % nonref_every == nonref_every - 1 ? 0x01 : 0x41;
    au[n++] = (uint8_t)(0x80 | (k % 100 + 1));   /* (first_mb_in_slice 0, as a real slice; and the picture's number, for the fake to draw) */
    for (size_t i = 0; i < fill; i++) au[n++] = (uint8_t)(0x80 | (i & 0x7f));
    return n;
}

static int pic_right(hwvideo_frame *f, int pic)
{
    int left = (int)(m.crop_lr >> 10 & 0x3ff), top = (int)(m.crop_tb >> 10 & 0x3ff);
    hwvideo_frame_info in;
    const uint8_t *pl[3];
    int st[3];
    hwvideo_frame_info_get(f, &in);
    if (hwvideo_frame_planes(f, pl, st) != HWVIDEO_OK) return 0;
    pic %= 100;
    for (int y = 0; y < in.height; y++) for (int x = 0; x < in.width; x++) if (pl[0][y * st[0] + x] != pix(pic, 0, x + left, y + top)) return 0;
    for (int p = 1; p < 3; p++)
        for (int y = 0; y < (in.height + 1) / 2; y++) for (int x = 0; x < (in.width + 1) / 2; x++)
            if (pl[p][y * st[p] + x] != pix(pic, p, x + left / 2, y + top / 2)) return 0;
    return 1;
}

static int got[1024], ngot, wrong;
static int take(hwvideo *d, int keep)
{
    hwvideo_frame *f;
    int r;
    while ((r = hwvideo_receive(d, &f)) == HWVIDEO_OK) {
        hwvideo_frame_info in;
        int k;
        hwvideo_frame_info_get(f, &in);
        k = (int)(in.pts / 1000);
        if (!pic_right(f, k) || in.width != (int)(((m.w + 15) & ~15u) - (m.crop_lr & 0x3ff) - (m.crop_lr >> 10 & 0x3ff)) ||
            in.height != (int)(((m.h + 15) & ~15u) - (m.crop_tb & 0x3ff) - (m.crop_tb >> 10 & 0x3ff))) wrong++;
        if (ngot < 1024) got[ngot++] = k;
        if (!keep) hwvideo_frame_release(f);
    }
    return r;
}

/* sends pictures from..to-1 (pts k*1000), taking frames as they come;
   then the end and everything to EOF if asked */
static int feed(hwvideo *d, int from, int to, int eos, int gop)
{
    int k = from, r = HWVIDEO_OK, spins = 0;
    while (k < to && spins++ < 100000) {
        size_t n = make_au(k, gop);
        r = hwvideo_send(d, au, n, (int64_t)k * 1000, k, k % gop == 0 ? HWVIDEO_KEYFRAME : 0);
        if (r == HWVIDEO_OK) k++;
        else if (r != HWVIDEO_AGAIN) return r;
        if ((r = take(d, 0)) < 0) return r;
    }
    if (!eos) return HWVIDEO_OK;
    if ((r = hwvideo_send_eos(d)) != HWVIDEO_OK) return r;
    while ((r = take(d, 0)) == HWVIDEO_AGAIN && spins++ < 100000) {}
    return r;
}

#ifndef CATCH_UP_CALLS
#define CATCH_UP_CALLS 20   /* (68 without catching up; 15 with, the fake's clock moving a centisecond a look) */
#endif
static int seq_is(int from, int n) { if (ngot != n) return 0; for (int i = 0; i < n; i++) if (got[i] != from + i) return 0; return 1; }

static hwvideo *open_coda(void)
{
    hwvideo_config c;
    hwvideo *d = NULL;
    int r;
    hwvideo_config_init(&c);
    c.codec = HWVIDEO_H264; c.width = (int)m.w; c.height = (int)m.h;
    r = hwvideo_open(&d, &c);
    CHECK(r == HWVIDEO_OK && d, "open: %d %s", r, hwvideo_open_error());
    return d;
}

static void cleaned(const char *what)
{
    hwvideo_close_all();                      /* (hwvideo 0.4: the firmware left running and the memory kept, given back) */
    CHECK(!m.early_reads && !m.overlaps && (use_irq || m.no_armop || m.ccis > 0), "%s: %d results read before the run ended, %d commands over another, %d cache operations",
          what, m.early_reads, m.overlaps, m.ccis);
    CHECK(live() == 0 && !stub_live && !m.running && m.ccgr6 == 0xffffffff && m.gdi_stops >= 1 && m.gdi_stops == m.starts,
          "%s: %d pools left, handler %d, running %d, %d memory-interface stops for %d starts", what, live(), stub_live, m.running,
          m.gdi_stops, m.starts);
}

/* ---- (0.17) streams whose size changes ---- */
static uint8_t bw[64];
static int bwn;
static void put(uint32_t v, int n) { while (n--) { if (v >> n & 1) bw[bwn / 8] |= (uint8_t)(0x80 >> bwn % 8); bwn++; } }
static void put_ue(uint32_t v) { int n = 0; while ((v + 1) >> (n + 1)) n++; put(0, n); put(v + 1, n + 1); }

/* a real SPS (High, level 3.1, refs reference frames; vui: only its VUI flag differs), as sz[i] */
static void size_is(int i, uint32_t w, uint32_t h, int refs, int vui)
{
    uint32_t h16 = (h + 15) & ~15u;
    memset(bw, 0, sizeof bw); bwn = 0;
    put(0x67, 8); put(100, 8); put(0, 8); put(31, 8);
    put_ue(0); put_ue(1); put_ue(0); put_ue(0); put(0, 1);
    put(1, 1);                                /* scaling lists: the first there (all 8s, then the default), the rest not */
    put(1, 1); for (int k = 0; k < 16; k++) put_ue(0);
    put(1, 1); put_ue(16);                    /* (se -8: the default list) */
    put(0, 6);
    put_ue(0);
    put_ue(1); put(0, 1); put_ue(0); put_ue(0); put_ue(1); put_ue((1u << 30) - 1 + (uint32_t)vui);   /* (30 zero bits: escaped; the
                                                 order count offset, no part of the frames, differs with the VUI) */
    put_ue((uint32_t)refs); put(0, 1);
    put_ue((w + 15) / 16 - 1); put_ue(h16 / 16 - 1);
    put(1, 1); put(1, 1);
    put(h16 != h, 1); if (h16 != h) { put_ue(0); put_ue(0); put_ue(0); put_ue((h16 - h) / 2); }
    put((uint32_t)vui, 1); if (vui) put(0, 9);
    put(1, 1);
    m.sz[i].n = 0;                            /* (with emulation prevention, as in a stream) */
    for (int k = 0, z = 0; k < (bwn + 7) / 8; k++) {
        if (z == 2 && bw[k] <= 3) { m.sz[i].sps[m.sz[i].n++] = 3; z = 0; }
        m.sz[i].sps[m.sz[i].n++] = bw[k];
        z = bw[k] ? 0 : z + 1;
    }
    m.sz[i].w = w; m.sz[i].h = h; m.sz[i].tb = h16 - h;
    if (i >= m.nsz) m.nsz = i + 1;
}

/* pictures from..to-1 in sz[z], a GOP of their own; everything taken as it comes. Each picture is checked, and its size */
static hwvideo_frame *one_frame(hwvideo *d);
static int bad_size, z_first, z_then;   /* (pictures before 12 are z_first's size, the rest z_then's) */
static int take_size(hwvideo *d, hwvideo_frame **keep, int *nkeep)
{
    hwvideo_frame *f;
    int r;
    while ((r = hwvideo_receive(d, &f)) == HWVIDEO_OK) {
        hwvideo_frame_info in;
        int k, z;
        hwvideo_frame_info_get(f, &in);
        k = (int)(in.pts / 1000); z = k < 12 ? z_first : z_then;
        if (!pic_right(f, k)) wrong++;
        if (in.width != (int)m.sz[z].w || in.height != (int)m.sz[z].h) bad_size++;
        if (ngot < 1024) got[ngot++] = k;
        if (keep && *nkeep > 0) keep[--*nkeep] = f; else hwvideo_frame_release(f);
    }
    return r;
}
static int feed_size(hwvideo *d, int from, int to, int z, hwvideo_frame **keep, int nkeep)
{
    int k = from, spins = 0, r;
    while (k < to && spins++ < 100000) {
        static uint8_t b[4096];
        size_t n = 0, a = make_au(k - from, 1000);
        if (k == from) {
            memcpy(b, "\0\0\0\1", 4); memcpy(b + 4, m.sz[z].sps, (size_t)m.sz[z].n); n = 4 + (size_t)m.sz[z].n;
            memcpy(b + n, au + 9, a - 9); n += a - 9;   /* (make_au's PPS and slice) */
        } else { memcpy(b, au, a); n = a; }
        for (size_t i = 0; i + 5 < n; i++)    /* (numbered on from the pictures before) */
            if (!b[i] && !b[i + 1] && b[i + 2] == 1 && (b[i + 3] == 0x65 || b[i + 3] == 0x41)) b[i + 4] = (uint8_t)(0x80 | (k % 100 + 1));
        r = hwvideo_send(d, b, n, (int64_t)k * 1000, k, k == from ? HWVIDEO_KEYFRAME : 0);
        if (r == HWVIDEO_OK) k++;
        else if (r != HWVIDEO_AGAIN) return r;
        r = take_size(d, keep, &nkeep);
        if (r < 0) return r;
    }
    return HWVIDEO_OK;
}

static void size_change_tests(void)
{
    for (int way = 0; way < 6; way++) {       /* up, down, up with frames held, up while runs wait for stream, up skipping, slowly */
        int a = way == 1 ? 1 : 0, r;
        hwvideo_frame *held[3] = { NULL, NULL, NULL };
        hwvideo *d;
        reset_machine();
        size_is(0, 64, 40, 2, 0);
        size_is(1, 160, 90, 3, 0);
        m.w = m.sz[a].w; m.h = m.sz[a].h;     /* (opened at the first's size) */
        if (way == 3) m.stream_wait = 1;
        if (way == 5) m.busy_delay = 40;
        d = open_coda();
        if (!d) continue;
        ngot = wrong = bad_size = 0; z_first = a; z_then = !a;
        r = feed_size(d, 0, 12, a, held, way == 2 ? 3 : 0);
        CHECK(r == HWVIDEO_OK, "size change %d, first part: %d %s", way, r, hwvideo_error(d));
        if (way == 4) hwvideo_skip(d, HWVIDEO_SKIP_NONREF);
        r = feed_size(d, 12, 30, !a, NULL, 0);
        CHECK(r == HWVIDEO_OK, "size change %d, second part: %d %s", way, r, hwvideo_error(d));
        r = feed_size(d, 30, 40, !a, NULL, 0);   /* (the same SPS again: nothing started again) */
        CHECK(r == HWVIDEO_OK, "size change %d, third part: %d %s", way, r, hwvideo_error(d));
        if (hwvideo_send_eos(d) == HWVIDEO_OK) for (int i = 0; i < 20000 && (r = take_size(d, NULL, NULL)) == HWVIDEO_AGAIN; i++) {}
        CHECK(!m.wrong_size && r == HWVIDEO_EOF && seq_is(0, 40) && !wrong && !bad_size && m.seq_inits == 2 && m.seq_ends == 1 && !m.refused && !m.hung,
              "size change %d: %d pictures decoded into frames of another size; %d, %d pictures, %d wrong, %d the wrong size, %d SEQ_INITs, "
              "%d SEQ_ENDs %s", way, m.wrong_size, r, ngot, wrong, bad_size, m.seq_inits, m.seq_ends, m.why);
        for (int i = 0; i < 3; i++) if (held[i]) {
            m.crop_tb = 8;
            CHECK(pic_right(held[i], 2 - i), "size change: held frame %d still right", 2 - i);
            hwvideo_frame_release(held[i]);
        }
        hwvideo_close(d);
        cleaned("size change");
    }
    {   /* the size the same: other references start again (more frames may be needed); only the VUI doesn't */
        hwvideo *d;
        for (int vui = 0; vui < 2; vui++) {
            reset_machine();
            size_is(0, 64, 40, 2, 0);
            size_is(1, 64, 40, vui ? 2 : 4, vui);
            m.w = 64; m.h = 40;
            if (!(d = open_coda())) continue;
            ngot = wrong = bad_size = 0; z_first = 0; z_then = 1;
            CHECK(feed_size(d, 0, 12, 0, NULL, 0) == HWVIDEO_OK && feed_size(d, 12, 30, 1, NULL, 0) == HWVIDEO_OK, "SPS change: %s", hwvideo_error(d));
            CHECK(!wrong && m.seq_inits == (vui ? 1 : 2), "SPS change, %s: %d SEQ_INITs, %d wrong", vui ? "only the VUI" : "more references", m.seq_inits, wrong);
            hwvideo_close(d);
            cleaned("SPS change");
        }
        /* a seek while the pictures before a change are still coming; then too big a change */
        reset_machine();
        size_is(0, 64, 40, 2, 0);
        size_is(1, 160, 90, 3, 0);
        size_is(2, 2048, 90, 3, 0);
        m.w = 64; m.h = 40;
        if ((d = open_coda())) {
            static uint8_t b[4096];
            int r;
            ngot = wrong = bad_size = 0; z_first = 0; z_then = 1;
            feed_size(d, 0, 12, 0, NULL, 0);
            memcpy(b, "\0\0\0\1", 4); memcpy(b + 4, m.sz[1].sps, (size_t)m.sz[1].n);
            CHECK(hwvideo_send(d, b, 4 + (size_t)m.sz[1].n, 0, 0, 1) == HWVIDEO_AGAIN && hwvideo_send_eos(d) == HWVIDEO_AGAIN, "refused until the change is made");
            hwvideo_flush(d);
            ngot = 0; z_first = 1;
            r = feed_size(d, 0, 12, 1, NULL, 0);
            for (int i = 0; i < 300 && r == HWVIDEO_OK; i++) if (take_size(d, NULL, NULL) < 0) r = HWVIDEO_ERROR;
            CHECK(r == HWVIDEO_OK && !wrong && !bad_size && !m.wrong_size && ngot > 4, "a seek in the middle of a change: %d, %d wrong", ngot, wrong);
            CHECK(feed_size(d, 12, 20, 2, NULL, 0) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_error(d), "2048"), "changed to 2048 wide: %s", hwvideo_error(d));
            hwvideo_close(d);
            cleaned("a seek in a change");
        }
    }
}

/* ---- (0.18) runs started by the VPU's interrupt; a program that died with the VPU; closes from a worker ---- */
static int logs_after, log_gone;
static char lastlog[8][256];
static int nlastlog;
static void log_check(void *h, const char *t)
{
    CHECK(h == &log_gone, "log handle");
    if (log_gone) { logs_after++; return; }
    snprintf(lastlog[nlastlog++ % 8], sizeof lastlog[0], "%s", t);
}
static int logged(const char *w) { for (int i = 0; i < 8; i++) if (strstr(lastlog[i], w)) return 1; return 0; }

static hwvideo *open_logged(void)
{
    hwvideo_config c;
    hwvideo *d = NULL;
    log_gone = logs_after = nlastlog = 0;
    memset(lastlog, 0, sizeof lastlog);
    hwvideo_config_init(&c);
    c.codec = HWVIDEO_H264; c.width = (int)m.w; c.height = (int)m.h; c.log = log_check; c.log_handle = &log_gone;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_OK, "open with a log: %s", hwvideo_open_error());
    return d;
}

static void irq_tests(void)
{
    hwvideo *d;
    hwvideo_frame *f;
    int r;
    if (use_irq) {
        /* the program away: the VPU goes on until it has no buffer (or no stream) left */
        for (int hold = 0; hold < 3; hold++) {
            int runs0, k = 0, n;
            reset_machine();
            if (!(d = open_logged())) return;
            ngot = wrong = 0;
            for (int i = 0; i < 40 && k < 40; i++) { if (hwvideo_send(d, au, make_au(k, 40), (int64_t)k * 1000, k, k == 0) == HWVIDEO_OK) k++; }
            while (hwvideo_receive(d, &f) == HWVIDEO_AGAIN && now < 2000000) {}
            runs0 = (int)(vws.outq_w - vws.outq_r);        /* (buffers it has) */
            hwvideo_skip(d, HWVIDEO_SKIP_NONREF);          /* (the runs it starts are to skip too, from now) */
            CHECK(vws.skip_bits == 2, "skipping, not told to the module: %u", (unsigned)vws.skip_bits);
            hwvideo_skip(d, HWVIDEO_SKIP_NONE);
            CHECK(!vws.skip_bits, "skipping off, not told to the module: %u", (unsigned)vws.skip_bits);
            n = m.pic_runs;
            for (int i = 0; i < 400; i++) vpu_step();      /* (no call to hwvideo) */
            n = m.pic_runs - n;
            CHECK(n >= runs0 && runs0 > 0 && !m.pending && vws.chained >= 4, "the program away: %d runs with %d buffers queued, %u started by the interrupt", n, runs0, (unsigned)vws.chained);
            if (hold == 1) { r = hwvideo_flush(d); ngot = 0; hwvideo_frame_release(f); CHECK(r == HWVIDEO_OK && !vws.active, "a flush then");
                             r = feed(d, 10, 30, 1, 10); CHECK(r == HWVIDEO_EOF && seq_is(10, 20) && !wrong, "after it: %d, %d frames, %d wrong", r, ngot, wrong); }
            else if (hold == 2) hwvideo_frame_release(f);   /* (closed with results not looked at) */
            else {
                CHECK(pic_right(f, 0), "the first picture"); hwvideo_frame_release(f);
                got[ngot++] = 0;
                r = take(d, 0);
                hwvideo_send_eos(d);
                for (int i = 0; i < 10000 && (r = take(d, 0)) == HWVIDEO_AGAIN; i++) {}
                CHECK(r == HWVIDEO_EOF && seq_is(0, 40) && !wrong && !vws.spurious, "all of them then: %d, %d pictures, %d wrong, %u interrupts not ours",
                      r, ngot, wrong, (unsigned)vws.spurious);
            }
            hwvideo_close(d);
            CHECK(!vws.active && !(R(0x170) & 8) && logged("started by its interrupt"), "after the close: active %u, enabled %u, \"%s\"",
                  (unsigned)vws.active, (unsigned)R(0x170), lastlog[(nlastlog + 7) % 8]);
            cleaned("the program away");
        }
        /* an interrupt that never comes: a second later it goes on without */
        reset_machine();
        irq_lost = 6;
        if ((d = open_logged())) {
            ngot = wrong = 0;
            r = feed(d, 0, 30, 1, 10);
            CHECK(r == HWVIDEO_EOF && seq_is(0, 30) && !wrong && logged("interrupt didn't come"), "a lost interrupt: %d, %d pictures, %d wrong", r, ngot, wrong);
            hwvideo_close(d);
            cleaned("a lost interrupt");
        }
        /* told not to */
        reset_machine();
        setenv("ReelHWAccel$CODAInterrupt", "0", 1);
        if ((d = open_logged())) {
            ngot = wrong = 0;
            r = feed(d, 0, 30, 1, 10);
            CHECK(r == HWVIDEO_EOF && seq_is(0, 30) && !wrong && !irqs_given && !vws.active, "without it: %d, %d pictures, %d interrupts", r, ngot, irqs_given);
            hwvideo_close(d);
            cleaned("CODAInterrupt 0");
        }
        unsetenv("ReelHWAccel$CODAInterrupt");
    }
    /* a program that died with the VPU running: taken over if its task has gone, and only then */
    for (int way = 0; way < 5; way++) {        /* (4: gone, and the new one told not to use the interrupt) */
        hwvideo_config c;
        reset_machine();
        if (way == 4) setenv("ReelHWAccel$CODAInterrupt", "0", 1);
        if (way != 3) setenv("ReelHWAccel$VPUOwner", way == 0 || way == 4 ? "00004560" : way == 1 ? "00004560" : "00000000", 1);
        else unsetenv("ReelHWAccel$VPUOwner");
        for (int i = 0; i < 8; i++) tasks_there[i] = 0;
        for (int i = 0; i < 6; i++) tasks_there[i] = i == 1 ? task_me : 0x7000u + (uint32_t)i;
        if (way == 1) tasks_there[4] = 0x4560u;     /* (still there) */
        m.running = 1; m.starts = 1; R(0x018) = 0x2a4;
        if (use_irq) { vws.active = 1; vws.running = 1; vws.vpu = 0x02040000u + LOG; vws.outq_w = 3; }
        hwvideo_config_init(&c);
        c.codec = HWVIDEO_H264; c.width = (int)m.w; c.height = (int)m.h;
        r = hwvideo_open(&d, &c);
        if (way == 0 || way == 4) {
            CHECK(!vws.active && !vws.running, "taken over: the module still has the dead program's run (%d)", way);
            CHECK(r == HWVIDEO_OK && m.gdi_stops == 1 && getenv("ReelHWAccel$VPUOwner") && !strncmp(getenv("ReelHWAccel$VPUOwner"), "00001230 ", 9),
                  "the owner gone: %d %s, owner %s", r, hwvideo_open_error(), getenv("ReelHWAccel$VPUOwner"));
            ngot = wrong = 0;
            if (r == HWVIDEO_OK) {
                r = feed(d, 0, 20, 1, 10);
                CHECK(r == HWVIDEO_EOF && seq_is(0, 20) && !wrong, "taken over: %d, %d pictures", r, ngot);
                hwvideo_close(d);
                cleaned("taken over");
                CHECK(!getenv("ReelHWAccel$VPUOwner"), "the owner's variable left");
            }
        } else {
            CHECK(r == HWVIDEO_UNSUPPORTED && strstr(hwvideo_open_error(), "already running") && !m.gdi_stops && m.running,
                  "the owner %s: %d %s", way == 1 ? "there" : "not known", r, hwvideo_open_error());
            m.running = 0; R(0x018) = 0;
        }
        unsetenv("ReelHWAccel$VPUOwner");
        unsetenv("ReelHWAccel$CODAInterrupt");
    }
    for (int i = 0; i < 8; i++) tasks_there[i] = 0;
    tasks_there[0] = task_me;
    /* (0.19) and its memory freed, only its own, only when the VPU has stopped: 0 so; 1 the VPU's reset doesn't finish;
       2 an area that won't go (its handler stays); 3 an 0.18 program's (it didn't say); 4 the owner still there */
    for (int way = 0; way < 5; way++) {
        hwvideo_config c;
        int mine = 0, others = 0, first;
        reset_machine();
        setenv("ReelHWAccel$VPUOwner", way == 3 ? "00004560" : "00004560 00007770", 1);
        for (int i = 0; i < 8; i++) tasks_there[i] = 0;
        tasks_there[0] = task_me;
        if (way == 4) tasks_there[1] = 0x4560u;
        first = nblk;
        for (int i = 0; i < 9; i++) {             /* (another live program's among them, and an ordinary area) */
            blks[nblk].size = 8192; blks[nblk].p = aligned_alloc(4096, 8192); blks[nblk].phys = 0x70000000u + (uint32_t)i * 8192;
            blks[nblk].live = 1; blks[nblk].cached = 0; blks[nblk].dev = NULL;
            blks[nblk++].handler = i == 2 || i == 8 ? LIVE_STUB : i == 5 ? 0 : DEAD_STUB;
        }
        dead_stub = 1;
        src_stuck = way == 1;
        area_stuck = way == 2 ? first + 3 : -1;
        m.running = 1; m.starts = 1; R(0x018) = 0x2a4;
        hwvideo_config_init(&c);
        c.codec = HWVIDEO_H264; c.width = (int)m.w; c.height = (int)m.h;
        c.log = log_check; c.log_handle = &log_gone; log_gone = nlastlog = 0; memset(lastlog, 0, sizeof lastlog);
        r = hwvideo_open(&d, &c);
        for (int i = first; i < first + 9; i++) if (blks[i].live) { if (blks[i].handler == DEAD_STUB) mine++; else others++; }
        CHECK(others == 3, "%d: others' memory freed (%d of 3 left)", way, others);
        CHECK(mine == (way == 0 ? 0 : way == 2 ? 1 : 6) && dead_stub == (way != 0), "%d: %d of the dead program's 6 areas left, its handler %s (open %d)", way, mine,
              dead_stub ? "there" : "freed", r);
        CHECK(way == 4 ? r == HWVIDEO_UNSUPPORTED : way == 1 || r == HWVIDEO_OK, "%d: the open %d %s", way, r, hwvideo_open_error());
        CHECK(way || logged("6 of its buffers freed (48 KB)"), "freed, not said");
        src_stuck = 0; area_stuck = -1; dead_stub = 0;
        if (r == HWVIDEO_OK) {
            const char *v = getenv("ReelHWAccel$VPUOwner");
            CHECK(way || (v && strtoul(v + 8, NULL, 16) == STUB), "this program's own handler not named: %s", v ? v : "(unset)");
            hwvideo_close(d);
        }
        hwvideo_close_all();
        for (int i = first; i < first + 9; i++) if (blks[i].live) { free(blks[i].p); blks[i].live = 0; }
        CHECK(!live() && !stub_live, "%d: %d areas of our own left", way, live());
        m.running = 0; R(0x018) = 0;
        unsetenv("ReelHWAccel$VPUOwner");
    }
    /* closed on a worker, and the program's log handle freed: nothing logged through it when core 0 closes it; the same
       for one closed with a picture held, released later; and for one still open at exit (close_all) */
    for (int way = 0; way < 3; way++) {
        reset_machine();
        if (!(d = open_logged())) return;
        f = one_frame(d);
        if (way == 0) { hwvideo_frame_release(f); mwc_worker = 1; hwvideo_close(d); mwc_worker = 0; log_gone = 1; }
        else if (way == 1) { hwvideo_close(d); log_gone = 1; hwvideo_frame_release(f); }
        else { hwvideo_frame_release(f); log_gone = 1; }
        hwvideo_close_all();
        CHECK(!logs_after && m.seq_ends == 1, "closed %d: %d lines logged through a handle that had gone, %d SEQ_ENDs", way, logs_after, m.seq_ends);
        cleaned("closed, the log gone");
    }
}

/* ---- (hwvideo 0.7) frames to RGB on the fake IPU2 ---- */

/* a "screen": contiguous memory at a physical address of its own */
static uint8_t *screen_make(uint32_t size, uint32_t phys)
{
    blks[nblk].p = aligned_alloc(4096, (size + 4095) & ~4095u);
    blks[nblk].size = (size + 4095) & ~4095u;
    blks[nblk].phys = phys; blks[nblk].live = 1; blks[nblk].cached = 0; blks[nblk].dev = NULL;
    memset(blks[nblk].p, 0x55, blks[nblk].size);
    return blks[nblk++].p;
}
static void screen_free(uint8_t *p) { for (int i = 0; i < nblk; i++) if (blks[i].live && blks[i].p == p) { blks[i].live = 0; free(p); } }

static hwvideo_frame *one_frame(hwvideo *d)
{
    hwvideo_frame *f = NULL;
    for (int k = 0, spins = 0; !f && spins < 100000; spins++) {
        if (k < 8) { size_t n = make_au(k, 8); if (hwvideo_send(d, au, n, (int64_t)k * 1000, k, k ? 0 : HWVIDEO_KEYFRAME) == HWVIDEO_OK) k++; }
        if (hwvideo_receive(d, &f) != HWVIDEO_OK) f = NULL;
    }
    return f;
}

static int rgb_done(int *polls)
{
    int r;
    *polls = 0;
    while ((r = hwvideo_rgb_poll()) == 0 && ++*polls < 100000) ip_advance();
    return r;
}

/* the result against floating point: the matrix (Y video or full range), bilinear across the whole picture */
static double rgb_check(hwvideo_frame *f, const uint8_t *scr, int stride, int ow, int oh, int bt709, int full, int *worst)
{
    hwvideo_frame_info in;
    hwvideo_frame_info_get(f, &in);
    int iw = in.width, ih = in.height, cw = (iw + 1) / 2;
    uint8_t *pl[3] = { malloc((size_t)iw * ih), malloc((size_t)cw * ((ih + 1) / 2)), malloc((size_t)cw * ((ih + 1) / 2)) };
    int st[3] = { iw, cw, cw };
    double kr = bt709 ? 1.5748 : 1.402, kgu = bt709 ? 0.187324 : 0.344136, kgv = bt709 ? 0.468124 : 0.714136, kb = bt709 ? 1.8556 : 1.772, sum = 0;
    hwvideo_frame_to_i420(f, pl, st);
    *worst = 0;
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            double sxp = ow > 1 ? (double)x * (iw - 1) / (ow - 1) : 0, syp = oh > 1 ? (double)y * (ih - 1) / (oh - 1) : 0, yuv[3];
            for (int p = 0; p < 3; p++) {
                double px = p ? sxp / 2 : sxp, py = p ? syp / 2 : syp;
                int w = p ? cw : iw, h = p ? (ih + 1) / 2 : ih, x0 = (int)px, y0 = (int)py, x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
                double fx = px - x0, fy = py - y0;
                yuv[p] = (pl[p][y0 * st[p] + x0] * (1 - fx) + pl[p][y0 * st[p] + x1] * fx) * (1 - fy) + (pl[p][y1 * st[p] + x0] * (1 - fx) + pl[p][y1 * st[p] + x1] * fx) * fy;
            }
            {
                double Y = full ? yuv[0] : (yuv[0] - 16) * 255 / 219, s = full ? 1.0 : 255.0 / 224, U = (yuv[1] - 128) * s, V = (yuv[2] - 128) * s, rgb[3];
                rgb[0] = Y + kr * V; rgb[1] = Y - kgu * U - kgv * V; rgb[2] = Y + kb * U;
                for (int c = 0; c < 3; c++) {
                    double e = rgb[c] < 0 ? 0 : rgb[c] > 255 ? 255 : rgb[c];
                    int d = (int)scr[y * stride + x * 4 + c] - (int)(e + 0.5);
                    if (d < 0) d = -d;
                    if (d > *worst) *worst = d;
                    sum += d;
                }
                if (scr[y * stride + x * 4 + 3] != 0) *worst = 999;   /* (T written 0) */
            }
        }
    for (int p = 0; p < 3; p++) free(pl[p]);
    return sum / (3.0 * ow * oh);
}

static void rgb_tests(void)
{
    static const struct { int ow, oh; unsigned flags; int tiles, full_starts; } cs[4] = {
        { 432, 240, 0, 1, 1 },                                         /* the frame's own size */
        { 1920, 1080, 0, 4, 4 },                                       /* 2 x 2 tiles */
        { 216, 120, HWVIDEO_RGB_BT709, 1, 1 },                         /* halved */
        { 1368, 768, HWVIDEO_RGB_FULL_RANGE | HWVIDEO_RGB_BT709, 2, 2 } /* uneven tiles */
    };
    hwvideo *d;
    hwvideo_frame *f;
    hwvideo_caps k;
    uint8_t *scr;
    int r, polls, worst;
    double mean;
    reset_machine(); m.w = 432; m.h = 240; m.smooth = 1;
    d = open_coda();
    hwvideo_get_caps(d, &k);
    CHECK(k.features & HWVIDEO_FEAT_RGB, "coda without HWVIDEO_FEAT_RGB");
    f = one_frame(d);
    CHECK(f != NULL, "no frame");
    if (!f) return;
    scr = screen_make(1920 * 1080 * 4, 0x50000000u);
    {   /* the tiles as Linux's ipu-image-convert makes them: 1920 to 1280 columns, seam at 912 / 608, steps "closest" but the last */
        ipu_span sp[IPU_MAX_TILES];
        uint32_t dn = 9;
        int n = ipu_plan(1920, 1280, 16, 2, 8, 8, 8, sp, &dn);
        CHECK(n == 2 && dn == 0 && sp[0].ix == 0 && sp[0].iw == 920 && sp[0].ox == 0 && sp[0].ow == 608 && sp[0].rsz == 12288 &&
              sp[1].ix == 912 && sp[1].iw == 1008 && sp[1].ox == 608 && sp[1].ow == 672 && sp[1].rsz == 12294,
              "1920 to 1280: %d tiles [%u+%u %u+%u %u] [%u+%u %u+%u %u]", n, sp[0].ix, sp[0].iw, sp[0].ox, sp[0].ow, sp[0].rsz, sp[1].ix, sp[1].iw,
              sp[1].ox, sp[1].ow, sp[1].rsz);
        n = ipu_plan(1920, 960, 16, 2, 8, 8, 8, sp, &dn);
        CHECK(n == 1 && dn == 1 && sp[0].iw == 1920 && sp[0].ow == 960 && sp[0].rsz == 8192, "1920 to 960: %d tiles, %u halvings", n, dn);
    }
    ip.wedged = 1;                             /* (hung by some program before: the first start resets it) */
    for (int i = 0; i < 4; i++) {
        int t0 = ip.tiles, s0 = ip.full_starts;
        memset(scr, 0x55, 1920 * 1080 * 4);
        r = hwvideo_frame_to_rgb_start(f, scr, cs[i].ow * 4, cs[i].ow, cs[i].oh, cs[i].flags);
        CHECK(r == HWVIDEO_OK, "%dx%d: start %d %s", cs[i].ow, cs[i].oh, r, hwvideo_rgb_error());
        if (r != HWVIDEO_OK) continue;
        CHECK(hwvideo_frame_to_rgb_start(f, scr, cs[i].ow * 4, cs[i].ow, cs[i].oh, 0) == HWVIDEO_AGAIN, "a second while one runs: not AGAIN");
        r = rgb_done(&polls);
        CHECK(r == 1 && polls >= 2, "%dx%d: poll %d after %d", cs[i].ow, cs[i].oh, r, polls);
        mean = rgb_check(f, scr, cs[i].ow * 4, cs[i].ow, cs[i].oh, (cs[i].flags & HWVIDEO_RGB_BT709) != 0, (cs[i].flags & HWVIDEO_RGB_FULL_RANGE) != 0, &worst);
        CHECK(worst <= 4 && mean < 1.0, "%dx%d: against floating point, worst %d, mean %.2f", cs[i].ow, cs[i].oh, worst, mean);
        CHECK(ip.tiles - t0 == cs[i].tiles && ip.full_starts - s0 == cs[i].full_starts, "%dx%d: %d tiles, %d set up (want %d, %d)", cs[i].ow,
              cs[i].oh, ip.tiles - t0, ip.full_starts - s0, cs[i].tiles, cs[i].full_starts);
        CHECK(CM(0x000) == 0 && IC(0x000) == 0 && (CM(0x8004) & ((1u << 11) | (1u << 22))) == 0, "%dx%d: IPU2 not given up", cs[i].ow, cs[i].oh);
    }
    /* refusals: software instead */
    {
        uint8_t *heap = malloc(432 * 240 * 4 + 64);
        CHECK(hwvideo_frame_to_rgb_start(f, heap, 432 * 4, 432, 240, 0) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_rgb_error(), "contiguous"),
              "memory not contiguous: %s", hwvideo_rgb_error());
        free(heap);
    }
    {   /* memory whose pages are all there but not one after another */
        uint8_t *two = aligned_alloc(4096, 432 * 240 * 4 + 4096);
        uint32_t half = (432 * 240 * 4 / 2 + 4095) & ~4095u;
        blks[nblk].p = two; blks[nblk].size = half; blks[nblk].phys = 0x60000000u; blks[nblk].live = 1; blks[nblk].cached = 0; blks[nblk].dev = NULL; nblk++;
        blks[nblk].p = two + half; blks[nblk].size = 432 * 240 * 4 + 4096 - half; blks[nblk].phys = 0x68000000u; blks[nblk].live = 1; blks[nblk].cached = 0;
        blks[nblk].dev = NULL; nblk++;
        CHECK(hwvideo_frame_to_rgb_start(f, two, 432 * 4, 432, 240, 0) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_rgb_error(), "contiguous"),
              "pages not one after another: %s", hwvideo_rgb_error());
        blks[nblk - 1].live = blks[nblk - 2].live = 0;
        free(two);
    }
    CHECK(hwvideo_frame_to_rgb_start(f, scr + 4, 432 * 4, 432, 240, 0) == HWVIDEO_UNSUPPORTED, "misaligned: started");
    CHECK(hwvideo_frame_to_rgb_start(f, scr, 432 * 4, 430, 240, 0) == HWVIDEO_UNSUPPORTED, "width 430: started");
    CHECK(hwvideo_frame_to_rgb_start(f, scr, 432 * 4, 96, 56, 0) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_rgb_error(), "4:1"), "more than 4:1 smaller: %s",
          hwvideo_rgb_error());
    CM(0x000) = 0x660;                                        /* (someone else's: the display's bits) */
    CHECK(hwvideo_frame_to_rgb_start(f, scr, 432 * 4, 432, 240, 0) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_rgb_error(), "in use") && CM(0x000) == 0x660,
          "IPU2 in use: %s", hwvideo_rgb_error());
    CM(0x000) = 0;
    ip.ccgr3 &= ~(3u << 6);
    CHECK(hwvideo_frame_to_rgb_start(f, scr, 432 * 4, 432, 240, 0) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_rgb_error(), "clock"), "IPU2's clock off: %s",
          hwvideo_rgb_error());
    ip.ccgr3 = 0xffffffffu;
    /* a tile that never ends: given up after a second, the error said */
    ip.hang = 1;
    CHECK(hwvideo_frame_to_rgb_start(f, scr, 432 * 4, 432, 240, 0) == HWVIDEO_OK, "hang: not started");
    r = rgb_done(&polls);
    CHECK(r == HWVIDEO_ERROR && strstr(hwvideo_rgb_error(), "stopped answering") && CM(0x000) == 0 && IC(0x000) == 0, "hang: %d %s", r, hwvideo_rgb_error());
    ip.hang = 0;
    CHECK(ip.resets == 2 && !ip.wedged, "hang: IPU2 not reset (%d resets)", ip.resets);
    CHECK(hwvideo_frame_to_rgb_start(f, scr, 432 * 4, 432, 240, 0) == HWVIDEO_OK && rgb_done(&polls) == 1, "after the hang: %s", hwvideo_rgb_error());
    /* (0.7.1) moved on by the decoder's own calls: a program waiting in hwvideo_receive (FFmpeg's receive_frame
       while the VPU's input is full) still gets every tile run; a hang seen there is said at its next poll */
    for (int hang = 0; hang < 2; hang++) {
        int t0 = ip.tiles, calls = 0;
        hwvideo_frame *g;
        CHECK(hwvideo_frame_to_rgb_start(f, scr, 1920 * 4, 1920, 1080, 0) == HWVIDEO_OK, "receive ticks: not started");
        ip.hang = hang;
        while (ipu_busy() && calls++ < 200000)
            if (hwvideo_receive(d, &g) == HWVIDEO_OK) hwvideo_frame_release(g);
        ip.hang = 0;
        r = hwvideo_rgb_poll();
        CHECK(hang ? r == HWVIDEO_ERROR && strstr(hwvideo_rgb_error(), "stopped answering") : r == 1 && ip.tiles - t0 == 4,
              "receive ticks%s: poll %d, %d tiles in %d receives", hang ? " (a hang)" : "", r, ip.tiles - t0, calls);
        CHECK(hwvideo_rgb_poll() == 1, "receive ticks%s: said twice", hang ? " (a hang)" : "");
    }
    /* stopped part way: the tile under way left to finish, so not hung; then started again */
    {
        int resets0 = ip.resets;
        CHECK(hwvideo_frame_to_rgb_start(f, scr, 1920 * 4, 1920, 1080, 0) == HWVIDEO_OK && hwvideo_rgb_poll() == 0, "stop: not started");
        hwvideo_rgb_stop();
        CHECK(CM(0x000) == 0 && IC(0x000) == 0 && hwvideo_rgb_poll() == 1 && !ip.wedged && ip.resets == resets0,
              "stop: IPU2 not given up, or hung (%d resets)", ip.resets - resets0);
    }
    CHECK(!ip.refused && !ip.wrong_order, "the fake IPU2: %d refused (%s), %d set while a tile ran", ip.refused, ip.why, ip.wrong_order);
    {   /* into hwvideo's own contiguous memory */
        uint32_t *mem = hwvideo_rgb_alloc(432 * 240 * 4);
        CHECK(mem && hwvideo_frame_to_rgb_start(f, mem, 432 * 4, 432, 240, 0) == HWVIDEO_OK && rgb_done(&polls) == 1, "hwvideo_rgb_alloc: %s", hwvideo_rgb_error());
        if (mem) {
            mean = rgb_check(f, (const uint8_t *)mem, 432 * 4, 432, 240, 0, 0, &worst);
            CHECK(worst <= 4, "hwvideo_rgb_alloc's memory: worst %d", worst);
        }
        hwvideo_rgb_free(mem);
    }
    {   /* (0.8) with the HWVideoIPU module: its interrupt starts the tiles (the program only looks at the module's
           state), the poll word set when one ends and cleared by the poll; the same pictures; a hang given up by its
           ticker (IPU2 reset after); a stop finished at the tile's end; not used when it says it isn't ready */
        static const struct { int ow, oh; int tiles; } mc[4] = { { 1920, 1080, 4 }, { 216, 120, 1 }, { 432, 240, 1 }, { 1368, 768, 2 } };
        /* (216x120 shrinks: the read ends after the write, so finishing at the write's end would stop the read part way) */
        volatile const uint32_t *pw;
        modws = calloc(1, sizeof *modws);
        modws->magic = IPUM_MAGIC; modws->version = IPUM_VERSION; modws->ready = 1;
        pw = hwvideo_rgb_pollword();
        CHECK(pw == &modws->pollword, "the module's poll word: %p", (void *)pw);
        for (int i = 0; i < 4; i++) {
            int t0 = ip.tiles, m0 = (int)modws->tiles_run, set_seen = 0, worst2;
            double mean2;
            memset(scr, 0x55, 1920 * 1080 * 4);
            CHECK(hwvideo_frame_to_rgb_start(f, scr, mc[i].ow * 4, mc[i].ow, mc[i].oh, 0) == HWVIDEO_OK, "module %dx%d: not started", mc[i].ow, mc[i].oh);
            CHECK(*pw == 0 && modws->state == IPUM_RUNNING, "module %dx%d: poll word %u, state %u at the start", mc[i].ow, mc[i].oh, *pw, modws->state);
            for (int n = 0; n < 100000 && !*pw; n++) ip_advance();    /* (nothing polled: the interrupts alone) */
            set_seen = *pw != 0;
            r = hwvideo_rgb_poll();
            mean2 = rgb_check(f, scr, mc[i].ow * 4, mc[i].ow, mc[i].oh, 0, 0, &worst2);
            CHECK(set_seen && r == 1 && *pw == 0 && ip.tiles - t0 == mc[i].tiles && (int)modws->tiles_run - m0 == mc[i].tiles &&
                  worst2 <= 4 && mean2 < 1.0 && CM(0x000) == 0 && IC(0x000) == 0 && !(CM(0x03c) & ((1u << 11) | (1u << 22))),
                  "module %dx%d: word %d, poll %d, %d tiles (%d by the module), worst %d, IPU2 %X/%X, INT_CTRL %X", mc[i].ow, mc[i].oh,
                  set_seen, r, ip.tiles - t0, (int)modws->tiles_run - m0, worst2, (unsigned)CM(0x000), (unsigned)IC(0x000), (unsigned)CM(0x03c));
        }
        {   /* a hang: the module's ticker gives up within its timeout; the poll says so; IPU2 reset; then fine again */
            int resets0 = ip.resets;
            CHECK(hwvideo_frame_to_rgb_start(f, scr, 1920 * 4, 1920, 1080, 0) == HWVIDEO_OK, "module hang: not started");
            ip.hang = 1;
            for (int n = 0; n < 1000 && !*pw; n++) ip_advance();
            ip.hang = 0;
            r = hwvideo_rgb_poll();
            CHECK(*pw == 0 && r == HWVIDEO_ERROR && modws->hangs == 1 && ip.resets == resets0 + 1 && !ip.wedged && CM(0x000) == 0,
                  "module hang: poll %d, %u hangs, %d resets", r, modws->hangs, ip.resets - resets0);
            CHECK(hwvideo_frame_to_rgb_start(f, scr, 432 * 4, 432, 240, 0) == HWVIDEO_OK && rgb_done(&polls) == 1, "module, after the hang: %s",
                  hwvideo_rgb_error());
        }
        {   /* stopped part way: finished at the tile's end by the module (the stop waits, the clock moving the fake) */
            int t0;
            CHECK(hwvideo_frame_to_rgb_start(f, scr, 1920 * 4, 1920, 1080, 0) == HWVIDEO_OK, "module stop: not started");
            t0 = ip.tiles;
            stop_advances = 1;
            hwvideo_rgb_stop();
            stop_advances = 0;
            CHECK(modws->state == IPUM_IDLE && modws->result == IPUM_STOPPED && ip.tiles - t0 == 0 && !ip.wedged && CM(0x000) == 0 &&
                  *pw == 0 && hwvideo_rgb_poll() == 1, "module stop: state %u, result %u, %d more tiles", modws->state, modws->result, ip.tiles - t0);
        }
        {   /* a module that isn't ready (no interrupt): not used, polled as before */
            int m0 = (int)modws->tiles_run;
            modws->ready = 0;
            CHECK(!hwvideo_rgb_pollword(), "a module not ready: its poll word given");
            CHECK(hwvideo_frame_to_rgb_start(f, scr, 1920 * 4, 1920, 1080, 0) == HWVIDEO_OK && rgb_done(&polls) == 1 && (int)modws->tiles_run == m0,
                  "a module not ready: used (%d tiles)", (int)modws->tiles_run - m0);
        }
        free(modws);
        modws = NULL;
    }
    {   /* (0.9) the frame's whole buffer: page aligned, whole pages, the planes inside it at the offsets given, the
           physical address the IPU uses; another buffer's id different; the same buffer the same id */
        hwvideo_buffer b, b2;
        hwvideo_frame *g = NULL;
        const uint8_t *pp[3];
        int ps[3], ok;
        hwvideo_frame_planes(f, pp, ps);
        ok = hwvideo_frame_buffer(f, &b) == HWVIDEO_OK && !((uintptr_t)b.base & 4095) && !(b.size & 4095) && b.size >= 432 * 240 * 3 / 2 &&
             b.phys && !(b.phys & 4095);
        for (int i = 0; ok && i < 3; i++)
            ok = (const uint8_t *)b.base + b.offset[i] == pp[i] && b.stride[i] == ps[i] &&
                 b.offset[i] + (uint32_t)ps[i] * (uint32_t)(i ? 119 : 239) + (uint32_t)(i ? 216 : 432) <= b.size;
        CHECK(ok, "hwvideo_frame_buffer: base %p size %u phys &%08X offsets %u %u %u", b.base, (unsigned)b.size, (unsigned)b.phys,
              (unsigned)b.offset[0], (unsigned)b.offset[1], (unsigned)b.offset[2]);
        for (int n = 0; n < 2000 && !g; n++) if (hwvideo_receive(d, &g) != HWVIDEO_OK) g = NULL;
        if (g) {
            CHECK(hwvideo_frame_buffer(g, &b2) == HWVIDEO_OK && b2.base != b.base && b2.id != b.id, "two buffers: the same base or id");
            hwvideo_frame_release(g);
        }
        CHECK(hwvideo_frame_buffer(f, &b2) == HWVIDEO_OK && b2.base == b.base && b2.id == b.id, "the same buffer: a different id");
        CHECK(hwvideo_frame_buffer(NULL, &b2) == HWVIDEO_EINVAL, "hwvideo_frame_buffer(NULL)");
    }
    {   /* the frame found from its Y plane (an AVFrame's data[0] with h264_reelhw's zero_copy); not once released */
        const uint8_t *pp[3];
        int ps[3];
        CHECK(hwvideo_frame_planes(f, pp, ps) == HWVIDEO_OK && hwvideo_frame_find(pp[0]) == f && !hwvideo_frame_find(pp[0] + 1) &&
              !hwvideo_frame_find(NULL), "hwvideo_frame_find: not the frame");
        hwvideo_frame_release(f);
        CHECK(!hwvideo_frame_find(pp[0]), "hwvideo_frame_find: a released frame");
    }
    hwvideo_close(d);
    screen_free(scr);
    cleaned("rgb");
}

/* ---- (hwvideo 0.10) called on an MWC worker core: refused, or (giving back) done at the next call on core 0 ---- */
static void mwc_tests(void)
{
    hwvideo_config c;
    hwvideo_caps k;
    hwvideo *d, *d2 = NULL;
    hwvideo_frame *f, *f2 = NULL;
    const uint8_t *pp[3];
    int ps[3], asks;
    uint8_t *scr;
    reset_machine();
    hwvideo_config_init(&c);
    c.codec = HWVIDEO_H264; c.width = (int)m.w; c.height = (int)m.h;
    d = open_coda();
    if (!d) return;
    f = one_frame(d);
    CHECK(f && hwvideo_frame_planes(f, pp, ps) == HWVIDEO_OK, "MWC: a frame on core 0");
    if (!f) { hwvideo_close(d); return; }
    scr = screen_make(64 * 48 * 4, 0x50000000u);   /* (a conversion IPU2 would take, on core 0) */
    asks = mwc_asks;
    mwc_worker = 1;                           /* (every register access from here faults: ON_CORE0) */
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_EINVAL && strstr(hwvideo_open_error(), "core 0"), "MWC: probe on a worker: %s",
          hwvideo_open_error());
    CHECK(hwvideo_open(&d2, &c) == HWVIDEO_EINVAL && !d2 && strstr(hwvideo_open_error(), "on an MWC worker core"),
          "MWC: open on a worker: %s", hwvideo_open_error());
    CHECK(hwvideo_send(d, au, make_au(9, 8), 9000, 9, 0) == HWVIDEO_EINVAL && strstr(hwvideo_error(d), "core 0"),
          "MWC: send on a worker: %s", hwvideo_error(d));
    CHECK(hwvideo_receive(d, &f2) == HWVIDEO_EINVAL && !f2, "MWC: receive on a worker");
    CHECK(hwvideo_send_eos(d) == HWVIDEO_EINVAL && hwvideo_flush(d) == HWVIDEO_EINVAL, "MWC: EOS, flush on a worker");
    CHECK(!hwvideo_rgb_alloc(4096) && strstr(hwvideo_rgb_error(), "core 0") && !hwvideo_rgb_pollword() &&
          hwvideo_frame_to_rgb_start(f, scr, 64 * 4, 64, 48, 0) == HWVIDEO_EINVAL, "MWC: RGB on a worker: %s", hwvideo_rgb_error());
    asks = mwc_asks;
    CHECK(hwvideo_rgb_poll() == 1 && mwc_asks == asks, "MWC: an idle RGB poll asked MWC (it needn't: nothing under way)");
    mwc_worker = 0;                           /* (one under way: started on core 0, polled on a worker, finished on core 0) */
    CHECK(hwvideo_frame_to_rgb_start(f, scr, 64 * 4, 64, 48, 0) == HWVIDEO_OK, "MWC: RGB on core 0: %s", hwvideo_rgb_error());
    mwc_worker = 1;
    CHECK(hwvideo_rgb_poll() == HWVIDEO_EINVAL && strstr(hwvideo_rgb_error(), "core 0"), "MWC: RGB polled on a worker");
    mwc_worker = 0;
    { int polls; CHECK(rgb_done(&polls) == 1, "MWC: RGB finished on core 0"); }
    mwc_worker = 1;
    asks = mwc_asks;
    CHECK(hwvideo_frame_planes(f, pp, ps) == HWVIDEO_OK && hwvideo_frame_find(pp[0]) == f, "MWC: a frame's planes on a worker");
    hwvideo_frame_release(f);
    hwvideo_close(d);
    CHECK(hwvideo_frame_find(pp[0]) == f && m.seq_ends == 0, "MWC: released and closed on a worker: left for core 0 (%d SEQ_ENDs)",
          m.seq_ends);
    CHECK(mwc_asks > asks, "MWC: MWC_CurrentCore not asked");
    mwc_worker = 0;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK, "MWC: probe on core 0");   /* (the next call there does them) */
    CHECK(!hwvideo_frame_find(pp[0]) && m.seq_ends == 1, "MWC: the release and the close done on core 0 (%d SEQ_ENDs)", m.seq_ends);
    screen_free(scr);
    cleaned("MWC: closed from a worker");

    reset_machine();                          /* close_all from a worker: at core 0's next call */
    if ((d = open_coda()) != NULL) {
        hwvideo_frame_release(one_frame(d));
        mwc_worker = 1;
        hwvideo_close_all();
        mwc_worker = 0;
        CHECK(m.seq_ends == 0, "MWC: close_all on a worker: left for core 0");
        hwvideo_probe(&c, &k);
        CHECK(m.seq_ends == 1, "MWC: close_all done on core 0 (%d SEQ_ENDs)", m.seq_ends);
        cleaned("MWC: close_all from a worker");
    }
}


/* ---- (hwvideo 0.13) hwvideo_frame_show ---- */

/* the frame's pixel nearest screen pixel (X, Y) of it scaled to sw x sh (centres), floating point: channel c (R G B) */
static double nref(const uint8_t *Y, const uint8_t *U, const uint8_t *V, int ys, int cs, int W, int H, int sw, int sh, int X, int Yp,
                   int bt709, int full, int c)
{
    int sx = (int)(((2LL * X + 1) * W) / (2LL * sw)), sy = (int)(((2LL * Yp + 1) * H) / (2LL * sh));
    double y = Y[sy * ys + sx], u = U[(sy / 2) * cs + sx / 2], v = V[(sy / 2) * cs + sx / 2], k = full ? 1.0 : 255.0 / 224, out;
    double kr = bt709 ? 1.5748 : 1.402, kgu = bt709 ? 0.187324 : 0.344136, kgv = bt709 ? 0.468124 : 0.714136, kb = bt709 ? 1.8556 : 1.772;
    y = full ? y : (y - 16) * 255 / 219; u = (u - 128) * k; v = (v - 128) * k;
    out = c == 0 ? y + kr * v : c == 1 ? y - kgu * u - kgv * v : y + kb * u;
    return out < 0 ? 0 : out > 255 ? 255 : out;
}

/* the screen's rectangles against the nearest-pixel reference: the worst channel difference (999: T not 0) */
static int show_check(hwvideo_frame *f, const hwvideo_rect *rc, int n, int sw, int sh, int bt709, int full, int rgb_order)
{
    hwvideo_frame_info in;
    int worst = 0;
    hwvideo_frame_info_get(f, &in);
    int W = in.width, H = in.height, cw = (W + 1) / 2, ch = (H + 1) / 2;
    uint8_t *pl[3] = { malloc((size_t)W * H), malloc((size_t)cw * ch), malloc((size_t)cw * ch) };
    int st[3] = { W, cw, cw };
    hwvideo_frame_to_i420(f, pl, st);
    for (int i = 0; i < n; i++)
        for (int y = 0; y < rc[i].h; y++)
            for (int x = 0; x < rc[i].w; x++) {
                const uint8_t *o = vdu.base + (size_t)(rc[i].y + y) * (size_t)vdu.stride + (size_t)(rc[i].x + x) * 4;
                for (int c = 0; c < 3; c++) {
                    int want = (int)(nref(pl[0], pl[1], pl[2], W, cw, W, H, sw, sh, rc[i].sx + x, rc[i].sy + y, bt709, full, c) + 0.5);
                    int d = (int)o[rgb_order ? 2 - c : c] - want;
                    if (d < 0) d = -d;
                    if (d > worst) worst = d;
                }
                if (o[3] != 0) worst = 999;
            }
    for (int p = 0; p < 3; p++) free(pl[p]);
    return worst;
}

/* bytes of the screen outside the rectangles that aren't the fill (0x55) */
static int show_outside(const hwvideo_rect *rc, int n)
{
    int bad = 0;
    for (int y = 0; y < vdu.h; y++)
        for (int x = 0; x < vdu.w; x++) {
            int in = 0;
            for (int i = 0; i < n && !in; i++) in = x >= rc[i].x && x < rc[i].x + rc[i].w && y >= rc[i].y && y < rc[i].y + rc[i].h;
            if (!in) for (int c = 0; c < 4; c++) bad += vdu.base[(size_t)y * vdu.stride + (size_t)x * 4 + c] != 0x55;
        }
    return bad;
}

static void screen_clear(void) { memset(vdu.base, 0x55, (size_t)vdu.stride * vdu.h); }

static void show_tests(void)
{
    hwvideo *d;
    hwvideo_frame *f, *f2 = NULL;
    int r, polls, worst;
    /* a window 864x480 (the 432x240 frame doubled), its top left at (100, 60), split by a window over its middle */
    hwvideo_rect two[2] = { { 100, 60, 864, 200, 0, 0 }, { 100, 300, 864, 240, 0, 240 } };
    hwvideo_rect whole = { 64, 32, 432, 240, 0, 0 };
    reset_machine(); m.w = 432; m.h = 240; m.smooth = 1;
    memset(&g3, 0, sizeof g3);
    memset(&vdu, 0, sizeof vdu);
    vdu.w = 1280; vdu.h = 720; vdu.stride = 1280 * 4; vdu.log2bpp = 5;
    vdu.base = screen_make((uint32_t)vdu.stride * 720, 0x70000000u);
    d = open_coda();
    f = one_frame(d);
    CHECK(f != NULL, "show: no frame");
    if (!f) return;

    /* the GPU: one present of both rectangles, scaled, bilinear; the buffer imported once, uncached; done after its fence */
    screen_clear();
    r = hwvideo_frame_show(f, two, 2, 864, 480, 0);
    CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_GPU && !hwvideo_show_why()[0], "gpu: %d way %s why '%s'", r,
          hwvideo_show_way_name(hwvideo_show_way()), hwvideo_show_why());
    CHECK(g3.presents == 1 && g3.imports_made == 1 && g3.last_n == 2 && (g3.last_flags & (2 | 4 | 16)) == (2 | 4 | 16) && !(g3.last_flags & 64) &&
          g3.last_sw == 864 && g3.last_sh == 480 && g3.last_pitch == 432 && g3.last_pitch2 == 216, "gpu: %d presents, %d imports, %u rects, flags &%X, %ux%u, pitch %u/%u",
          g3.presents, g3.imports_made, g3.last_n, g3.last_flags, g3.last_sw, g3.last_sh, g3.last_pitch, g3.last_pitch2);
    worst = show_check(f, two, 2, 864, 480, 0, 0, 0);
    CHECK(worst == 0 && show_outside(two, 2) == 0, "gpu: the picture worst %d, %d bytes outside", worst, show_outside(two, 2));
    polls = 0;
    while (!hwvideo_show_done(f) && polls < 10) polls++;
    CHECK(polls == 2 && !g3.wait_blocking, "gpu: done after %d polls (%d waits)", polls, g3.wait_blocking);
    /* a redraw: the same buffer, not imported again; BT.709 passed on */
    r = hwvideo_frame_show(f, &two[1], 1, 864, 480, HWVIDEO_SHOW_BT709);
    CHECK(r == HWVIDEO_OK && g3.presents == 2 && g3.imports_made == 1 && (g3.last_flags & 64), "gpu redraw: %d presents %d imports flags &%X", g3.presents,
          g3.imports_made, g3.last_flags);
    /* (0.13) hwvideo_show_wait: one wait that sleeps, not polls */
    {
        int w0 = g3.wait_blocking;
        hwvideo_frame_show(f, &two[1], 1, 864, 480, 0);
        CHECK(hwvideo_show_wait(f, 10) == 1 && g3.wait_blocking == w0 + 1 && hwvideo_show_done(f), "show_wait: %d blocking waits", g3.wait_blocking - w0);
    }
    /* 1:1: no scaling asked */
    hwvideo_frame_show(f, &whole, 1, 0, 0, 0);
    CHECK(!(g3.last_flags & 2) && g3.last_sw == 432, "gpu 1:1: flags &%X", g3.last_flags);
    /* given back with its present not done: waited for first */
    {
        int w0 = g3.wait_blocking;
        hwvideo_frame_release(f);
        CHECK(g3.wait_blocking == w0 + 1, "gpu: a frame given back mid-present not waited for (%d)", g3.wait_blocking - w0);
    }
    /* frames from the other buffers: one import each, kept */
    {
        hwvideo_frame *held[3] = { NULL, NULL, NULL };
        for (int i = 0; i < 3; i++) {
            held[i] = one_frame(d);
            if (!held[i]) break;
            hwvideo_frame_show(held[i], &whole, 1, 0, 0, 0);
            while (!hwvideo_show_done(held[i])) ;
        }
        for (int i = 0; i < 3; i++) hwvideo_frame_release(held[i]);
    }
    CHECK(g3.imports_made >= 3 && g3.imports_made <= 4 && g3.releases == 0, "gpu: %d imports, %d released over 4 frames, 3 held at once", g3.imports_made, g3.releases);

    /* the 2D core off or taken: IPU2 instead, said why; the GPU not asked again for 2 s, then again */
    f = one_frame(d);
    g3.nodev = 1;
    screen_clear();
    r = hwvideo_frame_show(f, two, 2, 864, 480, 0);
    CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_IPU2 && strstr(hwvideo_show_why(), "2D core"), "gpu off: way %s why '%s'",
          hwvideo_show_way_name(hwvideo_show_way()), hwvideo_show_why());
    {   /* IPU2 into its own memory, then the rectangles copied: as hwvideo_frame_to_rgb_start's own picture */
        uint8_t *ref = hwvideo_rgb_alloc(864 * 480 * 4);
        int bad = 0;
        CHECK(ref && hwvideo_frame_to_rgb_start(f, ref, 864 * 4, 864, 480, 0) == HWVIDEO_OK && rgb_done(&polls) == 1, "ipu2 reference");
        for (int i = 0; ref && i < 2; i++)
            for (int y = 0; y < two[i].h; y++)
                bad += memcmp(vdu.base + (size_t)(two[i].y + y) * vdu.stride + (size_t)two[i].x * 4, ref + (size_t)(two[i].sy + y) * 864 * 4 + two[i].sx * 4,
                              (size_t)two[i].w * 4) != 0;
        CHECK(!bad && show_outside(two, 2) == 0, "ipu2 copied: %d rows differ, %d bytes outside", bad, show_outside(two, 2));
        hwvideo_rgb_free(ref);
    }
    {   /* a redraw of the same picture: copied again, not converted again; the GPU not asked (why still said) */
        int t0 = ip.tiles, p0 = g3.presents;
        screen_clear();
        r = hwvideo_frame_show(f, two, 2, 864, 480, 0);
        CHECK(strstr(hwvideo_show_why(), "2D core"), "the GPU left out within 2 s: why '%s'", hwvideo_show_why());
        CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_IPU2 && ip.tiles == t0 && g3.presents == p0 && show_outside(two, 2) == 0,
              "ipu2 redraw: %d tiles, %d presents", ip.tiles - t0, g3.presents - p0);
    }
    g3.nodev = 0;
    now += 250;
    r = hwvideo_frame_show(f, two, 2, 864, 480, 0);
    CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_GPU, "gpu back after 2 s: way %s why '%s'", hwvideo_show_way_name(hwvideo_show_way()),
          hwvideo_show_why());
    while (!hwvideo_show_done(f)) ;
    /* full range when the GPU takes only video range: IPU2; the GPU still on for the next */
    g3.no_full = 1;
    now += 250;                                   /* (the GPU's caps asked again every 2 s) */
    {
        int p0 = g3.presents;
        r = hwvideo_frame_show(f, &whole, 1, 432, 240, HWVIDEO_SHOW_FULL_RANGE);
        CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_IPU2 && g3.presents == p0 && strstr(hwvideo_show_why(), "video range"),
              "full range: way %s why '%s'", hwvideo_show_way_name(hwvideo_show_way()), hwvideo_show_why());
        polls = 0;
        while (!hwvideo_show_done(f) && polls < 100000) { ip_advance(); polls++; }
        worst = 0;
        {
            double mean = rgb_check(f, vdu.base + 32 * vdu.stride + 64 * 4, vdu.stride, 432, 240, 0, 1, &worst);
            CHECK(polls > 0 && worst <= 4 && mean < 1.0, "ipu2 onto the screen: %d polls, worst %d, mean %.2f", polls, worst, mean);
        }
        hwvideo_frame_show(f, &whole, 1, 432, 240, 0);
        CHECK(g3.presents == p0 + 1, "video range after: not the GPU");
        while (!hwvideo_show_done(f)) ;
    }
    g3.no_full = 0;
    /* the ARM: asked for, and by ReelHWAccel$Show; BT.709 and full range; a screen in RGB order */
    screen_clear();
    r = hwvideo_frame_show(f, two, 2, 864, 480, HWVIDEO_SHOW_NO_GPU | HWVIDEO_SHOW_NO_IPU | HWVIDEO_SHOW_BT709);
    worst = show_check(f, two, 2, 864, 480, 1, 0, 0);
    CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_CPU && hwvideo_show_done(f) && worst <= 2 && show_outside(two, 2) == 0,
          "cpu: %d way %s worst %d, %d outside", r, hwvideo_show_way_name(hwvideo_show_way()), worst, show_outside(two, 2));
    setenv("ReelHWAccel$Show", "cpu", 1); now += 200;
    vdu.modeflags = 1 << 14;
    screen_clear();
    {
        hwvideo_rect odd = { 3, 5, 301, 177, 11, 7 };
        r = hwvideo_frame_show(f, &odd, 1, 640, 360, HWVIDEO_SHOW_FULL_RANGE);
        worst = show_check(f, &odd, 1, 640, 360, 0, 1, 1);
        CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_CPU && worst <= 2 && show_outside(&odd, 1) == 0, "cpu, RGB order, by the variable: way %s worst %d",
              hwvideo_show_way_name(hwvideo_show_way()), worst);
    }
    vdu.modeflags = 0;
    setenv("ReelHWAccel$Show", "ipu", 1); now += 200;
    r = hwvideo_frame_show(f, &whole, 1, 432, 240, 0);
    CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_IPU2, "ReelHWAccel$Show ipu: way %s", hwvideo_show_way_name(hwvideo_show_way()));
    while (!hwvideo_show_done(f)) ip_advance();
    unsetenv("ReelHWAccel$Show"); now += 200;
    /* clipped: off the screen's top left, and past the picture's edge */
    {
        hwvideo_rect off = { -20, -10, 900, 600, 0, 0 }, want = { 0, 0, 844, 470, 20, 10 };
        screen_clear();
        r = hwvideo_frame_show(f, &off, 1, 864, 480, HWVIDEO_SHOW_NO_GPU | HWVIDEO_SHOW_NO_IPU);
        worst = show_check(f, &want, 1, 864, 480, 0, 0, 0);
        CHECK(r == HWVIDEO_OK && worst <= 2 && show_outside(&want, 1) == 0, "clipped: worst %d, %d outside", worst, show_outside(&want, 1));
        hwvideo_rect gone = { 2000, 0, 10, 10, 0, 0 };
        CHECK(hwvideo_frame_show(f, &gone, 1, 864, 480, 0) == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_NONE && hwvideo_show_done(f), "off the screen");
    }
    /* IPU2 can't do a width not in 8s: the ARM */
    r = hwvideo_frame_show(f, &whole, 1, 430, 240, HWVIDEO_SHOW_NO_GPU);
    CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_CPU && strstr(hwvideo_show_why(), "multiple of 8"), "width 430: way %s why '%s'",
          hwvideo_show_way_name(hwvideo_show_way()), hwvideo_show_why());
    /* a 16bpp screen: the GPU's alone; without it, none */
    vdu.log2bpp = 4;
    r = hwvideo_frame_show(f, &whole, 1, 432, 240, 0);
    CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_GPU, "16bpp: way %s", hwvideo_show_way_name(hwvideo_show_way()));
    while (!hwvideo_show_done(f)) ;
    r = hwvideo_frame_show(f, &whole, 1, 432, 240, HWVIDEO_SHOW_NO_GPU);
    CHECK(r == HWVIDEO_UNSUPPORTED && strstr(hwvideo_show_why(), "32"), "16bpp without the GPU: %d '%s'", r, hwvideo_show_why());
    vdu.log2bpp = 5;
    /* bad calls; a worker core */
    CHECK(hwvideo_frame_show(f, two, 0, 0, 0, 0) == HWVIDEO_EINVAL && hwvideo_frame_show(NULL, two, 1, 0, 0, 0) == HWVIDEO_EINVAL, "bad calls");
    mwc_worker = 1;
    CHECK(hwvideo_frame_show(f, &whole, 1, 0, 0, 0) == HWVIDEO_EINVAL && strstr(hwvideo_show_why(), "core 0"), "on a worker: '%s'", hwvideo_show_why());
    mwc_worker = 0;
    hwvideo_frame_release(f);
    /* the decoder closed and nothing kept: each import let go before its memory went, then RISC3D closed */
    setenv("ReelHWAccel$CODAKeep", "0", 1);
    hwvideo_close(d);
    {
        int live = 0;
        for (int i = 0; i < 64; i++) live += g3.imp[i].live;
        CHECK(g3.opened && live == 0 && g3.releases == g3.imports_made, "closed: %d imports live, %d of %d released", live, g3.releases, g3.imports_made);
    }
    unsetenv("ReelHWAccel$CODAKeep");
    screen_free(vdu.base);
    cleaned("show");
    CHECK(!g3.opened && g3.closes == 1, "RISC3D not closed (%d)", g3.closes);
    /* no RISC3D: IPU2, said why */
    reset_machine(); m.w = 432; m.h = 240;
    memset(&g3, 0, sizeof g3); g3.absent = 1;
    vdu.base = screen_make((uint32_t)vdu.stride * 720, 0x70000000u);
    d = open_coda();
    f = one_frame(d);
    if (f) {
        r = hwvideo_frame_show(f, &whole, 1, 432, 240, 0);
        CHECK(r == HWVIDEO_OK && hwvideo_show_way() == HWVIDEO_SHOW_IPU2 && strstr(hwvideo_show_why(), "RISC3D isn't loaded"), "no RISC3D: way %s why '%s'",
              hwvideo_show_way_name(hwvideo_show_way()), hwvideo_show_why());
        while (!hwvideo_show_done(f)) ip_advance();
        hwvideo_frame_release(f);
    }
    (void)f2;
    hwvideo_close(d);
    screen_free(vdu.base);
    cleaned("show without RISC3D");
    memset(&g3, 0, sizeof g3);
}

int main(int argc, char **argv)
{
    hwvideo *d;
    hwvideo_caps k;
    hwvideo_config c;
    int r;
    setvbuf(stdout, NULL, _IONBF, 0);
    use_irq = argc > 1 && !strcmp(argv[1], "--irq");
    { FILE *f = fopen("/tmp/coda_test_fw", "wb"); for (int i = 0; i < 8192; i++) fputc(i & 0xff, f); fclose(f); }

    /* chosen on an i.MX6 with the firmware named; refused with reasons otherwise */
    reset_machine();
    hwvideo_config_init(&c);
    c.codec = HWVIDEO_H264; c.width = 1920; c.height = 1080;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_CODA, "probe on an ARMX6");
    unsetenv("ReelHWAccel$CODAFirmware");
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "coda: ReelHWAccel$CODAFirmware isn't set") &&
          strstr(k.why_not, "vcdec: no VCHIQ"), "no firmware named: %s", k.why_not);
    setenv("ReelHWAccel$CODAFirmware", "/tmp/coda_test_none", 1);
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "can't read the firmware"), "no firmware file: %s", k.why_not);
    reset_machine(); m.digprog = 0x00410000;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "not an i.MX6"), "not an i.MX6: %s", k.why_not);

    /* (hwvideo 0.4.1) no variable: Choices:ReelHWAccel.vpu_fw_imx6q (where !VPUFirmware puts it) */
    reset_machine(); unsetenv("ReelHWAccel$CODAFirmware");
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "there's no Choices:ReelHWAccel.vpu_fw_imx6q") &&
          strstr(k.why_not, "!VPUFirmware") && !m.ixs_looked, "no variable, nothing in Choices: %s", k.why_not);
    m.choices_fw = "/tmp/coda_test_fw";
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_OK && k.backend == HWVIDEO_BACKEND_CODA, "no variable, the firmware in Choices: %s", k.why_not ? k.why_not : "");
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        r = feed(d, 0, 12, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 12) && !wrong && m.downs > 0, "from Choices: %d, %d frames, %d wrong", r, ngot, wrong);
        hwvideo_close(d);
        cleaned("firmware from Choices");
    }
    /* a Pi, or RISC OS on Linux, with the firmware there: the i.MX6's registers never looked at */
    reset_machine(); m.pi = 1;
    hwvideo_config_init(&c); c.codec = HWVIDEO_H264; c.width = 1920; c.height = 1080; c.backend = HWVIDEO_BACKEND_CODA;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "a Raspberry Pi") && !m.ixs_looked, "on a Pi: %s", k.why_not);
    reset_machine(); m.rol = 1;
    CHECK(hwvideo_probe(&c, &k) == HWVIDEO_UNSUPPORTED && strstr(k.why_not, "RISC OS on Linux") && !m.ixs_looked, "on ROL: %s", k.why_not);
    reset_machine();
    hwvideo_config_init(&c); c.codec = HWVIDEO_H264; c.width = 1920; c.height = 1080;

    /* a whole decode: 30 pictures, shown 2 runs late, 4 frames; every frame right and in order */
    reset_machine();
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        r = feed(d, 0, 30, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 30) && !wrong && !m.early_runs && !m.no_free && !m.refused && m.seq_inits == 1,
              "decode: %d, %d frames from %d, %d wrong, %d early runs, %d no free, refused '%s', %d SEQ_INITs", r, ngot,
              ngot ? got[0] : -1, wrong, m.early_runs, m.no_free, m.why, m.seq_inits);
        hwvideo_close(d);
        CHECK(m.seq_ends == 1, "SEQ_END at close (%d)", m.seq_ends);
        cleaned("decode");
    }

    /* cropped (426x240 in 432x240), 5 frames, 3 late */
    reset_machine(); m.w = 432; m.h = 240; m.crop_lr = 4u << 10 | 6; m.crop_tb = 2u << 10 | 4; m.need = 5; m.delay = 3;
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        r = feed(d, 0, 15, 1, 15);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 15) && !wrong && !m.early_runs, "cropped (422x234 at 4,2): %d, %d frames, %d wrong", r, ngot, wrong);
        hwvideo_close(d);
        cleaned("cropped");
    }

    /* every buffer held: AGAIN until one is released; frames held past close stay right */
    reset_machine();
    d = open_coda();
    if (d) {
        hwvideo_frame *held[8];
        int nh = 0, spins = 0, kk = 0;
        while (nh < 6 && spins++ < 1000) {
            if (kk < 20 && hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk % 10 == 0) == HWVIDEO_OK) kk++;
            if (hwvideo_receive(d, &held[nh]) == HWVIDEO_OK) nh++;
        }
        CHECK(nh == 6, "6 frames held (%d)", nh);
        for (int i = 0; i < 20; i++) hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, 0) == HWVIDEO_OK ? kk++ : 0;
        { hwvideo_frame *f = NULL; CHECK(hwvideo_receive(d, &f) == HWVIDEO_AGAIN && !f, "a seventh with all held"); }
        hwvideo_frame_release(held[0]);
        { hwvideo_frame *f = NULL; int rr = HWVIDEO_AGAIN;
          for (int i = 0; i < 50 && rr == HWVIDEO_AGAIN; i++) rr = hwvideo_receive(d, &f);
          CHECK(rr == HWVIDEO_OK && f, "one after a release"); held[0] = f; }
        hwvideo_close(d);
        CHECK(live() > 6 && m.running, "after close: the 6 held frames' memory kept, and the firmware's (%d), still running", live());
        for (int i = 0; i < 6; i++) { CHECK(pic_right(held[i], i == 0 ? 6 : i), "held frame %d after close", i); hwvideo_frame_release(held[i]); }
        cleaned("held past close");
    }

    /* a seek: flushed mid-stream, then from a later keyframe (with its SPS) */
    reset_machine();
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        r = feed(d, 0, 8, 0, 10);
        { hwvideo_frame *f = NULL; for (int i = 0; i < 20 && m.pending != 3; i++) {
              if (use_irq) for (int q = 0; q < 4; q++) hwvideo_send(d, au, make_au(8 + 4 * i + q, 100), (int64_t)(8 + 4 * i + q) * 1000, 0, 0);   /* (they've all been run by now) */
              if (use_irq && m.pending == 3) break;
              if (hwvideo_receive(d, &f) == HWVIDEO_OK) hwvideo_frame_release(f);
          } }
        CHECK(m.pending == 3, "a run under way at the flush");
        hwvideo_flush(d);
        ngot = 0;
        r = feed(d, 20, 35, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(20, 15) && !wrong && m.seq_inits == 2 && m.seq_ends == 1 && !m.early_runs,
              "seek: %d, %d frames from %d, %d SEQ_INITs, %d SEQ_ENDs", r, ngot, ngot ? got[0] : -1, m.seq_inits, m.seq_ends);
        /* and a seek after the end */
        hwvideo_flush(d);
        ngot = 0;
        r = feed(d, 10, 20, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(10, 10) && !wrong, "seek after the end: %d, %d frames", r, ngot);
        hwvideo_close(d);
        cleaned("seek");
    }

    /* (0.17) the stream's size changes part way (iPlayer's quality going up in Strada: 384x216, then 960x540, in the
       same decoder): the pictures before it all given, then a new sequence with frames, and picture buffers, its size */
    size_change_tests();
    irq_tests();

    /* a long stream: the ring (64 KB in this build) wraps many times */
    reset_machine();
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        r = feed(d, 0, 600, 1, 30);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 600) && !wrong && !m.early_runs, "long: %d, %d frames, %d wrong, %d early", r, ngot, wrong, m.early_runs);
        hwvideo_close(d);
        cleaned("long");
    }

    /* the SPS and PPS in a packet of their own first (no pts): dropped once read, so the pts stay right */
    reset_machine();
    d = open_coda();
    if (d) {
        static const uint8_t ps[] = { 0, 0, 0, 1, 0x67, 0x64, 0, 0x28, 0xac, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80 };
        ngot = wrong = 0;
        CHECK(hwvideo_send(d, ps, sizeof ps, HWVIDEO_NOPTS, 0, 0) == HWVIDEO_OK, "headers alone");
        r = feed(d, 0, 12, 1, 1000);          /* (no SPS in the stream after that) */
        CHECK(r == HWVIDEO_EOF && seq_is(0, 12) && !wrong, "headers alone: %d, %d frames from %d, %d wrong", r, ngot, ngot ? got[0] : -1, wrong);
        hwvideo_close(d);
        cleaned("headers alone");
    }

    /* the stream starts without an SPS (as after a seek to a picture that isn't a keyframe): SEQ_INIT
       fails and the decoder waits; once a keyframe with its SPS comes, it starts there */
    reset_machine();
    d = open_coda();
    if (d) {
        hwvideo_frame *f = NULL;
        int kk;
        ngot = wrong = 0;
        for (kk = 5; kk < 10; kk++) hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, 0);
        CHECK(hwvideo_receive(d, &f) == HWVIDEO_AGAIN && m.seq_inits == 1 && !m.early_runs, "no SPS yet: waiting (%d SEQ_INITs)", m.seq_inits);
        CHECK(hwvideo_receive(d, &f) == HWVIDEO_AGAIN && m.seq_inits == 1, "and not asking again without more");
        feed(d, 10, 22, 0, 10);
        for (int i = 0; i < 60; i++) take(d, 0);   /* (polled, as a player does) */
        CHECK(ngot >= 1, "frames before the end, once the keyframe came (%d)", ngot);
        r = feed(d, 22, 22, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(10, 12) && !wrong && m.seq_inits == 2, "then from the keyframe: %d, %d frames from %d, %d SEQ_INITs",
              r, ngot, ngot ? got[0] : -1, m.seq_inits);
        hwvideo_close(d);
        cleaned("no SPS first");
    }

    /* (hwvideo 0.3) no ARMop: picture buffers not cacheable, still right; a slow VPU (busy for 40 looks): AGAIN meanwhile */
    reset_machine(); m.no_armop = 1;          /* (and the default: ReelHWAccel$CODACached unset, below) */
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        r = feed(d, 0, 20, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 20) && !wrong && !m.ccis, "uncached: %d, %d frames, %d wrong, %d cache ops", r, ngot, wrong, m.ccis);
        hwvideo_close(d);
        cleaned("uncached");
    }
    reset_machine(); unsetenv("ReelHWAccel$CODACached"); m.no_armop = 1;   /* (no_armop: so cleaned() expects none) */
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        r = feed(d, 0, 20, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 20) && !wrong && !m.ccis, "uncached by default: %d, %d frames, %d cache ops", r, ngot, m.ccis);
        hwvideo_close(d);
        cleaned("uncached by default");
    }
    reset_machine(); m.busy_delay = 40;
    d = open_coda();
    if (d) {
        hwvideo_frame *f = NULL;
        int again = 0, kk = 0;
        ngot = wrong = 0;
        while (kk < 8) if (hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk == 0) == HWVIDEO_OK) kk++;
        for (int i = 0; i < 5; i++) again += hwvideo_receive(d, &f) == HWVIDEO_AGAIN;
        CHECK(again == 5 && m.pending == 3, "a run under way: receive says AGAIN without waiting (%d, pending %d)", again, m.pending);
        r = feed(d, 8, 20, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 20) && !wrong, "slow VPU: %d, %d frames, %d wrong", r, ngot, wrong);
        hwvideo_close(d);
        cleaned("slow VPU");
    }

    /* (hwvideo 0.4.2) far behind (Reel on the ARMX6, drop_before ahead of everything decoded): a receive runs
       picture after picture until one is on time, rather than one a call, so a program calling at about the
       picture rate catches up */
    reset_machine();
    d = open_coda();
    if (d) {
        hwvideo_frame *f = NULL;
        int calls = 0, kk = 0;
        while (kk < 40 && hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk % 10 == 0) == HWVIDEO_OK) kk++;
        hwvideo_send_eos(d);
        hwvideo_drop_before(d, 30 * 1000);
        while ((r = hwvideo_receive(d, &f)) == HWVIDEO_AGAIN && calls < 200) calls++;
        printf("caught up after %d calls\n", calls);
        CHECK(r == HWVIDEO_OK && f && pic_right(f, 30) && calls <= CATCH_UP_CALLS, "behind: %d after %d calls (picture %s)", r, calls,
              f ? "given" : "none");
        if (f) hwvideo_frame_release(f);
        hwvideo_close(d);
        cleaned("catching up");
    }

    /* (hwvideo 0.5) skipping: non-reference pictures (every third, not a GOP's first) passed over by the VPU,
       the rest right, in order, with their own pts; then every picture but the IDRs; and off again */
    reset_machine(); nonref_every = 3;
    d = open_coda();
    if (d) {
        hwvideo_stats st;
        int want[30], nwant = 0, same = 1;
        for (int k = 0; k < 30; k++) if (k % 10 == 0 || k % 3 != 2) want[nwant++] = k;
        CHECK(hwvideo_skip(d, HWVIDEO_SKIP_NONREF) == HWVIDEO_OK, "skip non-reference");
        ngot = wrong = 0;
        r = feed(d, 0, 30, 1, 10);
        hwvideo_get_stats(d, &st);
        for (int i = 0; i < nwant && i < ngot; i++) same &= got[i] == want[i];
        CHECK(r == HWVIDEO_EOF && ngot == nwant && same && !wrong && m.skipped == 30 - nwant && (int)st.skipped == 30 - nwant &&
              m.skip_bits_seen == 2 && !m.early_runs, "skip non-reference: %d, %d frames (%d wanted), %d wrong, %d skipped (%d said), bits %d",
              r, ngot, nwant, wrong, m.skipped, (int)st.skipped, m.skip_bits_seen);
        hwvideo_close(d);
        cleaned("skip non-reference");
    }
    reset_machine(); nonref_every = 3;   /* (everything queued first, then only polled: a skip doesn't wait for more stream) */
    d = open_coda();
    if (d) {
        int kk = 0;
        hwvideo_skip(d, HWVIDEO_SKIP_NONREF);
        while (kk < 30 && hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk % 10 == 0) == HWVIDEO_OK) kk++;
        ngot = wrong = 0;
        for (int i = 0; i < 400; i++) take(d, 0);
        CHECK(kk == 30 && ngot >= 17 && !wrong, "skipping, queued then polled: %d sent, %d frames before the end, %d wrong", kk, ngot, wrong);
        hwvideo_close(d);
        cleaned("skipping, queued then polled");
    }
    reset_machine(); nonref_every = 3;
    d = open_coda();
    if (d) {
        CHECK(hwvideo_skip(d, HWVIDEO_SKIP_NONKEY) == HWVIDEO_OK, "skip all but keyframes");
        ngot = wrong = 0;
        r = feed(d, 0, 30, 1, 10);
        CHECK(r == HWVIDEO_EOF && ngot == 3 && got[0] == 0 && got[1] == 10 && got[2] == 20 && !wrong && m.skipped == 27 && m.skip_bits_seen == 1,
              "skip all but keyframes: %d, %d frames, %d wrong, %d skipped, bits %d", r, ngot, wrong, m.skipped, m.skip_bits_seen);
        hwvideo_close(d);
        cleaned("skip all but keyframes");
    }
    reset_machine(); nonref_every = 3;
    d = open_coda();
    if (d) {
        ngot = wrong = 0;
        hwvideo_stats st;
        r = feed(d, 0, 30, 1, 10);       /* (off: the default; the end's -2 runs not counted) */
        hwvideo_get_stats(d, &st);
        CHECK(r == HWVIDEO_EOF && seq_is(0, 30) && !wrong && !m.skipped && !m.skip_bits_seen && !st.skipped,
              "skipping off: %d, %d frames, %d skipped (%d said)", r, ngot, m.skipped, (int)st.skipped);
        CHECK(hwvideo_skip(d, 7) == HWVIDEO_EINVAL, "a skip mode that isn't one");
        hwvideo_close(d);
        cleaned("skipping off");
    }
    /* (hwvideo 0.5.1) Reel on the ARMX6: skipping on, fed a packet at a time, a run that wants more stream than was there
       when it started (here: a skip reads on to the next picture). Sending tells the running VPU about the new stream (its
       write pointer), so it goes on, rather than waiting a second and failing; the end of the stream reaches a run too */
    for (int way = 0; way < 2; way++) {
        reset_machine(); nonref_every = 3; m.stream_wait = 1; m.skip_lookahead = 1;
        d = open_coda();
        if (d) {
            int kk = 0, err = 0, nwant = 0;
            hwvideo_skip(d, HWVIDEO_SKIP_NONREF);
            for (int k = 0; k < 30; k++) if (k % 10 == 0 || k % 3 != 2) nwant++;
            ngot = wrong = 0;
            while (kk < 30 && !err) {
                if (hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk % 10 == 0) == HWVIDEO_OK) kk++;
                for (int poll = 0; poll < (way ? 1 : 4) && !err; poll++) { r = take(d, 0); if (r != HWVIDEO_AGAIN && r != HWVIDEO_OK) err = r; }
            }
            if (!err) { hwvideo_send_eos(d); for (int i = 0; i < 2000 && (r = take(d, 0)) == HWVIDEO_AGAIN; i++) {} }
            CHECK(!err && r == HWVIDEO_EOF && ngot == nwant && !wrong && m.waited > 0, "fed slowly, skipping, a run waiting for stream (%s): "
                  "%d (%s), %d frames (%d wanted), %d wrong, %d waits", way ? "1 poll a packet" : "4 polls a packet", err ? err : r,
                  hwvideo_error(d), ngot, nwant, wrong, m.waited);
            hwvideo_close(d);
            cleaned("a run waiting for stream");
        }
    }
    nonref_every = 0;

    /* (0.5.1) a seek with a run waiting for stream: the run is told none is coming, so the flush doesn't wait a second
       and fail; decoding goes on from the keyframe after */
    reset_machine(); nonref_every = 3; m.stream_wait = 1; m.skip_lookahead = 1;
    d = open_coda();
    if (d) {
        int kk = 0, waiting = 0;
        hwvideo_skip(d, HWVIDEO_SKIP_NONREF);
        ngot = wrong = 0;
        while (kk < 12 && !waiting) {
            hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk % 10 == 0); kk++;
            take(d, 0);
            waiting = m.pending == 3 && m.waited > 0;
        }
        r = hwvideo_flush(d);
        CHECK(waiting && r == HWVIDEO_OK, "flush with a run waiting for stream: %d (waiting %d, %s)", r, waiting, hwvideo_error(d));
        ngot = 0;
        r = feed(d, 20, 30, 1, 10);
        CHECK(r == HWVIDEO_EOF && ngot > 0 && got[0] == 20 && !wrong, "after it: %d, %d frames from %d", r, ngot, ngot ? got[0] : -1);
        hwvideo_close(d);
        cleaned("flush with a run waiting");
    }
    nonref_every = 0;

    /* (0.5.2) ReelEGL on the ARMX6: a run with nothing decoded or shown (here an idle -2, skipping off) holds the decoder
       for more stream, while the queue is already full (64 access units: sends refused). The hold mustn't outlast a
       full queue, or nothing more can come in and nothing more is decoded ("No picture from coda in 5 s") */
    reset_machine(); m.idle_at = 3;
    d = open_coda();
    if (d) {
        int kk = 0, stuck = 0;
        ngot = wrong = 0;
        while (kk < 100 && hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk % 10 == 0) == HWVIDEO_OK) kk++;
        for (int i = 0; i < 3000 && kk < 100; i++) {
            if (hwvideo_send(d, au, make_au(kk, 10), (int64_t)kk * 1000, kk, kk % 10 == 0) == HWVIDEO_OK) kk++;
            take(d, 0);
        }
        stuck = kk < 100;
        if (!stuck) { hwvideo_send_eos(d); for (int i = 0; i < 3000 && (r = take(d, 0)) == HWVIDEO_AGAIN; i++) {} }
        CHECK(!stuck && r == HWVIDEO_EOF && seq_is(0, 100) && !wrong, "a hold with the queue full: %d sent, %d frames, %d wrong", kk, ngot, wrong);
        hwvideo_close(d);
        cleaned("a hold with the queue full");
    }

    /* (hwvideo 0.16) the next run under way when a picture is given, so the VPU works while the program shows it; not
       with every other buffer held */
    reset_machine(); m.busy_delay = 50;
    d = open_coda();
    if (d) {
        hwvideo_frame *f[32];
        int nf = 0, kk = 0, with = 0;
        for (int i = 0; i < 20000 && nf < 32; i++) {
            if (kk < 40) { size_t n = make_au(kk, 10); if (hwvideo_send(d, au, n, kk, kk, kk % 10 ? 0 : HWVIDEO_KEYFRAME) == HWVIDEO_OK) kk++; }
            if (hwvideo_receive(d, &f[nf]) != HWVIDEO_OK) continue;
            with += m.pending == 3;
            nf++;
        }
        CHECK(nf >= 3 && with == nf - 1 && m.pending != 3, "the next run started as a picture is given: %d of %d (the last with no buffer free)",
              with, nf);
        for (int i = 0; i < nf; i++) hwvideo_frame_release(f[i]);
        hwvideo_close(d);
        cleaned("the next run started early");
    }

    /* a run that says -2 having read nothing, mid-stream: not a skip, nothing consumed, skipping on or off */
    for (int way = 0; way < 2; way++) {
        reset_machine(); nonref_every = 3; m.idle_at = 6;
        d = open_coda();
        if (d) {
            hwvideo_stats st;
            int nwant = 0, same = 1, want[30];
            for (int k = 0; k < 30; k++) if (!way || k % 10 == 0 || k % 3 != 2) want[nwant++] = k;
            hwvideo_skip(d, way ? HWVIDEO_SKIP_NONREF : HWVIDEO_SKIP_NONE);
            ngot = wrong = 0;
            r = feed(d, 0, 30, 1, 10);
            hwvideo_get_stats(d, &st);
            for (int i = 0; i < nwant && i < ngot; i++) same &= got[i] == want[i];
            CHECK(r == HWVIDEO_EOF && ngot == nwant && same && !wrong && (int)st.skipped == m.skipped && m.pic_runs > 6,
                  "an idle -2 run, skipping %s: %d, %d frames (%d wanted), %d wrong, %d skipped (%d said)", way ? "on" : "off", r, ngot,
                  nwant, wrong, m.skipped, (int)st.skipped);
            hwvideo_close(d);
            cleaned("an idle -2 run");
        }
    }
    nonref_every = 0;

    /* late frames dropped */
    reset_machine();
    d = open_coda();
    if (d) {
        hwvideo_stats s;
        ngot = wrong = 0;
        hwvideo_drop_before(d, 12 * 1000);
        r = feed(d, 0, 20, 1, 10);
        hwvideo_get_stats(d, &s);
        CHECK(r == HWVIDEO_EOF && seq_is(12, 8) && s.dropped == 12 && !wrong, "drop_before: %d frames from %d, %u dropped", ngot,
              ngot ? got[0] : -1, (unsigned)s.dropped);
        hwvideo_close(d);
        cleaned("drop_before");
    }

    /* the stream ring fills: AGAIN, never an early run; an access unit too big: EINVAL */
    reset_machine();
    d = open_coda();
    if (d) {
        static uint8_t big[5 << 20];
        CHECK(hwvideo_send(d, big, sizeof big, 0, 0, HWVIDEO_KEYFRAME) == HWVIDEO_EINVAL, "too big");
        {   /* sent without taking frames: AGAIN once 64 access units wait; then they all come out */
            int sent = 0, r2 = HWVIDEO_OK;
            while (sent < 100 && (r2 = hwvideo_send(d, au, make_au(sent, 10), (int64_t)sent * 1000, sent, sent % 10 == 0)) == HWVIDEO_OK) sent++;
            CHECK(r2 == HWVIDEO_AGAIN && sent == 64, "queue full: %d after %d", r2, sent);
            ngot = wrong = 0;
            r2 = feed(d, sent, 70, 1, 10);
            CHECK(r2 == HWVIDEO_EOF && seq_is(0, 70) && !wrong && !m.early_runs, "after the queue was full: %d, %d frames", r2, ngot);
        }
        hwvideo_close(d);
        cleaned("too big");
    }

    /* the VPU hangs at the 5th run: an error, everything given back */
    reset_machine(); m.hang_at = 5;
    d = open_coda();
    if (d) {
        ngot = 0;
        r = feed(d, 0, 20, 1, 10);
        CHECK(r == HWVIDEO_ERROR && strstr(hwvideo_error(d), "stopped answering"), "hang: %d %s", r, hwvideo_error(d));
        hwvideo_close(d);
        cleaned("hang");
    }

    /* firmware already running (another program): refused, nothing touched */
    reset_machine(); R(0x018) = 0x1234;
    d = NULL;
    hwvideo_config_init(&c);
    c.codec = HWVIDEO_H264; c.width = 64; c.height = 48;
    CHECK(hwvideo_open(&d, &c) == HWVIDEO_UNSUPPORTED && strstr(hwvideo_open_error(), "already running") && !m.downs,
          "running already: %s", hwvideo_open_error());
    CHECK(live() == 0 && !stub_live, "running already: cleaned");

    /* the clock off: on for the decoder, off again after */
    reset_machine(); m.ccgr6 = 0xffff3fff;
    d = open_coda();
    if (d) {
        CHECK((m.ccgr6 & (3u << 14)) == (3u << 14), "clock on");
        hwvideo_close(d);
        CHECK((m.ccgr6 & (3u << 14)) == (3u << 14) && m.running, "clock still on after close, the firmware kept running");
        hwvideo_close_all();
        CHECK(m.ccgr6 == 0xffff3fff && !m.running, "clock off again once given back (&%08X)", (unsigned)m.ccgr6);
    }

    /* (hwvideo 0.4) a second decoder: the firmware left running, nothing downloaded again, no new memory */
    reset_machine();
    d = open_coda();
    if (d) {
        int downs, pools, starts, kept1 = 0;
        ngot = wrong = 0;
        feed(d, 0, 20, 1, 10);
        hwvideo_close(d);
        CHECK(m.running && m.gdi_stops == 0 && live() > 0, "kept at close: running %d, %d stops, %d pools", m.running, m.gdi_stops, live());
        downs = m.downs; pools = pools_made; starts = m.starts;
        d = open_coda();
        if (d) {
            ngot = wrong = 0;
            r = feed(d, 0, 30, 1, 10);
            CHECK(r == HWVIDEO_EOF && seq_is(0, 30) && !wrong && !m.early_runs, "reopened: %d, %d frames, %d wrong", r, ngot, wrong);
            CHECK(m.downs == downs && pools_made == pools && m.starts == starts, "reopened: %d firmware writes, %d new pools, %d starts",
                  m.downs - downs, pools_made - pools, m.starts - starts);
            hwvideo_close(d);
            kept1 = live();
        }
        /* a larger stream next: new frames (the small ones given back), still right */
        m.w = 432; m.h = 240; m.need = 5;
        pools = pools_made;
        d = open_coda();
        if (d) {
            ngot = wrong = 0;
            r = feed(d, 0, 15, 1, 15);
            CHECK(r == HWVIDEO_EOF && seq_is(0, 15) && !wrong && pools_made > pools && m.downs == downs, "larger after: %d, %d frames, %d wrong, %d new pools",
                  r, ngot, wrong, pools_made - pools);
            hwvideo_close(d);
            CHECK(live() == kept1 + 1, "larger after: the smaller ones given back (%d kept, %d before, one frame more needed)", live(), kept1);
        }
        /* and smaller again: the larger reused */
        m.w = 64; m.h = 48; m.need = 4;
        pools = pools_made;
        d = open_coda();
        if (d) {
            ngot = wrong = 0;
            r = feed(d, 0, 12, 1, 10);
            CHECK(r == HWVIDEO_EOF && seq_is(0, 12) && !wrong && pools_made == pools, "smaller after: %d, %d frames, %d wrong, %d new pools",
                  r, ngot, wrong, pools_made - pools);
            hwvideo_close(d);
        }
        cleaned("reopened");
    }

    /* (hwvideo 0.4) a seek reuses the frames */
    reset_machine();
    d = open_coda();
    if (d) {
        int pools;
        ngot = wrong = 0;
        feed(d, 0, 8, 0, 10);
        hwvideo_flush(d);
        pools = pools_made;
        ngot = 0;
        r = feed(d, 20, 35, 1, 10);
        CHECK(r == HWVIDEO_EOF && seq_is(20, 15) && !wrong && pools_made == pools, "seek, frames reused: %d, %d frames, %d new pools", r, ngot, pools_made - pools);
        hwvideo_close(d);
        cleaned("seek reused");
    }

    /* (hwvideo 0.4) the firmware left running, but the VPU reset meanwhile: loaded again, still right */
    reset_machine();
    d = open_coda();
    if (d) {
        int downs;
        feed(d, 0, 10, 1, 10);
        hwvideo_close(d);
        memset(m.regs, 0, sizeof m.regs); m.running = 0;
        downs = m.downs;
        d = open_coda();
        if (d) {
            ngot = wrong = 0;
            r = feed(d, 0, 20, 1, 10);
            CHECK(r == HWVIDEO_EOF && seq_is(0, 20) && !wrong && m.downs > downs, "reset meanwhile: %d, %d frames, loaded again (%d)", r, ngot, m.downs - downs);
            hwvideo_close(d);
        }
        cleaned("reset meanwhile");
    }

    /* (hwvideo 0.4) ReelHWAccel$CODAKeep 0: stopped and given back at close, as before */
    reset_machine(); setenv("ReelHWAccel$CODAKeep", "0", 1);
    d = open_coda();
    if (d) {
        feed(d, 0, 10, 1, 10);
        hwvideo_close(d);
        CHECK(!m.running && live() == 0 && !stub_live && m.ccgr6 == 0xffffffff, "CODAKeep 0: stopped at close (running %d, %d pools)", m.running, live());
        cleaned("CODAKeep 0");
    }
    unsetenv("ReelHWAccel$CODAKeep");

    /* (hwvideo 0.4) a VPU that stopped answering: nothing kept */
    reset_machine(); m.hang_at = 3;
    d = open_coda();
    if (d) {
        feed(d, 0, 20, 1, 10);
        hwvideo_close(d);
        CHECK(!m.running && live() == 0 && !stub_live, "hung: nothing kept (running %d, %d pools)", m.running, live());
        cleaned("hung, nothing kept");
    }

    rgb_tests(); m.smooth = 0;
    show_tests(); m.smooth = 0;               /* (hwvideo 0.13) */
    mwc_tests();                              /* (after rgb_tests: its first conversion must be the program's first) */                /* (hwvideo 0.7; before HWVTest's -g, so its first conversion is this program's first) */

    /* HWVTest (tools/hwvtest) on the fake: a raw stream split into access units, checked against
       the checksums of the fake's pictures, frames held three at a time (-H) */
    {
        int probe_main(int argc, char **argv);
        char *av[] = { "hwvtest", "-o", "/tmp/coda_test_hwv.out", "-H", "/tmp/coda_test.h264", "/tmp/coda_test.crc", NULL };
        static char rep[8192];
        FILE *f = fopen("/tmp/coda_test.h264", "wb");
        size_t got;
        uint8_t *pb = malloc(64 * 48 * 2);
        for (int i = 0; i < 25; i++) fwrite(au, 1, make_au(i, 10), f);
        fclose(f);
        f = fopen("/tmp/coda_test.crc", "w");
        fprintf(f, "#dimensions 0: 64x48\n");
        for (int i = 0; i < 25; i++) {
            uint8_t *q = pb;
            for (int y = 0; y < 48; y++) for (int x = 0; x < 64; x++) *q++ = pix(i, 0, x, y);
            for (int p = 1; p < 3; p++) for (int y = 0; y < 24; y++) for (int x = 0; x < 32; x++) *q++ = pix(i, p, x, y);
            { uint32_t s1 = 0, s2 = 0; for (uint8_t *z = pb; z < q; z++) { s1 = (s1 + *z) % 65521; s2 = (s2 + s1) % 65521; }
              fprintf(f, "0, %d, %d, 1, %d, 0x%08x\n", i, i, (int)(q - pb), (unsigned)(s2 << 16 | s1)); }
        }
        fclose(f);
        free(pb);
        reset_machine();
        remove("/tmp/coda_test_hwv.out");
        r = probe_main(6, av);
        f = fopen("/tmp/coda_test_hwv.out", "r");
        got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
        rep[got] = 0;
        if (f) fclose(f);
        CHECK(r == 0 && strstr(rep, "25 access units") && strstr(rep, "Decoder: coda") && strstr(rep, "exactly the same: 25, different: 0") &&
              strstr(rep, "Result: OK - every picture exactly as FFmpeg's"), "HWVTest (%d):\n%s", r, rep);
        cleaned("HWVTest");
        {   /* (HWVTest 0.1.20) -B: the first picture held for a GPU kit, where its buffer is written out; not
               deleted (HWVTest$HoldSecs 0), so given back at once */
            char *avb[] = { "hwvtest", "-o", "/tmp/coda_test_hwv.out", "-B", "/tmp/coda_test_hold", "/tmp/coda_test.h264",
                            "/tmp/coda_test.crc", NULL };
            char line[128];
            unsigned base = 0, size = 0, phys = 0, yo = 9, ys = 0, uo = 0, us = 0, vo = 0, vs = 0, w = 0, h = 0;
            int found = 0;
            uint8_t yuvb[64 * 48 * 3 / 2];
            reset_machine();
            remove("/tmp/coda_test_hwv.out"); remove("/tmp/coda_test_hold"); remove("/tmp/coda_test_hold_yuv");
            setenv("HWVTest$HoldSecs", "0", 1);
            r = probe_main(7, avb);
            unsetenv("HWVTest$HoldSecs");
            f = fopen("/tmp/coda_test_hwv.out", "r");
            got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
            rep[got] = 0;
            if (f) fclose(f);
            f = fopen("/tmp/coda_test_hold", "r");
            while (f && fgets(line, sizeof line, f)) {
                sscanf(line, "width %u", &w); sscanf(line, "height %u", &h); sscanf(line, "base &%x", &base);
                sscanf(line, "size %u", &size); sscanf(line, "phys &%x", &phys);
                sscanf(line, "y_offset %u", &yo); sscanf(line, "y_stride %u", &ys); sscanf(line, "u_offset %u", &uo);
                sscanf(line, "u_stride %u", &us); sscanf(line, "v_offset %u", &vo); sscanf(line, "v_stride %u", &vs);
            }
            if (f) fclose(f);
            for (int i = 0; i < nblk; i++)   /* (the buffer the file names: one of the fake's, at its physical address) */
                if (blks[i].p && (uint32_t)(uintptr_t)blks[i].p == base && blks[i].phys == phys && blks[i].size >= size) found = 1;
            CHECK(r == 0 && strstr(rep, "Hold: 64x48 I420 picture held in its buffer") && strstr(rep, "not deleted in 0 s: given back") &&
                  strstr(rep, "exactly the same: 1, different: 0") && strstr(rep, "Result: OK"), "HWVTest -B (%d):\n%s", r, rep);
            CHECK(w == 64 && h == 48 && base && !(base & 4095) && size && !(size & 4095) && found && yo == 0 && ys >= 64 &&
                  uo >= ys * 48 && us >= 32 && vo > uo && vs == us && vo + vs * 24 <= size,
                  "HWVTest -B: the hold file (%ux%u base &%X size %u phys &%X found %d, Y %u/%u U %u/%u V %u/%u)", w, h, base, size, phys,
                  found, yo, ys, uo, us, vo, vs);
            f = fopen("/tmp/coda_test_hold_yuv", "rb");
            got = f ? fread(yuvb, 1, sizeof yuvb, f) : 0;
            if (f) fclose(f);
            {
                int ok = got == sizeof yuvb;
                for (int y = 0; ok && y < 48; y++) for (int x = 0; x < 64; x++) if (yuvb[y * 64 + x] != pix(0, 0, x, y)) ok = 0;
                for (int y = 0; ok && y < 24; y++) for (int x = 0; x < 32; x++)
                    if (yuvb[64 * 48 + y * 32 + x] != pix(0, 1, x, y) || yuvb[64 * 48 + 32 * 24 + y * 32 + x] != pix(0, 2, x, y)) ok = 0;
                CHECK(ok, "HWVTest -B: the picture's I420 file (%u bytes) isn't picture 0", (unsigned)got);
            }
            cleaned("HWVTest -B");
        }
        {   /* (HWVTest 0.1.3) -r 3: three decoders in turn, the firmware loaded once */
            char *av3[] = { "hwvtest", "-o", "/tmp/coda_test_hwv.out", "-r", "3", "/tmp/coda_test.h264", "/tmp/coda_test.crc", NULL };
            reset_machine();
            remove("/tmp/coda_test_hwv.out");
            r = probe_main(7, av3);
            f = fopen("/tmp/coda_test_hwv.out", "r");
            got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
            rep[got] = 0;
            if (f) fclose(f);
            CHECK(r == 0 && strstr(rep, "-- Round 3 of 3") && strstr(rep, "the firmware still running, opened in") && m.starts == 1 &&
                  strstr(rep, "First picture: 64x48, ") && strstr(rep, "Result: OK - every picture exactly as FFmpeg's, every round"),
                  "HWVTest -r 3 (%d, %d starts):\n%s", r, m.starts, rep);
            cleaned("HWVTest -r 3");
        }
        {   /* (HWVTest 0.1.22) -P 864x480 -U: every picture shown by the GPU (the fake RISC3D), in two rectangles; then by the ARM */
            char *avp[] = { "hwvtest", "-o", "/tmp/coda_test_hwv.out", "-P", "864x480", "-U", "/tmp/coda_test.h264", "/tmp/coda_test.crc", NULL };
            for (int way = 0; way < 2; way++) {
                reset_machine();
                memset(&g3, 0, sizeof g3);
                vdu.w = 1280; vdu.h = 720; vdu.stride = 1280 * 4; vdu.log2bpp = 5; vdu.modeflags = 0;
                vdu.base = screen_make((uint32_t)vdu.stride * 720, 0x70000000u);
                if (way) setenv("ReelHWAccel$Show", "cpu", 1);
                now += 200;
                remove("/tmp/coda_test_hwv.out");
                r = probe_main(8, avp);
                unsetenv("ReelHWAccel$Show"); now += 200;
                f = fopen("/tmp/coda_test_hwv.out", "r");
                got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
                rep[got] = 0;
                if (f) fclose(f);
                CHECK(r == 0 && strstr(rep, way ? "0 by the GPU, 0 by IPU2, 25 by the ARM" : "25 by the GPU, 0 by IPU2, 0 by the ARM") &&
                      strstr(rep, "two rectangles") && strstr(rep, "Result: OK") && g3.presents == (way ? 0 : 25),
                      "HWVTest -P %s (%d, %d presents):\n%s", way ? "(the ARM)" : "", r, g3.presents, rep);
                {
                    const char *w = strstr(rep, "worst ");
                    CHECK(w && atoi(w + 6) <= (way ? 2 : 0), "HWVTest -P: the first picture's check: %s", w ? w : "none");
                }
                screen_free(vdu.base);
                cleaned("HWVTest -P");
            }
            memset(&g3, 0, sizeof g3);
        }
        {   /* (HWVTest 0.1.5) -S n on a clip with non-reference pictures: those skipped, the rest FFmpeg's in order */
            char *avs[] = { "hwvtest", "-o", "/tmp/coda_test_hwv.out", "-S", "n", "/tmp/coda_test.h264", "/tmp/coda_test.crc", NULL };
            nonref_every = 3;
            f = fopen("/tmp/coda_test.h264", "wb");
            for (int i = 0; i < 25; i++) fwrite(au, 1, make_au(i, 10), f);
            fclose(f);
            nonref_every = 0;
            reset_machine();
            remove("/tmp/coda_test_hwv.out");
            r = probe_main(7, avs);
            f = fopen("/tmp/coda_test_hwv.out", "r");
            got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
            rep[got] = 0;
            if (f) fclose(f);
            CHECK(r == 0 && strstr(rep, "-S n (non-reference") && strstr(rep, "Skipped: 7 pictures") && strstr(rep, "exactly the same: 18, different: 0") &&
                  strstr(rep, "Result: OK - every picture shown exactly one of FFmpeg's, in order"), "HWVTest -S n (%d):\n%s", r, rep);
            cleaned("HWVTest -S n");
        }
        {   /* (HWVTest 0.1.6) -T 3 -F 4: skipping toggled every 3 access units, fed as a player; pts checked */
            char *avt[] = { "hwvtest", "-o", "/tmp/coda_test_hwv.out", "-T", "3", "-F", "4", "/tmp/coda_test.h264", "/tmp/coda_test.crc", NULL };
            reset_machine(); m.stream_wait = 1; m.skip_lookahead = 1;
            m.busy_delay = 12;                /* (runs long enough to be under way when skipping is turned on or off, as on the ARMX6) */
            remove("/tmp/coda_test_hwv.out");
            r = probe_main(9, avt);
            f = fopen("/tmp/coda_test_hwv.out", "r");
            got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
            rep[got] = 0;
            if (f) fclose(f);
            CHECK(r == 0 && strstr(rep, "First, every picture decoded") && strstr(rep, "pts: 0 of the pictures shown not their own") &&
                  strstr(rep, "Result: OK - every picture shown exactly one of FFmpeg's, in order, with its own pts"),
                  "HWVTest -T 3 -F 4 (%d, %d waits):\n%s", r, m.waited, rep);
            cleaned("HWVTest -T 3 -F 4");
        }
        for (int along = 0; along < 2; along++) {   /* (HWVTest 0.1.9/0.1.16) -g, and -A: converted alongside decoding */
            char *avg[] = { "hwvtest", "-o", "/tmp/coda_test_hwv.out", "-g", "64x48", "-A", "/tmp/coda_test.h264", "/tmp/coda_test.crc", NULL };
            f = fopen("/tmp/coda_test.h264", "wb");
            for (int i = 0; i < 25; i++) fwrite(au, 1, make_au(i, 10), f);
            fclose(f);
            reset_machine();
            remove("/tmp/coda_test_hwv.out");
            if (!along) { avg[5] = avg[6]; avg[6] = avg[7]; avg[7] = NULL; }
            r = probe_main(along ? 8 : 7, avg);
            f = fopen("/tmp/coda_test_hwv.out", "r");
            got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
            rep[got] = 0;
            if (f) fclose(f);
            CHECK(r == 0 && strstr(rep, along ? "RGB (IPU2, alongside decoding): 25 pictures converted to 64x48" :
                                               "RGB (IPU2): 25 pictures converted to 64x48") && !strstr(rep, "RGB: picture") &&
                  ip.tiles == 25 && strstr(rep, "Result: OK"), "HWVTest -g%s (%d, %d tiles):\n%s", along ? " -A" : "", r, ip.tiles, rep);
            cleaned(along ? "HWVTest -g -A" : "HWVTest -g");
        }
        remove("/tmp/coda_test.h264"); remove("/tmp/coda_test.crc"); remove("/tmp/coda_test_hwv.out");
    }

    remove("/tmp/coda_test_fw");
    printf("coda_test%s: %s (%d failures)\n", use_irq ? " --irq" : "", fails ? "FAILED" : "all passed", fails);
    return fails != 0;
}
