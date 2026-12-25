#include "soc/uart.h"

#define UARTDR 0x00
#define UARTFR 0x18
#define UARTIMSC_END 0x48

#define FR_RXFE (1u << 4)
#define FR_TXFE (1u << 7)

static bool uart_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    (void)opaque;
    (void)size;
    if (offset > UARTIMSC_END)
        return false;
    /* No input yet, so the receive FIFO is always empty. */
    *value = offset == UARTFR ? FR_RXFE | FR_TXFE : 0;
    return true;
}

static bool uart_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    FILE *out = opaque;

    (void)size;
    if (offset > UARTIMSC_END)
        return false;
    if (offset == UARTDR) {
        fputc((int)(value & 0xff), out);
        fflush(out);
    }
    /* Baud rate, line control and interrupt mask writes have no effect. */
    return true;
}

struct device uart_device(uint64_t base, FILE *out)
{
    return (struct device){
        .name = "pl011", .base = base, .size = UART_SIZE, .opaque = out,
        .read = uart_read, .write = uart_write,
    };
}
