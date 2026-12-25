/*
 * A virtio network card. The other end is passt (https://passt.top), which gives the
 * guest a private network and makes its connections as an ordinary program of the host.
 */
#ifndef G6_NET_H
#define G6_NET_H

#include <sys/types.h>

#include "soc/virtio.h"

#define NET_FRAME_MAX 65536

struct net {
    struct virtio virtio;
    int socket;                 /* to passt; -1 for none */
    pid_t passt;
    uint8_t in[4 + NET_FRAME_MAX];      /* a frame after its length, as far as it is here */
    size_t nin;
    uint64_t last_active;       /* host time in ns of the last frame */
};

/* Starts passt. False, with a message, if there is none. */
bool net_init(struct net *n, struct pci *pci);
void net_free(struct net *n);
/* Take what has arrived, without waiting. */
void net_poll(struct net *n);
/*
 * Were there frames lately? Then an answer may be on its way, and guest time should
 * not run ahead of the host's.
 */
bool net_active(const struct net *n);

#endif
