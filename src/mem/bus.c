#include "mem/bus.h"

#include <stdlib.h>
#include <string.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "a little-endian host is required"
#endif

bool bus_init(struct bus *bus, uint64_t ram_base, uint64_t ram_size)
{
    memset(bus, 0, sizeof(*bus));
    bus->ram = calloc(1, ram_size);
    bus->ram_base = ram_base;
    bus->ram_size = ram_size;
    bus->tags = calloc(1, ram_size / 16 + 1);        /* translated code may look at one too many */
    return bus->ram && bus->tags;
}

void bus_free(struct bus *bus)
{
    free(bus->ram);
    free(bus->tags);
    bus->ram = bus->tags = NULL;
}

bool bus_add_device(struct bus *bus, const struct device *dev)
{
    unsigned at = 0;

    while (at < bus->ndevices && bus->devices[at].base < dev->base)
        at++;
    if (bus->ndevices == BUS_MAX_DEVICES ||
        (at && dev->base - bus->devices[at - 1].base < bus->devices[at - 1].size) ||
        (at < bus->ndevices && bus->devices[at].base - dev->base < dev->size))
        return false;
    memmove(bus->devices + at + 1, bus->devices + at, (bus->ndevices - at) * sizeof(*dev));
    bus->devices[at] = *dev;
    bus->ndevices++;
    return true;
}

void *bus_ram_ptr(struct bus *bus, uint64_t addr, uint64_t len)
{
    uint64_t off = addr - bus->ram_base;

    if (addr < bus->ram_base || off > bus->ram_size || len > bus->ram_size - off)
        return NULL;
    return bus->ram + off;
}

static struct device *find_device(struct bus *bus, uint64_t addr, unsigned size)
{
    unsigned low = 0, high = bus->ndevices;
    struct device *d;

    while (low < high) {
        unsigned middle = (low + high) / 2;

        if (bus->devices[middle].base <= addr)
            low = middle + 1;
        else
            high = middle;
    }
    d = low ? &bus->devices[low - 1] : &bus->fallback;
    if (addr - d->base >= d->size)
        d = &bus->fallback;
    return addr >= d->base && addr - d->base < d->size && size <= d->size - (addr - d->base) ? d : NULL;
}

bool bus_read(struct bus *bus, uint64_t addr, unsigned size, uint64_t *value)
{
    void *p = bus_ram_ptr(bus, addr, size);
    struct device *d;

    if (p) {
        *value = 0;
        memcpy(value, p, size);
        return true;
    }
    d = find_device(bus, addr, size);
    return d && d->read(d->opaque, addr - d->base, size, value);
}

bool bus_write(struct bus *bus, uint64_t addr, unsigned size, uint64_t value)
{
    void *p = bus_ram_ptr(bus, addr, size);
    struct device *d;

    if (p) {
        memcpy(p, &value, size);
        return true;
    }
    d = find_device(bus, addr, size);
    return d && d->write(d->opaque, addr - d->base, size, value);
}
