#include "soc/thermal.h"

#include <string.h>

#include "soc/frequencies.h"

enum { ZONE_TEMPERATURE = 1, THERMISTOR = 9, TABLE = 12, POWER = 14, THERMISTOR_AVERAGE = 16 };
enum { NOT_FOUND = 0xfb };                      /* -5 */

/* What the chip has, in degrees, and what a thermistor's converter gives for 30 degrees. */
enum { CHIP_TEMPERATURE = 35, THERMISTOR_VALUE = 40000 };

/* The parts that the zones measure. The two without a name have no levels. */
static const char *const zones[] = {
    "cpu2", "cpu1", "cpu0", NULL, "dsu", "gpu", "tpu", "aur", "ispfe", "ispbe", "codec3p", "memss", NULL,
};
enum { NZONES = sizeof(zones) / sizeof(zones[0]) };

/* ---- Shared memory. Where the phone has it is not known; this is next to the levels. ---- */

#define TABLES_BASE 0x0eb71000ull
enum { TABLE_SPACE = 0x100, NTABLES = 4 };

/* How far each zone's part is slowed down; statistics; counts of thresholds passed; the cores' limits. */
static const uint8_t lengths[NTABLES] = { NZONES, 99, 64, 10 };
/* The number of kinds of core. For each its zone, its limit as a level, and if it is limited now. */
static const uint8_t limits[10] = { 3, 0, 0, 0, 1, 0, 0, 2, 0, 0 };

static bool tables_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    uint64_t at = offset - (NTABLES - 1) * TABLE_SPACE;

    (void)opaque;
    *value = 0;
    for (unsigned i = 0; i < size && at + i < sizeof(limits); i++)
        *value |= (uint64_t)limits[at + i] << 8 * i;
    return true;
}

static bool tables_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    (void)opaque, (void)offset, (void)size, (void)value;
    return true;
}

struct device thermal_tables(void)
{
    return (struct device){ .name = "temperature tables", .base = TABLES_BASE, .size = TABLE_SPACE * NTABLES,
                            .read = tables_read, .write = tables_write };
}

/* ---- Messages: the request and an argument, then the zone or thermistor, and an error on the way back ---- */

/* The power that a zone's part takes at a level, in mW; and how many levels there are. */
static unsigned power(const struct tree *t, const char *part, unsigned level, uint32_t *mw)
{
    unsigned mhz, levels = frequencies_of(part, level, &mhz);
    int node = tree_compatible(t, -1, !strcmp(part, "tpu") ? "google,edgetpu-malibu" : "google,gxp-mbu");

    if (level < levels)                         /* made up: 3 W at 4 GHz, and less than in proportion below */
        *mw = 20 + mhz * (mhz / 16) / 340;
    if (levels || (strcmp(part, "tpu") && strcmp(part, "aur")))
        return levels;
    /* For these two the device tree has pairs of a frequency and the power. */
    levels = tree_cell(t, node, "gcip-dvfs-table-size", 0, 0);
    if (level < levels)
        *mw = tree_cell(t, node, "gcip-dvfs-table", 2 * level + 1, 0);
    return levels;
}

void thermal_message(const struct tree *t, const uint32_t in[3], uint32_t out[3])
{
    unsigned request = in[0] & 0xff, argument = in[0] >> 8 & 0xff, zone = in[0] >> 16 & 0xff;
    unsigned levels;

    out[0] = in[0] & 0xff00ff;
    switch (request) {
    case ZONE_TEMPERATURE:
        out[1] = CHIP_TEMPERATURE;
        break;
    case THERMISTOR:
    case THERMISTOR_AVERAGE:
        out[1] = THERMISTOR_VALUE;
        break;
    case TABLE:
        if (argument >= NTABLES) {
            out[0] |= (uint32_t)NOT_FOUND << 24;
            break;
        }
        out[1] = (uint32_t)TABLES_BASE + argument * TABLE_SPACE;
        out[2] = lengths[argument];
        break;
    case POWER:
        levels = zone < NZONES && zones[zone] ? power(t, zones[zone], argument, &out[1]) : 0;
        out[2] = levels ? levels - 1 : 0;
        break;
    }
}
