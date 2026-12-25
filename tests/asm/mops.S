/* CPY* and SET* sequences: results after prologue, main and epilogue. */
    .include "common.inc"
    .arch   armv8.8-a+mops


main:
    str     x30, [sp, #-16]!
    /* Enable the MMU with a flat map: Device below 1 GB, Normal above. */
    ldr     x0, =0xff00
    msr     mair_el1, x0
    ldr     x0, =0x200003519
    msr     tcr_el1, x0
    ldr     x0, =table
    msr     ttbr0_el1, x0
    ldr     x1, =0x0060000000000401
    str     x1, [x0]
    ldr     x1, =0x0000000040000705
    str     x1, [x0, #8]
    dsb     sy
    tlbi    vmalle1
    dsb     sy
    isb
    mrs     x0, sctlr_el1
    ldr     x1, =0x200001005
    orr     x0, x0, x1
    bic     x0, x0, #2
    msr     sctlr_el1, x0
    isb

    ldr     x20, =sizes
next_size:
    ldr     x21, [x20], #8          /* length */
    cmn     x21, #1
    b.eq    done
    ldr     x22, =offsets
next_offset:
    ldp     x23, x24, [x22], #16    /* destination and source offsets */
    cmn     x23, #1
    b.eq    next_size

    .macro  run p, m, e
    bl      fill
    ldr     x0, =buf
    add     x1, x0, x24
    add     x0, x0, x23
    mov     x2, x21
    \p      [x0]!, [x1]!, x2!
    \m      [x0]!, [x1]!, x2!
    \e      [x0]!, [x1]!, x2!
    bl      digest
    .endm

    run     cpyp, cpym, cpye
    run     cpyprn, cpymrn, cpyern
    /* CPYF is only defined when the regions do not overlap badly. */
    cmp     x23, x24
    b.lo    1f
    add     x3, x24, x21
    cmp     x3, x23
    b.hi    2f
1:  run     cpyfp, cpyfm, cpyfe
2:
    bl      fill
    ldr     x0, =buf
    add     x0, x0, x23
    mov     x2, x21
    mov     x1, #0x15a
    setp    [x0]!, x2!, x1
    setm    [x0]!, x2!, x1
    sete    [x0]!, x2!, x1
    bl      digest
    b       next_offset

done:
    mov     x0, #0
    ldr     x30, [sp], #16
    ret

fill:
    ldr     x9, =buf
    mov     x10, #16384
    ldr     x11, =0x9e3779b97f4a7c15
    mov     x12, x11
1:  str     x12, [x9], #8
    madd    x12, x12, x11, x10
    subs    x10, x10, #8
    b.ne    1b
    ret

/* Print a checksum of the final registers (as offsets) and the buffer. */
digest:
    mov     x19, x30
    ldr     x9, =buf
    mov     w8, #-1
    sub     x0, x0, x9
    crc32cx w8, w8, x0
    crc32cx w8, w8, x2
    mov     x10, #16384
1:  ldr     x11, [x9], #8
    crc32cx w8, w8, x11
    subs    x10, x10, #8
    b.ne    1b
    mov     x0, x8
    bl      puthex
    ret     x19

    .data
    .balign 8
sizes:
    .quad   0, 1, 2, 7, 8, 15, 16, 17, 63, 100, 255, 1000, 4096, 5000, -1
offsets:
    .quad   4096, 0
    .quad   4099, 9000
    .quad   3, 8191
    .quad   4096, 4095              /* overlapping, destination above */
    .quad   4095, 4096              /* overlapping, destination below */
    .quad   5000, 4500
    .quad   4500, 5000
    .quad   4096, 4096
    .quad   -1, -1
    .bss
    .balign 4096
table:
    .space  4096
buf:
    .space  16384
