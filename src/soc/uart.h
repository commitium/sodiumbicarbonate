/* Minimal ARM PL011: enough for polled output. */
#ifndef G6_UART_H
#define G6_UART_H

#include <stdio.h>

#include "mem/bus.h"

#define UART_SIZE 0x1000

struct device uart_device(uint64_t base, FILE *out);

#endif
