#include "soc/console.h"

#include <string.h>

#define FEATURE_MULTIPORT (1ull << 1)

/* Queues: port 0's, the control ones, and then a pair for each other port. */
enum { CONTROL_IN = 2, CONTROL_OUT = 3 };

enum { DEVICE_READY = 0, DEVICE_ADD = 1, PORT_READY = 3, CONSOLE_PORT = 4, PORT_OPEN = 6 };

enum { PORT_LOG = 2, PORT_SENSORS = 18 };       /* the numbers that Cuttlefish gives them */

struct control {
    uint32_t port;
    uint16_t event, value;
};

static unsigned queue_in(unsigned port)
{
    return port ? 2 * port + 2 : 0;
}

/* Hand over what is waiting for the guest, as far as it has room. */
static void deliver(struct console *c)
{
    struct request r;
    unsigned sent = 0;

    while (sent < c->ncontrol && virtio_take(&c->virtio, CONTROL_IN, &r))
        virtio_done(&c->virtio, CONTROL_IN, &r, (uint32_t)request_write(&r, 0, c->control[sent++], 8));
    c->ncontrol -= sent;
    memmove(c->control, c->control[sent], c->ncontrol * sizeof(c->control[0]));
    while (c->nanswer && virtio_take(&c->virtio, queue_in(PORT_SENSORS), &r)) {
        uint64_t n = request_write(&r, 0, c->answer, c->nanswer);

        virtio_done(&c->virtio, queue_in(PORT_SENSORS), &r, (uint32_t)n);
        c->nanswer -= (unsigned)n;
        memmove(c->answer, c->answer + n, c->nanswer);
    }
}

static void tell(struct console *c, unsigned port, unsigned event, unsigned value)
{
    struct control m = { port, (uint16_t)event, (uint16_t)value };

    if (c->ncontrol < sizeof(c->control) / sizeof(c->control[0]))
        memcpy(c->control[c->ncontrol++], &m, sizeof(m));
}

static void controlled(struct console *c, const struct control *m)
{
    if (m->event == DEVICE_READY && m->value) {
        for (unsigned i = 0; i < CONSOLE_PORTS; i++)
            tell(c, i, DEVICE_ADD, 1);
    } else if (m->event == PORT_READY && m->value && m->port < CONSOLE_PORTS) {
        tell(c, m->port, CONSOLE_PORT, 1);
        tell(c, m->port, PORT_OPEN, 1);
    }
}

/*
 * The sensors' service asks which there are, and waits for that. Messages are a command,
 * a length and text. The answer is a mask: accelerometer, gyroscope, magnetometer,
 * temperature, proximity, light, pressure and humidity. None of them ever reports.
 */
static void sensors(struct console *c, const uint8_t *data, unsigned length)
{
    static const char question[] = "list-sensors", mask[] = "503\n";

    for (unsigned i = 0; i < length; i++) {
        uint32_t header[2];

        c->request[c->nrequest++] = data[i];
        if (c->nrequest < sizeof(header))
            continue;
        memcpy(header, c->request, sizeof(header));
        if (header[1] > sizeof(c->request) - sizeof(header)) {
            c->nrequest = 0;            /* nothing that it would say */
            continue;
        }
        if (c->nrequest < sizeof(header) + header[1])
            continue;
        c->nrequest = 0;
        if (header[1] < sizeof(question) - 1 || memcmp(c->request + sizeof(header), question, sizeof(question) - 1) ||
            c->nanswer + sizeof(header) + sizeof(mask) > sizeof(c->answer))
            continue;
        header[0] = 1u << 31 | 2;       /* a response */
        header[1] = sizeof(mask) - 1;
        memcpy(c->answer + c->nanswer, header, sizeof(header));
        memcpy(c->answer + c->nanswer + sizeof(header), mask, sizeof(mask) - 1);
        c->nanswer += sizeof(header) + sizeof(mask) - 1;
    }
}

static void notify(void *device, unsigned queue)
{
    struct console *c = device;
    unsigned port = queue < 2 ? 0 : queue / 2 - 1;
    struct request r;

    if (queue & 1) {
        while (virtio_take(&c->virtio, queue, &r)) {
            if (queue == CONTROL_OUT) {
                struct control m;

                if (request_read(&r, 0, &m, sizeof(m)) == sizeof(m))
                    controlled(c, &m);
            } else if (port == PORT_LOG || port == PORT_SENSORS) {
                for (unsigned i = 0; i < r.readable; i++)
                    if (port == PORT_LOG)
                        fwrite(r.piece[i].data, 1, r.piece[i].length, c->log);
                    else
                        sensors(c, r.piece[i].data, r.piece[i].length);
                fflush(c->log);
            }
            virtio_done(&c->virtio, queue, &r, 0);
        }
    }
    deliver(c);
}

static void read_config(void *device, uint8_t config[VIRTIO_CONFIG_SIZE])
{
    uint32_t ports = CONSOLE_PORTS;

    (void)device;
    memcpy(config + 4, &ports, 4);
}

static void reset(void *device)
{
    struct console *c = device;

    c->ncontrol = c->nrequest = c->nanswer = 0;
}

static const struct virtio_kind kind = {
    .id = 3, .class_code = 0x078000, .notify = notify, .read_config = read_config, .reset = reset,
};

bool console_init(struct console *c, struct pci *pci, const char *log)
{
    reset(c);
    c->log = fopen(log, "w");
    if (!c->log) {
        perror(log);
        return false;
    }
    virtio_init(&c->virtio, pci, &kind, c, 2 * CONSOLE_PORTS + 2, FEATURE_MULTIPORT);
    return true;
}

void console_free(struct console *c)
{
    if (c->log)
        fclose(c->log);
    c->log = NULL;
}
