/*
 * coda_none.c - the coda backend's register access for host programs
 * that never reach the i.MX6 (hwvideo_test, the FFmpeg tests): with
 * ReelHWAccel$CODAFirmware unset, coda_why_not reads no hardware, so
 * these are never called.
 *
 * Part of riscos-reelhwaccel (tests/host). GPL version 2.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

uint32_t hwv_coda_read(uint32_t addr) { fprintf(stderr, "FAIL: coda register read &%08X\n", (unsigned)addr); abort(); }
void hwv_coda_write(uint32_t addr, uint32_t value) { (void)value; fprintf(stderr, "FAIL: coda register write &%08X\n", (unsigned)addr); abort(); }
void hwv_coda_call(uint32_t fn, uint32_t r0, uint32_t r1) { (void)r0; (void)r1; fprintf(stderr, "FAIL: coda cache call &%08X\n", (unsigned)fn); abort(); }
void hwv_coda_copy(void *dst, const void *src, uint32_t n) { (void)src; fprintf(stderr, "FAIL: copy into &%08X (%u bytes)\n", (unsigned)(uintptr_t)dst, (unsigned)n); abort(); }
