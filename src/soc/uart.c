#include "soc/uart.h"

#include <string.h>

#include "soc/gic.h"

enum {
    UARTDR = 0x00, UARTRSR = 0x04, UARTFR = 0x18, UARTCR = 0x30, UARTIMSC = 0x38,
    UARTRIS = 0x3c, UARTMIS = 0x40, UARTICR = 0x44, UARTDMACR = 0x48, UARTID = 0xfe0,
};

enum { FR_RXFE = 1 << 4, FR_TXFE = 1 << 7 };
enum { INT_RX = 1 << 4, INT_TX = 1 << 5, INT_RT = 1 << 6 };

/* 8250 registers, 4 bytes apart. The first two change places when LCR_DLAB is set. */
enum {
    DATA = 0, IER = 1, IIR = 2, LCR = 3, MCR = 4, LSR = 5, MSR = 6, SCR = 7, FCR = 8, DLL = 9,
    DLH = 10, USR = 0x1f,
};
enum { IER_RX = 1, IER_THRE = 2, LCR_DLAB = 0x80, MCR_LOOP = 0x10 };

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
    return (u->kind == UART_DW8250 ? u->regs[IER] & IER_RX : u->imsc & (INT_RX | INT_RT)) || u->empty_polls >= POLLING;
}

static void fill_fifo(struct uart *u)
{
    if (!listening(u))
        u->settled = 0;
    else if (u->settled >= SETTLE_TICKS && !u->rx_fifo)
        u->rx_fifo = u->rx_count < FIFO_SIZE ? u->rx_count : FIFO_SIZE;
}

/* The 8250's reason for interrupting, as in the low bits of IIR; 1 is none. */
static unsigned reason(const struct uart *u)
{
    return u->rx_fifo && (u->regs[IER] & IER_RX) ? 4 : u->thre && (u->regs[IER] & IER_THRE) ? 2 : 1;
}

static void update_irq(struct uart *u)
{
    fill_fifo(u);
    if (u->kind == UART_DW8250) {
        gic_set_level(u->gic, 0, u->irq, reason(u) != 1);
        return;
    }
    if (u->rx_fifo)
        u->ris |= INT_RX | INT_RT;
    else
        u->ris &= ~(uint32_t)(INT_RX | INT_RT);
    if (u->gic)
        gic_set_level(u->gic, 0, u->irq, (u->ris & u->imsc) != 0);
}

static uint8_t take_byte(struct uart *u)
{
    uint8_t byte = u->rx[u->rx_head];

    u->rx_head = (u->rx_head + 1) % sizeof(u->rx);
    u->rx_count--;
    u->rx_fifo--;
    return byte;
}

static void send(struct uart *u, uint64_t byte, bool flush)
{
    fputc((int)(byte & 0xff), u->out);
    if ((byte & 0xff) == '\n' || u->rx_count || flush)
        fflush(u->out);
    u->empty_polls = 0;             /* it was only waiting to send */
}

/* The guest looked for input. */
static void polled(struct uart *u)
{
    if (!u->rx_fifo && u->empty_polls < POLLING && ++u->empty_polls == POLLING)
        update_irq(u);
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
            *value = take_byte(u);
            update_irq(u);
        }
        break;
    case UARTRSR: *value = 0; break;
    case UARTFR:
        polled(u);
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
        send(u, value, u->imsc & INT_RX);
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

static bool dw_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    struct uart *u = opaque;
    bool dlab = u->regs[LCR] & LCR_DLAB;

    (void)size;
    *value = 0;
    switch (offset / 4) {
    case DATA:
        if (dlab)
            *value = u->regs[DLL];
        else if (u->rx_fifo)
            *value = take_byte(u);
        break;
    case IER: *value = u->regs[dlab ? DLH : IER]; break;
    case IIR:
        *value = reason(u) | (u->regs[FCR] & 1 ? 0xc0 : 0);
        if (reason(u) == 2)
            u->thre = false;
        break;
    case LSR:
        polled(u);
        *value = 0x60 | (u->rx_fifo != 0);      /* everything has been sent */
        break;
    case MSR:                       /* carrier, DSR and CTS; or MCR looped back */
        *value = !(u->regs[MCR] & MCR_LOOP) ? 0xb0
               : (u->regs[MCR] & 0xc) << 4 | (u->regs[MCR] & 1) << 5 | (u->regs[MCR] & 2) << 3;
        break;
    case LCR: case MCR: case SCR: *value = u->regs[offset / 4]; break;
    case USR: *value = 6 | (u->rx_fifo ? 8 : 0); break;
    }
    update_irq(u);
    return true;
}

static bool dw_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct uart *u = opaque;
    bool dlab = u->regs[LCR] & LCR_DLAB;

    (void)size;
    value &= 0xff;
    switch (offset / 4) {
    case DATA:
        if (dlab) {
            u->regs[DLL] = (uint32_t)value;
        } else {
            if (!(u->regs[MCR] & MCR_LOOP))
                send(u, value, u->regs[IER] & IER_RX);
            u->thre = true;
        }
        break;
    case IER:
        if (!dlab && (value & ~u->regs[IER] & IER_THRE))
            u->thre = true;
        u->regs[dlab ? DLH : IER] = (uint32_t)value;
        break;
    case IIR: u->regs[FCR] = (uint32_t)value; break;
    case LCR: case MCR: case SCR: u->regs[offset / 4] = (uint32_t)value; break;
    }
    update_irq(u);
    return true;
}

void uart_tick(struct uart *u)
{
    if (listening(u) && u->settled < SETTLE_TICKS && ++u->settled == SETTLE_TICKS)
        update_irq(u);
}

void uart_init(struct uart *u, enum uart_kind kind, FILE *out, struct gic *gic, unsigned irq)
{
    memset(u, 0, sizeof(*u));
    u->kind = kind;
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
    bool dw = u->kind == UART_DW8250;

    return (struct device){
        .name = dw ? "dw8250" : "pl011", .base = base, .opaque = u,
        .size = dw ? DW8250_SIZE : UART_SIZE,
        .read = dw ? dw_read : uart_read, .write = dw ? dw_write : uart_write,
    };
}
