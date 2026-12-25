#include "soc/uart.h"

#include <string.h>

#include "soc/gic.h"

enum {
    UARTDR = 0x00, UARTRSR = 0x04, UARTFR = 0x18, UARTCR = 0x30, UARTIMSC = 0x38,
    UARTRIS = 0x3c, UARTMIS = 0x40, UARTICR = 0x44, UARTDMACR = 0x48, UARTID = 0xfe0,
};

enum { FR_RXFE = 1 << 4, FR_TXFE = 1 << 7 };
enum { INT_RX = 1 << 4, INT_TX = 1 << 5, INT_RT = 1 << 6 };

#define FIFO_SIZE 16
#define POLLING 100             /* a guest that looks this often wants input */
#define SETTLE_TICKS 20

/*
 * Drivers empty the FIFO whenever they start up, and Linux opens and closes its
 * console several times while it boots. That would lose input typed (or piped
 * in) early, so it stays with the host until the guest has listened for a while.
 */
static bool listening(const struct uart *u)
{
    return (u->imsc & (INT_RX | INT_RT)) || u->empty_polls >= POLLING;
}

static void fill_fifo(struct uart *u)
{
    if (!listening(u))
        u->settled = 0;
    else if (u->settled >= SETTLE_TICKS && !u->rx_fifo)
        u->rx_fifo = u->rx_count < FIFO_SIZE ? u->rx_count : FIFO_SIZE;
}

static void update_irq(struct uart *u)
{
    fill_fifo(u);
    if (u->rx_fifo)
        u->ris |= INT_RX | INT_RT;
    else
        u->ris &= ~(uint32_t)(INT_RX | INT_RT);
    if (u->gic)
        gic_set_level(u->gic, 0, u->irq, (u->ris & u->imsc) != 0);
}

static bool uart_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    static const uint8_t id[] = { 0x11, 0x10, 0x34, 0x00, 0x0d, 0xf0, 0x05, 0xb1 };
    struct uart *u = opaque;

    (void)size;
    if (offset >= UARTID) {
        *value = id[(offset - UARTID) / 4];
        return true;
    }
    if (offset > UARTDMACR)
        return false;
    switch (offset) {
    case UARTDR:
        *value = 0;
        if (u->rx_fifo) {
            *value = u->rx[u->rx_head];
            u->rx_head = (u->rx_head + 1) % sizeof(u->rx);
            u->rx_count--;
            u->rx_fifo--;
            update_irq(u);
        }
        break;
    case UARTRSR: *value = 0; break;
    case UARTFR:
        if (!u->rx_fifo && u->empty_polls < POLLING && ++u->empty_polls == POLLING)
            update_irq(u);
        *value = FR_TXFE | (u->rx_fifo ? 0 : FR_RXFE);
        break;
    case UARTCR: *value = u->cr; break;
    case UARTIMSC: *value = u->imsc; break;
    case UARTRIS: *value = u->ris; break;
    case UARTMIS: *value = u->ris & u->imsc; break;
    default: *value = u->regs[offset / 4];
    }
    return true;
}

static bool uart_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct uart *u = opaque;

    (void)size;
    if (offset > UARTDMACR)
        return offset >= UARTID;
    switch (offset) {
    case UARTDR:
        fputc((int)(value & 0xff), u->out);
        if ((value & 0xff) == '\n' || u->rx_count || (u->imsc & INT_RX))
            fflush(u->out);
        u->empty_polls = 0;             /* it was only waiting to send */
        u->ris |= INT_TX;               /* sent at once, so there is room again */
        break;
    case UARTRSR: case UARTFR: break;
    case UARTCR: u->cr = (uint32_t)value; break;
    case UARTIMSC: u->imsc = (uint32_t)value; break;
    case UARTICR: u->ris &= ~(uint32_t)value; break;
    default: u->regs[offset / 4] = (uint32_t)value;
    }
    update_irq(u);
    return true;
}

void uart_tick(struct uart *u)
{
    if (listening(u) && u->settled < SETTLE_TICKS && ++u->settled == SETTLE_TICKS)
        update_irq(u);
}

void uart_init(struct uart *u, FILE *out, struct gic *gic, unsigned irq)
{
    memset(u, 0, sizeof(*u));
    u->out = out;
    u->gic = gic;
    u->irq = irq;
    u->cr = 0x300;
}

unsigned uart_receive(struct uart *u, const uint8_t *data, unsigned len)
{
    unsigned n = 0;

    while (n < len && u->rx_count < sizeof(u->rx))
        u->rx[(u->rx_head + u->rx_count++) % sizeof(u->rx)] = data[n++];
    update_irq(u);
    return n;
}

struct device uart_device(struct uart *u, uint64_t base)
{
    return (struct device){
        .name = "pl011", .base = base, .size = UART_SIZE, .opaque = u,
        .read = uart_read, .write = uart_write,
    };
}
