/*
 * codaprobe_test - CODAProbe (tools/codaprobe) against a fake i.MX6: the
 * CCM's VPU gate, ANATOP's VDDPU and DIGPROG, SRC's VPU reset, and a fake
 * CODA960 that keeps what's downloaded to its own memory, starts only when
 * that and the code in memory are what Linux's coda driver would have put
 * there, and answers FIRMWARE_GET. (0.02) It also "decodes": SEQ_INIT,
 * SET_FRAME_BUF and PIC_RUN are refused unless the registers and buffers
 * are as Linux's coda-bit.c sets them; each slice in the stream is a
 * picture, shown `delay` runs later, and the rotator writes the picture
 * the run before said was next (a pattern from its number), as the real
 * one. A frame still flagged for display (FRM_DIS_FLG) is never decoded
 * into, so a program that doesn't free frames runs out of them.
 *
 * Part of riscos-reelhwaccel (tests/host). GPL version 2.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"

int probe_main(int argc, char **argv);

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- the fake machine ---- */
#define LOG_CCM 0x40000000u                  /* OS_Memory 13's answers: phys + this */
static struct {
    uint32_t digprog, ccgr6, pmu_core, src_scr, gpc_cntr;
    int map_refused;
    /* the VPU */
    uint16_t isram[2048];
    uint32_t regs[0x2000 / 4];
    int running, answers, never_answers;
    uint32_t vernum;
    const uint16_t *native;                  /* the firmware's instructions, in their own order */
    uint32_t native_n;                       /* (halfwords) */
    /* counts */
    int vpu_reads, vpu_writes, ccm_writes, resets, gated_access, unpowered_access, downs, starts, gets, stops;
    int bad_image;
    /* (0.02) decoding */
    uint32_t w, h, crop_lr, crop_tb, need;    /* what SEQ_INIT reports */
    int delay, npics, seq_ok, fb_ok, next_pic, shown_pics, pending_disp, swap_at, fail_pic, hang_at, bus_stuck;
    int frame_pic[32], frame_content[32];     /* the picture in each frame (-1), and what's drawn in it */
    uint32_t fy[32], ysize, w16, h16;
    int seq_inits, set_frames, pic_runs, seq_ends, refused, rot_writes, gdi_stops, bad_gdi, no_free;
    char why[160];
} m;
static uint32_t now;                          /* OS_ReadMonotonicTime: one cs a call */

typedef struct { void *p; uint32_t phys, size; int live, pool; } blk_t;
static blk_t blks[40];
static int nblk, no_pci;
/* (0.02) pools: Physical Memory Pool dynamic areas; PCI_RAMAlloc limited (pci_limit bytes in all, 0 = none) */
static int no_pmp, scattered, stub_live, stub_words, bad_map, pools_made, pci_refused;
static uint32_t pci_limit, pci_used, next_pn;
#define STUB 0x07000000u

static const uint16_t *mem_at(uint32_t phys, uint32_t n)
{
    for (int i = 0; i < nblk; i++)
        if (blks[i].live && phys >= blks[i].phys && phys + n <= blks[i].phys + blks[i].size)
            return (const uint16_t *)((uint8_t *)blks[i].p + (phys - blks[i].phys));
    return NULL;
}

/* the BIT processor started: ISRAM must hold the first 2048 instructions in
   their own order, and the code buffer the whole image in memory order */
static void vpu_start(void)
{
    uint32_t code = m.regs[0x100 / 4];
    const uint16_t *d = mem_at(code, m.native_n * 2);
    int ok = d != NULL && m.regs[0x118 / 4] && mem_at(m.regs[0x118 / 4], 204 * 1024);
    m.starts++;
    for (uint32_t i = 0; ok && i < 2048; i++) ok = m.isram[i] == m.native[i];
    for (uint32_t i = 0; ok && i < m.native_n; i++) ok = d[i] == m.native[(i & ~3u) + 3 - (i & 3)];
    m.bad_image = !ok;
    m.running = ok;
    m.regs[0x018 / 4] = ok ? 0x2a4 : 0;
}

static uint8_t *mem_w(uint32_t phys, uint32_t n) { return (uint8_t *)(uintptr_t)mem_at(phys, n); }

static uint8_t pix(int pic, int plane, int x, int y)
{
    return (uint8_t)(plane == 0 ? pic * 13 + x * 3 + y * 5 : plane == 1 ? pic * 7 + x + y * 2 : pic * 11 + x * 2 + y);
}

#define R(o) m.regs[(o) / 4]
static int refuse(const char *why)
{
    if (!m.refused++) snprintf(m.why, sizeof m.why, "%s", why);
    return -1;
}

/* the stream's NAL units between the read and write pointers */
static void scan_stream(int *sps, int *slices)
{
    uint32_t rdp = R(0x120), wrp = R(0x124);
    const uint8_t *p = mem_w(rdp, wrp - rdp);
    *sps = *slices = 0;
    if (!p || wrp <= rdp) return;
    for (uint32_t i = 0; i + 3 < wrp - rdp; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            int t = p[i + 3] & 31;
            if (t == 7) (*sps)++;
            if (t == 1 || t == 5) (*slices)++;
        }
}

static int context_ok(void)     /* coda_command_async's registers */
{
    if (R(0x16c) != 0 || R(0x178) != 0 || R(0x168) != 0) return refuse("not H.264 decode, instance 0");
    if (R(0x110) != 0x1000) return refuse("FRAME_MEM_CTRL not BWB, linear, planar");
    if (!mem_at(R(0x104), 80 * 1024 + 512 * 1024)) return refuse("no work buffer (80 KB + 512 KB)");
    if (R(0x10a0) != 1 || R(0x10ac) != 0) return refuse("GDI write protection not cleared");
    return 0;
}

static void seq_init(void)
{
    int sps, slices;
    m.seq_inits++;
    R(0x1c0) = 0;
    if (context_ok()) return;
    if (R(0x114) != 1) { refuse("SEQ_INIT without the escape flag"); return; }
    if (!mem_at(R(0x180), R(0x184) * 1024) || R(0x120) != R(0x180) || R(0x124) <= R(0x120) ||
        R(0x124) > R(0x180) + R(0x184) * 1024) { refuse("stream buffer or pointers wrong"); return; }
    if (R(0x188) != 2 || R(0x19c) != 0 || R(0x1a0) != 512) { refuse("SEQ_OPTION/MV_EN/SPP_CHUNK not Linux's"); return; }
    scan_stream(&sps, &slices);
    if (!sps) { R(0x1e0) = 0x2000; return; }     /* no SPS: failed, as the i.MX6's error */
    m.npics = slices;
    m.w16 = (m.w + 15) & ~15u; m.h16 = (m.h + 15) & ~15u; m.ysize = m.w16 * m.h16;
    R(0x1c0) = 1;
    R(0x1c4) = m.w << 16 | m.h;
    R(0x1cc) = m.need;
    R(0x1d8) = m.crop_lr; R(0x1dc) = m.crop_tb;
    R(0x1ec) = 40u << 8 | 100;
    m.seq_ok = 1; m.next_pic = m.shown_pics = 0; m.pending_disp = -1;
    for (int i = 0; i < 32; i++) m.frame_pic[i] = -1;
}

static void set_frame_buf(void)
{
    const uint32_t *pb = (const uint32_t *)mem_at(R(0x108), 10 * 1024);
    uint32_t n = R(0x180), ys = m.ysize, sz = ys + ys / 2 + ys / 4;
    m.set_frames++;
    if (!m.seq_ok || context_ok()) { if (!m.seq_ok) refuse("SET_FRAME_BUF before SEQ_INIT"); return; }
    if (!pb) { refuse("no parameter buffer"); return; }
    if (n < m.need || n > 19) { refuse("wrong number of frames"); return; }
    if (R(0x184) != m.w16) { refuse("frame stride not the width rounded to 16"); return; }
    if (!mem_at(R(0x188), R(0x18c) * 1024) || R(0x18c) != ((m.w16 / 16) * (m.h16 / 16) * 3200 / 8 + 512) / 1024) { refuse("slice buffer"); return; }
    if (R(0x190) || R(0x194) || R(0x198) || R(0x19c) || R(0x1a0) || R(0x1a4)) { refuse("on-chip RAM addresses set"); return; }
    if (R(0x1bc) != 0xffffffffu || R(0x1a8) != 0x20262024 || R(0x1ac) != 0x02200808) { refuse("delay/frame cache not Linux's"); return; }
    if (R(0x1b8) != ((120u * 68) << 16 | 120u << 8 | 68u)) { refuse("max decode size"); return; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t y = pb[(i * 3) ^ 1], cb = pb[(i * 3 + 1) ^ 1], cr = pb[(i * 3 + 2) ^ 1], mv = pb[(96 + i) ^ 1];
        if (!mem_at(y, sz) || cb != y + ys || cr != cb + ys / 4 || mv != cr + ys / 4) { refuse("a frame's addresses (parameter buffer)"); return; }
        m.fy[i] = y;
    }
    m.fb_ok = (int)n;
}

static void write_picture(int pic, uint32_t ay, uint32_t acb, uint32_t acr, uint32_t stride)
{
    uint8_t *y = mem_w(ay, stride * m.h16), *cb = mem_w(acb, stride / 2 * m.h16 / 2), *cr = mem_w(acr, stride / 2 * m.h16 / 2);
    if (!y || !cb || !cr) { refuse("rotator output not in memory"); return; }
    for (uint32_t j = 0; j < m.h16; j++) for (uint32_t i = 0; i < m.w16; i++) y[j * stride + i] = pix(pic, 0, (int)i, (int)j);
    for (uint32_t j = 0; j < m.h16 / 2; j++)
        for (uint32_t i = 0; i < m.w16 / 2; i++) {
            cb[j * stride / 2 + i] = pix(pic, 1, (int)i, (int)j);
            cr[j * stride / 2 + i] = pix(pic, 2, (int)i, (int)j);
        }
    m.rot_writes++;
}

/* returns -1 for a hang (busy kept) */
static int pic_run(void)
{
    uint32_t dis = R(0x150);
    int frame = -1, show;
    m.pic_runs++;
    R(0x1d8) = 0;
    if (!m.fb_ok || context_ok()) { if (!m.fb_ok) refuse("PIC_RUN before SET_FRAME_BUF"); return 0; }
    if (m.hang_at && m.pic_runs == m.hang_at) return -1;
    if (!(R(0x114) & 4)) { refuse("PIC_RUN without the stream-end flag (whole clip queued)"); return 0; }
    for (int i = 0; i < 16; i++) if (R(0x1800 + 4 * i) != 0x4040 || R(0x1850 + 4 * i) != 0x4040) m.bad_gdi++;
    for (int i = 0; i < 4; i++) if (R(0x1840 + 4 * i) != 0x4040) m.bad_gdi++;
    if (R(0x1890) != 0) m.bad_gdi++;
    if (m.bad_gdi) { refuse("GDI not set linear"); return 0; }
    if (R(0x184) != 19 || R(0x180) != 0x10 || R(0x194) != 1u << 10 || R(0x1b8) != m.w16 || R(0x140) != 0 ||
        R(0x198) || R(0x1a0) || R(0x1a4)) { refuse("PIC_RUN registers not Linux's"); return 0; }
    if (R(0x18c) != R(0x188) + m.ysize || R(0x190) != R(0x18c) + m.ysize / 4) { refuse("rotator planes"); return 0; }
    /* the rotator: the picture the run before said was next */
    if (m.pending_disp >= 0) write_picture(m.frame_content[m.pending_disp], R(0x188), R(0x18c), R(0x190), R(0x1b8));
    if (m.next_pic < m.npics) {
        for (int i = 0; i < m.fb_ok && frame < 0; i++) if (!(dis >> i & 1)) frame = i;
        if (frame < 0) { m.no_free++; R(0x1dc) = (uint32_t)-1; R(0x1c4) = (uint32_t)-3; return 0; }
        m.frame_pic[frame] = m.frame_content[frame] = m.next_pic;
        if (m.swap_at && m.next_pic == m.swap_at) m.frame_content[frame] = m.swap_at + 1;
        if (m.swap_at && m.next_pic == m.swap_at + 1) m.frame_content[frame] = m.swap_at;
        dis |= 1u << frame;
        R(0x1cc) = m.next_pic ? 1 : 0;
        m.next_pic++;
    }
    R(0x150) = dis;
    R(0x1dc) = (uint32_t)frame;
    R(0x1c8) = 0;
    R(0x1d8) = (m.fail_pic && m.next_pic == m.fail_pic) ? 0 : 1;
    show = -1;
    if (m.shown_pics < m.npics && (m.next_pic >= m.npics || m.next_pic - m.shown_pics > m.delay)) {
        for (int i = 0; i < m.fb_ok; i++)
            if ((dis >> i & 1) && m.frame_pic[i] == m.shown_pics) { show = i; break; }
        m.shown_pics++;
    } else if (m.shown_pics < m.npics) show = -3;
    R(0x1c4) = (uint32_t)show;
    m.pending_disp = show;
    return 0;
}

static uint32_t vpu_access(uint32_t off, int write, uint32_t v)
{
    if ((m.ccgr6 & (3u << 14)) == 0) m.gated_access++;
    if (((m.pmu_core >> 9) & 0x1f) == 0) m.unpowered_access++;
    if (!write) {
        m.vpu_reads++;
        if (off == 0x10f4) return (m.regs[0x10f0 / 4] == 0x11 && !m.bus_stuck) ? 0x77 : 0;
        return off < 0x2000 ? m.regs[off / 4] : 0;
    }
    m.vpu_writes++;
    if (off == 0x004) { m.downs++; if ((v >> 16) < 2048) m.isram[v >> 16] = (uint16_t)v; return 0; }
    if (off >= 0x2000) return 0;
    m.regs[off / 4] = v;
    if (off == 0x10f0 && v == 0x11) m.gdi_stops++;
    if (off == 0x000) {
        if (v & 1) vpu_start();
        else if (m.running) { m.running = 0; m.stops++; }
    }
    if (off == 0x000 && !(v & 1)) m.regs[0x018 / 4] = m.running ? m.regs[0x018 / 4] : 0;
    if (off == 0x164 && v == 0xf) {
        m.gets++;
        if (m.running && m.regs[0x160 / 4] == 1 && !m.never_answers) {
            m.regs[0x1c0 / 4] = m.vernum;
            m.regs[0x1c4 / 4] = 570732;
            m.regs[0x160 / 4] = 0;
            m.answers++;
        }
    }
    if (off == 0x164 && v >= 1 && v <= 4 && m.running && m.regs[0x160 / 4] == 1) {
        int hang = 0;
        if (v == 1) seq_init();
        else if (v == 2) m.seq_ends++;
        else if (v == 3) hang = pic_run();
        else set_frame_buf();
        if (!hang) m.regs[0x160 / 4] = 0;
    }
    return 0;
}

uint32_t coda_svc_read(uint32_t a)
{
    uint32_t p = a - LOG_CCM;
    if (p >= 0x02040000u && p < 0x02040000u + 0x3C000u) return vpu_access(p - 0x02040000u, 0, 0);
    if (p == 0x020C4000u + 0x80) return m.ccgr6;
    if (p == 0x020C4000u + 0x18) return 0x00820324;
    if (p == 0x020C4000u + 0x24) return 0x00490b00;
    if (p == 0x020C8000u + 0x140) return m.pmu_core;
    if (p == 0x020C8000u + 0x260) return m.digprog;
    if (p == 0x020D8000u) { uint32_t v = m.src_scr; m.src_scr &= ~4u; return v; }   /* (self-clearing) */
    if (p == 0x020DC000u) return m.gpc_cntr;
    if (p == 0x020DC000u + 0x260) return 0;
    CHECK(0, "a read of physical &%08X", (unsigned)p);
    return 0;
}

void coda_svc_write(uint32_t a, uint32_t v)
{
    if (a == STUB || a == STUB + 4) { CHECK(v == 0xe1a0f00eu && stub_live, "the pools' handler"); stub_words++; return; }
    uint32_t p = a - LOG_CCM;
    if (p >= 0x02040000u && p < 0x02040000u + 0x3C000u) { vpu_access(p - 0x02040000u, 1, v); return; }
    if (p == 0x020C4000u + 0x80) { m.ccgr6 = v; m.ccm_writes++; return; }
    if (p == 0x020D8000u) {
        if (v & 4) {                          /* the VPU reset: its registers cleared, ISRAM kept (as Linux says) */
            m.resets++;
            memset(m.regs, 0, sizeof m.regs);
            for (int i = 0x1800 / 4; i <= 0x1890 / 4; i++) m.regs[i] = 0xdeadbeef;   /* the GDI's maps: junk */
            if (m.running) m.stops++;
            m.running = 0;
        }
        m.src_scr = v;
        return;
    }
    CHECK(0, "a write of &%X to physical &%08X", (unsigned)v, (unsigned)p);
}

void coda_svc_copy(void *dst, const void *src, uint32_t n) { memcpy(dst, src, n); }

_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r)
{
    static _kernel_oserror err = { 0, "fake error" };
    switch (n) {
    case 0x42: r->r[0] = (long)(now++); return NULL;
    case 0x29:                                /* OS_FSControl 37: made whole (here: a prefix, to see it used) */
        if (r->r[0] == 37) {
            const char *nm = (const char *)r->r[1];   /* "<T>" stands for a system variable: /tmp */
            if (!strncmp(nm, "<T>", 3)) snprintf((char *)r->r[2], (size_t)r->r[5], "/tmp%s", nm + 3);
            else snprintf((char *)r->r[2], (size_t)r->r[5], "%s", nm);
            r->r[5] = 100;
            return NULL;
        }
        break;
    case 0x1E:                                /* OS_Module 6/7: the pools' handler */
        if (r->r[0] == 6) { CHECK(!stub_live, "a second handler"); stub_live = 1; r->r[2] = (long)STUB; return NULL; }
        if (r->r[0] == 7) { CHECK(stub_live && (uint32_t)r->r[2] == STUB, "handler freed"); stub_live = 0; return NULL; }
        break;
    case 0x6E: return NULL;                   /* OS_SynchroniseCodeAreas */
    case 0x66: {                              /* OS_DynamicArea: pools */
        uint32_t *l = (uint32_t *)(uintptr_t)r->r[2];
        int k = (int)r->r[1] - 100;
        if (r->r[0] == 0) {
            if (no_pmp) return &err;
            CHECK((uint32_t)r->r[4] == (1u << 20 | 1u << 8 | 1u << 7) && (uint32_t)r->r[6] == STUB && stub_live,
                  "a pool not as hevcdec's");
            if (nblk >= 40) return &err;
            blks[nblk].size = (uint32_t)r->r[9] << 12;
            blks[nblk].p = aligned_alloc(4096, blks[nblk].size);
            blks[nblk].phys = 0xF0000000u;    /* (no pages yet) */
            blks[nblk].live = 1; blks[nblk].pool = 1;
            r->r[1] = 100 + nblk; r->r[3] = (long)(uintptr_t)blks[nblk].p;
            nblk++; pools_made++;
            return NULL;
        }
        if (k < 0 || k >= nblk || !blks[k].live || !blks[k].pool) { CHECK(0, "OS_DynamicArea %d, area %d", (int)r->r[0], (int)r->r[1]); return &err; }
        if (r->r[0] == 21) {
            if (l[1] == 0xFFFFFFFFu) return NULL;   /* released */
            for (int j = 0; j < (int)r->r[3]; j++) CHECK(l[3 * j + 1] == l[1] + (uint32_t)j && (l[3 * j + 2] & 1u << 15), "pages claimed");
            blks[k].phys = l[1] << 12;
            return NULL;
        }
        if (r->r[0] == 22) {
            if (l[1] == 0xFFFFFFFFu) return NULL;   /* unmapped */
            for (int j = 0; j < (int)r->r[3]; j++) if (l[3 * j + 2] != (1u << 15 | 1u << 5)) bad_map++;
            return NULL;
        }
        if (r->r[0] == 1) { blks[k].live = 0; free(blks[k].p); return NULL; }
        break;
    }
    case 0x51: r->r[0] = 4096; r->r[1] = 0x100000; return NULL;      /* OS_ReadMemMapInfo */
    case 0x68:
        if ((r->r[0] & 0xff) == 12) {         /* contiguous pages: from page &30000 on */
            CHECK((uint32_t)r->r[1] != 0, "OS_Memory 12 for no pages");
            r->r[3] = (long)next_pn;
            next_pn += (uint32_t)r->r[1] >> 12;
            return NULL;
        }
        if (r->r[0] == 0x3100) {              /* page numbers to logical and physical: none in use */
            uint32_t *b = (uint32_t *)(uintptr_t)r->r[1];
            for (long e = 0; e < r->r[2]; e++, b += 3) { b[1] = 0xFAFF8000u; b[2] = b[0] << 12; }
            return NULL;
        }
        if (r->r[0] == (1 << 9 | 1 << 11)) {  /* logical to page number: only the page at &8000 */
            uint32_t *b = (uint32_t *)(uintptr_t)r->r[1];
            if (b[1] != 0x8000) return &err;
            b[0] = 0x100;
            return NULL;
        }
        if (r->r[0] == 0x2200) {              /* logical to physical (the program's page at &8000: &100000) */
            uint32_t *b = (uint32_t *)(uintptr_t)r->r[1];
            if (b[1] == 0x8000) { b[2] = 0x100000; return NULL; }
            for (int i = 0; i < nblk; i++)
                if (blks[i].live && blks[i].pool && b[1] >= (uint32_t)(uintptr_t)blks[i].p &&
                    b[1] < (uint32_t)(uintptr_t)blks[i].p + blks[i].size) {
                    b[2] = blks[i].phys + (b[1] - (uint32_t)(uintptr_t)blks[i].p);
                    if (scattered && b[1] - (uint32_t)(uintptr_t)blks[i].p) b[2] += 0x10000;   /* (not contiguous after all) */
                    return NULL;
                }
            return &err;
        }
        if (r->r[0] == 13) {
            if (m.map_refused) return &err;
            r->r[3] = (long)((uint32_t)r->r[1] + LOG_CCM);
            return NULL;
        }
        break;
    case 0x39:
        if (no_pci) return &err;
        r->r[0] = !strcmp((const char *)r->r[1], "PCI_RAMAlloc") ? 0x50390 : 0x50391;
        return NULL;
    case 0x50390:
        CHECK(nblk < 40, "too many allocations");
        if (nblk >= 40) return &err;
        if (pci_limit && pci_used + (uint32_t)r->r[0] > pci_limit) { pci_refused++; r->r[0] = 0; return NULL; }
        pci_used += (uint32_t)r->r[0];
        blks[nblk].pool = 0;
        blks[nblk].size = (uint32_t)r->r[0];
        blks[nblk].p = aligned_alloc(4096, (blks[nblk].size + 4095) & ~4095u);
        blks[nblk].phys = 0x18000000u + (uint32_t)nblk * 0x400000u;
        blks[nblk].live = 1;
        r->r[0] = (long)(uintptr_t)blks[nblk].p;
        r->r[1] = (long)blks[nblk].phys;
        nblk++;
        return NULL;
    case 0x50391:
        CHECK(!m.running, "memory given back while the VPU runs");
        for (int i = 0; i < nblk; i++)
            if (blks[i].live && !blks[i].pool && blks[i].p == (void *)(uintptr_t)r->r[0]) {
                blks[i].live = 0; free(blks[i].p); pci_used -= blks[i].size; return NULL;
            }
        CHECK(0, "PCI_RAMFree of a block not allocated");
        return &err;
    }
    CHECK(0, "SWI &%X", n);
    return &err;
}

static int live(void) { int n = 0; for (int i = 0; i < nblk; i++) n += blks[i].live; return n; }

static void reset_machine(void)
{
    memset(&m, 0, sizeof m);
    m.digprog = 0x00630005;
    m.ccgr6 = 0xffffffff;
    m.pmu_core = (0x16u << 9) | 0x16u | (0x16u << 18);
    m.vernum = 0xf0203101;
    nblk = 0; no_pci = 0;
    no_pmp = scattered = stub_live = stub_words = bad_map = pools_made = pci_refused = 0;
    pci_limit = pci_used = 0; next_pn = 0x30000;
    m.w = 64; m.h = 48; m.need = 4; m.delay = 2;
}

/* a firmware file: the "MX" header, then 3,000 instructions (the first &E40E) */
static uint16_t ins[3000];
static void make_firmware(const char *name, int header, int native)
{
    FILE *f = fopen(name, "wb");
    for (int i = 0; i < 3000; i++) ins[i] = (uint16_t)(i == 0 ? 0xe40e : (i * 2654435761u) >> 16);
    if (header) fwrite("MX\0\0zzzzzzzzzzzz", 1, 16, f);
    if (native) fwrite(ins, 2, 3000, f);
    else {                                    /* already in memory order */
        uint16_t d[3000];
        for (int i = 0; i < 3000; i++) d[i] = ins[(i & ~3) + 3 - (i & 3)];
        fwrite(d, 2, 3000, f);
    }
    fclose(f);
    m.native = ins;
    m.native_n = 3000;
}

/* (0.02) a stream: an SPS and PPS (unless no_sps), then n slices, each
   padded (as Annex B with start codes) */
#define CLIP "/tmp/codaprobe_clip.h264"
#define CRC "/tmp/codaprobe_clip.crc"
#define OUT "/tmp/codaprobe_clip.yuv"
static void make_clip(const char *name, int n, int sps)
{
    FILE *f = fopen(name, "wb");
    static const uint8_t ps[] = { 0, 0, 0, 1, 0x67, 0x64, 0, 0x28, 0xac, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80 };
    if (sps) fwrite(ps, 1, sizeof ps, f);
    for (int i = 0; i < n; i++) {
        uint8_t sl[64] = { 0, 0, 0, 1, (uint8_t)(i ? 0x41 : 0x65), 0x88 };
        for (int k = 6; k < 64; k++) sl[k] = (uint8_t)(0x80 | k);
        fwrite(sl, 1, sizeof sl, f);
    }
    fclose(f);
}

/* FFmpeg's framecrc of the fake's pictures (the visible w x h at the top
   left), picture `bad` given a wrong checksum */
static uint32_t adler_t(uint32_t a, const uint8_t *p, size_t n)
{
    uint32_t s1 = a & 0xFFFF, s2 = a >> 16;
    while (n--) { s1 = (s1 + *p++) % 65521; s2 = (s2 + s1) % 65521; }
    return s2 << 16 | s1;
}
static void make_crc(const char *name, int n, int w, int h, int bad)
{
    FILE *f = fopen(name, "w");
    uint8_t *b = malloc((size_t)w * h * 2);
    fprintf(f, "#tb 0: 1/25\n#media_type 0: video\n#codec_id 0: rawvideo\n#dimensions 0: %dx%d\n", w, h);
    for (int i = 0; i < n; i++) {
        uint8_t *d = b;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) *d++ = pix(i, 0, x, y);
        for (int pl = 1; pl < 3; pl++)
            for (int y = 0; y < (h + 1) / 2; y++) for (int x = 0; x < (w + 1) / 2; x++) *d++ = pix(i, pl, x, y);
        fprintf(f, "0, %10d, %10d, 1, %8d, 0x%08x\n", i, i, (int)(d - b), (unsigned)(adler_t(0, b, (size_t)(d - b)) + (i == bad)));
    }
    free(b);
    fclose(f);
}

static char rep[8192];
static int run(const char *opts)
{
    char *argv[16], o[256];
    int n = 0, r;
    FILE *f;
    size_t got;
    argv[n++] = "codaprobe"; argv[n++] = "-o"; argv[n++] = "/tmp/codaprobe_test.out";
    snprintf(o, sizeof o, "%s", opts);
    for (char *t = strtok(o, " "); t && n < 14; t = strtok(NULL, " ")) argv[n++] = t;
    argv[n] = NULL;
    remove("/tmp/codaprobe_test.out");
    r = probe_main(n, argv);
    f = fopen("/tmp/codaprobe_test.out", "r");
    got = f ? fread(rep, 1, sizeof rep - 1, f) : 0;
    rep[got] = 0;
    if (f) fclose(f);
    return r;
}

int main(void)
{
    int r;
    const char *fw = "/tmp/codaprobe_fw.bin";

    /* looking only: nothing written anywhere */
    reset_machine();
    r = run("");
    CHECK(r == 0 && strstr(rep, "Chip: i.MX6 Quad/Dual, silicon revision 1.5") && strstr(rep, "the VPU's gate on") &&
          strstr(rep, "VDDPU on") && strstr(rep, "Firmware isn't running") && strstr(rep, "Result: OK - looked at") &&
          m.vpu_writes == 0 && m.ccm_writes == 0 && m.vpu_reads > 0, "look (%d, %d VPU writes, %d CCM):\n%s", r,
          m.vpu_writes, m.ccm_writes, rep);

    /* not an i.MX6: nothing but DIGPROG read */
    reset_machine(); m.digprog = 0;
    r = run("");
    CHECK(r == 1 && strstr(rep, "Result: not an i.MX6") && m.vpu_reads == 0, "not an i.MX6 (%d):\n%s", r, rep);

    /* the PU domain off: the VPU never touched */
    reset_machine(); m.pmu_core = 0x16;
    r = run("-c");
    CHECK(r == 1 && strstr(rep, "VDDPU OFF") && strstr(rep, "Result: VPU unpowered") && m.vpu_reads == 0 && m.ccm_writes == 0,
          "unpowered (%d):\n%s", r, rep);

    /* the clock off: not without -c; with -c, on for the probe and off again */
    reset_machine(); m.ccgr6 = 0xffff3fff;
    r = run("");
    CHECK(r == 1 && strstr(rep, "the VPU's gate OFF") && strstr(rep, "run again with -c") && m.vpu_reads == 0,
          "gated (%d):\n%s", r, rep);
    reset_machine(); m.ccgr6 = 0xffff3fff;
    r = run("-c");
    CHECK(r == 0 && strstr(rep, "turned on for the probe") && m.vpu_reads > 0 && !m.gated_access && m.ccgr6 == 0xffff3fff &&
          m.ccm_writes == 2, "-c (%d, gate &%08X, %d writes, %d gated):\n%s", r, (unsigned)m.ccgr6, m.ccm_writes,
          m.gated_access, rep);

    /* firmware loaded (native order, with the header): started, asked, stopped, memory given back */
    reset_machine();
    make_firmware(fw, 1, 1);
    r = run("-f /tmp/codaprobe_fw.bin");
    CHECK(r == 0 && m.starts == 1 && !m.bad_image && m.answers == 1 && m.downs == 2048 && !m.running && m.resets == 2 &&
          strstr(rep, "native order") && strstr(rep, "product &F020 (CODA960), version 3.1.1, code revision 570732") &&
          strstr(rep, "Result: OK - the firmware ran") && strstr(rep, "Stopped: PC &0") && live() == 0 && !m.gated_access,
          "firmware (%d, %d starts, bad %d, %d answers, %d downs, running %d, %d resets, %d live):\n%s", r, m.starts,
          m.bad_image, m.answers, m.downs, m.running, m.resets, live(), rep);

    /* already in memory order, no header, no resets (-n) */
    reset_machine();
    make_firmware(fw, 0, 0);
    r = run("-f /tmp/codaprobe_fw.bin -n");
    CHECK(r == 0 && !m.bad_image && m.answers == 1 && m.resets == 0 && strstr(rep, "already in memory order") && live() == 0,
          "firmware in memory order (%d, bad %d, %d resets):\n%s", r, m.bad_image, m.resets, rep);

    /* the firmware never answers: a second, then stopped and given back */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.never_answers = 1;
    r = run("-f /tmp/codaprobe_fw.bin");
    CHECK(r == 1 && strstr(rep, "No answer to FIRMWARE_GET in 1 s") && !m.running && live() == 0 &&
          strstr(rep, "Result: the firmware didn't start"), "no answer (%d, running %d, %d live):\n%s", r, m.running,
          live(), rep);

    /* the wrong product: said */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.vernum = 0xf0122000;
    r = run("-f /tmp/codaprobe_fw.bin");
    CHECK(r == 1 && strstr(rep, "product &F012 (not a CODA960)") && live() == 0, "wrong product (%d):\n%s", r, rep);

    /* firmware already running (something else loaded it): -g asks; -f refuses, -F loads */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.running = 1; m.regs[0x018 / 4] = 0x1234;
    r = run("-g");
    CHECK(r == 0 && strstr(rep, "is running (something has loaded it)") && strstr(rep, "version 3.1.1") && m.answers == 1 &&
          m.running && strstr(rep, "(firmware already running)"), "running, -g (%d):\n%s", r, rep);
    r = run("-f /tmp/codaprobe_fw.bin");
    CHECK(r == 1 && strstr(rep, "seems to be running already (PC &1234)") && m.starts == 0 && m.running && live() == 0,
          "running, -f (%d, %d starts):\n%s", r, m.starts, rep);
    r = run("-f /tmp/codaprobe_fw.bin -F");
    CHECK(r == 0 && m.starts == 1 && !m.bad_image && !m.running && live() == 0, "running, -F (%d):\n%s", r, rep);

    /* no PCI memory: said, nothing started */
    reset_machine();
    make_firmware(fw, 1, 1);
    no_pci = 1;
    r = run("-f /tmp/codaprobe_fw.bin");
    CHECK(r == 1 && strstr(rep, "No PCI_RAMAlloc memory") && m.starts == 0, "no PCI memory (%d):\n%s", r, rep);

    /* not a firmware file */
    reset_machine();
    { FILE *f = fopen(fw, "wb"); fwrite("tiny", 1, 4, f); fclose(f); }
    r = run("-f /tmp/codaprobe_fw.bin");
    CHECK(r == 1 && strstr(rep, "doesn't look like CODA firmware") && m.starts == 0, "not firmware (%d):\n%s", r, rep);

    /* ---- (0.02) decoding ---- */
    /* 64x48, 20 pictures shown 2 runs late, 4 frames: every picture right,
       each frame freed after it's copied out, SEQ_END, all given back */
    reset_machine();
    make_firmware(fw, 1, 1);
    make_clip(CLIP, 20, 1);
    make_crc(CRC, 20, 64, 48, -1);
    r = run("-f <T>/codaprobe_fw.bin -d <T>/codaprobe_clip.h264 -k <T>/codaprobe_clip.crc -w " OUT);   /* (names made whole first) */
    CHECK(r == 0 && !m.refused && m.seq_inits == 1 && m.set_frames == 1 && m.pic_runs == 23 && m.rot_writes == 20 &&
          m.seq_ends == 1 && !m.no_free && !m.running && live() == 0 && m.gdi_stops == 1 &&
          strstr(rep, "SEQ_INIT in") && strstr(rep, "64x48 (shown 64x48 at 0,0), profile 100, level 40, 4 frames needed") &&
          strstr(rep, "exactly the same: 20, different: 0, missing: 0") && strstr(rep, "Result: OK - every picture exactly as FFmpeg's"),
          "decode (%d, refused %d '%s', %d seq, %d set, %d runs, %d rot, %d ends, %d no free, %d live):\n%s", r, m.refused, m.why,
          m.seq_inits, m.set_frames, m.pic_runs, m.rot_writes, m.seq_ends, m.no_free, live(), rep);
    { FILE *f = fopen(OUT, "rb"); long n = 0; if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fclose(f); }
      CHECK(n == 20 * (64 * 48 * 3 / 2), "-w wrote %ld bytes", n); }
    CHECK(pools_made == 7 && !bad_map && !stub_live && stub_words == 2 && strstr(rep, "(pools)"),
          "pools (%d made, %d badly mapped, handler %d, %d words)", pools_made, bad_map, stub_live, stub_words);

    /* (as the ARMX6: too little PCI_RAMAlloc memory for 1080p) the frames in pools all the same */
    reset_machine();
    make_firmware(fw, 1, 1);
    pci_limit = 1024 * 1024;
    m.w = 432; m.h = 240; m.crop_lr = 6; m.need = 5; m.delay = 3;
    make_clip(CLIP, 12, 1);
    make_crc(CRC, 12, 426, 240, -1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC);
    CHECK(r == 0 && !pci_refused && pools_made == 8 && live() == 0 && !stub_live, "little PCI memory, pools (%d, %d refused, %d pools):\n%s",
          r, pci_refused, pools_made, rep);
    /* -P: PCI_RAMAlloc only, so not enough */
    reset_machine();
    make_firmware(fw, 1, 1);
    pci_limit = 1024 * 1024;
    m.w = 432; m.h = 240; m.crop_lr = 6; m.need = 5; m.delay = 3;
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC " -P");
    CHECK(r == 1 && pci_refused && !pools_made && strstr(rep, "No memory for") && live() == 0, "-P, little PCI memory (%d):\n%s", r, rep);
    /* a pool's pages not contiguous: checked, given back, PCI_RAMAlloc instead */
    reset_machine();
    make_firmware(fw, 1, 1);
    scattered = 1;
    make_clip(CLIP, 10, 1);
    make_crc(CRC, 10, 64, 48, -1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC);
    CHECK(r == 0 && strstr(rep, "No pool (the pages weren't contiguous)") && live() == 0 && !stub_live, "scattered (%d):\n%s", r, rep);
    /* no pools (an older RISC OS): said once, PCI_RAMAlloc instead */
    reset_machine();
    make_firmware(fw, 1, 1);
    no_pmp = 1;
    make_clip(CLIP, 10, 1);
    make_crc(CRC, 10, 64, 48, -1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC);
    CHECK(r == 0 && strstr(rep, "No pool (no Physical Memory Pool): PCI_RAMAlloc memory instead") && strstr(rep, "(PCI_RAMAlloc)") &&
          live() == 0 && !stub_live, "no pools (%d):\n%s", r, rep);

    /* cropped (426x240 in 432x240, as x264's odd clip), shown 3 late, 5 frames */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.w = 432; m.h = 240; m.crop_lr = 6; m.need = 5; m.delay = 3;
    make_clip(CLIP, 12, 1);
    make_crc(CRC, 12, 426, 240, -1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC);
    CHECK(r == 0 && !m.refused && !m.no_free && strstr(rep, "(shown 426x240 at 0,0)") &&
          strstr(rep, "exactly the same: 12, different: 0") && live() == 0, "cropped (%d, '%s'):\n%s", r, m.why, rep);

    /* a picture different from FFmpeg's: said, the result says so */
    reset_machine();
    make_firmware(fw, 1, 1);
    make_clip(CLIP, 10, 1);
    make_crc(CRC, 10, 64, 48, 4);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC);
    CHECK(r == 1 && strstr(rep, "Picture 4: checksum &") && strstr(rep, "exactly the same: 9, different: 1") &&
          strstr(rep, "Result: the decode went wrong") && !m.running && live() == 0, "wrong picture (%d):\n%s", r, rep);

    /* two pictures the other way round: found in FFmpeg's list */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.swap_at = 5;
    make_clip(CLIP, 10, 1);
    make_crc(CRC, 10, 64, 48, -1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC);
    CHECK(r == 1 && strstr(rep, "Picture 5: FFmpeg's picture 6 (out of order)") && strstr(rep, "Picture 6: FFmpeg's picture 5"),
          "swapped (%d):\n%s", r, rep);

    /* -m: stops after n pictures; still a clean end */
    reset_machine();
    make_firmware(fw, 1, 1);
    make_clip(CLIP, 20, 1);
    make_crc(CRC, 20, 64, 48, -1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC " -m 5");
    CHECK(r == 0 && m.rot_writes == 5 && m.seq_ends == 1 && strstr(rep, "exactly the same: 5, different: 0, missing: 0") &&
          live() == 0, "-m 5 (%d, %d rot):\n%s", r, m.rot_writes, rep);

    /* no SPS: SEQ_INIT fails, nothing more asked, all given back */
    reset_machine();
    make_firmware(fw, 1, 1);
    make_clip(CLIP, 5, 0);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP);
    CHECK(r == 1 && strstr(rep, "SEQ_INIT failed: error &2000") && m.set_frames == 0 && !m.running && live() == 0,
          "no SPS (%d):\n%s", r, rep);

    /* too many frames needed: refused before any memory for them */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.need = 20;
    make_clip(CLIP, 5, 1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP);
    CHECK(r == 1 && strstr(rep, "20 frames needed: at most 19") && m.set_frames == 0 && live() == 0, "20 frames (%d):\n%s", r, rep);

    /* the decoder hangs at the 4th PIC_RUN: a second, then the memory
       interface stopped, the VPU reset, everything given back */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.hang_at = 4;
    make_clip(CLIP, 10, 1);
    make_crc(CRC, 10, 64, 48, -1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP " -k " CRC);
    CHECK(r == 1 && strstr(rep, "No answer to PIC_RUN 4 in 1 s") && m.seq_ends == 0 && m.gdi_stops == 1 && !m.running &&
          live() == 0 && strstr(rep, "Result: the decode went wrong"), "hang (%d, %d gdi stops):\n%s", r, m.gdi_stops, rep);

    /* the memory interface never says it's stopped: said, the reset done all the same */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.bus_stuck = 1;
    make_clip(CLIP, 4, 1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP);
    CHECK(strstr(rep, "memory interface didn't stop") && !m.running && m.resets == 2 && live() == 0, "bus stuck:\n%s", rep);

    /* a failed picture is said */
    reset_machine();
    make_firmware(fw, 1, 1);
    m.fail_pic = 3;
    make_clip(CLIP, 8, 1);
    r = run("-f /tmp/codaprobe_fw.bin -d " CLIP);
    CHECK(strstr(rep, "Run 3: success &0") && live() == 0, "failed picture:\n%s", rep);

    /* no clip: errno's reason said */
    reset_machine();
    make_firmware(fw, 1, 1);
    r = run("-f /tmp/codaprobe_fw.bin -d /tmp/codaprobe_none.h264");
    CHECK(r == 1 && strstr(rep, "Can't read the clip /tmp/codaprobe_none.h264 (No such file") && live() == 0, "no clip:\n%s", rep);

    remove(fw); remove(CLIP); remove(CRC); remove(OUT);
    printf("codaprobe_test: %s (%d failures)\n", fails ? "FAILED" : "passed", fails);
    return fails != 0;
}
