/*
 * Probes random translation tables from EL2; gen_mmu.py appends the data.
 * EL1 code runs through a fixed mapping in the TTBR1 half: the 1 GB from
 * 0x40000000 appears, read-only and executable, at HIGH.
 */
    .arch   armv8.8-a
    .equ    UART, 0x09000000
    .equ    HIGH, 0xffffff8000000000 - 0x40000000
    .equ    TABLES, 0x48000000
    .equ    TABLES_SIZE, 0x400000
    .equ    FILL, 0x44000000
    .equ    FILL_SIZE, 0x400000

    .section .text.start, "ax"
    .global _start
_start:
    ldr     x0, =stack_top
    mov     sp, x0
    ldr     x0, =el2_vectors
    msr     vbar_el2, x0
    ldr     x0, =el1_vectors
    ldr     x1, =HIGH
    add     x0, x0, x1
    msr     vbar_el1, x0
    mov     x0, #3 << 20
    msr     cpacr_el1, x0
    /* Fill memory with "svc #0" so that jumps into it end at once. */
    ldr     x0, =FILL
    ldr     x1, =FILL_SIZE
    ldr     x2, =0xd4000001d4000001
1:  stp     x2, x2, [x0], #16
    subs    x1, x1, #16
    b.ne    1b

    ldr     x19, =configs
next_config:
    ldr     x0, =configs_end
    cmp     x19, x0
    b.hs    finished
    ldr     x0, =TABLES
    ldr     x1, =TABLES_SIZE
1:  stp     xzr, xzr, [x0], #16
    subs    x1, x1, #16
    b.ne    1b
    /* Config: tcr ttbr0 ttbr1 mair sctlr vtcr vttbr hcr writes_end probes_end at_only no_at_write */
    add     x20, x19, #96
    ldr     x1, [x19, #64]
1:  cmp     x20, x1
    b.hs    2f
    ldp     x2, x3, [x20], #16
    str     x3, [x2]
    b       1b
2:  ldr     x0, [x19, #0]
    msr     tcr_el1, x0
    ldr     x0, [x19, #8]
    msr     ttbr0_el1, x0
    ldr     x0, [x19, #16]
    msr     ttbr1_el1, x0
    ldr     x0, [x19, #24]
    msr     mair_el1, x0
    ldr     x0, [x19, #32]
    msr     sctlr_el1, x0
    ldr     x0, [x19, #40]
    msr     vtcr_el2, x0
    ldr     x0, [x19, #48]
    msr     vttbr_el2, x0
    ldr     x0, [x19, #56]
    msr     hcr_el2, x0
    isb

next_probe:
    ldr     x0, [x19, #72]
    cmp     x20, x0
    b.hs    config_done
    ldr     x21, [x20], #8          /* the address to probe */
    mov     w22, #-1                /* checksum */
    tlbi    vmalls12e1
    dsb     sy
    isb

    .macro  record reg
    crc32cx w22, w22, \reg
    .if     DUMP
    mov     x0, \reg
    bl      put_hex16
    .endif
    .endm

    .macro  probe_at op, pan=0
    msr     pan, #\pan
    msr     par_el1, xzr
    at      \op, x21
    isb
    mrs     x23, par_el1
    msr     pan, #0
    record  x23
    .endm
    probe_at s1e1r
    probe_at s1e0r
    probe_at s1e1rp, 1
    probe_at s12e1r
    probe_at s12e0r
    ldr     x0, [x19, #88]
    cbnz    x0, 1f                  /* dirty state updates: results may vary */
    probe_at s1e1w
    probe_at s1e0w
    probe_at s1e1wp, 1
    probe_at s12e1w
    probe_at s12e0w
1:  ldr     x0, [x19, #80]
    cbnz    x0, probe_done          /* upper half: no real accesses */

    /* Real accesses from EL1 (0x3c5), with PAN, or by jumping there. */
    .macro  probe_el1 stub, spsr
    ldr     x0, =\stub
    ldr     x1, =HIGH
    add     x0, x0, x1
    ldr     x1, =\spsr
    bl      run_lower
    .endm
    .macro  probe_jump spsr
    mov     x0, x21
    ldr     x1, =\spsr
    bl      run_lower
    .endm
    probe_el1 do_ldr, 0x3c5
    probe_el1 do_ldr, 0x4003c5
    probe_el1 do_ldtr, 0x3c5
    probe_el1 do_ldrsb, 0x3c5
    probe_el1 do_unaligned, 0x3c5
    probe_el1 do_cross, 0x3c5
    probe_jump 0x3c5
    probe_jump 0x3c0
    probe_el1 do_sttr, 0x3c5
    probe_el1 do_str, 0x4003c5
    probe_el1 do_strw_post, 0x3c5
    probe_el1 do_str, 0x3c5
    probe_el1 do_ldadd, 0x3c5
    probe_el1 do_strh, 0x3c5
    probe_jump 0x3c0

probe_done:
    mov     x0, x22
    mov     w1, #28
    bl      put_hex
    b       next_probe

config_done:
    /* Checksum of the tables, for access flag and dirty state updates. */
    ldr     x0, =TABLES
    ldr     x1, =TABLES_SIZE
    mov     w22, #-1
1:  ldr     x2, [x0], #8
    crc32cx w22, w22, x2
    subs    x1, x1, #8
    b.ne    1b
    mov     x0, x22
    mov     w1, #28
    bl      put_hex
    .if     DUMP                    /* list the descriptors that changed */
    add     x23, x19, #96
1:  ldr     x1, [x19, #64]
    cmp     x23, x1
    b.hs    3f
    ldp     x24, x25, [x23], #16
    ldr     x26, [x24]
    cmp     x25, x26
    b.eq    1b
    mov     x0, x24
    bl      put_hex16
    mov     x0, x25
    bl      put_hex16
    mov     x0, x26
    bl      put_hex16
    b       1b
3:
    .endif
    mov     x19, x20
    b       next_config

finished:
    mov     x0, #0
quit:
    ldr     x1, =exit_block
    str     x0, [x1, #8]
    mov     w0, #0x18
    hlt     #0xf000

/* Enter a lower level at x0 with SPSR x1, then record what came back. */
run_lower:
    str     x30, [sp, #-16]!
    msr     elr_el2, x0
    msr     spsr_el2, x1
    msr     esr_el1, xzr
    msr     far_el1, xzr
    msr     elr_el1, xzr
    msr     spsr_el1, xzr
    msr     far_el2, xzr
    msr     hpfar_el2, xzr
    ldr     x3, =0xd4000001d4000001
    mov     x2, #0
    mov     x1, x21
    tlbi    vmalls12e1
    dsb     sy
    isb
    eret
returned:
    record  x2
    mrs     x23, esr_el2
    record  x23
    mrs     x23, far_el2
    record  x23
    mrs     x23, hpfar_el2
    record  x23
    mrs     x23, esr_el1
    record  x23
    mrs     x23, far_el1
    record  x23
    mrs     x23, spsr_el1
    ldr     x24, =0xf0f003cf
    and     x23, x23, x24
    record  x23
    ldr     x30, [sp], #16
    ret

put_hex16:
    mov     w1, #60
put_hex:                            /* x0 = value, w1 = first shift */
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
    .ltorg

    .balign 2048
el2_vectors:
    .org    el2_vectors + 0x200
    mrs     x0, esr_el2
    bl      put_hex16
    mrs     x0, elr_el2
    bl      put_hex16
    mov     x0, #99                 /* a fault in the runner itself */
    b       quit
    .org    el2_vectors + 0x400
    b       returned
    .org    el2_vectors + 0x800

    .balign 2048
el1_vectors:                        /* reached at HIGH */
    .org    el1_vectors + 0x200
    hvc     #2
    .org    el1_vectors + 0x400
    hvc     #3
    .org    el1_vectors + 0x800

    .macro  stub name, insn:vararg
\name:
    \insn
    hvc     #1
    .endm
    stub    do_ldr, ldr x2, [x1]
    stub    do_ldtr, ldtr x2, [x1]
    stub    do_ldrsb, ldrsb w2, [x1]
    stub    do_str, str x3, [x1]
    stub    do_strh, strh w3, [x1]
    stub    do_sttr, sttr x3, [x1]
    stub    do_strw_post, str w3, [x1], #4
    stub    do_ldadd, ldadd xzr, x2, [x1]
do_unaligned:
    add     x1, x1, #1
    ldr     x2, [x1]
    hvc     #1
do_cross:                           /* crosses a 4K page */
    orr     x1, x1, #0xffc
    ldr     x2, [x1]
    hvc     #1

    .data
    .balign 8
exit_block:
    .quad   0x20026, 0
    .bss
    .balign 16
    .space  4096
stack_top:
    .data
    .balign 16
