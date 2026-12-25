/*
 * Google's mailboxes ("MBA"), through which the cores talk to the phone's other
 * processors. Those are not emulated: a function here plays the firmware of each.
 */
#ifndef G6_MAILBOX_H
#define G6_MAILBOX_H

#include "mem/bus.h"
#include "soc/gia.h"

#define MAILBOX_SIZE 0x1000
#define MAILBOX_WORDS 64                /* registers for messages */
#define MESSAGE_WORDS 4                 /* in most messages */
#define MESSAGE_MAX 16
#define MAILBOX_WAITING 64

struct mailbox;

/* A message arrived. The answer, if any, goes back with mailbox_send(). */
typedef void mailbox_handler(void *firmware, struct mailbox *box, const uint32_t *message);

struct mailbox {
    const char *name;
    mailbox_handler *handler;
    void *firmware;
    struct line line;
    unsigned words;                     /* message registers in use */
    unsigned length;                    /* words in a message */
    bool queue;                         /* they are a ring of messages; otherwise there is one */
    uint32_t message[MAILBOX_WORDS];
    uint32_t config, status, bell_mask, bell_status;
    unsigned next_in, next_out;         /* places in the ring */
    /* Messages for the cores that wait for the previous one to be taken. */
    uint32_t waiting[MAILBOX_WAITING][MESSAGE_MAX];
    unsigned first, count;
};

struct device mailbox_device(struct mailbox *box, uint64_t base);

/* Send a message to the cores. Needs the lock. */
void mailbox_send(struct mailbox *box, const uint32_t *message);
/* Ring some of the cores' doorbells. */
void mailbox_ring(struct mailbox *box, uint32_t bells);

#endif
