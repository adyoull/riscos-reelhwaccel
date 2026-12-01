/*
 * hevcdec_svc.S - the HEVC block's registers from RISC OS: an OS_Memory 13
 * mapping isn't user readable, so reads and writes happen in SVC mode
 * (OS_EnterOS ... OS_LeaveOS). A DSB first, so that what the program wrote
 * to the block's (uncached, buffered) memory has reached it before a
 * register write can start the block.
 *
 * Part of riscos-reelhwaccel (hevcdec/). GPL version 2.
 */
        .syntax unified
        .arm
        .arch   armv7-a
        .text

/* void hevcdec_svc_writes(uint32_t base, const uint32_t *pairs, int n):
   n (offset, value) pairs, in order */
        .global hevcdec_svc_writes
        .type   hevcdec_svc_writes, %function
hevcdec_svc_writes:
        push    {r4-r6, lr}
        mov     r4, r0
        mov     r5, r1
        mov     r6, r2
        swi     0x16                            @ OS_EnterOS
        dsb
        cmp     r6, #0
        ble     2f
1:      ldmia   r5!, {r0, r1}
        str     r1, [r4, r0]
        subs    r6, r6, #1
        bne     1b
        dsb
2:      swi     0x7C                            @ OS_LeaveOS
        pop     {r4-r6, pc}
        .size   hevcdec_svc_writes, . - hevcdec_svc_writes

/* uint32_t hevcdec_svc_read(uint32_t addr) */
        .global hevcdec_svc_read
        .type   hevcdec_svc_read, %function
hevcdec_svc_read:
        push    {r4, lr}
        mov     r4, r0
        swi     0x16
        dsb
        ldr     r4, [r4]
        swi     0x7C
        mov     r0, r4
        pop     {r4, pc}
        .size   hevcdec_svc_read, . - hevcdec_svc_read

/* void hevcdec_svc_call(uint32_t fn, uint32_t r0, uint32_t r1): fn (a
   kernel ARMop) called in SVC mode with r0, r1 */
        .global hevcdec_svc_call
        .type   hevcdec_svc_call, %function
hevcdec_svc_call:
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
        .size   hevcdec_svc_call, . - hevcdec_svc_call

/* (0.1.18) void hevcdec_svc_cci_mva(uint32_t start, uint32_t end): every data cache
   line of [start, end) cleaned and invalidated to the point of coherency by address
   (DCCIMVAC), the line size from CTR. Done by address, not set/way, because on a
   multicore CPU that reaches the other cores' caches too (shareable memory), so a
   frame can be read on another core afterwards: kernel ARMops may clean whole caches
   by set/way for a big range, which reaches only this core's own. */
        .global hevcdec_svc_cci_mva
        .type   hevcdec_svc_cci_mva, %function
hevcdec_svc_cci_mva:
        push    {r4-r6, lr}
        mov     r4, r0
        mov     r5, r1
        swi     0x16                            @ OS_EnterOS
        mrc     p15, 0, r6, c0, c0, 1           @ CTR: DminLine, log2 words, in bits 16-19
        ubfx    r6, r6, #16, #4
        mov     r0, #4
        lsl     r6, r0, r6                      @ the smallest line, in bytes
        sub     r0, r6, #1
        bic     r4, r4, r0
        dsb
1:      cmp     r4, r5
        bhs     2f
        mcr     p15, 0, r4, c7, c14, 1          @ DCCIMVAC
        add     r4, r4, r6
        b       1b
2:      dsb
        swi     0x7C                            @ OS_LeaveOS
        pop     {r4-r6, pc}
        .size   hevcdec_svc_cci_mva, . - hevcdec_svc_cci_mva

        .section .note.GNU-stack, "", %progbits
