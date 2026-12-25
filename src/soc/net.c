#define _GNU_SOURCE             /* pipe2 */
#include <fcntl.h>

#include "soc/net.h"

#include <endian.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FEATURE_MAC (1ull << 5)
#define FEATURE_STATUS (1ull << 16)

enum { RECEIVE = 0, SEND = 1 };
#define HEADER 12               /* virtio's own, before each frame */
#define ACTIVE_NS 3000000000ull

static uint64_t host_time(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

static void hang_up(struct net *n)
{
    if (n->socket >= 0)
        close(n->socket);
    n->socket = -1;
}

static bool send_all(struct net *n, const uint8_t *data, size_t length)
{
    while (length) {
        ssize_t sent = send(n->socket, data, length, MSG_NOSIGNAL);

        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return false;
        data += sent;
        length -= (size_t)sent;
    }
    return true;
}

static void transmit(struct net *n)
{
    struct request r;

    while (virtio_take(&n->virtio, SEND, &r)) {
        uint8_t frame[4 + NET_FRAME_MAX];
        uint32_t length;

        if (r.out > HEADER && r.out - HEADER <= NET_FRAME_MAX && n->socket >= 0) {
            length = htobe32((uint32_t)(r.out - HEADER));
            memcpy(frame, &length, 4);
            request_read(&r, HEADER, frame + 4, r.out - HEADER);
            if (!send_all(n, frame, 4 + r.out - HEADER))
                hang_up(n);
            n->last_active = host_time();
        }
        virtio_done(&n->virtio, SEND, &r, 0);
    }
}

void net_poll(struct net *n)
{
    /* Without a driver, frames are lost, as on a cable that nobody listens to. */
    while (n->socket >= 0) {
        uint32_t length = 0;
        size_t want = 4;
        ssize_t got;
        struct request r;

        if (n->nin >= 4) {
            memcpy(&length, n->in, 4);
            length = be32toh(length);
            if (length > NET_FRAME_MAX) {
                hang_up(n);
                return;
            }
            want = 4 + (size_t)length;
        }
        if (n->nin < want) {
            got = recv(n->socket, n->in + n->nin, want - n->nin, MSG_DONTWAIT);
            if (got < 0 && (errno == EAGAIN || errno == EINTR))
                return;
            if (got <= 0) {
                fprintf(stderr, "g6emu: the network is gone\n");
                hang_up(n);
                return;
            }
            n->nin += (size_t)got;
            continue;
        }
        if (virtio_running(&n->virtio, RECEIVE)) {
            uint8_t header[HEADER] = { [10] = 1 };      /* in one buffer */

            if (!virtio_take(&n->virtio, RECEIVE, &r))
                return;                                 /* it has to wait */
            if (r.in >= HEADER + (uint64_t)length) {
                request_write(&r, 0, header, HEADER);
                request_write(&r, HEADER, n->in + 4, length);
                virtio_done(&n->virtio, RECEIVE, &r, HEADER + length);
            } else {
                virtio_done(&n->virtio, RECEIVE, &r, 0);
            }
            n->last_active = host_time();
        }
        n->nin = 0;
    }
}

bool net_active(const struct net *n)
{
    return n->socket >= 0 && n->last_active && host_time() - n->last_active < ACTIVE_NS;
}

static void notify(void *device, unsigned queue)
{
    if (queue == SEND)
        transmit(device);
    else
        net_poll(device);
}

static void read_config(void *device, uint8_t config[VIRTIO_CONFIG_SIZE])
{
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x67, 0x36, 0x01 };

    memcpy(config, mac, sizeof(mac));
    config[6] = ((const struct net *)device)->socket >= 0;      /* the link is up */
}

static const struct virtio_kind kind = {
    .id = 1, .class_code = 0x020000, .notify = notify, .read_config = read_config,
};

bool net_init(struct net *n, struct pci *pci)
{
    int ends[2], ready[2];
    char number[16], failed;
    bool ok;

    n->nin = 0;
    n->last_active = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends)) {
        perror("network");
        return false;
    }
    /* Closed by a successful exec. */
    if (pipe2(ready, O_CLOEXEC)) {
        perror("network");
        close(ends[0]);
        close(ends[1]);
        return false;
    }
    n->passt = fork();
    if (!n->passt) {
        int fd = dup(ends[1]);          /* without the flag to close it */

        snprintf(number, sizeof(number), "%d", fd);
        setpgid(0, 0);                  /* Ctrl-C is for the guest */
        /*
         * The guest gets fixed addresses. It cannot reach services that only listen on
         * the host's loopback address, and nothing can connect to it.
         */
        execlp("passt", "passt", "--foreground", "--quiet", "--fd", number, "--ipv4-only",
               "--address", "10.0.2.15", "--netmask", "24", "--gateway", "10.0.2.2", "--no-map-gw",
               "--dns-forward", "10.0.2.3", "--mtu", "1500",       /* to the server of resolv.conf */
               "--tcp-ports", "none", "--udp-ports", "none", (char *)NULL);
        if (write(ready[1], "x", 1) < 0)
            _exit(126);
        _exit(127);
    }
    close(ends[1]);
    close(ready[1]);
    ok = n->passt > 0 && read(ready[0], &failed, 1) == 0;
    close(ready[0]);
    n->socket = ends[0];
    if (!ok) {
        fprintf(stderr, "network: passt cannot be started; is it installed?\n");
        net_free(n);
        return false;
    }
    virtio_init(&n->virtio, pci, &kind, n, 2, FEATURE_MAC | FEATURE_STATUS);
    return true;
}

void net_free(struct net *n)
{
    hang_up(n);
    if (n->passt > 0) {
        kill(n->passt, SIGTERM);
        waitpid(n->passt, NULL, 0);
    }
    n->passt = 0;
}
