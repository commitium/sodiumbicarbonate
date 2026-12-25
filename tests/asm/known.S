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

    /* ZCR_EL1 does not depend on CPACR_EL1.FPEN. */
    case    EL1H, 0, 3 << 16
    mrs     x2, s3_0_c1_c2_0
    svc     #0
    case    EL1H, 0, 1 << 20
    mrs     x2, s3_0_c1_c2_0
    svc     #0

    /* A load that suppresses faults does not read Device memory (the MMU is off). */
    .macro  suppressed insn:vararg
    case    EL1H, 0, 3 << 20 | 3 << 16
    mov     x2, #-1
    str     x2, [x0]
    str     x2, [x0, #8]
    setffr
    ptrue   p0.b
    \insn
    mov     x2, v0.d[0]
    mov     x3, v0.d[1]
    rdffr   p1.b
    cntp    x4, p0, p1.b
    and     x2, x2, #0xff
    and     x3, x3, #0xff
    orr     x2, x2, x3, lsl #8
    orr     x2, x2, x4, lsl #16
    msr     far_el1, x2             /* bytes from both elements, then FFR's length */
    svc     #0
    .endm
    suppressed ldnf1d {z0.d}, p0/z, [x0]
    suppressed ldff1d {z0.d}, p0/z, [x0]

    /* Returning to AArch32 is illegal. */
    case    EL1H
    mov     x2, #0x3d0
    msr     spsr_el1, x2
    adr     x2, 1f
    msr     elr_el1, x2
    eret
    nop
1:  svc     #0

    /* A disabled ZT0 has its own reason in the syndrome. */
    case    EL0, 0, 3 << 24 | 3 << 20
    smstart za
    zero    {zt0}

    end_cases
