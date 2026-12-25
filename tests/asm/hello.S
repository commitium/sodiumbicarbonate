    .include "common.inc"

main:
    stp     x29, x30, [sp, #-16]!
    adr     x0, msg
    bl      puts
    mov     x0, #0
    ldp     x29, x30, [sp], #16
    ret

msg:
    .asciz  "hello from Tensor G6\n"
    .balign 4
