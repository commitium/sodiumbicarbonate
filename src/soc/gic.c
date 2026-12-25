#include "soc/gic.h"

#include <string.h>

#include "soc/gic_internal.h"
#include "soc/machine.h"

enum { CTLR_GRP0 = 1, CTLR_GRP1 = 2, CTLR_ARE = 1 << 4, CTLR_DS = 1 << 6 };

static struct gic_irq *irq_at(struct gic *gic, unsigned cpu, unsigned id)
{
    return id < 32 ? &gic->cpu[cpu].irq[id] : &gic->spi[id];
}

static bool is_secure(const struct gic_irq *i)
{
    return i->modifier && !i->group1;
}

static struct gic_interface *interface(struct gic *gic, unsigned cpu, bool secure)
{
    return &gic->cpu[cpu].worlds[secure];
}

static struct gic_interface *current(struct gic *gic, unsigned cpu)
{
    return interface(gic, cpu, gic->cpu[cpu].secure);
}

static bool pending(const struct gic_irq *i)
{
    return i->latched || (i->level && !i->edge);
}

static bool routed_here(const struct gic *gic, const struct gic_irq *i, unsigned cpu)
{
    if (i->route >> 31 & 1)             /* any core: always pick the first */
        return cpu == 0;
    return (i->route & 0xff00ffffffull) == (gic->m->cpus[cpu].mpidr & 0xff00ffffffull);
}

/* Keep track of the shared interrupts that best() has to look at. */
static void note(struct gic *gic, unsigned id)
{
    const struct gic_irq *i = &gic->spi[id];
    uint64_t bit = 1ull << id % 64;

    if (i->enabled && !i->active && pending(i))
        gic->candidates[id / 64] |= bit;
    else
        gic->candidates[id / 64] &= ~bit;
}

static void note_all(struct gic *gic)
{
    for (unsigned id = 32; id < gic->nirqs; id++)
        note(gic, id);
}

/*
 * The highest-priority pending interrupt of the enabled groups. The secure world only uses
 * one group, which is group 1 as far as the core's registers are concerned.
 */
static unsigned best(struct gic *gic, unsigned cpu, bool secure, bool *group1, unsigned *priority)
{
    unsigned id = SPURIOUS;

    *priority = 0x100;
    *group1 = false;
    for (unsigned n = 0; n < gic->nirqs; n++) {
        const struct gic_irq *i;

        if (n >= 32) {                  /* on to the next candidate */
            uint64_t word = gic->candidates[n / 64] >> n % 64;

            if (!word) {
                n |= 63;
                continue;
            }
            n += (unsigned)__builtin_ctzll(word);
        }
        i = irq_at(gic, cpu, n);
        if (!i->enabled || i->active || !pending(i) || i->priority >= *priority ||
            is_secure(i) != secure || (!secure && !(gic->ctlr & (i->group1 ? CTLR_GRP1 : CTLR_GRP0))) ||
            (n >= 32 && !routed_here(gic, i, cpu)))
            continue;
        *priority = i->priority;
        *group1 = i->group1 || secure;
        id = n;
    }
    return id;
}

/* The same, if it is in the given group and the core has that group enabled. */
static unsigned best_of_group(struct gic *gic, unsigned cpu, bool group1, unsigned *priority)
{
    const struct gic_interface *c = current(gic, cpu);
    bool found;
    unsigned id = best(gic, cpu, gic->cpu[cpu].secure, &found, priority);

    return found == group1 && (group1 ? c->grpen1 : c->grpen0) ? id : SPURIOUS;
}

static unsigned running_priority(const struct gic_interface *c)
{
    uint32_t apr = c->apr0 | c->apr1;

    return apr ? (unsigned)__builtin_ctz(apr) << 3 : 0xff;
}

static unsigned group_priority(const struct gic_interface *c, unsigned priority, bool group1)
{
    unsigned shift = group1 && !c->cbpr ? c->bpr1 : c->bpr0 + 1u;

    return priority >> shift << shift;
}

static bool can_signal(const struct gic_interface *c, unsigned priority, bool group1)
{
    unsigned running = running_priority(c);

    /* Both sides lose the subpriority bits of the new interrupt's group. */
    return priority < c->pmr &&
           (running == 0xff ||
            group_priority(c, priority, group1) < group_priority(c, running, group1));
}

/* Does this world have an interrupt for the core? *any: or would, if its interface let it. */
static bool signals(struct gic *gic, unsigned cpu, bool secure, bool *group1, bool *any)
{
    const struct gic_interface *c = interface(gic, cpu, secure);
    unsigned priority;

    if (best(gic, cpu, secure, group1, &priority) == SPURIOUS)
        return false;
    *any = true;
    return (*group1 ? c->grpen1 : c->grpen0) && can_signal(c, priority, *group1);
}

static void update_cpu(struct gic *gic, unsigned cpu)
{
    struct cpu *core = &gic->m->cpus[cpu];
    bool secure = gic->cpu[cpu].secure, any = false, group1, unused;
    bool own = signals(gic, cpu, secure, &group1, &any);
    bool other = signals(gic, cpu, !secure, &unused, &any);

    /* The secure world leaves with an FIQ, and the other one is not asked. */
    cpu_set_line(core, LINE_FIQ, (own && !group1) || (secure && other));
    cpu_set_line(core, LINE_IRQ, own && group1);
    cpu_set_line(core, LINE_SECURE, !secure && other);
    if (own || other || (core->powered_down && any))
        machine_wake(core);
}

static void update(struct gic *gic)
{
    for (unsigned i = 0; i < gic->m->ncpus; i++)
        update_cpu(gic, i);
}

void gic_set_level(struct gic *gic, unsigned cpu, unsigned id, bool level)
{
    struct gic_irq *i = irq_at(gic, cpu, id);

    if (i->level == level)              /* private ones only change on their core's account */
        return;
    machine_lock(gic->m);
    i->level = level;
    if (level && i->edge)
        i->latched = true;
    if (id < 32) {
        update_cpu(gic, cpu);
    } else {
        note(gic, id);
        update(gic);
    }
    machine_unlock(gic->m);
}

/* May whoever is accessing the registers see this interrupt? */
static bool visible(const struct gic *gic, const struct gic_irq *i)
{
    return gic->m->bus.secure || !is_secure(i);
}

/* One-bit-per-interrupt registers, selected by offset / 0x80. */
static uint32_t read_bits(struct gic *gic, unsigned cpu, unsigned kind, unsigned first)
{
    uint32_t v = 0;

    for (unsigned k = 0; k < 32; k++) {
        const struct gic_irq *i = irq_at(gic, cpu, first + k);
        bool b;

        if (!visible(gic, i))
            continue;
        switch (kind) {
        case 1: b = i->group1; break;
        case 2: case 3: b = i->enabled; break;
        case 4: case 5: b = pending(i); break;
        default: b = i->active;
        }
        v |= (uint32_t)b << k;
    }
    return v;
}

static void write_bits(struct gic *gic, unsigned cpu, unsigned kind, unsigned first, uint32_t v)
{
    for (unsigned k = 0; k < 32; k++) {
        struct gic_irq *i = irq_at(gic, cpu, first + k);
        bool b = v >> k & 1;

        if (!visible(gic, i))
            continue;
        if (kind == 1)
            i->group1 = b;
        if (!b)
            continue;
        switch (kind) {
        case 2: i->enabled = true; break;
        case 3: i->enabled = false; break;
        case 4: i->latched = true; break;
        case 5: i->latched = false; break;
        case 6: i->active = true; break;
        case 7: i->active = false; break;
        }
    }
}

/* Registers common to the distributor and the SGI/PPI frame. */
static bool irq_registers(struct gic *gic, unsigned cpu, bool private, uint64_t off,
                          unsigned size, bool write, uint64_t *v)
{
    unsigned first;

    if (off >= 0x080 && off < 0x400) {
        first = (unsigned)(off & 0x7c) * 8;
        if (size != 4)
            return false;
        if (first >= (private ? 32 : gic->nirqs) || (!private && first < 32)) {
            if (!write)
                *v = 0;
        } else if (write) {
            write_bits(gic, cpu, (unsigned)(off >> 7), first, (uint32_t)*v);
        } else {
            *v = read_bits(gic, cpu, (unsigned)(off >> 7), first);
        }
        return true;
    }
    if (off >= 0x400 && off < 0x800) {          /* priorities, byte accessible */
        if (!write)
            *v = 0;
        for (unsigned k = 0; k < size; k++) {
            unsigned id = (unsigned)(off - 0x400) + k;

            if (id >= (private ? 32 : gic->nirqs) || (!private && id < 32) ||
                !visible(gic, irq_at(gic, cpu, id)))
                continue;
            if (write)
                irq_at(gic, cpu, id)->priority = (uint8_t)(*v >> (8 * k)) & PRIORITY_MASK;
            else
                *v |= (uint64_t)irq_at(gic, cpu, id)->priority << (8 * k);
        }
        return true;
    }
    if (off >= 0xc00 && off < 0xd00) {          /* configuration: two bits each */
        first = (unsigned)(off - 0xc00) * 4;
        if (!write)
            *v = 0;
        for (unsigned k = 0; k < 16; k++) {
            unsigned id = first + k;

            if (id >= (private ? 32 : gic->nirqs) || (!private && id < 32) ||
                !visible(gic, irq_at(gic, cpu, id)))
                continue;
            if (!write)
                *v |= (uint64_t)irq_at(gic, cpu, id)->edge << (2 * k + 1);
            else if (id >= 16)
                irq_at(gic, cpu, id)->edge = *v >> (2 * k + 1) & 1;
        }
        return true;
    }
    if (off >= 0xd00 && off < 0xd80) {          /* group modifier: only for the secure world */
        first = (unsigned)(off - 0xd00) * 8;
        if (!write)
            *v = 0;
        for (unsigned k = 0; k < 32 && gic->m->bus.secure; k++) {
            if (first + k >= (private ? 32 : gic->nirqs) || (!private && first + k < 32))
                continue;
            if (write)
                irq_at(gic, cpu, first + k)->modifier = *v >> k & 1;
            else
                *v |= (uint64_t)irq_at(gic, cpu, first + k)->modifier << k;
        }
        return true;
    }
    return false;
}

static bool dist_access(struct gic *gic, uint64_t off, unsigned size, bool write, uint64_t *v)
{
    if (off >= 0x6100 && off < 0x6000 + 8 * gic->nirqs) {    /* routing */
        struct gic_irq *i = &gic->spi[(off - 0x6000) / 8];
        unsigned shift = (off & 4) * 8;

        if (size == 8) {
            if (write)
                i->route = *v;
            else
                *v = i->route;
        } else if (write) {
            i->route = (i->route & ~(0xffffffffull << shift)) | *v << shift;
        } else {
            *v = (uint32_t)(i->route >> shift);
        }
        return true;
    }
    if (irq_registers(gic, 0, false, off, size, write, v))
        return true;
    if (write) {
        if (off == 0 && !gic->m->bus.secure)
            gic->ctlr = (*v & (CTLR_GRP0 | CTLR_GRP1)) | CTLR_ARE | CTLR_DS;
        return true;
    }
    switch (off) {
    case 0x0000: *v = gic->m->bus.secure ? 0x37 : gic->ctlr; break;     /* all groups on */
    case 0x0004:                    /* TYPER: No1N, A3V, 10-bit INTIDs, line count */
        *v = 1 << 25 | 1 << 24 | 9 << 19 | (gic->nirqs / 32 - 1);
        break;
    case 0x0008: *v = 0x43b; break; /* IIDR: Arm */
    case 0xffe8: *v = 0x3b; break;  /* PIDR2: GICv3 */
    default: *v = 0;                /* reserved registers read as zero */
    }
    return true;
}

static bool redist_access(struct gic *gic, uint64_t off, unsigned size, bool write, uint64_t *v)
{
    unsigned cpu = (unsigned)(off / GICR_STRIDE);
    struct gic_cpu *c = &gic->cpu[cpu];
    uint64_t typer;

    off %= GICR_STRIDE;
    if (off >= 0x10000) {
        if (irq_registers(gic, cpu, true, off - 0x10000, size, write, v))
            return true;
        if (!write)
            *v = 0;
        return true;
    }
    if (write) {
        if (off == 0x14)            /* WAKER: ChildrenAsleep follows ProcessorSleep */
            c->waker = (uint32_t)(*v & 2) * 3;
        return true;
    }
    switch (off) {
    case 0x0004: *v = 0x43b; break;
    case 0x0008: case 0x000c: {
        uint64_t aff = gic->m->cpus[cpu].mpidr;

        aff = (aff & 0xffffff) | (aff >> 32 & 0xff) << 24;
        typer = aff << 32 | (uint64_t)cpu << 8 | (uint64_t)(cpu + 1 == gic->m->ncpus) << 4;
        *v = size == 8 ? typer : (uint32_t)(typer >> (off & 4) * 8);
        break;
    }
    case 0x0014: *v = c->waker; break;
    case 0xffe8: *v = 0x3b; break;
    default: *v = 0;
    }
    return true;
}

static bool dist_read(void *opaque, uint64_t off, unsigned size, uint64_t *v)
{
    return dist_access(opaque, off, size, false, v);
}

static bool dist_write(void *opaque, uint64_t off, unsigned size, uint64_t v)
{
    bool ok = dist_access(opaque, off, size, true, &v);

    note_all(opaque);
    update(opaque);
    return ok;
}

static bool redist_read(void *opaque, uint64_t off, unsigned size, uint64_t *v)
{
    return redist_access(opaque, off, size, false, v);
}

static bool redist_write(void *opaque, uint64_t off, unsigned size, uint64_t v)
{
    bool ok = redist_access(opaque, off, size, true, &v);

    update(opaque);
    return ok;
}

bool gic_wake_request(struct gic *gic, unsigned cpu)
{
    unsigned priority;
    bool group1;

    return best(gic, cpu, false, &group1, &priority) != SPURIOUS ||
           best(gic, cpu, true, &group1, &priority) != SPURIOUS;
}

void gic_set_world(struct gic *gic, unsigned cpu, bool secure)
{
    gic->cpu[cpu].secure = secure;
    update_cpu(gic, cpu);
}

void gic_cpu_reset(struct gic *gic, unsigned cpu)
{
    gic->cpu[cpu].secure = false;
    for (unsigned i = 0; i < 2; i++)
        gic->cpu[cpu].worlds[i] = (struct gic_interface){ .bpr0 = 2, .bpr1 = 3 };
    gicv_reset(gic, cpu);
    gicv_update(gic, cpu);
    update_cpu(gic, cpu);
}

void gic_init(struct gic *gic, struct machine *m, unsigned nirqs)
{
    memset(gic, 0, sizeof(*gic));
    gic->m = m;
    gic->nirqs = nirqs;
    gic->ctlr = CTLR_ARE | CTLR_DS;
    for (unsigned i = 0; i < GIC_MAX_CPUS; i++) {
        gic->cpu[i].waker = 6;
        for (unsigned w = 0; w < 2; w++)
            gic->cpu[i].worlds[w] = (struct gic_interface){ .bpr0 = 2, .bpr1 = 3 };
        gicv_reset(gic, i);
        for (unsigned n = 0; n < 16; n++)
            gic->cpu[i].irq[n].edge = true;     /* SGIs */
    }
}

struct device gic_dist_device(struct gic *gic, uint64_t base)
{
    return (struct device){
        .name = "gicd", .base = base, .size = GICD_SIZE, .opaque = gic,
        .read = dist_read, .write = dist_write,
    };
}

struct device gic_redist_device(struct gic *gic, uint64_t base, unsigned ncpus)
{
    return (struct device){
        .name = "gicr", .base = base, .size = (uint64_t)GICR_STRIDE * ncpus, .opaque = gic,
        .read = redist_read, .write = redist_write,
    };
}

static uint64_t acknowledge(struct gic *gic, unsigned cpu, bool group1)
{
    struct gic_interface *c = current(gic, cpu);
    unsigned priority, id = best_of_group(gic, cpu, group1, &priority);
    struct gic_irq *i;

    if (id == SPURIOUS || !can_signal(c, priority, group1))
        return SPURIOUS;
    i = irq_at(gic, cpu, id);
    i->active = true;
    i->latched = false;
    if (id >= 32)
        note(gic, id);
    *(group1 ? &c->apr1 : &c->apr0) |= 1u << (group_priority(c, priority, group1) >> 3);
    update(gic);
    return id;
}

static void deactivate(struct gic *gic, unsigned cpu, unsigned id)
{
    if (id < gic->nirqs)
        irq_at(gic, cpu, id)->active = false;
    if (id >= 32 && id < gic->nirqs)
        note(gic, id);
}

void gic_deactivate(struct gic *gic, unsigned cpu, unsigned id)
{
    deactivate(gic, cpu, id);
    update(gic);
}

static void end_of_interrupt(struct gic *gic, unsigned cpu, unsigned id, bool group1)
{
    struct gic_interface *c = current(gic, cpu);
    uint32_t *apr = group1 ? &c->apr1 : &c->apr0;

    /* It must be the group of the running interrupt; otherwise this is ignored. */
    if (id >= gic->nirqs || !(*apr & (1u << running_priority(c) / 8 % 32)))
        return;
    *apr &= *apr - 1;                   /* drop the highest active priority */
    if (!c->eoimode)
        deactivate(gic, cpu, id);
    update(gic);
}

/* ICC_SGI1R, ICC_ASGI1R and ICC_SGI0R: only to interrupts of the group and world that they are for. */
static void send_sgi(struct gic *gic, unsigned from, uint64_t v, bool secure, bool group1)
{
    unsigned id = v >> 24 & 15;
    uint64_t aff = (v >> 16 & 0xff) << 8 | (v >> 32 & 0xff) << 16 | (v >> 48 & 0xff) << 32;

    for (unsigned i = 0; i < gic->m->ncpus; i++) {
        uint64_t mpidr = gic->m->cpus[i].mpidr & 0xff00ffffffull;
        struct gic_irq *irq = &gic->cpu[i].irq[id];

        if (v >> 40 & 1) {              /* all but self */
            if (i == from)
                continue;
        } else if ((mpidr & ~0xffull) != aff || (mpidr & 0xff) > 15 ||
                   !(v >> (mpidr & 0xff) & 1)) {
            continue;
        }
        if (is_secure(irq) == secure && irq->group1 == (group1 && !secure))
            irq->latched = true;
    }
    update(gic);
}

/* Does this ICC_* register belong to the virtual interface at the moment? */
static bool is_virtual(const struct cpu *cpu, unsigned key)
{
    bool fiq = cpu->hcr >> 3 & 1, irq = cpu->hcr >> 4 & 1;      /* FMO, IMO */

    if (cpu->el != 1 || cpu->m->start_el < 2)
        return false;
    switch (key) {
    case ICC_PMR: case ICC_CTLR: case ICC_DIR: case ICC_RPR:
        return fiq || irq;
    case ICC_IAR0: case ICC_EOIR0: case ICC_HPPIR0: case ICC_BPR0: case ICC_AP0R0:
    case ICC_IGRPEN0:
        return fiq;
    case ICC_IAR1: case ICC_EOIR1: case ICC_HPPIR1: case ICC_BPR1: case ICC_AP1R0:
    case ICC_IGRPEN1:
        return irq;
    }
    return false;
}

static bool cpu_read(struct cpu *cpu, unsigned key, uint64_t *v)
{
    struct gic *gic = &cpu->m->gic;
    unsigned self = cpu->index, priority;
    const struct gic_interface *c = current(gic, self);

    if (is_virtual(cpu, key)) {
        gicv_read(gic, self, key, v);
        return true;
    }
    switch (key) {
    case ICC_PMR: *v = c->pmr; break;
    case ICC_IAR0: *v = acknowledge(gic, self, false); break;
    case ICC_IAR1: *v = acknowledge(gic, self, true); break;
    case ICC_HPPIR0: *v = best_of_group(gic, self, false, &priority); break;
    case ICC_HPPIR1: *v = best_of_group(gic, self, true, &priority); break;
    case ICC_BPR0: *v = c->bpr0; break;
    case ICC_BPR1:
        *v = !c->cbpr ? c->bpr1 : c->bpr0 == 7 ? 7 : c->bpr0 + 1u;
        break;
    case ICC_AP0R0: *v = c->apr0; break;
    case ICC_AP1R0: *v = c->apr1; break;
    case ICC_RPR: *v = running_priority(c); break;
    case ICC_CTLR:
        *v = 1 << 15 | 4 << 8 | (uint64_t)c->eoimode << 1 | c->cbpr;
        break;
    case ICC_CTLR_EL3:              /* the same setting for every level */
        *v = 1 << 15 | 4 << 8 | (c->eoimode ? 0x1c : 0) | (c->cbpr ? 3 : 0);
        break;
    case ICC_SRE: case ICC_SRE_EL3: *v = 7; break;
    case ICC_SRE_EL2: *v = 0xf; break;
    case ICC_IGRPEN0: *v = c->grpen0; break;
    case ICC_IGRPEN1: *v = c->grpen1; break;
    case ICC_IGRPEN1_EL3: *v = c->grpen1 ? 3 : 0; break;
    default: return cpu->m->start_el >= 2 && gic_hyp_read(gic, self, key, v);
    }
    return true;
}

static bool cpu_write(struct cpu *cpu, unsigned key, uint64_t v)
{
    struct gic *gic = &cpu->m->gic;
    unsigned self = cpu->index;
    struct gic_interface *c = current(gic, self);

    if (is_virtual(cpu, key)) {
        gicv_write(gic, self, key, v);
        return true;
    }
    switch (key) {
    case ICC_PMR: c->pmr = v & PRIORITY_MASK; break;
    case ICC_EOIR0: end_of_interrupt(gic, self, v & 0xffffff, false); return true;
    case ICC_EOIR1: end_of_interrupt(gic, self, v & 0xffffff, true); return true;
    case ICC_DIR:
        if (c->eoimode)
            deactivate(gic, self, v & 0xffffff);
        break;
    case ICC_SGI1R: send_sgi(gic, self, v, cpu->secure, true); return true;
    case ICC_ASGI1R:                    /* for the other world */
        if (cpu->secure)
            send_sgi(gic, self, v, false, true);
        return true;
    case ICC_SGI0R: send_sgi(gic, self, v, false, false); return true;
    case ICC_BPR0: c->bpr0 = (v & 7) < 2 ? 2 : v & 7; break;
    case ICC_BPR1:
        if (!c->cbpr)
            c->bpr1 = (v & 7) < 3 ? 3 : v & 7;
        break;
    case ICC_AP0R0: c->apr0 = (uint32_t)v; break;
    case ICC_AP1R0: c->apr1 = (uint32_t)v; break;
    case ICC_CTLR:
        c->eoimode = v >> 1 & 1;
        c->cbpr = v & 1;
        break;
    case ICC_CTLR_EL3:
        c->eoimode = v >> 4 & 1;
        c->cbpr = v >> 1 & 1;
        break;
    case ICC_SRE: case ICC_SRE_EL3: case ICC_SRE_EL2: break;
    case ICC_IGRPEN0: c->grpen0 = v & 1; break;
    case ICC_IGRPEN1: c->grpen1 = v & 1; break;
    case ICC_IGRPEN1_EL3: c->grpen1 = v & 1; break;
    default: return cpu->m->start_el >= 2 && gic_hyp_write(gic, self, key, v);
    }
    update_cpu(gic, self);
    return true;
}

bool gic_cpu_read(struct cpu *cpu, unsigned key, uint64_t *v)
{
    bool ok;

    machine_lock(cpu->m);
    ok = cpu_read(cpu, key, v);
    machine_unlock(cpu->m);
    return ok;
}

bool gic_cpu_write(struct cpu *cpu, unsigned key, uint64_t v)
{
    bool ok;

    machine_lock(cpu->m);
    ok = cpu_write(cpu, key, v);
    machine_unlock(cpu->m);
    return ok;
}
