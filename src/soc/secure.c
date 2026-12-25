#include "soc/secure.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define POWER_MAILBOX 0x0ea76000ull
#define FIRST_FIREWALL 0x24600000ull
#define FIREWALL_STEP 0x400000ull

/*
 * The power manager is asked to keep a part of the chip on, whether it is on, or to let it be
 * off. The second word is which one, and in the answer the result. Everything is always on here.
 */
static void vote(void *opaque, struct mailbox *box, const uint32_t *message)
{
    enum { ON = 0x10, HAS_VOTE = 0x12, OFF = 0x13, IS_ON = 0x14 };
    const struct secure *s = opaque;
    uint32_t answer[MESSAGE_WORDS] = { message[0] | 1 << 22 };

    switch (message[0] & 0xff) {
    case ON: case OFF: break;
    case HAS_VOTE: case IS_ON: answer[1] = 1; break;
    default:
        if (s->verbose)
            fprintf(stderr, "g6emu: power manager: unknown secure message %08x %08x %08x %08x\n", message[0],
                    message[1], message[2], message[3]);
    }
    mailbox_send(box, answer);
}

static bool firewall_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    enum { PROPERTIES = 4, INTERRUPTS = 0x604 };

    *value = 0;
    if (offset == PROPERTIES)                   /* a page firewall with 32 regions and 35 masters */
        *value = 0xe3000209;
    else if (offset != INTERRUPTS && offset + size <= FIREWALL_SIZE)
        memcpy(value, (const uint8_t *)opaque + offset, size);
    return true;
}

static bool firewall_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    if (offset + size <= FIREWALL_SIZE)
        memcpy((uint8_t *)opaque + offset, &value, size);
    return true;
}

bool secure_init(struct secure *s, struct bus *bus)
{
    struct device power;

    s->power = (struct mailbox){ .name = "secure power manager", .handler = vote, .firmware = s,
                                 .words = MESSAGE_WORDS, .length = MESSAGE_WORDS };
    power = mailbox_device(&s->power, POWER_MAILBOX);
    s->firewalls = calloc(FIREWALLS, FIREWALL_SIZE);
    if (!s->firewalls || !bus_add_device(bus, &power))
        return false;
    for (unsigned i = 0; i < FIREWALLS; i++) {
        struct device d = { .name = "firewall", .base = FIRST_FIREWALL + i * FIREWALL_STEP, .size = FIREWALL_SIZE,
                            .opaque = s->firewalls + i * FIREWALL_SIZE / 4,
                            .read = firewall_read, .write = firewall_write };

        if (!bus_add_device(bus, &d))
            return false;
    }
    return true;
}

void secure_free(struct secure *s)
{
    free(s->firewalls);
    s->firewalls = NULL;
}
