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
#include "../../vcdec/vcdec.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- vcdec stood in for: never opens ---- */
void vcdec_config_init(vcdec_config *c) { memset(c, 0, sizeof *c); }
int vcdec_open(vcdec **d, const vcdec_config *c) { (void)d; (void)c; return VCDEC_UNSUPPORTED; }
const char *vcdec_open_error(void) { return "stand-in"; }
void vcdec_close(vcdec *d) { (void)d; }
const char *vcdec_error(const vcdec *d) { (void)d; return ""; }
int vcdec_send(vcdec *d, const void *p, size_t n, int64_t a, int64_t b, unsigned f) { (void)d; (void)p; (void)n; (void)a; (void)b; (void)f; return VCDEC_ERROR; }
int vcdec_send_eos(vcdec *d) { (void)d; return VCDEC_ERROR; }
int vcdec_flush(vcdec *d) { (void)d; return VCDEC_ERROR; }
int vcdec_receive_hold(vcdec *d, vcdec_picture *p, uint8_t *pl[3], int st[3], vcdec_hold **h) { (void)d; (void)p; (void)pl; (void)st; (void)h; return VCDEC_ERROR; }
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
    char why[160];
} m;
static uint32_t now, next_pn;
static int stub_live, pools_made;
typedef struct { uint8_t *p, *dev; uint32_t size, phys; int live, cached; } blk_t;   /* (dev: memory behind the cache) */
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
        while (!next_nal(k, avail, end, &s, &e, &t)) { if (t == 1 || t == 5) { found = 1; break; } k = e; }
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
}

static uint32_t vpu_access(uint32_t off, int write, uint32_t v)
{
    if (!write) {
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
    CHECK(fn == 0x7100, "ARMop &%X", (unsigned)fn);
    m.ccis++;
    for (int i = 0; i < nblk; i++)
        if (blks[i].live && blks[i].cached && start >= (uint32_t)(uintptr_t)blks[i].p && end <= (uint32_t)(uintptr_t)blks[i].p + blks[i].size) {
            memcpy(blks[i].p + (start - (uint32_t)(uintptr_t)blks[i].p), blks[i].dev + (start - (uint32_t)(uintptr_t)blks[i].p), end - start);
            return;
        }
    CHECK(0, "a cache operation on &%08X-&%08X, not a cached pool", (unsigned)start, (unsigned)end);
}

uint32_t hwv_coda_read(uint32_t a)
{
    uint32_t p = a - LOG;
    if (p >= 0x02040000u && p < 0x0207C000u) return vpu_access(p - 0x02040000u, 0, 0);
    if (p == 0x020C4000u + 0x80) return m.ccgr6;
    if (p == 0x020C8000u + 0x140) return m.pmu_core;
    if (p == 0x020C8000u + 0x260) { m.ixs_looked++; return m.digprog; }
    if (p == 0x020D8000u) { uint32_t v = m.src_scr; m.src_scr &= ~4u; return v; }
    CHECK(0, "a read of &%08X", (unsigned)a);
    return 0;
}

void hwv_coda_write(uint32_t a, uint32_t v)
{
    uint32_t p = a - LOG;
    if (a == STUB || a == STUB + 4) { CHECK(stub_live && v == 0xe1a0f00eu, "the pools' handler"); return; }
    if (p >= 0x02040000u && p < 0x0207C000u) { vpu_access(p - 0x02040000u, 1, v); return; }
    if (p == 0x020C4000u + 0x80) { m.ccgr6 = v; return; }
    if (p == 0x020D8000u) {
        if (v & 4) { uint32_t keep = R(0x018) && m.fw_running_before ? 1 : 0; memset(m.regs, 0, sizeof m.regs); m.running = 0; m.pending = 0; (void)keep; }
        m.src_scr = v;
        return;
    }
    CHECK(0, "a write of &%X to &%08X", (unsigned)v, (unsigned)a);
}

_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r)
{
    static _kernel_oserror err = { 1, "fake error" };
    uint32_t *b = (uint32_t *)(uintptr_t)r->r[1];
    switch (n) {
    case 0x42: r->r[0] = (long)(now++); return NULL;
    case 0x1E:
        if (r->r[0] == 18) {                 /* no VCHIQ (not a Pi) nor NativeSupport (not RISC OS on Linux), unless asked */
            const char *nm = (const char *)(uintptr_t)r->r[1];
            return (m.pi && !strcmp(nm, "VCHIQ")) || (m.rol && !strcmp(nm, "NativeSupport")) ? NULL : &err;
        }
        if (r->r[0] == 6) { CHECK(!stub_live, "a second handler"); stub_live = 1; r->r[2] = (long)STUB; return NULL; }
        if (r->r[0] == 7) { CHECK(stub_live, "handler freed twice"); stub_live = 0; return NULL; }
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
    case 0x68:
        if (r->r[0] == 13) { r->r[3] = (long)((uint32_t)r->r[1] + LOG); return NULL; }
        if ((r->r[0] & 0xff) == 12) { r->r[3] = (long)next_pn; next_pn += (uint32_t)r->r[1] >> 12; return NULL; }
        if (r->r[0] == 0xA00) { if (b[1] != 0x8000) return &err; b[0] = 0x100; return NULL; }
        if (r->r[0] == 0x2200) {
            if (b[1] == 0x8000) { b[2] = 0x100000; return NULL; }
            for (int i = 0; i < nblk; i++)
                if (blks[i].live && b[1] >= (uint32_t)(uintptr_t)blks[i].p && b[1] < (uint32_t)(uintptr_t)blks[i].p + blks[i].size) {
                    b[2] = blks[i].phys + (b[1] - (uint32_t)(uintptr_t)blks[i].p);
                    return NULL;
                }
            return &err;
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
            blks[nblk].phys = 0;
            blks[nblk].live = 1; blks[nblk].cached = 0; blks[nblk].dev = NULL;
            r->r[1] = 100 + nblk; r->r[3] = (long)(uintptr_t)blks[nblk].p;
            nblk++; pools_made++;
            return NULL;
        }
        if (k < 0 || k >= nblk || !blks[k].live) { CHECK(0, "OS_DynamicArea %d, area %d", (int)r->r[0], (int)r->r[1]); return &err; }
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
    setenv("ReelHWAccel$CODAFirmware", "/tmp/coda_test_fw", 1);
    setenv("ReelHWAccel$CODACached", "1", 1);   /* (cached frames, the cache model's way, unless a test says not) */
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
    CHECK(!m.early_reads && !m.overlaps && (m.no_armop || m.ccis > 0), "%s: %d results read before the run ended, %d commands over another, %d cache operations",
          what, m.early_reads, m.overlaps, m.ccis);
    CHECK(live() == 0 && !stub_live && !m.running && m.ccgr6 == 0xffffffff && m.gdi_stops >= 1 && m.gdi_stops == m.starts,
          "%s: %d pools left, handler %d, running %d, %d memory-interface stops for %d starts", what, live(), stub_live, m.running,
          m.gdi_stops, m.starts);
}

int main(void)
{
    hwvideo *d;
    hwvideo_caps k;
    hwvideo_config c;
    int r;
    setvbuf(stdout, NULL, _IONBF, 0);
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
        { hwvideo_frame *f = NULL; for (int i = 0; i < 20 && m.pending != 3; i++) if (hwvideo_receive(d, &f) == HWVIDEO_OK) hwvideo_frame_release(f); }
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
        remove("/tmp/coda_test.h264"); remove("/tmp/coda_test.crc"); remove("/tmp/coda_test_hwv.out");
    }

    remove("/tmp/coda_test_fw");
    printf("coda_test: %s (%d failures)\n", fails ? "FAILED" : "all passed", fails);
    return fails != 0;
}
