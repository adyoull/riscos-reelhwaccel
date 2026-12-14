/*
 * codaprobe_test - CODAProbe (tools/codaprobe) against a fake i.MX6: the
 * CCM's VPU gate, ANATOP's VDDPU and DIGPROG, SRC's VPU reset, and a fake
 * CODA960 that keeps what's downloaded to its own memory, starts only when
 * that and the code in memory are what Linux's coda driver would have put
 * there, and answers FIRMWARE_GET.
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
    uint32_t regs[0x200 / 4];
    int running, answers, never_answers;
    uint32_t vernum;
    const uint16_t *native;                  /* the firmware's instructions, in their own order */
    uint32_t native_n;                       /* (halfwords) */
    /* counts */
    int vpu_reads, vpu_writes, ccm_writes, resets, gated_access, unpowered_access, downs, starts, gets, stops;
    int bad_image;
} m;
static uint32_t now;                          /* OS_ReadMonotonicTime: one cs a call */

typedef struct { void *p; uint32_t phys, size; int live; } blk_t;
static blk_t blks[8];
static int nblk, no_pci;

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

static uint32_t vpu_access(uint32_t off, int write, uint32_t v)
{
    if ((m.ccgr6 & (3u << 14)) == 0) m.gated_access++;
    if (((m.pmu_core >> 9) & 0x1f) == 0) m.unpowered_access++;
    if (!write) {
        m.vpu_reads++;
        return off < 0x200 ? m.regs[off / 4] : 0;
    }
    m.vpu_writes++;
    if (off == 0x004) { m.downs++; if ((v >> 16) < 2048) m.isram[v >> 16] = (uint16_t)v; return 0; }
    if (off >= 0x200) return 0;
    m.regs[off / 4] = v;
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
    uint32_t p = a - LOG_CCM;
    if (p >= 0x02040000u && p < 0x02040000u + 0x3C000u) { vpu_access(p - 0x02040000u, 1, v); return; }
    if (p == 0x020C4000u + 0x80) { m.ccgr6 = v; m.ccm_writes++; return; }
    if (p == 0x020D8000u) {
        if (v & 4) {                          /* the VPU reset: its registers cleared, ISRAM kept (as Linux says) */
            m.resets++;
            memset(m.regs, 0, sizeof m.regs);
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
    case 0x68:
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
        CHECK(nblk < 8, "too many allocations");
        if (nblk >= 8) return &err;
        blks[nblk].size = (uint32_t)r->r[0];
        blks[nblk].p = aligned_alloc(4096, (blks[nblk].size + 4095) & ~4095u);
        blks[nblk].phys = 0x18000000u + (uint32_t)nblk * 0x100000u;
        blks[nblk].live = 1;
        r->r[0] = (long)(uintptr_t)blks[nblk].p;
        r->r[1] = (long)blks[nblk].phys;
        nblk++;
        return NULL;
    case 0x50391:
        for (int i = 0; i < nblk; i++)
            if (blks[i].live && blks[i].p == (void *)(uintptr_t)r->r[0]) { blks[i].live = 0; free(blks[i].p); return NULL; }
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

    remove(fw);
    printf("codaprobe_test: %s (%d failures)\n", fails ? "FAILED" : "passed", fails);
    return fails != 0;
}
