/* SoC description: core layout and memory map. */
#ifndef G6_SOC_H
#define G6_SOC_H

#include "mem/bus.h"

enum core_type { CORE_C1_ULTRA, CORE_C1_PRO };

struct core_desc {
    enum core_type type;
    unsigned clock_mhz;
};

#define G6_NCORES 7
extern const struct core_desc g6_cores[G6_NCORES];

/*
 * PLACEHOLDER memory map, not Tensor G6's. It matches QEMU's "virt" board so
 * that test programs run unchanged on both. The real addresses have to come
 * from the Pixel 11 device tree (milestone M7).
 */
#define G6_UART_BASE 0x09000000ull
#define G6_RAM_BASE  0x40000000ull
#define G6_RAM_DEFAULT_SIZE (128ull << 20)

bool g6_soc_init(struct bus *bus, uint64_t ram_size);

#endif
