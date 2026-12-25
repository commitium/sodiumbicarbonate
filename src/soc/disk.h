/*
 * A disk: a virtio block device (virtio 1.2) on a PCI Express bus of its own.
 * Phones have nothing like it, but every kernel has a driver.
 */
#ifndef G6_DISK_H
#define G6_DISK_H

#include "mem/bus.h"

struct gic;

/* The bus: configuration space, followed by the window for the devices' memory. */
#define DISK_CONFIG_SIZE 0x100000
#define DISK_WINDOW_SIZE 0x100000

struct disk {
    int file;                   /* -1: there is no disk */
    bool read_only;
    uint64_t sectors;
    struct bus *bus;
    struct gic *gic;
    unsigned irq;

    uint32_t command, bar, line;                /* PCI configuration */
    uint64_t offered, accepted;                 /* virtio features */
    uint32_t offered_select, accepted_select;
    uint8_t status, isr;
    uint16_t queue_select, queue_size, last_seen;
    bool queue_enabled;
    uint64_t descriptors, available, used;      /* addresses of the queue's parts */
};

/* Without a file name there is no disk. */
bool disk_init(struct disk *d, const char *file, struct bus *bus, struct gic *gic, unsigned irq);
void disk_free(struct disk *d);
/* The configuration space at base, and the memory window after it. */
struct device disk_config_device(struct disk *d, uint64_t base);
struct device disk_window_device(struct disk *d, uint64_t base);

#endif
