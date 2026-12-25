/* ARM PL011 UART with interrupts, connected to the host's terminal. */
#ifndef G6_UART_H
#define G6_UART_H

#include <stdio.h>

#include "mem/bus.h"

struct gic;

#define UART_SIZE 0x1000

struct uart {
    FILE *out;
    struct gic *gic;
    unsigned irq;
    uint32_t regs[0x50 / 4];    /* line and FIFO settings, only stored */
    uint32_t cr, imsc, ris;
    uint8_t rx[65536];          /* host input waiting for the guest */
    unsigned rx_head, rx_count;
};

void uart_init(struct uart *u, FILE *out, struct gic *gic, unsigned irq);
struct device uart_device(struct uart *u, uint64_t base);
/* Queue host input. Returns how many bytes fit. */
unsigned uart_receive(struct uart *u, const uint8_t *data, unsigned len);

#endif
