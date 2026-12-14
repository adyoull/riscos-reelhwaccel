/*
 * coda_svc.S - CODAProbe's register and memory access in SVC mode: an
 * OS_Memory 13 mapping and PCI_RAMAlloc memory aren't user accessible, so
 * reads, writes and copies happen between OS_EnterOS and OS_LeaveOS, with
 * a DSB so that what was written has reached the device (or memory) before
 * the next register write can start the VPU.
 *
 * Part of riscos-reelhwaccel (tools/codaprobe). GPL version 2.
 */
        .syntax unified
        .arm
        .arch   armv7-a
        .text

/* uint32_t coda_svc_read(uint32_t addr) */
        .global coda_svc_read
        .type   coda_svc_read, %function
coda_svc_read:
        push    {r4, lr}
        mov     r4, r0
        swi     0x16                            @ OS_EnterOS
        dsb
        ldr     r4, [r4]
        swi     0x7C                            @ OS_LeaveOS
        mov     r0, r4
        pop     {r4, pc}
        .size   coda_svc_read, . - coda_svc_read

/* void coda_svc_write(uint32_t addr, uint32_t value) */
        .global coda_svc_write
        .type   coda_svc_write, %function
coda_svc_write:
        push    {r4, r5, lr}
        mov     r4, r0
        mov     r5, r1
        swi     0x16
        dsb
        str     r5, [r4]
        dsb
        swi     0x7C
        pop     {r4, r5, pc}
        .size   coda_svc_write, . - coda_svc_write

/* void coda_svc_copy(void *dst, const void *src, uint32_t n): n a multiple
   of 4, both word aligned */
        .global coda_svc_copy
        .type   coda_svc_copy, %function
coda_svc_copy:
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
        .size   coda_svc_copy, . - coda_svc_copy
