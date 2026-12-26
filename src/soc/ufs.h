/*
 * The phone's storage: a UFS host controller (JESD223, version 4, with several queues)
 * with what Google put around it, and the UFS device (JESD220) that it is connected to.
 * The device has one logical unit, which is a file, and the replay protected memory, which is
 * in another file next to it.
 */
#ifndef G6_UFS_H
#define G6_UFS_H

#include "mem/bus.h"
#include "soc/gia.h"
#include "soc/rpmb.h"
#include "soc/smmu.h"

#define UFS_QUEUES 16
#define UFS_BLOCK 4096

enum ufs_part { UFS_CONTROLLER, UFS_TOP, UFS_SECURITY, UFS_PHY_MEMORY, UFS_SUBSYSTEM, UFS_POWER_ALL,
                UFS_POWER_CONTROLLER, UFS_POWER_PHY, UFS_PARTS };

struct ufs {
    struct ufs_place {
        struct ufs *u;
        enum ufs_part part;
    } places[UFS_PARTS];                /* registers are in several places */
    struct dma dma;
    struct line line, queue_line[UFS_QUEUES];
    bool verbose, read_only;
    int file;                           /* 0 if there is none */
    uint64_t blocks;

    /* The controller. */
    uint32_t registers[0x4000 / 4];     /* those that only keep what is written */
    uint32_t top[0x718 / 4], subsystem[0x18 / 4], security;
    uint8_t phy_memory[0xa000];
    uint32_t status, enable;            /* interrupts */
    bool on, link, hibernating;
    unsigned power_change;              /* how the last change of the link's power mode went */
    struct ufs_queue {
        uint32_t head, tail, control, stopped, cleanup;     /* of the submission queue; offsets in bytes */
        uint32_t done_head, done_tail;                      /* of the completion queue */
        uint32_t submission_status, submission_enable, status, enable, aggregation;
    } queue[UFS_QUEUES];
    uint32_t *attributes[2];            /* of the link: this end's and the device's; 65536 each */

    /* The device. */
    struct rpmb rpmb;
    uint64_t values[256];
    bool flags[256];

    /* The power domain that it is in, as the power manager has it. */
    bool powered;
};

/* False, with a message, if the file is no good. */
bool ufs_init(struct ufs *u, const char *file);
void ufs_free(struct ufs *u);
struct device ufs_device(struct ufs *u, enum ufs_part part, uint64_t base);
/* The power domain was turned on or off. */
void ufs_power(struct ufs *u, bool on);

#endif
