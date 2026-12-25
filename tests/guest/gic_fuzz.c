/*
 * Random operations on the interrupt controller from one core, with interrupts
 * masked. The whole visible state is printed after each one.
 */
#include "guest.h"

#define SGI_BASE (GICR + 0x10000)
#define STEPS 4000

struct active {
    uint32_t id;
    bool group1, dropped;
};

static struct active stack[64];
static unsigned depth;
static bool eoimode;

void irq_handler(bool fiq) { (void)fiq; }

/* Interrupts under test: SGIs 0-3, PPIs 20-23, SPIs 40-47. */
static uint32_t pick(void)
{
    static const uint8_t ids[] = { 0, 1, 2, 3, 20, 21, 22, 23, 40, 41, 42, 43, 44, 45, 46, 47 };

    return ids[rnd(16)];
}

static uint64_t frame(uint32_t id) { return id < 32 ? SGI_BASE : GICD; }

static void set_bit(uint32_t offset, uint32_t id)
{
    write32(frame(id) + offset + id / 32 * 4, 1u << id % 32);
}

static void acknowledge(bool group1)
{
    uint32_t id = (uint32_t)(group1 ? read_sysreg(s3_0_c12_c12_0) : read_sysreg(s3_0_c12_c8_0));

    print(" ack ");
    print_hex(id);
    if (id < 1020)
        stack[depth++] = (struct active){ id, group1, false };
}

/* Priority drops must happen in the reverse order of acknowledgement. */
static void finish(void)
{
    for (unsigned i = depth; i-- > 0;) {
        if (stack[i].dropped)
            continue;
        if (stack[i].group1)
            write_sysreg(s3_0_c12_c12_1, stack[i].id);
        else
            write_sysreg(s3_0_c12_c8_1, stack[i].id);
        print(" eoi ");
        print_hex(stack[i].id);
        if (eoimode)
            stack[i].dropped = true;
        else
            depth--;
        return;
    }
}

static void deactivate(void)
{
    if (depth && stack[depth - 1].dropped) {
        write_sysreg(s3_0_c12_c11_1, stack[--depth].id);
        print(" dir ");
        print_hex(stack[depth].id);
    }
}

static void step(uint32_t op)
{
    uint32_t id = pick(), v = rnd(256);

    switch (op) {
    case 0: case 1: set_bit(0x100, id); break;              /* enable */
    case 2: set_bit(0x180, id); break;
    case 3: case 4: case 5: set_bit(0x200, id); break;      /* pend */
    case 6: set_bit(0x280, id); break;
    case 7: write8(frame(id) + 0x400 + id, v & 0xf8); break;
    case 8: write32(SGI_BASE + 0x80, rnd(1u << 31) * 2 + rnd(2)); break;
    case 9: write32(GICD + 0x84, rnd(1u << 31) * 2 + rnd(2)); break;
    case 10: write32(frame(id) + 0xc00 + id / 16 * 4, rnd(1u << 31) * 2 & 0xaaaaaaaa); break;
    case 11: write_sysreg(s3_0_c4_c6_0, v | (rnd(3) ? 0xf0 : 0)); break;    /* PMR */
    case 12: write_sysreg(s3_0_c12_c8_3, v & 7); break;     /* BPR0 */
    case 13: write_sysreg(s3_0_c12_c12_3, v & 7); break;    /* BPR1 */
    case 14: write_sysreg(s3_0_c12_c12_6, v > 32); break;   /* IGRPEN0 */
    case 15: write_sysreg(s3_0_c12_c12_7, v > 32); break;   /* IGRPEN1 */
    case 16: write32(GICD, 0x10 | (v < 40 ? v & 3 : 3)); break;
    case 17: case 18: case 19: acknowledge(false); break;
    case 20: case 21: case 22: acknowledge(true); break;
    case 23: case 24: case 25: case 26: finish(); break;
    case 27: case 28: deactivate(); break;
    case 29:                                                /* EOImode and CBPR, when idle */
        if (!depth) {
            eoimode = v & 1;
            write_sysreg(s3_0_c12_c12_4, (uint64_t)eoimode << 1 | (v >> 1 & 1));
        }
        break;
    case 30: {                                              /* SGI to this core */
        uint64_t mpidr = read_sysreg(mpidr_el1);
        uint64_t target = (mpidr >> 8 & 0xff) << 16 | 1ull << (mpidr & 15) | (uint64_t)(id & 3) << 24;

        if (v & 1)
            write_sysreg(s3_0_c12_c11_5, target);
        else
            write_sysreg(s3_0_c12_c11_7, target);
        break;
    }
    case 31:                                                /* route away and back */
        write64(GICD + 0x6000 + 8 * (40 + (id & 7)),
                v < 60 ? 0x00770000 : read_sysreg(mpidr_el1) & 0xffffff);
        break;
    }
}

static void show(uint64_t v)
{
    putch(' ');
    print_hex(v);
}

int main(void)
{
    /* Wake the redistributor, and give every interrupt a usable state. */
    write32(GICR + 0x14, 0);
    while (read32(GICR + 0x14) & 4) {}
    write_sysreg(s3_0_c12_c12_5, 7);
    write32(GICD, 0x13);
    write_sysreg(s3_0_c12_c12_6, 1);
    write_sysreg(s3_0_c12_c12_7, 1);
    write_sysreg(s3_0_c4_c6_0, 0xf8);
    for (uint32_t id = 40; id < 48; id++)
        write64(GICD + 0x6000 + 8 * id, read_sysreg(mpidr_el1) & 0xffffff);
#ifdef SEED
    random_state *= 2 * SEED + 1;
#endif
    for (unsigned n = 0; n < STEPS; n++) {
        uint32_t op = rnd(32);

        print_hex(n);
        print(": ");
        print_hex(op);
        if (depth == 64)
            break;
        step(op);
        print(" |");
        show(read_sysreg(isr_el1));
        show(read_sysreg(s3_0_c12_c11_3));      /* RPR */
        show(read_sysreg(s3_0_c12_c8_2));       /* HPPIR0 */
        show(read_sysreg(s3_0_c12_c12_2));      /* HPPIR1 */
        show(read_sysreg(s3_0_c12_c8_4));       /* AP0R0 */
        show(read_sysreg(s3_0_c12_c9_0));       /* AP1R0 */
        show(read_sysreg(s3_0_c12_c8_3));       /* BPR0 */
        show(read_sysreg(s3_0_c12_c12_3));      /* BPR1 */
        show(read_sysreg(s3_0_c4_c6_0));        /* PMR */
        show(read32(GICD) & 3);
        print(" |");
        for (uint32_t kind = 0x100; kind < 0x400; kind += 0x100) {
            show(read32(SGI_BASE + kind) & 0xf0000f);
            show(read32(GICD + kind + 4) & 0xff00);
        }
        show(read32(SGI_BASE + 0x80) & 0xf0000f);
        show(read32(GICD + 0x84) & 0xff00);
        show(read32(SGI_BASE + 0xc04) & 0xff00);
        show(read32(GICD + 0xc08) & 0xffff0000);
        show(read32(SGI_BASE + 0x400));
        show(read32(SGI_BASE + 0x414));
        show(read32(GICD + 0x428));
        show(read32(GICD + 0x42c));
        putch('\n');
    }
    print("done\n");
    return 0;
}
