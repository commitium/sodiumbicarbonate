#include "soc/input.h"

#include <string.h>

enum { EV_SYN = 0, EV_KEY = 1, EV_ABS = 3 };
enum { BTN_TOUCH = 0x14a };
enum { ABS_X = 0, ABS_Y = 1, ABS_MT_SLOT = 0x2f, ABS_MT_POSITION_X = 0x35, ABS_MT_POSITION_Y = 0x36, ABS_MT_TRACKING_ID = 0x39 };
enum { KEYS = 249 };            /* KEY_ESC to KEY_MICMUTE */

/* What the driver can ask about in the configuration. */
enum { ID_NAME = 1, ID_DEVICE = 3, PROPERTIES = 0x10, EVENT_BITS = 0x11, ABS_INFO = 0x12 };

static void set_bit(uint8_t *bitmap, unsigned n)
{
    bitmap[n / 8] |= (uint8_t)(1 << n % 8);
}

static void read_config(void *device, uint8_t config[VIRTIO_CONFIG_SIZE])
{
    static const uint8_t axes[] = { ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID };
    const struct input *i = device;
    uint8_t *data = config + 8, size = 0;

    config[0] = i->select;
    config[1] = i->subselect;
    switch (i->select) {
    case ID_NAME: {
        const char *name = i->touch ? "Emulated touchscreen" : "Emulated keyboard";

        size = (uint8_t)strlen(name);
        memcpy(data, name, size);
        break;
    }
    case ID_DEVICE: {
        const uint16_t id[4] = { 6, 0x1af4, i->touch ? 1 : 2, 1 };      /* BUS_VIRTUAL */

        size = sizeof(id);
        memcpy(data, id, size);
        break;
    }
    case PROPERTIES:
        if (i->touch) {
            set_bit(data, 1);           /* INPUT_PROP_DIRECT: a screen */
            size = 1;
        }
        break;
    case EVENT_BITS:
        if (i->subselect == EV_KEY && i->touch) {
            set_bit(data, BTN_TOUCH);
            size = BTN_TOUCH / 8 + 1;
        } else if (i->subselect == EV_KEY) {
            for (unsigned k = 1; k < KEYS; k++)
                set_bit(data, k);
            size = (KEYS + 7) / 8;
        } else if (i->subselect == EV_ABS && i->touch) {
            for (unsigned k = 0; k < sizeof(axes); k++)
                set_bit(data, axes[k]);
            size = ABS_MT_TRACKING_ID / 8 + 1;
        }
        break;
    case ABS_INFO:
        if (i->touch && memchr(axes, i->subselect, sizeof(axes))) {
            uint32_t info[5] = { 0 };           /* minimum, maximum, fuzz, flat, resolution */

            info[1] = i->subselect == ABS_MT_SLOT ? 9 : i->subselect == ABS_MT_TRACKING_ID ? 65535
                    : (i->subselect == ABS_X || i->subselect == ABS_MT_POSITION_X ? i->width : i->height) - 1;
            size = sizeof(info);
            memcpy(data, info, size);
        }
        break;
    }
    config[2] = size;
}

static void write_config(void *device, unsigned offset, uint8_t value)
{
    struct input *i = device;

    if (offset == 0)
        i->select = value;
    else if (offset == 1)
        i->subselect = value;
}

static void deliver(struct input *i)
{
    struct request r;
    unsigned sent = 0;

    while (sent < i->npending && virtio_take(&i->virtio, 0, &r))
        virtio_done(&i->virtio, 0, &r,
                    (uint32_t)request_write(&r, 0, &i->pending[sent++], sizeof(struct input_event)));
    i->npending -= sent;
    memmove(i->pending, i->pending + sent, i->npending * sizeof(i->pending[0]));
}

static void notify(void *device, unsigned queue)
{
    struct input *i = device;
    struct request r;

    if (queue == 0)
        deliver(i);
    else
        while (virtio_take(&i->virtio, queue, &r))
            virtio_done(&i->virtio, queue, &r, 0);      /* keyboard lights */
}

static void reset(void *device)
{
    struct input *i = device;

    i->npending = 0;
    i->touching = false;
}

static const struct virtio_kind kind = {
    .id = 18, .class_code = 0x098000, .notify = notify, .read_config = read_config,
    .write_config = write_config, .reset = reset,
};

void input_init(struct input *i, struct pci *pci, bool touch, unsigned width, unsigned height)
{
    *i = (struct input){ .touch = touch, .width = width, .height = height };
    virtio_init(&i->virtio, pci, &kind, i, 2, 0);
}

static void event(struct input *i, unsigned type, unsigned code, uint32_t value)
{
    i->pending[i->npending++] = (struct input_event){ (uint16_t)type, (uint16_t)code, value };
}

/* Is there a driver, and room for one more action? */
static bool ready(const struct input *i)
{
    return virtio_running(&i->virtio, 0) && i->npending + 10 <= INPUT_PENDING;
}

void input_touch(struct input *i, unsigned x, unsigned y, bool down)
{
    if (!ready(i) || (!down && !i->touching))
        return;
    x = x < i->width ? x : i->width - 1;
    y = y < i->height ? y : i->height - 1;
    if (down && !i->touching) {
        event(i, EV_ABS, ABS_MT_SLOT, 0);
        event(i, EV_ABS, ABS_MT_TRACKING_ID, i->contacts++ & 0xffff);
    }
    if (down) {
        event(i, EV_ABS, ABS_MT_POSITION_X, x);
        event(i, EV_ABS, ABS_MT_POSITION_Y, y);
        event(i, EV_ABS, ABS_X, x);
        event(i, EV_ABS, ABS_Y, y);
    } else {
        event(i, EV_ABS, ABS_MT_TRACKING_ID, ~0u);
    }
    if (down != i->touching)
        event(i, EV_KEY, BTN_TOUCH, down);
    event(i, EV_SYN, 0, 0);
    i->touching = down;
    deliver(i);
}

void input_key(struct input *i, unsigned code, bool down)
{
    if (!ready(i) || !code || code >= KEYS)
        return;
    event(i, EV_KEY, code, down);
    event(i, EV_SYN, 0, 0);
    deliver(i);
}
