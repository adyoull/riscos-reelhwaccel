/*
 * core0.h - the hardware libraries (vcdec, vcenc, hevcdec, hwvideo) are
 * core 0's: with MWC (RISC OS's multicore support) they must be called
 * from a thread on core 0, never from a worker core.
 *
 * Why: they reach the hardware, and memory user mode can't touch, by
 * entering SVC mode themselves (OS_EnterOS ... OS_LeaveOS: vcdec's VCHIQ
 * callback counts and events, hevcdec's and the ARMX6's registers, cache
 * maintenance). On an MWC worker, OS_EnterOS is forwarded to core 0 like
 * any other SWI, so core 0 enters SVC and the worker doesn't: the access
 * then faults on the worker (Strada, 19 Dec 2026). Moving them to workers
 * would gain little: the hardware does the work, and their calls cost well
 * under 1% of core 0 (Strada's measurement).
 *
 * So each entry point that would touch the hardware first asks MWC which
 * core it's on (MWC_CurrentCore, interface level 9: answered on the
 * worker itself, cheap) and, on a worker:
 *   - refuses with a clear error (the library's EINVAL, "... on core 0");
 *   - or, for giving things back (a frame released, a decoder closed),
 *     defers it: it's done at the library's next call on core 0, or at
 *     its close_all (and so at exit).
 * Without MWC, or with an MWC too old to say (no MWC_CurrentCore), every
 * call is taken to be on core 0, as before.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef CORE0_H
#define CORE0_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Work deferred from a worker to core 0: a lock-free list (pushed from any core, taken whole on core 0). */
typedef struct core0_job { struct core0_job *next; void (*fn)(void *); void *arg; } core0_job;

/* 0, or -1 if there was no memory for it (then it isn't done) */
static inline int core0_defer(core0_job **list, void (*fn)(void *), void *arg)
{
    core0_job *j = malloc(sizeof *j), *head;
    if (!j) return -1;
    j->fn = fn; j->arg = arg;
    head = __atomic_load_n(list, __ATOMIC_RELAXED);   /* (the pusher never reads through head: relaxed is enough) */
    do j->next = head; while (!__atomic_compare_exchange_n(list, &head, j, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    return 0;
}

/* everything deferred done, oldest first (call on core 0) */
static inline void core0_drain(core0_job **list)
{
    core0_job *j = __atomic_exchange_n(list, (core0_job *)0, __ATOMIC_ACQ_REL), *rev = 0;
    while (j) { core0_job *n = j->next; j->next = rev; rev = j; j = n; }
    while (rev) { core0_job *n = rev->next; rev->fn(rev->arg); free(rev); rev = n; }
}

#define CORE0_WHY "called on an MWC worker core: the hardware decoders must be called on core 0"

/* An entry point's check, given whether the caller is on a worker: on a worker, 1 with CORE0_WHY in err (if
   given); on core 0, what was deferred to it done first, then 0 */
static inline int core0_refuse_if(int worker, core0_job **list, char *err, size_t n)
{
    if (worker) {
        if (err && n) { strncpy(err, CORE0_WHY, n - 1); err[n - 1] = 0; }
        return 1;
    }
    if (__atomic_load_n(list, __ATOMIC_RELAXED)) core0_drain(list);   /* (the drain's exchange orders what it reads; the
                                                                          look itself needs no barrier) */
    return 0;
}

#ifndef CORE0_NO_SWI   /* (hevcdec.c: its backend asks, hevcdec_hw_on_worker) */
#include "kernel.h"

#ifndef OS_SWINumberFromString
#define OS_SWINumberFromString 0x39
#endif

typedef _kernel_oserror *core0_swi_fn(int swi, _kernel_swi_regs *r);

/* 1 if the caller is on an MWC worker core (so must not touch the hardware). The SWI's number is looked up once
   (per file that includes this); without MWC, or without MWC_CurrentCore, always 0. */
static int core0_mwc_swi;                      /* 0: not looked up yet; -1: none */
static inline int core0_on_worker(core0_swi_fn *sw)
{
    _kernel_swi_regs r;
    if (!core0_mwc_swi) {
        memset(&r, 0, sizeof r);
        r.r[1] = (int)(uintptr_t)"MWC_CurrentCore";
        core0_mwc_swi = sw(OS_SWINumberFromString, &r) || !r.r[0] ? -1 : (int)r.r[0];
    }
    if (core0_mwc_swi < 0) return 0;
    r.r[0] = 0;                                /* (MWC_CurrentCore takes nothing; only r0 is read back) */
    if (sw(core0_mwc_swi, &r)) return 0;
    return r.r[0] != 0;
}

static inline int core0_refuse(core0_swi_fn *sw, core0_job **list, char *err, size_t n)
{
    return core0_refuse_if(core0_on_worker(sw), list, err, n);
}
#endif

#endif
