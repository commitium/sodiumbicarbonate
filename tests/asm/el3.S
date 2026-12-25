/* Traps to EL3 and through EL2, compared with QEMU. */
    .equ    TOP, 3
    .include "hyp.inc"
    common_cases

    .macro  scr_cases spsr
    case    \spsr
    smc     #0x77
    case    \spsr, 0, 0x33ff, 3, SCR | 1 << 7 | 1 << 12     /* SMD */
    mov     x27, #2
    smc     #0x77
    case    \spsr, 1 << 19, 0x33ff, 3, SCR | 1 << 7 | 1 << 12
    mov     x27, #2
    smc     #0x77
    case    \spsr, 0, 0x33ff, 3, SCR & ~(1 << 8)    /* HCE clear */
    hvc     #0x77
    case    \spsr, 0, 0x33ff, 3, SCR | 1 << 12      /* TWI */
    wfi
    svc     #0
    case    \spsr, 0, 0x33ff, 3, SCR | 1 << 13      /* TWE */
    wfe
    svc     #0
    case    \spsr, 1 << 13, 0x33ff, 3, SCR | 1 << 12
    wfi
    svc     #0
    case    \spsr, 0, 0x33ff, 3, SCR, 1 << 10       /* TFP */
    fadd    d0, d0, d0
    svc     #0
    case    \spsr, 0, 0x33ff | 1 << 10, 3, SCR, 1 << 10
    fadd    d0, d0, d0
    svc     #0
    case    \spsr, 0, 0x33ff, 3, SCR, 1 << 31       /* TCPAC */
    mrs     x2, cpacr_el1
    svc     #0
    case    \spsr, 0, 0x33ff, 3, SCR, 1 << 31
    mrs     x2, cptr_el2
    svc     #0
    case    \spsr
    mrs     x2, cntps_ctl_el1
    svc     #0
    case    \spsr, 0, 0x33ff, 3, SCR | 1 << 11      /* ST */
    mrs     x2, cntps_ctl_el1
    svc     #0
    case    \spsr
    mrs     x2, scr_el3
    case    \spsr
    udf     #0
    .endm
    scr_cases EL0
    scr_cases EL1H
    scr_cases EL2H
    case    0x3cd
    smc     #1
    case    0x3cc
    svc     #2
    case    0x3cd
    hvc     #3
    case    0x3cd
    brk     #4
    case    0x3cd, 0, 0x33ff, 3, SCR, 1 << 10
    fadd    d0, d0, d0
    case    0x3cd, 0, 0x33ff | 1 << 10
    fadd    d0, d0, d0
    smc     #0
    /* SCR_EL3.IRQ takes interrupts to EL3 whatever PSTATE.I says. */
    .irp    scr, 0, 1 << 1, 1 << 2
    .irp    spsr, 0x3c0, 0x340, 0x3c5, 0x345, 0x3c9, 0x349
    case    \spsr, 1 << 4, 0x33ff, 3, SCR | \scr, irq=1
    nop
    smc     #0
    .endr
    .endr
    end_cases
