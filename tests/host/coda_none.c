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
