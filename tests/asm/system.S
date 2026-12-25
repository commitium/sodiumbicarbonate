/* Exceptions, traps and PSTATE at EL0 and EL1, compared with QEMU. */
    .include "cases.inc"

    /* Exception-generating instructions and vectors. */
    case    EL0
    svc     #0
    case    EL0 | 0xf0000000
    svc     #0xffff
    case    EL1T
    svc     #1
    case    EL1H
    svc     #2
    case    EL1H | PAN | DIT
    svc     #3
    case    EL1H, 1 << 23           /* SPAN set: PAN is left alone */
    svc     #4
    case    EL0, 1 << 23
    svc     #5
    case    EL1H | UAO
    brk     #0x77
    case    EL0
    brk     #1
    case    EL0
    hvc     #0
    case    EL0
    smc     #0
    case    EL0
    eret
    case    EL0
    udf     #0
    case    EL0
    hlt     #3
    case    EL1H
    udf     #9
    case    EL1H
    .inst   0xd4a00001              /* dcps1 outside debug state */

    /* Registers EL0 may or may not reach. */
    .macro  each_el0 insn:vararg
    case    EL0
    \insn
    svc     #0
    case    EL0, (1 << 9) | (1 << 14) | (1 << 15) | (1 << 26), 0x300000, 0x303
    \insn
    svc     #0
    .endm
    each_el0 mrs x0, ctr_el0
    each_el0 mrs x0, dczid_el0
    each_el0 mrs x0, daif
    each_el0 msr daif, x1
    case    EL0, 1 << 9
    msr     daifset, #2
    msr     daifclr, #1
    svc     #0
    each_el0 msr spsel, #1
    each_el0 msr pan, #1
    each_el0 msr dit, #1
    each_el0 mrs x0, currentel
    each_el0 mrs x0, midr_el1
    each_el0 mrs x0, mpidr_el1
    each_el0 mrs x0, id_aa64isar0_el1
    each_el0 mrs x0, id_aa64pfr1_el1
    each_el0 mrs x0, s3_0_c0_c7_7
    each_el0 mrs x0, sctlr_el1
    each_el0 mrs x0, tpidr_el1
    each_el0 mrs x0, tpidr_el0
    each_el0 msr tpidr_el0, x1
    each_el0 mrs x0, tpidrro_el0
    each_el0 msr tpidrro_el0, x1
    each_el0 mrs x0, cntvct_el0
    each_el0 mrs x0, cntpct_el0
    each_el0 mrs x0, cntv_ctl_el0
    each_el0 mrs x0, cntp_cval_el0
    each_el0 mrs x0, vbar_el1
    each_el0 mrs x0, esr_el2
    each_el0 mrs x0, scr_el3
    each_el0 msr ttbr0_el1, x1
    each_el0 dc zva, x0
    each_el0 dc cvac, x0
    each_el0 dc cvau, x0
    each_el0 dc civac, x0
    each_el0 dc ivac, x0
    each_el0 ic ivau, x0
    each_el0 ic iallu
    each_el0 tlbi vmalle1
    each_el0 at s1e1r, x0
    each_el0 mrs x3, nzcv
    each_el0 clrex
    each_el0 isb

    /* Wait instructions trap from EL0 unless allowed. */
    case    EL0
    wfi
    case    EL0
    wfe
    case    EL0, (1 << 16) | (1 << 18)
    sev
    wfe
    svc     #0

    /* Registers of higher levels are undefined at EL1. */
    case    EL1H
    mrs     x0, esr_el2
    case    EL1H
    msr     vbar_el3, x0
    case    EL1H
    mrs     x0, sp_el1
    case    EL1T
    mrs     x0, sp_el0
    case    EL1H
    msr     currentel, x0
    case    EL1H
    msr     midr_el1, x0

    /* FP access traps. */
    .macro  fp_cases insn:vararg
    case    EL0, 0, 0
    \insn
    svc     #0
    case    EL0, 0, 0x100000
    \insn
    svc     #0
    case    EL1H, 0, 0x100000
    \insn
    svc     #0
    case    EL1H, 0, 0x200000
    \insn
    svc     #0
    .endm
    fp_cases fadd d0, d0, d0
    fp_cases add v0.4s, v0.4s, v0.4s
    fp_cases ldr q0, [x0]
    fp_cases ldp d0, d1, [x0]
    fp_cases ld1 {v0.16b}, [x0]
    fp_cases mrs x0, fpcr
    fp_cases msr fpsr, x0
    fp_cases fmov x0, d0

    /* Alignment: PC, SP and data (the MMU is off, so data is Device). */
    case    EL0
    adr     x2, .
    add     x2, x2, #2
    br      x2
    case    EL1H
    adr     x2, .
    add     x2, x2, #1
    blr     x2
    case    EL0
    sub     sp, sp, #8
    ldr     x2, [sp]
    svc     #0
    case    EL1T, 1 << 3
    sub     sp, sp, #8
    prfm    pldl1keep, [sp]
    svc     #0
    case    EL1H
    ldr     x2, [x0, #3]
    case    EL0
    strh    w2, [x0, #1]
    case    EL1H
    ldxr    x2, [x0]
    add     x0, x0, #4
    stxr    w3, x2, [x0]
    case    EL1H
    add     x0, x0, #12
    ldadd   x1, x2, [x0]

    /* Illegal exception returns set IL and the next instruction traps. */
    .macro  illegal value
    case    EL1H
    ldr     x2, =\value
    msr     spsr_el1, x2
    adr     x2, 1f
    msr     elr_el1, x2
    eret
    nop
1:  svc     #0
    .endm
    illegal 0x3c9                   /* EL2h, which does not exist */
    illegal 0x3cd                   /* EL3h */
    illegal 0x3c1                   /* EL0 with SPSel set */
    illegal 0x3c2
    illegal 0x1003c5                /* legal target, but IL is set */
    .ltorg

    /* PSTATE fields. */
    case    EL1H
    msr     daifclr, #13
    svc     #0
    case    EL1H
    msr     daif, xzr
    msr     daifset, #5
    svc     #0
    case    EL1H
    msr     pan, #1
    msr     uao, #1
    msr     dit, #1
    svc     #0
    case    EL1H
    cfinv
    svc     #0
    case    EL0
    mov     x2, #0xf0000000
    msr     nzcv, x2
    axflag
    svc     #0
    case    EL1H
    msr     spsel, #0
    mov     x2, #0x40
    mov     sp, x2
    msr     spsel, #1
    mrs     x2, sp_el0
    cmp     x2, #0x40
    svc     #0

    /* SVE needs both CPACR_EL1.ZEN and FPEN. */
    .irp    spsr, EL0, EL1H
    .irp    zen, 0, 1, 2, 3
    .irp    fpen, 0, 1, 2, 3
    case    \spsr, 0, \fpen << 20 | \zen << 16
    ptrue   p0.b
    svc     #0
    case    \spsr, 0, \fpen << 20 | \zen << 16
    rdvl    x2, #1
    svc     #0
    .endr
    case    \spsr, 0, 3 << 20 | \zen << 16     /* known.S has other values of FPEN */
    mrs     x2, s3_0_c1_c2_0        /* ZCR_EL1 */
    svc     #0
    .endr
    .endr

    /* SME needs CPACR_EL1.SMEN. In streaming mode, SVE does too, and not ZEN. */
    .irp    spsr, EL0, EL1H
    .irp    smen, 0, 1, 2, 3
    .irp    others, 0, 3 << 16, 3 << 20, 3 << 20 | 3 << 16
    case    \spsr, 0, \smen << 24 | \others
    rdsvl   x2, #1
    svc     #0
    case    \spsr, 0, \smen << 24 | \others
    mrs     x2, svcr
    svc     #0
    case    \spsr, 0, \smen << 24 | \others
    smstart sm
    ptrue   p0.b
    mrs     x2, svcr
    smstop
    svc     #0
    case    \spsr, 0, \smen << 24 | \others
    smstart
    zero    {za}
    svc     #0
    case    \spsr, 0, \smen << 24 | \others
    mrs     x2, tpidr2_el0
    svc     #0
    .endr
    .endr
    .endr

    /* Memory-copy instructions need permission from EL0. */
    case    EL0
    mov     x2, #0
    mov     x1, x0
    cpyfp   [x0]!, [x1]!, x2!
    svc     #0

    end_cases
