/* A virtio graphics card without acceleration, and one screen. */
#ifndef G6_DISPLAY_H
#define G6_DISPLAY_H

#include "soc/virtio.h"

#define DISPLAY_MAX 8192        /* pixels in each direction */

struct picture;                 /* a "resource" of the driver's */

struct display {
    struct virtio virtio;
    unsigned width, height;
    uint32_t *screen;           /* width * height pixels: 0x00RRGGBB */
    uint64_t changes;           /* counts updates of the screen */
    struct picture *pictures;
    uint32_t shown;             /* the picture on the screen; 0 for none */
    uint32_t shown_x, shown_y;
};

bool display_init(struct display *d, struct pci *pci, unsigned width, unsigned height);
void display_free(struct display *d);
/* Write the screen to a file, in PPM format. */
bool display_save(const struct display *d, const char *file);

#endif
