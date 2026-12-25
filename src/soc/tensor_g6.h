/* SoC description: core layout and memory map. */
#ifndef G6_SOC_H
#define G6_SOC_H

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
#define G6_GICD_BASE 0x08000000ull
#define G6_GICR_BASE 0x080a0000ull
#define G6_UART_BASE 0x09000000ull
#define G6_RAM_BASE  0x40000000ull
#define G6_RAM_DEFAULT_SIZE (512ull << 20)

/* Interrupt IDs. */
#define G6_IRQ_CNTHP 26
#define G6_IRQ_CNTV  27
#define G6_IRQ_CNTPS 29
#define G6_IRQ_CNTP  30
#define G6_IRQ_UART  33

#endif
