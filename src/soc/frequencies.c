#include "soc/frequencies.h"

#include <stdio.h>
#include <string.h>

#include "soc/cpm.h"

/* ---- The parts ---- */

enum { MAX_LEVELS = 24 };

/*
 * The names are the real ones. So are the numbers of those that are in "direct" folders
 * and of the processors, which the driver knows, and the frequencies of the processors and
 * the memory, which the device tree has. Most of the others are made up.
 */
static const struct part {
    char name[8];
    const char *folder;                 /* if it is not the name */
    /* The kernel sets limits; or the level, with registers that a folder names, or ones that it knows. */
    enum { CLAMPED = 1, TARGETED, INTERCONNECT, PROCESSOR } kind;       /* 0: there is no such part */
    uint16_t mhz[MAX_LEVELS];           /* the fastest first */
} parts[] = {
    [0] = { "gpu", NULL, CLAMPED, { 1100, 900, 700, 500, 350, 200 } },
    [1] = { "gmc0", "gmc", CLAMPED,
            { 4800, 4224, 3750, 3199, 2764, 2400, 2133, 1500, 1374, 1066, 666, 533, 421 } },
    [2] = { "memss", NULL, CLAMPED, { 1200, 1056, 844, 750, 614, 537, 268, 175 } },
    [3] = { "fabhbw", NULL, CLAMPED, { 1200, 1066, 800, 600, 400, 200 } },
    [4] = { "fabsyss", NULL, CLAMPED, { 800, 600, 400, 200 } },
    [5] = { "codec3p", NULL, CLAMPED, { 1000, 800, 600, 400, 200 } },
    [6] = { "cpuacc", NULL, CLAMPED, { 1200, 1000, 800, 533, 400 } },
    [7] = { "dpu", NULL, TARGETED, { 1000, 800, 600, 400, 200 } },
    [8] = { "fabstby", NULL, CLAMPED, { 800, 576, 400, 200 } },
    [9] = { "fabdisp", NULL, CLAMPED, { 800, 600, 400, 200 } },
    [13] = { "g2d", NULL, TARGETED, { 1000, 800, 600, 400, 200 } },
    [14] = { "gcv", NULL, TARGETED, { 1000, 800, 600, 400, 200 } },
    [26] = { "ispbe", NULL, TARGETED, { 1000, 800, 600, 400, 200 } },
    [27] = { "ispfe", NULL, TARGETED, { 1000, 800, 600, 400, 200 } },
    [31] = { "pcie", NULL, TARGETED, { 800, 600, 400, 200 } },
    [34] = { "dsu", NULL, INTERCONNECT, { 2600, 2200, 1920, 1400, 1000, 691 } },
    [35] = { "cpu0", NULL, PROCESSOR,
             { 2649, 2496, 2342, 2227, 2150, 2073, 1920, 1824, 1728, 1632, 1536, 1440, 1344, 1248,
               1152, 1036, 960, 883, 787, 691, 614, 533, 394 } },
    [36] = { "cpu1", NULL, PROCESSOR,
             { 3379, 3148, 2899, 2649, 2476, 2304, 2169, 2035, 1920, 1804, 1689, 1574, 1440, 1305,
               1171, 1036, 921, 844, 768, 691, 614, 533, 394 } },
    [37] = { "cpu2", NULL, PROCESSOR,
             { 4109, 4013, 3898, 3782, 3571, 3340, 3033, 2803, 2649, 2496, 2323, 2150, 1996, 1843,
               1689, 1555, 1420, 1305, 1190, 1056, 921, 788 } },
};
enum { NPARTS = sizeof(parts) / sizeof(parts[0]) };
_Static_assert((int)NPARTS <= (int)FREQUENCY_PARTS, "there is a register for each part");

static unsigned levels_of(const struct part *p)
{
    unsigned n = 0;

    while (n < MAX_LEVELS && p->mhz[n])
        n++;
    return n;
}

/* ---- Messages ---- */

enum { GET_FREQUENCIES = 3 };
enum { GET_PARTS = 0, GET_PART = 1, GET_LEVELS = 2 };

unsigned frequencies_of(const char *part, unsigned level, unsigned *mhz)
{
    for (unsigned i = 0; i < NPARTS; i++) {
        if (strcmp(parts[i].name, part))
            continue;
        *mhz = level < MAX_LEVELS ? parts[i].mhz[level] : 0;
        return levels_of(&parts[i]);
    }
    return 0;
}

unsigned frequencies_number(const char *part)
{
    for (unsigned i = 0; i < NPARTS; i++)
        if (!strcmp(parts[i].name, part))
            return i;
    return 0;
}

static uint32_t level(const struct part *p, unsigned i)
{
    return i < levels_of(p) ? p->mhz[i] | 1u << 14 | (1000 - 25 * i) << 16 : 0;     /* MHz, valid, mV */
}

void frequencies_message(const uint32_t in[3], uint32_t out[3])
{
    unsigned request = in[0] >> 8 & 0xff, id = in[0] >> 16 & 0xff, index = in[0] >> 24;

    if ((in[0] & 0xff) != GET_FREQUENCIES)
        return;
    if (request == GET_PARTS)
        out[0] = NPARTS;
    if (id >= NPARTS)
        return;
    if (request == GET_PART) {
        out[0] = levels_of(&parts[id]);
        memcpy(out + 1, parts[id].name, 8);
    } else if (request == GET_LEVELS) {
        out[1] = level(&parts[id], index);
        out[2] = level(&parts[id], index + 1);
    }
}

/* ---- Registers ---- */

/* Where the levels are set. The files say where that is, so it can be anywhere that is free. */
#define LEVELS_BASE 0x0eb70000ull
enum { LEVEL_SETTING = 0x0, LEVEL_START = 0x4, LEVEL_STATUS = 0x8, LEVEL_PENDING = 0xc, LEVEL_STRIDE = 0x10 };
enum { STATUS_VALID = 1 << 5 };

static bool levels_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct frequencies *f = opaque;
    unsigned part = (unsigned)offset / LEVEL_STRIDE, at = (unsigned)offset % LEVEL_STRIDE;

    if (size != 4)
        return false;
    *value = at == LEVEL_SETTING ? f->setting[part] : at == LEVEL_STATUS ? f->level[part] | STATUS_VALID : 0;
    return true;
}

static bool levels_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct frequencies *f = opaque;
    unsigned part = (unsigned)offset / LEVEL_STRIDE, at = (unsigned)offset % LEVEL_STRIDE;

    if (size != 4)
        return false;
    if (at == LEVEL_SETTING)
        f->setting[part] = (uint32_t)value;
    else if (at == LEVEL_START && value & 1)
        f->level[part] = f->setting[part] >> 1 & 0x1f;
    return true;
}

struct device frequencies_levels(struct frequencies *f)
{
    return (struct device){ .name = "frequencies", .base = LEVELS_BASE, .size = LEVEL_STRIDE * FREQUENCY_PARTS,
                            .opaque = f, .read = levels_read, .write = levels_write };
}

/* The levels of the interconnect, at 0, and of the three kinds of core, from 0x10; behind each, what it is now. */
#define CORES_BASE 0x200c0780ull

static bool cores_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct frequencies *f = opaque;

    if (size != 4)
        return false;
    *value = f->cores[offset / 8];
    return true;
}

static bool cores_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct frequencies *f = opaque;

    if (size != 4)
        return false;
    if (!(offset & 4))
        f->cores[offset / 8] = (uint32_t)value;
    return true;
}

struct device frequencies_cores(struct frequencies *f)
{
    return (struct device){ .name = "core frequencies", .base = CORES_BASE, .size = sizeof(f->cores) * 2, .opaque = f,
                            .read = cores_read, .write = cores_write };
}

enum { VOTE_SIZE = 0x80, VOTE_GO = 0x24 };

static bool votes_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct frequencies *f = opaque;

    if (size != 4)
        return false;
    *value = f->votes[offset / 4];
    return true;
}

static bool votes_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct frequencies *f = opaque;

    if (size != 4)
        return false;
    if (offset % VOTE_SIZE != VOTE_GO)          /* a vote is counted at once, which clears this */
        f->votes[offset / 4] = (uint32_t)value;
    return true;
}

bool frequencies_votes(struct frequencies *f, const struct tree *t, struct device *d)
{
    uint64_t base, size;

    if (!tree_registers(t, tree_compatible(t, -1, "google,irm"), 0, &base, &size) || size > sizeof(f->votes))
        return false;
    *d = (struct device){ .name = "bandwidth votes", .base = base, .size = size, .opaque = f,
                          .read = votes_read, .write = votes_write };
    return true;
}

/* ---- Files ---- */

static void publish(struct cpm *c, const char *folder, const char *name, const char *file, uint64_t value)
{
    char path[96];

    snprintf(path, sizeof(path), "%.32s/%.16s/%.16s", folder, name, file);
    cpm_publish(c, path, value);
}

void frequencies_files(struct cpm *c, const struct tree *t)
{
    static const char domains[] = "perf/domains", targets[] = "pwr/dvfs/tgt_fe", votes[] = "perf/irm";
    int irm = tree_compatible(t, -1, "google,irm");
    uint64_t base, size;
    uint32_t length = 0;
    const char *names, *name;

    for (unsigned i = 0; i < NPARTS; i++) {
        const struct part *p = &parts[i];
        const char *folder = p->folder ? p->folder : p->name;
        uint64_t text = 0, at = LEVELS_BASE + LEVEL_STRIDE * i;

        if (!p->kind)
            continue;
        memcpy(&text, p->name, 8);
        publish(c, domains, folder, "DvfsHelperName", text);
        publish(c, domains, folder, "DvfsHelperId", i);
        publish(c, domains, folder, "cf.TargetNeeded", p->kind == PROCESSOR);
        publish(c, domains, folder, "df.ClampNeeded", p->kind == CLAMPED);
        publish(c, domains, folder, "df.TargetNeeded", p->kind == TARGETED || p->kind == INTERCONNECT);
        publish(c, domains, folder, "agg.min.devfreq", levels_of(p) - 1);
        publish(c, domains, folder, "agg.max.devfreq", 0);
        publish(c, domains, folder, "CurOpp", 0);
        if (p->kind != TARGETED)
            continue;
        publish(c, targets, p->name, "csr.cfg", at + LEVEL_SETTING);
        publish(c, targets, p->name, "csr.start", at + LEVEL_START);
        publish(c, targets, p->name, "csr.status", at + LEVEL_STATUS);
        publish(c, targets, p->name, "csr.outstand_pf", at + LEVEL_PENDING);
        publish(c, targets, p->name, "pf_level.init", 0);
    }

    if (!tree_registers(t, irm, 0, &base, &size))
        return;
    cpm_publish(c, "perf/irm/socViewBarStart", base);
    cpm_publish(c, "perf/irm/rangeApcClients", size);
    name = names = (const char *)tree_value(t, irm, "client-name", &length);
    if (!names || !length || names[length - 1])
        return;
    for (unsigned i = 0; name < names + length; i++, name += strlen(name) + 1) {
        publish(c, votes, name, "baseRegOffset", tree_cell(t, irm, "client-prop", 3 * i, 0));
        publish(c, votes, name, "index", tree_cell(t, irm, "client-prop", 3 * i + 1, 0));
        publish(c, votes, name, "apcSync", 0);
    }
}
