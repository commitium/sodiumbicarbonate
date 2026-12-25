#include "soc/smmu.h"

#include <string.h>

enum {
    IDR0 = 0x00, IDR1 = 0x04, IDR3 = 0x0c, IDR5 = 0x14, IIDR = 0x18, AIDR = 0x1c,
    CR0 = 0x20, CR0ACK = 0x24, CR1 = 0x28, CR2 = 0x2c, GBPA = 0x44,
    IRQ_CTRL = 0x50, IRQ_CTRLACK = 0x54, GERROR = 0x60, GERRORN = 0x64,
    GERROR_IRQ_CFG0 = 0x68, GERROR_IRQ_CFG1 = 0x70,
    STRTAB_BASE = 0x80, STRTAB_BASE_CFG = 0x88,
    CMDQ_BASE = 0x90, CMDQ_PROD = 0x98, CMDQ_CONS = 0x9c,
    EVENTQ_BASE = 0xa0, EVENTQ_IRQ_CFG0 = 0xb0, EVENTQ_IRQ_CFG1 = 0xb8,
    PRIQ_BASE = 0xc0, PRIQ_IRQ_CFG0 = 0xd0, PRIQ_IRQ_CFG1 = 0xd8,
    SECURE_BANK = 0x8000, SECURE_BANK_END = 0x9000, SECURE_INIT = 0x3c, PAGE1 = 0x10000,
};
enum { COMMANDS, EVENTS, REQUESTS };            /* the queues */
enum { CR0_SMMUEN = 1, CR0_EVENTQEN = 4, CR0_CMDQEN = 8 };
enum { ERROR_COMMAND = 1, ERROR_EVENTS = 4 };
enum { GBPA_ABORT = 1 << 20 };
#define GBPA_UPDATE 0x80000000u
#define OVERFLOW 0x80000000u
#define ADDRESS 0xffffffffff000ull              /* bits 51:12 */

/*
 * Two-level stream and context tables, 16-bit ASIDs and VMIDs, access and dirty flags,
 * coherent table walks, AArch64 tables, both stages; no stalling, MSIs or page requests.
 */
#define IDR0_VALUE (1u << 27 | 1u << 24 | 2u << 21 | 1u << 19 | 1u << 18 | 1u << 12 | 2u << 6 | \
                    1u << 4 | 2u << 2 | 1u << 1 | 1u << 0)
/* Attributes can be overridden, queues of 2^19, 20 bits of substream and 24 of stream. */
#define IDR1_VALUE (1u << 27 | 1u << 26 | 19u << 21 | 19u << 16 | 20u << 6 | 24u)
#define SECURE_IDR1_VALUE (1u << 31 | 24u)      /* there is secure state; as many streams */
#define IDR3_VALUE (1u << 10)                   /* invalidation of ranges */
#define IDR5_VALUE (7u << 4 | 2u)               /* all page sizes, 40-bit addresses */
#define IIDR_VALUE (0x487u << 20 | 1u << 16 | 1u << 12 | 0x43b)     /* MMU-700 r1p1 */

enum fault {
    FAULT_NONE = 0, FAULT_STREAM = 0x02, FAULT_STREAM_FETCH = 0x03, FAULT_STREAM_ENTRY = 0x04,
    FAULT_CONTEXT_FETCH = 0x09, FAULT_CONTEXT = 0x0a, FAULT_WALK = 0x0b,
    FAULT_TRANSLATION = 0x10, FAULT_ADDRESS_SIZE = 0x11, FAULT_ACCESS = 0x12, FAULT_PERMISSION = 0x13,
    FAULT_SILENT = 0x100,                       /* no event for it */
};

struct request {
    uint32_t stream;
    uint64_t address;
    bool write;
    /* Filled in for the event: */
    bool stage2;
    uint64_t ipa;
};

/* One stage's configuration. */
struct stage {
    uint64_t table;
    unsigned size;                              /* bits of input address */
    unsigned page;                              /* bits: 12, 14 or 16 */
    int level;                                  /* to start at */
    bool set_access, set_dirty, second, ignore_access;
};

static bool load(struct smmu *s, uint64_t address, void *data, unsigned length)
{
    const void *p = bus_ram_ptr(s->bus, address, length);

    if (p)
        memcpy(data, p, length);
    return p != NULL;
}

static uint64_t bits(uint64_t v, unsigned high, unsigned low)
{
    return v >> low & ((2ull << (high - low)) - 1);
}

/* ---- Queues ---- */

static unsigned queue_log2(const struct smmu *s, unsigned q)
{
    unsigned n = s->queue[q] & 31;

    return n > 19 ? 19 : n;
}

static uint64_t queue_entry(const struct smmu *s, unsigned q, uint32_t index, unsigned size)
{
    return (s->queue[q] & 0xfffffffffffe0ull) + (uint64_t)(index & ((1u << queue_log2(s, q)) - 1)) * size;
}

static uint32_t next_index(const struct smmu *s, unsigned q, uint32_t index)
{
    return (index + 1) & ((2u << queue_log2(s, q)) - 1);        /* with the wrap flag */
}

static void report_error(struct smmu *s, uint32_t error)
{
    if ((s->gerror ^ s->gerrorn) & error)
        return;                                 /* there is one already */
    s->gerror ^= error;
    if (s->irq_ctrl & 1)
        line_pulse(&s->errors);
}

static void add_event(struct smmu *s, enum fault fault, const struct request *r)
{
    uint64_t event[4] = {
        (uint64_t)fault | (uint64_t)r->stream << 32,
        (uint64_t)!r->write << 35 | (uint64_t)r->stage2 << 39 | 2ull << 40,
        r->address, r->ipa & ADDRESS,
    };
    uint32_t prod = s->prod[EVENTS] & ~OVERFLOW, cons = s->cons[EVENTS] & ~OVERFLOW;
    void *p;

    if (!(s->cr0 & CR0_EVENTQEN) || fault == FAULT_SILENT)
        return;
    if ((prod ^ cons) == 1u << queue_log2(s, EVENTS)) {         /* full */
        if (!((s->prod[EVENTS] ^ s->cons[EVENTS]) & OVERFLOW))
            s->prod[EVENTS] ^= OVERFLOW;
        return;
    }
    p = bus_ram_ptr(s->bus, queue_entry(s, EVENTS, prod, 32), 32);
    if (!p) {
        report_error(s, ERROR_EVENTS);
        return;
    }
    memcpy(p, event, 32);
    s->prod[EVENTS] = (s->prod[EVENTS] & OVERFLOW) | next_index(s, EVENTS, prod);
    if (s->irq_ctrl & 4)
        line_pulse(&s->events);
}

/* Commands are about what this SMMU does not cache, so most need nothing done. */
static void run_commands(struct smmu *s)
{
    uint32_t mask = (2u << queue_log2(s, COMMANDS)) - 1;

    while ((s->cr0 & CR0_CMDQEN) && !((s->gerror ^ s->gerrorn) & ERROR_COMMAND) &&
           (s->cons[COMMANDS] & mask) != (s->prod[COMMANDS] & mask)) {
        uint32_t cons = s->cons[COMMANDS] & mask, error = 0;
        uint64_t command[2];

        if (!load(s, queue_entry(s, COMMANDS, cons, 16), command, 16)) {
            error = 2;
        } else {
            switch (command[0] & 0xff) {
            case 0x01: case 0x02:                               /* prefetch */
            case 0x03: case 0x04: case 0x05: case 0x06:         /* configuration */
            case 0x10: case 0x11: case 0x12: case 0x13:         /* TLB */
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x28: case 0x2a: case 0x30:
            case 0x44: case 0x45:                               /* stalled transactions */
                break;
            case 0x46:                                          /* sync */
                break;
            default:
                error = 1;
            }
        }
        if (error) {
            s->cons[COMMANDS] = cons | error << 24;
            report_error(s, ERROR_COMMAND);
            return;
        }
        s->cons[COMMANDS] = next_index(s, COMMANDS, cons);
    }
}

/* ---- Translation ---- */

static enum fault walk(struct smmu *s, const struct stage *st, const struct stage *second,
                       struct request *r, uint64_t in, bool write, uint64_t *out, unsigned *block);

/* The address of a table or context descriptor, which the second stage may translate too. */
static enum fault table_address(struct smmu *s, const struct stage *second, struct request *r, uint64_t *address)
{
    unsigned block;

    return second ? walk(s, second, NULL, r, *address, false, address, &block) : FAULT_NONE;
}

static enum fault walk(struct smmu *s, const struct stage *st, const struct stage *second,
                       struct request *r, uint64_t in, bool write, uint64_t *out, unsigned *block)
{
    unsigned stride = st->page - 3;
    uint64_t table = st->table;
    enum fault fault;

    r->stage2 = st->second;
    if (st->second)
        r->ipa = in;
    if (st->size < 64 && in >> st->size)
        return FAULT_TRANSLATION;
    for (int level = st->level; level <= 3; level++) {
        unsigned shift = st->page + (unsigned)(3 - level) * stride;
        uint64_t index = in >> shift, address, d, *p;
        bool readable = true, writable;

        if (level != st->level)
            index &= (1ull << stride) - 1;
        address = table + index * 8;
        if ((fault = table_address(s, second, r, &address)) != FAULT_NONE)
            return fault;
        r->stage2 = st->second;
        p = bus_ram_ptr(s->bus, address, 8);
        if (!p)
            return FAULT_WALK;
        d = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if (!(d & 1) || (level == 3 && !(d & 2)))
            return FAULT_TRANSLATION;
        if (level < 3 && (d & 2)) {
            table = d & ADDRESS & ~((1ull << st->page) - 1);
            continue;
        }
        if (!level || (level == 1 && st->page != 12))
            return FAULT_TRANSLATION;           /* no blocks this large */
        if (!(d & 1 << 10)) {
            if (!st->set_access && !st->ignore_access)
                return FAULT_ACCESS;
            if (st->set_access)
                __atomic_fetch_or(p, 1 << 10, __ATOMIC_ACQ_REL);
        }
        if (st->second) {
            readable = d >> 6 & 1;
            writable = d >> 7 & 1;
        } else {
            writable = !(d >> 7 & 1);
        }
        if (write && !writable && st->set_dirty && d >> 51 & 1) {
            if (st->second)
                __atomic_fetch_or(p, 1 << 7, __ATOMIC_ACQ_REL);
            else
                __atomic_fetch_and(p, ~(1ull << 7), __ATOMIC_ACQ_REL);
            writable = true;
        }
        if (write ? !writable : !readable)
            return FAULT_PERMISSION;
        *out = (d & ADDRESS & ~((1ull << shift) - 1)) | (in & ((1ull << shift) - 1));
        *block = shift;
        return FAULT_NONE;
    }
    return FAULT_TRANSLATION;
}

static enum fault find_stream(struct smmu *s, uint32_t stream, uint64_t entry[8])
{
    unsigned log2 = s->table_config & 63, split = s->table_config >> 6 & 31;
    uint64_t base = s->table & 0xfffffffffffc0ull, first;

    if (log2 < 32 && stream >> log2)
        return FAULT_STREAM;
    if ((s->table_config >> 16 & 3) != 1)
        return load(s, base + (uint64_t)stream * 64, entry, 64) ? FAULT_NONE : FAULT_STREAM_FETCH;
    if (!load(s, base + (uint64_t)(stream >> split) * 8, &first, 8))
        return FAULT_STREAM_FETCH;
    stream &= (1u << split) - 1;
    if (!(first & 31) || stream >> ((first & 31) - 1))
        return FAULT_STREAM;
    return load(s, (first & 0xfffffffffffc0ull) + (uint64_t)stream * 64, entry, 64) ? FAULT_NONE
                                                                                    : FAULT_STREAM_FETCH;
}

static bool second_stage(const uint64_t entry[8], struct stage *st)
{
    uint64_t v = entry[2];
    unsigned granule = bits(v, 47, 46) & 3, start = bits(v, 39, 38) & 3;

    st->second = true;
    st->table = entry[3] & 0xffffffffffff0ull;
    st->size = 64 - (unsigned)bits(v, 37, 32);
    st->page = granule == 0 ? 12 : granule == 1 ? 16 : 14;
    st->level = granule == 0 ? 2 - (int)start : 3 - (int)start;
    st->ignore_access = v >> 53 & 1;
    st->set_dirty = v >> 55 & 1;
    st->set_access = st->set_dirty || (v >> 56 & 1);
    return (v >> 51 & 1) && granule != 3 && st->level >= 0 && st->size <= 52;
}

static enum fault first_stage(struct smmu *s, const uint64_t entry[8], const struct stage *second,
                              struct request *r, struct stage *st)
{
    uint64_t address = entry[0] & 0xfffffffffffc0ull, cd[8];
    unsigned granule, levels;
    enum fault fault;

    if (entry[0] >> 59 && bits(entry[0], 5, 4)) {               /* two levels; substream 0 is used */
        uint64_t first;

        if ((fault = table_address(s, second, r, &address)) != FAULT_NONE)
            return fault;
        if (!load(s, address, &first, 8))
            return FAULT_CONTEXT_FETCH;
        if (!(first & 1))
            return FAULT_CONTEXT;
        address = first & ADDRESS;
    }
    if ((fault = table_address(s, second, r, &address)) != FAULT_NONE)
        return fault;
    if (!load(s, address, cd, 64))
        return FAULT_CONTEXT_FETCH;
    granule = (unsigned)bits(cd[0], 7, 6);
    if (!(cd[0] >> 31 & 1) || !(cd[0] >> 41 & 1) || (cd[0] >> 14 & 1) || granule == 3)
        return FAULT_CONTEXT;
    *st = (struct stage){
        .table = cd[1] & 0xffffffffffff0ull,
        .size = 64 - (unsigned)bits(cd[0], 5, 0),
        .page = granule == 0 ? 12 : granule == 1 ? 16 : 14,
        .ignore_access = cd[0] >> 35 & 1,
        .set_access = cd[0] >> 43 & 1, .set_dirty = cd[0] >> 42 & 1,
    };
    if (st->size <= st->page || st->size > 52)
        return FAULT_CONTEXT;
    levels = (st->size - st->page + st->page - 4) / (st->page - 3);
    st->level = 4 - (int)levels;
    return st->level >= 0 ? FAULT_NONE : FAULT_CONTEXT;
}

static enum fault translate(struct smmu *s, struct request *r, uint64_t *out, unsigned *block)
{
    struct stage one, two = { 0 };
    uint64_t entry[8], ipa;
    unsigned block2;
    enum fault fault;

    *out = r->address;
    *block = 12;
    if (!(s->cr0 & CR0_SMMUEN))
        return s->gbpa & GBPA_ABORT ? FAULT_SILENT : FAULT_NONE;
    if ((fault = find_stream(s, r->stream, entry)) != FAULT_NONE)
        return fault;
    if (!(entry[0] & 1))
        return FAULT_STREAM_ENTRY;
    switch (entry[0] >> 1 & 7) {
    case 4:                                     /* bypass */
        return FAULT_NONE;
    case 5:                                     /* the first stage only */
        fault = first_stage(s, entry, NULL, r, &one);
        return fault ? fault : walk(s, &one, NULL, r, r->address, r->write, out, block);
    case 6:                                     /* the second stage only */
        if (!second_stage(entry, &two))
            return FAULT_STREAM_ENTRY;
        return walk(s, &two, NULL, r, r->address, r->write, out, block);
    case 7:
        if (!second_stage(entry, &two))
            return FAULT_STREAM_ENTRY;
        fault = first_stage(s, entry, &two, r, &one);
        if (!fault)
            fault = walk(s, &one, &two, r, r->address, r->write, &ipa, block);
        if (!fault)
            fault = walk(s, &two, NULL, r, ipa, r->write, out, &block2);
        if (!fault && block2 < *block)
            *block = block2;
        return fault;
    default:
        return FAULT_SILENT;
    }
}

void *dma_pointer(const struct dma *d, uint64_t address, uint64_t *length, bool write)
{
    uint64_t at = address;

    if (d->smmu) {
        struct request r = { .stream = d->stream, .address = address, .write = write };
        unsigned block;
        enum fault fault = translate(d->smmu, &r, &at, &block);
        uint64_t left;

        if (fault) {
            add_event(d->smmu, fault, &r);
            return NULL;
        }
        left = (1ull << block) - (address & ((1ull << block) - 1));
        if (*length > left)
            *length = left;
    }
    return bus_ram_ptr(d->bus, at, *length);
}

static bool copy(const struct dma *d, uint64_t address, uint8_t *data, uint64_t length, bool write)
{
    while (length) {
        uint64_t n = length;
        void *p = dma_pointer(d, address, &n, write);

        if (!p)
            return false;
        if (write)
            memcpy(p, data, n);
        else
            memcpy(data, p, n);
        address += n;
        data += n;
        length -= n;
    }
    return true;
}

bool dma_read(const struct dma *d, uint64_t address, void *data, uint64_t length)
{
    return copy(d, address, data, length, false);
}

bool dma_write(const struct dma *d, uint64_t address, const void *data, uint64_t length)
{
    return copy(d, address, (uint8_t *)(uintptr_t)data, length, true);
}

/* ---- Registers ---- */

/* Where a 64-bit register is stored, if this is one or half of one. */
static uint64_t *wide_register(struct smmu *s, uint64_t offset)
{
    switch (offset & ~7ull) {
    case STRTAB_BASE: return &s->table;
    case CMDQ_BASE: return &s->queue[COMMANDS];
    case EVENTQ_BASE: return &s->queue[EVENTS];
    case PRIQ_BASE: return &s->queue[REQUESTS];
    case GERROR_IRQ_CFG0: return &s->msi[0][0];
    case GERROR_IRQ_CFG1: return &s->msi[0][1];
    case EVENTQ_IRQ_CFG0: return &s->msi[1][0];
    case EVENTQ_IRQ_CFG1: return &s->msi[1][1];
    case PRIQ_IRQ_CFG0: return &s->msi[2][0];
    case PRIQ_IRQ_CFG1: return &s->msi[2][1];
    }
    return NULL;
}

static uint32_t *index_register(struct smmu *s, uint64_t offset)
{
    uint64_t queue = (offset - CMDQ_BASE) / 16;

    if (offset < CMDQ_BASE || queue > REQUESTS)
        return NULL;
    return (offset & 15) == 8 ? &s->prod[queue] : (offset & 15) == 12 ? &s->cons[queue] : NULL;
}

static bool smmu_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    struct smmu *s = opaque;
    const uint64_t *wide;
    const uint32_t *index;

    if (offset >= SECURE_BANK && offset < SECURE_BANK_END) {
        *value = 0;
        offset -= SECURE_BANK;
        if (!s->bus->secure || !s->secure)
            return true;
        if (offset == IDR1)
            *value = SECURE_IDR1_VALUE;
        else if (offset >= CR0 && offset != SECURE_INIT)
            return smmu_read(s->secure, offset, size, value);
        return true;                            /* what was to be initialized, is */
    }
    if (offset >= PAGE1 + EVENTQ_BASE && offset < PAGE1 + 0x100)
        offset -= PAGE1;
    if ((wide = wide_register(s, offset)) != NULL) {
        *value = offset & 4 ? *wide >> 32 : *wide;
    } else if ((index = index_register(s, offset)) != NULL) {
        *value = *index;
    } else {
        switch (offset) {
        case IDR0: *value = IDR0_VALUE; break;
        case IDR1: *value = IDR1_VALUE; break;
        case IDR3: *value = IDR3_VALUE; break;
        case IDR5: *value = IDR5_VALUE; break;
        case IIDR: *value = IIDR_VALUE; break;
        case AIDR: *value = 2; break;
        case CR0: case CR0ACK: *value = s->cr0; break;
        case CR1: *value = s->cr1; break;
        case CR2: *value = s->cr2; break;
        case GBPA: *value = s->gbpa; break;
        case IRQ_CTRL: case IRQ_CTRLACK: *value = s->irq_ctrl; break;
        case GERROR: *value = s->gerror; break;
        case GERRORN: *value = s->gerrorn; break;
        case STRTAB_BASE_CFG: *value = s->table_config; break;
        default: *value = 0;
        }
    }
    return true;
}

static bool smmu_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct smmu *s = opaque;
    uint32_t v = (uint32_t)value, *index;
    uint64_t *wide;

    if (offset >= SECURE_BANK && offset < SECURE_BANK_END)
        return !s->bus->secure || !s->secure || smmu_write(s->secure, offset - SECURE_BANK, size, value);
    if (offset >= PAGE1 + EVENTQ_BASE && offset < PAGE1 + 0x100)
        offset -= PAGE1;
    if ((wide = wide_register(s, offset)) != NULL) {
        *wide = size == 8 ? value
              : offset & 4 ? (uint32_t)*wide | value << 32 : (*wide & ~0xffffffffull) | v;
        return true;
    }
    if ((index = index_register(s, offset)) != NULL) {
        *index = v;
        run_commands(s);
        return true;
    }
    switch (offset) {
    case CR0:
        s->cr0 = v & 0x1f;
        run_commands(s);
        break;
    case CR1: s->cr1 = v; break;
    case CR2: s->cr2 = v; break;
    case GBPA:
        if (v & GBPA_UPDATE)
            s->gbpa = v & ~GBPA_UPDATE;
        break;
    case IRQ_CTRL: s->irq_ctrl = v & 7; break;
    case GERRORN:
        s->gerrorn = v;
        run_commands(s);
        break;
    case STRTAB_BASE_CFG: s->table_config = v; break;
    }
    return true;
}

struct device smmu_device(struct smmu *s, struct bus *bus, uint64_t base)
{
    s->bus = bus;
    if (s->secure)
        s->secure->bus = bus;
    return (struct device){ .name = "smmu", .base = base, .size = SMMU_SIZE, .opaque = s,
                            .read = smmu_read, .write = smmu_write };
}
