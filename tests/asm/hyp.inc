/*
 * Traps and exceptions taken to EL2 and EL3. TOP is the level the test runs
 * at. Each case enters a lower level with chosen controls and ends when an
 * exception reaches TOP; handlers in between pass theirs on with HVC or SMC.
 * Prints vector, ESR, SPSR, ELR and FAR of TOP, then ESR and ELR of the levels
 * below. ELRs are relative to the case.
 */
    .include "common.inc"
    .arch   armv9.2-a+sve2+sme2

    .equ    SPSR_MASK, 0xf1f003cf
    .equ    EL0, 0x3c0
    .equ    EL1H, 0x3c5
    .equ    EL2H, 0x3c9
    .equ    RW, 1 << 31
    .equ    SCR, 0x531              /* RW, HCE, NS */

    .macro  mrst reg, name
    .if     TOP == 3
    mrs     \reg, \name\()_el3
    .else
    mrs     \reg, \name\()_el2
    .endif
    .endm
    .macro  msrt name, reg
    .if     TOP == 3
    msr     \name\()_el3, \reg
    .else
    msr     \name\()_el2, \reg
    .endif
    .endm

    .section .cases, "a"
    .balign 8
cases:
    .text

    .macro  case spsr, hcr=0, cptr2=0x33ff, cnthctl=3, scr=SCR, cptr3=0, irq=0
    .section .cases, "a"
    .quad   9f, \spsr, \hcr | RW, \cptr2, \cnthctl, \scr, \cptr3, \irq
    .text
    .balign 8
9:
    .endm

    /*
     * One vector table per level. A case that disables the usual way up sets
     * x27 to 1 for an SMC or 2 for a WFI, and the control that traps it.
     */
    .macro  vectors name, action:vararg
    .balign 2048
\name:
    .irp    off, 0x000, 0x080, 0x100, 0x180, 0x200, 0x280, 0x300, 0x380, 0x400, 0x480, 0x500, 0x580, 0x600, 0x680, 0x700, 0x780
    .org    \name + \off
    cbnz    x27, 1f
    \action #\off
1:  cmp     x27, #1
    b.ne    2f
    smc     #\off
2:  wfi
    b       2b
    .endr
    .org    \name + 0x800
    .endm

main:
    str     x30, [sp, #-16]!
    ldr     x0, =top_vectors
    msrt    vbar, x0
    ldr     x0, =el1_vectors
    msr     vbar_el1, x0
    .if     TOP == 3
    ldr     x0, =el2_vectors
    msr     vbar_el2, x0
    mov     x0, #0x531
    msr     scr_el3, x0
    isb
    ldr     x0, =0x30c50830
    msr     sctlr_el2, x0
    .endif
    bl      prepare_irq
    ldr     x0, =cases
    ldr     x1, =saved
    str     x0, [x1]
next_case:
    ldr     x1, =saved
    ldr     x20, [x1]
    ldr     x0, =cases_end
    cmp     x20, x0
    b.hs    all_done
    mov     x0, sp
    str     x0, [x1, #8]
    ldp     x0, x1, [x20]
    msrt    elr, x0
    msrt    spsr, x1
    ldr     x0, [x20, #56]          /* pend the interrupt or not */
    ldr     x1, =0x08000204
    ldr     x2, =0x08000284
    cmp     x0, #0
    csel    x1, x1, x2, ne
    mov     w0, #0x100
    str     w0, [x1]
    dsb     sy
    ldp     x0, x1, [x20, #16]
    msr     hcr_el2, x0
    msr     cptr_el2, x1
    ldp     x0, x1, [x20, #32]
    msr     cnthctl_el2, x0
    .if     TOP == 3
    msr     scr_el3, x1
    ldr     x0, [x20, #48]
    msr     cptr_el3, x0
    msr     esr_el2, xzr
    msr     elr_el2, xzr
    .endif
    ldr     x0, =0x30d00800 | 1 << 9 | 1 << 14 | 1 << 15 | 1 << 16 | 1 << 18 | 1 << 26
    msr     sctlr_el1, x0
    ldr     x0, =3 << 24 | 3 << 20 | 3 << 16
    msr     cpacr_el1, x0
    mov     x0, #0x303
    msr     cntkctl_el1, x0
    msr     esr_el1, xzr
    msr     elr_el1, xzr
    msrt    far, xzr
    isb
    ldr     x0, =scratch
    mov     x1, #0x1234
    mov     x27, #0
    eret

report:                             /* x29 = vector offset */
    ldr     x0, =saved
    ldp     x20, x1, [x0]
    mov     sp, x1
    .if     TOP == 3
    mov     x0, #0x531
    msr     scr_el3, x0
    mov     x0, #1 << 12
    msr     cptr_el3, x0
    isb
    .endif
    mov     x0, #0x23ff             /* a case may have left streaming mode on */
    msr     cptr_el2, x0
    isb
    msr     svcr, xzr
    mov     x0, #0x33ff
    msr     cptr_el2, x0
    mov     x0, x29
    bl      puthex
    mrst    x0, esr
    bl      puthex
    mrst    x0, spsr
    ldr     x1, =SPSR_MASK
    and     x0, x0, x1
    bl      puthex
    mrst    x0, elr
    bl      put_relative
    mrst    x0, far
    bl      puthex
    .if     TOP == 3
    mrs     x0, esr_el2
    bl      puthex
    mrs     x0, elr_el2
    bl      put_relative
    .endif
    mrs     x0, esr_el1
    bl      puthex
    mrs     x0, elr_el1
    bl      put_relative
    add     x20, x20, #64
    ldr     x0, =saved
    str     x20, [x0]
    b       next_case

/* Prepare a shared Group 1 interrupt, which cases with irq=1 make pending. */
prepare_irq:
    mov     x0, #7
    msr     s3_4_c12_c9_5, x0       /* ICC_SRE_EL2 */
    .if     TOP == 3
    msr     s3_6_c12_c12_5, x0      /* ICC_SRE_EL3 */
    .endif
    isb
    msr     s3_0_c12_c12_5, x0      /* ICC_SRE_EL1 */
    ldr     x1, =0x08000000         /* distributor */
    mov     w0, #0x37
    str     w0, [x1]
    ldr     x0, =0x080a0000         /* redistributor: wake it */
    str     wzr, [x0, #0x14]
1:  ldr     w2, [x0, #0x14]
    tbnz    w2, #2, 1b
    mov     w0, #0x100              /* interrupt 40 */
    str     w0, [x1, #0x84]
    mrs     x2, mpidr_el1
    and     x2, x2, #0xffffff
    ldr     x3, =0x6140
    str     x2, [x1, x3]
    str     w0, [x1, #0x104]
    mov     x0, #0xf8
    msr     s3_0_c4_c6_0, x0        /* ICC_PMR_EL1 */
    mov     x0, #1
    msr     s3_0_c12_c12_7, x0      /* ICC_IGRPEN1_EL1 */
    isb
    ret

put_relative:
    cbz     x0, puthex
    ldr     x1, [x20]
    sub     x0, x0, x1
    b       puthex

all_done:
    mov     x0, #0
    ldr     x30, [sp], #16
    ret
    .ltorg

    .balign 2048
top_vectors:
    .irp    off, 0x000, 0x080, 0x100, 0x180, 0x200, 0x280, 0x300, 0x380, 0x400, 0x480, 0x500, 0x580, 0x600, 0x680, 0x700, 0x780
    .org    top_vectors + \off
    mov     x29, #\off
    b       report
    .endr
    .org    top_vectors + 0x800
    /* SCR_EL3 or HCR_EL2 may forbid HVC; an SMC gets through instead. */
    .if     TOP == 3
    vectors el1_vectors, smc
    vectors el2_vectors, smc
    .else
    vectors el1_vectors, hvc
    .endif

    /* An instruction with a control clear and set, from EL1 and from EL0. */
    .macro  each hcr, insn:vararg
    case    EL1H
    \insn
    svc     #0
    case    EL1H, \hcr
    \insn
    svc     #0
    case    EL0, \hcr
    \insn
    svc     #0
    .endm

    /* Cases that make sense at either level. */
    .macro  common_cases
    case    EL1H
    hvc     #0x55
    case    EL0
    hvc     #0x55
    case    EL1H, 1 << 29 | 1 << 19 /* HCD */
    mov     x27, #1
    hvc     #0x55
    case    EL1H, 1 << 19           /* TSC */
    smc     #0x66
    case    EL0, 1 << 19
    smc     #0x66
    case    EL0, 1 << 27            /* TGE: EL0 exceptions go to EL2 */
    svc     #3
    case    EL0, 1 << 27
    udf     #0
    case    EL0, 1 << 27
    brk     #7
    case    EL0, 1 << 27
    ldr     x2, [x0, #1]
    case    EL0, 1 << 27
    adr     x2, .
    add     x2, x2, #2
    br      x2
    case    EL0, 1 << 27
    fadd    d0, d0, d0
    svc     #0
    case    EL1H, 1 << 13           /* untrapped, it would wait forever */
    wfi
    case    EL0, 1 << 13
    wfi
    case    EL1H, 1 << 14
    wfe
    case    EL0, 1 << 14
    wfe
    each    1 << 16, mrs x2, revidr_el1
    each    1 << 16, mrs x2, aidr_el1
    each    1 << 17, mrs x2, ctr_el0
    each    1 << 17, mrs x2, ccsidr_el1
    each    1 << 17, mrs x2, clidr_el1
    each    1 << 17, msr csselr_el1, xzr
    each    1 << 17, mrs x2, dczid_el0
    each    1 << 18, mrs x2, id_aa64pfr0_el1
    each    1 << 18, mrs x2, id_aa64mmfr2_el1
    each    1 << 18, mrs x2, id_aa64isar1_el1
    each    1 << 18, mrs x2, s3_0_c0_c7_7
    each    1 << 18, mrs x2, midr_el1
    each    1 << 21, mrs x2, actlr_el1
    each    1 << 21, msr actlr_el1, xzr
    each    1 << 22, dc isw, xzr
    each    1 << 22, dc csw, xzr
    each    1 << 23, dc ivac, x0
    each    1 << 23, dc cvac, x0
    each    1 << 23, dc civac, x0
    each    1 << 23, dc cvap, x0
    each    1 << 23, dc cvau, x0
    each    1 << 24, dc cvau, x0
    each    1 << 24, ic ivau, x0
    each    1 << 24, ic iallu
    each    1 << 24, ic ialluis
    each    1 << 25, tlbi vmalle1
    each    1 << 25, tlbi vae1is, x1
    each    1 << 25, tlbi aside1os, x1
    each    1 << 26, msr sctlr_el1, x1
    each    1 << 26, mrs x2, sctlr_el1
    each    1 << 26, msr ttbr0_el1, x1
    each    1 << 26, msr ttbr1_el1, x1
    each    1 << 26, msr tcr_el1, xzr
    each    1 << 26, msr esr_el1, xzr
    each    1 << 26, msr far_el1, x1
    each    1 << 26, msr mair_el1, x1
    each    1 << 26, msr amair_el1, x1
    each    1 << 26, msr contextidr_el1, x1
    each    1 << 26, mrs x2, vbar_el1
    each    1 << 28, dc zva, x0
    each    1 << 30, mrs x2, sctlr_el1
    each    1 << 30, mrs x2, tcr_el1
    each    1 << 30, mrs x2, contextidr_el1
    each    1 << 30, msr contextidr_el1, x1
    each    1 << 35, mrs x2, lorc_el1
    each    1 << 49, mrs x2, clidr_el1
    each    1 << 49, mrs x2, ctr_el0
    each    1 << 50, ic ialluis
    each    1 << 50, ic iallu
    each    1 << 52, ic iallu
    each    1 << 52, dc cvau, x0
    each    1 << 54, tlbi vmalle1is
    each    1 << 54, tlbi vmalle1
    each    1 << 55, tlbi vmalle1os

    /* Interrupt routing: HCR_EL2.IMO and TGE, against PSTATE.I. */
    .irp    hcr, 0, 1 << 4, 1 << 3, 1 << 27
    .irp    spsr, 0x3c0, 0x340, 0x380
    case    \spsr, \hcr, irq=1
    nop
    svc     #0
    .endr
    .endr
    .irp    hcr, 0, 1 << 4, 1 << 3
    .irp    spsr, 0x3c5, 0x345, 0x385, 0x344
    case    \spsr, \hcr, irq=1
    nop
    svc     #0
    .endr
    .endr

    .macro  cptr_cases spsr
    case    \spsr, 0, 0x33ff | 1 << 10
    fadd    d0, d0, d0
    svc     #0
    case    \spsr, 0, 0x33ff | 1 << 10
    msr     fpcr, xzr
    svc     #0
    .irp    cptr, 0x32ff, 0x33ff, 0x36ff, 0x37ff       /* TZ and TFP */
    case    \spsr, 0, \cptr
    ptrue   p0.b
    svc     #0
    .if     !(\cptr & 1 << 10)      /* QEMU looks at TFP too */
    case    \spsr, 0, \cptr
    mrs     x2, s3_0_c1_c2_0
    svc     #0
    .endif
    .if     TOP == 3
    case    \spsr, 0, \cptr, cptr3=1 << 8
    ptrue   p0.b
    svc     #0
    case    \spsr, 0, \cptr, cptr3=1 << 8 | 1 << 10
    ptrue   p0.b
    svc     #0
    case    \spsr, 0, \cptr, cptr3=1 << 8
    mrs     x2, s3_4_c1_c2_0
    svc     #0
    .endif
    .endr
    case    \spsr, 0, 0x33ff | 1 << 31
    mrs     x2, cpacr_el1
    svc     #0
    case    \spsr, 0, 0x33ff, 0     /* physical counter and timer */
    mrs     x2, cntpct_el0
    svc     #0
    case    \spsr, 0, 0x33ff, 1
    mrs     x2, cntpct_el0
    svc     #0
    case    \spsr, 0, 0x33ff, 1
    msr     cntp_cval_el0, x1
    svc     #0
    case    \spsr, 0, 0x33ff, 2
    msr     cntp_cval_el0, x1
    svc     #0
    case    \spsr, 0, 0x33ff, 0
    mrs     x2, cntvct_el0
    svc     #0
    .endm

    /* SME: the traps of instructions, of its registers, and when a mode is missing. */
    .macro  sme_cases spsr, cptr, cptr3
    .irp    what, 0, 1, 2, 3, 4, 5, 6, 7, 8
    case    \spsr, 0, \cptr, cptr3=\cptr3
    .if     \what == 0
    rdsvl   x2, #1
    .elseif \what == 1
    mrs     x2, svcr
    .elseif \what == 2
    smstart
    mrs     x2, svcr
    smstop
    .elseif \what == 3
    ld1w    {z0.s, z8.s}, pn8/z, [sp]  /* the other kind is in SVE2.1, which QEMU has */
    .elseif \what == 4
    zero    {za}
    .elseif \what == 5
    zero    {zt0}
    .elseif \what == 6
    smstart sm
    ptrue   p0.b
    smstop
    .elseif \what == 7
    smstart za
    zero    {za}
    smstop
    .elseif \what == 8
    smstart sm
    add     v0.4s, v0.4s, v0.4s
    smstop
    .endif
    svc     #0
    .endr
    .endm
    .irp    spsr, EL0, EL1H
    .irp    cptr, 0x23ff, 0x33ff, 0x27ff, 0x37ff       /* TSM and TFP */
    sme_cases \spsr, \cptr, 0
    .if     TOP == 3
    sme_cases \spsr, \cptr, 1 << 12
    sme_cases \spsr, \cptr, 1 << 12 | 1 << 8
    sme_cases \spsr, \cptr, 1 << 12 | 1 << 8 | 1 << 10
    .endif
    .endr
    .endr
    cptr_cases EL1H
    cptr_cases EL0

    /* Virtual ID registers. */
    case    EL1H
    mrs     x2, mpidr_el1
    msr     far_el1, x2
    svc     #0
    /* An access from EL1 to registers of EL2. */
    case    EL1H
    mrs     x2, hcr_el2
    .ltorg
    .endm

    .macro  end_cases
    .section .cases, "a"
cases_end:
    .bss
    .balign 64
saved:
    .space  64
scratch:
    .space  256
    .text
    .endm
