/* The RFB protocol 3.8 (RFC 6143), with raw pixels. */
#define _GNU_SOURCE              /* accept4 */
#include "soc/vnc.h"

#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const struct vnc_format native = {
    .bits = 32, .depth = 24, .true_colour = 1,
    .red_max = 0xff, .green_max = 0xff, .blue_max = 0xff, .red_shift = 16, .green_shift = 8,
};

static void hang_up(struct vnc *v)
{
    if (v->viewer >= 0)
        close(v->viewer);
    v->viewer = -1;
}

static void put(struct vnc *v, const void *data, size_t length)
{
    if (v->nout + length > v->room) {
        size_t room = (v->nout + length) * 2;
        uint8_t *out = realloc(v->out, room);

        if (!out) {
            hang_up(v);
            return;
        }
        v->out = out;
        v->room = room;
    }
    memcpy(v->out + v->nout, data, length);
    v->nout += length;
}

static void put16(struct vnc *v, unsigned value)
{
    uint16_t be = htobe16((uint16_t)value);

    put(v, &be, 2);
}

static void put32(struct vnc *v, uint32_t value)
{
    value = htobe32(value);
    put(v, &value, 4);
}

static unsigned get16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }

/* X11's names for keys, which VNC uses, as Linux's. */
static unsigned key_code(uint32_t symbol)
{
    static const char rows[] = "\x01" "1234567890-=" "\x0e\x0f" "qwertyuiop[]" "\x1c\x1d" "asdfghjkl;'`" "\x2a" "\\zxcvbnm,./";
    static const char shifted[] = "\x01" "!@#$%^&*()_+" "\x0e\x0f" "QWERTYUIOP{}" "\x1c\x1d" "ASDFGHJKL:\"~" "\x2a" "|ZXCVBNM<>?";
    static const struct { uint32_t symbol; uint8_t code; } others[] = {
        { ' ', 57 }, { 0xff08, 14 }, { 0xff09, 15 }, { 0xff0d, 28 }, { 0xff8d, 28 }, { 0xffff, 111 },
        { 0xff51, 105 }, { 0xff52, 103 }, { 0xff53, 106 }, { 0xff54, 108 }, { 0xff55, 104 }, { 0xff56, 109 },
        { 0xffe1, 42 }, { 0xffe2, 54 }, { 0xffe3, 29 }, { 0xffe4, 97 }, { 0xffe9, 56 }, { 0xffea, 100 },
        { 0xffeb, 125 },
        /* A phone's: Escape is back, Home is home, End is the power button. */
        { 0xff1b, 158 }, { 0xff50, 172 }, { 0xff57, 116 },
    };
    const char *p;

    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++)
        if (others[i].symbol == symbol)
            return others[i].code;
    if (symbol <= ' ' || symbol > '~')
        return 0;
    /* In this order, as a place holder for the Shift key looks like a star. */
    p = strchr(shifted, (int)symbol);
    if (p)
        return (unsigned)(p - shifted) + 1;
    p = strchr(rows, (int)symbol);
    return p ? (unsigned)(p - rows) + 1 : 0;
}

static void send_picture(struct vnc *v)
{
    const struct display *d = v->display;
    const struct vnc_format *f = &v->format;
    unsigned bytes = f->bits / 8;
    size_t pixels = (size_t)d->width * d->height;
    uint8_t *to;

    put(v, "\0\0", 2);                          /* an update */
    put16(v, 1);                                /* one rectangle */
    put16(v, 0);
    put16(v, 0);
    put16(v, d->width);
    put16(v, d->height);
    put32(v, 0);                                /* raw */
    to = malloc(pixels * bytes);
    if (!to) {
        hang_up(v);
        return;
    }
    if (!memcmp(f, &native, sizeof(native)))
        memcpy(to, d->screen, pixels * bytes);
    else
        for (size_t i = 0; i < pixels; i++) {
            uint32_t s = d->screen[i], p = (s >> 16 & 0xff) * f->red_max / 255 << f->red_shift |
                                           (s >> 8 & 0xff) * f->green_max / 255 << f->green_shift |
                                           (s & 0xff) * f->blue_max / 255 << f->blue_shift;

            if (f->big_endian)
                p = htobe32(p) >> (32 - f->bits);
            memcpy(to + i * bytes, &p, bytes);
        }
    put(v, to, pixels * bytes);
    free(to);
    v->shown = d->changes;
    v->wanted = v->whole = false;
}

static void start(struct vnc *v)
{
    static const char name[] = "Tensor G6 emulator";
    struct vnc_format f = native;

    put16(v, v->display->width);
    put16(v, v->display->height);
    f.red_max = f.green_max = f.blue_max = htobe16(0xff);
    put(v, &f, sizeof(f));
    put32(v, sizeof(name) - 1);
    put(v, name, sizeof(name) - 1);
}

/* Handle the first message from the viewer. Returns its length, or 0 if it is not all there. */
static size_t message(struct vnc *v)
{
    const uint8_t *m = v->in;
    struct vnc_format f;

    switch (v->state) {
    case VNC_VERSION:
        if (v->nin < 12)
            return 0;
        put(v, "\1\1", 2);                      /* one way to log in: none */
        v->state = VNC_SECURITY;
        return 12;
    case VNC_SECURITY:
        put32(v, 0);                            /* fine */
        v->state = VNC_START;
        return 1;
    case VNC_START:
        start(v);
        v->state = VNC_RUNNING;
        return 1;
    case VNC_RUNNING:
        break;
    }
    switch (m[0]) {
    case 0:                                     /* pixel format */
        if (v->nin < 20)
            return 0;
        memcpy(&f, m + 4, sizeof(f));
        f.red_max = be16toh(f.red_max);
        f.green_max = be16toh(f.green_max);
        f.blue_max = be16toh(f.blue_max);
        memset(f.padding, 0, sizeof(f.padding));
        if (!f.true_colour || (f.bits != 8 && f.bits != 16 && f.bits != 32) || f.red_shift > 31 ||
            f.green_shift > 31 || f.blue_shift > 31) {
            hang_up(v);
            return 0;
        }
        f.big_endian = f.big_endian != 0;
        f.true_colour = 1;
        v->format = f;
        return 20;
    case 2:                                     /* encodings: raw always works */
        if (v->nin < 4)
            return 0;
        v->skip = 4 * (size_t)get16(m + 2);
        return 4;
    case 3:                                     /* wants an update */
        if (v->nin < 10)
            return 0;
        v->wanted = true;
        v->whole |= !m[1];
        return 10;
    case 4:                                     /* a key */
        if (v->nin < 8)
            return 0;
        input_key(v->keyboard, key_code(get32(m + 4)), m[1]);
        return 8;
    case 5:                                     /* the mouse: the left button touches */
        if (v->nin < 6)
            return 0;
        input_touch(v->touch, get16(m + 2), get16(m + 4), m[1] & 1);
        return 6;
    case 6:                                     /* cut text */
        if (v->nin < 8)
            return 0;
        v->skip = get32(m + 4);
        return 8;
    default:
        hang_up(v);
        return 0;
    }
}

static void receive(struct vnc *v)
{
    ssize_t n = recv(v->viewer, v->in + v->nin, sizeof(v->in) - v->nin, MSG_DONTWAIT);
    size_t used = 0;

    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        hang_up(v);
        return;
    }
    if (n > 0)
        v->nin += (size_t)n;
    while (v->nin && v->viewer >= 0) {
        if (v->skip) {
            used = v->skip < v->nin ? v->skip : v->nin;
            v->skip -= used;
        } else {
            used = message(v);
        }
        if (!used)
            break;
        v->nin -= used;
        memmove(v->in, v->in + used, v->nin);
    }
}

static void answer(struct vnc *v)
{
    int viewer = accept4(v->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

    if (viewer < 0)
        return;
    hang_up(v);                                 /* a new viewer replaces the old one */
    v->viewer = viewer;
    v->state = VNC_VERSION;
    v->format = native;
    v->nin = v->skip = v->nout = v->sent = 0;
    v->wanted = v->whole = false;
    put(v, "RFB 003.008\n", 12);
}

void vnc_poll(struct vnc *v)
{
    if (v->listener < 0)
        return;
    answer(v);
    if (v->viewer < 0)
        return;
    receive(v);
    if (v->viewer >= 0 && !v->nout && v->wanted && (v->whole || v->shown != v->display->changes))
        send_picture(v);
    if (v->viewer >= 0 && v->nout) {
        ssize_t n = send(v->viewer, v->out + v->sent, v->nout - v->sent, MSG_DONTWAIT | MSG_NOSIGNAL);

        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            hang_up(v);
            return;
        }
        if (n > 0)
            v->sent += (size_t)n;
        if (v->sent == v->nout)
            v->sent = v->nout = 0;
    }
}

int vnc_socket(const struct vnc *v)
{
    return v->viewer >= 0 ? v->viewer : v->listener;
}

bool vnc_init(struct vnc *v, unsigned port, const struct display *d, struct input *touch, struct input *keyboard)
{
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                                   .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int yes = 1;

    *v = (struct vnc){ .display = d, .touch = touch, .keyboard = keyboard, .viewer = -1 };
    v->listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (v->listener < 0 || setsockopt(v->listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) ||
        bind(v->listener, (struct sockaddr *)&address, sizeof(address)) || listen(v->listener, 1)) {
        perror("VNC port");
        return false;
    }
    return true;
}

void vnc_free(struct vnc *v)
{
    hang_up(v);
    if (v->listener >= 0)
        close(v->listener);
    v->listener = -1;
    free(v->out);
    v->out = NULL;
}
