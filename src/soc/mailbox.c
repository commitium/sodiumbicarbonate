#include "soc/mailbox.h"

#include <stdio.h>
#include <string.h>

enum {
    TRIGGER = 0x00, CONFIG = 0x04, STATUS = 0x08, OUTSTANDING = 0x10,
    BELL_TRIGGER = 0x20, BELL_MASK = 0x24, BELL_STATUS = 0x28,
    VERSION = 0x30, NUM_MESSAGE_WORDS = 0x34, NUM_HOST_BELLS = 0x38, NUM_CLIENT_BELLS = 0x3c,
    MESSAGE = 0x100,
};
enum { ARRIVED = 1, TAKEN = 0x100 };            /* in STATUS; their masks in CONFIG are 16 bits up */
enum { START_OVER = 0x100 };                    /* the first message in a ring */

static void update(struct mailbox *box)
{
    line_set(&box->line, (box->status & box->config >> 16) || (box->bell_status & box->bell_mask));
}

/* Put the next message in the registers, once the last one has been read. */
static void deliver(struct mailbox *box)
{
    if (!box->count || box->status & ARRIVED)
        return;
    memcpy(box->message + box->next_out * box->length, box->waiting[box->first], 4 * box->length);
    if (box->queue)
        box->next_out = (box->next_out + 1) % (box->words / box->length);
    box->first = (box->first + 1) % MAILBOX_WAITING;
    box->count--;
    box->status |= ARRIVED;
}

void mailbox_send(struct mailbox *box, const uint32_t *message)
{
    if (box->count == MAILBOX_WAITING) {
        fprintf(stderr, "g6emu: %s: messages are not being read\n", box->name);
        return;
    }
    memcpy(box->waiting[(box->first + box->count++) % MAILBOX_WAITING], message, 4 * box->length);
    deliver(box);
    update(box);
}

void mailbox_ring(struct mailbox *box, uint32_t bells)
{
    box->bell_status |= bells;
    update(box);
}

/* The cores have written a message. It is always handled at once. */
static void receive(struct mailbox *box)
{
    uint32_t message[MESSAGE_MAX] = { 0 };

    memcpy(message, box->message + box->next_in * box->length, 4 * box->length);
    if (box->queue) {
        if (message[0] == START_OVER)
            box->next_in = 0;
        else
            box->next_in = (box->next_in + 1) % (box->words / box->length);
    }
    box->status |= TAKEN;
    if (box->handler && !(box->queue && message[0] == START_OVER))
        box->handler(box->firmware, box, message);
    update(box);
}

static bool mailbox_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct mailbox *box = opaque;

    (void)size;
    *value = 0;
    if (offset >= MESSAGE && offset < MESSAGE + 4 * box->words) {
        *value = box->message[(offset - MESSAGE) / 4];
        return true;
    }
    switch (offset) {
    case CONFIG: *value = box->config; break;
    case STATUS: *value = box->status; break;
    case OUTSTANDING: break;
    case BELL_MASK: *value = box->bell_mask; break;
    case BELL_STATUS: *value = box->bell_status; break;
    case VERSION: *value = 3 << 24; break;
    case NUM_MESSAGE_WORDS: *value = box->words; break;
    case NUM_HOST_BELLS: case NUM_CLIENT_BELLS: *value = 32; break;
    }
    return true;
}

static bool mailbox_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct mailbox *box = opaque;
    uint32_t v = (uint32_t)value;

    (void)size;
    if (offset >= MESSAGE && offset < MESSAGE + 4 * box->words) {
        box->message[(offset - MESSAGE) / 4] = v;
        return true;
    }
    switch (offset) {
    case TRIGGER:
        if (v & 1)
            receive(box);
        break;
    case CONFIG: box->config = v; break;
    case STATUS:
        box->status &= ~v;
        deliver(box);
        break;
    case BELL_MASK: box->bell_mask = v; break;
    case BELL_STATUS: box->bell_status &= ~v; break;
    }
    update(box);
    return true;
}

struct device mailbox_device(struct mailbox *box, uint64_t base)
{
    return (struct device){ .name = "mailbox", .base = base, .size = MAILBOX_SIZE, .opaque = box,
                            .read = mailbox_read, .write = mailbox_write };
}
