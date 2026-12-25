#include "fdt.h"

#include <endian.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

enum { BEGIN_NODE = 1, END_NODE = 2, PROP = 3, END = 9 };
enum { PHANDLE_GIC = 1, PHANDLE_CLOCK = 2 };
enum { SPI = 0, PPI = 1, LEVEL_HIGH = 4 };

struct builder {
    uint8_t *structure;
    size_t used, size;
    char strings[1024];
    size_t strings_used;
    bool overflow;
};

static void put(struct builder *b, const void *data, size_t len)
{
    size_t padded = (len + 3) & ~(size_t)3;

    if (b->used + padded > b->size) {
        b->overflow = true;
        return;
    }
    memset(b->structure + b->used, 0, padded);
    if (len)
        memcpy(b->structure + b->used, data, len);
    b->used += padded;
}

static void put32(struct builder *b, uint32_t v)
{
    v = htobe32(v);
    put(b, &v, 4);
}

static void begin(struct builder *b, const char *name)
{
    put32(b, BEGIN_NODE);
    put(b, name, strlen(name) + 1);
}

static void end(struct builder *b)
{
    put32(b, END_NODE);
}

static uint32_t string_offset(struct builder *b, const char *name)
{
    size_t len = strlen(name) + 1, off = 0;

    while (off < b->strings_used) {
        if (!strcmp(b->strings + off, name))
            return (uint32_t)off;
        off += strlen(b->strings + off) + 1;
    }
    if (off + len > sizeof(b->strings)) {
        b->overflow = true;
        return 0;
    }
    memcpy(b->strings + off, name, len);
    b->strings_used += len;
    return (uint32_t)off;
}

static void prop(struct builder *b, const char *name, const void *data, size_t len)
{
    put32(b, PROP);
    put32(b, (uint32_t)len);
    put32(b, string_offset(b, name));
    put(b, data, len);
}

static void prop_string(struct builder *b, const char *name, const char *value)
{
    prop(b, name, value, strlen(value) + 1);
}

static void prop_cells(struct builder *b, const char *name, const uint32_t *cells, size_t n)
{
    uint32_t be[32];

    for (size_t i = 0; i < n; i++)
        be[i] = htobe32(cells[i]);
    prop(b, name, be, n * 4);
}

#define CELLS(b, name, ...) \
    prop_cells(b, name, (const uint32_t[]){ __VA_ARGS__ }, \
               sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4)
#define HI(v) (uint32_t)((uint64_t)(v) >> 32)
#define LO(v) (uint32_t)(v)

static void cpus(struct builder *b, const struct machine *m)
{
    begin(b, "cpus");
    CELLS(b, "#address-cells", 2);
    CELLS(b, "#size-cells", 0);
    for (unsigned i = 0; i < m->ncpus; i++) {
        uint64_t reg = m->cpus[i].mpidr & 0xff00ffffffull;
        bool ultra = g6_cores[i].type == CORE_C1_ULTRA;
        char name[32];

        snprintf(name, sizeof(name), "cpu@%llx", (unsigned long long)reg);
        begin(b, name);
        prop_string(b, "device_type", "cpu");
        prop_string(b, "compatible", ultra ? "arm,c1-ultra" : "arm,c1-pro");
        CELLS(b, "reg", HI(reg), LO(reg));
        prop_string(b, "enable-method", "psci");
        /* Relative speed: a guess from the clock alone. */
        CELLS(b, "capacity-dmips-mhz", ultra ? 1024 : 700);
        CELLS(b, "clock-frequency", g6_cores[i].clock_mhz * 1000000u);
        end(b);
    }
    end(b);
}

size_t fdt_build(const struct machine *m, uint8_t *buf, size_t size, const char *cmdline,
                 uint64_t initrd_start, uint64_t initrd_end)
{
    enum { HEADER = 40, RESERVE = 16 };
    static const char timer_compat[] = "arm,armv8-timer";
    static const char uart_compat[] = "arm,pl011\0arm,primecell";
    static const char clock_names[] = "uartclk\0apb_pclk";
    static const char psci_compat[] = "arm,psci-1.0\0arm,psci-0.2";
    struct builder b = { .structure = buf + HEADER + RESERVE,
                         .size = size > 2048 ? size - 2048 : 0 };
    uint64_t redist = (uint64_t)GICR_STRIDE * m->ncpus;
    uint32_t header[10];
    size_t total;

    begin(&b, "");
    CELLS(&b, "#address-cells", 2);
    CELLS(&b, "#size-cells", 2);
    CELLS(&b, "interrupt-parent", PHANDLE_GIC);
    prop_string(&b, "compatible", "sodiumbicarbonate,tensor-g6-emulator");
    prop_string(&b, "model", "Tensor G6 emulator (placeholder board)");

    begin(&b, "chosen");
    prop_string(&b, "bootargs", cmdline);
    prop_string(&b, "stdout-path", "/pl011@9000000");
    if (initrd_end) {
        CELLS(&b, "linux,initrd-start", HI(initrd_start), LO(initrd_start));
        CELLS(&b, "linux,initrd-end", HI(initrd_end), LO(initrd_end));
    }
    end(&b);

    begin(&b, "memory@40000000");
    prop_string(&b, "device_type", "memory");
    CELLS(&b, "reg", HI(m->bus.ram_base), LO(m->bus.ram_base), HI(m->bus.ram_size),
          LO(m->bus.ram_size));
    end(&b);

    cpus(&b, m);

    if (m->psci != PSCI_NONE) {
        begin(&b, "psci");
        prop(&b, "compatible", psci_compat, sizeof(psci_compat));
        prop_string(&b, "method", m->psci == PSCI_HVC ? "hvc" : "smc");
        end(&b);
    }

    begin(&b, "timer");
    prop(&b, "compatible", timer_compat, sizeof(timer_compat));
    CELLS(&b, "interrupts", PPI, G6_IRQ_CNTPS - 16, LEVEL_HIGH, PPI, G6_IRQ_CNTP - 16, LEVEL_HIGH,
          PPI, G6_IRQ_CNTV - 16, LEVEL_HIGH, PPI, G6_IRQ_CNTHP - 16, LEVEL_HIGH);
    prop(&b, "always-on", NULL, 0);
    end(&b);

    begin(&b, "interrupt-controller@8000000");
    prop_string(&b, "compatible", "arm,gic-v3");
    CELLS(&b, "#interrupt-cells", 3);
    prop(&b, "interrupt-controller", NULL, 0);
    CELLS(&b, "reg", HI(G6_GICD_BASE), LO(G6_GICD_BASE), 0, GICD_SIZE,
          HI(G6_GICR_BASE), LO(G6_GICR_BASE), HI(redist), LO(redist));
    CELLS(&b, "phandle", PHANDLE_GIC);
    end(&b);

    begin(&b, "clock");
    prop_string(&b, "compatible", "fixed-clock");
    CELLS(&b, "#clock-cells", 0);
    CELLS(&b, "clock-frequency", 24000000);
    CELLS(&b, "phandle", PHANDLE_CLOCK);
    end(&b);

    begin(&b, "pl011@9000000");
    prop(&b, "compatible", uart_compat, sizeof(uart_compat));
    CELLS(&b, "reg", HI(G6_UART_BASE), LO(G6_UART_BASE), 0, UART_SIZE);
    CELLS(&b, "interrupts", SPI, G6_IRQ_UART - 32, LEVEL_HIGH);
    CELLS(&b, "clocks", PHANDLE_CLOCK, PHANDLE_CLOCK);
    prop(&b, "clock-names", clock_names, sizeof(clock_names));
    end(&b);

    end(&b);
    put32(&b, END);

    total = HEADER + RESERVE + b.used + b.strings_used;
    if (b.overflow || total > size)
        return 0;
    memset(buf + HEADER, 0, RESERVE);
    memcpy(b.structure + b.used, b.strings, b.strings_used);
    header[0] = 0xd00dfeed;
    header[1] = (uint32_t)total;
    header[2] = HEADER + RESERVE;
    header[3] = (uint32_t)(HEADER + RESERVE + b.used);
    header[4] = HEADER;
    header[5] = 17;
    header[6] = 16;
    header[7] = 0;                      /* boot core */
    header[8] = (uint32_t)b.strings_used;
    header[9] = (uint32_t)b.used;
    for (unsigned i = 0; i < 10; i++)
        header[i] = htobe32(header[i]);
    memcpy(buf, header, sizeof(header));
    return total;
}
