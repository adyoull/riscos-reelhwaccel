/*
 * codaprobe - the i.MX6's video processing unit (Chips&Media CODA960) from
 * RISC OS: the first step towards hardware video on the R-Comp ARMX6.
 *
 *   codaprobe [-o file] [-c] [-g] [-f firmware [-n] [-F]]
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
 *
 * As Linux's coda driver (drivers/media/platform/chips-media/coda,
 * coda_hw_init and coda_check_firmware): the register sequence is Linux's.
 * Nothing waits on interrupts: the VPU's interrupt stays disabled and the
 * busy flag is polled, for at most a second.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"

#define CODAPROBE_VERSION "0.01"

#define OS_ReadMonotonicTime 0x42
#define OS_Memory            0x68
#define OS_SWINumberFromString 0x39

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
typedef struct { void *p; uint32_t phys, size; } buf_t;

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

static void pci_free(buf_t *b)
{
    _kernel_swi_regs r;
    if (!b->p) return;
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
    uint32_t v;
    if (!vpu_running_ours) return;
    wr(vpu, BIT_CODE_RUN, 0);
    v = rd(vpu, BIT_CODE_RESET);
    wr(vpu, BIT_CODE_RESET, v | 1);
    wait_cs(1);
    wr(vpu, BIT_CODE_RESET, v & ~1u);
    if (reset_ok && vpu_reset()) say("The VPU's reset (SRC) didn't finish\n");
    vpu_running_ours = 0;
}

static int load_firmware(const char *name, int do_reset, int force)
{
    FILE *f = fopen(name, "rb");
    uint8_t *raw = NULL;
    uint32_t *img = NULL, words = 0, vernum = 0, rev = 0, t0;
    long len;
    int native = 0, ok = 0, started = 0;
    buf_t code, temp;
    memset(&code, 0, sizeof code);
    memset(&temp, 0, sizeof temp);
    if (!f || fseek(f, 0, SEEK_END) || (len = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET) || !(raw = malloc((size_t)len)) ||
        fread(raw, 1, (size_t)len, f) != (size_t)len) {
        say("Can't read the firmware %s\n", name);
        goto out;
    }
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
    }
out:
    vpu_stop();
    if (started) say("Stopped: PC &%X, run %u\n", (unsigned)rd(vpu, BIT_CUR_PC), (unsigned)rd(vpu, BIT_CODE_RUN));
    pci_free(&code);
    pci_free(&temp);
    free(img);
    free(raw);
    if (f) fclose(f);
    return ok ? 0 : 1;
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
    uint32_t digprog, ccgr6, core, pu_targ;
    out2 = NULL; ccm = anatop = src = gpc = vpu = 0;
    vpu_running_ours = gate_ours = 0;
    swi_alloc = swi_free = 0;
    reset_ok = 1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *n = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-o") && n) { report = n; i++; }
        else if (!strcmp(a, "-c")) clock = 1;
        else if (!strcmp(a, "-g")) ask = 1;
        else if (!strcmp(a, "-f") && n) { fw = n; i++; }
        else if (!strcmp(a, "-n")) do_reset = 0;
        else if (!strcmp(a, "-F")) force = 1;
        else {
            printf("Usage: codaprobe [-o file] [-c] [-g] [-f firmware [-n] [-F]]\n");
            return 2;
        }
    }
    if (report) out2 = fopen(report, "a");
    say("\n==== CODAProbe %s: the i.MX6's VPU (CODA960)%s%s%s\n", CODAPROBE_VERSION, clock ? ", -c" : "",
        ask ? ", -g" : "", fw ? ", -f" : "");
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
    say("\nResult: %s\n", ret ? "the firmware didn't start (see above)" : "OK - the firmware ran and answered; the VPU is stopped again");
out:
    vpu_stop();
    if (ccm) gate_restore();
    if (out2) fclose(out2);
    out2 = NULL;
    return ret;
}

#ifndef PROBE_TEST
static void at_exit(void) { vpu_stop(); if (ccm) gate_restore(); }
int main(int argc, char **argv) { atexit(at_exit); return probe_main(argc, argv); }
#endif
