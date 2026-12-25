/*
 * Random operations on the performance monitors, with the only event that does not
 * depend on time and that QEMU has: software increments. The state is printed after
 * each. known.S tests overflow chains.
 */
#include "guest.h"

#define STEPS 4000
#define COUNTERS 6

void irq_handler(bool fiq) { (void)fiq; }

static bool el2;

static void show(uint64_t v)
{
    putch(' ');
    print_hex(v);
}

/* Often close to where a 32- or 64-bit counter overflows. */
static uint64_t count(void)
{
    static const uint64_t bases[] = { 0, 0xfffffffeull, 0xfffffffffffffffeull, 0x7fffffffeull };

    return bases[rnd(4)] + rnd(3);
}

static uint64_t type(void)
{
    static const uint32_t events[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3ff };

    return events[rnd(6)] | (uint64_t)(rnd(3) ? (el2 ? 1u << 27 : 0) : rnd(32) << 27);
}

static uint64_t some(void) { return rnd(64) | (uint64_t)rnd(2) << 31; }

static void write_direct(uint32_t n)
{
    switch (n) {
#define DIRECT(i) case i: \
        if (rnd(2)) \
            write_sysreg(pmevtyper##i##_el0, type()); \
        else \
            write_sysreg(pmevcntr##i##_el0, count()); \
        break;
    DIRECT(0) DIRECT(1) DIRECT(2) DIRECT(3) DIRECT(4) DIRECT(5)
    }
}

static void step(uint32_t op)
{
    switch (op) {
    case 0: case 1: write_sysreg(pmcntenset_el0, some() & 63); break;
    case 2: write_sysreg(pmcntenclr_el0, some()); break;
    case 3: write_sysreg(pmintenset_el1, some()); break;
    case 4: write_sysreg(pmintenclr_el1, some()); break;
    case 5: write_sysreg(pmovsset_el0, some()); break;
    case 6: write_sysreg(pmovsclr_el0, some()); break;
    case 7: case 8:                         /* E, P, C, LP */
        write_sysreg(pmcr_el0, 0x40 | (rnd(4) != 0) | (rnd(8) == 0) << 1 | (rnd(8) == 0) << 2 | rnd(2) << 7);
        break;
    case 9: write_sysreg(pmselr_el0, rnd(COUNTERS)); break;
    case 10: write_sysreg(pmxevtyper_el0, type()); break;
    case 11: write_sysreg(pmxevcntr_el0, count()); break;
    case 12: case 13: case 14: case 15: write_direct(rnd(COUNTERS)); break;
    case 16: write_sysreg(pmccntr_el0, count()); break;
    case 17: write_sysreg(pmccfiltr_el0, (uint64_t)rnd(32) << 27); break;
    case 18: write_sysreg(pmuserenr_el0, rnd(16)); break;
    case 19:                                /* HPMN, HPME, HLP */
        if (el2)
            write_sysreg(mdcr_el2, (1 + rnd(COUNTERS)) | rnd(2) << 7 | (uint64_t)rnd(2) << 26);
        break;
    default: write_sysreg(pmswinc_el0, some() & 63); break;
    }
}

int main(void)
{
    el2 = read_sysreg(currentel) == 8;
#ifdef SEED
    random_state *= 2 * SEED + 1;
#endif
    write32(GICR + 0x14, 0);
    while (read32(GICR + 0x14) & 4) {}
    write_sysreg(pmcr_el0, 0x47);
    write_sysreg(pmovsclr_el0, 0xffffffff);
    write_sysreg(pmintenclr_el1, 0xffffffff);
    write_sysreg(pmcntenclr_el0, 0xffffffff);
    write_sysreg(pmuserenr_el0, 0);
    write_sysreg(pmselr_el0, 0);
    write_sysreg(pmccfiltr_el0, 0);
#define CLEAR(i) write_sysreg(pmevtyper##i##_el0, 0); write_sysreg(pmevcntr##i##_el0, 0);
    CLEAR(0) CLEAR(1) CLEAR(2) CLEAR(3) CLEAR(4) CLEAR(5)

    for (unsigned n = 0; n < STEPS; n++) {
        uint32_t op = rnd(32);

        print_hex(n);
        print(": ");
        print_hex(op);
        step(op);
        print(" |");
        show(read_sysreg(pmcr_el0) & 0xf8f7);
        show(read_sysreg(pmcntenset_el0));
        show(read_sysreg(pmintenclr_el1));
        show(read_sysreg(pmovsset_el0));
        show(read_sysreg(pmselr_el0));
        show(read_sysreg(pmuserenr_el0));
        show(read_sysreg(pmxevcntr_el0));
        show(read_sysreg(pmxevtyper_el0));
        show(read_sysreg(pmccntr_el0));
        show(read_sysreg(pmccfiltr_el0));
        /*
         * The interrupt. QEMU only updates it at writes like this one, and has it
         * depend on PMCR.E for EL2's counters too.
         */
        write_sysreg(pmintenset_el1, 0);
        if (!el2 || !(read_sysreg(pmintenset_el1) & read_sysreg(pmovsset_el0) & 63 &
                      ~0ull << (read_sysreg(mdcr_el2) & 31)))
            show(read32(GICR + 0x10200) >> 23 & 1);
        print(" |");
#define SHOW(i) show(read_sysreg(pmevcntr##i##_el0)); show(read_sysreg(pmevtyper##i##_el0));
        SHOW(0) SHOW(1) SHOW(2) SHOW(3) SHOW(4) SHOW(5)
        putch('\n');
    }
    print("done\n");
    return 0;
}
