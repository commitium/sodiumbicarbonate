/* Shared by the physical (gic.c) and virtual (gicv.c) CPU interfaces. */
#ifndef G6_GIC_INTERNAL_H
#define G6_GIC_INTERNAL_H

#include "soc/gic.h"

#define SR(op0, op1, crn, crm, op2) \
    ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

#define SPURIOUS 1023
#define PRIORITY_MASK 0xf8      /* 32 priority levels */

enum {
    ICC_PMR = SR(3, 0, 4, 6, 0),
    ICC_IAR0 = SR(3, 0, 12, 8, 0), ICC_EOIR0 = SR(3, 0, 12, 8, 1),
    ICC_HPPIR0 = SR(3, 0, 12, 8, 2), ICC_BPR0 = SR(3, 0, 12, 8, 3),
    ICC_AP0R0 = SR(3, 0, 12, 8, 4), ICC_AP1R0 = SR(3, 0, 12, 9, 0),
    ICC_DIR = SR(3, 0, 12, 11, 1), ICC_RPR = SR(3, 0, 12, 11, 3),
    ICC_SGI1R = SR(3, 0, 12, 11, 5), ICC_ASGI1R = SR(3, 0, 12, 11, 6),
    ICC_SGI0R = SR(3, 0, 12, 11, 7),
    ICC_IAR1 = SR(3, 0, 12, 12, 0), ICC_EOIR1 = SR(3, 0, 12, 12, 1),
    ICC_HPPIR1 = SR(3, 0, 12, 12, 2), ICC_BPR1 = SR(3, 0, 12, 12, 3),
    ICC_CTLR = SR(3, 0, 12, 12, 4), ICC_SRE = SR(3, 0, 12, 12, 5),
    ICC_IGRPEN0 = SR(3, 0, 12, 12, 6), ICC_IGRPEN1 = SR(3, 0, 12, 12, 7),

    ICC_SRE_EL2 = SR(3, 4, 12, 9, 5), ICC_CTLR_EL3 = SR(3, 6, 12, 12, 4),
    ICC_SRE_EL3 = SR(3, 6, 12, 12, 5), ICC_IGRPEN1_EL3 = SR(3, 6, 12, 12, 7),

    ICH_AP0R0 = SR(3, 4, 12, 8, 0), ICH_AP1R0 = SR(3, 4, 12, 9, 0),
    ICH_HCR = SR(3, 4, 12, 11, 0), ICH_VTR = SR(3, 4, 12, 11, 1),
    ICH_MISR = SR(3, 4, 12, 11, 2), ICH_EISR = SR(3, 4, 12, 11, 3),
    ICH_ELRSR = SR(3, 4, 12, 11, 5), ICH_VMCR = SR(3, 4, 12, 11, 7),
    ICH_LR0 = SR(3, 4, 12, 12, 0),
};

void gic_deactivate(struct gic *gic, unsigned cpu, unsigned id);

/* The virtual interface. Update recomputes virtual and maintenance interrupts. */
void gicv_update(struct gic *gic, unsigned cpu);
void gicv_reset(struct gic *gic, unsigned cpu);
void gicv_read(struct gic *gic, unsigned cpu, unsigned key, uint64_t *v);
void gicv_write(struct gic *gic, unsigned cpu, unsigned key, uint64_t v);
bool gic_hyp_read(struct gic *gic, unsigned cpu, unsigned key, uint64_t *v);
bool gic_hyp_write(struct gic *gic, unsigned cpu, unsigned key, uint64_t v);

#endif
