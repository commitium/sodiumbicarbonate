/*
 * A Linux program: 14 processes fill their registers with patterns, spin long
 * enough to be switched out often, and check that nothing changed.
 */
    .arch   armv8.2-a+sve
    .equ    SPIN, 0x400000

    .macro  each_x action
    .irp    n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26
    \action \n
    .endr
    .endm
    .macro  each_v action
    each_x  \action
    .irp    n, 27, 28, 29, 30, 31
    \action \n
    .endr
    .endm
    .macro  syscall number
    mov     x8, #\number
    svc     #0
    .endm

    .global _start
_start:
    mov     x28, #14
1:  mov     x0, #17                 /* clone(SIGCHLD) */
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    syscall 220
    cbz     x0, child
    subs    x28, x28, #1
    b.ne    1b
    mov     x20, #0
2:  mov     x0, #-1                 /* wait4 */
    ldr     x1, =status
    mov     x2, #0
    mov     x3, #0
    syscall 260
    cmp     x0, #0
    b.lt    3f
    ldr     x1, =status
    ldr     w1, [x1]
    orr     x20, x20, x1
    b       2b
3:  cbnz    x20, bad
    mov     x0, #1
    ldr     x1, =good_text
    mov     x2, #15
    syscall 64
    mov     x0, #0
    syscall 93

child:
    syscall 172                     /* getpid: a different pattern in each */
    mov     x27, x0
    .macro  fill_v n
    add     x1, x27, #\n
    dup     v\n\().2d, x1
    .endm
    each_v  fill_v
    .macro  fill_p n
    add     x1, x27, #\n
    and     x1, x1, #15
    whilelo p\n\().b, xzr, x1
    .endm
    .macro  each_p action
    .irp    n, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    \action \n
    .endr
    .endm
    ptrue   p0.b, vl8
    wrffr   p0.b
    each_p  fill_p
    mov     w1, #9
    msr     fpsr, x1
    mov     w1, #0x400000
    msr     fpcr, x1
    .macro  fill_x n
    add     x\n, x27, #\n * 16
    .endm
    each_x  fill_x
    ldr     x28, =SPIN
    msr     nzcv, xzr
1:  sub     x28, x28, #1
    cbnz    x28, 1b

    mrs     x29, nzcv
    cbnz    x29, bad
    .macro  check_x n
    add     x29, x27, #\n * 16
    cmp     x29, x\n
    b.ne    bad
    .endm
    each_x  check_x
    .macro  check_v n
    add     x1, x27, #\n
    mov     x2, v\n\().d[0]
    mov     x3, v\n\().d[1]
    cmp     x1, x2
    ccmp    x1, x3, #0, eq
    b.ne    bad
    .endm
    each_v  check_v
    ptrue   p0.b
    .macro  check_p n
    add     x1, x27, #\n
    and     x1, x1, #15
    cntp    x2, p0, p\n\().b
    cmp     x1, x2
    b.ne    bad
    .endm
    each_p  check_p
    rdffr   p1.b
    cntp    x2, p0, p1.b
    cmp     x2, #8
    b.ne    bad
    mrs     x1, fpsr
    cmp     x1, #9
    b.ne    bad
    mrs     x1, fpcr
    cmp     x1, #0x400000
    b.ne    bad
    mov     x0, #0
    syscall 93

bad:
    mov     x0, #1
    ldr     x1, =bad_text
    mov     x2, #14
    syscall 64
    mov     x0, #1
    syscall 93
    .ltorg

good_text:
    .ascii  "registers fine\n"
bad_text:
    .ascii  "registers bad\n"
    .bss
    .balign 8
status:
    .space  8
