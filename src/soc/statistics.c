#include "soc/statistics.h"

#include <string.h>

#include "soc/frequencies.h"

/* Where the phone has this is not known; here nothing else is. */
#define STATISTICS_BASE 0x0eba0000ull

enum { GET_SECTION = 0 };
enum { PLATFORM, BLOCKS, CONTROLLERS, CORES, MANAGER, BLOCKERS, VOTES, GATED };
enum { SAMPLE_TIME = 100, TICKS_PER_MS = 38400 };
enum { HEADER = 12, VERSION = 1 };

/* The meters' memory comes after that: a version, and what they have counted so far. */
#define METER_BASE (STATISTICS_BASE + STATISTICS_SECTIONS * STATISTICS_SPACE)
enum { METER_SPACE = 0x400, METER_ADDRESS = 0 };

/* What the sections are about. */
enum {
    PLATFORM_STATES = 6, BLOCK_STATES = 2, NBLOCKS = 60, MANAGER_STATES = 3,
    /* Controllers of the usual kind, and those of the cores, which have more levels. */
    NCONTROLLERS = 23, CONTROLLER_STATES = 16, NBIG = 4, BIG_STATES = 24,
    NCORES = 9, REASONS = 57, WHO = 18, VOTERS = 2, VOTED = 2, GATES = 22,
};

/* The parts that the controllers are for, as far as they have levels of speed. */
static const char *const parts[NCONTROLLERS + NBIG] = {
    [3] = "pcie", "fabdisp", "fabhbw", "memss", NULL, "fabstby", "fabsyss", "codec3p", "g2d", "gcv", "ispbe", "ispfe",
    "cpuacc", "dpu", "gmc0", NULL, NULL, "gpu", [NCONTROLLERS] = "cpu0", "cpu1", "cpu2", "dsu",
};

/* How often and for how long something was in a state, and when that began and ended last. */
struct __attribute__((packed)) state {
    uint32_t entered;
    uint64_t time, last_entry, last_exit;
};
enum { REASON = 17 };                           /* when last, for how long, and if now */

static const uint32_t lengths[STATISTICS_SECTIONS] = {
    [PLATFORM] = HEADER + PLATFORM_STATES * sizeof(struct state) + 1,
    [BLOCKS] = HEADER + NBLOCKS * (BLOCK_STATES * sizeof(struct state) + 1),
    [CONTROLLERS] = HEADER + NCONTROLLERS * (3 + CONTROLLER_STATES * sizeof(struct state)) +
                    NBIG * (3 + BIG_STATES * sizeof(struct state)),
    [CORES] = HEADER + NCORES * 4,
    [MANAGER] = HEADER + MANAGER_STATES * sizeof(struct state) + 1,
    [BLOCKERS] = HEADER + PLATFORM_STATES * 8 + (REASONS + PLATFORM_STATES * WHO) * REASON,
    [VOTES] = HEADER + VOTERS * VOTED * sizeof(struct state),
    [GATED] = HEADER + GATES * 4,
};
_Static_assert(HEADER + NCONTROLLERS * (3 + CONTROLLER_STATES * sizeof(struct state)) +
               NBIG * (3 + BIG_STATES * sizeof(struct state)) <= STATISTICS_SPACE, "a section is too long");

/* The states of one thing, which is in this one. Returns what comes after them. */
static uint8_t *states(uint8_t *p, unsigned count, unsigned current, uint64_t time)
{
    struct state s = { .entered = 1, .time = time };

    memcpy(p + current * sizeof(s), &s, sizeof(s));
    return p + count * sizeof(s);
}

static void controllers(uint8_t *p, uint64_t time)
{
    for (unsigned i = 0; i < NCONTROLLERS + NBIG; i++) {
        unsigned mhz;

        if (parts[i]) {
            p[0] = (uint8_t)frequencies_number(parts[i]);
            p[1] = 0;                           /* the fastest level */
            p[2] = (uint8_t)frequencies_of(parts[i], 0, &mhz);
        }
        p = states(p + 3, i < NCONTROLLERS ? CONTROLLER_STATES : BIG_STATES, 0, time);
    }
}

static void update(struct statistics *s)
{
    uint64_t sample = s->now(s->clock) / SAMPLE_TIME, time = sample * SAMPLE_TIME * TICKS_PER_MS;
    uint8_t *p;

    if (sample == s->sample && s->memory[0][0])
        return;
    s->sample = sample;
    for (unsigned i = 0; i < STATISTICS_SECTIONS; i++) {
        uint64_t length = lengths[i];
        uint32_t version = VERSION;

        memcpy(s->memory[i], &length, 8);
        memcpy(s->memory[i] + 8, &version, 4);
    }
    states(s->memory[PLATFORM] + HEADER, PLATFORM_STATES, 0, time);
    p = s->memory[BLOCKS] + HEADER;
    for (unsigned i = 0; i < NBLOCKS; i++) {
        p = states(p, BLOCK_STATES, 1, time);
        *p++ = 1;
    }
    controllers(s->memory[CONTROLLERS] + HEADER, time);
    states(s->memory[MANAGER] + HEADER, MANAGER_STATES, 0, time);
    /* Nothing keeps the phone from sleeping deeper, nobody votes, and nothing is gated: zeros. */
}

void statistics_message(const uint32_t in[3], uint32_t out[3])
{
    out[0] = in[0];
    out[1] = in[1];
    if (in[0] == GET_SECTION && in[1] < STATISTICS_SECTIONS)
        out[2] = (uint32_t)STATISTICS_BASE + in[1] * STATISTICS_SPACE;
}

void statistics_meter_message(const uint32_t in[3], uint32_t out[3])
{
    out[0] = in[0];                             /* and no error: settings make no difference */
    if (in[0] == METER_ADDRESS)
        out[2] = (uint32_t)METER_BASE;
}

static bool statistics_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    struct statistics *s = opaque;

    *value = offset == sizeof(s->memory) ? VERSION : 0;
    if (offset + size > sizeof(s->memory))
        return true;
    update(s);
    memcpy(value, s->memory[0] + offset, size);
    return true;
}

static bool statistics_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    (void)opaque, (void)offset, (void)size, (void)value;
    return true;
}

struct device statistics_device(struct statistics *s)
{
    return (struct device){ .name = "power statistics", .base = STATISTICS_BASE, .size = sizeof(s->memory) + METER_SPACE,
                            .opaque = s, .read = statistics_read, .write = statistics_write };
}
