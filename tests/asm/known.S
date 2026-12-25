/*
 * Behaviour that QEMU does not model the way the architecture (or a core
 * without AArch32) does. The output is compared with known.expected, which
 * follows the Arm ARM.
 */
    .include "cases.inc"

    /* The syndrome holds op2 in bits [19:17] and op1 in bits [16:14]. */
    case    EL0
    msr     daifset, #2
    case    EL0
    msr     daifclr, #2

    /* SP alignment checking, which QEMU leaves out. */
    case    EL0, 1 << 4
    sub     sp, sp, #8
    ldr     x2, [sp]
    case    EL1T, 1 << 3
    sub     sp, sp, #8
    str     x2, [sp, #8]!
    case    EL1T, 1 << 3
    sub     sp, sp, #8
    ldp     x2, x3, [sp], #16
    case    EL1T, 1 << 3
    sub     sp, sp, #8
    ldar    x2, [sp]

    /* Returning to AArch32 is illegal. */
    case    EL1H
    mov     x2, #0x3d0
    msr     spsr_el1, x2
    adr     x2, 1f
    msr     elr_el1, x2
    eret
    nop
1:  svc     #0

    end_cases
