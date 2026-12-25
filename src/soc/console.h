/*
 * Serial ports for Android's virtual phone, /dev/hvc0 and up. Its services expect one
 * each, with something of the host at the other end; most do without an answer.
 */
#ifndef G6_CONSOLE_H
#define G6_CONSOLE_H

#include <stdio.h>

#include "soc/virtio.h"

#define CONSOLE_PORTS 20
#define CONSOLE_PENDING 4096

struct console {
    struct virtio virtio;
    FILE *log;                  /* what Android's log daemon writes */
    /* Messages to the driver about the ports: 8 bytes each. */
    uint8_t control[CONSOLE_PORTS * 3][8];
    unsigned ncontrol;
    /* The sensors' port: what the guest sent, and answers that it has not taken yet. */
    uint8_t request[256], answer[CONSOLE_PENDING];
    unsigned nrequest, nanswer;
};

/* Writes the log to a file; false if that cannot be opened. */
bool console_init(struct console *c, struct pci *pci, const char *log);
void console_free(struct console *c);

#endif
