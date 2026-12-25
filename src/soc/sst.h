/*
 * Google's system timer ("SST"): a counter that never stops, and a timer that wakes the
 * cores when they are off and their own timers with them. From the Linux driver.
 */
#ifndef G6_SST_H
#define G6_SST_H

#include "mem/bus.h"
#include "soc/gia.h"

struct machine;

struct sst {
    struct machine *m;
    struct line line;
    uint32_t rate;                      /* ticks per second */
    uint32_t latch;                     /* the counter's upper half when the lower was read */
    uint32_t control, comparator;
    uint64_t start;                     /* the counter when the timer was 0 */
    bool fired;
};

struct device sst_device(struct sst *s, struct machine *m, uint64_t base, uint64_t size);
/* Raise the interrupt if it is time. Returns when to call this again; UINT64_MAX for never. */
uint64_t sst_update(struct sst *s);

#endif
