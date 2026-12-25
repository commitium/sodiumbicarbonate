/*
 * The phone's security processor ("GSA"), which checks firmware for the other processors,
 * keeps keys and talks to the Titan chip. Answers its mailbox like its firmware.
 */
#ifndef G6_GSA_H
#define G6_GSA_H

#include "soc/mailbox.h"

#define GSA_WORDS 16                    /* in a message */

struct gsa {
    bool verbose;
};

/* A mailbox_handler. */
void gsa_message(void *gsa, struct mailbox *box, const uint32_t *message);

#endif
