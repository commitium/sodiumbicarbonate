/* Traps from EL0 and EL1 to EL2, compared with QEMU. */
    .equ    TOP, 2
    .include "hyp.inc"
    common_cases

    /* Exceptions within EL2 itself. */
    case    EL2H
    hvc     #1
    case    EL2H
    svc     #2
    case    EL2H
    brk     #3
    case    EL2H
    smc     #4
    case    EL2H
    mrs     x2, scr_el3
    case    EL2H
    udf     #0
    case    EL2H, 0, 0x33ff | 1 << 10
    fadd    d0, d0, d0
    case    0x3c8                   /* EL2t */
    hvc     #5
    case    EL2H
    msr     spsr_el2, x1
    mov     x2, #0x3cd              /* EL3 does not exist */
    msr     spsr_el2, x2
    adr     x2, 1f
    msr     elr_el2, x2
    eret
1:  nop
    .irp    hcr, 0, 1 << 4
    case    0x349, \hcr, irq=1             /* EL2h with interrupts unmasked */
    nop
    nop
    hvc     #0
    case    0x348, \hcr, irq=1
    nop
    nop
    hvc     #0
    .endr
    end_cases
