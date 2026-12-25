/*
 * The activity monitors (FEAT_AMUv1): counters that are always there, of cycles, time,
 * instructions and stalls on memory. Every instruction takes a tick of the timer, as in
 * the performance monitors, but these cycles are ones of the core's real clock, because
 * kernels work out from them how fast it runs.
 */
#include "cpu/internal.h"
#include "soc/machine.h"

#define SR(op0, op1, crn, crm, op2) \
    ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

enum { COUNTERS = 4 };

bool amu_is_register(unsigned key)
{
    switch (key & ~7u) {
    case SR(3, 3, 13, 2, 0): return (key & 7) < 7;
    case SR(3, 3, 13, 3, 0): return (key & 7) < 2;
    case SR(3, 3, 13, 4, 0): case SR(3, 3, 13, 6, 0): return (key & 7) < COUNTERS;
    }
    return false;
}

/* The level that an access traps to, or -1. */
int amu_trap(const struct cpu *cpu, unsigned key)
{
    if (!cpu->el && (!(cpu->amuserenr & 1) || key == SR(3, 3, 13, 2, 3)))
        return 0;
    if (cpu->m->start_el >= 2 && cpu->el < 2 && (cpu->cptr[2] >> 30 & 1))
        return 2;
    if (cpu->m->start_el >= 3 && cpu->el < 3 && (cpu->cptr[3] >> 30 & 1))
        return 3;
    return -1;
}

bool amu_read(const struct cpu *cpu, unsigned key, uint64_t *v)
{
    static const uint16_t events[COUNTERS] = { 0x0011, 0x4004, 0x0008, 0x4005 };

    switch (key) {
    case SR(3, 3, 13, 2, 0): *v = cpu->amcr; return true;
    case SR(3, 3, 13, 2, 1): *v = 63 << 8 | (COUNTERS - 1); return true;        /* AMCFGR */
    case SR(3, 3, 13, 2, 2): *v = COUNTERS; return true;                        /* AMCGCR */
    case SR(3, 3, 13, 2, 3): *v = cpu->amuserenr; return true;
    case SR(3, 3, 13, 2, 4): case SR(3, 3, 13, 2, 5): *v = ones(COUNTERS); return true;
    case SR(3, 3, 13, 2, 6): case SR(3, 3, 13, 3, 0): case SR(3, 3, 13, 3, 1): *v = 0; return true;
    case SR(3, 3, 13, 4, 0): *v = (uint64_t)((unsigned __int128)cpu->ticks *
                                             g6_cores[cpu->index].clock_mhz / 1000); return true;
    case SR(3, 3, 13, 4, 1): case SR(3, 3, 13, 4, 2): *v = cpu->ticks; return true;
    case SR(3, 3, 13, 4, 3): *v = 0; return true;
    }
    if ((key & ~7u) != SR(3, 3, 13, 6, 0))
        return false;
    *v = events[key & 7];
    return true;
}

bool amu_write(struct cpu *cpu, unsigned key, uint64_t v)
{
    if (key == SR(3, 3, 13, 2, 3)) {
        cpu->amuserenr = v & 1;
        return true;
    }
    /* The rest belongs to the firmware. The counters cannot be stopped here. */
    if (cpu->el < cpu->m->start_el)
        return false;
    if (key == SR(3, 3, 13, 2, 0))
        cpu->amcr = v & (1 << 17 | 1 << 10);
    return key != SR(3, 3, 13, 2, 1) && key != SR(3, 3, 13, 2, 2) && key != SR(3, 3, 13, 2, 6) &&
           (key & ~7u) != SR(3, 3, 13, 6, 0);
}
