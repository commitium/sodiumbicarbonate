/*
 * Random operations on the virtual interrupt interface. This runs at EL2 and
 * makes each access as a guest would, by entering EL1 for one instruction. The
 * visible state is printed after every step.
 */
#include "guest.h"

#define STEPS 3000

/* Guest code: one access and back. 16 bytes each. */
#define READ(reg) "mrs x0, " #reg "\n hvc #0\n nop\n nop\n"
#define WRITE(reg) "msr " #reg ", x0\n isb\n hvc #0\n nop\n"
__asm__(".text\n.balign 16\nguest_code:\n"
        READ(s3_0_c12_c8_0) READ(s3_0_c12_c12_0)        /* 0: IAR0, IAR1 */
        READ(s3_0_c12_c8_2) READ(s3_0_c12_c12_2)        /* 2: HPPIR */
        READ(s3_0_c12_c8_3) READ(s3_0_c12_c12_3)        /* 4: BPR */
        READ(s3_0_c12_c8_4) READ(s3_0_c12_c9_0)         /* 6: APnR0 */
        READ(s3_0_c12_c12_6) READ(s3_0_c12_c12_7)       /* 8: IGRPEN */
        READ(s3_0_c4_c6_0) READ(s3_0_c12_c11_3)         /* 10: PMR, RPR */
        READ(s3_0_c12_c12_4) READ(isr_el1)              /* 12: CTLR, ISR */
        WRITE(s3_0_c12_c8_1) WRITE(s3_0_c12_c12_1)      /* 14: EOIR */
        WRITE(s3_0_c12_c11_1) WRITE(s3_0_c4_c6_0)       /* 16: DIR, PMR */
        WRITE(s3_0_c12_c8_3) WRITE(s3_0_c12_c12_3)      /* 18: BPR */
        WRITE(s3_0_c12_c12_6) WRITE(s3_0_c12_c12_7)     /* 20: IGRPEN */
        WRITE(s3_0_c12_c12_4)                           /* 22: CTLR */
        WRITE(s3_0_c12_c8_4) WRITE(s3_0_c12_c9_0)       /* 23: APnR0 */
        WRITE(s3_0_c12_c11_5)                           /* 25: SGI1R */
        "msr daifclr, #7\n nop\n nop\n hvc #0\n");       /* 26: take interrupts */
enum { READS = 14, EOIR0 = 14, DIR = 16, PMR = 17, BPR0 = 18, IGRPEN0 = 20, CTLR = 22,
       AP0R0 = 23, SGI1R = 25, UNMASK = 26 };

struct result {
    uint64_t x0, esr, elr;
};
void enter_guest(uint64_t code, uint64_t x0, struct result *r);
__asm__(".text\n.balign 2048\nvectors2:\n"
        ".rept 8\n b unexpected2\n .balign 128\n.endr\n"
        ".rept 4\n b leave_guest\n .balign 128\n.endr\n"
        ".rept 4\n b unexpected2\n .balign 128\n.endr\n"
        /* EL1 vectors only report which one was taken. */
        "vectors1:\n"
        ".rept 4\n mov x0, #0x5c\n hvc #1\n .balign 128\n"
        " mov x0, #0x11\n hvc #2\n .balign 128\n"
        " mov x0, #0xf1\n hvc #3\n .balign 128\n"
        " mrs x0, esr_el1\n hvc #4\n .balign 128\n.endr\n"
        "enter_guest:\n"
        " stp x29, x30, [sp, #-112]!\n stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n"
        " stp x23, x24, [sp, #48]\n stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n"
        " str x2, [sp, #96]\n"
        " msr elr_el2, x0\n mov x3, #0x3c5\n msr spsr_el2, x3\n mov x0, x1\n eret\n"
        "leave_guest:\n"
        " ldr x2, [sp, #96]\n mrs x3, esr_el2\n mrs x4, elr_el2\n"
        " stp x0, x3, [x2]\n str x4, [x2, #16]\n"
        " ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n"
        " ldp x25, x26, [sp, #64]\n ldp x27, x28, [sp, #80]\n ldp x29, x30, [sp], #112\n ret\n"
        "unexpected2:\n mrs x2, esr_el2\n mrs x3, elr_el2\n mov w0, #96\n b exit\n");

void irq_handler(bool fiq) { (void)fiq; }

static void show(uint64_t v)
{
    putch(' ');
    print_hex(v);
}

static uint64_t guest_base;

static struct result guest(unsigned op, uint64_t x0)
{
    struct result r;

    enter_guest(guest_base + 16 * op, x0, &r);
    r.elr -= guest_base;
    return r;
}

/* The value read, or the syndrome if the access trapped. */
static void show_guest(unsigned op)
{
    struct result r = guest(op, 0);

    if (r.esr >> 26 == 0x16) {
        show(op == 12 ? r.x0 & ~0x3800ull : r.x0);      /* CTLR has the ID width as well */
    } else {
        print(" T");
        print_hex(r.esr);
    }
}

static uint64_t read_lr(unsigned n)
{
    switch (n) {
    case 0: return read_sysreg(s3_4_c12_c12_0);
    case 1: return read_sysreg(s3_4_c12_c12_1);
    case 2: return read_sysreg(s3_4_c12_c12_2);
    default: return read_sysreg(s3_4_c12_c12_3);
    }
}

static void write_lr(unsigned n, uint64_t v)
{
    switch (n) {
    case 0: write_sysreg(s3_4_c12_c12_0, v); break;
    case 1: write_sysreg(s3_4_c12_c12_1, v); break;
    case 2: write_sysreg(s3_4_c12_c12_2, v); break;
    default: write_sysreg(s3_4_c12_c12_3, v); break;
    }
}

/*
 * Not covered: ICH_HCR_EL2.VGrp0DIE, for which QEMU 11.1 looks at the enable of
 * group 1 where the architecture says group 0.
 */

/* Physical interrupts 40-43 can be tied to virtual ones. */
static uint64_t random_lr(void)
{
    uint64_t v = (32 + rnd(4)) | (uint64_t)(rnd(32) << 3) << 48 | (uint64_t)rnd(2) << 60;

    if (rnd(4) == 0) {
        uint32_t physical = 40 + rnd(4);

        write32(GICD + 0x300 + 4, 1u << (physical - 32));       /* make it active */
        v |= 1ull << 61 | (uint64_t)physical << 32;
    } else {
        v |= (uint64_t)rnd(2) << 41;
    }
    if (rnd(16) == 0)
        v = (v & ~0xffffffffull) | (1019 + rnd(6));
    return v | (uint64_t)(rnd(3) ? 1 : rnd(4)) << 62;
}

static void step(uint32_t op)
{
    static uint32_t last = 32;
    uint32_t v = rnd(256), id = rnd(3) ? last : 32 + rnd(4);
    struct result r = { 0 };

    switch (op) {
    case 0: case 1: case 2: case 3: write_lr(v & 3, random_lr()); return;
    case 4: write_lr(v & 3, 0); return;
    case 5: write_sysreg(s3_4_c12_c11_7, ((uint64_t)rnd(256) << 24 & 0xf8000000) |
                         rnd(64) << 18 | (v & 0x10) | (v & 1) << 9 | 0xb); return;
    case 6: write_sysreg(s3_4_c12_c11_0, (v < 230) | (uint64_t)(rnd(2) ? rnd(128) << 1 & ~0x20 : 0) |
                         (uint64_t)(rnd(8) ? 0 : rnd(32)) << 10 |
                         (uint64_t)(rnd(4) ? 0 : rnd(4)) << 27); return;
    case 7: write_sysreg(s3_4_c12_c8_0, v < 128 ? 0 : 1u << rnd(32)); return;
    case 8: write_sysreg(s3_4_c12_c9_0, v < 128 ? 0 : 1u << rnd(32)); return;
    case 9: {           /* IMO, FMO, sometimes VI, VF, VSE */
        uint64_t hcr = read_sysreg(hcr_el2) & ~0x1f8ull;

        write_sysreg(hcr_el2, hcr | (v < 200 ? 0x18 : v << 3 & 0x18) | (uint64_t)(rnd(8) ? 0 : rnd(8)) << 6 |
                     rnd(2) << 5);
        return;
    }
    case 10: case 11: case 12: case 13: case 14: case 15:
        r = guest(op & 1, 0);
        if (r.x0 < 1020)
            last = (uint32_t)r.x0;
        break;
    case 16: case 17: case 18: case 19: r = guest(EOIR0 + (op & 1), id); break;
    case 20: case 21: r = guest(DIR, id); break;
    case 22: r = guest(PMR, rnd(4) ? 0xf8 : v & 0xf8); break;
    case 23: r = guest(BPR0 + (v >> 7), v & 7); break;
    case 24: r = guest(IGRPEN0 + (v >> 7), (v & 7) != 0); break;
    case 25: r = guest(CTLR, v & 3); break;
    case 26: r = guest(AP0R0 + (v >> 7), v & 1 ? 0 : 1u << rnd(32)); break;
    case 27: r = guest(SGI1R, 0); break;
    default: r = guest(UNMASK, 0); break;
    }
    show(r.x0);
    show(r.esr);
    if (r.elr < 0x1000)
        show(r.elr);
}

int main(void)
{
    uint64_t v;

    __asm__ volatile("adr %0, vectors2; msr vbar_el2, %0; adr %0, vectors1; msr vbar_el1, %0; isb"
                     : "=r"(v));
    __asm__ volatile("adr %0, guest_code" : "=r"(guest_base));
    write32(GICR + 0x14, 0);
    while (read32(GICR + 0x14) & 4) {}
    write_sysreg(s3_4_c12_c9_5, 0xf);
    write_sysreg(s3_0_c12_c12_5, 7);
    write32(GICD, 0x13);
    write_sysreg(hcr_el2, 1ull << 31 | 3ull << 40 | 0x38);
    random_state *= 2 * SEED + 1;
    print_hex(read_sysreg(s3_4_c12_c11_1) & 0xfc00001f);        /* VTR, but not the ID width */
    putch('\n');
    for (unsigned n = 0; n < STEPS; n++) {
        uint32_t op = rnd(32);

        print_hex(n);
        print(": ");
        print_hex(op);
        step(op);
        print(" |");
        for (unsigned i = 2; i < READS; i++)
            show_guest(i);
        print(" |");
        for (unsigned i = 0; i < 4; i++)
            show(read_lr(i));
        show(read_sysreg(s3_4_c12_c11_0));      /* HCR */
        show(read_sysreg(s3_4_c12_c11_7));      /* VMCR */
        show(read_sysreg(s3_4_c12_c11_2));      /* MISR */
        show(read_sysreg(s3_4_c12_c11_3));      /* EISR */
        show(read_sysreg(s3_4_c12_c11_5));      /* ELRSR */
        show(read_sysreg(hcr_el2) >> 3 & 0x3f);
        show(read32(GICD + 0x304) & 0xf00);     /* physical active state */
        show(read32(GICR + 0x10200) >> 25 & 1); /* maintenance interrupt */
        putch('\n');
    }
    print("done\n");
    return 0;
}
