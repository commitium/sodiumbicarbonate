/*
 * Hardware that only the secure world of a phone uses. None of it is in the device tree, so
 * the addresses are from what Trusty does.
 */
#ifndef G6_SECURE_H
#define G6_SECURE_H

#include "soc/mailbox.h"

/*
 * Four firewalls between everything else and memory, one per memory controller. They say who
 * may use which pages. Only the registers are here: nothing is ever refused.
 */
#define FIREWALLS 4
#define FIREWALL_SIZE 0x300000ull

struct secure {
    struct mailbox power;               /* to the power manager */
    uint32_t *firewalls;
    bool verbose;
};

/* False if there is no memory for it or no room on the bus. */
bool secure_init(struct secure *s, struct bus *bus);
void secure_free(struct secure *s);

#endif
