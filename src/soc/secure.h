/*
 * Hardware that only the secure world of a phone uses. It is not in the device tree. What
 * guards the others is in a tree of its own ("global config"), which the bootloader leaves in
 * memory; the other addresses are from what Trusty does.
 */
#ifndef G6_SECURE_H
#define G6_SECURE_H

#include "soc/gsa.h"
#include "soc/mailbox.h"

struct secure {
    struct bus *bus;
    struct mailbox power;               /* to the power manager */
    struct mailbox keys;                /* to the security processor, which has another for Linux */
    struct gsa gsa;
    struct guard *guards;               /* a list */
    bool verbose;
};

/* The config is of this size. False if there is no memory left or no room on the bus. */
bool secure_init(struct secure *s, struct bus *bus, struct gic *gic, const uint8_t *config, size_t size);
void secure_free(struct secure *s);

#endif
