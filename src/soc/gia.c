#include "soc/gia.h"

enum { STATUS = 0, OVERFLOW = 4, ENABLE = 8, MASK = 12, TRIGGER = 16, HYBRID = 20, GIA_SIZE = 0x20 };

static uint32_t pending(const struct gia *g)
{
    return g->pulse ? g->status | g->overflow : g->input | g->trigger;
}

static void update(struct gia *g)
{
    bool raise = pending(g) & g->enable & g->mask;

    if (raise == g->raised)
        return;
    g->raised = raise;
    line_set(&g->output, raise);
}

static void latch(struct gia *g, uint32_t bits)
{
    g->overflow |= g->status & bits;
    g->status |= bits;
}

void line_set(const struct line *line, bool level)
{
    struct gia *g = line->gia;
    uint32_t bit = 1u << (line->number & 31);

    if (line->gic)
        gic_set_level(line->gic, 0, line->number, level);
    if (!g || !!(g->input & bit) == level)
        return;
    g->input ^= bit;
    if (g->pulse && level)
        latch(g, bit);
    update(g);
}

void line_pulse(const struct line *line)
{
    line_set(line, true);
    line_set(line, false);
}

static bool gia_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct gia *g = opaque;

    (void)size;
    switch (offset) {
    case STATUS: *value = g->pulse ? g->status : pending(g); break;
    case OVERFLOW: *value = g->pulse ? g->overflow : 0; break;
    case ENABLE: *value = g->enable; break;
    case MASK: *value = g->mask; break;
    case TRIGGER: *value = g->trigger; break;
    default: *value = 0;
    }
    return true;
}

static bool gia_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct gia *g = opaque;
    uint32_t v = (uint32_t)value;

    (void)size;
    switch (offset) {
    case STATUS: g->status &= ~v; break;
    case OVERFLOW: g->overflow &= ~v; break;
    case ENABLE: g->enable = v; break;
    case MASK: g->mask = v; break;
    case TRIGGER:
        if (g->pulse)
            latch(g, v & ~g->trigger);
        g->trigger = v;
        break;
    }
    update(g);
    return true;
}

struct device gia_device(struct gia *g, bool pulse, uint64_t base)
{
    g->pulse = pulse;
    return (struct device){ .name = "gia", .base = base, .size = GIA_SIZE, .opaque = g,
                            .read = gia_read, .write = gia_write };
}
