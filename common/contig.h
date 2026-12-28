/*
 * contig.h - physically contiguous pages for a Physical Memory Pool that
 * never include the page mapped at &8000 (vcdec's and hevcdec's pools).
 *
 * Why: OS_Memory 12 may recommend pages that an application slot is using,
 * the running program's own included. Claiming them (OS_DynamicArea 21)
 * makes the kernel copy the program's page elsewhere (Service_PagesUnsafe /
 * PagesSafe), so the program's page at &8000 gets a new physical address.
 * ARMEABISupport (1.08) identifies a program by that address and has no
 * service handler, so it loses the program: its stacks are never freed, and
 * a later program given the old page gets no abort handlers (the "code 6"
 * EMT trap). See riscos-unixlib's handoff of 2026-10-03.
 *
 * So: read the physical page at &8000 (OS_Memory 0), and ask OS_Memory 12
 * for pages wholly below it, else wholly above it (R4-R7, RISC OS 5.29+).
 * An older RISC OS ignores R4-R7, so the recommendation is also checked by
 * page number; if it still holds the program's page, there are no pages.
 *
 * PRM: OS_Memory 0 (bits 9, 11, 13), OS_Memory 12.
 *
 * Copyright (C) 2026 Andrew Youll. GNU GPL version 2 (see COPYING).
 */
#ifndef CONTIG_H
#define CONTIG_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "kernel.h"

#ifndef OS_Memory
#define OS_Memory 0x68
#endif
#ifndef OS_ReadMemMapInfo
#define OS_ReadMemMapInfo 0x51
#endif

typedef _kernel_oserror *contig_swi_fn(int swi, _kernel_swi_regs *r);

typedef struct {
    int have_pn, have_pa;
    uint32_t pn;                /* physical page number of the page at &8000 */
    uint32_t pa;                /* and its physical address (if under 4 GB) */
} contig_app_page;

/* The page mapped at &8000 now (OS_Memory 0: logical address given; page
   number, then physical address, filled in). */
static inline contig_app_page contig_read_app_page(contig_swi_fn *sw)
{
    contig_app_page a = { 0, 0, 0, 0 };
    _kernel_swi_regs r;
    uint32_t blk[3] = { 0, 0x8000, 0 };
    memset(&r, 0, sizeof r);
    r.r[0] = 1 << 9 | 1 << 11; r.r[1] = (int)(uintptr_t)blk; r.r[2] = 1;
    if (!sw(OS_Memory, &r)) { a.have_pn = 1; a.pn = blk[0]; }
    blk[0] = 0; blk[1] = 0x8000; blk[2] = 0;
    memset(&r, 0, sizeof r);
    r.r[0] = 1 << 9 | 1 << 13; r.r[1] = (int)(uintptr_t)blk; r.r[2] = 1;
    if (!sw(OS_Memory, &r)) { a.have_pa = 1; a.pa = blk[2]; }
    return a;
}

/* 1 if the page at &8000 is not the one in *before (as far as can be told) */
static inline int contig_app_page_moved(contig_swi_fn *sw, const contig_app_page *before)
{
    contig_app_page now = contig_read_app_page(sw);
    return (before->have_pn && now.have_pn && now.pn != before->pn) ||
           (before->have_pa && now.have_pa && now.pa != before->pa);
}

/* (28 Dec 2026) Which run of pages to ask for.

   OS_Memory 12 gives the lowest run that nobody has locked, in use or not,
   and the claim makes RISC OS copy each page in use somewhere else first. On
   a machine that's been up a while the low memory is full of other programs'
   pages: slow, and only as safe as RISC OS's list of where they are. On an
   ARMX6 that list was wrong (125 MB of pages of a dynamic area that had
   gone): a claim made RISC OS copy a page from where the list said it was,
   nothing was there, and it aborted half-way through.

   So the runs are looked at from the lowest up, passing over the last page in
   use each time, for one with none; failing that, the one with fewest. And a
   page whose entry is wrong (listed at an address where it isn't) is never
   asked for. An older RISC OS, whose free pages are listed as mapped, or that
   ignores R4-R7, gets what OS_Memory 12 says first, as before.

   PRM: OS_ReadMemMapInfo; OS_Memory 0 (a list: bits 8-10 what's given: page number, logical,
   physical; 11-13 what's wanted), 12; OS_DynamicArea 2, 3. */
#define CONTIG_LOOKS 3000                       /* runs looked at, at most, */
#define CONTIG_PAGES (1u << 20)                 /* and pages */
#define CONTIG_APP_END 0x20000000u              /* below it: application space (paged in lazily: not checked) */

typedef struct {
    uint32_t used;                              /* pages in use in the run chosen: RISC OS moves them */
    uint32_t used_at;                           /* one of them: where it's mapped */
    uint32_t bad, bad_page, bad_at;             /* entries found wrong, and the first */
    uint32_t looks;
} contig_look;

/* RISC OS's address for a page that isn't mapped: two pages can't both be anywhere else */
static inline int contig_nowhere(const uint32_t *l, uint32_t pages, uint32_t *nowhere)
{
    for (uint32_t i = 1; !*nowhere && i < pages; i++)
        if (l[3 * i + 1] == l[3 * i - 2]) *nowhere = l[3 * i + 1];
    return *nowhere != 0;
}

/* ... and found out before the first look: pages from all over the memory, of which two that aren't in use give it
   away. (Low memory can be all in use for tens of MB, and then nothing looked at there tells.) */
static inline void contig_learn(contig_swi_fn *sw, uint32_t *nowhere)
{
    uint32_t l[3 * 64], total;
    _kernel_swi_regs r;
    memset(&r, 0, sizeof r);
    if (*nowhere || sw(OS_ReadMemMapInfo, &r) || (total = (uint32_t)r.r[1]) < 1024) return;
    for (uint32_t off = 0; off < 16; off++) {
        for (uint32_t i = 0; i < 64; i++) { l[3 * i] = total / 64 * i + total / 1024 * off; l[3 * i + 1] = l[3 * i + 2] = 0; }
        memset(&r, 0, sizeof r);
        r.r[0] = 1 << 8 | 1 << 12 | 1 << 13; r.r[1] = (int)(uintptr_t)l; r.r[2] = 64;
        if (sw(OS_Memory, &r)) { if ((total /= 2) < 1024) return; off = ~0u; continue; }        /* (pages it can't say) */
        for (uint32_t i = 1; i < 64; i++)
            for (uint32_t j = 0; j < i; j++)
                if (l[3 * i + 1] == l[3 * j + 1]) { *nowhere = l[3 * i + 1]; return; }
    }
}

/* the run from page `first`: how many are in use (*last the last such, *at where it's mapped); -2: can't be told */
static inline int contig_run(contig_swi_fn *sw, uint32_t first, uint32_t pages, uint32_t *l, uint32_t *nowhere,
                             uint32_t *phys, uint32_t *last, uint32_t *at)
{
    _kernel_swi_regs r;
    int used = 0;
    for (uint32_t i = 0; i < pages; i++) { l[3 * i] = first + i; l[3 * i + 1] = l[3 * i + 2] = 0; }
    memset(&r, 0, sizeof r);
    r.r[0] = 1 << 8 | 1 << 12 | 1 << 13; r.r[1] = (int)(uintptr_t)l; r.r[2] = (int)pages;
    if (sw(OS_Memory, &r)) return -2;
    *phys = l[2];
    contig_nowhere(l, pages, nowhere);          /* (none alike: every one's in use, or it's not known yet) */
    for (uint32_t i = 0; i < pages; i++)
        if (l[3 * i + 1] != *nowhere) { used++; *last = i; *at = l[3 * i + 1]; }
    return used;
}

/* after contig_run: 1 if RISC OS's list is wrong about a page of the run (it says the page is at an address where it
   isn't): copying it from there would abort, or copy another's */
static inline int contig_wrong(contig_swi_fn *sw, uint32_t first, uint32_t pages, const uint32_t *l, uint32_t nowhere,
                               contig_look *k)
{
    int wrong = 0;
    for (uint32_t i = 0; i < pages; i++) {
        uint32_t a = l[3 * i + 1], one[3] = { 0, a, 0 };
        _kernel_swi_regs r;
        if (a == nowhere || a < CONTIG_APP_END) continue;
        memset(&r, 0, sizeof r);
        r.r[0] = 1 << 9 | 1 << 11; r.r[1] = (int)(uintptr_t)one; r.r[2] = 1;
        if (sw(OS_Memory, &r) || one[0] != first + i) {
            if (!k->bad++) { k->bad_page = first + i; k->bad_at = a; }
            wrong = 1;
        }
    }
    return wrong;
}

/* the dynamic area an address is in (its whole reserved range), or "?" */
static inline void contig_area(contig_swi_fn *sw, uint32_t at, char *name, size_t len)
{
    _kernel_swi_regs r;
    int a = -1;
    snprintf(name, len, "?");
    for (int n = 0; n < 1000; n++) {
        memset(&r, 0, sizeof r);
        r.r[0] = 3; r.r[1] = a;
        if (sw(0x66, &r) || (a = r.r[1]) == -1) return;
        memset(&r, 0, sizeof r);
        r.r[0] = 2; r.r[1] = a;
        if (!sw(0x66, &r) && (uint32_t)r.r[3] && at - (uint32_t)r.r[3] < (uint32_t)r.r[5] && r.r[8]) {
            snprintf(name, len, "%s", (const char *)(uintptr_t)(uint32_t)r.r[8]);
            return;
        }
    }
}

/* What the look found, for a log, before the claim (one that stops the machine is then the last thing said); NULL if
   there's nothing worth saying */
static inline const char *contig_said(contig_swi_fn *sw, const contig_look *k, uint32_t pages)
{
    static char t[320];
    char name[64];
    int n = 0;
    if (k->bad) {
        contig_area(sw, k->bad_at, name, sizeof name);
        n = snprintf(t, sizeof t, "RISC OS's list of pages is wrong: page &%X is listed at &%08X (in the range of \"%s\"), and isn't "
                     "there. %u such passed over. Restart the machine soon", (unsigned)k->bad_page, (unsigned)k->bad_at,
                     name, (unsigned)k->bad);
    }
    if (k->used && n < (int)sizeof t) {
        contig_area(sw, k->used_at, name, sizeof name);
        snprintf(t + n, sizeof t - (size_t)n, "%s%u of %u pages asked for are in use: RISC OS moves them (one is at &%08X, \"%s\")",
                 n ? "; " : "", (unsigned)k->used, (unsigned)pages, (unsigned)k->used_at,
                 k->used_at < CONTIG_APP_END ? "application space" : name);
    }
    return k->bad || k->used ? t : NULL;
}

typedef struct { uint32_t first, used, at, phys; } contig_best;

/* runs from lo to hi: the first with no page in use, else the one with fewest, into *b if better than what's there.
   check: runs RISC OS's list is wrong about not taken. 0; 1: no use going on (R4-R7 ignored, or the list doesn't
   say); 2: it includes the program's page; *err: OS_Memory 12's, if it had nothing */
static inline int contig_scan(contig_swi_fn *sw, uint32_t pages, uint32_t lo, uint32_t hi, int check,
                              const contig_app_page *app, uint32_t *l, uint32_t *nowhere, contig_look *k, contig_best *b,
                              _kernel_oserror **err)
{
    uint32_t skip = 0, back = 0;                /* (pages: further each time a whole run's in use, to 4 MB) */
    while (b->used && k->looks < CONTIG_LOOKS && k->looks * pages < CONTIG_PAGES && hi > lo && hi - lo >= (pages << 12) - 1) {
        _kernel_swi_regs r;
        _kernel_oserror *e;
        uint32_t phys = 0, last = 0, at = 0, first;
        int used;
        memset(&r, 0, sizeof r);
        r.r[0] = 12 | 1 << 8 | 1 << 9; r.r[1] = (int)(pages << 12); r.r[2] = 12;
        r.r[4] = (int)lo; r.r[5] = 0; r.r[6] = (int)hi; r.r[7] = 0;
        if ((e = sw(OS_Memory, &r)) != NULL) {
            if (skip) { skip = 0; lo = back; continue; }                /* (gone past the end of the memory) */
            if (!*err) *err = e;
            return 0;
        }
        first = (uint32_t)r.r[3];
        k->looks++;
        if (app->have_pn && app->pn - first < pages) return 2;          /* (a RISC OS that ignores R4-R7) */
        used = contig_run(sw, first, pages, l, nowhere, &phys, &last, &at);
        if (used < 0) {
            if (b->used == 0xffffffffu) { b->first = first; b->used = 0; b->phys = 0; }
            return 1;
        }
        if ((uint32_t)used < b->used && !(check && used && contig_wrong(sw, first, pages, l, *nowhere, k))) {
            b->first = first; b->used = (uint32_t)used; b->at = at; b->phys = phys;
        }
        if (phys < lo || (!*nowhere && k->looks >= 8)) return 1;
        skip = (uint32_t)used < pages ? 0 : !skip ? pages < 1024 ? pages : 0 : skip < 512 ? 2 * skip : 1024;
        if (hi - phys < (last + 1 + skip + pages) << 12) {
            if (hi - phys < (last + 1) << 12) return 0;
            skip = 0;
        }
        back = phys + ((last + 1) << 12);
        lo = back + (skip << 12);                                       /* on past the last one in use */
    }
    return 0;
}

/* Page number of the first of `pages` physically contiguous pages, all at or
   below `top` (inclusive) and none of them the page at &8000, in *first;
   claim them next (OS_DynamicArea 21: the recommendation holds only until
   something else takes pages). NULL, or why not. A run with none in use from
   `prefer` up is taken before any below it (0: no preference). `l` has room for `pages`
   entries of 3 words; *k says what was found. */
static inline const char *contig_recommend(contig_swi_fn *sw, uint32_t pages, uint32_t top, uint32_t prefer, const contig_app_page *app,
                                    uint32_t *l, contig_look *k, uint32_t *first)
{
    static char why[320];
    static uint32_t nowhere, from;              /* (from: just after the last free run found: the next is often there) */
    uint32_t lo[2], hi[2];
    contig_best b = { 0, 0xffffffffu, 0, 0 };
    _kernel_oserror *err = NULL;
    int n = 0, stop = 0;
    memset(k, 0, sizeof *k);
    contig_learn(sw, &nowhere);
    if (app->have_pa && app->pa <= top) {
        if (app->pa >= pages << 12) { lo[n] = 0; hi[n] = app->pa - 1; n++; }                  /* below it, */
        if (top - app->pa >= pages << 12) { lo[n] = app->pa + 4096; hi[n] = top; n++; }        /* else above it */
    } else {
        lo[n] = 0; hi[n] = top; n++;                                                           /* (not in the range) */
    }
    if (!n) { snprintf(why, sizeof why, "no room for %u pages either side of the program's page at &8000", (unsigned)pages); return why; }
    for (int check = 0; check < 2; check++) {
        for (int i = 0; !stop && !check && i < n; i++)
            if (from > lo[i] && from >= prefer && from < hi[i]) stop = contig_scan(sw, pages, from, hi[i], 0, app, l, &nowhere, k, &b, &err);
        if (b.used && prefer && !check) {
            b.used = 0xffffffffu;
            for (int i = 0; !stop && i < n; i++)
                if (hi[i] > prefer)
                    stop = contig_scan(sw, pages, lo[i] > prefer ? lo[i] : prefer, hi[i], 0, app, l, &nowhere, k, &b, &err);
            if (b.used) k->looks = 0;
        }
        if (b.used) { stop = 0; b.used = 0xffffffffu; }                 /* (all of it, from the lowest) */
        err = NULL;
        for (int i = 0; !stop && i < n; i++) stop = contig_scan(sw, pages, lo[i], hi[i], check, app, l, &nowhere, k, &b, &err);
        if (b.used == 0xffffffffu) break;
        if (check || !b.used) break;
        /* pages in use: is the list right about them? if not, all again, passing over runs it's wrong about */
        {
            uint32_t phys, last, at;
            if (contig_run(sw, b.first, pages, l, &nowhere, &phys, &last, &at) < 0 ||
                !contig_wrong(sw, b.first, pages, l, nowhere, k)) break;
        }
        b.used = 0xffffffffu; stop = 0; k->looks = 0;
    }
    if (b.used != 0xffffffffu) {
        *first = b.first;
        k->used = b.used;
        k->used_at = b.at;
        if (!b.used) from = b.phys + (pages << 12);
        return NULL;
    }
    if (k->bad)
        snprintf(why, sizeof why, "every run of %u pages has one RISC OS's list is wrong about (&%X, listed at &%08X): restart the machine",
                 (unsigned)pages, (unsigned)k->bad_page, (unsigned)k->bad_at);
    else if (stop == 2)
        snprintf(why, sizeof why, "the only %u contiguous pages include the program's own page at &8000", (unsigned)pages);
    else
        snprintf(why, sizeof why, "OS_Memory 12 (%u pages, up to &%08X): %s", (unsigned)pages, (unsigned)top,
                 err ? err->errmess : "nothing");
    return why;
}

#endif
