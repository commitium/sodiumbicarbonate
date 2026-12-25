#include "soc/disk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "soc/gic.h"

/* Parts of the device's memory, and how big it all is. */
enum { COMMON = 0x0000, ISR = 0x1000, DEVICE = 0x2000, NOTIFY = 0x3000, BAR_SIZE = 0x4000 };

enum { COMMAND_MEMORY = 2, COMMAND_MASTER = 4, COMMAND_NO_INTX = 1 << 10 };
enum { STATUS_DRIVER_OK = 4, STATUS_NEEDS_RESET = 64 };

#define FEATURE_SEG_MAX (1ull << 2)
#define FEATURE_READ_ONLY (1ull << 5)
#define FEATURE_FLUSH (1ull << 9)
#define FEATURE_VERSION_1 (1ull << 32)

enum { REQUEST_IN = 0, REQUEST_OUT = 1, REQUEST_FLUSH = 4, REQUEST_ID = 8 };
enum { REPLY_OK = 0, REPLY_ERROR = 1, REPLY_UNSUPPORTED = 2 };
enum { DESC_NEXT = 1, DESC_WRITE = 2 };

#define QUEUE_MAX 256
#define SECTOR 512

struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};

/* The memory of a request, in the driver's pieces: first those to read. */
struct pieces {
    struct { uint8_t *data; uint32_t length; } piece[QUEUE_MAX];
    unsigned count, readable;
    uint64_t in, out;           /* bytes in the writable and the readable ones */
};

bool disk_init(struct disk *d, const char *file, struct bus *bus, struct gic *gic, unsigned irq)
{
    struct stat st;

    *d = (struct disk){ .file = -1, .bus = bus, .gic = gic, .irq = irq, .queue_size = QUEUE_MAX };
    if (!file)
        return true;
    d->file = open(file, O_RDWR | O_CLOEXEC);
    if (d->file < 0 && (errno == EACCES || errno == EROFS)) {
        d->file = open(file, O_RDONLY | O_CLOEXEC);
        d->read_only = true;
    }
    if (d->file < 0 || fstat(d->file, &st)) {
        perror(file);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "%s: not a regular file\n", file);
        return false;
    }
    d->sectors = (uint64_t)st.st_size / SECTOR;
    d->offered = FEATURE_VERSION_1 | FEATURE_FLUSH | FEATURE_SEG_MAX | (d->read_only ? FEATURE_READ_ONLY : 0);
    return true;
}

void disk_free(struct disk *d)
{
    if (d->file >= 0)
        close(d->file);
    d->file = -1;
}

static void update_irq(struct disk *d)
{
    gic_set_level(d->gic, 0, d->irq, d->isr && !(d->command & COMMAND_NO_INTX));
}

/* ---- Requests ---- */

/* Follow a chain of descriptors. */
static bool collect(struct disk *d, uint16_t index, struct pieces *p)
{
    const uint8_t *table = bus_ram_ptr(d->bus, d->descriptors, (uint64_t)d->queue_size * 16);
    struct descriptor desc;

    *p = (struct pieces){ 0 };
    do {
        if (!table || index >= d->queue_size || p->count == d->queue_size)
            return false;
        memcpy(&desc, table + index * 16, sizeof(desc));
        p->piece[p->count].data = bus_ram_ptr(d->bus, desc.address, desc.length);
        p->piece[p->count].length = desc.length;
        if (!p->piece[p->count].data)
            return false;
        p->count++;
        if (desc.flags & DESC_WRITE) {
            p->in += desc.length;
        } else {
            if (p->in)
                return false;                   /* must come first */
            p->readable = p->count;
            p->out += desc.length;
        }
        index = desc.next;
    } while (desc.flags & DESC_NEXT);
    return true;
}

/* Copy between a buffer and a place in the readable or the writable pieces. */
static void copy(struct pieces *p, bool writable, uint64_t offset, void *buffer, uint64_t length)
{
    uint8_t *b = buffer;

    for (unsigned i = writable ? p->readable : 0; length && i < (writable ? p->count : p->readable); i++) {
        uint64_t n = p->piece[i].length;

        if (offset >= n) {
            offset -= n;
            continue;
        }
        n -= offset;
        if (n > length)
            n = length;
        if (writable)
            memcpy(p->piece[i].data + offset, b, n);
        else
            memcpy(b, p->piece[i].data + offset, n);
        b += n;
        length -= n;
        offset = 0;
    }
}

static bool transfer_file(struct disk *d, bool write, uint8_t *data, uint64_t length, uint64_t place)
{
    while (length) {
        ssize_t n = write ? pwrite(d->file, data, length, (off_t)place)
                          : pread(d->file, data, length, (off_t)place);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        data += n;
        place += (uint64_t)n;
        length -= (uint64_t)n;
    }
    return true;
}

/* Move the data of a request: "skip" bytes at the start or the end are not data. */
static uint8_t move_data(struct disk *d, struct pieces *p, bool write, uint64_t sector)
{
    uint64_t length = write ? p->out - 16 : p->in - 1, skip = write ? 16 : 0, place = sector * SECTOR;

    if (length % SECTOR || sector > d->sectors || length / SECTOR > d->sectors - sector ||
        (write && d->read_only))
        return REPLY_ERROR;
    for (unsigned i = write ? 0 : p->readable; length; i++) {
        uint64_t n = p->piece[i].length;

        if (skip >= n) {
            skip -= n;
            continue;
        }
        n -= skip;
        if (n > length)
            n = length;
        if (!transfer_file(d, write, p->piece[i].data + skip, n, place))
            return REPLY_ERROR;
        place += n;
        length -= n;
        skip = 0;
    }
    return REPLY_OK;
}

/* Returns how many bytes were written to memory, or -1 if the request makes no sense. */
static int64_t serve(struct disk *d, uint16_t index)
{
    struct { uint32_t type, reserved; uint64_t sector; } header;
    struct pieces p;
    uint8_t reply = REPLY_UNSUPPORTED;
    char id[20] = "tensor-g6-emulator";

    if (!collect(d, index, &p) || p.out < sizeof(header) || !p.in)
        return -1;
    copy(&p, false, 0, &header, sizeof(header));
    switch (header.type) {
    case REQUEST_IN: reply = move_data(d, &p, false, header.sector); break;
    case REQUEST_OUT: reply = move_data(d, &p, true, header.sector); break;
    case REQUEST_FLUSH: reply = fdatasync(d->file) ? REPLY_ERROR : REPLY_OK; break;
    case REQUEST_ID:
        copy(&p, true, 0, id, p.in - 1 < sizeof(id) ? p.in - 1 : sizeof(id));
        reply = REPLY_OK;
        break;
    }
    copy(&p, true, p.in - 1, &reply, 1);        /* the last byte */
    return (int64_t)p.in;
}

static void run_queue(struct disk *d)
{
    uint8_t *available, *used;
    uint16_t head, index, flags, done;

    if (!d->queue_enabled || !(d->status & STATUS_DRIVER_OK) || d->status & STATUS_NEEDS_RESET ||
        !(d->command & COMMAND_MASTER))
        return;
    available = bus_ram_ptr(d->bus, d->available, 4 + 2 * (uint64_t)d->queue_size);
    used = bus_ram_ptr(d->bus, d->used, 4 + 8 * (uint64_t)d->queue_size);
    if (!available || !used)
        goto broken;
    memcpy(&head, available + 2, 2);
    if (head == d->last_seen)
        return;
    if ((uint16_t)(head - d->last_seen) > d->queue_size)
        goto broken;
    while (d->last_seen != head) {
        struct { uint32_t id, length; } element;
        int64_t length;

        memcpy(&index, available + 4 + 2 * (d->last_seen % d->queue_size), 2);
        length = serve(d, index);
        if (length < 0)
            goto broken;
        element.id = index;
        element.length = (uint32_t)length;
        memcpy(used + 4 + 8 * (d->last_seen % d->queue_size), &element, 8);
        done = ++d->last_seen;
        memcpy(used + 2, &done, 2);
    }
    memcpy(&flags, available, 2);
    if (!(flags & 1)) {                         /* the driver wants an interrupt */
        d->isr |= 1;
        update_irq(d);
    }
    return;
broken:
    d->status |= STATUS_NEEDS_RESET;
    d->isr |= 2;                                /* the configuration changed */
    update_irq(d);
}

/* ---- The device's memory ---- */

static void reset(struct disk *d)
{
    d->accepted = 0;
    d->offered_select = d->accepted_select = 0;
    d->status = d->isr = 0;
    d->queue_select = d->last_seen = 0;
    d->queue_size = QUEUE_MAX;
    d->queue_enabled = false;
    d->descriptors = d->available = d->used = 0;
    update_irq(d);
}

static void put_half(uint64_t *v, unsigned half, uint64_t value)
{
    unsigned shift = half * 32;

    *v = (*v & ~(0xffffffffull << shift)) | (value & 0xffffffff) << shift;
}

static uint64_t common_read(const struct disk *d, uint64_t offset)
{
    bool queue = d->queue_select == 0;          /* there is just one */

    switch (offset) {
    case 0x00: return d->offered_select;
    case 0x04: return d->offered_select < 2 ? d->offered >> (32 * d->offered_select) & 0xffffffff : 0;
    case 0x08: return d->accepted_select;
    case 0x0c: return d->accepted_select < 2 ? d->accepted >> (32 * d->accepted_select) & 0xffffffff : 0;
    case 0x10: case 0x1a: return 0xffff;        /* no MSI-X vector */
    case 0x12: return 1;
    case 0x14: return d->status;
    case 0x16: return d->queue_select;
    case 0x18: return queue ? d->queue_size : 0;
    case 0x1c: return queue && d->queue_enabled;
    case 0x20: return queue ? d->descriptors & 0xffffffff : 0;
    case 0x24: return queue ? d->descriptors >> 32 : 0;
    case 0x28: return queue ? d->available & 0xffffffff : 0;
    case 0x2c: return queue ? d->available >> 32 : 0;
    case 0x30: return queue ? d->used & 0xffffffff : 0;
    case 0x34: return queue ? d->used >> 32 : 0;
    default: return 0;                          /* also the generation and queue 0's notify offset */
    }
}

static void common_write(struct disk *d, uint64_t offset, uint64_t v)
{
    switch (offset) {
    case 0x00: d->offered_select = (uint32_t)v; return;
    case 0x08: d->accepted_select = (uint32_t)v; return;
    case 0x0c:
        if (d->accepted_select < 2)
            put_half(&d->accepted, d->accepted_select, v);
        return;
    case 0x14:
        if (!v)
            reset(d);
        else
            d->status = (uint8_t)v;
        return;
    case 0x16: d->queue_select = (uint16_t)v; return;
    }
    if (d->queue_select || d->queue_enabled)
        return;
    switch (offset) {
    case 0x18:
        if (v && v <= QUEUE_MAX && !(v & (v - 1)))
            d->queue_size = (uint16_t)v;
        break;
    case 0x1c: d->queue_enabled = v == 1; break;
    case 0x20: case 0x24: put_half(&d->descriptors, offset >> 2 & 1, v); break;
    case 0x28: case 0x2c: put_half(&d->available, offset >> 2 & 1, v); break;
    case 0x30: case 0x34: put_half(&d->used, offset >> 2 & 1, v); break;
    }
}

/* Is this a place in the device's memory? Makes offset relative to that. */
static bool in_bar(const struct disk *d, uint64_t *offset, unsigned size)
{
    uint64_t at = (d->bar & (DISK_WINDOW_SIZE - 1));

    if (d->file < 0 || !(d->command & COMMAND_MEMORY) || *offset < at || *offset - at + size > BAR_SIZE)
        return false;
    *offset -= at;
    return true;
}

static bool window_read(void *opaque, uint64_t offset, unsigned size, uint64_t *v)
{
    struct disk *d = opaque;

    *v = ~0ull >> (64 - 8 * size);              /* what PCI gives where nothing is */
    if (!in_bar(d, &offset, size))
        return true;
    *v = 0;
    if (offset >= DEVICE && offset < NOTIFY) {
        uint8_t config[64] = { 0 };
        uint32_t segments = QUEUE_MAX - 2;

        memcpy(config, &d->sectors, 8);
        memcpy(config + 12, &segments, 4);
        if (offset - DEVICE + size <= sizeof(config))
            memcpy(v, config + (offset - DEVICE), size);
    } else if (offset == ISR) {
        *v = d->isr;
        d->isr = 0;
        update_irq(d);
    } else if (offset < ISR) {
        *v = common_read(d, offset);
        if (size == 8)
            *v |= common_read(d, offset + 4) << 32;
    }
    return true;
}

static bool window_write(void *opaque, uint64_t offset, unsigned size, uint64_t v)
{
    struct disk *d = opaque;

    if (!in_bar(d, &offset, size))
        return true;
    if (offset < ISR) {
        common_write(d, offset, size == 8 ? v & 0xffffffff : v);
        if (size == 8)
            common_write(d, offset + 4, v >> 32);
    } else if (offset == NOTIFY) {
        run_queue(d);
    }
    return true;
}

/* ---- PCI configuration ---- */

/* One of the capabilities that say where the parts are, 32 bits at a time. */
static uint32_t capability(unsigned n, unsigned word)
{
    static const struct { uint32_t type, offset, length; } parts[] = {
        { 1, COMMON, 0x38 }, { 2, NOTIFY, 4 }, { 3, ISR, 1 }, { 4, DEVICE, 64 },
    };
    unsigned next = n < 3 ? 0x40 + 0x18 * (n + 1) : 0;

    switch (word) {
    case 0: return 9 | next << 8 | (parts[n].type == 2 ? 20u : 16u) << 16 | parts[n].type << 24;
    case 2: return parts[n].offset;
    case 3: return parts[n].length;
    default: return 0;                          /* BAR 0; notify multiplier 0 */
    }
}

static bool config_read(void *opaque, uint64_t offset, unsigned size, uint64_t *v)
{
    const struct disk *d = opaque;
    uint32_t word = 0;

    *v = ~0ull >> (64 - 8 * size);
    if (size == 8)
        return false;
    if (offset >= 0x1000 || d->file < 0)        /* only device 0, function 0 is there */
        return true;
    switch (offset & ~3ull) {
    case 0x00: word = 0x1042u << 16 | 0x1af4; break;
    case 0x04: word = d->command | 1u << 20 | (d->isr ? 1u << 19 : 0); break;
    case 0x08: word = 0x01800001; break;        /* some mass storage, revision 1 */
    case 0x10: word = d->bar; break;
    case 0x2c: word = 0x1100u << 16 | 0x1af4; break;
    case 0x34: word = 0x40; break;
    case 0x3c: word = d->line | 1 << 8; break;  /* INTA */
    default:
        if (offset >= 0x40 && offset < 0x40 + 4 * 0x18)
            word = capability((unsigned)(offset - 0x40) / 0x18, (unsigned)(offset - 0x40) % 0x18 / 4);
    }
    *v &= word >> (offset & 3) * 8;
    return true;
}

static bool config_write(void *opaque, uint64_t offset, unsigned size, uint64_t v)
{
    struct disk *d = opaque;

    if (offset >= 0x1000 || d->file < 0)
        return true;
    if (offset == 0x04) {
        d->command = v & (COMMAND_MEMORY | COMMAND_MASTER | COMMAND_NO_INTX);
        update_irq(d);
    } else if (offset == 0x10 && size == 4) {
        d->bar = (uint32_t)v & ~(uint32_t)(BAR_SIZE - 1);
    } else if (offset == 0x3c) {
        d->line = v & 0xff;
    }
    return true;
}

struct device disk_config_device(struct disk *d, uint64_t base)
{
    return (struct device){ "disk configuration", base, DISK_CONFIG_SIZE, d, config_read, config_write };
}

struct device disk_window_device(struct disk *d, uint64_t base)
{
    return (struct device){ "disk", base + DISK_CONFIG_SIZE, DISK_WINDOW_SIZE, d, window_read, window_write };
}
