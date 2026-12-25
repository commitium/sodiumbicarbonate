/* Accessing FPCR and FPSR must leave every other register alone. */
    .include "common.inc"

main:
    str     x30, [sp, #-16]!
    mov     x0, #3 << 20
    msr     cpacr_el1, x0
    isb
    .irp    n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    movi    v\n\().16b, #\n + 1
    .endr
    mrs     x0, fpsr
    msr     fpsr, x0
    mrs     x0, fpcr
    msr     fpcr, x0
    ldr     x19, =values
    mov     x1, x19
    .irp    n, 0, 4, 8, 12, 16, 20, 24, 28
    st1     {v\n\().2d}, [x1], #16
    .endr
    .irp    n, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 17, 18, 19, 21, 22, 23, 25, 26, 27, 29, 30, 31
    st1     {v\n\().2d}, [x1], #16
    .endr
    mov     x20, #64
1:  ldr     x0, [x19], #8
    bl      puthex
    subs    x20, x20, #1
    b.ne    1b
    mov     x0, #0
    ldr     x30, [sp], #16
    ret

    .bss
    .balign 16
values:
    .space  512
