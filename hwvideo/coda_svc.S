/*
 * coda_svc.S - hwvideo coda backend: register access in SVC mode: an
 * OS_Memory 13 mapping and PCI_RAMAlloc memory aren't user accessible, so
 * reads, writes and copies happen between OS_EnterOS and OS_LeaveOS, with
 * a DSB so that what was written has reached the device (or memory) before
 * the next register write can start the VPU.
 *
 * Part of riscos-reelhwaccel (hwvideo). GPL version 2.
 */
        .syntax unified
        .arm
        .arch   armv7-a
        .text

/* uint32_t hwv_coda_read(uint32_t addr) */
        .global hwv_coda_read
        .type   hwv_coda_read, %function
hwv_coda_read:
        push    {r4, lr}
        mov     r4, r0
        swi     0x16                            @ OS_EnterOS
        dsb
        ldr     r4, [r4]
        swi     0x7C                            @ OS_LeaveOS
        mov     r0, r4
        pop     {r4, pc}
        .size   hwv_coda_read, . - hwv_coda_read

/* void hwv_coda_write(uint32_t addr, uint32_t value) */
        .global hwv_coda_write
        .type   hwv_coda_write, %function
hwv_coda_write:
        push    {r4, r5, lr}
        mov     r4, r0
        mov     r5, r1
        swi     0x16
        dsb
        str     r5, [r4]
        dsb
        swi     0x7C
        pop     {r4, r5, pc}
        .size   hwv_coda_write, . - hwv_coda_write

/* void hwv_coda_copy(void *dst, const void *src, uint32_t n): n a multiple
   of 4, both word aligned */
        .global hwv_coda_copy
        .type   hwv_coda_copy, %function
hwv_coda_copy:
        push    {r4-r6, lr}
        mov     r4, r0
        mov     r5, r1
        mov     r6, r2
        swi     0x16
1:      subs    r6, r6, #4
        blt     2f
        ldr     r0, [r5], #4
        str     r0, [r4], #4
        b       1b
2:      dsb
        swi     0x7C
        pop     {r4-r6, pc}
        .size   hwv_coda_copy, . - hwv_coda_copy

/* void hwv_coda_call(uint32_t fn, uint32_t r0, uint32_t r1): fn (a kernel
   ARMop: here the data cache cleaned and invalidated over [r0, r1))
   called in SVC mode, as hevcdec_svc_call */
        .global hwv_coda_call
        .type   hwv_coda_call, %function
hwv_coda_call:
        push    {r4-r6, lr}
        mov     r4, r0
        mov     r5, r1
        mov     r6, r2
        swi     0x16                            @ OS_EnterOS
        mov     r0, r5
        mov     r1, r6
        blx     r4
        swi     0x7C                            @ OS_LeaveOS
        pop     {r4-r6, pc}
        .size   hwv_coda_call, . - hwv_coda_call
