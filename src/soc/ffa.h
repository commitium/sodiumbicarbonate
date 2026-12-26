/*
 * Sharing memory between the worlds: the part of Arm's Firmware Framework for A-profile
 * (DEN0077A, version 1.0) for that, as the monitor does it. The normal world describes memory
 * and gets a handle for it, which the secure one uses to get the description.
 */
#ifndef G6_FFA_H
#define G6_FFA_H

#include "mem/bus.h"

/* What the secure world is known by, as in calls. */
extern const uint32_t trusty_uuid[4];

struct ffa {
    struct ffa_client {
        uint8_t *tx, *rx;           /* buffers for descriptions: what the client writes and reads */
        uint32_t size;
        bool wants_security;        /* to be told whether memory is not secure */
    } clients[2];                   /* the normal world and the secure one */
    struct ffa_object *objects;
    uint64_t next_handle;
};

/* Handle a call, with its arguments and results in x[0] to x[7]. False if it is not one of these. */
bool ffa_call(struct ffa *f, struct bus *bus, bool secure, uint64_t x[8]);
/* Memory that the emulator shares with the secure world, as if the normal one did. 0 without memory for it. */
uint64_t ffa_offer(struct ffa *f, uint64_t address, uint32_t pages);
void ffa_withdraw(struct ffa *f, uint64_t handle);
void ffa_free(struct ffa *f);

#endif
