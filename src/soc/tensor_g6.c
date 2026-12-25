#include "soc/tensor_g6.h"

/*
 * Order and kinds from Google's device tree: two "gelas_ll" (C1-Pro in a low
 * leakage build), four "gelas" (C1-Pro) and one "travis" (C1-Ultra). Clocks are
 * from press coverage.
 */
const struct core_desc g6_cores[G6_NCORES] = {
    { CORE_C1_PRO, 2650 }, { CORE_C1_PRO, 2650 },
    { CORE_C1_PRO, 3380 }, { CORE_C1_PRO, 3380 },
    { CORE_C1_PRO, 3380 }, { CORE_C1_PRO, 3380 },
    { CORE_C1_ULTRA, 4110 },
};

const struct board board_virt = {
    .name = "virt",
    .gicd = 0x08000000, .gicr = 0x080a0000, .nirqs = 256,
    .uart_kind = UART_PL011, .uart = 0x09000000, .uart_irq = 33,
    .disk = 0x10000000, .disk_irq = 35,
    .ram_base = 0x40000000, .ram_size = 512ull << 20,
    .pa_bits = 48,                  /* like QEMU; the cores really have 40 */
};

const struct board board_pixel = {
    .name = "pixel",
    .gicd = 0x09228000, .gicr = 0x092a8000, .nirqs = 992,
    .uart_kind = UART_DW8250, .uart = 0x3bdd6000, .uart_irq = 32 + 0x190,
    .disk = 0x70000000, .disk_irq = 32 + 900,       /* where the phone has nothing */
    .ram_base = 0x80000000, .ram_size = 2048ull << 20,
    .stub_base = 0, .stub_size = 0x80000000,
    .pa_bits = 40,
    .firmware_smc = true,
};
