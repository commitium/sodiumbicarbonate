/*
 * The hardware of a Pixel 11 around the cores, for running a system made for the phone
 * as it is. What there is, where, and how it is connected comes from the device tree.
 */
#ifndef G6_PHONE_H
#define G6_PHONE_H

#include "mem/bus.h"
#include "soc/cpm.h"
#include "soc/gsa.h"
#include "soc/smmu.h"
#include "soc/spmi.h"
#include "tree.h"

struct machine;

struct phone {
    struct machine *m;
    struct tree tree;
    struct gia **aggregators;           /* by node of the tree; NULL for others */
    struct mailbox **mailboxes;
    struct smmu **smmus;
    struct cpm cpm;
    struct gsa gsa;
    void **memory;                      /* what the devices are in */
    unsigned nmemory;
};

/* False, with a message, if something is wrong. */
bool phone_init(struct phone *p, struct machine *m, const uint8_t *tree, size_t length);
void phone_free(struct phone *p);
/* A firmware call that only the phone has. False if it is not one. */
bool phone_call(struct phone *p, uint32_t function, uint64_t x[4]);

#endif
