/*
 * common/contig.h: which run of physical pages a claim asks for, on a
 * machine made up here: 64 MB in two chunks, OS_Memory 12 as RISC OS's
 * RecommendPage (the lowest run in the range that nobody has locked, in use
 * or not), OS_Memory 0 with lists, OS_DynamicArea 2 and 3. A claim copies
 * the pages in use from where RISC OS's list says they are, and aborts if
 * nothing's there (the ARMX6, 28 Dec 2026).
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#include <stdio.h>
#include <stdlib.h>
#include "kernel.h"
#include "contig.h"

#define PAGES 16384u
#define NOWHERE 0xFAFF8000u
#define PHYS(p) ((p) < 4096 ? 0x10000000u + ((p) << 12) : 0x20000000u + (((p) - 4096) << 12))   /* (two chunks) */
static uint32_t cam[PAGES];              /* where the list says each page is */
static unsigned char locked[PAGES];
static uint32_t map[0x10000];            /* what's mapped at &60000000 + n pages: page + 1, or 0 */
static int no_map, swismap, old_range, old_free, swis12, swis0, fails, aborts, copies;
static uint32_t app_pn = 40;
static _kernel_oserror err = { 0x1EA, "No chunk of memory available" };
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static uint32_t page_at(uint32_t a)      /* what's really at a logical address: page + 1, or 0 */
{
    if (a >> 12 == 8) return app_pn + 1;
    if (a >= 0x60000000u && a < 0x70000000u) return map[(a - 0x60000000u) >> 12];
    return 0;
}

static _kernel_oserror *sw(int n, _kernel_swi_regs *r)
{
    uint32_t *R = (uint32_t *)r->r, *l = (uint32_t *)(uintptr_t)R[1];
    if (n == 0x66) {                         /* one area: "RDPServer", its reserved range bigger than its size */
        if (R[0] == 3) { r->r[1] = r->r[1] == -1 ? 339 : -1; return NULL; }
        CHECK(R[0] == 2 && R[1] == 339, "OS_DynamicArea %u", R[0]);
        R[2] = 0x2C0000; R[3] = 0x60000000u; R[5] = 0x8000000u; R[8] = (uint32_t)(uintptr_t)"RDPServer";
        return NULL;
    }
    if (n == 0x51) { swismap++; if (no_map) return &err; R[0] = 4096; R[1] = PAGES; return NULL; }
    CHECK(n == 0x68, "SWI &%X", n);
    if ((R[0] & 0xff) == 12) {
        uint32_t want = R[1] >> 12, lo = R[4], hi = R[6];
        CHECK(R[0] == 0x30C && R[2] == 12 && !R[5] && !R[7], "OS_Memory 12 &%X", R[0]);
        swis12++;
        if (old_range) { lo = 0; hi = 0xffffffffu; }
        for (uint32_t p = 0; p + want <= PAGES; p++) {
            uint32_t k = 0;
            if (PHYS(p) < lo) continue;
            while (k < want && !locked[p + k] && PHYS(p + k) == PHYS(p) + (k << 12) && PHYS(p + k) + 4095 <= hi) k++;
            if (k == want) { R[3] = p; return NULL; }
        }
        return &err;
    }
    swis0++;
    for (uint32_t i = 0; i < R[2]; i++, l += 3)
        if (R[0] == 0x3100) {
            if (l[0] >= PAGES) return &err;
            l[1] = cam[l[0]]; l[2] = PHYS(l[0]);
        } else {
            uint32_t p = page_at(l[1]);
            if (!p) return &err;
            if (R[0] == 0x0A00) l[0] = p - 1; else { CHECK(R[0] == 0x2200, "OS_Memory &%X", R[0]); l[2] = PHYS(p - 1); }
        }
    return NULL;
}

static uint32_t next_at;
static void use(uint32_t p) { cam[p] = 0x60000000u + (next_at << 12); map[next_at++] = p + 1; }

static void reset(void)
{
    for (uint32_t p = 0; p < PAGES; p++) { cam[p] = NOWHERE; locked[p] = 0; }
    memset(map, 0, sizeof map);
    next_at = 0;
    cam[app_pn] = 0x8000;
    old_range = old_free = 0;
}

static contig_look look;
static const char *why;
/* a claim as the libraries make it: RISC OS moves what's in use, and the pages are locked */
static uint32_t prefer;
static int claim(uint32_t pages, uint32_t top)
{
    uint32_t *l = malloc(pages * 12), first = 0;
    contig_app_page app = contig_read_app_page(sw);
    swis12 = swis0 = 0;
    why = contig_recommend(sw, pages, top, prefer, &app, l, &look, &first);
    free(l);
    if (why) return -1;
    for (uint32_t p = first; p < first + pages; p++) {
        CHECK(p < PAGES && !locked[p] && p != app_pn, "a page that can't be had: %u", p);
        if (cam[p] != NOWHERE && !old_free) {
            copies++;
            if (page_at(cam[p]) != p + 1) aborts++;
        }
        cam[p] = NOWHERE;
        locked[p] = 1;
    }
    CHECK(PHYS(first + pages - 1) == PHYS(first) + ((pages - 1) << 12) && PHYS(first + pages - 1) + 4095 <= top, "not one run");
    return (int)first;
}

int main(void)
{
    int f, g;
    /* first, before anything's known of how RISC OS lists a page not in use (that's kept): the ARMX6, 28 Dec, 18:15. The
       low memory all in use, for far more than 8 looks of a small claim. It was given up on, and pages moved */
    reset(); copies = 0;
    for (uint32_t p = 0; p < 9000; p++) if (p != app_pn) use(p);
    f = claim(62, 0xffffffffu);
    CHECK(f >= 9000 && !look.used && !copies, "low memory all in use: %d, %u in use, %d copied, %u looks", f, look.used, copies, look.looks);
    CHECK(swismap == 1, "asked for the memory's size %d times", swismap);
    /* and in few looks: a claim of 3 pages would run out of looks otherwise, on a machine with GB */
    reset(); claim(62, 0x10FFFFFFu);
    reset(); copies = 0;
    for (uint32_t p = 0; p < 15000; p++) if (p != app_pn) use(p);
    f = claim(3, 0xffffffffu);
    CHECK(f >= 15000 && !look.used && !copies && look.looks < 40, "3 pages: %d, %u in use, %u looks", f, look.used, look.looks);
    /* the only room in the last few pages: found, though the steps are long by then */
    reset(); claim(62, 0x10FFFFFFu);
    reset(); copies = 0;
    for (uint32_t p = 0; p < PAGES - 70; p++) if (p != app_pn) use(p);
    f = claim(62, 0xffffffffu);
    CHECK(f >= (int)PAGES - 70 && !look.used && !copies, "room at the end only: %d, %u in use", f, look.used);
    /* a machine just started: the lowest run (from the last clear one found), at the first look */
    reset(); claim(62, 0x10FFFFFFu);
    reset();
    f = claim(1024, 0xffffffffu);
    CHECK(f >= 41 && f < 200 && look.looks <= 2 && !look.used && !contig_said(sw, &look, 1024), "nothing in use: %d after %u looks", f, look.looks);
    /* one that's been up a while: pages in use here and there, a clear run further on. Nothing moved; and the next
       starts from there */
    reset(); copies = 0;
    for (uint32_t p = 50; p < 9000; p += 100 + p % 7) use(p);
    f = claim(1024, 0xffffffffu);
    CHECK(f > 8900 && !look.used && !copies, "a clear run: %d, %u in use, %d copied", f, look.used, copies);
    g = claim(900, 0xffffffffu);
    CHECK(g == f + 1024 && look.looks == 1, "the next: %d after %d, %u looks", g, f, look.looks);
    f = claim(60, 0xffffffffu);
    CHECK(f >= 0 && !look.used, "a small one: %d", f);
    /* the hint past the top asked for (the VideoCore's 1 GB): from the lowest again */
    f = claim(64, 0x10FFFFFFu);
    CHECK(f >= 0 && f < 4096 && !look.used, "below a top: %d", f);
    /* no clear run: the one with fewest, and said */
    reset(); copies = 0;
    for (uint32_t p = 0; p < PAGES; p += p >= 12000 && p < 14000 ? 500 : 50) if (p != app_pn) use(p);
    f = claim(1024, 0xffffffffu);
    CHECK(f >= 11000 && f < 14000 && look.used <= 4 && copies == (int)look.used && !aborts, "the fewest: %d, %u in use", f, look.used);
    why = contig_said(sw, &look, 1024);
    CHECK(why && strstr(why, "of 1024 pages asked for are in use") && strstr(why, "\"RDPServer\""), "not said: %s", why ? why : "(nothing)");
    /* the ARMX6: pages listed in an area that's gone. As it was: the lowest run, and an abort. A clear run: never asked for */
    reset(); aborts = 0;
    for (uint32_t p = 100; p < 6000; p++) if (p % 3) cam[p] = 0x63000000u + (p << 12);
    f = claim(1024, 0xffffffffu);
    CHECK(f >= 5999 && !aborts, "a wrong list, a clear run: %d, %d aborts", f, aborts);
    /* ... no clear run: one the list is right about, though more of it is in use, and it's said */
    reset(); aborts = 0;
    for (uint32_t p = 0; p < PAGES; p += 40) if (p != app_pn) use(p);
    for (uint32_t p = 8000; p < 9100; p++) cam[p] = p % 100 ? NOWHERE : 0x63000000u + (p << 12);   /* (the fewest, and wrong) */
    f = claim(1024, 0xffffffffu);
    CHECK(f >= 0 && !aborts && look.used > 11 && look.bad, "a wrong list, none clear: %d, %d aborts, %u in use, %u wrong", f, aborts, look.used, look.bad);
    why = contig_said(sw, &look, 1024);
    CHECK(why && strstr(why, "list of pages is wrong") && strstr(why, "Restart"), "not said: %s", why ? why : "(nothing)");
    /* ... listed where another page is: copying that would be as wrong */
    reset(); aborts = 0;
    for (uint32_t p = 0; p < PAGES; p += 40) if (p != app_pn) use(p);
    for (uint32_t p = 8000; p < 9100; p++) cam[p] = p % 100 ? NOWHERE : 0x60000000u;
    f = claim(1024, 0xffffffffu);
    CHECK(f >= 0 && !aborts && look.bad, "listed where another is: %d, %d aborts", f, aborts);
    /* ... every one wrong: refused, not claimed */
    reset(); aborts = 0;
    for (uint32_t p = 0; p < PAGES; p += 100) if (p != app_pn) cam[p] = 0x63000000u + (p << 12);
    f = claim(1024, 0xffffffffu);
    CHECK(f == -1 && strstr(why, "restart the machine"), "all wrong: %d %s", f, why);
    /* the program's own page is never in it; application space's others aren't checked (paged in lazily) */
    reset(); app_pn = 8192; cam[40] = NOWHERE; cam[8192] = 0x8000;
    for (uint32_t p = 0; p < PAGES; p += 64) if (p != app_pn) cam[p] = 0x9000 + (p << 12) % 0x1000000;
    f = claim(200, 0xffffffffu);
    CHECK(f >= 0 && look.used && !look.bad, "application space: %d, %u wrong", f, look.bad);
    app_pn = 40;
    /* RISC OS before 5.29: R4-R7 ignored. The lowest, looked at once; or refused if it has the program's page */
    reset(); old_range = 1; app_pn = 5000; cam[40] = NOWHERE; cam[5000] = 0x8000;
    for (uint32_t p = 50; p < 900; p += 100) use(p);
    f = claim(1024, 0xffffffffu);
    CHECK(f >= 0 && swis12 <= 8, "R4-R7 ignored: %d after %d asked", f, swis12);
    app_pn = 40; reset(); old_range = 1;
    f = claim(1024, 0xffffffffu);
    CHECK(f == -1 && strstr(why, "own page at &8000"), "R4-R7 ignored, the program's page: %d %s", f, why);
    /* the second chunk preferred (the HEVC block's: the low 1 GB left to the VideoCore): there while there's room,
       though the first is clear too; then the first; and one with pages in use there isn't taken before a clear one here */
    reset(); prefer = 0;
    claim(64, 0x10FFFFFFu);                      /* (the last run found is in the first) */
    reset(); prefer = 0x20000000u;
    f = claim(1024, 0xffffffffu);
    g = claim(1024, 0xffffffffu);
    CHECK(f >= 4096 && g == f + 1024, "preferred: %d, %d", f, g);
    for (uint32_t p = 4096; p < PAGES; p += 500) if (!locked[p]) use(p);
    f = claim(1024, 0xffffffffu);
    CHECK(f == 41 && !look.used, "no clear run there: %d, %u in use", f, look.used);
    f = claim(1024, 0x1FFFFFFFu);
    CHECK(f >= 1065 && f < 4096, "nothing there at all: %d", f);
    reset(); old_range = 1; app_pn = 5000; cam[40] = NOWHERE; cam[5000] = 0x8000;
    f = claim(1024, 0xffffffffu);
    CHECK(f == 0, "preferred, R4-R7 ignored: %d", f);
    app_pn = 40; prefer = 0;
    /* nothing to be had */
    reset();
    for (uint32_t p = 0; p < PAGES; p += 1000) locked[p] = 1;
    f = claim(1024, 0xffffffffu);
    CHECK(f == -1 && strstr(why, "No chunk"), "none: %d %s", f, why);
    /* an older RISC OS still, its free pages listed as mapped: given up on soon */
    printf("contig_test: %s (%d failures)\n", fails ? "FAILED" : "all passed", fails);
    return fails != 0;
}
