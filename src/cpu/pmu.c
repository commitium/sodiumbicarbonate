/*
 * The performance monitors (PMUv3 for Armv8.5): six event counters and the cycle
 * counter. There is no timing model, so every instruction takes one cycle, and the
 * only events are cycles and instructions, software increments and overflow chains.
 * An instruction that faults is counted as well.
 */
#include "cpu/internal.h"
#include "soc/gic.h"
#include "soc/machine.h"

#define SR(op0, op1, crn, crm, op2) \
    ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

enum { CYCLES = PMU_COUNTERS };                     /* index of the cycle counter */
enum { EV_SW_INCR = 0x00, EV_INSTRUCTIONS = 0x08, EV_CYCLES = 0x11, EV_CHAIN = 0x1e };
enum { PMCR_E = 1, PMCR_P = 2, PMCR_C = 4, PMCR_X = 16, PMCR_DP = 32, PMCR_LC = 64, PMCR_LP = 128 };
enum { USER_EN = 1, USER_SW = 2, USER_CR = 4, USER_ER = 8 };
#define MDCR_HPME (1u << 7)
#define ALL_COUNTERS (1ull << 31 | ones(PMU_COUNTERS))

/* Counters from this one on belong to EL2. */
static unsigned first_reserved(const struct cpu *cpu)
{
    unsigned n = cpu->mdcr[2] & 31;

    return cpu->m->start_el < 2 || n > PMU_COUNTERS ? PMU_COUNTERS : n;
}

/* The counters that this exception level can see, as bits. */
static uint64_t visible(const struct cpu *cpu)
{
    return cpu->el >= 2 ? ALL_COUNTERS : 1ull << 31 | ones(first_reserved(cpu));
}

static bool enabled(const struct cpu *cpu, unsigned i)
{
    const struct pmu *p = &cpu->pmu;

    if (!(p->enable >> (i == CYCLES ? 31 : i) & 1))
        return false;
    return i != CYCLES && i >= first_reserved(cpu) ? cpu->mdcr[2] & MDCR_HPME : p->control & PMCR_E;
}

/* Do the filters let a counter count at an exception level? */
static bool counts_at(const struct cpu *cpu, uint64_t type, unsigned el)
{
    /* The bits about the Non-secure state only exist with EL3. */
    bool secure = cpu->m->start_el >= 3;
    bool p = type >> 31 & 1, u = type >> 30 & 1;
    bool nsk = secure && type >> 29 & 1, nsu = secure && type >> 28 & 1;

    switch (el) {
    case 0: return u == nsu;
    case 1: return p == nsk;
    case 2: return type >> 27 & 1;
    default: return p == (type >> 26 & 1);
    }
}

static void add(struct cpu *cpu, unsigned i, uint64_t n)
{
    struct pmu *p = &cpu->pmu;
    uint64_t before = p->count[i];
    bool wide = i == CYCLES || (i < first_reserved(cpu) ? p->control & PMCR_LP : cpu->mdcr[2] >> 26 & 1);

    p->count[i] += n;
    if (wide ? p->count[i] >= before : (before & 0xffffffff) + n <= 0xffffffff)
        return;
    p->overflow |= 1ull << (i == CYCLES ? 31 : i);
    if (!wide && !(i & 1) && enabled(cpu, i + 1) && (p->type[i + 1] & 0xffff) == EV_CHAIN)
        add(cpu, i + 1, 1);
}

void pmu_update(struct cpu *cpu)
{
    struct pmu *p = &cpu->pmu;
    uint64_t n = cpu->ticks - p->last;
    unsigned el = p->el;

    p->last = cpu->ticks;
    p->el = cpu->el;
    if (p->enable && n)
        for (unsigned i = 0; i <= CYCLES; i++) {
            unsigned event = i == CYCLES ? EV_CYCLES : p->type[i] & 0xffff;

            if ((event == EV_CYCLES || event == EV_INSTRUCTIONS) && enabled(cpu, i) &&
                counts_at(cpu, p->type[i], el))
                add(cpu, i, n);
        }
}

void pmu_update_line(struct cpu *cpu)
{
    const struct pmu *p = &cpu->pmu;
    uint64_t reserved = ones(PMU_COUNTERS) & ~ones(first_reserved(cpu));
    uint64_t active = (p->control & PMCR_E ? ~reserved : 0) | (cpu->mdcr[2] & MDCR_HPME ? reserved : 0);

    gic_set_level(&cpu->m->gic, cpu->index, G6_IRQ_PMU, (p->overflow & p->interrupt & active) != 0);
}

void pmu_reset(struct cpu *cpu)
{
    cpu->mdcr[2] = PMU_COUNTERS;
}

/* The number in PMEVCNTR<n>_EL0 and PMEVTYPER<n>_EL0. */
static unsigned number(unsigned key) { return (key >> 3 & 3) << 3 | (key & 7); }

bool pmu_is_register(unsigned key)
{
    if ((key & ~0x3fu) == SR(3, 3, 14, 8, 0))
        return (key >> 3 & 7) != 7 || (key & 7) == 7 ? number(key) < PMU_COUNTERS || number(key) == 31
                                                     : false;
    switch (key) {
    case SR(3, 3, 9, 12, 0): case SR(3, 3, 9, 12, 1): case SR(3, 3, 9, 12, 2):
    case SR(3, 3, 9, 12, 3): case SR(3, 3, 9, 12, 4): case SR(3, 3, 9, 12, 5):
    case SR(3, 3, 9, 12, 6): case SR(3, 3, 9, 12, 7): case SR(3, 3, 9, 13, 0):
    case SR(3, 3, 9, 13, 1): case SR(3, 3, 9, 13, 2): case SR(3, 3, 9, 14, 0):
    case SR(3, 3, 9, 14, 3): case SR(3, 0, 9, 14, 1): case SR(3, 0, 9, 14, 2):
    case SR(3, 0, 9, 14, 6):
        return true;
    }
    return false;
}

/* The level that an access traps to, or -1. */
int pmu_trap(const struct cpu *cpu, unsigned key, bool read)
{
    uint64_t allowed = cpu->pmu.user & USER_EN;

    if (!cpu->el) {
        bool counter = (key & ~0x1fu) == SR(3, 3, 14, 8, 0) || key == SR(3, 3, 9, 13, 2);

        if (key == SR(3, 3, 9, 12, 4))
            allowed = cpu->pmu.user & (USER_EN | USER_SW);
        else if (key == SR(3, 3, 9, 13, 0) && read)
            allowed = cpu->pmu.user & (USER_EN | USER_CR);
        else if ((counter && read) || key == SR(3, 3, 9, 12, 5))
            allowed = cpu->pmu.user & (USER_EN | USER_ER);
        else if (key == SR(3, 3, 9, 14, 0))
            allowed = read;
        if (!allowed)
            return cpu->m->start_el >= 2 && (cpu->hcr & HCR_TGE) ? 2 : 1;
    }
    if (cpu->m->start_el >= 2 && cpu->el < 2 &&
        (cpu->mdcr[2] >> 6 & 1 || (key == SR(3, 3, 9, 12, 0) && cpu->mdcr[2] >> 5 & 1)))
        return 2;
    if (cpu->m->start_el >= 3 && cpu->el < 3 && cpu->mdcr[3] >> 6 & 1)
        return 3;
    return -1;
}

/* Which counter an access is about; more than CYCLES if none that can be seen. */
static unsigned selected(const struct cpu *cpu, unsigned key)
{
    unsigned n = (key >> 7 & 15) == 14 ? number(key) : (unsigned)cpu->pmu.select;

    if (key == SR(3, 3, 9, 13, 0) || (n == 31 && (key & 7) != 2))
        return CYCLES;
    return n < PMU_COUNTERS && visible(cpu) >> n & 1 ? n : CYCLES + 1;
}

bool pmu_read(struct cpu *cpu, unsigned key, uint64_t *v)
{
    struct pmu *p = &cpu->pmu;
    unsigned n = selected(cpu, key);
    bool type = key == SR(3, 3, 9, 13, 1) || (key & ~0x1fu) == SR(3, 3, 14, 12, 0);

    pmu_update(cpu);
    switch (key) {
    case SR(3, 3, 9, 12, 0):                                        /* PMCR */
        *v = 0x41u << 24 | (cpu->el >= 2 ? PMU_COUNTERS : first_reserved(cpu)) << 11 | p->control;
        break;
    case SR(3, 3, 9, 12, 1): case SR(3, 3, 9, 12, 2): *v = p->enable & visible(cpu); break;
    case SR(3, 3, 9, 12, 3): case SR(3, 3, 9, 14, 3): *v = p->overflow & visible(cpu); break;
    case SR(3, 0, 9, 14, 1): case SR(3, 0, 9, 14, 2): *v = p->interrupt & visible(cpu); break;
    case SR(3, 3, 9, 12, 4): return false;                          /* PMSWINC */
    case SR(3, 3, 9, 12, 5): *v = p->select; break;
    case SR(3, 3, 9, 12, 6):                                        /* PMCEID0 */
        *v = 1 << EV_SW_INCR | 1 << EV_INSTRUCTIONS | 1 << EV_CYCLES | 1 << EV_CHAIN;
        break;
    case SR(3, 3, 9, 12, 7): case SR(3, 0, 9, 14, 6): *v = 0; break;    /* PMCEID1, PMMIR */
    case SR(3, 3, 9, 14, 0): *v = p->user; break;
    default: *v = n > CYCLES ? 0 : type ? p->type[n] : p->count[n];
    }
    return true;
}

bool pmu_write(struct cpu *cpu, unsigned key, uint64_t v)
{
    struct pmu *p = &cpu->pmu;
    unsigned n = selected(cpu, key);
    uint64_t mask = visible(cpu);
    bool type = key == SR(3, 3, 9, 13, 1) || (key & ~0x1fu) == SR(3, 3, 14, 12, 0);

    if (key == SR(3, 3, 9, 14, 0) && !cpu->el)
        return false;
    pmu_update(cpu);
    switch (key) {
    case SR(3, 3, 9, 12, 0):
        /* Without AArch32, the cycle counter always has 64 bits (LC). */
        p->control = PMCR_LC | (v & (PMCR_E | PMCR_X | PMCR_DP | PMCR_LP));
        for (unsigned i = 0; v & PMCR_P && i < PMU_COUNTERS; i++)
            if (mask >> i & 1)
                p->count[i] = 0;
        if (v & PMCR_C)
            p->count[CYCLES] = 0;
        break;
    case SR(3, 3, 9, 12, 1): p->enable |= v & mask; break;
    case SR(3, 3, 9, 12, 2): p->enable &= ~(v & mask); break;
    case SR(3, 3, 9, 12, 3): p->overflow &= ~(v & mask); break;
    case SR(3, 3, 9, 14, 3): p->overflow |= v & mask; break;
    case SR(3, 0, 9, 14, 1): p->interrupt |= v & mask; break;
    case SR(3, 0, 9, 14, 2): p->interrupt &= ~(v & mask); break;
    case SR(3, 3, 9, 12, 4):
        for (unsigned i = 0; i < PMU_COUNTERS; i++)
            if ((v & mask) >> i & 1 && enabled(cpu, i) && (p->type[i] & 0xffff) == EV_SW_INCR &&
                counts_at(cpu, p->type[i], cpu->el))
                add(cpu, i, 1);
        break;
    case SR(3, 3, 9, 12, 5): p->select = v & 31; break;
    case SR(3, 3, 9, 14, 0): p->user = v & 15; break;
    case SR(3, 3, 9, 12, 6): case SR(3, 3, 9, 12, 7): case SR(3, 0, 9, 14, 6): return false;
    default:
        if (n <= CYCLES && type)
            p->type[n] = v & (n == CYCLES ? 0xfc000000 : 0xfc00ffff);
        else if (n <= CYCLES)
            p->count[n] = v;
    }
    pmu_update_line(cpu);
    return true;
}
