/*
 * The phone's security processor ("GSA"), which checks firmware for the other processors,
 * keeps keys and talks to the Titan chip. Answers its mailboxes like its firmware.
 *
 * Its secret is the same in every emulated phone, so none of this protects anything.
 */
#ifndef G6_GSA_H
#define G6_GSA_H

#include "soc/mailbox.h"
#include "soc/smmu.h"
#include "soc/titan.h"

#define GSA_WORDS 16                    /* in a message */

struct gsa {
    struct dma dma;                     /* data that is too long for a message is in memory */
    struct titan *titan;                /* NULL if there is none */
    bool trusted;                       /* this mailbox is Trusty's */
    bool verbose;
};

/* A mailbox_handler. */
void gsa_message(void *gsa, struct mailbox *box, const uint32_t *message);

#endif
