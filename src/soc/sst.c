#include "soc/sst.h"

#include "soc/machine.h"

enum { COUNTER_LOW = 0x0c, COUNTER_HIGH = 0x10 };
/* The first timer's place is there, but it is not for the cores. */
enum { TIMER = 0x2000, TIMER_VALUE = 0, TIMER_CONTROL = 4, TIMER_COMPARATOR = 8 };
enum { ENABLE = 1, RESET = 8, INTERRUPT = 16 };

static uint64_t counter(const struct sst *s)
{
    return (uint64_t)((unsigned __int128)machine_time(s->m) * s->rate / CNTFRQ);
}

uint64_t sst_update(struct sst *s)
{
    uint64_t end = s->start + s->comparator;
    bool running = (s->control & (ENABLE | RESET)) == ENABLE && !s->fired;

    if (running && counter(s) >= end) {
        s->fired = true;
        running = false;
    }
    line_set(&s->line, s->fired && (s->control & INTERRUPT));
    /* Round up, or the counter would not be there yet. */
    return running ? (uint64_t)(((unsigned __int128)end * CNTFRQ + s->rate - 1) / s->rate) : UINT64_MAX;
}

static bool sst_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    struct sst *s = opaque;
    uint64_t now = counter(s);

    if (size != 4)
        return false;
    switch (offset) {
    case COUNTER_LOW:
        s->latch = (uint32_t)(now >> 32);
        *value = (uint32_t)now;
        return true;
    case COUNTER_HIGH: *value = s->latch; return true;
    case TIMER + TIMER_VALUE: *value = (uint32_t)(now - s->start); return true;
    case TIMER + TIMER_CONTROL: *value = s->control; return true;
    case TIMER + TIMER_COMPARATOR: *value = s->comparator; return true;
    }
    return false;
}

static bool sst_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct sst *s = opaque;

    if (size != 4)
        return false;
    switch (offset) {
    case TIMER + TIMER_VALUE: s->start = counter(s) - (uint32_t)value; break;
    case TIMER + TIMER_CONTROL:
        s->control = (uint32_t)value;
        if (value & RESET)
            s->fired = false;
        break;
    case TIMER + TIMER_COMPARATOR: s->comparator = (uint32_t)value; break;
    default: return false;
    }
    machine_alarm(s->m, sst_update(s));
    return true;
}

struct device sst_device(struct sst *s, struct machine *m, uint64_t base, uint64_t size)
{
    s->m = m;
    return (struct device){ .name = "system timer", .base = base, .size = size, .opaque = s,
                            .read = sst_read, .write = sst_write };
}
