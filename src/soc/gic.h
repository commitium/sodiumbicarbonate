/*
 * GICv3: distributor, redistributors and CPU interfaces, without LPIs.
 *
 * There is a secure state only for phones: see trusty.h. An interrupt is the secure world's
 * if that says so, and otherwise it all looks as if there were no other state.
 */
#ifndef G6_GIC_H
#define G6_GIC_H

#include <stdbool.h>
#include <stdint.h>

#include "mem/bus.h"

struct cpu;
struct machine;

#define GIC_MAX_CPUS 8
#define GIC_MAX_IRQS 992    /* 32 private to each core, then shared */

#define GIC_NLRS 4          /* list registers for virtual interrupts */

#define GICD_SIZE 0x10000
#define GICR_STRIDE 0x20000

struct gic_irq {
    bool enabled, latched, level, active, edge, group1;
    bool modifier;          /* with group1 clear: the secure world's */
    uint8_t priority;
    uint64_t route;         /* affinity, shared interrupts only */
};

/* What each world has of its own in a core's interface. */
struct gic_interface {
    uint8_t pmr, bpr0, bpr1;
    bool grpen0, grpen1, eoimode, cbpr;
    uint32_t apr0, apr1;    /* active priorities, one bit per level */
};

struct gic_cpu {
    struct gic_irq irq[32];
    uint32_t waker;
    bool secure;                    /* the world that the core is in */
    struct gic_interface worlds[2]; /* by that */
    /* For virtual machines: ICH_HCR_EL2, ICH_VMCR_EL2, ICH_APnR0_EL2, ICH_LRn_EL2. */
    uint32_t hcr, vmcr, vapr[2];
    uint64_t lr[GIC_NLRS];
};

struct gic {
    struct machine *m;
    unsigned nirqs;
    uint32_t ctlr;
    struct gic_irq spi[GIC_MAX_IRQS];
    uint64_t candidates[(GIC_MAX_IRQS + 63) / 64];  /* shared ones: enabled, pending, not active */
    struct gic_cpu cpu[GIC_MAX_CPUS];
};

void gic_init(struct gic *gic, struct machine *m, unsigned nirqs);
struct device gic_dist_device(struct gic *gic, uint64_t base);
struct device gic_redist_device(struct gic *gic, uint64_t base, unsigned ncpus);

/* Drive an interrupt input. cpu only matters for private interrupts (id < 32). */
void gic_set_level(struct gic *gic, unsigned cpu, unsigned id, bool level);

/* Is something pending for a core, whatever its interface is set to? */
bool gic_wake_request(struct gic *gic, unsigned cpu);
/* The core is now in this world. */
void gic_set_world(struct gic *gic, unsigned cpu, bool secure);
/* Forget the state of a core's interface, as when it loses power. */
void gic_cpu_reset(struct gic *gic, unsigned cpu);

/* ICC_* system registers; false if the register does not exist. */
bool gic_cpu_read(struct cpu *cpu, unsigned key, uint64_t *v);
bool gic_cpu_write(struct cpu *cpu, unsigned key, uint64_t v);

/* Does ICH_HCR_EL2 make an access to this register at EL1 trap to EL2? */
bool gic_hyp_traps(const struct gic *gic, unsigned cpu, unsigned key);

#endif
