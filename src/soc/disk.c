#include "soc/disk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FEATURE_SEG_MAX (1ull << 2)
#define FEATURE_READ_ONLY (1ull << 5)
#define FEATURE_FLUSH (1ull << 9)

enum { REQUEST_IN = 0, REQUEST_OUT = 1, REQUEST_FLUSH = 4, REQUEST_ID = 8 };
enum { REPLY_OK = 0, REPLY_ERROR = 1, REPLY_UNSUPPORTED = 2 };

#define SECTOR 512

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
static uint8_t move_data(struct disk *d, const struct request *r, bool write, uint64_t sector)
{
    uint64_t length = write ? r->out - 16 : r->in - 1, skip = write ? 16 : 0, place = sector * SECTOR;

    if (length % SECTOR || sector > d->sectors || length / SECTOR > d->sectors - sector ||
        (write && d->read_only))
        return REPLY_ERROR;
    for (unsigned i = write ? 0 : r->readable; length; i++) {
        uint64_t n = r->piece[i].length;

        if (skip >= n) {
            skip -= n;
            continue;
        }
        n -= skip;
        if (n > length)
            n = length;
        if (!transfer_file(d, write, r->piece[i].data + skip, n, place))
            return REPLY_ERROR;
        place += n;
        length -= n;
        skip = 0;
    }
    return REPLY_OK;
}

static void notify(void *device, unsigned queue)
{
    struct disk *d = device;
    struct request r;

    while (virtio_take(&d->virtio, queue, &r)) {
        struct { uint32_t type, reserved; uint64_t sector; } header;
        uint8_t reply = REPLY_UNSUPPORTED;
        char id[20] = "tensor-g6-emulator";

        if (request_read(&r, 0, &header, sizeof(header)) < sizeof(header) || !r.in) {
            virtio_broken(&d->virtio);
            return;
        }
        switch (header.type) {
        case REQUEST_IN: reply = move_data(d, &r, false, header.sector); break;
        case REQUEST_OUT: reply = move_data(d, &r, true, header.sector); break;
        case REQUEST_FLUSH: reply = fdatasync(d->file) ? REPLY_ERROR : REPLY_OK; break;
        case REQUEST_ID:
            request_write(&r, 0, id, r.in - 1 < sizeof(id) ? r.in - 1 : sizeof(id));
            reply = REPLY_OK;
            break;
        }
        request_write(&r, r.in - 1, &reply, 1);         /* the last byte */
        virtio_done(&d->virtio, queue, &r, (uint32_t)r.in);
    }
}

static void read_config(void *device, uint8_t config[VIRTIO_CONFIG_SIZE])
{
    const struct disk *d = device;
    uint32_t segments = VIRTIO_QUEUE_MAX - 2;

    memcpy(config, &d->sectors, 8);
    memcpy(config + 12, &segments, 4);
}

static const struct virtio_kind kind = {
    .id = 2, .class_code = 0x018000, .notify = notify, .read_config = read_config,
};

bool disk_init(struct disk *d, struct pci *pci, const char *file)
{
    struct stat st;

    d->read_only = false;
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
    virtio_init(&d->virtio, pci, &kind, d, 1,
                FEATURE_FLUSH | FEATURE_SEG_MAX | (d->read_only ? FEATURE_READ_ONLY : 0));
    return true;
}

void disk_free(struct disk *d)
{
    if (d->file >= 0)
        close(d->file);
    d->file = -1;
}
