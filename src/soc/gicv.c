/*
 * GICv3 virtualization: the list registers and controls a hypervisor uses
 * (ICH_*_EL2), and the virtual CPU interface (ICV_*), which takes the place of
 * ICC_* at EL1 when HCR_EL2 routes interrupts to EL2.
 */
#include "soc/machine.h"
#include "soc/gic_internal.h"

#define LR_EOI (1ull << 41)         /* ask for a maintenance interrupt; only if !LR_HW */
#define LR_GROUP1 (1ull << 60)
#define LR_HW (1ull << 61)
#define LR_PENDING (1ull << 62)
#define LR_ACTIVE (1ull << 63)
#define LR_STATE (LR_PENDING | LR_ACTIVE)

enum {
    HCR_EN = 1 << 0, HCR_UIE = 1 << 1, HCR_LRENPIE = 1 << 2, HCR_NPIE = 1 << 3,
    HCR_VGRP0EIE = 1 << 4, HCR_VGRP0DIE = 1 << 5, HCR_VGRP1EIE = 1 << 6, HCR_VGRP1DIE = 1 << 7,
    HCR_TC = 1 << 10, HCR_TALL0 = 1 << 11, HCR_TALL1 = 1 << 12, HCR_TDIR = 1 << 14,
};
#define HCR_EOICOUNT_SHIFT 27
#define HCR_WRITABLE (0xf8000000u | 0x7cff)

enum { VMCR_VENG0 = 1, VMCR_VENG1 = 2, VMCR_VFIQEN = 8, VMCR_VCBPR = 0x10, VMCR_VEOIM = 0x200 };
#define VMCR_WRITABLE 0xfffc0213u

#define MAINTENANCE_IRQ 25

static unsigned lr_priority(uint64_t lr) { return lr >> 48 & 0xff; }

static unsigned get_bpr(const struct gic_cpu *c, bool group1)
{
    return c->vmcr >> (group1 ? 18 : 21) & 7;
}

static void set_bpr(struct gic_cpu *c, bool group1, unsigned v)
{
    unsigned shift = group1 ? 18 : 21, least = group1 ? 3 : 2;

    c->vmcr = (c->vmcr & ~(7u << shift)) | (v < least ? least : v) << shift;
}

/* The bits of a priority that decide about preemption. */
static unsigned group_mask(const struct gic_cpu *c, bool group1)
{
    if (group1 && !(c->vmcr & VMCR_VCBPR))
        return ~0u << get_bpr(c, true);
    return ~0u << (get_bpr(c, false) + 1);
}

/* The list register with the best pending interrupt of the enabled groups, or -1. */
static int best(const struct gic_cpu *c)
{
    unsigned priority = 0x100;
    int found = -1;

    for (int i = 0; i < GIC_NLRS; i++) {
        uint64_t lr = c->lr[i];

        if ((lr & LR_STATE) != LR_PENDING ||
            !(c->vmcr & (lr & LR_GROUP1 ? VMCR_VENG1 : VMCR_VENG0)) || lr_priority(lr) >= priority)
            continue;
        priority = lr_priority(lr);
        found = i;
    }
    return found;
}

static unsigned running_priority(const struct gic_cpu *c)
{
    uint32_t apr = c->vapr[0] | c->vapr[1];

    return apr ? (unsigned)__builtin_ctz(apr) << 3 : 0xff;
}

static bool can_signal(const struct gic_cpu *c, uint64_t lr)
{
    unsigned running = running_priority(c), mask = group_mask(c, lr & LR_GROUP1);

    if (!(c->hcr & HCR_EN) || lr_priority(lr) >= c->vmcr >> 24)
        return false;
    return running == 0xff || (lr_priority(lr) & mask) < (running & mask);
}

/* List registers whose interrupt has ended and that asked to be told. */
static uint32_t ended(const struct gic_cpu *c)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < GIC_NLRS; i++)
        v |= (uint32_t)((c->lr[i] & (LR_STATE | LR_HW | LR_EOI)) == LR_EOI) << i;
    return v;
}

static uint32_t empty(const struct gic_cpu *c)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < GIC_NLRS; i++)
        v |= (uint32_t)(!(c->lr[i] & LR_STATE) && ((c->lr[i] & LR_HW) || !(c->lr[i] & LR_EOI)))
             << i;
    return v;
}

static uint32_t maintenance_status(const struct gic_cpu *c)
{
    unsigned valid = 0;
    bool pending = false, g0 = c->vmcr & VMCR_VENG0, g1 = c->vmcr & VMCR_VENG1;

    for (unsigned i = 0; i < GIC_NLRS; i++) {
        valid += (c->lr[i] & LR_STATE) != 0;
        pending |= (c->lr[i] & LR_STATE) == LR_PENDING;
    }
    return (uint32_t)(ended(c) != 0) | (uint32_t)((c->hcr & HCR_UIE) && valid <= 1) << 1 |
           (uint32_t)((c->hcr & HCR_LRENPIE) && c->hcr >> HCR_EOICOUNT_SHIFT) << 2 |
           (uint32_t)((c->hcr & HCR_NPIE) && !pending) << 3 |
           (uint32_t)((c->hcr & HCR_VGRP0EIE) && g0) << 4 |
           (uint32_t)((c->hcr & HCR_VGRP0DIE) && !g0) << 5 |
           (uint32_t)((c->hcr & HCR_VGRP1EIE) && g1) << 6 |
           (uint32_t)((c->hcr & HCR_VGRP1DIE) && !g1) << 7;
}

void gicv_update(struct gic *gic, unsigned cpu)
{
    struct gic_cpu *c = &gic->cpu[cpu];
    int i = best(c);
    bool signal = i >= 0 && can_signal(c, c->lr[i]), group1 = i >= 0 && (c->lr[i] & LR_GROUP1);

    cpu_set_line(&gic->m->cpus[cpu], LINE_VIRQ, signal && group1);
    cpu_set_line(&gic->m->cpus[cpu], LINE_VFIQ, signal && !group1);
    gic_set_level(gic, cpu, MAINTENANCE_IRQ, (c->hcr & HCR_EN) && maintenance_status(c));
}

static uint64_t highest_pending(const struct gic_cpu *c, bool group1)
{
    int i = best(c);

    return i >= 0 && !!(c->lr[i] & LR_GROUP1) == group1 ? (uint32_t)c->lr[i] : SPURIOUS;
}

static uint64_t acknowledge(struct gic_cpu *c, bool group1)
{
    int i = best(c);
    uint32_t id;

    if (i < 0 || !!(c->lr[i] & LR_GROUP1) != group1 || !can_signal(c, c->lr[i]))
        return SPURIOUS;
    id = (uint32_t)c->lr[i];
    c->lr[i] &= ~LR_PENDING;
    if (id >= 1020 && id <= 1023)
        return id;
    c->lr[i] |= LR_ACTIVE;
    c->vapr[group1] |= 1u << ((lr_priority(c->lr[i]) & group_mask(c, group1)) >> 3);
    return id;
}

static int find_active(const struct gic_cpu *c, uint32_t id)
{
    for (int i = 0; i < GIC_NLRS; i++)
        if ((c->lr[i] & LR_ACTIVE) && (uint32_t)c->lr[i] == id)
            return i;
    return -1;
}

static void deactivate(struct gic *gic, unsigned cpu, int i)
{
    uint64_t *lr = &gic->cpu[cpu].lr[i];

    *lr &= ~LR_ACTIVE;
    if (*lr & LR_HW)
        gic_deactivate(gic, cpu, *lr >> 32 & 0x1fff);
}

/* An interrupt ended that is in no list register: the hypervisor has to look for it. */
static void count_eoi(struct gic_cpu *c)
{
    c->hcr += 1u << HCR_EOICOUNT_SHIFT;
}

static void end_of_interrupt(struct gic *gic, unsigned cpu, uint32_t id, bool group1)
{
    struct gic_cpu *c = &gic->cpu[cpu];
    unsigned dropped = running_priority(c);
    int i = find_active(c, id);

    if ((id >= 1020 && id <= 1023) || dropped == 0xff)
        return;
    c->vapr[!(c->vapr[0] & 1u << dropped / 8)] &= ~(1u << dropped / 8);
    if (c->vmcr & VMCR_VEOIM)
        return;                         /* deactivation is separate */
    if (i < 0)
        count_eoi(c);
    else if (!!(c->lr[i] & LR_GROUP1) == group1 &&
             (lr_priority(c->lr[i]) & group_mask(c, group1) & 0xff) == dropped)
        deactivate(gic, cpu, i);
}

static void deactivate_register(struct gic *gic, unsigned cpu, uint32_t id)
{
    struct gic_cpu *c = &gic->cpu[cpu];
    int i = find_active(c, id);

    if (id >= 1020 || !(c->vmcr & VMCR_VEOIM))
        return;
    if (i < 0)
        count_eoi(c);
    else
        deactivate(gic, cpu, i);
}

static uint64_t set_flag(uint32_t *reg, uint32_t flag, bool on)
{
    return *reg = on ? *reg | flag : *reg & ~flag;
}

/* An ICC_* access at EL1 that goes to the virtual interface. */
void gicv_read(struct gic *gic, unsigned cpu, unsigned key, uint64_t *v)
{
    struct gic_cpu *c = &gic->cpu[cpu];

    *v = 0;
    switch (key) {
    case ICC_PMR: *v = c->vmcr >> 24; break;
    case ICC_IAR0: *v = acknowledge(c, false); break;
    case ICC_IAR1: *v = acknowledge(c, true); break;
    case ICC_HPPIR0: *v = highest_pending(c, false); break;
    case ICC_HPPIR1: *v = highest_pending(c, true); break;
    case ICC_BPR0: *v = get_bpr(c, false); break;
    case ICC_BPR1:
        *v = !(c->vmcr & VMCR_VCBPR) ? get_bpr(c, true)
           : get_bpr(c, false) == 7 ? 7 : get_bpr(c, false) + 1;
        break;
    case ICC_AP0R0: *v = c->vapr[0]; break;
    case ICC_AP1R0: *v = c->vapr[1]; break;
    case ICC_RPR: *v = running_priority(c); break;
    case ICC_CTLR:
        *v = 1 << 15 | 4 << 8 | !!(c->vmcr & VMCR_VEOIM) << 1 | !!(c->vmcr & VMCR_VCBPR);
        break;
    case ICC_IGRPEN0: *v = c->vmcr & VMCR_VENG0; break;
    case ICC_IGRPEN1: *v = c->vmcr >> 1 & 1; break;
    }
    gicv_update(gic, cpu);
}

void gicv_write(struct gic *gic, unsigned cpu, unsigned key, uint64_t v)
{
    struct gic_cpu *c = &gic->cpu[cpu];

    switch (key) {
    case ICC_PMR: c->vmcr = (c->vmcr & 0xffffff) | (uint32_t)(v & PRIORITY_MASK) << 24; break;
    case ICC_EOIR0: end_of_interrupt(gic, cpu, v & 0xffffff, false); break;
    case ICC_EOIR1: end_of_interrupt(gic, cpu, v & 0xffffff, true); break;
    case ICC_DIR: deactivate_register(gic, cpu, v & 0xffffff); break;
    case ICC_BPR0: set_bpr(c, false, v & 7); break;
    case ICC_BPR1:
        if (!(c->vmcr & VMCR_VCBPR))
            set_bpr(c, true, v & 7);
        break;
    case ICC_AP0R0: c->vapr[0] = (uint32_t)v; break;
    case ICC_AP1R0: c->vapr[1] = (uint32_t)v; break;
    case ICC_CTLR:
        set_flag(&c->vmcr, VMCR_VEOIM, v & 2);
        set_flag(&c->vmcr, VMCR_VCBPR, v & 1);
        break;
    case ICC_IGRPEN0: set_flag(&c->vmcr, VMCR_VENG0, v & 1); break;
    case ICC_IGRPEN1: set_flag(&c->vmcr, VMCR_VENG1, v & 1); break;
    }
    gicv_update(gic, cpu);
}

static uint64_t *list_register(struct gic_cpu *c, unsigned key)
{
    unsigned n = key - ICH_LR0;

    return key >= ICH_LR0 && n < GIC_NLRS ? &c->lr[n] : NULL;
}

bool gic_hyp_read(struct gic *gic, unsigned cpu, unsigned key, uint64_t *v)
{
    struct gic_cpu *c = &gic->cpu[cpu];

    switch (key) {
    case ICH_AP0R0: *v = c->vapr[0]; break;
    case ICH_AP1R0: *v = c->vapr[1]; break;
    case ICH_HCR: *v = c->hcr; break;
    case ICH_VTR:       /* 5 priority bits, 5 preemption bits, 16-bit IDs, A3V, nV4, TDS */
        *v = 4u << 29 | 4u << 26 | 1 << 21 | 1 << 20 | 1 << 19 | (GIC_NLRS - 1);
        break;
    case ICH_MISR: *v = maintenance_status(c); break;
    case ICH_EISR: *v = ended(c); break;
    case ICH_ELRSR: *v = empty(c); break;
    case ICH_VMCR: *v = c->vmcr; break;
    default:
        if (!list_register(c, key))
            return false;
        *v = *list_register(c, key);
    }
    return true;
}

bool gic_hyp_write(struct gic *gic, unsigned cpu, unsigned key, uint64_t v)
{
    struct gic_cpu *c = &gic->cpu[cpu];

    switch (key) {
    case ICH_AP0R0: c->vapr[0] = (uint32_t)v; break;
    case ICH_AP1R0: c->vapr[1] = (uint32_t)v; break;
    case ICH_HCR: c->hcr = (uint32_t)v & HCR_WRITABLE; break;
    case ICH_VMCR:
        c->vmcr = ((uint32_t)v & VMCR_WRITABLE) | VMCR_VFIQEN;
        set_bpr(c, false, get_bpr(c, false));
        set_bpr(c, true, get_bpr(c, true));
        break;
    default:
        if (!list_register(c, key))
            return false;
        *list_register(c, key) = v & ~(7ull << 48);
    }
    gicv_update(gic, cpu);
    return true;
}

bool gic_hyp_traps(const struct gic *gic, unsigned cpu, unsigned key)
{
    uint32_t hcr = gic->cpu[cpu].hcr;

    switch (key) {
    case ICC_DIR: return hcr & (HCR_TC | HCR_TDIR);
    case ICC_PMR: case ICC_CTLR: case ICC_RPR: case ICC_SGI1R: case ICC_ASGI1R: case ICC_SGI0R:
        return hcr & HCR_TC;
    case ICC_IAR0: case ICC_EOIR0: case ICC_HPPIR0: case ICC_BPR0: case ICC_AP0R0:
    case ICC_IGRPEN0:
        return hcr & HCR_TALL0;
    case ICC_IAR1: case ICC_EOIR1: case ICC_HPPIR1: case ICC_BPR1: case ICC_AP1R0:
    case ICC_IGRPEN1:
        return hcr & HCR_TALL1;
    }
    return false;
}

void gicv_reset(struct gic *gic, unsigned cpu)
{
    struct gic_cpu *c = &gic->cpu[cpu];

    c->hcr = 0;
    c->vmcr = VMCR_VFIQEN | 2u << 21 | 3u << 18;
    c->vapr[0] = c->vapr[1] = 0;
    for (unsigned i = 0; i < GIC_NLRS; i++)
        c->lr[i] = 0;
}
