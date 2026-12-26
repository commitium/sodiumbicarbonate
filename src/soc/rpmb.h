/*
 * The replay protected memory of the storage (JESD220, "RPMB"): only who knows its key can
 * write to it, and can tell whether what is read is the latest. The key can be set once.
 */
#ifndef G6_RPMB_H
#define G6_RPMB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RPMB_BLOCKS 0x10000             /* of 256 bytes */
#define RPMB_FRAMES 64                  /* at a time */

struct rpmb_frame {                     /* numbers are big-endian */
    uint8_t unused[196], mac[32], data[256], nonce[16];
    uint32_t counter;
    uint16_t address, count, result, type;
};

struct rpmb {
    int file;                           /* the start of it is "state", then the blocks; 0 if there is none */
    struct rpmb_state {
        char magic[8];
        uint8_t key[32];
        uint32_t has_key, counter;
        uint8_t unused[464];
    } state;
    struct rpmb_frame request;          /* the last one, */
    uint16_t result;                    /* and how it went */
};

/* False if there is no such file and none can be made, or it is something else. */
bool rpmb_open(struct rpmb *r, const char *file);
void rpmb_close(struct rpmb *r);
/* Frames that are sent to it. False if they make no sense. */
bool rpmb_send(struct rpmb *r, const struct rpmb_frame *frames, size_t count);
/* The answer. */
bool rpmb_receive(struct rpmb *r, struct rpmb_frame *frames, size_t count);

#endif
