/* Shows the display to a VNC viewer on this computer, and takes its mouse and keyboard. */
#ifndef G6_VNC_H
#define G6_VNC_H

#include "soc/display.h"
#include "soc/input.h"

struct vnc_format {
    uint8_t bits, depth, big_endian, true_colour;
    uint16_t red_max, green_max, blue_max;
    uint8_t red_shift, green_shift, blue_shift, padding[3];
};

struct vnc {
    const struct display *display;
    struct input *touch, *keyboard;
    int listener, viewer;       /* sockets, or -1 */
    enum { VNC_VERSION, VNC_SECURITY, VNC_START, VNC_RUNNING } state;
    struct vnc_format format;   /* of the pixels that the viewer wants */
    uint8_t in[4096], *out;
    size_t nin, skip;           /* received, and how much more to ignore */
    size_t nout, sent, room;
    bool wanted, whole;         /* the viewer asked for changes, or for everything */
    uint64_t shown;             /* display->changes when it was last sent */
};

/* Listen on a port of 127.0.0.1 only. False, with a message, if that fails. */
bool vnc_init(struct vnc *v, unsigned port, const struct display *d, struct input *touch, struct input *keyboard);
void vnc_free(struct vnc *v);
/* Do what can be done without waiting. */
void vnc_poll(struct vnc *v);
/* A socket on which something may arrive. */
int vnc_socket(const struct vnc *v);

#endif
