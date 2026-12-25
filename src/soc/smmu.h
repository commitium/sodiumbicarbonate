/*
 * An SMMU: address translation for devices, as in Arm's SMMUv3 architecture (IHI 0070),
 * with both stages. Nothing is cached, so invalidating is easy.
 */
#ifndef G6_SMMU_H
#define G6_SMMU_H

#include "mem/bus.h"
#include "soc/gia.h"

#define SMMU_SIZE 0x20000

struct smmu {
    struct bus *bus;
    uint32_t cr0, cr1, cr2, gbpa, irq_ctrl, gerror, gerrorn;
    uint64_t table;                     /* of streams */
    uint32_t table_config;
    uint64_t queue[3];                  /* base registers: commands, events, page requests */
    uint32_t prod[3], cons[3];
    uint64_t msi[3][2];                 /* kept, but interrupts go by wire */
    struct line events, errors;
    /*
     * The secure world's registers, if any. They can be set up like the others, but no
     * device here makes secure accesses.
     */
    struct smmu *secure;
};

struct device smmu_device(struct smmu *s, struct bus *bus, uint64_t base);

/* How a device gets at memory: through an SMMU as one of its streams, or directly (NULL). */
struct dma {
    struct bus *bus;
    struct smmu *smmu;
    uint32_t stream;
};

/*
 * Where an address of the device is, or NULL if it may not go there. *length is cut
 * to what is in one piece.
 */
void *dma_pointer(const struct dma *d, uint64_t address, uint64_t *length, bool write);
bool dma_read(const struct dma *d, uint64_t address, void *data, uint64_t length);
bool dma_write(const struct dma *d, uint64_t address, const void *data, uint64_t length);

#endif
