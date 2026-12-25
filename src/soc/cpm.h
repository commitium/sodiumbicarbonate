/*
 * The phone's power manager ("CPM"), a processor of its own that looks after clocks,
 * resets, power domains, the power chip and frequencies. This answers its mailbox as
 * its firmware would; the protocols are those that the Linux drivers speak. Nothing
 * here really has a clock or a supply, so settings are only remembered.
 */
#ifndef G6_CPM_H
#define G6_CPM_H

#include "soc/mailbox.h"
#include "tree.h"

struct cpm_clock {
    uint8_t group, number;
    uint32_t rate;
};

/* A file or folder of the "mailbox file system". */
struct cpm_node {
    char name[16];                      /* padded with zeros */
    unsigned parent;
    uint64_t value;
};

struct cpm_setting {
    uint32_t key, value;
};

struct cpm {
    struct mailbox *out;                /* to the cores */
    bool verbose;
    unsigned files_service;             /* the number of the file system's service */
    struct cpm_clock *clocks;
    struct cpm_node *nodes;             /* the first is the root */
    struct cpm_setting *settings;       /* of the power chip */
    unsigned nclocks, nnodes, nsettings;
    int64_t time_offset;                /* of the real-time clock */
};

bool cpm_init(struct cpm *c, const struct tree *t, struct mailbox *out, bool verbose);
void cpm_free(struct cpm *c);
/* A message for it: a mailbox_handler. */
void cpm_message(void *cpm, struct mailbox *box, const uint32_t *message);

#endif
