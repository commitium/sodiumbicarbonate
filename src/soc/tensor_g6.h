/* SoC description: core layout, and the memory maps of the two boards. */
#ifndef G6_SOC_H
#define G6_SOC_H

#include <stdbool.h>
#include <stdint.h>

enum core_type { CORE_C1_ULTRA, CORE_C1_PRO };

struct core_desc {
    enum core_type type;
    unsigned clock_mhz;
};

#define G6_NCORES 7
extern const struct core_desc g6_cores[G6_NCORES];

enum uart_kind { UART_PL011, UART_DW8250 };

struct board {
    const char *name;
    uint64_t gicd, gicr;
    unsigned nirqs;                 /* interrupt IDs, a multiple of 32 */
    enum uart_kind uart_kind;
    uint64_t uart;
    unsigned uart_irq;
    uint64_t pci;                   /* the bus for virtio devices, see virtio.h */
    unsigned pci_irq;               /* the first of PCI_SLOTS */
    uint64_t ram_base, ram_size;    /* ram_size is only the default */
    /* A range where unknown hardware reads as zero instead of faulting. */
    uint64_t stub_base, stub_size;
    unsigned pa_bits;               /* physical address size: 40 or 48 */
    bool firmware_smc;              /* PSCI always uses SMC */
};

/*
 * "virt" has the addresses of QEMU's board of that name, so that test programs
 * run unchanged on both. "pixel" has those of the Pixel 11, from Google's
 * GPL-2.0 device tree sources for the Tensor G6 (malibu-*.dtsi).
 */
extern const struct board board_virt, board_pixel;

/* Interrupt IDs of the performance monitors and the timers. */
#define G6_IRQ_PMU   23
#define G6_IRQ_CNTHP 26
#define G6_IRQ_CNTV  27
#define G6_IRQ_CNTPS 29
#define G6_IRQ_CNTP  30

#endif
