/*
 * The phone's Titan chip ("GSC", with "Nugget OS"), a small computer of its own for secrets:
 * what checks the lock screen's PIN ("Weaver"), what the bootloader has to remember, and
 * "StrongBox" keys. This answers messages like its firmware. The messages are protocol buffers
 * from Android's sources (external/nos/host/generic).
 */
#ifndef G6_TITAN_H
#define G6_TITAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TITAN_DATA 4096                 /* at most, in a message */
#define TITAN_SLOTS 64
#define TITAN_APPS 8

struct titan {
    /* What it keeps without power. */
    struct titan_memory {
        char magic[8];
        uint32_t has_shared, reserved;
        uint8_t shared[32];             /* the secret that it has in common with KeyMint in Trusty */
        uint8_t secret[32];             /* its own; a new one after a factory reset */
        uint64_t versions[8];           /* of the system, against old ones */
        uint8_t locks[4];
        uint32_t reserved2;
        struct titan_slot {
            uint8_t key[16], value[16];
            uint32_t failures, reserved;
        } slots[TITAN_SLOTS];
    } memory;
    int file;                           /* where that is; 0 if nowhere */
    bool verbose;
    uint64_t (*now)(void *);            /* in milliseconds */
    void *clock;
    uint64_t wait_until[TITAN_SLOTS];

    uint8_t nonce[32], hmac_key[32];
    uint8_t boot_hash[32];              /* what the bootloader says about the system */

    /* The parts of messages. */
    struct titan_app {
        uint32_t status;
        uint32_t in_length, out_length, out_read;
        uint8_t in[TITAN_DATA], out[TITAN_DATA];
    } apps[TITAN_APPS];
};

/* The file is made if there is none. */
bool titan_init(struct titan *t, const char *file);
void titan_free(struct titan *t);
/* Call an app in one go. Returns its status; *length is the space for the answer, and then its length. */
uint32_t titan_call(struct titan *t, unsigned app, unsigned parameter, const uint8_t *in, uint32_t in_length,
                    uint8_t *out, uint32_t *length);
/* One transfer of the protocol for that on a bus. The command says whether data is read or written. */
bool titan_transfer(struct titan *t, uint32_t command, uint8_t *data, uint32_t length);
#define TITAN_READ (1u << 31)

#endif
