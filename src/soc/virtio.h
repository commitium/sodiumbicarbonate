/*
 * Virtio devices (virtio 1.2) on a PCI Express bus of their own. Phones have nothing
 * like them, but every kernel has the drivers.
 */
#ifndef G6_VIRTIO_H
#define G6_VIRTIO_H

#include "mem/bus.h"

struct gic;

/* The bus: configuration space, followed by the window for the devices' memory. */
#define PCI_CONFIG_SIZE 0x100000
#define PCI_WINDOW_SIZE 0x100000
#define PCI_SLOTS 8             /* each with an interrupt of its own, one after the other */

#define VIRTIO_QUEUES 44
#define VIRTIO_QUEUE_MAX 256    /* descriptors */
#define VIRTIO_CONFIG_SIZE 256

#define VIRTIO_VERSION_1 (1ull << 32)

/* What makes a device a disk, say. All of these but notify may be NULL. */
struct virtio_kind {
    uint16_t id;                /* the kind of device, as the specification numbers them */
    uint32_t class_code;        /* PCI's, 24 bits */
    /* The driver has put something in a queue. */
    void (*notify)(void *device, unsigned queue);
    void (*read_config)(void *device, uint8_t config[VIRTIO_CONFIG_SIZE]);
    void (*write_config)(void *device, unsigned offset, uint8_t value);
    void (*reset)(void *device);
};

struct virtqueue {
    uint16_t size, last_seen;
    bool enabled;
    uint64_t descriptors, available, used;      /* addresses of its parts */
};

struct virtio {
    const struct virtio_kind *kind;
    void *device;
    struct pci *pci;
    unsigned slot, nqueues;

    uint32_t command, bar, line;                /* PCI configuration */
    uint64_t offered, accepted;                 /* features */
    uint32_t offered_select, accepted_select;
    uint8_t status, isr;
    uint16_t queue_select;
    struct virtqueue queues[VIRTIO_QUEUES];
};

struct pci {
    struct bus *bus;
    struct gic *gic;
    unsigned irq;               /* of slot 0 */
    unsigned ndevices;
    struct virtio *devices[PCI_SLOTS];
};

/*
 * What a driver put in a queue: memory in several pieces, first those that the device
 * reads and then those that it writes.
 */
struct request {
    struct { uint8_t *data; uint32_t length; } piece[VIRTIO_QUEUE_MAX];
    unsigned count, readable;   /* pieces */
    uint64_t in, out;           /* bytes to be written and to be read */
    uint16_t index;
};

void pci_init(struct pci *pci, struct bus *bus, struct gic *gic, unsigned irq);
/* The configuration space at base, and the memory window after it. */
struct device pci_config_device(struct pci *pci, uint64_t base);
struct device pci_window_device(struct pci *pci, uint64_t base);

/* Put a device in the next slot. VIRTIO_VERSION_1 is always among its features. */
void virtio_init(struct virtio *v, struct pci *pci, const struct virtio_kind *kind, void *device,
                 unsigned nqueues, uint64_t features);

/* Is the driver ready for this queue to be used? */
bool virtio_running(const struct virtio *v, unsigned queue);
/* Take the next request. False if there is none, or it makes no sense. */
bool virtio_take(struct virtio *v, unsigned queue, struct request *r);
/* Give it back, with so many bytes written, and interrupt if the driver wants that. */
void virtio_done(struct virtio *v, unsigned queue, const struct request *r, uint32_t written);
/* The driver did something that is not allowed. */
void virtio_broken(struct virtio *v);

/* Copy from the readable or to the writable part. Returns how much there was. */
uint64_t request_read(const struct request *r, uint64_t offset, void *buffer, uint64_t length);
uint64_t request_write(const struct request *r, uint64_t offset, const void *buffer, uint64_t length);

#endif
