/* Start-up and vectors for the C tests. */
    .section .text.start, "ax"
    .global _start, secondary_entry, exit
    .weak   secondary_main
_start:
    ldr     x0, =stack_top
    mov     sp, x0
    bl      setup
    bl      main
exit:
    ldr     x1, =exit_block
    str     x0, [x1, #8]
    mov     w0, #0x18
    hlt     #0xf000

/* PSCI entry point: x0 = context, which is the core number. */
secondary_entry:
    ldr     x1, =stack_top
    sub     x1, x1, x0, lsl #14
    mov     sp, x1
    mov     x19, x0
    bl      setup
    mov     x0, x19
    bl      secondary_main
1:  wfi
    b       1b

setup:
    ldr     x1, =vectors
    msr     vbar_el1, x1
    mov     x1, #3 << 20
    msr     cpacr_el1, x1
    isb
    ret

    .balign 2048
vectors:
    .rept   4
    mov     w0, #98                 /* synchronous: unexpected */
    b       fail
    .balign 128
    stp     x0, x30, [sp, #-16]!    /* IRQ */
    mov     w0, #0
    bl      interrupt
    ldp     x0, x30, [sp], #16
    eret
    .balign 128
    stp     x0, x30, [sp, #-16]!    /* FIQ */
    mov     w0, #1
    bl      interrupt
    ldp     x0, x30, [sp], #16
    eret
    .balign 128
    mov     w0, #97                 /* SError */
    b       fail
    .balign 128
    .endr
fail:
    mrs     x2, esr_el1
    mrs     x3, elr_el1
    mrs     x4, far_el1
    b       exit

interrupt:                          /* saves what a C function may change */
    sub     sp, sp, #176
    stp     x1, x2, [sp]
    stp     x3, x4, [sp, #16]
    stp     x5, x6, [sp, #32]
    stp     x7, x8, [sp, #48]
    stp     x9, x10, [sp, #64]
    stp     x11, x12, [sp, #80]
    stp     x13, x14, [sp, #96]
    stp     x15, x16, [sp, #112]
    stp     x17, x18, [sp, #128]
    stp     x29, x30, [sp, #144]
    bl      irq_handler
    ldp     x1, x2, [sp]
    ldp     x3, x4, [sp, #16]
    ldp     x5, x6, [sp, #32]
    ldp     x7, x8, [sp, #48]
    ldp     x9, x10, [sp, #64]
    ldp     x11, x12, [sp, #80]
    ldp     x13, x14, [sp, #96]
    ldp     x15, x16, [sp, #112]
    ldp     x17, x18, [sp, #128]
    ldp     x29, x30, [sp, #144]
    add     sp, sp, #176
    ret

    .data
    .balign 8
exit_block:
    .quad   0x20026, 0
    .bss
    .balign 16
    .space  8 * 16384
stack_top:
