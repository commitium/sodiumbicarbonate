#include "soc/display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    GET_DISPLAY_INFO = 0x100, RESOURCE_CREATE_2D, RESOURCE_UNREF, SET_SCANOUT, RESOURCE_FLUSH,
    TRANSFER_TO_HOST_2D, RESOURCE_ATTACH_BACKING, RESOURCE_DETACH_BACKING,
};
enum {
    OK_NODATA = 0x1100, OK_DISPLAY_INFO, ERR_UNSPECIFIED = 0x1200, ERR_OUT_OF_MEMORY,
    ERR_INVALID_SCANOUT, ERR_INVALID_RESOURCE, ERR_INVALID_CONTEXT, ERR_INVALID_PARAMETER,
};
enum { FLAG_FENCE = 1 };
#define SCANOUTS 16             /* in the answer, whatever there is */
#define MEMORY_MAX (512ull << 20)       /* for all pictures */

struct header {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context;
    uint32_t ring;
};

struct rectangle {
    uint32_t x, y, width, height;
};

struct piece {
    uint64_t address;
    uint32_t length, padding;
};

struct picture {
    struct picture *next;
    uint32_t id, width, height;
    bool red_first;             /* bytes in memory are RGBA rather than BGRA */
    uint32_t *pixels;           /* the host's copy */
    struct piece *pieces;       /* where the guest's is */
    uint32_t npieces;
};

static struct picture **find(struct display *d, uint32_t id)
{
    struct picture **p = &d->pictures;

    while (*p && (*p)->id != id)
        p = &(*p)->next;
    return p;
}

static void remove_picture(struct picture **at)
{
    struct picture *p = *at;

    *at = p->next;
    free(p->pixels);
    free(p->pieces);
    free(p);
}

static uint32_t create(struct display *d, const uint32_t v[4])
{
    uint64_t total = 4ull * v[2] * v[3];
    struct picture *p;

    if (!v[0] || *find(d, v[0]))
        return ERR_INVALID_RESOURCE;
    if (!v[2] || !v[3] || v[2] > DISPLAY_MAX || v[3] > DISPLAY_MAX)
        return ERR_INVALID_PARAMETER;
    switch (v[1]) {
    case 1: case 2: case 67: case 134: break;   /* BGRA, BGRX, RGBA and RGBX */
    default: return ERR_INVALID_PARAMETER;
    }
    for (p = d->pictures; p; p = p->next)
        total += 4ull * p->width * p->height;
    if (total > MEMORY_MAX || !(p = calloc(1, sizeof(*p))))
        return ERR_OUT_OF_MEMORY;
    *p = (struct picture){ .next = d->pictures, .id = v[0], .width = v[2], .height = v[3],
                           .red_first = v[1] >= 67, .pixels = calloc(v[2], 4ull * v[3]) };
    if (!p->pixels) {
        free(p);
        return ERR_OUT_OF_MEMORY;
    }
    d->pictures = p;
    return OK_NODATA;
}

static uint32_t attach(struct display *d, const struct request *r)
{
    uint32_t v[2];
    struct picture *p;
    struct piece *pieces;
    uint64_t size;

    if (request_read(r, sizeof(struct header), v, sizeof(v)) < sizeof(v))
        return ERR_INVALID_PARAMETER;
    p = *find(d, v[0]);
    if (!p || p->pieces)
        return ERR_INVALID_RESOURCE;
    size = (uint64_t)v[1] * sizeof(*pieces);
    if (!v[1] || size > r->out)
        return ERR_INVALID_PARAMETER;
    pieces = malloc(size);
    if (!pieces)
        return ERR_OUT_OF_MEMORY;
    if (request_read(r, sizeof(struct header) + sizeof(v), pieces, size) < size) {
        free(pieces);
        return ERR_INVALID_PARAMETER;
    }
    p->pieces = pieces;
    p->npieces = v[1];
    return OK_NODATA;
}

/* Read the guest's copy of a picture. */
static bool fetch(struct display *d, const struct picture *p, uint64_t offset, uint8_t *to, uint64_t length)
{
    for (uint32_t i = 0; length && i < p->npieces; i++) {
        uint64_t n = p->pieces[i].length;
        const uint8_t *from;

        if (offset >= n) {
            offset -= n;
            continue;
        }
        n -= offset;
        if (n > length)
            n = length;
        from = bus_ram_ptr(d->virtio.pci->bus, p->pieces[i].address + offset, n);
        if (!from)
            return false;
        memcpy(to, from, n);
        to += n;
        length -= n;
        offset = 0;
    }
    return !length;
}

static bool inside(const struct rectangle *r, uint32_t width, uint32_t height)
{
    return r->x <= width && r->width <= width - r->x && r->y <= height && r->height <= height - r->y;
}

static uint32_t transfer(struct display *d, const struct request *r)
{
    struct { struct rectangle r; uint64_t offset; uint32_t id, padding; } v;
    const struct picture *p;

    if (request_read(r, sizeof(struct header), &v, sizeof(v)) < sizeof(v))
        return ERR_INVALID_PARAMETER;
    p = *find(d, v.id);
    if (!p || !p->pieces)
        return ERR_INVALID_RESOURCE;
    if (!inside(&v.r, p->width, p->height))
        return ERR_INVALID_PARAMETER;
    for (uint32_t y = 0; y < v.r.height; y++)
        if (!fetch(d, p, v.offset + 4ull * p->width * y,
                   (uint8_t *)&p->pixels[(uint64_t)(v.r.y + y) * p->width + v.r.x], 4ull * v.r.width))
            return ERR_UNSPECIFIED;
    return OK_NODATA;
}

/* Draw part of the picture that is shown. */
static void draw(struct display *d, const struct picture *p, struct rectangle r)
{
    for (uint32_t y = r.y; y < r.y + r.height; y++) {
        const uint32_t *from = &p->pixels[(uint64_t)y * p->width];

        if (y < d->shown_y || y - d->shown_y >= d->height)
            continue;
        for (uint32_t x = r.x; x < r.x + r.width; x++) {
            uint32_t v = from[x];

            if (x < d->shown_x || x - d->shown_x >= d->width)
                continue;
            if (p->red_first)
                v = (v & 0xff00) | (v & 0xff) << 16 | (v >> 16 & 0xff);
            d->screen[(uint64_t)(y - d->shown_y) * d->width + (x - d->shown_x)] = v & 0xffffff;
        }
    }
    d->changes++;
}

static uint32_t set_scanout(struct display *d, const struct request *r)
{
    struct { struct rectangle r; uint32_t scanout, id; } v;
    const struct picture *p;

    if (request_read(r, sizeof(struct header), &v, sizeof(v)) < sizeof(v))
        return ERR_INVALID_PARAMETER;
    if (v.scanout)
        return ERR_INVALID_SCANOUT;
    p = *find(d, v.id);
    if (v.id && !p)
        return ERR_INVALID_RESOURCE;
    if (p && !inside(&v.r, p->width, p->height))
        return ERR_INVALID_PARAMETER;
    d->shown = v.id;
    d->shown_x = v.r.x;
    d->shown_y = v.r.y;
    if (p) {
        draw(d, p, v.r);
    } else {
        memset(d->screen, 0, 4ull * d->width * d->height);
        d->changes++;
    }
    return OK_NODATA;
}

static uint32_t flush(struct display *d, const struct request *r)
{
    struct { struct rectangle r; uint32_t id, padding; } v;
    const struct picture *p;

    if (request_read(r, sizeof(struct header), &v, sizeof(v)) < sizeof(v))
        return ERR_INVALID_PARAMETER;
    p = *find(d, v.id);
    if (!p)
        return ERR_INVALID_RESOURCE;
    if (!inside(&v.r, p->width, p->height))
        return ERR_INVALID_PARAMETER;
    if (v.id == d->shown)
        draw(d, p, v.r);
    return OK_NODATA;
}

static uint32_t command(struct display *d, const struct request *r, uint32_t type)
{
    uint32_t v[4] = { 0 };
    struct picture **p;

    request_read(r, sizeof(struct header), v, sizeof(v));
    switch (type) {
    case RESOURCE_CREATE_2D: return create(d, v);
    case SET_SCANOUT: return set_scanout(d, r);
    case RESOURCE_FLUSH: return flush(d, r);
    case TRANSFER_TO_HOST_2D: return transfer(d, r);
    case RESOURCE_ATTACH_BACKING: return attach(d, r);
    case RESOURCE_UNREF: case RESOURCE_DETACH_BACKING:
        p = find(d, v[0]);
        if (!*p)
            return ERR_INVALID_RESOURCE;
        if (type == RESOURCE_UNREF) {
            if (d->shown == v[0])
                d->shown = 0;
            remove_picture(p);
        } else {
            free((*p)->pieces);
            (*p)->pieces = NULL;
            (*p)->npieces = 0;
        }
        return OK_NODATA;
    default:
        return ERR_UNSPECIFIED;
    }
}

static void notify(void *device, unsigned queue)
{
    struct display *d = device;
    struct request r;

    while (virtio_take(&d->virtio, queue, &r)) {
        struct header h = { 0 }, reply = { 0 };
        uint64_t written = 0;

        request_read(&r, 0, &h, sizeof(h));
        if (h.flags & FLAG_FENCE) {
            reply.flags = FLAG_FENCE;
            reply.fence = h.fence;
            reply.context = h.context;
        }
        if (queue) {                            /* the mouse pointer, which is not drawn */
            reply.type = OK_NODATA;
        } else if (h.type == GET_DISPLAY_INFO) {
            uint32_t screens[SCANOUTS][6] = { { 0, 0, d->width, d->height, 1, 0 } };

            reply.type = OK_DISPLAY_INFO;
            written = request_write(&r, sizeof(reply), screens, sizeof(screens));
        } else {
            reply.type = command(d, &r, h.type);
        }
        written += request_write(&r, 0, &reply, sizeof(reply));
        virtio_done(&d->virtio, queue, &r, (uint32_t)written);
    }
}

static void read_config(void *device, uint8_t config[VIRTIO_CONFIG_SIZE])
{
    (void)device;
    config[8] = 1;                              /* scanouts */
}

static void reset(void *device)
{
    struct display *d = device;

    while (d->pictures)
        remove_picture(&d->pictures);
    d->shown = 0;
}

static const struct virtio_kind kind = {
    .id = 16, .class_code = 0x038000, .notify = notify, .read_config = read_config, .reset = reset,
};

bool display_init(struct display *d, struct pci *pci, unsigned width, unsigned height)
{
    d->width = width;
    d->height = height;
    d->screen = calloc(width, 4ull * height);
    if (!d->screen)
        return false;
    virtio_init(&d->virtio, pci, &kind, d, 2, 0);
    return true;
}

void display_free(struct display *d)
{
    reset(d);
    free(d->screen);
    d->screen = NULL;
}

bool display_save(const struct display *d, const char *file)
{
    FILE *f = fopen(file, "wb");

    if (!f) {
        perror(file);
        return false;
    }
    fprintf(f, "P6\n%u %u\n255\n", d->width, d->height);
    for (uint64_t i = 0; i < (uint64_t)d->width * d->height; i++) {
        uint32_t v = d->screen[i];

        fputc((int)(v >> 16 & 0xff), f);
        fputc((int)(v >> 8 & 0xff), f);
        fputc((int)(v & 0xff), f);
    }
    return !fclose(f);
}
