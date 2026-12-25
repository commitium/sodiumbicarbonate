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

    /* Performance monitors: counter 0 overflows into 1, whose event is CHAIN. */
    case    EL1H
    mov     x2, #0x41
    msr     pmcr_el0, x2
    msr     pmevtyper0_el0, xzr
    mov     x2, #0x1e
    msr     pmevtyper1_el0, x2
    mov     x2, #0xfffffffe
    msr     pmevcntr0_el0, x2
    mov     x2, #7
    msr     pmevcntr1_el0, x2
    mov     x2, #3
    msr     pmcntenset_el0, x2
    mov     x2, #1
    msr     pmswinc_el0, x2
    msr     pmswinc_el0, x2
    msr     pmswinc_el0, x2
    isb
    mrs     x2, pmevcntr0_el0       /* 100000001, as all 64 bits count */
    mrs     x3, pmevcntr1_el0       /* 8 */
    mrs     x4, pmovsset_el0        /* 1 */
    orr     x2, x2, x3, lsl #40
    orr     x2, x2, x4, lsl #60
    msr     far_el1, x2
    svc     #0

    /* One instruction takes one cycle, and only EL0's count here. */
    case    EL1H
    mov     x2, #-1
    msr     pmcntenclr_el0, x2
    mov     x2, #0x47
    msr     pmcr_el0, x2
    mov     x2, #0x8
    msr     pmevtyper0_el0, x2      /* INST_RETIRED */
    ldr     x2, =0x80000008
    msr     pmevtyper1_el0, x2      /* not at EL1 */
    msr     pmccfiltr_el0, xzr
    ldr     x2, =0x80000003
    msr     pmcntenset_el0, x2
    nop
    nop
    nop
    msr     pmcntenclr_el0, x2
    mrs     x2, pmevcntr0_el0
    mrs     x3, pmevcntr1_el0
    mrs     x4, pmccntr_el0
    orr     x2, x2, x3, lsl #16
    orr     x2, x2, x4, lsl #32
    msr     far_el1, x2
    svc     #0

    /* EL0 may use what PMUSERENR_EL0 allows: nothing. */
    .irp    access, pmccntr_el0, pmcr_el0, pmxevcntr_el0
    case    EL0
    mrs     x2, \access
    .endr
    case    EL0
    msr     pmswinc_el0, xzr

    end_cases
