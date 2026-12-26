#define _GNU_SOURCE             /* fallocate() */
#include "soc/ufs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- Numbers in the device's byte order, which is big-endian ---- */

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v & 0xffff); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)(v >> 32)); put32(p + 4, (uint32_t)v); }
static unsigned get16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p) << 32 | get32(p + 4); }

/* ---- The data of a command ---- */

/* The table of the pieces of memory that it goes to or comes from. */
struct data {
    const struct ufs *u;
    uint64_t table;
    unsigned entries, entry;
    uint64_t address, left;             /* of the current piece */
    uint64_t moved;
};

/* The next contiguous part, of at most length bytes. NULL if there is no more, or it is not memory. */
static uint8_t *next_part(struct data *d, uint64_t *length, bool write)
{
    uint8_t *p;

    while (!d->left) {
        uint32_t entry[4];

        if (d->entry == d->entries || !dma_read(&d->u->dma, d->table + 16ull * d->entry, entry, 16))
            return NULL;
        d->entry++;
        d->address = (uint64_t)entry[1] << 32 | entry[0];
        d->left = (entry[3] & 0x3ffff) + 1;
    }
    if (*length > d->left)
        *length = d->left;
    p = dma_pointer(&d->u->dma, d->address, length, write);
    if (p) {
        d->address += *length;
        d->left -= *length;
        d->moved += *length;
    }
    return p;
}

static bool give(struct data *d, const void *from, uint64_t length)
{
    const uint8_t *p = from;

    while (length) {
        uint64_t n = length;
        uint8_t *to = next_part(d, &n, true);

        if (!to)
            return false;
        memcpy(to, p, n);
        p += n;
        length -= n;
    }
    return true;
}

static bool take(struct data *d, void *to, uint64_t length)
{
    uint8_t *p = to;

    while (length) {
        uint64_t n = length;
        const uint8_t *from = next_part(d, &n, false);

        if (!from)
            return false;
        memcpy(p, from, n);
        p += n;
        length -= n;
    }
    return true;
}

static bool file_part(const struct ufs *u, bool write, uint8_t *p, uint64_t length, uint64_t place)
{
    while (length) {
        ssize_t n = write ? pwrite(u->file, p, length, (off_t)place) : pread(u->file, p, length, (off_t)place);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        p += n;
        place += (uint64_t)n;
        length -= (uint64_t)n;
    }
    return true;
}

/* Between the file and memory. Pieces that follow each other go together. */
static bool move_blocks(const struct ufs *u, struct data *d, bool write, uint64_t block, uint64_t count)
{
    uint64_t place = block * UFS_BLOCK, left = count * UFS_BLOCK, held = 0;
    uint8_t *start = NULL;

    while (left) {
        uint64_t n = left;
        uint8_t *p = next_part(d, &n, !write);

        if (!p)
            return false;
        if (p != start + held) {
            if (held && !file_part(u, write, start, held, place))
                return false;
            place += held;
            start = p;
            held = 0;
        }
        held += n;
        left -= n;
    }
    return !held || file_part(u, write, start, held, place);
}

/* ---- SCSI commands ---- */

enum { UNIT_REPORT = 0x81, UNIT_BOOT = 0xb0, UNIT_RPMB = 0xc4, UNIT_DEVICE = 0xd0 };
enum { GOOD = 0, CHECK_CONDITION = 2 };
enum { NOT_READY = 2, MEDIUM_ERROR = 3, ILLEGAL_REQUEST = 5, DATA_PROTECT = 7 };
enum {
    TEST_UNIT_READY = 0x00, REQUEST_SENSE = 0x03, FORMAT_UNIT = 0x04, READ_6 = 0x08, WRITE_6 = 0x0a,
    INQUIRY = 0x12, MODE_SELECT_6 = 0x15, MODE_SENSE_6 = 0x1a, START_STOP = 0x1b, READ_CAPACITY_10 = 0x25,
    READ_10 = 0x28, WRITE_10 = 0x2a, VERIFY_10 = 0x2f, PRE_FETCH_10 = 0x34, SYNCHRONIZE_10 = 0x35, UNMAP = 0x42,
    MODE_SELECT_10 = 0x55, MODE_SENSE_10 = 0x5a, READ_16 = 0x88, WRITE_16 = 0x8a, PRE_FETCH_16 = 0x90,
    SYNCHRONIZE_16 = 0x91, SERVICE_ACTION_IN = 0x9e, REPORT_LUNS = 0xa0, SECURITY_IN = 0xa2, SECURITY_OUT = 0xb5,
};

struct sense {
    uint8_t key, code, qualifier;
};

static bool fail(struct sense *s, uint8_t key, uint8_t code)
{
    *s = (struct sense){ key, code, 0 };
    return false;
}

static bool bad_command(struct sense *s) { return fail(s, ILLEGAL_REQUEST, 0x20); }
static bool bad_field(struct sense *s) { return fail(s, ILLEGAL_REQUEST, 0x24); }

/* An answer from a buffer, cut to what the command allows for. */
static bool answer(struct data *d, const uint8_t *p, uint64_t length, uint64_t limit, struct sense *s)
{
    return give(d, p, length < limit ? length : limit) || fail(s, ILLEGAL_REQUEST, 0x24);
}

static bool inquiry(unsigned unit, const uint8_t *c, struct data *d, struct sense *s)
{
    uint8_t page[64] = { unit ? 0x1e : 0 };             /* a disk, or a "well known" unit */
    unsigned limit = get16(c + 3), length;

    if (!(c[1] & 1)) {
        page[2] = 6;                                    /* SPC-4 */
        page[3] = 2;
        page[4] = 31;
        page[7] = 2;                                    /* has queues */
        memcpy(page + 8, "G6EMU   Emulated UFS    1.0 ", 28);
        return c[2] ? bad_field(s) : answer(d, page, 36, limit, s);
    }
    page[1] = c[2];
    switch (c[2]) {
    case 0x00:                                          /* the pages that there are */
        memcpy(page + 4, unit ? "\x00\x80\x83" : "\x00\x80\x83\xb0\xb1\xb2", unit ? 3 : 6);
        length = unit ? 7 : 10;
        break;
    case 0x80:                                          /* serial number */
        memcpy(page + 4, "G6EMU0001", 9);
        length = 13;
        break;
    case 0x83:                                          /* a name for the unit: NAA, locally assigned */
        memcpy(page + 4, "\x01\x03\x00\x08\x30\x00\x00\x00\x00g6", 11);
        page[15] = (uint8_t)unit;
        length = 16;
        break;
    case 0xb0:                                          /* limits */
        put32(page + 8, 0x100000 / UFS_BLOCK * 8);      /* the most, and the best, for one command */
        put32(page + 12, 0x80000 / UFS_BLOCK);
        put32(page + 20, 0xffffffff);                   /* of blocks to unmap, and of ranges */
        put32(page + 24, 255);
        put32(page + 28, 1);
        length = 64;
        break;
    case 0xb1:
        put16(page + 4, 1);                             /* does not rotate */
        length = 64;
        break;
    case 0xb2:
        page[5] = 0x80 | 4;                             /* unmapped blocks read as zeros */
        page[6] = 2;
        length = 8;
        break;
    default:
        return bad_field(s);
    }
    if (unit && c[2] >= 0xb0)
        return bad_field(s);
    put16(page + 2, length - 4);
    return answer(d, page, length, limit, s);
}

static bool mode_sense(const struct ufs *u, const uint8_t *c, struct data *d, struct sense *s)
{
    bool ten = c[0] == MODE_SENSE_10;
    uint8_t p[8 + 20 + 12] = { 0 };
    unsigned length = ten ? 8 : 4, page = c[2] & 0x3f;

    if (page != 8 && page != 10 && page != 0x3f)
        return bad_field(s);
    if (page != 10) {                                   /* caching */
        p[length] = 8;
        p[length + 1] = 18;
        p[length + 2] = c[2] >> 6 == 1 ? 0 : 4;         /* writes are cached */
        length += 20;
    }
    if (page != 8) {                                    /* control */
        p[length] = 10;
        p[length + 1] = 10;
        length += 12;
    }
    if (ten)
        put16(p, length - 2);
    else
        p[0] = (uint8_t)(length - 1);
    p[ten ? 3 : 2] = u->read_only ? 0x80 : 0;
    return answer(d, p, length, ten ? get16(c + 7) : c[4], s);
}

static bool unmap(const struct ufs *u, const uint8_t *c, struct data *d, struct sense *s)
{
    uint8_t list[8 + 16 * 255];
    unsigned length = get16(c + 7), ranges;

    if (length < 8)
        return true;
    if (length > sizeof(list) || !take(d, list, length))
        return bad_field(s);
    ranges = get16(list + 2) / 16;
    for (unsigned i = 0; i < ranges && 8 + 16 * i + 16 <= length; i++) {
        uint64_t block = get64(list + 8 + 16 * i);
        uint32_t count = get32(list + 16 + 16 * i);

        if (block > u->blocks || count > u->blocks - block)
            return fail(s, ILLEGAL_REQUEST, 0x21);
        if (count && fallocate(u->file, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(block * UFS_BLOCK),
                               (off_t)((uint64_t)count * UFS_BLOCK)))
            return fail(s, MEDIUM_ERROR, 0x0c);
    }
    return true;
}

static bool read_write(const struct ufs *u, const uint8_t *c, struct data *d, struct sense *s)
{
    bool write = c[0] == WRITE_6 || c[0] == WRITE_10 || c[0] == WRITE_16;
    uint64_t block, count;

    if (c[0] == READ_16 || c[0] == WRITE_16) {
        block = get64(c + 2);
        count = get32(c + 10);
    } else if (c[0] == READ_10 || c[0] == WRITE_10) {
        block = get32(c + 2);
        count = get16(c + 7);
    } else {
        block = get32(c) & 0x1fffff;
        count = c[4] ? c[4] : 256;
    }
    if (block > u->blocks || count > u->blocks - block)
        return fail(s, ILLEGAL_REQUEST, 0x21);
    if (write && u->read_only)
        return fail(s, DATA_PROTECT, 0x27);
    return move_blocks(u, d, write, block, count) || fail(s, MEDIUM_ERROR, write ? 0x0c : 0x11);
}

/* The commands of the replay protected memory. */
static bool secure_memory(struct ufs *u, const uint8_t *c, struct data *d, struct sense *s)
{
    struct rpmb_frame frames[RPMB_FRAMES];
    uint32_t length = get32(c + 6), count = length / sizeof(frames[0]);

    if (!u->rpmb.file || (c[0] != SECURITY_IN && c[0] != SECURITY_OUT))
        return bad_command(s);
    if (c[1] != 0xec || get16(c + 2) != 1 || !count || count > RPMB_FRAMES || length % sizeof(frames[0]))
        return bad_field(s);                            /* 0xec: UFS; 1: this memory, its first region */
    if (c[0] == SECURITY_IN ? !rpmb_receive(&u->rpmb, frames, count) || !give(d, frames, length) :
                              !take(d, frames, length) || !rpmb_send(&u->rpmb, frames, count))
        return bad_field(s);
    return true;
}

/* False, with a reason, if it failed. */
static bool scsi(struct ufs *u, unsigned unit, const uint8_t *c, struct data *d, struct sense *s)
{
    uint8_t p[32] = { 0 };

    /* What all units can do. */
    switch (c[0]) {
    case TEST_UNIT_READY: return true;
    case INQUIRY: return inquiry(unit, c, d, s);
    case REQUEST_SENSE:
        p[0] = 0x70;
        p[7] = 10;
        return answer(d, p, 18, c[4], s);
    case REPORT_LUNS:                                   /* unit 0 only; not the well known ones */
        put32(p, c[2] == 1 ? 0 : 8);                    /* 1: only those */
        return answer(d, p, c[2] == 1 ? 8 : 16, get32(c + 6), s);
    case START_STOP:
        if (unit == UNIT_DEVICE)
            u->values[2] = c[4] >> 4 == 2 ? 0x22 : c[4] >> 4 == 3 ? 0x33 : 0x11;    /* asleep, off, active */
        return true;
    }
    if (unit == UNIT_RPMB)
        return secure_memory(u, c, d, s);
    if (unit)
        return bad_command(s);
    switch (c[0]) {
    case READ_6: case READ_10: case READ_16: case WRITE_6: case WRITE_10: case WRITE_16:
        return read_write(u, c, d, s);
    case READ_CAPACITY_10:
        put32(p, u->blocks > 0xffffffff ? 0xffffffff : (uint32_t)(u->blocks - 1));
        put32(p + 4, UFS_BLOCK);
        return answer(d, p, 8, 8, s);
    case SERVICE_ACTION_IN:
        if ((c[1] & 0x1f) != 0x10)                      /* READ CAPACITY (16) */
            return bad_field(s);
        put64(p, u->blocks - 1);
        put32(p + 8, UFS_BLOCK);
        p[14] = 0xc0;                                   /* can unmap */
        return answer(d, p, 32, get32(c + 10), s);
    case SYNCHRONIZE_10: case SYNCHRONIZE_16:
        return u->read_only || !fdatasync(u->file) || fail(s, MEDIUM_ERROR, 0x0c);
    case UNMAP: return unmap(u, c, d, s);
    case MODE_SENSE_6: case MODE_SENSE_10: return mode_sense(u, c, d, s);
    case MODE_SELECT_6: case MODE_SELECT_10: case FORMAT_UNIT: case VERIFY_10: case PRE_FETCH_10:
    case PRE_FETCH_16:
        return true;
    }
    return bad_command(s);
}

/* ---- The device's descriptors, attributes and flags ---- */

enum { DESCRIPTOR_DEVICE, DESCRIPTOR_CONFIGURATION, DESCRIPTOR_UNIT, DESCRIPTOR_INTERCONNECT = 4, DESCRIPTOR_STRING,
       DESCRIPTOR_GEOMETRY = 7, DESCRIPTOR_POWER, DESCRIPTOR_HEALTH };

/* Returns the length, or 0 if there is no such thing. */
static unsigned descriptor(const struct ufs *u, unsigned kind, unsigned index, uint8_t p[256])
{
    static const char *const strings[] = { "G6EMU", "Emulated UFS", "0001", "G6EMU", "1.0" };
    unsigned length = 0;

    memset(p, 0, 256);
    switch (kind) {
    case DESCRIPTOR_DEVICE:
        length = 0x59;
        p[0x06] = 1;                                    /* logical units, and well known ones */
        p[0x07] = 4;
        p[0x08] = 1;
        p[0x0a] = 1;                                    /* active from the start */
        p[0x0b] = 0x7f;
        put16(p + 0x10, 0x400);                         /* UFS 4.0 */
        put16(p + 0x12, 0x0826);                        /* made in August 2026 */
        for (unsigned i = 0; i < 4; i++)
            p[0x14 + i] = (uint8_t)i;                   /* strings: maker, product, number, OEM */
        p[0x1a] = 0x16;
        p[0x1b] = 0x1a;
        p[0x1c] = 2;
        p[0x21] = 64;                                   /* commands at a time */
        p[0x2a] = 4;                                    /* string: revision */
        break;
    case DESCRIPTOR_CONFIGURATION:
        length = 0xe6;
        break;
    case DESCRIPTOR_UNIT:
        if (index && index != UNIT_RPMB)
            return 0;
        length = index ? 0x23 : 0x2d;
        p[0x02] = (uint8_t)index;
        p[0x03] = 1;
        p[0x06] = index ? 1 : 0;                        /* 0: a queue for all units together */
        p[0x0a] = index ? 8 : 12;                       /* the logarithm of the block size */
        put64(p + 0x0b, index ? 0x10000 : u->blocks);
        if (!index) {
            put32(p + 0x13, 1);
            p[0x17] = 3;                                /* can unmap, and then reads zeros */
            put64(p + 0x18, u->blocks);
            put16(p + 0x20, 0);
        }
        break;
    case DESCRIPTOR_INTERCONNECT:
        length = 6;
        put16(p + 2, 0x200);                            /* UniPro 2.0, M-PHY 5.0 */
        put16(p + 4, 0x500);
        break;
    case DESCRIPTOR_STRING:
        if (index >= sizeof(strings) / sizeof(strings[0]))
            return 0;
        length = 2 + 2 * (unsigned)strlen(strings[index]);
        for (unsigned i = 0; strings[index][i]; i++)
            p[3 + 2 * i] = (uint8_t)strings[index][i];
        break;
    case DESCRIPTOR_GEOMETRY:
        length = 0x57;
        put64(p + 0x04, u->blocks * (UFS_BLOCK / 512));
        p[0x0c] = 1;                                    /* up to 32 units */
        put32(p + 0x0d, 0x2000);                        /* a segment is 4 MB */
        p[0x11] = 1;
        p[0x12] = 8;                                    /* in units of 512 bytes */
        p[0x15] = p[0x16] = 8;
        p[0x17] = 0x40;
        break;
    case DESCRIPTOR_POWER:
        length = 0x62;
        break;
    case DESCRIPTOR_HEALTH:
        length = 0x25;
        p[2] = p[3] = p[4] = 1;                         /* as good as new */
        break;
    default:
        return 0;
    }
    p[0] = (uint8_t)length;
    p[1] = (uint8_t)kind;
    return length;
}

enum { READ_DESCRIPTOR = 1, WRITE_DESCRIPTOR, READ_ATTRIBUTE, WRITE_ATTRIBUTE, READ_FLAG, SET_FLAG, CLEAR_FLAG,
       TOGGLE_FLAG };

/* out is the whole answer; extra bytes behind it are returned. */
static unsigned query(struct ufs *u, const uint8_t in[32], uint8_t out[32 + 256])
{
    unsigned number = in[13], length = get16(in + 18), extra = 0;

    memcpy(out + 12, in + 12, 16);
    switch (in[12]) {
    case 0: break;
    case READ_DESCRIPTOR:
        extra = descriptor(u, number, in[14], out + 32);
        if (!extra)
            out[6] = number > DESCRIPTOR_HEALTH ? 0xfd : 0xfc;  /* no such kind; no such index */
        if (extra > length)
            extra = length;
        put16(out + 18, extra);
        break;
    case WRITE_DESCRIPTOR: break;
    case READ_ATTRIBUTE:
        if (number == 0x30)                             /* the only one of 64 bits: the time */
            put64(out + 20, u->values[number]);
        else
            put32(out + 20, (uint32_t)u->values[number]);
        break;
    case WRITE_ATTRIBUTE:
        u->values[number] = number == 0x30 ? get64(in + 20) : get32(in + 20);
        break;
    case SET_FLAG: case CLEAR_FLAG: case TOGGLE_FLAG: case READ_FLAG:
        if (in[12] != READ_FLAG)
            u->flags[number] = in[12] == SET_FLAG || (in[12] == TOGGLE_FLAG && !u->flags[number]);
        if (number == 1)
            u->flags[number] = false;                   /* fDeviceInit: that is done at once */
        put32(out + 20, u->flags[number]);
        break;
    default: out[6] = 0xfe;
    }
    return extra;
}

/* ---- Requests ---- */

enum { NOP_OUT = 0x00, COMMAND = 0x01, QUERY = 0x16 };
enum { STATUS_SUCCESS = 0, STATUS_BAD_TABLE = 1, STATUS_BAD_DATA = 2, STATUS_FATAL = 7 };

/* One request, whose descriptor is given. Returns how the controller did. */
static unsigned request(struct ufs *u, const uint32_t r[8])
{
    uint64_t base = (uint64_t)r[5] << 32 | (r[4] & ~127u);
    struct data d = { .u = u, .table = base + 4 * (r[7] >> 16), .entries = r[7] & 0xffff };
    uint8_t in[32], out[32 + 256] = { 0 };
    unsigned extra = 0, limit = 4 * (r[6] & 0xffff);

    if (!dma_read(&u->dma, base, in, sizeof(in)))
        return STATUS_BAD_TABLE;
    out[0] = in[0] | 0x20;                              /* the kind of the answer */
    memcpy(out + 2, in + 2, 3);
    switch (in[0]) {
    case NOP_OUT: break;
    case COMMAND: {
        struct sense s = { 0 };
        uint32_t expected = get32(in + 12);

        out[1] = 0;
        if (in[2] && in[2] != UNIT_REPORT && in[2] != UNIT_BOOT && in[2] != UNIT_RPMB && in[2] != UNIT_DEVICE) {
            /* There is no such unit, which INQUIRY may be told. */
            uint8_t none[36] = { 0x7f, 0, 6, 2, 31 };

            if (in[16] != INQUIRY)
                fail(&s, ILLEGAL_REQUEST, 0x25);
            else
                answer(&d, none, sizeof(none), get16(in + 19), &s);
        } else if (!scsi(u, in[2], in + 16, &d, &s) && u->verbose) {
            fprintf(stderr, "g6emu: storage: unit %02x: command %02x failed: %x, %02x\n", in[2], in[16], s.key, s.code);
        }
        if (s.key) {
            out[7] = CHECK_CONDITION;
            extra = 20;
            put16(out + 32, 18);
            out[34] = 0x70;
            out[36] = s.key;
            out[41] = 10;
            out[46] = s.code;
            out[47] = s.qualifier;
        }
        if (d.moved < expected) {
            out[1] |= 0x20;                             /* less than expected */
            put32(out + 12, expected - (uint32_t)d.moved);
        }
        break;
    }
    case QUERY:
        out[5] = in[5];
        extra = query(u, in, out);
        break;
    default:
        if (u->verbose)
            fprintf(stderr, "g6emu: storage: unknown request %02x\n", in[0]);
        return STATUS_FATAL;
    }
    put16(out + 10, extra);
    extra += 32;
    return dma_write(&u->dma, base + 4 * (r[6] >> 16), out, extra < limit ? extra : limit) ? STATUS_SUCCESS
                                                                                           : STATUS_BAD_TABLE;
}

/* ---- The controller ---- */

enum {
    CAPABILITIES = 0x00, QUEUE_CAPABILITIES = 0x04, VERSION = 0x08, IDLE_TIMER = 0x18, INTERRUPTS = 0x20,
    INTERRUPT_ENABLE = 0x24, STATUS = 0x30, ENABLE = 0x34, REQUEST_LIST = 0x50, REQUEST_BELL = 0x58,
    REQUEST_CLEAR = 0x5c, REQUEST_RUN = 0x60, REQUESTS_DONE = 0x64, TASK_LIST = 0x70, TASK_BELL = 0x78,
    TASK_CLEAR = 0x7c, TASK_RUN = 0x80, LINK_COMMAND = 0x90, LINK_ARGUMENT = 0x94, MAKER = 0xc0,
    CRYPTO_CAPABILITIES = 0x100, CONFIGURATION = 0x300,
    QUEUES = 0x3000, QUEUE_SIZE = 0x40,                 /* how each is set up */
    QUEUE_BELLS = 0x4000, QUEUE_STATUS = 0x4200, DONE_BELLS = 0x4400, DONE_STATUS = 0x4600, CONTROLLER_END = 0x4700,
};
enum { SUBMIT_ATTRIBUTES = 0x00, SUBMIT_BASE = 0x04, DONE_ATTRIBUTES = 0x20, DONE_BASE = 0x24 };
enum {
    REQUEST_DONE = 1 << 0, LINK_POWER_MODE = 1 << 4, HIBERNATE_EXIT = 1 << 5, HIBERNATE_ENTER = 1 << 6,
    TASK_DONE = 1 << 9, LINK_COMMAND_DONE = 1 << 10, QUEUE_EVENT = 1 << 20,
};

static void update_lines(struct ufs *u)
{
    for (unsigned i = 0; i < UFS_QUEUES; i++)
        line_set(&u->queue_line[i], u->queue[i].status & u->queue[i].enable);
    line_set(&u->line, u->status & u->enable);
}

/* The attributes of a link that is up, between two ends that can do the same. */
static void start_link(struct ufs *u)
{
    static const struct { uint16_t number, value; } defaults[] = {
        { 0x1520, 2 }, { 0x1540, 2 },                   /* lanes that there are, */
        { 0x1561, 2 }, { 0x1581, 2 }, { 0x1560, 1 }, { 0x1580, 1 },     /* that are connected, and in use */
        { 0x1568, 1 }, { 0x1583, 1 }, { 0x1571, 0x55 }, /* gears; slow, with pauses */
        { 0x1586, 4 }, { 0x1587, 5 },                   /* the highest gears */
        { 0x15a7, 1 }, { 0x15a8, 1 }, { 0x15aa, 1 },    /* times to wake up */
        { 0x15a9, 6 }, { 0x15a0, 6 },                   /* UniPro 2.0 on both ends */
        { 0x4020, 1 },                                  /* the connection is there */
    };

    for (unsigned end = 0; end < 2; end++)
        for (unsigned i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
            u->attributes[end][defaults[i].number] = defaults[i].value;
    u->link = true;
    u->hibernating = false;
}

static void link_command(struct ufs *u, unsigned command)
{
    uint32_t *argument = &u->registers[LINK_ARGUMENT / 4], number = argument[0] >> 16;

    argument[1] &= ~0xffu;                              /* success */
    switch (command & 0xff) {
    case 0x01: case 0x03:                               /* get, from this end or the other */
        argument[2] = u->attributes[command == 0x03][number];
        break;
    case 0x02: case 0x04:                               /* set */
        u->attributes[command == 0x04][number] = argument[2];
        if (command == 0x02 && number == 0x1571) {
            u->power_change = 1;
            u->status |= LINK_POWER_MODE;
        }
        break;
    case 0x16:
        start_link(u);
        break;
    case 0x17: case 0x18:
        u->hibernating = command == 0x17;
        u->power_change = 1;
        u->status |= u->hibernating ? HIBERNATE_ENTER : HIBERNATE_EXIT;
        break;
    }
    u->status |= LINK_COMMAND_DONE;
}

static void reset(struct ufs *u)
{
    uint32_t *r = u->registers;

    memset(r, 0, sizeof(u->registers));
    memset(u->queue, 0, sizeof(u->queue));
    u->status = u->enable = 0;
    u->on = u->link = u->hibernating = false;
    u->power_change = 0;
    /* 32 requests, 8 tasks, 64-bit addresses, automatic hibernation, encryption, queues. */
    r[CAPABILITIES / 4] = 31 | 7 << 16 | 1 << 23 | 1 << 24 | 1 << 28 | 1 << 30;
    r[QUEUE_CAPABILITIES / 4] = (UFS_QUEUES - 1) | (QUEUES / 0x200) << 16;
    r[VERSION / 4] = 0x400;
    r[MAKER / 4] = 0x1063700;                           /* how it uses the bus, and may save power */
    r[0xd0 / 4] = 0x3132332a;                           /* the design's version, in letters */
    r[0xd4 / 4] = 0x65613034;
    r[0xf8 / 4] = 0x190;
    r[0xfc / 4] = 0x200;
    r[CRYPTO_CAPABILITIES / 4] = 0x05003f02;            /* where the keys go, how many, two kinds */
    r[CRYPTO_CAPABILITIES / 4 + 1] = r[CRYPTO_CAPABILITIES / 4 + 2] = 0x00037f00;
}

/* The list of requests that is used until there are queues. */
static void run_requests(struct ufs *u)
{
    uint32_t *r = u->registers, *bell = &r[REQUEST_BELL / 4], d[8];
    uint64_t base = (uint64_t)r[REQUEST_LIST / 4 + 1] << 32 | r[REQUEST_LIST / 4];

    if (!(r[REQUEST_RUN / 4] & 1))
        return;
    while (*bell) {
        unsigned slot = (unsigned)__builtin_ctz(*bell);
        uint64_t at = base + 32 * slot;

        *bell &= *bell - 1;
        r[REQUESTS_DONE / 4] |= 1u << slot;
        if (dma_read(&u->dma, at, d, sizeof(d))) {
            d[2] = (d[2] & ~0xffu) | request(u, d);
            dma_write(&u->dma, at + 8, &d[2], 4);
        }
        u->status |= REQUEST_DONE;
    }
}

static void run_queue(struct ufs *u, unsigned number)
{
    struct ufs_queue *q = &u->queue[number], *done;
    const uint32_t *set = &u->registers[(QUEUES + QUEUE_SIZE * number) / 4], *done_set;
    uint32_t attributes = set[SUBMIT_ATTRIBUTES / 4], size = ((attributes & 0xffff) + 1) * 4;
    uint64_t base = (uint64_t)set[SUBMIT_BASE / 4 + 1] << 32 | set[SUBMIT_BASE / 4], done_base;
    unsigned target = attributes >> 16 & 31;
    uint32_t done_size;

    if (!(attributes >> 31) || q->stopped || target >= UFS_QUEUES || size % 32 || q->tail >= size)
        return;
    done = &u->queue[target];
    done_set = &u->registers[(QUEUES + QUEUE_SIZE * target) / 4];
    done_base = (uint64_t)done_set[DONE_BASE / 4 + 1] << 32 | done_set[DONE_BASE / 4];
    done_size = ((done_set[DONE_ATTRIBUTES / 4] & 0xffff) + 1) * 4;
    while (q->head != q->tail) {
        uint32_t d[8], end[8] = { 0 };

        if (!dma_read(&u->dma, base + q->head, d, sizeof(d)))
            return;
        q->head = (q->head + 32) % size;
        end[0] = (d[4] & ~127u) | number;
        memcpy(end + 1, d + 5, 12);
        end[4] = request(u, d);
        dma_write(&u->dma, done_base + done->done_tail, end, sizeof(end));
        done->done_tail = (done->done_tail + 32) % done_size;
        done->status |= 1;
        u->status |= QUEUE_EVENT;
    }
}

/* Requests to abort others. Those are all done by now, so there is nothing to abort. */
static void run_tasks(struct ufs *u)
{
    uint32_t *r = u->registers, *bell = &r[TASK_BELL / 4], d[20];
    uint64_t base = (uint64_t)r[TASK_LIST / 4 + 1] << 32 | r[TASK_LIST / 4];

    if (!(r[TASK_RUN / 4] & 1))
        return;
    while (*bell) {
        unsigned slot = (unsigned)__builtin_ctz(*bell);
        uint64_t at = base + sizeof(d) * slot;

        *bell &= *bell - 1;
        if (dma_read(&u->dma, at, d, sizeof(d))) {
            uint8_t *out = (uint8_t *)&d[12];

            memset(out, 0, 32);
            memcpy(out, &d[4], 4);
            out[0] = 0x24;
            d[2] &= ~0xffu;
            dma_write(&u->dma, at, d, sizeof(d));
        }
        u->status |= TASK_DONE;
    }
}

static uint32_t queue_register(struct ufs_queue *q, unsigned kind, unsigned offset, const uint32_t *new)
{
    uint32_t none = 0, *p = &none;

    switch (kind << 8 | offset) {
    case 0x000: p = &q->head; break;
    case 0x004: p = &q->tail; break;
    case 0x008: p = &q->control; break;
    case 0x00c: p = &q->cleanup; break;
    case 0x010: return q->stopped | (q->control & 2);   /* stopped, and cleaned up */
    case 0x100: p = &q->submission_status; break;
    case 0x104: p = &q->submission_enable; break;
    case 0x200: p = &q->done_head; break;
    case 0x204: p = &q->done_tail; break;
    case 0x300: p = &q->status; break;
    case 0x304: p = &q->enable; break;
    case 0x308: p = &q->aggregation; break;
    }
    if (new && (p == &q->status || p == &q->submission_status))
        *p &= ~*new;
    else if (new)
        *p = *new;
    if (new && p == &q->control)
        q->stopped = *new & 1;
    return *p;
}

/* The registers of the queues in use. The number of the queue depends on their size. */
static uint32_t queue_access(struct ufs *u, unsigned offset, const uint32_t *new)
{
    static const unsigned sizes[] = { 0x14, 8, 8, 12 };
    unsigned kind = (offset - QUEUE_BELLS) >> 9, at = offset & 0x1ff, number = at / sizes[kind];
    uint32_t v;

    if (number >= UFS_QUEUES)
        return 0;
    v = queue_register(&u->queue[number], kind, at % sizes[kind], new);
    if (new && !kind)
        run_queue(u, number);
    return v;
}

static uint32_t controller_read(struct ufs *u, unsigned offset)
{
    if (offset >= QUEUE_BELLS)
        return queue_access(u, offset, NULL);
    switch (offset) {
    case INTERRUPTS: return u->status;
    case INTERRUPT_ENABLE: return u->enable;
    case STATUS: return (uint32_t)u->link | (u->on ? 0xe : 0) | u->power_change << 8;
    case ENABLE: return u->on;
    }
    return u->registers[offset / 4];
}

static void controller_write(struct ufs *u, unsigned offset, uint32_t v)
{
    uint32_t *r = &u->registers[offset / 4];

    if (offset >= QUEUE_BELLS) {
        queue_access(u, offset, &v);
        return;
    }
    switch (offset) {
    case CAPABILITIES: case QUEUE_CAPABILITIES: case VERSION: case STATUS: break;
    case INTERRUPTS: u->status &= ~v; break;
    case INTERRUPT_ENABLE: u->enable = v; break;
    case ENABLE:
        if ((v & 1) != u->on) {
            reset(u);
            u->on = v & 1;
        }
        break;
    case REQUEST_BELL: *r |= v; run_requests(u); break;
    case REQUEST_RUN: *r = v; run_requests(u); break;
    case REQUEST_CLEAR: u->registers[REQUEST_BELL / 4] &= v; break;
    case REQUESTS_DONE: *r &= ~v; break;
    case TASK_BELL: *r |= v; run_tasks(u); break;
    case TASK_RUN: *r = v; run_tasks(u); break;
    case TASK_CLEAR: u->registers[TASK_BELL / 4] &= v; break;
    case LINK_COMMAND: *r = v; link_command(u, v); break;
    default: *r = v;
    }
}

/* ---- What is around it ---- */

enum { TOP_VERSION = 0x000, TOP_CARD = 0x004, TOP_CRYPTO = 0x008, TOP_POWER = 0x100 };
enum { PHY_MEMORY_READY = 1 << 21, CRYPTO_TESTED = 1 << 4 };

/* The state machine of a part's power: on or off, the latter also while the link rests. */
static uint32_t power_state(const struct ufs *u)
{
    return u->powered && !u->hibernating && !u->registers[IDLE_TIMER / 4] ? 0x10 : 0x11;
}

static uint32_t *plain_register(struct ufs *u, enum ufs_part part, uint64_t offset)
{
    return part == UFS_TOP ? &u->top[offset / 4] : part == UFS_SUBSYSTEM ? &u->subsystem[offset / 4] : &u->security;
}

static bool part_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct ufs_place *place = opaque;
    struct ufs *u = place->u;
    enum ufs_part part = place->part;

    if (part == UFS_PHY_MEMORY) {
        *value = 0;
        memcpy(value, u->phy_memory + offset, size);
        return true;
    }
    if (part == UFS_CONTROLLER && size == 8) {
        *value = controller_read(u, (unsigned)offset) | (uint64_t)controller_read(u, (unsigned)offset + 4) << 32;
        return true;
    }
    if (size != 4)
        return false;
    switch (part) {
    case UFS_CONTROLLER: *value = controller_read(u, (unsigned)offset); break;
    case UFS_POWER_ALL: *value = 0x10; break;
    case UFS_POWER_CONTROLLER: case UFS_POWER_PHY: *value = power_state(u); break;
    default:
        *value = *plain_register(u, part, offset);
        if (part == UFS_TOP && offset == TOP_POWER)
            *value |= PHY_MEMORY_READY;
    }
    return true;
}

static bool part_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    const struct ufs_place *place = opaque;
    struct ufs *u = place->u;
    enum ufs_part part = place->part;

    if (part == UFS_PHY_MEMORY) {
        memcpy(u->phy_memory + offset, &value, size);
        return true;
    }
    if (part == UFS_CONTROLLER && (size == 4 || size == 8)) {
        controller_write(u, (unsigned)offset, (uint32_t)value);
        if (size == 8)
            controller_write(u, (unsigned)offset + 4, (uint32_t)(value >> 32));
        update_lines(u);
        return true;
    }
    if (size != 4 || part >= UFS_POWER_ALL)
        return false;
    if (part != UFS_TOP || offset > TOP_CRYPTO)
        *plain_register(u, part, offset) = (uint32_t)value;
    return true;
}

struct device ufs_device(struct ufs *u, enum ufs_part part, uint64_t base)
{
    static const uint64_t sizes[UFS_PARTS] = {
        CONTROLLER_END, sizeof(u->top), sizeof(u->security), sizeof(u->phy_memory), sizeof(u->subsystem), 4, 4, 4,
    };

    u->places[part] = (struct ufs_place){ u, part };
    return (struct device){ .name = "storage", .base = base, .size = sizes[part], .opaque = &u->places[part],
                            .read = part_read, .write = part_write };
}

void ufs_power(struct ufs *u, bool on)
{
    if (u->powered && !on) {
        reset(u);
        update_lines(u);
    }
    u->powered = on;
}

bool ufs_init(struct ufs *u, const char *file)
{
    off_t size;
    char *name;

    u->file = open(file, O_RDWR | O_CLOEXEC);
    if (u->file < 0 && (errno == EACCES || errno == EROFS)) {
        u->file = open(file, O_RDONLY | O_CLOEXEC);
        u->read_only = true;
    }
    size = u->file < 0 ? -1 : lseek(u->file, 0, SEEK_END);
    if (size < UFS_BLOCK) {
        fprintf(stderr, "g6emu: %s: %s\n", file, size < 0 ? strerror(errno) : "too small to be a disk");
        if (u->file >= 0)
            close(u->file);
        u->file = 0;
        return false;
    }
    u->blocks = (uint64_t)size / UFS_BLOCK;
    if (asprintf(&name, "%s.rpmb", file) < 0)
        return false;
    if (!rpmb_open(&u->rpmb, name))
        fprintf(stderr, "g6emu: %s: no replay protected memory\n", name);
    free(name);
    for (unsigned i = 0; i < 2; i++)
        if (!(u->attributes[i] = calloc(65536, sizeof(uint32_t))))
            return false;
    u->values[0x00] = 1;                                /* start from boot unit A */
    u->values[0x02] = 0x11;                             /* active */
    u->values[0x07] = u->values[0x08] = 8;
    u->values[0x0a] = 2;                                /* the reference clock: 38.4 MHz */
    u->values[0x0c] = 2;
    u->values[0x17] = 10;                               /* microseconds that it is needed for afterwards */
    u->top[TOP_VERSION / 4] = 0x201;
    u->top[TOP_CARD / 4] = 1;
    u->top[TOP_CRYPTO / 4] = CRYPTO_TESTED;
    reset(u);
    return true;
}

void ufs_free(struct ufs *u)
{
    if (u->file)
        close(u->file);
    rpmb_close(&u->rpmb);
    free(u->attributes[0]);
    free(u->attributes[1]);
    *u = (struct ufs){ 0 };
}
