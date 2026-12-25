/* Shared start-up and output helpers. Runs on g6emu and on qemu -M virt. */
    .equ    UART, 0x09000000

    .section .text.start, "ax"
    .global _start
_start:
    ldr     x0, =stack_top
    mov     sp, x0
    bl      main
    /* fall through: exit with main's return value */
exit:
    adrp    x1, exit_block
    add     x1, x1, :lo12:exit_block
    str     x0, [x1, #8]
    mov     w0, #0x18               /* SYS_EXIT */
    hlt     #0xf000

    .text
/* puts(x0 = NUL-terminated string) */
puts:
    mov     x9, #UART
1:  ldrb    w10, [x0], #1
    cbz     w10, 2f
    strb    w10, [x9]
    b       1b
2:  ret

/* puthex(x0): 16 hex digits and a newline */
puthex:
    mov     x9, #UART
    mov     w10, #60
1:  lsr     x11, x0, x10
    and     w11, w11, #0xf
    cmp     w11, #10
    add     w12, w11, #'0'
    add     w13, w11, #'a' - 10
    csel    w11, w12, w13, lo
    strb    w11, [x9]
    subs    w10, w10, #4
    b.pl    1b
    mov     w11, #'\n'
    strb    w11, [x9]
    ret

    .data
    .balign 8
exit_block:
    .quad   0x20026, 0

    .bss
    .balign 16
    .space  16384
stack_top:
    .text
