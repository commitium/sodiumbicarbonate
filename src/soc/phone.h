/*
 * The hardware of a Pixel 11 around the cores, for running a system made for the phone
 * as it is. What there is, where, and how it is connected comes from the device tree.
 */
#ifndef G6_PHONE_H
#define G6_PHONE_H

#include "mem/bus.h"
#include "soc/cpm.h"
#include "soc/frequencies.h"
#include "soc/gsa.h"
#include "soc/smmu.h"
#include "soc/spmi.h"
#include "soc/sst.h"
#include "soc/statistics.h"
#include "soc/thermal.h"
#include "soc/trusty.h"
#include "soc/ufs.h"
#include "tree.h"

struct machine;

/* Where the phone's memory is: this much from the board's ram_base, and the rest from here. */
#define PHONE_LOW_RAM (2ull << 30)
#define PHONE_HIGH_RAM 0x880000000ull

struct phone {
    struct machine *m;
    struct tree tree;
    struct gia **aggregators;           /* by node of the tree; NULL for others */
    struct mailbox **mailboxes;
    struct smmu **smmus;
    struct cpm cpm;
    struct gsa gsa;
    struct sst sst;
    struct frequencies frequencies;
    struct ufs ufs;
    struct titan titan;
    struct statistics statistics;
    struct trusty trusty;
    unsigned ufs_power;                 /* the power manager's file for it */
    void **memory;                      /* what the devices are in */
    unsigned nmemory;
};

/* False, with a message, if something is wrong. */
bool phone_init(struct phone *p, struct machine *m, const uint8_t *tree, size_t length);
void phone_free(struct phone *p);
/* Let time pass for the devices. Returns when to call this again; UINT64_MAX for never. */
uint64_t phone_tick(struct phone *p);
/* A firmware call that only the phone has. False if it is not one. */
bool phone_call(struct phone *p, uint32_t function, uint64_t x[4]);

#endif
