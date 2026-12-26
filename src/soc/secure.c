#include "soc/secure.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tree.h"

#define POWER_MAILBOX 0x0ea76000ull
#define KEYS_MAILBOX 0x05a11000ull
#define KEYS_ARBITER 0x05a48000ull              /* the one that is not in the config */
enum { KEYS_INTERRUPT = 370 };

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

/*
 * Firewalls say who may use which registers or which pages of memory, and arbiters who may use
 * a part of the chip. Here are only their registers, which keep what is written. Nothing is ever
 * refused.
 */
struct guard {
    struct guard *next;
    const struct bus *bus;
    uint32_t properties;                /* its second register: how many regions it has and so on */
    bool arbiter;
    uint64_t size;
    uint8_t registers[];
};

enum { PROPERTIES = 4, INTERRUPTS = 0x604 };    /* in firewalls */
enum { WRITERS = 0x800, READERS = 0xc00, OWNED = 1, SECURE_WORLD = 2, NORMAL_WORLD = 1 };       /* in arbiters */

static bool guard_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct guard *g = opaque;

    *value = 0;
    if (offset == PROPERTIES)
        *value = g->properties;
    else if (g->arbiter || offset != INTERRUPTS)
        memcpy(value, g->registers + offset, size);
    return true;
}

static bool guard_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct guard *g = opaque;

    if (g->arbiter && offset >= WRITERS && value & OWNED)       /* somebody claims a stream of accesses */
        value = OWNED | (g->bus->secure ? SECURE_WORLD : NORMAL_WORLD) << 2;
    memcpy(g->registers + offset, &value, size);
    return true;
}

/* If something else is there, that was made because Linux uses it, and it stays. */
static bool add_guard(struct secure *s, uint64_t base, uint64_t size, uint32_t properties, bool arbiter)
{
    struct guard *g;
    struct device d = { .name = arbiter ? "arbiter" : "firewall", .base = base, .size = size,
                        .read = guard_read, .write = guard_write };

    if (size < 8 || size % 8 || size > 1 << 24)
        return true;
    if (!(g = calloc(1, sizeof(*g) + size)))
        return false;
    *g = (struct guard){ .next = s->guards, .bus = s->bus, .properties = properties, .arbiter = arbiter, .size = size };
    s->guards = g;
    d.opaque = g;
    (void)bus_add_device(s->bus, &d);
    return true;
}

static bool add_arbiter(struct secure *s, uint64_t base, uint64_t size)
{
    unsigned streams = 8;               /* log2 */

    while (streams && READERS + (4ull << streams) > size)
        streams--;
    return add_guard(s, base, size, streams | 4 << 8, true);
}

static bool add_guards(struct secure *s, const struct tree *t)
{
    for (int i = 0; i < (int)t->nnodes; i++) {
        const char *kind = tree_string(t, i, "compatible");
        const char *place = t->nodes[i].parent < 0 ? NULL : strchr(t->nodes[t->nodes[i].parent].name, '@');
        uint64_t base = place ? strtoull(place + 1, NULL, 16) + tree_cell(t, i, "reg", 0, 0) : 0;
        uint64_t size = tree_cell(t, i, "reg", 1, 0);
        uint32_t properties = tree_cell(t, i, "dbg_fwprop", 0, 0);

        if (!kind || !place)
            continue;
        if (!strcmp(kind, "google,ac-ra") ? !add_arbiter(s, base, size)
                                          : properties && !add_guard(s, base, size, properties, false))
            return false;
    }
    return add_arbiter(s, KEYS_ARBITER, 0x1000);
}

bool secure_init(struct secure *s, struct bus *bus, struct gic *gic, const uint8_t *config, size_t size)
{
    struct device power, keys;
    struct tree t;

    s->bus = bus;
    s->power = (struct mailbox){ .name = "secure power manager", .handler = vote, .firmware = s,
                                 .words = MESSAGE_WORDS, .length = MESSAGE_WORDS };
    power = mailbox_device(&s->power, POWER_MAILBOX);
    s->gsa = (struct gsa){ .dma = { .bus = bus }, .trusted = true, .verbose = s->verbose };
    s->keys = (struct mailbox){ .name = "secure GSA", .handler = gsa_message, .firmware = &s->gsa,
                                .words = GSA_WORDS, .length = GSA_WORDS,
                                .line = { .gic = gic, .number = KEYS_INTERRUPT } };
    keys = mailbox_device(&s->keys, KEYS_MAILBOX);
    if (!bus_add_device(bus, &power) || !bus_add_device(bus, &keys))
        return false;
    /* The config is several trees, at places that a table gives. This looks for the right one. */
    for (size_t at = 0; at + 8 < size; at += 8) {
        bool found, done = true;

        if (!tree_read(&t, config + at, size - at))
            continue;
        found = tree_compatible(&t, -1, "google,acfw") >= 0;
        if (found)
            done = add_guards(s, &t);
        tree_free(&t);
        if (found)
            return done;
    }
    fprintf(stderr, "g6emu: the storage has no access control config\n");
    return true;
}

void secure_free(struct secure *s)
{
    while (s->guards) {
        struct guard *next = s->guards->next;

        free(s->guards);
        s->guards = next;
    }
}
