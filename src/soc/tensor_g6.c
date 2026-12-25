#include "soc/tensor_g6.h"

#include <stdio.h>

#include "soc/uart.h"

/* From press coverage and leaks; Google publishes no official table. */
const struct core_desc g6_cores[G6_NCORES] = {
    { CORE_C1_ULTRA, 4110 },
    { CORE_C1_PRO, 3380 }, { CORE_C1_PRO, 3380 },
    { CORE_C1_PRO, 3380 }, { CORE_C1_PRO, 3380 },
    { CORE_C1_PRO, 2650 }, { CORE_C1_PRO, 2650 },
};

bool g6_soc_init(struct bus *bus, uint64_t ram_size)
{
    struct device uart = uart_device(G6_UART_BASE, stdout);

    if (!bus_init(bus, G6_RAM_BASE, ram_size))
        return false;
    return bus_add_device(bus, &uart);
}
