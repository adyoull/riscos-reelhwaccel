@ header.s - HWVideoIPU's module header, entry veneers, interrupt and
@ ticker veneers, and the SWI call for the C (ipum.c, freestanding). All
@ position independent (offsets from the module's base).
@ Part of riscos-reelhwaccel (hwvideo). GPL version 2 (see COPYING).

        .syntax unified
        .arm
        .section .text.header, "ax"
        .global module_base
module_base:
        .word   0                               @ start
        .word   init_veneer - module_base       @ initialisation
        .word   final_veneer - module_base      @ finalisation
        .word   0                               @ service calls
        .word   title - module_base
        .word   help - module_base
        .word   cmd_table - module_base
        .word   0, 0, 0, 0                      @ no SWIs
        .word   0                               @ messages
        .word   flags - module_base

title:  .asciz  "HWVideoIPU"
help:   .asciz  "HWVideoIPU\t0.03 (24 Dec 2026) IPU2's and the VPU's interrupts for hwvideo (riscos-reelhwaccel)"
        .balign 4
flags:  .word   1                               @ 32-bit compatible

cmd_table:
        .asciz  "HWVideoIPU"
        .balign 4
        .word   cmd_veneer - module_base, 0x00000000, syn - module_base, hlp - module_base
        .word   0
syn:    .asciz  "Syntax: *HWVideoIPU"
hlp:    .asciz  "*HWVideoIPU says whether IPU2's and the VPU's interrupts are in use for hwvideo, and counts what they do.\r"
        .balign 4

        .macro  ret_err
        cmp     r0, #0
        ldmfdeq sp!, {r4-r11, pc}
        cmp     r0, #0x80000000
        cmnvc   r0, #0x80000000                 @ V set
        ldmfd   sp!, {r4-r11, pc}
        .endm

init_veneer:                                    @ r12 -> private word
        stmfd   sp!, {r4-r11, lr}
        mov     r0, r12
        bl      ipum_init
        ret_err

final_veneer:
        stmfd   sp!, {r4-r11, lr}
        mov     r0, r12
        bl      ipum_final
        ret_err

cmd_veneer:                                     @ r0 tail, r1 parameters, r12 -> private word
        stmfd   sp!, {r4-r11, lr}
        mov     r2, r12
        bl      ipum_command
        ret_err

@ The device vector handler: IRQ mode, IRQs off, r12 = the workspace. May
@ corrupt r0-r3 and r12. The C does the work; then the device is cleared
@ (HAL_IRQClear), or disabled if it keeps coming with nothing of ours.
        .global ipum_irq_veneer
        .type   ipum_irq_veneer, %function
ipum_irq_veneer:
        stmfd   sp!, {r4, r9, lr}
        mov     r4, r12
        mov     r0, r4
        bl      ipum_irq
        cmp     r0, #0
        ldr     r9, [r4, #WS_HAL_SB]
        ldr     r0, [r4, #WS_DEVICE]
        beq     1f
        mov     lr, pc
        ldr     pc, [r4, #WS_HAL_DISABLE]      @ HAL_IRQDisable(device)
        ldr     r0, [r4, #WS_DEVICE]
1:      mov     lr, pc
        ldr     pc, [r4, #WS_HAL_CLEAR]        @ HAL_IRQClear(device)
        ldmfd   sp!, {r4, r9, pc}

@ The same for the VPU's (vpum.c), with its own workspace.
        .global vpum_irq_veneer
        .type   vpum_irq_veneer, %function
vpum_irq_veneer:
        stmfd   sp!, {r4, r9, lr}
        mov     r4, r12
        mov     r0, r4
        bl      vpum_irq
        cmp     r0, #0
        ldr     r9, [r4, #WS_V_HAL_SB]
        ldr     r0, [r4, #WS_V_DEVICE]
        beq     1f
        mov     lr, pc
        ldr     pc, [r4, #WS_V_HAL_DISABLE]
        ldr     r0, [r4, #WS_V_DEVICE]
1:      mov     lr, pc
        ldr     pc, [r4, #WS_V_HAL_CLEAR]
        ldmfd   sp!, {r4, r9, pc}

@ uint32_t vpum_mono(void): OS_ReadMonotonicTime, from IRQ mode with IRQs
@ off: a SWI uses R14_svc, so it's kept over it
        .global vpum_mono
vpum_mono:
        stmfd   sp!, {r4, lr}
        mrs     r4, cpsr
        orr     r0, r4, #0x80
        bic     r0, r0, #0x1f
        orr     r0, r0, #0x13
        msr     cpsr_c, r0                      @ SVC mode, IRQs off
        stmfd   sp!, {r4, lr}
        swi     0x20042                         @ XOS_ReadMonotonicTime
        ldmfd   sp!, {r4, lr}
        msr     cpsr_c, r4
        ldmfd   sp!, {r4, pc}

@ uint32_t vpum_count(void *fn, void *sb): HAL_CounterRead
        .global vpum_count
vpum_count:
        stmfd   sp!, {r4, r9, r12, lr}
        mov     r9, r1
        blx     r0
        ldmfd   sp!, {r4, r9, r12, pc}

@ The ticker (OS_CallEvery): r12 = the workspace; every register kept.
        .global ipum_tick_veneer
        .type   ipum_tick_veneer, %function
ipum_tick_veneer:
        stmfd   sp!, {r0-r3, r12, lr}
        mov     r0, r12
        bl      ipum_tick
        ldmfd   sp!, {r0-r3, r12, pc}

@ int ipum_swi(int swi, uint32_t *r): r[0..9] in and out; 0 or the error block
        .global ipum_swi
ipum_swi:
        stmfd   sp!, {r4-r11, lr}
        mov     r12, r0
        orr     r12, r12, #0x20000              @ X bit
        mov     r11, r1
        ldmia   r11, {r0-r9}
        swi     0x20071                         @ XOS_CallASWIR12
        stmia   r11, {r0-r9}
        movvc   r0, #0
        ldmfd   sp!, {r4-r11, pc}

        .section .note.GNU-stack, "", %progbits
