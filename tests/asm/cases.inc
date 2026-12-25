/*
 * Harness for exception tests. Each case runs from its own
 * entry point with a chosen PSTATE and controls, ends in one exception, and
 * prints: vector offset, ESR, SPSR, ELR relative to the case, FAR.
 */
    .include "common.inc"
    .arch   armv9.2-a+mops+sve2+sme2

    /* PSTATE bits that both emulators implement. */
    .equ    SPSR_MASK, 0xf1f003cf

    .equ    EL0, 0x3c0
    .equ    EL1T, 0x3c4
    .equ    EL1H, 0x3c5
    .equ    PAN, 1 << 22
    .equ    UAO, 1 << 23
    .equ    DIT, 1 << 24

    .section .cases, "a"
    .balign 8
cases:
    .text

    .macro  case spsr, sctlr=0, cpacr=0x300000, cntkctl=0
    .section .cases, "a"
    .quad   9f, \spsr, \sctlr, \cpacr, \cntkctl
    .text
    .balign 8
9:
    .endm

main:
    str     x30, [sp, #-16]!
    ldr     x0, =vectors
    msr     vbar_el1, x0
    ldr     x20, =cases
next_case:
    ldr     x1, =cases_end
    cmp     x20, x1
    b.hs    all_done
    ldr     x0, =saved
    mov     x1, sp
    stp     x20, x1, [x0]
    ldp     x0, x1, [x20]
    msr     elr_el1, x0
    msr     spsr_el1, x1
    ldp     x2, x3, [x20, #16]
    mrs     x4, sctlr_el1
    ldr     x5, =(1 << 9) | (1 << 14) | (1 << 15) | (1 << 16) | (1 << 18) | (1 << 26) | (3 << 3) | (1 << 23)
    bic     x4, x4, x5
    orr     x4, x4, x2
    msr     sctlr_el1, x4
    msr     cpacr_el1, x3
    ldr     x3, [x20, #32]
    msr     cntkctl_el1, x3
    msr     far_el1, xzr
    ldr     x3, =user_stack
    msr     sp_el0, x3
    isb
    ldr     x0, =scratch
    mov     x1, #0x1234
    eret

report:                             /* x29 = vector offset */
    ldr     x0, =saved
    ldp     x20, x1, [x0]
    mov     sp, x1
    mrs     x21, esr_el1
    mrs     x22, spsr_el1
    mrs     x23, elr_el1
    mrs     x24, far_el1
    mrs     x25, daif
    mrs     x26, spsel
    mrs     x27, pan
    msr     daifset, #15
    mov     x0, x29
    bl      puthex
    mov     x0, x21
    bl      puthex
    ldr     x0, =SPSR_MASK
    and     x0, x0, x22
    bl      puthex
    ldr     x0, [x20]
    sub     x0, x23, x0
    bl      puthex
    mov     x0, x24
    bl      puthex
    orr     x0, x25, x26
    orr     x0, x0, x27
    bl      puthex
    add     x20, x20, #40
    b       next_case

all_done:
    mov     x0, #0
    ldr     x30, [sp], #16
    ret

    .balign 2048
vectors:
    .irp    off, 0x000, 0x080, 0x100, 0x180, 0x200, 0x280, 0x300, 0x380, 0x400, 0x480, 0x500, 0x580, 0x600, 0x680, 0x700, 0x780
    .org    vectors + \off
    msr     spsel, #1
    mov     x29, #\off
    b       report
    .endr
    .org    vectors + 0x800
    .ltorg

    /* The including file adds cases, then uses end_cases. */
    .macro  end_cases
    .section .cases, "a"
cases_end:

    .bss
    .balign 64
saved:
    .space  16
    .balign 64
scratch:
    .space  256
    .space  1024
user_stack:
    .space  64
    .text
    .endm
