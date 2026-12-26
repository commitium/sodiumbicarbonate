#include "soc/ffa.h"

#include <stdlib.h>
#include <string.h>

#include "soc/tensor_g6.h"

#define PAGE 4096u
#define MAX_DESCRIPTION (1u << 20)

/* Function IDs. CALL_64 marks the variants with 64-bit arguments. */
enum {
    FFA_ERROR = 0x84000060, FFA_SUCCESS, FFA_INTERRUPT, FFA_VERSION, FFA_FEATURES, FFA_RX_RELEASE, FFA_RXTX_MAP,
    FFA_RXTX_UNMAP, FFA_PARTITION_INFO_GET, FFA_ID_GET, FFA_MEM_DONATE = 0x84000071, FFA_MEM_LEND, FFA_MEM_SHARE,
    FFA_MEM_RETRIEVE_REQ, FFA_MEM_RETRIEVE_RESP, FFA_MEM_RELINQUISH, FFA_MEM_RECLAIM,
    FFA_MEM_FRAG_RX = 0x8400007a, FFA_MEM_FRAG_TX, FFA_LAST = 0x8400008f,
};
#define CALL_64 0x40000000u

enum { NOT_SUPPORTED = -1, INVALID_PARAMETERS = -2, NO_MEMORY = -3, DENIED = -6 };

#define VERSION 0x10000u            /* 1.0 */
#define TRUSTY_ID 0x8000u           /* the normal world is 0 */

const uint32_t trusty_uuid[4] = { 0xf025ee40, 0x4c30bca2, 0x73a14c8c, 0xf18a7dc5 };

/* A description starts with this, and then the receivers. */
struct description {
    uint16_t sender;
    uint8_t attributes, reserved;
    uint32_t flags;
    uint64_t handle, tag;
    uint32_t reserved2, receivers;
    struct {
        uint16_t id;
        uint8_t permissions, flags;
        uint32_t ranges;            /* offset of the list of memory */
        uint64_t reserved;
    } receiver[];
};
_Static_assert(sizeof(struct description) == 32, "as in the specification");
enum { NOT_SECURE = 1 << 6 };       /* in attributes */
enum { TYPE_SHARE = 1 << 3, TYPE_LEND = 2 << 3 };       /* in flags */
#define ONE_RECEIVER (sizeof(struct description) + 16)

struct ffa_object {
    struct ffa_object *next;
    uint32_t size, filled;
    unsigned users;                 /* how often it was retrieved and not relinquished */
    union {
        struct description d;
        uint8_t bytes[1];
    };
};

static struct ffa_object **find(struct ffa *f, uint64_t handle)
{
    struct ffa_object **o = &f->objects;

    while (*o && (*o)->d.handle != handle)
        o = &(*o)->next;
    return o;
}

static void discard(struct ffa_object **o)
{
    struct ffa_object *gone = *o;

    *o = gone->next;
    free(gone);
}

static uint32_t smaller(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

/* The next piece of a description is in the sender's buffer. */
static int fill(struct ffa *f, struct ffa_object **where, uint32_t length, uint64_t x[8])
{
    struct ffa_object *o = *where;
    const struct ffa_client *c = &f->clients[0];
    uint64_t handle = o->d.handle;

    if (length > c->size || length > o->size - o->filled) {
        discard(where);
        return INVALID_PARAMETERS;
    }
    memcpy(o->bytes + o->filled, c->tx, length);
    if (!o->filled) {
        o->d.handle = handle;
        if (o->d.flags || o->d.receivers != 1) {
            discard(where);
            return INVALID_PARAMETERS;
        }
    }
    o->filled += length;
    x[2] = (uint32_t)handle;
    x[3] = handle >> 32;
    if (o->filled < o->size) {
        x[0] = FFA_MEM_FRAG_RX;
        x[1] = x[2];
        x[2] = x[3];
        x[3] = o->filled;
        x[4] = (uint32_t)o->d.sender << 16;
        return 1;
    }
    o->d.attributes |= NOT_SECURE;
    return 0;
}

/* Results: 0 is success with x[2] and x[3], 1 that all of x is set, and the others are errors. */
static int share(struct ffa *f, uint64_t x[8], uint32_t type)
{
    uint32_t total = (uint32_t)x[1], length = (uint32_t)x[2];
    struct ffa_object *o;
    int result;

    if (!f->clients[0].size || x[3] || (uint32_t)x[4] || length < ONE_RECEIVER || length > total)
        return INVALID_PARAMETERS;
    if (total > MAX_DESCRIPTION || !(o = calloc(1, sizeof(*o) + total)))
        return NO_MEMORY;
    o->size = total;
    o->d.handle = 0xffffffc0 + f->next_handle++;    /* any number will do; this has two halves */
    o->next = f->objects;
    f->objects = o;
    result = fill(f, &f->objects, length, x);
    if (result >= 0)
        o->d.flags = type;
    return result;
}

static int retrieve(struct ffa *f, struct ffa_client *c, bool secure, uint64_t x[8])
{
    const struct description *request = (const void *)c->tx;
    struct ffa_object *o;
    uint32_t length;

    if (!c->size || x[3] || (uint32_t)x[4] || (uint32_t)x[1] != (uint32_t)x[2] || x[1] < sizeof(*request) ||
        x[1] > c->size || (secure && (request->receivers != 1 || x[1] < ONE_RECEIVER)))
        return INVALID_PARAMETERS;
    o = *find(f, request->handle);
    if (!o || o->filled != o->size || (request->flags && request->flags != o->d.flags) ||
        (request->receivers && (request->sender != o->d.sender || request->tag != o->d.tag ||
                                request->receiver[0].id != o->d.receiver[0].id)))
        return INVALID_PARAMETERS;
    if (request->receivers)
        o->users++;
    length = smaller(o->size, c->size);
    memcpy(c->rx, o->bytes, length);
    if (!c->wants_security)
        ((struct description *)(void *)c->rx)->attributes &= (uint8_t)~NOT_SECURE;
    x[0] = FFA_MEM_RETRIEVE_RESP;
    x[1] = o->size;
    x[2] = length;
    x[3] = x[4] = 0;
    return 1;
}

static int next_piece(struct ffa *f, struct ffa_client *c, uint64_t x[8])
{
    struct ffa_object *o = *find(f, (uint32_t)x[1] | x[2] << 32);
    uint32_t offset = (uint32_t)x[3], length;

    if (!c->size || !o || offset >= o->filled)
        return INVALID_PARAMETERS;
    length = smaller(o->filled - offset, c->size);
    memcpy(c->rx, o->bytes + offset, length);
    x[0] = FFA_MEM_FRAG_TX;
    x[3] = length;
    return 1;
}

static int relinquish(struct ffa *f, const struct ffa_client *c)
{
    struct { uint64_t handle; uint32_t flags, count; uint16_t id; } request;
    struct ffa_object *o;

    if (!c->size)
        return INVALID_PARAMETERS;
    memcpy(&request, c->tx, sizeof(request));
    o = *find(f, request.handle);
    if (!o || request.flags || request.count != 1 || request.id != o->d.receiver[0].id)
        return INVALID_PARAMETERS;
    if (!o->users)
        return DENIED;
    o->users--;
    return 0;
}

static int map(struct ffa_client *c, struct bus *bus, uint64_t tx, uint64_t rx, uint32_t pages)
{
    uint64_t size = (uint64_t)pages * PAGE;

    if (c->size)
        return DENIED;
    if (!pages || pages > 16 || (tx | rx) % PAGE)
        return INVALID_PARAMETERS;
    c->tx = bus_ram_ptr(bus, tx, size);
    c->rx = bus_ram_ptr(bus, rx, size);
    if (!c->tx || !c->rx)
        return INVALID_PARAMETERS;
    c->size = (uint32_t)size;
    return 0;
}

static int features(struct ffa_client *c, uint32_t function, uint32_t properties, uint64_t x[8])
{
    x[2] = x[3] = 0;
    switch (function) {
    case FFA_MEM_RETRIEVE_REQ: case FFA_MEM_RETRIEVE_REQ | CALL_64:
        x[3] = 63;                      /* it may be retrieved 2^64 - 1 times */
        x[2] = properties & 2;
        if (x[2])
            c->wants_security = true;
        return 0;
    case FFA_RXTX_MAP: case FFA_RXTX_MAP | CALL_64:             /* buffers can be as small as 4K */
    case FFA_ERROR: case FFA_SUCCESS: case FFA_VERSION: case FFA_FEATURES: case FFA_RXTX_UNMAP: case FFA_ID_GET:
    case FFA_MEM_RETRIEVE_RESP: case FFA_MEM_FRAG_RX: case FFA_MEM_FRAG_TX: case FFA_MEM_SHARE:
    case FFA_MEM_SHARE | CALL_64: case FFA_MEM_LEND: case FFA_MEM_LEND | CALL_64: case FFA_MEM_RELINQUISH:
    case FFA_MEM_RECLAIM: case FFA_RX_RELEASE: case FFA_PARTITION_INFO_GET:
        return 0;
    }
    return NOT_SUPPORTED;
}

/* The only one there is. */
static int partitions(const struct ffa_client *c, uint64_t x[8])
{
    const struct { uint16_t id, cores; uint32_t properties; } info = { TRUSTY_ID, G6_NCORES, 0 };
    uint32_t wanted[4] = { (uint32_t)x[1], (uint32_t)x[2], (uint32_t)x[3], (uint32_t)x[4] };
    static const uint32_t all[4];

    if (!c->size || (memcmp(wanted, trusty_uuid, sizeof(trusty_uuid)) && memcmp(wanted, all, sizeof(all))))
        return INVALID_PARAMETERS;
    memcpy(c->rx, &info, sizeof(info));
    x[2] = 1;
    x[3] = sizeof(info);
    return 0;
}

bool ffa_call(struct ffa *f, struct bus *bus, bool secure, uint64_t x[8])
{
    uint32_t function = (uint32_t)x[0], base = function & ~CALL_64;
    struct ffa_client *c = &f->clients[secure];
    struct ffa_object **o;
    int result = NOT_SUPPORTED;

    if (base < FFA_ERROR || base > FFA_LAST)
        return false;
    if (function != base) {
        if (base != FFA_RXTX_MAP && base != FFA_MEM_SHARE && base != FFA_MEM_LEND && base != FFA_MEM_RETRIEVE_REQ)
            base = 0;
    } else if (base == FFA_RXTX_MAP) {
        x[1] = (uint32_t)x[1];
        x[2] = (uint32_t)x[2];
    } else {
        for (unsigned i = 1; i < 8; i++)
            x[i] = (uint32_t)x[i];
    }
    switch (base) {
    case FFA_VERSION:
        x[0] = x[1] >> 31 || x[1] >> 16 < VERSION >> 16 ? (uint32_t)NOT_SUPPORTED : VERSION;
        memset(x + 1, 0, 7 * sizeof(x[0]));
        return true;
    case FFA_FEATURES: result = features(c, (uint32_t)x[1], (uint32_t)x[2], x); break;
    case FFA_RXTX_MAP: result = map(c, bus, x[1], x[2], (uint32_t)x[3]); x[2] = x[3] = 0; break;
    case FFA_RXTX_UNMAP:
        result = c->size ? 0 : INVALID_PARAMETERS;
        c->size = 0;
        x[2] = x[3] = 0;
        break;
    case FFA_RX_RELEASE: result = 0; x[2] = x[3] = 0; break;
    case FFA_ID_GET: result = 0; x[2] = secure ? TRUSTY_ID : 0; x[3] = 0; break;
    case FFA_PARTITION_INFO_GET: result = partitions(c, x); break;
    case FFA_MEM_SHARE: case FFA_MEM_LEND:
        if (!secure)
            result = share(f, x, base == FFA_MEM_SHARE ? TYPE_SHARE : TYPE_LEND);
        break;
    case FFA_MEM_FRAG_TX:
        o = find(f, x[1] | x[2] << 32);
        result = secure || !*o || (*o)->filled == (*o)->size || x[4] != (uint32_t)(*o)->d.sender << 16
               ? INVALID_PARAMETERS : fill(f, o, (uint32_t)x[3], x);
        break;
    case FFA_MEM_FRAG_RX: result = next_piece(f, c, x); break;
    case FFA_MEM_RETRIEVE_REQ: result = retrieve(f, c, secure, x); break;
    case FFA_MEM_RELINQUISH: result = secure ? relinquish(f, c) : INVALID_PARAMETERS; x[2] = x[3] = 0; break;
    case FFA_MEM_RECLAIM:
        o = find(f, x[1] | x[2] << 32);
        result = secure || !*o || x[3] ? INVALID_PARAMETERS : (*o)->users ? DENIED : 0;
        if (!result)
            discard(o);
        x[2] = x[3] = 0;
        break;
    }
    if (result <= 0) {
        x[0] = result ? FFA_ERROR : FFA_SUCCESS;
        x[1] = 0;
        if (result) {
            x[2] = (uint32_t)result;
            x[3] = 0;
        }
        x[4] = 0;
    }
    x[5] = x[6] = x[7] = 0;
    return true;
}

uint64_t ffa_offer(struct ffa *f, uint64_t address, uint32_t pages)
{
    struct { uint32_t pages, ranges; uint64_t reserved, address; uint32_t count, reserved2; } memory = {
        .pages = pages, .ranges = 1, .address = address, .count = pages };
    uint32_t size = ONE_RECEIVER + sizeof(memory);
    struct ffa_object *o = calloc(1, sizeof(*o) + size);

    if (!o)
        return 0;
    o->size = o->filled = size;
    o->d.attributes = 0x2f | NOT_SECURE;        /* normal memory with caches, shared by all cores */
    o->d.flags = TYPE_SHARE;
    o->d.handle = 0xffffffc0 + f->next_handle++;
    o->d.receivers = 1;
    o->d.receiver[0].id = TRUSTY_ID;
    o->d.receiver[0].permissions = 2;           /* read and write */
    o->d.receiver[0].ranges = ONE_RECEIVER;
    memcpy(o->bytes + ONE_RECEIVER, &memory, sizeof(memory));
    o->next = f->objects;
    f->objects = o;
    return o->d.handle;
}

void ffa_withdraw(struct ffa *f, uint64_t handle)
{
    struct ffa_object **o = find(f, handle);

    if (*o && !(*o)->users)
        discard(o);
}

void ffa_free(struct ffa *f)
{
    while (f->objects)
        discard(&f->objects);
}
