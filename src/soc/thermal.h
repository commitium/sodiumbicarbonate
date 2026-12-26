/*
 * What the power manager says about temperatures: those that the chip measures itself, in
 * "zones", those of the thermistors around it, what each zone's part uses at each of its
 * levels, and tables in shared memory. Nothing gets warm here, so nothing is ever slowed
 * down, and the thresholds that are set make no difference.
 */
#ifndef G6_THERMAL_H
#define G6_THERMAL_H

#include "mem/bus.h"
#include "tree.h"

/* Answer a request. */
void thermal_message(const struct tree *t, const uint32_t in[3], uint32_t out[3]);
/* The shared memory. */
struct device thermal_tables(void);

#endif
