/* A virtio disk, which is a file of the host. */
#ifndef G6_DISK_H
#define G6_DISK_H

#include "soc/virtio.h"

struct disk {
    struct virtio virtio;
    int file;
    bool read_only;
    uint64_t sectors;
};

/* False, with a message, if the file cannot be used. */
bool disk_init(struct disk *d, struct pci *pci, const char *file);
void disk_free(struct disk *d);

#endif
