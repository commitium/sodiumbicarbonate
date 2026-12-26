#include "soc/gsa.h"

#include <stdio.h>
#include <string.h>
#include <sys/random.h>

#include "sha256.h"

enum {
    CHIP_ID = 3, ECHO = 34, TPU_COMMAND = 51, UNLOAD_TPU = 52,
    TITAN_RESET = 60, TITAN_TRANSFER = 61, TITAN_CALL = 65,
    MAKE_KEY = 70, PASS_KEY = 71, DERIVE_SECRET = 72, PROGRAM_KEY = 73, RESTORE_KEYS = 74, SET_KEY_MODE = 75,
    AOC_COMMAND = 91, UNLOAD_AOC = 92, DEBUG_STATUS = 100, DEBUG_CHIP_ID = 101, ROM_VERSION = 140,
    STAY_AWAKE = 150, MAY_SLEEP = 151, SUSPENDING = 152, RESUMED = 153, DSP_COMMAND = 241, UNLOAD_DSP = 242,
    /* Only for Trusty: */
    SYSTEM_INFO = 206, DERIVE_KEY = 290, SET_BUFFER = 370,
};
enum { GENERIC_ERROR = 128, BAD_ARGUMENTS = 2 };
#define ANSWER 0x80000000u

static const char secret[] = "made-up secret of an emulated phone";

static uint64_t address(const uint32_t halves[2])
{
    return (uint64_t)halves[1] << 32 | halves[0];
}

/* ---- Keys ---- */

/* As many bytes as wanted that depend on the secret, what they are for, and the context. */
static void derive(const char *purpose, uint32_t number, const void *context, size_t length, uint8_t *out, size_t want)
{
    uint8_t block[SHA256_SIZE];

    for (uint32_t i = 0; want; i++) {
        size_t n = want < sizeof(block) ? want : sizeof(block);
        struct hmac h;

        hmac_start(&h, secret, sizeof(secret));
        hmac_add(&h, &i, 4);
        hmac_add(&h, purpose, strlen(purpose) + 1);
        hmac_add(&h, &number, 4);
        hmac_add(&h, context, length);
        hmac_end(&h, block);
        memcpy(out, block, n);
        out += n;
        want -= n;
    }
}

/*
 * A key for the storage never leaves this processor in the clear: it is wrapped, either to
 * be stored ("kept") or to be passed to the storage's driver ("passed").
 */
enum { KEY_SIZE = 32, NAME_SIZE = 16, TAG_SIZE = 16 };

struct wrapped {
    uint8_t name[NAME_SIZE];            /* depends on the key; what hides it depends on this */
    uint8_t key[KEY_SIZE];
    uint8_t tag[TAG_SIZE];
};

static void hide(struct wrapped *w, const char *kind)
{
    uint8_t mask[KEY_SIZE];

    derive(kind, 1, w->name, NAME_SIZE, mask, KEY_SIZE);
    for (unsigned i = 0; i < KEY_SIZE; i++)
        w->key[i] ^= mask[i];
}

static void wrap(struct wrapped *w, const char *kind, const uint8_t key[KEY_SIZE])
{
    derive(kind, 0, key, KEY_SIZE, w->name, NAME_SIZE);
    memcpy(w->key, key, KEY_SIZE);
    hide(w, kind);
    derive(kind, 2, w, NAME_SIZE + KEY_SIZE, w->tag, TAG_SIZE);
}

static bool unwrap(const void *data, size_t length, const char *kind, uint8_t key[KEY_SIZE])
{
    struct wrapped w;
    uint8_t tag[TAG_SIZE];

    if (length != sizeof(w))
        return false;
    memcpy(&w, data, sizeof(w));
    derive(kind, 2, &w, NAME_SIZE + KEY_SIZE, tag, TAG_SIZE);
    if (memcmp(tag, w.tag, TAG_SIZE))
        return false;
    hide(&w, kind);
    memcpy(key, w.key, KEY_SIZE);
    return true;
}

/*
 * The arguments: a buffer, its size, how much of that is used, and an option. Returns how much
 * the answer in the buffer uses, or -1 for a mistake.
 */
static int storage_key(const struct gsa *g, uint32_t command, const uint32_t *arguments)
{
    uint8_t buffer[sizeof(struct wrapped)], key[KEY_SIZE];
    uint32_t size = arguments[2], length = arguments[3];
    struct wrapped w;

    if (command == PROGRAM_KEY && !length)
        return 0;                               /* empty a slot */
    if (length > size || length > sizeof(buffer) || !dma_read(&g->dma, address(arguments), buffer, length))
        return -1;
    switch (command) {
    case MAKE_KEY:                              /* or take the one that is given */
        if (length == KEY_SIZE)
            memcpy(key, buffer, KEY_SIZE);
        else if (length || getrandom(key, KEY_SIZE, 0) != KEY_SIZE)
            return -1;
        wrap(&w, "kept", key);
        break;
    case PASS_KEY:
        if (!unwrap(buffer, length, "kept", key))
            return -1;
        wrap(&w, "passed", key);
        break;
    case DERIVE_SECRET:                         /* what the kernel may know, to encrypt names */
        if (!unwrap(buffer, length, "passed", key) || size < KEY_SIZE)
            return -1;
        derive("raw", 0, key, KEY_SIZE, buffer, KEY_SIZE);
        return dma_write(&g->dma, address(arguments), buffer, KEY_SIZE) ? KEY_SIZE : -1;
    default:
        /* The storage does not encrypt: its image on the host is readable. So this is all. */
        return unwrap(buffer, length, "passed", key) ? 0 : -1;
    }
    return size >= sizeof(w) && dma_write(&g->dma, address(arguments), &w, sizeof(w)) ? (int)sizeof(w) : -1;
}

/* ---- The Titan chip, which only this processor is connected to ---- */

/* The command, the size of the data and where it is. */
static bool transfer(const struct gsa *g, const uint32_t *arguments)
{
    uint8_t data[2048];
    uint32_t command = arguments[0], length = arguments[1];
    bool read = command & TITAN_READ;

    return length <= sizeof(data) && (read || dma_read(&g->dma, address(arguments + 2), data, length)) &&
           titan_transfer(g->titan, command, data, length) &&
           (!read || dma_write(&g->dma, address(arguments + 2), data, length));
}

/* The app and its parameter, where the data is and its length, and the same for the answer. */
static bool call(const struct gsa *g, const uint32_t *arguments, uint32_t results[2])
{
    uint8_t in[TITAN_DATA], out[TITAN_DATA];

    results[1] = arguments[7] < sizeof(out) ? arguments[7] : sizeof(out);
    if (arguments[4] > sizeof(in) || !dma_read(&g->dma, address(arguments + 2), in, arguments[4]))
        return false;
    results[0] = titan_call(g->titan, arguments[0], arguments[1], in, arguments[4], out, &results[1]);
    return dma_write(&g->dma, address(arguments + 5), out, results[1]);
}

/* ---- Messages ---- */

/* For Trusty only. The answer is an error, the number of results, and those. */
static bool trusted(const struct gsa *g, const uint32_t *message, uint32_t *answer)
{
    const uint32_t *arguments = message + 2;
    uint8_t context[256], key[256];
    uint32_t in, out;

    switch (message[0]) {
    case SYSTEM_INFO:                           /* flags for debugging, and ten counters against old firmware */
        answer[1] = 11;
        return true;
    case SET_BUFFER:                            /* what later commands pass data in: address and size */
        return true;
    case DERIVE_KEY:                            /* which one, the buffer and its size, and what is in it for that */
        in = arguments[4];
        out = arguments[5];
        answer[0] = BAD_ARGUMENTS;
        if (in <= sizeof(context) && out <= sizeof(key) && dma_read(&g->dma, address(arguments + 1), context, in)) {
            derive("trusty", arguments[0], context, in, key, out);
            if (!dma_write(&g->dma, address(arguments + 1), key, out))
                return true;
            answer[0] = 0;
            answer[1] = 2;
            answer[2] = out;
            answer[3] = arguments[0];
        }
        return true;
    }
    return false;
}

/*
 * A request is a command, the number of arguments and those; the answer is
 * the command, an error, the number of results and those.
 */
void gsa_message(void *opaque, struct mailbox *box, const uint32_t *message)
{
    const struct gsa *g = opaque;
    uint32_t answer[GSA_WORDS] = { message[0] | ANSWER };
    int length;

    switch (message[0]) {
    case ECHO:
        answer[2] = message[1] < GSA_WORDS - 3 ? message[1] : GSA_WORDS - 3;
        for (unsigned i = 0; i < answer[2]; i++)
            answer[3 + i] = message[2 + i];
        break;
    case CHIP_ID: case DEBUG_CHIP_ID:
        answer[2] = 2;
        answer[3] = 0x56e27a19;                 /* made up */
        answer[4] = 0x0c35b8d4;
        break;
    case DEBUG_STATUS: case ROM_VERSION:
        answer[2] = 1;
        break;
    case MAKE_KEY: case PASS_KEY: case DERIVE_SECRET: case PROGRAM_KEY:
        length = storage_key(g, message[0], message + 2);
        answer[1] = length < 0 ? BAD_ARGUMENTS : 0;
        answer[2] = length >= 0;
        answer[3] = length < 0 ? 0 : (uint32_t)length;
        break;
    case TITAN_TRANSFER:
        answer[1] = g->titan && transfer(g, message + 2) ? 0 : GENERIC_ERROR;
        break;
    case TITAN_CALL:
        answer[1] = g->titan && call(g, message + 2, answer + 3) ? 0 : GENERIC_ERROR;
        answer[2] = answer[1] ? 0 : 2;
        break;
    case TITAN_RESET:
        break;
    case STAY_AWAKE: case MAY_SLEEP: case SUSPENDING: case RESUMED: case RESTORE_KEYS: case SET_KEY_MODE:
    case UNLOAD_TPU: case UNLOAD_AOC: case UNLOAD_DSP:
        break;
    default:
        if (g->trusted && trusted(g, message, answer + 1))
            break;
        answer[1] = GENERIC_ERROR;
        if (g->verbose)
            fprintf(stderr, "g6emu: security processor: unknown command %u (%x, %x, %x, %x, %x, %x)\n", message[0],
                    message[2], message[3], message[4], message[5], message[6], message[7]);
    }
    mailbox_send(box, answer);
}
