#include "soc/cpm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "soc/frequencies.h"
#include "soc/statistics.h"
#include "soc/thermal.h"

/* The services a message can be for. */
enum {
    PING = 0, POWER_BLOCKS = 5, CONTROLLERS = 8, POWER_CHIP = 0x0a, TEMPERATURES = 0x0c, FREQUENCIES = 0x0e,
    STATISTICS = 0x68, METERS = 0x69,
};
enum { REQUEST = 1, RESPONSE = 2 };             /* kinds of message */

/* ---- Clocks, resets and power domains of the "local power controllers" ---- */

enum { SET_CLOCK = 2 };
enum { CLOCK_GET_RATE = 3, CLOCK_SET_RATE = 5 };

static struct cpm_clock *find_clock(struct cpm *c, unsigned group, unsigned number)
{
    struct cpm_clock *more;

    for (unsigned i = 0; i < c->nclocks; i++)
        if (c->clocks[i].group == group && c->clocks[i].number == number)
            return &c->clocks[i];
    more = realloc(c->clocks, (c->nclocks + 1) * sizeof(*more));
    if (!more)
        return NULL;
    c->clocks = more;
    more[c->nclocks] = (struct cpm_clock){ .group = (uint8_t)group, .number = (uint8_t)number };
    return &more[c->nclocks++];
}

static void controllers(struct cpm *c, const uint32_t in[3], uint32_t out[3])
{
    unsigned request = in[0] & 0xff, group = in[0] >> 8 & 0xff, number = in[0] >> 16 & 0xff;
    struct cpm_clock *clock;

    if (request != SET_CLOCK || !(clock = find_clock(c, group, number)))
        return;                                 /* 0: done */
    if (in[0] >> 24 == CLOCK_GET_RATE)
        out[0] = clock->rate;
    else if (in[0] >> 24 == CLOCK_SET_RATE)
        clock->rate = in[1];
}

/* ---- The power chip ---- */

enum { CHIP_REGISTER = 0, CHIP_REGULATOR = 1, CHIP_CLOCK = 2, CHIP_PIN = 3 };
enum { CHIP_BAD_TARGET = 1, CHIP_BAD_COMMAND = 2 };
enum { GET_VALID = 1, SET_VALID, GET_TIME, SET_TIME, ENABLE_ALARM, GET_ALARM, SET_ALARM };
#define TIME_START 1577836800                   /* the start of 2020 */

/* A setting's place; it starts as "initial". */
static uint32_t *setting(struct cpm *c, unsigned target, unsigned what, unsigned id, uint32_t initial)
{
    static uint32_t nowhere;
    uint32_t key = target << 24 | what << 16 | id;
    struct cpm_setting *more;

    for (unsigned i = 0; i < c->nsettings; i++)
        if (c->settings[i].key == key)
            return &c->settings[i].value;
    more = realloc(c->settings, (c->nsettings + 1) * sizeof(*more));
    if (!more)
        return &nowhere;
    c->settings = more;
    more[c->nsettings] = (struct cpm_setting){ key, initial };
    return &more[c->nsettings++].value;
}

static void power_chip(struct cpm *c, const uint32_t in[3], uint32_t out[3])
{
    unsigned target = in[0] >> 24, command = in[0] >> 16 & 0xff, id = in[0] & 0xffff;
    unsigned status = 0, what = (command - 1) / 2;
    bool set = !(command & 1);

    switch (target) {
    case CHIP_REGISTER:
        if (command == 1)
            out[1] = *setting(c, target, 0, id, 0);
        else
            *setting(c, target, 0, id, 0) = in[1];
        break;
    case CHIP_CLOCK:
        switch (command) {
        case GET_VALID: out[1] = 1; break;
        case SET_VALID: break;
        case GET_TIME: out[1] = (uint32_t)(time(NULL) + c->time_offset - TIME_START); break;
        case SET_TIME: c->time_offset = (int64_t)in[1] + TIME_START - time(NULL); break;
        case ENABLE_ALARM: *setting(c, target, 0, id, 0) = in[1]; break;
        case GET_ALARM:
            out[1] = *setting(c, target, 0, id, 0);
            out[2] = *setting(c, target, 1, id, 0);
            break;
        case SET_ALARM:
            *setting(c, target, 0, id, 0) = in[1];
            *setting(c, target, 1, id, 0) = in[2];
            break;
        }
        break;
    case CHIP_PIN:
        if (command > 7)                        /* 7 can only be read, so the order changes */
            set = command & 1, what = command / 2;
        /* fall through */
    case CHIP_REGULATOR:
        if (!command || command > 11) {
            status = CHIP_BAD_COMMAND;
            break;
        }
        /* The bootloader leaves the supplies on. */
        if (set)
            *setting(c, target, what, id, 0) = in[1];
        else
            out[1] = *setting(c, target, what, id, target == CHIP_REGULATOR && !what);
        break;
    default:
        status = CHIP_BAD_TARGET;
    }
    out[0] = status << 24;
}

/* ---- Files ----
 *
 * What there is on the phone is not known, only what the drivers ask for. So whatever
 * is looked up exists from then on, holding 0. Folders list only what was published.
 */

enum {
    FILES_VERSION, FILES_ROOT, FILES_COUNT, FILES_CHILD, FILES_FIND, FILES_FIND_LONG,
    FILES_DESCRIBE, FILES_READ, FILES_WRITE,
};
enum { FILES_BAD_COMMAND = 1, FILES_NOT_FOUND = 2 };
enum { MAX_NODES = 4096 };

static unsigned add_node(struct cpm *c, unsigned parent, const char name[16])
{
    struct cpm_node *more;

    if (c->nnodes == MAX_NODES || !(more = realloc(c->nodes, (c->nnodes + 1) * sizeof(*more))))
        return 0;
    c->nodes = more;
    more += c->nnodes;
    *more = (struct cpm_node){ .parent = parent };
    memcpy(more->name, name, 16);
    return c->nnodes++;
}

/* A name is found by its first half. If the other half is not right, that is asked for next. */
static unsigned find_node(struct cpm *c, unsigned parent, const char name[16], bool whole)
{
    for (unsigned i = 1; i < c->nnodes; i++)
        if (c->nodes[i].parent == parent && !memcmp(c->nodes[i].name, name, whole ? 16 : 8))
            return i;
    return add_node(c, parent, name);
}

unsigned cpm_file(struct cpm *c, const char *path)
{
    unsigned node = 0;

    while (*path) {
        size_t n = strcspn(path, "/");
        char name[16] = { 0 };

        memcpy(name, path, n < 16 ? n : 16);
        node = find_node(c, node, name, true);
        path += n + (path[n] == '/');
    }
    return node;
}

void cpm_publish(struct cpm *c, const char *path, uint64_t value)
{
    unsigned node = cpm_file(c, path);

    c->nodes[node].value = value;
    c->nodes[node].file = true;
    for (; node; node = c->nodes[node].parent)
        c->nodes[node].listed = true;
}

/* The nth file or folder that a folder lists, or 0. count: how many there are up to that. */
static unsigned listed(const struct cpm *c, unsigned parent, bool file, unsigned n, unsigned *count)
{
    *count = 0;
    for (unsigned i = 1; i < c->nnodes; i++)
        if (c->nodes[i].listed && c->nodes[i].parent == parent && c->nodes[i].file == file && (*count)++ == n)
            return i;
    return 0;
}

static void show_name(const struct cpm *c, unsigned node)
{
    if (!node)
        return;
    show_name(c, c->nodes[node].parent);
    fprintf(stderr, "/%.16s", c->nodes[node].name);
}

static void files(struct cpm *c, const uint32_t in[3], uint32_t out[3])
{
    unsigned node = in[0] & 0xfffffff, command = in[0] >> 28, error = 0, count;
    char name[16] = { 0 };

    if (node >= c->nnodes) {
        out[0] = (uint32_t)FILES_NOT_FOUND << 29;
        return;
    }
    switch (command) {
    case FILES_VERSION:
        out[1] = 1;                             /* 0.1; and the handles of files follow no rule */
        break;
    case FILES_ROOT:
        out[0] = 0;
        break;
    case FILES_COUNT:
        listed(c, node, true, UINT32_MAX, &count);
        out[1] = count;
        listed(c, node, false, UINT32_MAX, &count);
        out[1] |= count << 16;
        break;
    case FILES_FIND:
        memcpy(name, in + 1, 8);
        node = find_node(c, node, name, false);
        memcpy(out + 1, c->nodes[node].name + 8, 8);
        out[0] = node;
        break;
    case FILES_FIND_LONG:
        memcpy(name, c->nodes[node].name, 8);
        memcpy(name + 8, in + 1, 8);
        node = find_node(c, c->nodes[node].parent, name, true);
        out[0] = node;
        break;
    case FILES_DESCRIBE:
        memcpy(out + 1, c->nodes[node].name + (in[1] & 1 ? 8 : 0), 8);
        /* A file or folder that can be read and written, holding a number. */
        out[0] = (uint32_t)c->nodes[node].file << 28 | 3u << 26 | (c->nodes[node].name[8] != 0);
        break;
    case FILES_READ:
        memcpy(out + 1, &c->nodes[node].value, 8);
        break;
    case FILES_WRITE:
        memcpy(&c->nodes[node].value, in + 1, 8);
        if (c->written)
            c->written(c->owner, node, c->nodes[node].value);
        break;
    case FILES_CHILD:
        out[0] = listed(c, node, in[1] & 1, in[1] >> 1 & 0xffff, &count);
        if (!out[0])
            error = FILES_NOT_FOUND;
        break;
    default:
        error = FILES_BAD_COMMAND;
    }
    if (c->verbose && (command == FILES_READ || command == FILES_WRITE)) {
        fprintf(stderr, "g6emu: power manager: %s ", command == FILES_READ ? "read" : "write");
        show_name(c, node);
        fprintf(stderr, " %llx\n", (unsigned long long)c->nodes[node].value);
    }
    out[0] |= error << 29;
}

/* ---- Messages ---- */

void cpm_message(void *cpm, struct mailbox *box, const uint32_t *message)
{
    struct cpm *c = cpm;
    unsigned service = message[0] & 0xff, kind = message[0] >> 29 & 3;
    uint32_t answer[MESSAGE_WORDS] = { 0 };

    (void)box;
    if (!(message[0] >> 31))
        return;
    if (service == c->files_service) {
        files(c, message + 1, answer + 1);
    } else {
        switch (service) {
        case PING:
            memcpy(answer + 1, message + 1, 12);
            break;
        case POWER_BLOCKS:
            answer[1] = 15;                     /* no error */
            answer[2] = 1;
            break;
        case CONTROLLERS:
            controllers(c, message + 1, answer + 1);
            break;
        case POWER_CHIP:
            power_chip(c, message + 1, answer + 1);
            break;
        case FREQUENCIES:
            frequencies_message(message + 1, answer + 1);
            break;
        case TEMPERATURES:
            thermal_message(c->tree, message + 1, answer + 1);
            break;
        case STATISTICS:
            statistics_message(message + 1, answer + 1);
            break;
        case METERS:
            statistics_meter_message(message + 1, answer + 1);
            break;
        default:
            if (c->verbose)
                fprintf(stderr, "g6emu: power manager: message for service %02x: %08x %08x %08x\n", service,
                        message[1], message[2], message[3]);
        }
    }
    if (kind != REQUEST)
        return;
    /* The answer goes back to where the request came from, with the same token. */
    answer[0] = 1u << 31 | RESPONSE << 29 | (message[0] & 0xf00000) | service << 8 | (message[0] >> 8 & 0xff);
    mailbox_send(c->out, answer);
}

bool cpm_init(struct cpm *c, const struct tree *t, struct mailbox *out, bool verbose)
{
    int clocks = tree_compatible(t, -1, "google,cpm-clk");

    *c = (struct cpm){ .tree = t, .out = out, .verbose = verbose };
    c->files_service = tree_cell(t, tree_compatible(t, -1, "google,mbfs_cpm_backend"), "service-idx", 0, 0x14);
    if (!(c->nodes = calloc(1, sizeof(*c->nodes))))
        return false;
    c->nnodes = 1;
    /* Clocks start at the highest rate they can have, given as pairs of cells. */
    for (unsigned i = 0; clocks >= 0 && i < t->nnodes; i++) {
        uint32_t length = 0;
        struct cpm_clock *clock;

        if (t->nodes[i].parent != clocks || !tree_value(t, (int)i, "lpcm-id", NULL))
            continue;
        clock = find_clock(c, tree_cell(t, (int)i, "lpcm-id", 0, 0) & 0xff,
                           tree_cell(t, (int)i, "clock-id", 0, 0) & 0xff);
        if (!clock)
            return false;
        if (tree_value(t, (int)i, "rates", &length) && length >= 4)
            clock->rate = tree_cell(t, (int)i, "rates", length / 4 - 1, 0);
    }
    /* Power domains that may not be off are on. */
    for (int i = 0; i < (int)t->nnodes; i++) {
        const char *name = tree_string(t, i, "mbfs-node-name");
        char path[64];

        snprintf(path, sizeof(path), "syspm/clients/vm1/%s", name ? name : "");
        if (name && (tree_has(t, i, "always-on") || tree_has(t, i, "rpm-always-on") || tree_has(t, i, "boot-on")))
            cpm_publish(c, path, 1);
    }
    frequencies_files(c, t);
    return true;
}

void cpm_free(struct cpm *c)
{
    free(c->clocks);
    free(c->nodes);
    free(c->settings);
    *c = (struct cpm){ 0 };
}
