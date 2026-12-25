/* PL011 and DesignWare 8250 UARTs with interrupts, connected to the host's terminal. */
#ifndef G6_UART_H
#define G6_UART_H

#include <stdio.h>

#include "mem/bus.h"
#include "soc/tensor_g6.h"

struct gic;

#define UART_SIZE 0x1000
#define DW8250_SIZE 0x100

struct uart {
    enum uart_kind kind;
    FILE *out;
    struct gic *gic;
    unsigned irq;
    uint32_t regs[0x50 / 4];    /* line and FIFO settings, only stored */
    uint32_t cr, imsc, ris;     /* PL011; the 8250 uses regs, and: */
    bool thre;                  /* "transmitter empty" has not been reported yet */
    uint8_t rx[65536];          /* host input: first the FIFO, then what waits for it */
    unsigned rx_head, rx_count;
    unsigned rx_fifo;           /* how many of rx_count the guest can see */
    unsigned empty_polls;       /* times the guest looked for input in vain */
    unsigned settled;           /* uart_tick() calls since it began to listen */
};

void uart_init(struct uart *u, enum uart_kind kind, FILE *out, struct gic *gic, unsigned irq);
struct device uart_device(struct uart *u, uint64_t base);
/* Call this about once per millisecond of guest time. */
void uart_tick(struct uart *u);
/* Queue host input. Returns how many bytes fit. */
unsigned uart_receive(struct uart *u, const uint8_t *data, unsigned len);

#endif
