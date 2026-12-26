/*
 * What the phone's bootloader does with Trusty before it starts Linux: it tells the keeper of
 * the keys which system this is and whether it was verified, which keys are then bound to.
 * It is a client in the normal world, whose calls the monitor makes in its name.
 */
#ifndef G6_BOOTLOADER_H
#define G6_BOOTLOADER_H

#include "soc/ffa.h"

struct bootloader {
    struct ffa *ffa;
    uint64_t address, handle;           /* a page that is shared with Trusty for messages */
    uint8_t *page;
    enum { BOOT_VERSION, BOOT_CREATE, BOOT_CONNECT, BOOT_CONNECTED, BOOT_SEND, BOOT_ANSWER, BOOT_RECEIVE,
           BOOT_DISCONNECT, BOOT_REMOVE, BOOT_DONE } step;
    bool waiting;                       /* the last call only let Trusty run */
    unsigned message;                   /* the next one */
    uint32_t channel;
    uint32_t os_version, os_patch, boot_patch;
    uint8_t digest[32];                 /* of what the system was verified with */
};

/* The address is of a free page. "vbmeta" is the partition with that name. */
void bootloader_init(struct bootloader *b, struct ffa *ffa, uint64_t address, uint8_t *page,
                     const uint8_t *vbmeta, size_t size);
/*
 * Trusty returned with this from the last call, if there was one. Returns whether there is
 * another one to make, with its arguments; otherwise Linux can start.
 */
bool bootloader_next(struct bootloader *b, int32_t result, uint32_t call[4]);

#endif
