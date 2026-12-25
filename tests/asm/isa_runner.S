/*
 * Runs single instructions from known machine states and prints a checksum of
 * the resulting state for each. gen_isa.py appends the data. The instruction
 * runs at EL1 on SP_EL0; the BRK after it (or the exception it causes) enters
 * the handler on SP_EL1, which points at the output frame.
 *
 * Frame: x0-x30, sp, v0-v31, nzcv, fpsr, esr, elr, far, rgsr, scratch memory and
 * its tags, p0-p15 and FFR. That memory is tagged 5, except (usually) for some
 * granules with 9; tag 0 in a pointer matches everything (TCMA), which is what
 * the runner itself relies on.
 */
    .arch   armv8.5-a+crc+memtag+sve2
    .equ    UART, 0x09000000
    .equ    F_V, 256
    .equ    F_NZCV, 768
    .equ    F_FPSR, 776
    .equ    F_ESR, 784
    .equ    F_ELR, 792
    .equ    F_FAR, 800
    .equ    F_MEM, 816
    .equ    MEM_SIZE, 1024
    .equ    F_TAGS, F_MEM + MEM_SIZE
    .equ    F_PRED, F_TAGS + MEM_SIZE / 16
    .equ    FRAME, F_PRED + 48
    .equ    IN_PRED, 784            /* in a register set */
    .equ    SET_SIZE, 832

    .section .text.start, "ax"
    .global _start
_start:
    msr     spsel, #1
    ldr     x0, =vectors
    msr     vbar_el1, x0
    mov     x0, #3 << 20 | 3 << 16
    msr     cpacr_el1, x0
    isb
    msr     s3_0_c1_c2_0, xzr       /* ZCR_EL1: vectors of 128 bits */
    /* Identity map: 1 GB of Device memory, then 1 GB of Normal memory. */
    ldr     x0, =0xf000             /* attribute 0 Device, 1 Normal and tagged */
    msr     mair_el1, x0
    ldr     x0, =0x0200002200003519 /* 39-bit addresses, 4K, 40-bit output, TBI, TCMA */
    msr     tcr_el1, x0
    ldr     x0, =table
    msr     ttbr0_el1, x0
    ldr     x1, =0x0060000000000401
    str     x1, [x0]
    ldr     x1, =0x0000000040000705
    str     x1, [x0, #8]
    ldr     x1, =0x0123456789abcdef /* pointer authentication keys */
    .irp    reg, s3_0_c2_c1_0, s3_0_c2_c1_1, s3_0_c2_c1_2, s3_0_c2_c1_3, s3_0_c2_c2_0, s3_0_c2_c2_1, s3_0_c2_c2_2, s3_0_c2_c2_3, s3_0_c2_c3_0, s3_0_c2_c3_1
    msr     \reg, x1
    eor     x1, x1, x1, ror #7
    add     x1, x1, #0x35
    .endr
    dsb     sy
    tlbi    vmalle1
    dsb     sy
    isb
    mrs     x0, sctlr_el1
    ldr     x1, =0x0d02c8003005     /* ATA, ATA0, TCF, MSCEn, EnIA, EnIB, EnDA, EnDB, I, C, M */
    orr     x0, x0, x1
    bic     x0, x0, #2
    msr     sctlr_el1, x0
    isb

    ldr     x20, =records
    ldr     x21, =records_end
next:
    cmp     x20, x21
    b.hs    finished
    ldr     x0, =current
    str     x20, [x0]

    /* Copy the chosen register set, then patch the per-record registers. */
    ldr     w1, [x20, #8]
    mov     x2, #SET_SIZE
    ldr     x3, =sets
    madd    x3, x1, x2, x3
    ldr     x4, =in_frame
    mov     x5, x4
1:  ldp     x6, x7, [x3], #16
    stp     x6, x7, [x5], #16
    subs    x2, x2, #16
    b.ne    1b
    add     x5, x20, #16
    mov     w6, #3
1:  ldp     x1, x2, [x5], #16
    cmp     x1, #95                 /* x0-x30, sp, then halves of v0-v31 */
    b.hi    2f
    str     x2, [x4, x1, lsl #3]
2:  subs    w6, w6, #1
    b.ne    1b

    ldr     x5, =scratch
    ldr     x6, =pattern
    mov     x2, #MEM_SIZE
1:  ldp     x7, x8, [x6], #16
    stp     x7, x8, [x5], #16
    subs    x2, x2, #16
    b.ne    1b

    ldr     x5, =scratch
    mov     x2, #0
1:  mov     x7, #5 << 56
    mov     x8, #9 << 56
    tst     x2, #0x70
    csel    x7, x7, x8, ne
    ldr     w9, [x20, #12]          /* bit 31: no granules with 9 */
    tst     w9, #1 << 31
    b.eq    2f
    mov     x7, #5 << 56
2:
    stg     x7, [x5], #16
    add     x2, x2, #16
    cmp     x2, #MEM_SIZE
    b.ne    1b
    mov     x7, #0x2345
    lsl     x7, x7, #8
    msr     rgsr_el1, x7
    mov     x7, #0x0412             /* excluded tags */
    msr     gcr_el1, x7

    ldr     x5, =stub
    ldr     w1, [x20]
    ldr     w2, =0xd4200000         /* brk #0 */
    stp     w1, w2, [x5]
    dc      cvau, x5
    dsb     sy
    ic      ivau, x5
    dsb     sy
    isb
    msr     elr_el1, x5
    ldr     x1, [x4, #F_NZCV]
    mov     x2, #0x3c4              /* EL1t, interrupts masked */
    orr     x1, x1, x2
    msr     spsr_el1, x1
    msr     far_el1, xzr
    ldr     w1, [x20, #4]
    msr     fpcr, x1
    msr     fpsr, xzr
    ldr     x1, [x4, #248]
    msr     sp_el0, x1
    ldr     x1, =out_frame
    mov     sp, x1

    ldr     x1, =in_frame + F_V
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    ldr     q\n, [x1, #\n * 16]
    .endr
    add     x1, x4, #IN_PRED
    ldr     p0, [x1, #16, mul vl]
    wrffr   p0.b
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    ldr     p\n, [x1, #\n, mul vl]
    .endr
    mov     x30, x4
    ldp     x0, x1, [x30, #0]
    ldp     x2, x3, [x30, #16]
    ldp     x4, x5, [x30, #32]
    ldp     x6, x7, [x30, #48]
    ldp     x8, x9, [x30, #64]
    ldp     x10, x11, [x30, #80]
    ldp     x12, x13, [x30, #96]
    ldp     x14, x15, [x30, #112]
    ldp     x16, x17, [x30, #128]
    ldp     x18, x19, [x30, #144]
    ldp     x20, x21, [x30, #160]
    ldp     x22, x23, [x30, #176]
    ldp     x24, x25, [x30, #192]
    ldp     x26, x27, [x30, #208]
    ldp     x28, x29, [x30, #224]
    ldr     x30, [x30, #240]
    eret

    .ltorg

handler:
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    mrs     x0, sp_el0
    stp     x30, x0, [sp, #240]
    add     x1, sp, #F_V
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    str     q\n, [x1, #\n * 16]
    .endr
    add     x1, sp, #F_PRED
    stp     xzr, xzr, [x1, #32]
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    str     p\n, [x1, #\n, mul vl]
    .endr
    rdffr   p0.b
    str     p0, [x1, #16, mul vl]
    mrs     x0, spsr_el1
    and     x0, x0, #0xf0000000
    mrs     x1, fpsr
    str     x0, [sp, #F_NZCV]
    str     x1, [sp, #F_FPSR]
    mrs     x0, esr_el1
    mov     w0, w0                  /* QEMU sign-extends it for tag check faults */
    ldr     x1, =current
    ldr     x1, [x1]
    ldr     w1, [x1, #12]           /* bits not to compare */
    bic     w0, w0, w1
    mrs     x1, elr_el1
    str     x0, [sp, #F_ESR]
    str     x1, [sp, #F_ELR]
    mrs     x2, far_el1
    str     x2, [sp, #F_FAR]
    mrs     x2, rgsr_el1
    str     x2, [sp, #F_FAR + 8]
    ldr     x0, =scratch
    add     x1, sp, #F_MEM
    mov     x2, #MEM_SIZE
1:  ldp     x3, x4, [x0], #16
    stp     x3, x4, [x1], #16
    subs    x2, x2, #16
    b.ne    1b
    ldr     x0, =scratch
    mov     x2, #MEM_SIZE
1:  ldg     x3, [x0]
    lsr     x3, x3, #56
    strb    w3, [x1], #1
    add     x0, x0, #16
    subs    x2, x2, #16
    b.ne    1b

    mov     x0, sp
    mov     x1, #FRAME
    mov     w2, #-1
1:  ldr     x3, [x0], #8
    crc32cx w2, w2, x3
    subs    x1, x1, #8
    b.ne    1b
    mov     x0, x2
    mov     w1, #28
    bl      put_hex
    ldr     x0, =dump
    ldr     w0, [x0]
    cbz     w0, 3f
    mov     x15, sp                 /* print the whole frame as well */
    mov     x14, #FRAME
2:  ldr     x0, [x15], #8
    mov     w1, #60
    bl      put_hex
    subs    x14, x14, #8
    b.ne    2b
3:
    ldr     x0, =current
    ldr     x20, [x0]
    add     x20, x20, #64           /* size of a record */
    ldr     x21, =records_end
    b       next

/* put_hex(x0 = value, w1 = shift of the first digit) */
put_hex:
    mov     x9, #UART
1:  lsr     x2, x0, x1
    and     x2, x2, #15
    cmp     x2, #10
    add     x3, x2, #'0'
    add     x4, x2, #'a' - 10
    csel    x2, x3, x4, lo
    strb    w2, [x9]
    subs    w1, w1, #4
    b.pl    1b
    mov     w2, #'\n'
    strb    w2, [x9]
    ret

finished:
    mov     x2, #0
quit:
    ldr     x1, =exit_block
    str     x2, [x1, #8]
    mov     w0, #0x18
    hlt     #0xf000

    .balign 2048
vectors:
    b       handler                 /* synchronous, SP_EL0 */
    .org    vectors + 0x200
    mov     x2, #99                 /* a fault in the runner itself */
    b       quit
    .org    vectors + 0x800
    .ltorg

    .data
    .balign 8
exit_block:
    .quad   0x20026, 0
dump:
    .word   DUMP
    .balign 16

    .bss
    .balign 4096
table:
    .space  4096
current:
    .space  16
in_frame:
    .space  SET_SIZE
    .balign 16
out_frame:
    .space  FRAME
    .balign 4096
    .space  0x200000                /* PC-relative loads land in zeros */
stub:
    .space  0x200000
    .balign 4096
    .space  4096
    .global scratch
scratch:
    .space  MEM_SIZE
    .space  8192
    .data
    .balign 16
