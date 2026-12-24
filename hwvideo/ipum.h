/*
 * ipum.h - (hwvideo 0.8) what hwvideo and the HWVideoIPU module share: the
 * module's workspace, where hwvideo puts a conversion's register writes,
 * tile by tile, for the module's interrupt handler to carry out when IPU2
 * says a tile has ended. hwvideo finds it with OS_Module 18 (the private
 * word) and checks magic and version; without the module it does the same
 * writes itself from hwvideo_rgb_poll, as before.
 *
 * A conversion is a list of operations, *addr = (*addr & ~clear) | set (clear
 * 0xFFFFFFFF: a plain write), at logical addresses the kernel maps for
 * everyone (OS_Memory 13), split by first[]: tile k is first[k] up to
 * first[k + 1], and "tile" ntiles is the finish (the IC stopped and given
 * up). hwvideo starts tile 0 itself.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_IPUM_H
#define HWVIDEO_IPUM_H

#include <stdint.h>

#define IPUM_NAME      "HWVideoIPU"
#define IPUM_MAGIC     0x4D555049u          /* "IPUM" */
#define IPUM_VERSION   1u
#define IPUM_MAX_TILES 64                   /* (8 x 8) */
#define IPUM_MAX_OPS   4096

typedef struct { uint32_t addr, clear, set; } ipum_op;

enum { IPUM_IDLE = 0, IPUM_RUNNING = 1, IPUM_STOPPING = 2 };
enum { IPUM_NONE = 0, IPUM_DONE = 1, IPUM_HUNG = 2, IPUM_STOPPED = 3 };

typedef struct {
    /* fixed: hwvideo reads these */
    uint32_t magic, version;                /* +0 +4 */
    volatile uint32_t pollword;             /* +8  1 when a conversion ends: for Wimp_Poll's poll word */
    volatile uint32_t state;                /* +12 IPUM_IDLE, _RUNNING, _STOPPING (finish at the tile's end) */
    volatile uint32_t result;               /* +16 IPUM_DONE, _HUNG (no end in timeout_ticks), _STOPPED */
    uint32_t ready;                         /* +20 1: the interrupt is claimed and works; else why[] says why not */
    char why[84];                           /* +24 */
    uint32_t vpu_magic, vpu;                /* +108 (0.03) VPUM_MAGIC and the VPU's workspace (vpum.h); 0 before, and in
                                               older modules (why[] was longer, and is empty when ready) */
    uint32_t spare;
    /* the conversion (written by hwvideo while IDLE) */
    volatile uint32_t tile;                 /* the tile under way */
    uint32_t ntiles;
    uint32_t stat, ctrl;                    /* logical addresses of IPU_INT_STAT_1 and IPU_INT_CTRL_1 */
    uint32_t mask;                          /* the end-of-frame bits of both channels */
    volatile uint32_t seen;                 /* of those, seen for the tile under way */
    volatile uint32_t ticks;                /* 10 cs ticks since the tile started */
    uint32_t timeout_ticks;
    /* counts (for *HWVideoIPU) */
    volatile uint32_t irqs, tiles_run, conversions, hangs, spurious;
    /* the module's own (near the start: the interrupt veneer reaches them with 12-bit offsets) */
    uint32_t device, gic_id, storm, claimed, ticker;
    void *hal_clear, *hal_disable, *hal_sb;
    volatile uint32_t *gicd;
    uint32_t first[IPUM_MAX_TILES + 2];
    ipum_op ops[IPUM_MAX_OPS];
} ipum_ws;

#endif
