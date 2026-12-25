/*
 * Google's interrupt aggregators ("GIA"): up to 32 inputs, and one output to the
 * interrupt controller or to another aggregator. From the Linux driver.
 */
#ifndef G6_GIA_H
#define G6_GIA_H

#include "mem/bus.h"
#include "soc/gic.h"

struct gia;

/* An input of the interrupt controller or of an aggregator, or nothing at all. */
struct line {
    struct gic *gic;
    struct gia *gia;
    unsigned number;
};

struct gia {
    bool pulse;                 /* remembers short signals; otherwise it follows its inputs */
    uint32_t input, status, overflow, enable, mask, trigger;
    bool raised;
    struct line output;
};

/* Needs the machine's lock, like all that raises interrupts. */
void line_set(const struct line *line, bool level);
void line_pulse(const struct line *line);

struct device gia_device(struct gia *g, bool pulse, uint64_t base);

#endif
