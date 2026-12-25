#include "soc/spmi.h"

#include <string.h>

enum { IRQ_STATUS = 0x08, COMMAND = 0x10, DATA = 0x14 };
enum { DONE = 1 << 0, NO_RESPONSE = 1 << 4 };
enum {
    WRITE = 0, READ = 1, LONG_WRITE = 2, LONG_READ = 3, FAR_WRITE = 4, FAR_READ = 5, WRITE_0 = 6,
};

static void run(struct spmi *s, uint32_t command)
{
    unsigned operation = command >> 2 & 31, target = command >> 7 & 15, n = (command >> 11 & 15) + 1;
    uint32_t address = command >> 15 & 0xffff;
    uint8_t *registers = s->targets[target], *data = (uint8_t *)&s->registers[DATA / 4];

    s->registers[IRQ_STATUS / 4] |= DONE;
    if (!registers) {
        s->registers[IRQ_STATUS / 4] |= NO_RESPONSE;
        return;
    }
    if (n > 0x10000 - address)
        n = 0x10000 - address;
    switch (operation) {
    case WRITE: case LONG_WRITE: case FAR_WRITE:
        memcpy(registers + address, data, n);
        break;
    case READ: case LONG_READ: case FAR_READ:
        memcpy(data, registers + address, n);
        break;
    case WRITE_0:
        registers[0] = data[0];
        break;
    }
}

static bool spmi_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct spmi *s = opaque;

    (void)size;
    *value = s->registers[offset / 4];
    return true;
}

static bool spmi_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct spmi *s = opaque;

    (void)size;
    if (offset == IRQ_STATUS) {
        s->registers[offset / 4] &= ~(uint32_t)value;
        return true;
    }
    s->registers[offset / 4] = (uint32_t)value;
    if (offset == COMMAND && value & 1)
        run(s, (uint32_t)value);
    return true;
}

void spmi_attach(struct spmi *s, unsigned target, uint8_t registers[0x10000])
{
    s->targets[target % SPMI_TARGETS] = registers;
}

struct device spmi_device(struct spmi *s, uint64_t base)
{
    return (struct device){ .name = "spmi", .base = base, .size = SPMI_SIZE, .opaque = s,
                            .read = spmi_read, .write = spmi_write };
}
