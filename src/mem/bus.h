/* Physical address bus: one RAM block plus memory-mapped devices. */
#ifndef G6_BUS_H
#define G6_BUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BUS_MAX_DEVICES 256

struct device {
    const char *name;
    uint64_t base, size;
    void *opaque;
    /* Return false for a register or access size the device does not model. */
    bool (*read)(void *opaque, uint64_t offset, unsigned size, uint64_t *value);
    bool (*write)(void *opaque, uint64_t offset, unsigned size, uint64_t value);
};

struct bus {
    uint8_t *ram;
    uint8_t *tags;          /* MTE allocation tags, one byte for 16 bytes of RAM */
    uint64_t ram_base, ram_size;
    struct device devices[BUS_MAX_DEVICES];     /* by address */
    unsigned ndevices;
    struct device fallback;     /* for addresses in its range that no other device has */
};

bool bus_init(struct bus *bus, uint64_t ram_base, uint64_t ram_size);
void bus_free(struct bus *bus);
/* False if there are too many, or one is there already. */
bool bus_add_device(struct bus *bus, const struct device *dev);
/* size is 1, 2, 4 or 8. Little-endian. */
bool bus_read(struct bus *bus, uint64_t addr, unsigned size, uint64_t *value);
bool bus_write(struct bus *bus, uint64_t addr, unsigned size, uint64_t value);
/* Host pointer to a range of RAM, or NULL if it is not entirely RAM. */
void *bus_ram_ptr(struct bus *bus, uint64_t addr, uint64_t len);

#endif
