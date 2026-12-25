/* Virtio input devices: a touchscreen and a keyboard. */
#ifndef G6_INPUT_H
#define G6_INPUT_H

#include "soc/virtio.h"

#define INPUT_PENDING 256

struct input_event {
    uint16_t type, code;        /* as in Linux */
    uint32_t value;
};

struct input {
    struct virtio virtio;
    bool touch;                 /* or a keyboard */
    unsigned width, height;     /* of the touchscreen */
    uint8_t select, subselect;
    struct input_event pending[INPUT_PENDING];
    unsigned npending;
    bool touching;
    uint32_t contacts;          /* so far */
};

void input_init(struct input *i, struct pci *pci, bool touch, unsigned width, unsigned height);
/* Touch the screen, drag, or let go. */
void input_touch(struct input *i, unsigned x, unsigned y, bool down);
/* Press or release a key, by Linux's number. */
void input_key(struct input *i, unsigned code, bool down);

#endif
