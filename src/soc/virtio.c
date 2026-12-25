#include "soc/virtio.h"

#include <string.h>

#include "soc/gic.h"

/* Parts of a device's memory, and how big it all is. */
enum { COMMON = 0x0000, ISR = 0x1000, DEVICE = 0x2000, NOTIFY = 0x3000, BAR_SIZE = 0x4000 };

enum { COMMAND_MEMORY = 2, COMMAND_MASTER = 4, COMMAND_NO_INTX = 1 << 10 };
enum { STATUS_DRIVER_OK = 4, STATUS_NEEDS_RESET = 64 };
enum { DESC_NEXT = 1, DESC_WRITE = 2 };

struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};

static void update_irq(struct virtio *v)
{
    gic_set_level(v->pci->gic, 0, v->pci->irq + v->slot, v->isr && !(v->command & COMMAND_NO_INTX));
}

/* ---- Queues ---- */

bool virtio_running(const struct virtio *v, unsigned queue)
{
    return v->queues[queue].enabled && v->status & STATUS_DRIVER_OK && !(v->status & STATUS_NEEDS_RESET) &&
           v->command & COMMAND_MASTER;
}

void virtio_broken(struct virtio *v)
{
    v->status |= STATUS_NEEDS_RESET;
    v->isr |= 2;                                /* the configuration changed */
    update_irq(v);
}

/* Follow a chain of descriptors. */
static bool collect(struct virtio *v, const struct virtqueue *q, struct request *r)
{
    const uint8_t *table = bus_ram_ptr(v->pci->bus, q->descriptors, (uint64_t)q->size * 16);
    struct descriptor desc;
    uint16_t index = r->index;

    r->count = r->readable = 0;
    r->in = r->out = 0;
    do {
        if (!table || index >= q->size || r->count == q->size)
            return false;
        memcpy(&desc, table + index * 16, sizeof(desc));
        r->piece[r->count].data = bus_ram_ptr(v->pci->bus, desc.address, desc.length);
        r->piece[r->count].length = desc.length;
        if (!r->piece[r->count].data)
            return false;
        r->count++;
        if (desc.flags & DESC_WRITE) {
            r->in += desc.length;
        } else {
            if (r->in)
                return false;                   /* must come first */
            r->readable = r->count;
            r->out += desc.length;
        }
        index = desc.next;
    } while (desc.flags & DESC_NEXT);
    return true;
}

bool virtio_take(struct virtio *v, unsigned queue, struct request *r)
{
    struct virtqueue *q = &v->queues[queue];
    const uint8_t *available;
    uint16_t head;

    if (!virtio_running(v, queue))
        return false;
    available = bus_ram_ptr(v->pci->bus, q->available, 4 + 2 * (uint64_t)q->size);
    if (!available) {
        virtio_broken(v);
        return false;
    }
    head = __atomic_load_n((const uint16_t *)(const void *)(available + 2), __ATOMIC_ACQUIRE);
    if (head == q->last_seen)
        return false;
    memcpy(&r->index, available + 4 + 2 * (q->last_seen % q->size), 2);
    if ((uint16_t)(head - q->last_seen) > q->size || !collect(v, q, r)) {
        virtio_broken(v);
        return false;
    }
    q->last_seen++;
    return true;
}

void virtio_done(struct virtio *v, unsigned queue, const struct request *r, uint32_t written)
{
    struct virtqueue *q = &v->queues[queue];
    uint8_t *used = bus_ram_ptr(v->pci->bus, q->used, 4 + 8 * (uint64_t)q->size);
    const uint8_t *available = bus_ram_ptr(v->pci->bus, q->available, 4);
    struct { uint32_t id, length; } element = { r->index, written };
    uint16_t place, flags;

    if (!used || !available) {
        virtio_broken(v);
        return;
    }
    memcpy(&place, used + 2, 2);
    memcpy(used + 4 + 8 * (place % q->size), &element, 8);
    __atomic_store_n((uint16_t *)(void *)(used + 2), (uint16_t)(place + 1), __ATOMIC_SEQ_CST);
    flags = __atomic_load_n((const uint16_t *)(const void *)available, __ATOMIC_SEQ_CST);
    if (!(flags & 1)) {                         /* the driver wants an interrupt */
        v->isr |= 1;
        update_irq(v);
    }
}

/* Copy between a buffer and a place in the readable or the writable pieces. */
static uint64_t copy(const struct request *r, bool writable, uint64_t offset, uint8_t *b, uint64_t length)
{
    uint64_t done = 0;

    for (unsigned i = writable ? r->readable : 0; length && i < (writable ? r->count : r->readable); i++) {
        uint64_t n = r->piece[i].length;

        if (offset >= n) {
            offset -= n;
            continue;
        }
        n -= offset;
        if (n > length)
            n = length;
        if (writable)
            memcpy(r->piece[i].data + offset, b + done, n);
        else
            memcpy(b + done, r->piece[i].data + offset, n);
        done += n;
        length -= n;
        offset = 0;
    }
    return done;
}

uint64_t request_read(const struct request *r, uint64_t offset, void *buffer, uint64_t length)
{
    return copy(r, false, offset, buffer, length);
}

uint64_t request_write(const struct request *r, uint64_t offset, const void *buffer, uint64_t length)
{
    return copy(r, true, offset, (uint8_t *)(uintptr_t)buffer, length);
}

/* ---- The device's memory ---- */

static void reset(struct virtio *v)
{
    v->accepted = 0;
    v->offered_select = v->accepted_select = 0;
    v->status = v->isr = 0;
    v->queue_select = 0;
    for (unsigned i = 0; i < v->nqueues; i++)
        v->queues[i] = (struct virtqueue){ .size = VIRTIO_QUEUE_MAX };
    if (v->kind->reset)
        v->kind->reset(v->device);
    update_irq(v);
}

static void put_half(uint64_t *v, unsigned half, uint64_t value)
{
    unsigned shift = half * 32;

    *v = (*v & ~(0xffffffffull << shift)) | (value & 0xffffffff) << shift;
}

static uint64_t common_read(const struct virtio *v, uint64_t offset)
{
    static const struct virtqueue none;
    const struct virtqueue *q = v->queue_select < v->nqueues ? &v->queues[v->queue_select] : &none;

    switch (offset) {
    case 0x00: return v->offered_select;
    case 0x04: return v->offered_select < 2 ? v->offered >> (32 * v->offered_select) & 0xffffffff : 0;
    case 0x08: return v->accepted_select;
    case 0x0c: return v->accepted_select < 2 ? v->accepted >> (32 * v->accepted_select) & 0xffffffff : 0;
    case 0x10: case 0x1a: return 0xffff;        /* no MSI-X vector */
    case 0x12: return v->nqueues;
    case 0x14: return v->status;
    case 0x16: return v->queue_select;
    case 0x18: return q->size;
    case 0x1c: return q->enabled;
    case 0x20: return q->descriptors & 0xffffffff;
    case 0x24: return q->descriptors >> 32;
    case 0x28: return q->available & 0xffffffff;
    case 0x2c: return q->available >> 32;
    case 0x30: return q->used & 0xffffffff;
    case 0x34: return q->used >> 32;
    default: return 0;                          /* also the generation, and where to notify */
    }
}

static void common_write(struct virtio *v, uint64_t offset, uint64_t value)
{
    struct virtqueue *q;

    switch (offset) {
    case 0x00: v->offered_select = (uint32_t)value; return;
    case 0x08: v->accepted_select = (uint32_t)value; return;
    case 0x0c:
        if (v->accepted_select < 2)
            put_half(&v->accepted, v->accepted_select, value);
        return;
    case 0x14:
        if (!value)
            reset(v);
        else
            v->status = (uint8_t)value;
        return;
    case 0x16: v->queue_select = (uint16_t)value; return;
    }
    if (v->queue_select >= v->nqueues || v->queues[v->queue_select].enabled)
        return;
    q = &v->queues[v->queue_select];
    switch (offset) {
    case 0x18:
        if (value && value <= VIRTIO_QUEUE_MAX && !(value & (value - 1)))
            q->size = (uint16_t)value;
        break;
    case 0x1c: q->enabled = value == 1; break;
    case 0x20: case 0x24: put_half(&q->descriptors, offset >> 2 & 1, value); break;
    case 0x28: case 0x2c: put_half(&q->available, offset >> 2 & 1, value); break;
    case 0x30: case 0x34: put_half(&q->used, offset >> 2 & 1, value); break;
    }
}

/* The device whose memory this is. Makes offset relative to that. */
static struct virtio *find(struct pci *pci, uint64_t *offset, unsigned size)
{
    for (unsigned i = 0; i < pci->ndevices; i++) {
        struct virtio *v = pci->devices[i];
        uint64_t at = v->bar & (PCI_WINDOW_SIZE - 1);

        if (v->command & COMMAND_MEMORY && *offset >= at && *offset - at + size <= BAR_SIZE) {
            *offset -= at;
            return v;
        }
    }
    return NULL;
}

static bool window_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    struct virtio *v = find(opaque, &offset, size);

    *value = ~0ull >> (64 - 8 * size);          /* what PCI gives where nothing is */
    if (!v)
        return true;
    *value = 0;
    if (offset >= DEVICE && offset < NOTIFY) {
        uint8_t config[VIRTIO_CONFIG_SIZE] = { 0 };

        if (v->kind->read_config && offset - DEVICE + size <= sizeof(config)) {
            v->kind->read_config(v->device, config);
            memcpy(value, config + (offset - DEVICE), size);
        }
    } else if (offset == ISR) {
        *value = v->isr;
        v->isr = 0;
        update_irq(v);
    } else if (offset < ISR) {
        *value = common_read(v, offset);
        if (size == 8)
            *value |= common_read(v, offset + 4) << 32;
    }
    return true;
}

static bool window_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct virtio *v = find(opaque, &offset, size);

    if (!v)
        return true;
    if (offset < ISR) {
        common_write(v, offset, size == 8 ? value & 0xffffffff : value);
        if (size == 8)
            common_write(v, offset + 4, value >> 32);
    } else if (offset >= DEVICE && offset < DEVICE + VIRTIO_CONFIG_SIZE) {
        for (unsigned i = 0; v->kind->write_config && i < size; i++)
            v->kind->write_config(v->device, (unsigned)(offset - DEVICE) + i, (uint8_t)(value >> 8 * i));
    } else if (offset == NOTIFY && (value & 0xffff) < v->nqueues) {
        v->kind->notify(v->device, value & 0xffff);
    }
    return true;
}

/* ---- PCI configuration ---- */

/* One of the capabilities that say where the parts are, 32 bits at a time. */
static uint32_t capability(unsigned n, unsigned word)
{
    static const struct { uint32_t type, offset, length; } parts[] = {
        { 1, COMMON, 0x38 }, { 2, NOTIFY, 4 }, { 3, ISR, 1 }, { 4, DEVICE, VIRTIO_CONFIG_SIZE },
    };
    unsigned next = n < 3 ? 0x40 + 0x18 * (n + 1) : 0;

    switch (word) {
    case 0: return 9 | next << 8 | (parts[n].type == 2 ? 20u : 16u) << 16 | parts[n].type << 24;
    case 2: return parts[n].offset;
    case 3: return parts[n].length;
    default: return 0;                          /* BAR 0; notify multiplier 0 */
    }
}

/* Every device has one function, and there is only bus 0. */
static struct virtio *at(const struct pci *pci, uint64_t offset)
{
    return offset & 0x7000 || offset >> 15 >= pci->ndevices ? NULL : pci->devices[offset >> 15];
}

static bool config_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct virtio *v = at(opaque, offset);
    uint32_t word = 0;

    *value = ~0ull >> (64 - 8 * size);
    if (size == 8)
        return false;
    if (!v)
        return true;
    offset &= 0xfff;
    switch (offset & ~3ull) {
    case 0x00: word = (0x1040u + v->kind->id) << 16 | 0x1af4; break;
    case 0x04: word = v->command | 1u << 20 | (v->isr ? 1u << 19 : 0); break;
    case 0x08: word = v->kind->class_code << 8 | 1; break;      /* revision 1 */
    case 0x10: word = v->bar; break;
    case 0x2c: word = 0x1100u << 16 | 0x1af4; break;
    case 0x34: word = 0x40; break;
    case 0x3c: word = v->line | 1 << 8; break;  /* INTA */
    default:
        if (offset >= 0x40 && offset < 0x40 + 4 * 0x18)
            word = capability((unsigned)(offset - 0x40) / 0x18, (unsigned)(offset - 0x40) % 0x18 / 4);
    }
    *value &= word >> (offset & 3) * 8;
    return true;
}

static bool config_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct virtio *v = at(opaque, offset);

    if (!v)
        return true;
    offset &= 0xfff;
    if (offset == 0x04) {
        v->command = value & (COMMAND_MEMORY | COMMAND_MASTER | COMMAND_NO_INTX);
        update_irq(v);
    } else if (offset == 0x10 && size == 4) {
        v->bar = (uint32_t)value & ~(uint32_t)(BAR_SIZE - 1);
    } else if (offset == 0x3c) {
        v->line = value & 0xff;
    }
    return true;
}

void virtio_init(struct virtio *v, struct pci *pci, const struct virtio_kind *kind, void *device,
                 unsigned nqueues, uint64_t features)
{
    *v = (struct virtio){ .kind = kind, .device = device, .pci = pci, .slot = pci->ndevices,
                          .nqueues = nqueues, .offered = VIRTIO_VERSION_1 | features };
    for (unsigned i = 0; i < nqueues; i++)
        v->queues[i].size = VIRTIO_QUEUE_MAX;
    pci->devices[pci->ndevices++] = v;
}

void pci_init(struct pci *pci, struct bus *bus, struct gic *gic, unsigned irq)
{
    *pci = (struct pci){ .bus = bus, .gic = gic, .irq = irq };
}

struct device pci_config_device(struct pci *pci, uint64_t base)
{
    return (struct device){ "PCI configuration", base, PCI_CONFIG_SIZE, pci, config_read, config_write };
}

struct device pci_window_device(struct pci *pci, uint64_t base)
{
    return (struct device){ "PCI devices", base + PCI_CONFIG_SIZE, PCI_WINDOW_SIZE, pci, window_read, window_write };
}
