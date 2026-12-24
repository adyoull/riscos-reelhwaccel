/*
 * ipum.c - HWVideoIPU, a small RISC OS module for hwvideo on the ARMX6:
 * IPU2's end-of-frame interrupt starts each next tile of a conversion
 * (hwvideo_frame_to_rgb_start), and sets a poll word when the conversion
 * is done, so a program can sleep in Wimp_Poll instead of polling.
 *
 * hwvideo writes the conversion into the module's workspace (ipum.h) and
 * starts its first tile; the interrupt handler does the rest: when both
 * channels of a tile have ended it carries out the next tile's writes, and
 * after the last the finish (the IC stopped and given up), then sets the
 * poll word. A ticker (every 10 cs) gives up a conversion whose tile hasn't
 * ended in a second, and says so (hwvideo then resets IPU2).
 *
 * The interrupt: IPU2's "sync" line, GIC_SPI 8 (ID 40) as Linux's imx6q.dtsi
 * gives it. RISC OS's device number for it isn't documented, so at
 * initialisation it is found: each candidate is claimed and enabled through
 * the HAL, and only the one that turns on ID 40 at the GIC is kept (nothing
 * someone else had enabled is ever disabled). IPU2's own interrupt enables
 * (IPU_INT_CTRL_1) are set only while one of our conversions runs.
 *
 * Freestanding (no C library; SWIs through ipum_swi in header.s), position
 * independent (build.sh checks). The host test builds the core (IPUM_CORE)
 * with the register accesses through the fake.
 *
 * Part of riscos-reelhwaccel (hwvideo). GPL version 2 (see COPYING).
 */
#include <stddef.h>
#include <stdint.h>
#include "../ipum.h"
#include "../vpum.h"

#ifdef IPUM_HOST
uint32_t hwv_coda_read(uint32_t addr);
void hwv_coda_write(uint32_t addr, uint32_t value);
#define RD(a) hwv_coda_read(a)
#define WR(a, v) hwv_coda_write((a), (v))
#define HIDDEN
#else
#define RD(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define WR(a, v) (*(volatile uint32_t *)(uintptr_t)(a) = (v))
#define HIDDEN __attribute__((visibility("hidden")))
#endif

/* ---- the core (also in the host test) ---- */

static void run_ops(ipum_ws *w, uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to && i < IPUM_MAX_OPS; i++) {
        const ipum_op *o = &w->ops[i];
        WR(o->addr, o->clear == 0xFFFFFFFFu ? o->set : (RD(o->addr) & ~o->clear) | o->set);
    }
#ifndef IPUM_HOST
    __asm__ volatile("dsb" ::: "memory");
#endif
}

static void finish(ipum_ws *w, uint32_t result)
{
    run_ops(w, w->first[w->ntiles], w->first[w->ntiles + 1]);
    w->result = result;
    w->state = IPUM_IDLE;
    w->pollword = 1;
    if (result == IPUM_HUNG) w->hangs++;
    else w->conversions++;
}

/* the interrupt: 0 normally, 1 if the line should be disabled (it keeps coming with nothing of ours) */
HIDDEN int ipum_irq(ipum_ws *w)
{
    uint32_t st;
    w->irqs++;
    st = RD(w->stat) & w->mask;
    if (!st) {
        w->spurious++;
        return ++w->storm >= 64;
    }
    w->storm = 0;
    WR(w->stat, st);                                   /* (write 1 to clear) */
    if (w->state == IPUM_IDLE) {                       /* (not ours any more: quiet) */
        WR(w->ctrl, RD(w->ctrl) & ~w->mask);
        return 0;
    }
    w->seen |= st;
    if (w->seen != w->mask) return 0;                  /* (the other channel still running) */
    w->seen = 0;
    w->ticks = 0;
    w->tiles_run++;
    if (w->state == IPUM_RUNNING && w->tile + 1 < w->ntiles) {
        w->tile++;
        run_ops(w, w->first[w->tile], w->first[w->tile + 1]);
    } else {
        finish(w, w->state == IPUM_STOPPING ? IPUM_STOPPED : IPUM_DONE);
    }
    return 0;
}

/* every 10 cs */
#ifndef IPUM_HOST
HIDDEN void vpum_tick(vpum_ws *w);
#endif
HIDDEN void ipum_tick(ipum_ws *w)
{
#ifndef IPUM_HOST                                       /* (the host test calls it itself) */
    if (w->vpu) vpum_tick((vpum_ws *)(uintptr_t)w->vpu);
#endif
    if (w->state != IPUM_IDLE && ++w->ticks > w->timeout_ticks) {
        WR(w->ctrl, RD(w->ctrl) & ~w->mask);
        finish(w, IPUM_HUNG);
    }
}

#ifndef IPUM_HOST
/* ---- the module ---- */

#define OS_Write0              0x02
#define OS_NewLine             0x03
#define OS_Module              0x1E
#define OS_ClaimDeviceVector   0x4B
#define OS_ReleaseDeviceVector 0x4C
#define OS_CallEvery           0x3C
#define OS_RemoveTickerEvent   0x3D
#define OS_Memory              0x68
#define OS_Hardware            0x7A
#define OS_ReadSysInfo         0x58
#define HAL_IRQEnable  1
#define HAL_IRQDisable 2
#define HAL_IRQClear   3

#define CCM_PHYS   0x020C4000u
#define CCM_CCGR3  0x74
#define GICD_PHYS  0x00A01000u                         /* the Cortex-A9 MPCore's distributor (imx6qdl.dtsi) */
#define GICD_ISENABLER 0x100
#define IPU2_ID    40                                   /* GIC_SPI 8: IPU2 "sync" (imx6q.dtsi) */
#define VPU_ID     44                                   /* GIC_SPI 12: the VPU's "bit" (imx6qdl.dtsi) */
#define HAL_CounterPeriod 20
#define HAL_CounterRead   21

typedef struct { int errnum; char errmess[64]; } err_t;

HIDDEN int ipum_swi(int swi, uint32_t *r);
HIDDEN void ipum_irq_veneer(void);
HIDDEN void ipum_tick_veneer(void);
HIDDEN void vpum_irq_veneer(void);

static uint32_t R[10];

static int swi0(int n) { return ipum_swi(n, R); }

static void put(const char *s) { R[0] = (uint32_t)(uintptr_t)s; swi0(OS_Write0); }
static void nl(void) { swi0(OS_NewLine); }

static void dec(uint32_t v)
{
    static const uint32_t p[] = { 1000000000u, 100000000u, 10000000u, 1000000u, 100000u, 10000u, 1000u, 100u, 10u, 1u };
    char b[12];
    int n = 0, started = 0;
    for (int i = 0; i < 10; i++) {
        int d = 0;
        while (v >= p[i]) { v -= p[i]; d++; }
        if (d || started || i == 9) { b[n++] = (char)('0' + d); started = 1; }
    }
    b[n] = 0;
    put(b);
}

static void say_why(ipum_ws *w, const char *a, uint32_t n, const char *b)
{
    char *d = w->why, *e = w->why + sizeof w->why - 1;
    while (*a && d < e) *d++ = *a++;
    if (n != 0xFFFFFFFFu) {
        char t[12];
        int k = 0;
        do { t[k++] = (char)('0' + n % 10); n /= 10; } while (n && k < 11);
        while (k && d < e) *d++ = t[--k];
    }
    while (b && *b && d < e) *d++ = *b++;
    *d = 0;
}

static uint32_t map_io(uint32_t phys, uint32_t size)
{
    R[0] = 13; R[1] = phys; R[2] = size;
    return swi0(OS_Memory) ? 0 : R[3];
}

static void *hal_lookup(int entry, void **sb)
{
    R[8] = 1; R[9] = (uint32_t)entry;
    if (swi0(OS_Hardware)) return NULL;
    if (sb) *sb = (void *)(uintptr_t)R[1];
    return (void *)(uintptr_t)R[0];
}

static int hal_call(int entry, uint32_t arg)
{
    R[0] = arg; R[8] = 0; R[9] = (uint32_t)entry;
    return swi0(OS_Hardware);
}

static int id_enabled(ipum_ws *w, uint32_t id) { return (w->gicd[GICD_ISENABLER / 4 + id / 32] >> (id & 31)) & 1; }

/* the device number whose HAL_IRQEnable turns on interrupt `id` at the GIC and nothing else, claimed for veneer (with
   ws in R12) and enabled: 1, and *device; 0 if there's none, or someone else has it enabled already */
static int claim(ipum_ws *w, uint32_t id, void (*veneer)(void), void *ws, uint32_t *device)
{
    if (id_enabled(w, id)) return 0;
    for (unsigned i = 0; i < 3; i++) {
        uint32_t d = i == 0 ? id : i == 1 ? id - 32 : id + 32, before[8];
        int newly_on = 0, other = 0;
        for (int k = 0; k < 8; k++) before[k] = w->gicd[GICD_ISENABLER / 4 + k];
        R[0] = d; R[1] = (uint32_t)(uintptr_t)veneer; R[2] = (uint32_t)(uintptr_t)ws;
        if (swi0(OS_ClaimDeviceVector)) continue;
        *device = d;                                    /* (the veneer clears this device) */
        hal_call(HAL_IRQEnable, d);
        for (uint32_t k = 0; k < 8; k++) {
            uint32_t on = w->gicd[GICD_ISENABLER / 4 + k] & ~before[k], ours = k == id / 32 ? 1u << (id & 31) : 0;
            if (on & ~ours) other = 1;
            if (on & ours) newly_on = 1;
        }
        if (newly_on && !other) return 1;
        if (newly_on || other) hal_call(HAL_IRQDisable, d);   /* (only what we turned on) */
        R[0] = d; R[1] = (uint32_t)(uintptr_t)veneer; R[2] = (uint32_t)(uintptr_t)ws;
        swi0(OS_ReleaseDeviceVector);
    }
    return 0;
}

static void unclaim(uint32_t device, void (*veneer)(void), void *ws)
{
    hal_call(HAL_IRQDisable, device);
    R[0] = device; R[1] = (uint32_t)(uintptr_t)veneer; R[2] = (uint32_t)(uintptr_t)ws;
    swi0(OS_ReleaseDeviceVector);
}

/* (0.03) the VPU's interrupt, for the next run started as one ends (vpum.c); nothing of the VPU's is touched until
   hwvideo gives it to the module */
static void vpu_init(ipum_ws *w)
{
    vpum_ws *v;
    R[0] = 6; R[3] = sizeof(vpum_ws);
    if (swi0(OS_Module)) return;
    v = (vpum_ws *)(uintptr_t)R[2];
    for (size_t i = 0; i < sizeof(vpum_ws); i++) ((uint8_t *)v)[i] = 0;
    v->magic = VPUM_MAGIC;
    v->version = VPUM_VERSION;
    v->hal_clear = w->hal_clear; v->hal_disable = w->hal_disable; v->hal_sb = w->hal_sb;
    R[8] = 0; R[9] = HAL_CounterPeriod;
    if (!swi0(OS_Hardware) && R[0] && R[0] < 100000000u) {
        uint32_t left = 10000u << 16;
        v->hal_period = R[0];
        for (int b = 31; b >= 0; b--)                   /* (10000 * 65536 / period: no division in a module's C) */
            if ((left >> b) >= v->hal_period) { left -= v->hal_period << b; v->hal_scale |= 1u << b; }
        v->hal_count = hal_lookup(HAL_CounterRead, &v->hal_count_sb);
    }
    w->vpu = (uint32_t)(uintptr_t)v;
    w->vpu_magic = VPUM_MAGIC;
    if (claim(w, VPU_ID, vpum_irq_veneer, v, &v->device)) { v->claimed = 1; v->ready = 1; }
}

static const err_t e_mem = { 0x824450, "HWVideoIPU: no memory for the workspace" };
static const err_t e_busy = { 0x824452, "HWVideoIPU: a program is decoding video with the VPU" };
static const err_t e_not = { 0x824451, "HWVideoIPU: not an i.MX6 (the GIC can't be mapped)" };

HIDDEN const err_t *ipum_init(ipum_ws **pw)
{
    ipum_ws *w;
    uint32_t ccm;
    R[0] = 6; R[3] = sizeof(ipum_ws);
    if (swi0(OS_Module)) return &e_mem;
    w = (ipum_ws *)(uintptr_t)R[2];
    for (size_t i = 0; i < sizeof(ipum_ws); i++) ((uint8_t *)w)[i] = 0;
    w->magic = IPUM_MAGIC;
    w->version = IPUM_VERSION;
    *pw = w;
    ccm = map_io(CCM_PHYS, 0x1000);
    w->gicd = (volatile uint32_t *)(uintptr_t)map_io(GICD_PHYS, 0x1000);
    if (!ccm || !w->gicd) {
        R[0] = 7; R[2] = (uint32_t)(uintptr_t)w; swi0(OS_Module);
        *pw = NULL;
        return &e_not;
    }
    w->hal_clear = hal_lookup(HAL_IRQClear, &w->hal_sb);
    w->hal_disable = hal_lookup(HAL_IRQDisable, NULL);
    if (!w->hal_clear || !w->hal_disable) { say_why(w, "the HAL's IRQClear or IRQDisable wasn't found", 0xFFFFFFFFu, NULL); return NULL; }
    R[0] = 9; R[1] = (uint32_t)(uintptr_t)ipum_tick_veneer; R[2] = (uint32_t)(uintptr_t)w;   /* every 10 cs */
    if (swi0(OS_CallEvery)) { say_why(w, "OS_CallEvery refused", 0xFFFFFFFFu, NULL); return NULL; }
    w->ticker = 1;
    if (claim(w, IPU2_ID, ipum_irq_veneer, w, &w->device)) { w->claimed = 1; w->gic_id = IPU2_ID; w->ready = 1; }
    else say_why(w, "IPU2's interrupt (ID 40) is someone else's, or no RISC OS device number enables it", 0xFFFFFFFFu, NULL);
    vpu_init(w);
    return NULL;
}

HIDDEN const err_t *ipum_final(ipum_ws **pw)
{
    ipum_ws *w = *pw;
    vpum_ws *v;
    if (!w) return NULL;
    v = (vpum_ws *)(uintptr_t)w->vpu;
    if (v && v->active) return &e_busy;                 /* (a program is decoding: it would go on using the workspace) */
    if (w->state != IPUM_IDLE) {                        /* (a conversion under way: stopped) */
        WR(w->ctrl, RD(w->ctrl) & ~w->mask);
        finish(w, IPUM_STOPPED);
    }
    if (w->claimed) {
        unclaim(w->device, ipum_irq_veneer, w);
    }
    if (v) {
        if (v->claimed) unclaim(v->device, vpum_irq_veneer, v);
        v->magic = 0;
        w->vpu_magic = 0;
        R[0] = 7; R[2] = (uint32_t)(uintptr_t)v; swi0(OS_Module);
    }
    if (w->ticker) { R[0] = (uint32_t)(uintptr_t)ipum_tick_veneer; R[1] = (uint32_t)(uintptr_t)w; swi0(OS_RemoveTickerEvent); }
    w->magic = 0;
    R[0] = 7; R[2] = (uint32_t)(uintptr_t)w; swi0(OS_Module);
    *pw = NULL;
    return NULL;
}

HIDDEN const err_t *ipum_command(const char *tail, int params, ipum_ws **pw)
{
    ipum_ws *w = *pw;
    (void)tail; (void)params;
    put("HWVideoIPU: ");
    if (w->ready) { put("IPU2's interrupt (ID 40) on device "); dec(w->device); }
    else { put("not in use: "); put(w->why); }
    nl();
    put("Conversions "); dec(w->conversions); put(", tiles "); dec(w->tiles_run); put(", interrupts "); dec(w->irqs);
    put(" ("); dec(w->spurious); put(" not ours), given up "); dec(w->hangs); nl();
    put(w->state == IPUM_IDLE ? "Idle" : "A conversion under way"); nl();
    if (w->vpu) {
        const vpum_ws *v = (const vpum_ws *)(uintptr_t)w->vpu;
        if (v->ready) { put("The VPU's interrupt (ID 44) on device "); dec(v->device); }
        else put("The VPU's interrupt is not in use: someone else's, or no RISC OS device number enables it");
        put(v->active ? "; decoding" : "; idle"); nl();
        put("Runs started by it "); dec(v->chained); put(", interrupts "); dec(v->irqs);
        put(" ("); dec(v->spurious); put(" not ours, ");
        dec(v->still_busy); put(" with it still busy), runs whose interrupt never came "); dec(v->missed);
        put(", most looks at busy "); dec(v->looks); nl();
    }
    return NULL;
}
#endif
