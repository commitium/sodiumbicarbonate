/* GICv3: distributor, redistributors and CPU interfaces, without LPIs. */
#ifndef G6_GIC_H
#define G6_GIC_H

#include <stdbool.h>
#include <stdint.h>

#include "mem/bus.h"

struct cpu;
struct machine;

#define GIC_MAX_CPUS 8
#define GIC_MAX_IRQS 992    /* 32 private to each core, then shared */

#define GICD_SIZE 0x10000
#define GICR_STRIDE 0x20000

struct gic_irq {
    bool enabled, latched, level, active, edge, group1;
    uint8_t priority;
    uint64_t route;         /* affinity, shared interrupts only */
};

struct gic_cpu {
    struct gic_irq irq[32];
    uint32_t waker;
    uint8_t pmr, bpr0, bpr1;
    bool grpen0, grpen1, eoimode;
    uint32_t apr0, apr1;    /* active priorities, one bit per level */
};

struct gic {
    struct machine *m;
    unsigned nirqs;
    uint32_t ctlr;
    struct gic_irq spi[GIC_MAX_IRQS];
    struct gic_cpu cpu[GIC_MAX_CPUS];
};

void gic_init(struct gic *gic, struct machine *m, unsigned nirqs);
struct device gic_dist_device(struct gic *gic, uint64_t base);
struct device gic_redist_device(struct gic *gic, uint64_t base, unsigned ncpus);

/* Drive an interrupt input. cpu only matters for private interrupts (id < 32). */
void gic_set_level(struct gic *gic, unsigned cpu, unsigned id, bool level);

/* Is something pending for a core, whatever its interface is set to? */
bool gic_wake_request(struct gic *gic, unsigned cpu);
/* Forget the state of a core's interface, as when it loses power. */
void gic_cpu_reset(struct gic *gic, unsigned cpu);

/* ICC_* system registers; false if the register does not exist. */
bool gic_cpu_read(struct cpu *cpu, unsigned key, uint64_t *v);
bool gic_cpu_write(struct cpu *cpu, unsigned key, uint64_t v);

#endif
