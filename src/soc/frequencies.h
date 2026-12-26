/*
 * What the power manager knows of the frequencies ("performance levels") of the phone's
 * parts: tables that are asked for by message, folders that describe the parts, and two
 * kinds of registers. In some a part's level is set. In others the parts vote for how
 * much memory bandwidth they need. Nothing here gets faster or slower by any of it.
 */
#ifndef G6_FREQUENCIES_H
#define G6_FREQUENCIES_H

#include "mem/bus.h"
#include "tree.h"

struct cpm;

enum { FREQUENCY_PARTS = 38 };

struct frequencies {
    uint32_t setting[FREQUENCY_PARTS], level[FREQUENCY_PARTS];
    uint32_t cores[8];                  /* the levels of the cores and what connects them */
    uint32_t votes[0x1800 / 4];
};

/* Answer a request for the tables. */
void frequencies_message(const uint32_t in[3], uint32_t out[3]);
/* How many levels a part has, 0 if it is unknown, and the frequency of one of them. */
unsigned frequencies_of(const char *part, unsigned level, unsigned *mhz);
/* The number of a part; 0 (which is the GPU's, too) if it has no levels. */
unsigned frequencies_number(const char *part);
/* Make the folders. The votes' registers are where the tree has them. */
void frequencies_files(struct cpm *c, const struct tree *t);
struct device frequencies_levels(struct frequencies *f);
struct device frequencies_cores(struct frequencies *f);
/* False if the tree has none. */
bool frequencies_votes(struct frequencies *f, const struct tree *t, struct device *d);

#endif
