/*
 * The power manager's statistics ("power dashboard"): for how long everything was in each of
 * its states. It writes them into shared memory ten times a second. Here everything is
 * switched on when the phone starts, and stays that way.
 *
 * And the meters of the power that each supply gives ("ODPM"), which show nothing here.
 */
#ifndef G6_STATISTICS_H
#define G6_STATISTICS_H

#include "mem/bus.h"

enum { STATISTICS_SECTIONS = 8, STATISTICS_SPACE = 0x4000 };

struct statistics {
    uint64_t (*now)(void *);            /* in milliseconds */
    void *clock;
    uint64_t sample;                    /* the number of the one that is in the memory */
    uint8_t memory[STATISTICS_SECTIONS][STATISTICS_SPACE];
};

/* Answer a request for the statistics, or for the meters. */
void statistics_message(const uint32_t in[3], uint32_t out[3]);
void statistics_meter_message(const uint32_t in[3], uint32_t out[3]);
/* The shared memory. */
struct device statistics_device(struct statistics *s);

#endif
