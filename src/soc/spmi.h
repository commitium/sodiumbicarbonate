/*
 * The SPMI bus controller (SmartDV's) that the battery, charger and USB chips are on.
 * Those are only memory here: registers keep what is written to them.
 */
#ifndef G6_SPMI_H
#define G6_SPMI_H

#include "mem/bus.h"

#define SPMI_SIZE 0x100
#define SPMI_TARGETS 16

struct spmi {
    uint32_t registers[SPMI_SIZE / 4];
    uint8_t *targets[SPMI_TARGETS];     /* 64K of registers each; NULL if there is no such chip */
};

struct device spmi_device(struct spmi *s, uint64_t base);
/* Put a chip on the bus, whose registers are all 0. */
void spmi_attach(struct spmi *s, unsigned target, uint8_t registers[0x10000]);

#endif
