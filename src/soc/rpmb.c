#include "soc/rpmb.h"

#include <endian.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "sha256.h"

_Static_assert(sizeof(struct rpmb_frame) == 512, "frame size");
_Static_assert(sizeof(struct rpmb_state) == 512, "state size");

enum { SET_KEY = 1, READ_COUNTER, WRITE_DATA, READ_DATA, READ_RESULT };     /* an answer has these << 8 */
enum { FINE, FAILED, BAD_MAC, BAD_COUNTER, BAD_ADDRESS, WRITE_FAILED, READ_FAILED, NO_KEY };

#define BLOCK 256
static const char magic[8] = "G6RPMB1";

bool rpmb_open(struct rpmb *r, const char *file)
{
    int fd = open(file, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    ssize_t n;

    if (fd < 0)
        return false;
    n = pread(fd, &r->state, sizeof(r->state), 0);
    if (!n) {
        r->state = (struct rpmb_state){ 0 };
        memcpy(r->state.magic, magic, sizeof(magic));
        if (ftruncate(fd, (off_t)sizeof(r->state) + RPMB_BLOCKS * BLOCK) ||
            pwrite(fd, &r->state, sizeof(r->state), 0) != sizeof(r->state))
            n = -1;
        else
            n = sizeof(r->state);
    }
    if (n != sizeof(r->state) || memcmp(r->state.magic, magic, sizeof(magic))) {
        close(fd);
        return false;
    }
    r->file = fd;
    return true;
}

void rpmb_close(struct rpmb *r)
{
    if (r->file)
        close(r->file);
    r->file = 0;
}

static bool save_state(const struct rpmb *r)
{
    return pwrite(r->file, &r->state, sizeof(r->state), 0) == sizeof(r->state);
}

static off_t place(uint32_t block)
{
    return (off_t)sizeof(struct rpmb_state) + (off_t)block * BLOCK;
}

/* Of all frames together, without what is before the data. */
static void sign(const struct rpmb *r, const struct rpmb_frame *frames, size_t count, uint8_t mac[SHA256_SIZE])
{
    struct hmac h;

    hmac_start(&h, r->state.key, sizeof(r->state.key));
    for (size_t i = 0; i < count; i++)
        hmac_add(&h, frames[i].data, sizeof(frames[i]) - offsetof(struct rpmb_frame, data));
    hmac_end(&h, mac);
}

static uint16_t write_data(struct rpmb *r, const struct rpmb_frame *frames, size_t count)
{
    uint32_t address = be16toh(frames[0].address);
    uint8_t mac[SHA256_SIZE];

    if (!r->state.has_key)
        return NO_KEY;
    if (be16toh(frames[0].count) != count)
        return FAILED;
    if (address + count > RPMB_BLOCKS)
        return BAD_ADDRESS;
    sign(r, frames, count, mac);
    if (memcmp(mac, frames[count - 1].mac, sizeof(mac)))
        return BAD_MAC;
    if (be32toh(frames[0].counter) != r->state.counter || r->state.counter == UINT32_MAX)
        return BAD_COUNTER;
    for (size_t i = 0; i < count; i++)
        if (pwrite(r->file, frames[i].data, BLOCK, place(address + (uint32_t)i)) != BLOCK)
            return WRITE_FAILED;
    r->state.counter++;
    return save_state(r) ? FINE : WRITE_FAILED;
}

bool rpmb_send(struct rpmb *r, const struct rpmb_frame *frames, size_t count)
{
    unsigned type = be16toh(frames[0].type);

    if (type == READ_RESULT)                    /* of the request before */
        return true;
    r->request = frames[0];
    switch (type) {
    case SET_KEY:
        r->result = FAILED;                     /* it has one */
        if (!r->state.has_key) {
            memcpy(r->state.key, frames[0].mac, sizeof(r->state.key));
            r->state.has_key = 1;
            r->result = save_state(r) ? FINE : WRITE_FAILED;
        }
        return true;
    case WRITE_DATA:
        r->result = write_data(r, frames, count);
        return true;
    case READ_COUNTER: case READ_DATA:
        r->result = r->state.has_key ? FINE : NO_KEY;
        return true;
    }
    r->request.type = 0;
    return false;
}

bool rpmb_receive(struct rpmb *r, struct rpmb_frame *frames, size_t count)
{
    unsigned type = be16toh(r->request.type);
    uint32_t address = be16toh(r->request.address);
    uint16_t result = r->result;

    if (!type)
        return false;
    memset(frames, 0, count * sizeof(*frames));
    if (type != READ_DATA)
        count = 1;
    else if (result == FINE && address + count > RPMB_BLOCKS)
        result = BAD_ADDRESS;
    for (size_t i = 0; i < count; i++) {
        struct rpmb_frame *f = &frames[i];

        if (type == READ_DATA && result == FINE &&
            pread(r->file, f->data, BLOCK, place(address + (uint32_t)i)) != BLOCK)
            result = READ_FAILED;
        if (type == READ_DATA || type == READ_COUNTER)
            memcpy(f->nonce, r->request.nonce, sizeof(f->nonce));
        if (type == READ_DATA || type == WRITE_DATA)
            f->address = r->request.address;
        if (type == READ_DATA)
            f->count = htobe16((uint16_t)count);
        if (type == READ_COUNTER || type == WRITE_DATA)
            f->counter = htobe32(r->state.counter);
        f->type = htobe16((uint16_t)(type << 8));
    }
    for (size_t i = 0; i < count; i++)
        frames[i].result = htobe16(result);
    if (r->state.has_key && type != SET_KEY)
        sign(r, frames, count, frames[count - 1].mac);
    return true;
}
