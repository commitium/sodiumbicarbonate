/*
 * Software step: every exception on the way through some code is printed as
 * vector, ESR, ELR relative to the code, and SPSR.
 */
    .include "common.inc"
    .arch   armv8.2-a
    .equ    SS, 1 << 21
    .equ    SPSR_MASK, 0xf02003cf

main:
    ldr     x0, =vectors
    msr     vbar_el1, x0
    msr     oslar_el1, xzr
    ldr     x0, =variants
next:
    ldp     x1, x2, [x0], #16       /* MDSCR_EL1, SPSR_EL1 */
    ldr     x3, =current
    str     x0, [x3]
    cbz     x2, finished
    msr     mdscr_el1, x1
    msr     spsr_el1, x2
    adr     x1, code
    msr     elr_el1, x1
    ldr     x1, =user_stack
    msr     sp_el0, x1
    isb
    eret
finished:
    mov     x0, #0
    b       exit

/* Uses only registers that the handler leaves alone. */
code:
    mov     x19, #3
    ldr     x20, =word
1:  ldxr    x21, [x20]
    ldaxr   w21, [x20]
    ldxp    x21, x22, [x20]
    ldar    x21, [x20]
    ldxrb   w21, [x20]
    stxr    w21, x19, [x20]
    subs    x19, x19, #1
    b.ne    1b
    svc     #1                      /* complete, so not to be stepped again */
    nop
    udf     #0                      /* these are not */
    brk     #2
    mrs     x21, sctlr_el1          /* nor this at EL0 */
    svc     #3                      /* the handler returns here with SS clear */
    nop
    yield
    msr     nzcv, x20
    mrs     x21, nzcv
    svc     #0x99

    .balign 8
variants:
    .quad   1, SS | 0x3c0           /* EL0 */
    .quad   1, 0x3c0                /* EL0, at once */
    .quad   0, SS | 0x3c0           /* off */
    .quad   1, SS | 0x3c5           /* EL1, but only with KDE and D clear */
    .quad   1 | 1 << 13, SS | 0x3c5
    .quad   1 | 1 << 13, SS | 0x1c5
    .quad   1 | 1 << 13, 0x1c4
    .quad   1, SS | 0x1c5
    .quad   0, 0

report:                             /* x29 = vector offset */
    mov     x0, x29
    bl      puthex
    mrs     x0, esr_el1
    bl      puthex
    mrs     x0, elr_el1
    adr     x1, code
    sub     x0, x0, x1
    bl      puthex
    mrs     x0, spsr_el1
    ldr     x1, =SPSR_MASK
    and     x0, x0, x1
    bl      puthex
    mrs     x0, esr_el1
    ldr     x1, =0x56000099
    cmp     x0, x1
    b.ne    1f
    ldr     x0, =current
    ldr     x0, [x0]
    b       next
1:  lsr     x2, x0, #26
    cmp     x2, #0x15               /* SVC */
    b.eq    2f
    orr     x2, x2, #1
    cmp     x2, #0x33               /* step */
    b.eq    2f
    mrs     x3, elr_el1             /* skip the instruction */
    add     x3, x3, #4
    msr     elr_el1, x3
2:  mrs     x3, spsr_el1
    orr     x3, x3, #SS
    ldr     x1, =0x56000003
    cmp     x0, x1
    b.ne    3f
    bic     x3, x3, #SS
3:  msr     spsr_el1, x3
    eret

    .ltorg
    .balign 2048
vectors:
    .irp    off, 0x000, 0x080, 0x100, 0x180, 0x200, 0x280, 0x300, 0x380, 0x400, 0x480, 0x500, 0x580, 0x600, 0x680, 0x700, 0x780
    .org    vectors + \off
    mov     x29, #\off
    b       report
    .endr
    .org    vectors + 0x800

    .bss
    .balign 16
word:
    .space  16
current:
    .space  16
    .space  256
user_stack:
    .space  16
    .text
