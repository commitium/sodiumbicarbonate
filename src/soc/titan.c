#include "soc/titan.h"

#include <endian.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

#include "aes.h"
#include "sha256.h"

enum { APP_NUGGET, APP_AVB, APP_KEYMASTER, APP_WEAVER, APP_PROTOBUF, APP_IDENTITY, APP_FACE };
enum { SUCCESS, BAD_ARGUMENTS, INTERNAL, TOO_MUCH };

static const char magic[8] = "G6TITAN";

/* ---- Protocol buffers ---- */

struct reader {
    const uint8_t *p, *end;
};

/* A field that is a number, or bytes. */
struct field {
    unsigned number;
    uint64_t value;
    struct reader bytes;
};

static bool read_number(struct reader *r, uint64_t *v)
{
    *v = 0;
    for (unsigned shift = 0; r->p < r->end && shift < 64; shift += 7) {
        uint8_t b = *r->p++;

        *v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80))
            return true;
    }
    return false;
}

static size_t left(const struct reader *r)
{
    return (size_t)(r->end - r->p);
}

static bool next_field(struct reader *r, struct field *f)
{
    uint64_t v;

    *f = (struct field){ 0 };
    if (!read_number(r, &v))
        return false;
    f->number = (unsigned)(v >> 3);
    switch (v & 7) {
    case 0: return read_number(r, &f->value);
    case 1: case 5:
        v = (v & 7) == 1 ? 8 : 4;
        break;
    case 2:
        if (read_number(r, &v))
            break;
        return false;
    default: return false;
    }
    if (v > left(r))
        return false;
    f->bytes = (struct reader){ r->p, r->p + v };
    r->p += v;
    return true;
}

/* The one with this number, or nothing. */
static struct field get(struct reader message, unsigned number)
{
    struct field f;

    while (next_field(&message, &f))
        if (f.number == number)
            return f;
    return (struct field){ 0 };
}

/* Bytes that have to be of this length. */
static bool get_bytes(struct reader message, unsigned number, void *to, size_t length)
{
    struct field f = get(message, number);

    if (left(&f.bytes) != length)
        return false;
    memcpy(to, f.bytes.p, length);
    return true;
}

struct writer {
    uint8_t *p;
    uint32_t length, size;
};

static void put(struct writer *w, const void *data, size_t length)
{
    if (length <= w->size - w->length) {
        memcpy(w->p + w->length, data, length);
        w->length += (uint32_t)length;
    }
}

static void put_varint(struct writer *w, uint64_t v)
{
    uint8_t b;

    do {
        b = (uint8_t)((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
        put(w, &b, 1);
        v >>= 7;
    } while (v);
}

static void put_number(struct writer *w, unsigned number, uint64_t v)
{
    if (v) {                                    /* 0 is what is not there */
        put_varint(w, number << 3);
        put_varint(w, v);
    }
}

static void put_bytes(struct writer *w, unsigned number, const void *data, size_t length)
{
    put_varint(w, number << 3 | 2);
    put_varint(w, length);
    put(w, data, length);
}

/* ---- What it keeps ---- */

static bool save(const struct titan *t)
{
    return !t->file || pwrite(t->file, &t->memory, sizeof(t->memory), 0) == sizeof(t->memory);
}

static void make_random(void *p, size_t length)
{
    while (length) {
        size_t n = length < 256 ? length : 256;

        if (getrandom(p, n, 0) != (ssize_t)n)
            continue;
        p = (uint8_t *)p + n;
        length -= n;
    }
}

/* Forget what belonged to the last user. */
static void forget(struct titan *t)
{
    make_random(t->memory.secret, sizeof(t->memory.secret));
    memset(t->memory.slots, 0, sizeof(t->memory.slots));
}

bool titan_init(struct titan *t, const char *file)
{
    int fd = open(file, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    ssize_t n = fd < 0 ? 0 : pread(fd, &t->memory, sizeof(t->memory), 0);

    if (n != sizeof(t->memory) || memcmp(t->memory.magic, magic, sizeof(magic))) {
        if (n) {                                /* something else: leave it alone */
            close(fd);
            fd = -1;
        }
        t->memory = (struct titan_memory){ 0 };
        memcpy(t->memory.magic, magic, sizeof(magic));
        forget(t);
    }
    t->file = fd < 0 ? 0 : fd;
    make_random(t->nonce, sizeof(t->nonce));
    return fd >= 0 && save(t);
}

void titan_free(struct titan *t)
{
    if (t->file)
        close(t->file);
    t->file = 0;
}

/* ---- The system itself ---- */

enum {
    VERSION = 0x00, FLASH_BLOCK = 0x01, REBOOT = 0x02, ENABLE_UPDATE = 0x03, DEVICE_ID = 0x06, LONG_VERSION = 0x07,
    BOARD_ID = 0x0f, EVENT_REPORT = 0x10, PHONE_REBOOTS = 0x11, BIG_EVENT_REPORT = 0x1b, HAS_FEATURE = 0x1c,
    POWER_STATISTICS = 0x200,
};

static uint32_t nugget(struct titan *t, unsigned parameter, struct reader in, struct writer *out)
{
    static const char version[] = "0.0.3/emulated 2026-12-01 00:00:00 g6emu",
        versions[] = "RO_A:  * 0.0.3/emulated ok\nRO_B:    0.0.3/emulated ok\n"
                     "RW_A:  * 0.0.3/emulated ok\nRW_B:    0.0.3/emulated ok\n";
    uint64_t statistics[10] = { 1, t->now ? t->now(t->clock) * 1000 : 0, 1 }, magic_and_temperature = 0xc0deace1;
    uint32_t board[3] = { 0 };

    (void)in;
    switch (parameter) {
    case VERSION: put(out, version, sizeof(version)); return SUCCESS;
    case LONG_VERSION: put(out, versions, sizeof(versions)); return SUCCESS;
    case DEVICE_ID: put(out, "00000000-00000001", 18); return SUCCESS;
    case BOARD_ID: put(out, board, sizeof(board)); return SUCCESS;
    case HAS_FEATURE: put(out, "", 1); return SUCCESS;           /* 0: none of the optional ones */
    case EVENT_REPORT: case BIG_EVENT_REPORT: case PHONE_REBOOTS: return SUCCESS;
    case POWER_STATISTICS:
        statistics[4] = statistics[1];
        put(out, statistics, sizeof(statistics));
        put(out, &magic_and_temperature, 8);
        put(out, "\7\0\0", 4);                                  /* no button is pressed */
        return SUCCESS;
    }
    return BAD_ARGUMENTS;
}

/* ---- What the bootloader has to remember ---- */

enum { GET_STATE, LOAD, STORE, GET_LOCK, SET_DEVICE_LOCK = 6, SET_BOOT_LOCK, SET_OWNER_LOCK, SET_PRODUCTION,
       BOOTLOADER_DONE = 12 };
enum { DEVICE_LOCK = 1, BOOT_LOCK, OWNER_LOCK };

static uint32_t avb(struct titan *t, unsigned method, struct reader in, struct writer *out)
{
    uint64_t first = get(in, 1).value;

    switch (method) {
    case GET_STATE:
        put_number(out, 1, t->memory.versions[0]);
        /* Not "production", where nothing could be given to it: this is the factory, too. */
        put_number(out, 4, sizeof(t->memory.locks));
        put_bytes(out, 5, t->memory.locks, sizeof(t->memory.locks));
        return SUCCESS;
    case LOAD:
        if (first >= 8)
            return BAD_ARGUMENTS;
        put_number(out, 1, t->memory.versions[first]);
        return SUCCESS;
    case STORE:
        if (first >= 8)
            return BAD_ARGUMENTS;
        t->memory.versions[first] = get(in, 2).value;
        break;
    case GET_LOCK:
        if (first >= sizeof(t->memory.locks))
            return BAD_ARGUMENTS;
        put_number(out, 1, t->memory.locks[first]);
        return SUCCESS;
    case SET_DEVICE_LOCK: t->memory.locks[DEVICE_LOCK] = first != 0; break;
    case SET_BOOT_LOCK: t->memory.locks[BOOT_LOCK] = first != 0; break;
    case SET_OWNER_LOCK: t->memory.locks[OWNER_LOCK] = first != 0; break;
    case SET_PRODUCTION: case BOOTLOADER_DONE: return SUCCESS;
    default: return BAD_ARGUMENTS;
    }
    return save(t) ? SUCCESS : INTERNAL;
}

/* ---- Values that one only gets with their key, and not after many wrong ones ---- */

enum { GET_CONFIGURATION, WRITE, READ, ERASE_VALUE };
enum { WRONG_KEY = 1, THROTTLED };

/* Milliseconds until the next try. */
static uint64_t penalty(uint32_t failures)
{
    if (failures < 5)
        return 0;
    if (failures < 30)
        return failures % 5 ? 0 : 30000;
    return failures < 140 ? 30000ull << (failures - 30) / 10 : 86400000;
}

static uint32_t weaver(struct titan *t, unsigned method, struct reader in, struct writer *out)
{
    uint64_t number = get(in, 1).value, now = t->now ? t->now(t->clock) : 0;
    struct titan_slot *s = &t->memory.slots[number % TITAN_SLOTS];
    uint64_t *until = &t->wait_until[number % TITAN_SLOTS];
    uint8_t key[16], value[16];

    if (number >= TITAN_SLOTS)
        return BAD_ARGUMENTS;
    switch (method) {
    case GET_CONFIGURATION:
        put_number(out, 1, TITAN_SLOTS);
        put_number(out, 2, sizeof(s->key));
        put_number(out, 3, sizeof(s->value));
        return SUCCESS;
    case WRITE:
        if (!get_bytes(in, 2, key, sizeof(key)) || !get_bytes(in, 3, value, sizeof(value)))
            return BAD_ARGUMENTS;
        *s = (struct titan_slot){ 0 };
        memcpy(s->key, key, sizeof(key));
        memcpy(s->value, value, sizeof(value));
        *until = 0;
        break;
    case READ:
        if (!get_bytes(in, 2, key, sizeof(key)))
            return BAD_ARGUMENTS;
        if (now < *until) {
            put_number(out, 1, THROTTLED);
            put_number(out, 2, *until - now);
            return SUCCESS;
        }
        if (memcmp(key, s->key, sizeof(key))) {
            s->failures++;
            *until = now + penalty(s->failures);
            put_number(out, 1, WRONG_KEY);
            put_number(out, 2, *until - now);
        } else {
            put_bytes(out, 3, s->value, sizeof(s->value));
            if (!s->failures)
                return SUCCESS;
            s->failures = 0;
        }
        break;
    case ERASE_VALUE: memset(s->value, 0, sizeof(s->value)); break;
    default: return BAD_ARGUMENTS;
    }
    return save(t) ? SUCCESS : INTERNAL;
}

/* ---- StrongBox ---- */

enum {
    ADD_ENTROPY = 0, DELETE_KEY = 7, DELETE_ALL_KEYS = 8, ABORT_OPERATION = 13, SET_ROOT_OF_TRUST = 15, SET_BOOT_STATE = 16,
    GET_SHARING = 19, COMPUTE_SHARED = 20, SET_VERSIONS = 23, GET_BOOT_INFORMATION = 24, SET_SHARED = 25,
    DEVICE_LOCKED = 29, EARLY_BOOT_ENDED = 30, FACTORY_RESET_VALUE = 38, SET_MODULES = 43,
};
enum { OK = 0, INVALID_ARGUMENT = 38, NOT_CONFIGURED = 62, UNIMPLEMENTED = 65, HARDWARE_UNAVAILABLE = 68 };
enum { UNVERIFIED = 2 };

/* A key from a key (SP 800-108, in counter mode with CMAC). */
static void derive(const uint8_t key[32], const char *label, const uint8_t *context, size_t length, uint8_t out[32])
{
    uint8_t text[4 + 64 + 1 + 1024 + 4];
    size_t n = strlen(label);
    uint32_t bits = htobe32(256);
    struct aes a;

    aes_start(&a, key, 32);
    memcpy(text + 4, label, n + 1);
    memcpy(text + 4 + n + 1, context, length);
    memcpy(text + 4 + n + 1 + length, &bits, 4);
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t counter = htobe32(i + 1);

        memcpy(text, &counter, 4);
        aes_cmac(&a, text, 4 + n + 1 + length + 4, out + 16 * i);
    }
}

/* The key that all who can vouch for the user share, from what each of them contributes. */
static unsigned compute_shared(struct titan *t, struct reader in, struct writer *out)
{
    uint8_t context[1024], check[SHA256_SIZE];
    size_t length = 0;
    bool own = false;
    struct field f;
    struct hmac h;

    if (!t->memory.has_shared)
        return NOT_CONFIGURED;
    while (next_field(&in, &f)) {
        struct field seed = get(f.bytes, 1), nonce = get(f.bytes, 2);

        if (left(&seed.bytes) > 32 || left(&nonce.bytes) != 32 || length + 64 > sizeof(context))
            return INVALID_ARGUMENT;
        own |= !memcmp(nonce.bytes.p, t->nonce, 32);
        memcpy(context + length, seed.bytes.p, left(&seed.bytes));
        length += left(&seed.bytes);
        memcpy(context + length, nonce.bytes.p, 32);
        length += 32;
    }
    if (!own)
        return INVALID_ARGUMENT;
    derive(t->memory.shared, "KeymasterSharedMac", context, length, t->hmac_key);
    hmac_start(&h, t->hmac_key, sizeof(t->hmac_key));
    hmac_add(&h, "Keymaster HMAC Verification", 27);
    hmac_end(&h, check);
    put_bytes(out, 2, check, sizeof(check));
    return OK;
}

static unsigned strongbox(struct titan *t, unsigned method, struct reader in, struct writer *out)
{
    static const uint8_t no_key[32];
    uint8_t data[80], digest[SHA256_SIZE];
    struct writer inner = { data, 0, sizeof(data) };
    struct field f;
    struct hmac h;

    switch (method) {
    case ADD_ENTROPY: case DELETE_KEY: case ABORT_OPERATION: case SET_ROOT_OF_TRUST: case SET_BOOT_STATE:
    case SET_VERSIONS: case DEVICE_LOCKED: case EARLY_BOOT_ENDED: case SET_MODULES:
        return OK;
    case DELETE_ALL_KEYS:
        forget(t);
        save(t);
        return OK;
    case GET_SHARING:
        put_bytes(&inner, 2, t->nonce, sizeof(t->nonce));
        put_bytes(out, 2, data, inner.length);
        return OK;
    case COMPUTE_SHARED: return compute_shared(t, in, out);
    case GET_BOOT_INFORMATION:
        put_number(out, 2, 1);
        put_number(out, 3, UNVERIFIED);
        put_bytes(out, 4, no_key, sizeof(no_key));
        put_bytes(out, 5, t->boot_hash, sizeof(t->boot_hash));
        return OK;
    case SET_SHARED:
        if (get(in, 2).value) {                 /* is there one? */
            put_number(out, 2, t->memory.has_shared);
            return OK;
        }
        if (!get_bytes(in, 1, t->memory.shared, sizeof(t->memory.shared)))
            return INVALID_ARGUMENT;
        t->memory.has_shared = 1;
        save(t);
        return OK;
    case FACTORY_RESET_VALUE:
        f = get(in, 2);
        hmac_start(&h, t->memory.secret, sizeof(t->memory.secret));
        hmac_add(&h, get(in, 1).value ? "bootloader" : "system", 6);
        hmac_add(&h, f.bytes.p, left(&f.bytes));
        hmac_end(&h, digest);
        put_bytes(out, 2, digest, sizeof(digest));
        return OK;
    }
    return UNIMPLEMENTED;
}

/* All answers have an error first. */
static uint32_t keymaster(struct titan *t, unsigned method, struct reader in, struct writer *out)
{
    unsigned error = strongbox(t, method, in, out);

    if (error) {
        out->length = 0;
        put_number(out, 1, error);
        if (t->verbose)
            fprintf(stderr, "g6emu: Titan: StrongBox method %u: error %u\n", method, error);
    }
    return SUCCESS;
}

/* ---- Messages ---- */

uint32_t titan_call(struct titan *t, unsigned app, unsigned parameter, const uint8_t *in, uint32_t in_length,
                    uint8_t *out, uint32_t *length)
{
    struct reader r = { in, in + in_length };
    struct writer w = { out, 0, *length };
    uint32_t status = BAD_ARGUMENTS;

    switch (app) {
    case APP_NUGGET: status = nugget(t, parameter, r, &w); break;
    case APP_AVB: status = avb(t, parameter, r, &w); break;
    case APP_KEYMASTER: status = keymaster(t, parameter, r, &w); break;
    case APP_WEAVER: status = weaver(t, parameter, r, &w); break;
    }
    if (status && t->verbose)
        fprintf(stderr, "g6emu: Titan: app %u, %x (%u bytes): error %u\n", app, parameter, in_length, status);
    *length = w.length;
    return status;
}

static uint16_t checksum(const void *data, size_t length)
{
    uint16_t sum = 0;

    for (const uint8_t *p = data; length; p++, length--) {
        uint16_t v = (sum >> 8) ^ *p;

        for (unsigned i = 0; i < 8; i++)
            v = v & 1 ? v >> 1 ^ 0xa001 : v >> 1;
        sum = (uint16_t)(sum << 8) ^ v;
    }
    return sum;
}

enum { TRANSPORT = 1 << 30, IS_DATA = 1 << 29, MORE = 1 << 28 };
#define DONE (1u << 31)

bool titan_transfer(struct titan *t, uint32_t command, uint8_t *data, uint32_t length)
{
    unsigned number = command >> 16 & 0xff;
    struct titan_app *a = &t->apps[number % TITAN_APPS];
    struct {
        uint32_t status;
        uint16_t out_length, length, version, flags, sum, out_sum;
    } status = { .length = 16, .version = 1 };

    if (number >= TITAN_APPS) {
        if (command & TITAN_READ)
            memset(data, 0, length);
        return false;
    }
    if (command & TITAN_READ) {
        memset(data, 0, length);
        if (!(command & TRANSPORT))
            return true;
        if (command & IS_DATA) {
            if (!(command & MORE))
                a->out_read = 0;
            if (length > a->out_length - a->out_read)
                length = a->out_length - a->out_read;
            memcpy(data, a->out + a->out_read, length);
            a->out_read += length;
            return true;
        }
        status.status = a->status;
        status.out_length = (uint16_t)a->out_length;
        status.out_sum = checksum(a->out, a->out_length);
        status.sum = checksum(&status, sizeof(status));
        memcpy(data, &status, length < sizeof(status) ? length : sizeof(status));
        return true;
    }
    if (!(command & TRANSPORT)) {               /* go */
        a->out_length = sizeof(a->out);
        a->status = DONE | titan_call(t, number, command & 0xffff, a->in, a->in_length, a->out, &a->out_length);
        a->in_length = a->out_read = 0;
    } else if (command & IS_DATA) {
        if (!(command & MORE))
            a->in_length = 0;
        length = (command & 0xffff) < length ? command & 0xffff : length;
        if (length > sizeof(a->in) - a->in_length)
            return false;
        memcpy(a->in + a->in_length, data, length);
        a->in_length += length;
    } else {
        a->status = a->in_length = a->out_length = a->out_read = 0;
    }
    return true;
}
