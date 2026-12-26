#define _GNU_SOURCE             /* memmem() */
#include "soc/bootloader.h"

#include <endian.h>
#include <stdio.h>
#include <string.h>

#include "sha256.h"

/* Calls to Trusty. */
enum {
    RESTART = 0x3c000000, LET_RUN = 0x3c000003, CREATE_CHANNELS = 0x3200001e, REMOVE_CHANNELS = 0x3200001f,
    CHANNEL_COMMAND = 0x32000020,
};
#define API_VERSION 0xbc00000bu
enum { INTERRUPTED = -3, BUSY = -5 };
enum { PAGE = 4096 };

/* What is in the page: this, and then data. */
struct command {
    uint16_t code, flags;
    uint32_t status, channel, length;
    uint8_t data[PAGE - 16];
};
_Static_assert(sizeof(struct command) == PAGE, "one page");
enum { CONNECT = 1, GET_EVENT, SEND, RECEIVE, DISCONNECT };
enum { EVENT_READY = 1, EVENT_CLOSED = 4, EVENT_MESSAGE = 8 };

/* Messages to KeyMint, which answers with the code and an error. */
enum { SET_BOOT_PARAMETERS = 0x1000 << 2, SET_BOOT_PATCH_LEVEL = 0xd0000 << 2, ANSWER = 2 };
enum { NOT_VERIFIED = 2 };              /* the state of an unlocked phone */
static const char keymint[] = "com.android.trusty.keymaster";

static const char *property(const uint8_t *vbmeta, size_t size, const char *name)
{
    const uint8_t *p = memmem(vbmeta, size, name, strlen(name) + 1);

    p = p ? p + strlen(name) + 1 : NULL;
    return p && memchr(p, 0, size - (size_t)(p - vbmeta)) ? (const char *)p : "";
}

void bootloader_init(struct bootloader *b, struct ffa *ffa, uint64_t address, uint8_t *page,
                     const uint8_t *vbmeta, size_t size)
{
    unsigned version = 0, year = 0, month = 0, day = 0;
    uint64_t length = size < 256 || memcmp(vbmeta, "AVB0", 4) ? UINT64_MAX : 0;
    struct sha256 hash;

    *b = (struct bootloader){ .ffa = ffa, .address = address, .page = page };
    if (!length) {
        uint64_t parts[2];

        memcpy(parts, vbmeta + 12, sizeof(parts));
        length = 256 + be64toh(parts[0]) + be64toh(parts[1]);
    }
    if (length > size)
        return;
    sha256_start(&hash);
    sha256_add(&hash, vbmeta, length);
    sha256_end(&hash, b->digest);
    sscanf(property(vbmeta, size, "com.android.build.boot.os_version"), "%2u", &version);
    sscanf(property(vbmeta, size, "com.android.build.boot.security_patch"), "%4u-%2u-%2u", &year, &month, &day);
    b->os_version = version * 10000;
    b->os_patch = year * 100 + month;
    b->boot_patch = b->os_patch * 100 + day;
}

static void put(struct command *c, const void *data, uint32_t length)
{
    memcpy(c->data + c->length, data, length);
    c->length += length;
}

static void put_number(struct command *c, uint32_t v)
{
    put(c, &v, 4);
}

/* False if there are no more. */
static bool put_message(const struct bootloader *b, struct command *c)
{
    static const uint8_t no_key[32];

    switch (b->message) {
    case 0:
        put_number(c, SET_BOOT_PARAMETERS);
        put_number(c, b->os_version);
        put_number(c, b->os_patch);
        put_number(c, 0);                       /* not locked */
        put_number(c, NOT_VERIFIED);
        put_number(c, sizeof(no_key));
        put(c, no_key, sizeof(no_key));
        put_number(c, sizeof(b->digest));
        put(c, b->digest, sizeof(b->digest));
        return true;
    case 1:
        put_number(c, SET_BOOT_PATCH_LEVEL);
        put_number(c, b->boot_patch);
        return true;
    }
    return false;
}

/* What came of the call for the current step. Returns the next one. */
static int after(struct bootloader *b, int32_t result)
{
    const struct command *c = (const void *)b->page;
    uint32_t words[2];

    if (b->step != BOOT_VERSION && result < 0) {
        /* The other end may just not be there yet. */
        if (b->step == BOOT_CONNECT)
            return BOOT_CONNECT;
        fprintf(stderr, "g6emu: could not tell the secure world about the system (%d, %d)\n", b->step, result);
        return b->step < BOOT_DISCONNECT && b->step > BOOT_CREATE ? BOOT_REMOVE : BOOT_DONE;
    }
    memcpy(words, c->data, sizeof(words));
    switch (b->step) {
    case BOOT_CONNECT: b->channel = c->channel; break;
    case BOOT_CONNECTED: case BOOT_ANSWER:      /* the event, if there was one */
        if (words[0] & EVENT_CLOSED && !(words[0] & EVENT_MESSAGE)) {
            fprintf(stderr, "g6emu: the secure world does not want to know about the system\n");
            return BOOT_REMOVE;
        }
        if (!(words[0] & (b->step == BOOT_CONNECTED ? EVENT_READY : EVENT_MESSAGE)))
            return b->step;
        break;
    case BOOT_RECEIVE:
        if (c->length >= 8 && words[1])
            fprintf(stderr, "g6emu: the secure world did not accept message %u: error %d\n", b->message,
                    (int32_t)words[1]);
        b->message++;
        return BOOT_SEND;
    default: break;
    }
    return b->step + 1;
}

bool bootloader_next(struct bootloader *b, int32_t result, uint32_t call[4])
{
    struct command *c = (void *)b->page;
    unsigned before = b->step;

    memset(call, 0, 4 * sizeof(call[0]));
    if (!b->waiting && b->handle && (result == INTERRUPTED || result == BUSY)) {
        call[0] = RESTART;
        return true;
    }
    if (!b->handle) {                           /* the start: Trusty is there */
        b->handle = ffa_offer(b->ffa, b->address, 1);
        if (!b->handle)
            return false;
        call[0] = API_VERSION;
        call[1] = 5;
        return true;
    }
    if (!b->waiting) {
        b->step = after(b, result);
        if (b->step == before) {                /* not yet: give it time */
            b->waiting = true;
            call[0] = LET_RUN;
            return true;
        }
    }
    b->waiting = false;
    call[1] = (uint32_t)b->handle;
    call[2] = b->handle >> 32;
    call[3] = PAGE;
    memset(c, 0, sizeof(*c));
    c->channel = b->channel;
    switch (b->step) {
    case BOOT_CREATE: call[0] = CREATE_CHANNELS; return true;
    case BOOT_CONNECT:
        c->code = CONNECT;
        put(c, (uint64_t[2]){ 0 }, 16);
        put(c, keymint, sizeof(keymint));
        break;
    case BOOT_SEND:
        c->code = SEND;
        if (put_message(b, c))
            break;
        b->step = BOOT_DISCONNECT;
        /* fall through */
    case BOOT_DISCONNECT: c->code = DISCONNECT; break;
    case BOOT_CONNECTED: case BOOT_ANSWER:
        c->code = GET_EVENT;
        put(c, (uint64_t[1]){ 0 }, 8);
        break;
    case BOOT_RECEIVE: c->code = RECEIVE; break;
    case BOOT_REMOVE: call[0] = REMOVE_CHANNELS; return true;
    default:
        ffa_withdraw(b->ffa, b->handle);
        return false;
    }
    call[0] = CHANNEL_COMMAND;
    call[3] = 16 + c->length;
    return true;
}
