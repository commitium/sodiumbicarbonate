#include "fdt.h"

#include <endian.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BEGIN_NODE = 1, END_NODE = 2, PROP = 3, END = 9 };
enum { PHANDLE_GIC = 1, PHANDLE_CLOCK = 2 };
enum { HEADER = 40, RESERVE = 16, MAGIC = 0xd00dfeed };
enum { SPI = 0, PPI = 1, LEVEL_HIGH = 4 };

struct builder {
    uint8_t *structure;
    size_t used, size;
    char *strings;
    size_t strings_used, strings_size;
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
    if (off + len > b->strings_size) {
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
    uint32_t be[PCI_SLOTS * 11];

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

/* The bus of the virtio devices. The GIC's node decides how to write addresses and interrupts there. */
static void pci(struct builder *b, const struct machine *m, unsigned gic_address_cells,
                unsigned gic_interrupt_cells)
{
    uint64_t base = m->board->pci, window = base + PCI_CONFIG_SIZE;
    uint32_t map[PCI_SLOTS * 11] = { 0 };
    unsigned n = 0;
    char name[32];

    if (!m->pci.ndevices)
        return;
    for (unsigned slot = 0; slot < m->pci.ndevices; slot++) {
        map[n] = slot << 11;
        map[n + 3] = 1;                 /* INTA */
        map[n + 4] = PHANDLE_GIC;
        n += 5 + gic_address_cells;
        map[n] = SPI;
        map[n + 1] = m->board->pci_irq - 32 + slot;
        map[n + 2] = LEVEL_HIGH;
        n += gic_interrupt_cells;
    }
    snprintf(name, sizeof(name), "pcie@%llx", (unsigned long long)base);
    begin(b, name);
    prop_string(b, "compatible", "pci-host-ecam-generic");
    prop_string(b, "device_type", "pci");
    CELLS(b, "reg", HI(base), LO(base), 0, PCI_CONFIG_SIZE);
    CELLS(b, "bus-range", 0, 0);
    CELLS(b, "linux,pci-domain", 9);
    CELLS(b, "#address-cells", 3);
    CELLS(b, "#size-cells", 2);
    CELLS(b, "ranges", 0x02000000, 0, LO(window), HI(window), LO(window), 0, PCI_WINDOW_SIZE);
    CELLS(b, "#interrupt-cells", 1);
    CELLS(b, "interrupt-map-mask", 0xf800, 0, 0, 7);
    prop_cells(b, "interrupt-map", map, n);
    prop(b, "dma-coherent", NULL, 0);
    end(b);
}

/* Put the header, structure and strings in place; the structure is already there. */
static size_t finish(struct builder *b, uint8_t *buf, size_t size)
{
    uint32_t header[10];
    size_t total = HEADER + RESERVE + b->used + b->strings_used;

    if (b->overflow || total > size)
        return 0;
    memset(buf + HEADER, 0, RESERVE);
    memcpy(b->structure + b->used, b->strings, b->strings_used);
    header[0] = MAGIC;
    header[1] = (uint32_t)total;
    header[2] = HEADER + RESERVE;
    header[3] = (uint32_t)(HEADER + RESERVE + b->used);
    header[4] = HEADER;
    header[5] = 17;
    header[6] = 16;
    header[7] = 0;                      /* boot core */
    header[8] = (uint32_t)b->strings_used;
    header[9] = (uint32_t)b->used;
    for (unsigned i = 0; i < 10; i++)
        header[i] = htobe32(header[i]);
    memcpy(buf, header, sizeof(header));
    return total;
}

static void initrd_props(struct builder *b, uint64_t start, uint64_t end)
{
    if (!end)
        return;
    CELLS(b, "linux,initrd-start", HI(start), LO(start));
    CELLS(b, "linux,initrd-end", HI(end), LO(end));
}

size_t fdt_build(const struct machine *m, uint8_t *buf, size_t size, const char *cmdline,
                 uint64_t initrd_start, uint64_t initrd_end)
{
    static const char timer_compat[] = "arm,armv8-timer";
    static const char uart_compat[] = "arm,pl011\0arm,primecell";
    static const char clock_names[] = "uartclk\0apb_pclk";
    static const char psci_compat[] = "arm,psci-1.0\0arm,psci-0.2";
    char strings[1024];
    struct builder b = { .structure = buf + HEADER + RESERVE,
                         .size = size > 2048 ? size - 2048 : 0,
                         .strings = strings, .strings_size = sizeof(strings) };
    uint64_t redist = (uint64_t)GICR_STRIDE * m->ncpus;

    begin(&b, "");
    CELLS(&b, "#address-cells", 2);
    CELLS(&b, "#size-cells", 2);
    CELLS(&b, "interrupt-parent", PHANDLE_GIC);
    prop_string(&b, "compatible", "sodiumbicarbonate,tensor-g6-emulator");
    prop_string(&b, "model", "Tensor G6 emulator (virt board)");

    begin(&b, "chosen");
    prop_string(&b, "bootargs", cmdline);
    prop_string(&b, "stdout-path", "/pl011@9000000");
    initrd_props(&b, initrd_start, initrd_end);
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

    begin(&b, "pmu");
    prop_string(&b, "compatible", "arm,armv8-pmuv3");
    CELLS(&b, "interrupts", PPI, G6_IRQ_PMU - 16, LEVEL_HIGH);
    end(&b);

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
    CELLS(&b, "reg", HI(m->board->gicd), LO(m->board->gicd), 0, GICD_SIZE,
          HI(m->board->gicr), LO(m->board->gicr), HI(redist), LO(redist));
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
    CELLS(&b, "reg", HI(m->board->uart), LO(m->board->uart), 0, UART_SIZE);
    CELLS(&b, "interrupts", SPI, m->board->uart_irq - 32, LEVEL_HIGH);
    CELLS(&b, "clocks", PHANDLE_CLOCK, PHANDLE_CLOCK);
    prop(&b, "clock-names", clock_names, sizeof(clock_names));
    end(&b);

    pci(&b, m, 0, 3);

    end(&b);
    put32(&b, END);

    return finish(&b, buf, size);
}

/* The node that a patched tree is in. */
enum where { ELSEWHERE, MEMORY, CHOSEN, CONSOLE, STORAGE };

static enum where identify(const char *name)
{
    return !strncmp(name, "memory@", 7) ? MEMORY
         : !strcmp(name, "chosen") ? CHOSEN
         : !strcmp(name, "uart@3bdd6000") ? CONSOLE
         : !strcmp(name, "ufs@3c2d0000") ? STORAGE : ELSEWHERE;
}

/* Is this a property that the patched tree must not have? */
static bool dropped(enum where w, const char *name, bool new_cmdline)
{
    /*
     * Nothing models the firmware that controls clocks, resets, power and pins,
     * so the console has to do without them, using the generic driver.
     */
    static const char *const console[] = {
        "compatible", "clocks", "clock-names", "resets", "reset-names", "pinctrl-0",
        "pinctrl-1", "pinctrl-names", "power-domains",
    };

    if (w == MEMORY)
        return !strcmp(name, "reg");
    if (w == CHOSEN)
        return !strncmp(name, "linux,initrd", 12) || (new_cmdline && !strcmp(name, "bootargs"));
    if (w == CONSOLE)
        for (size_t i = 0; i < sizeof(console) / sizeof(console[0]); i++)
            if (!strcmp(name, console[i]))
                return true;
    return false;
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, 4);
    return be32toh(v);
}

size_t fdt_patch(const struct machine *m, const uint8_t *in, size_t len, uint8_t *buf,
                 size_t size, const char *cmdline, uint64_t initrd_start, uint64_t initrd_end)
{
    struct builder b = { .structure = buf + HEADER + RESERVE };
    uint32_t structure, strings, nstrings, nstructure;
    const uint8_t *p, *stop;
    enum where w = ELSEWHERE;
    unsigned depth = 0;
    size_t total = 0;

    if (len < HEADER || get32(in) != MAGIC)
        return 0;
    structure = get32(in + 8);
    strings = get32(in + 12);
    nstrings = get32(in + 32);
    nstructure = get32(in + 36);
    if (structure > len || nstructure > len - structure || strings > len ||
        nstrings > len - strings || !nstrings || in[strings + nstrings - 1])
        return 0;
    b.strings_size = nstrings + 512;
    if (size < HEADER + RESERVE + b.strings_size || !(b.strings = malloc(b.strings_size)))
        return 0;
    b.size = size - HEADER - RESERVE - b.strings_size;
    memcpy(b.strings, in + strings, nstrings);
    b.strings_used = nstrings;

    p = in + structure;
    stop = p + nstructure;
    while (stop - p >= 4) {
        uint32_t token = get32(p);

        p += 4;
        if (token == BEGIN_NODE) {
            const char *name = (const char *)p;
            size_t n = strnlen(name, (size_t)(stop - p));

            if (n == (size_t)(stop - p))
                goto out;
            begin(&b, name);
            p += (n + 4) & ~(size_t)3;
            w = ++depth == 2 ? identify(name) : ELSEWHERE;
            if (w == CONSOLE && m->extras.storage)
                w = ELSEWHERE;          /* everything the console needs is there */
            if (w == MEMORY) {
                uint64_t low = m->bus.gap ? m->bus.gap : m->bus.ram_size, high = m->bus.ram_base + m->bus.gap_end;
                uint64_t rest = m->bus.ram_size - low, top = TRUSTY_BASE - m->bus.ram_base;

                if (m->extras.storage && low > top)
                    low = top;          /* what follows is the secure world's */
                uint32_t cells[8] = { HI(m->bus.ram_base), LO(m->bus.ram_base), HI(low), LO(low),
                                      HI(high), LO(high), HI(rest), LO(rest) };

                prop_cells(&b, "reg", cells, m->bus.gap ? 8 : 4);
            } else if (w == CHOSEN) {
                if (cmdline)
                    prop_string(&b, "bootargs", cmdline);
                initrd_props(&b, initrd_start, initrd_end);
            } else if (w == CONSOLE) {
                prop_string(&b, "compatible", "snps,dw-apb-uart");
                CELLS(&b, "clock-frequency", 200000000);
            } else if (w == STORAGE) {
                /* The bootloader has this from the factory: registers of the PHY and values. */
                CELLS(&b, "phy-cal-data", 0);
            }
        } else if (token == END_NODE) {
            if (depth == 1)
                pci(&b, m, 2, 4);
            end(&b);
            w = ELSEWHERE;
            depth--;
        } else if (token == PROP && stop - p >= 8) {
            uint32_t n = get32(p), name = get32(p + 4);

            p += 8;
            if (n > (size_t)(stop - p) || name >= nstrings)
                goto out;
            if (w == CHOSEN && !cmdline && !strcmp(b.strings + name, "bootargs") && n &&
                n < 2048 && !p[n - 1]) {
                /* The generic driver has no ports unless told so. */
                char args[2048 + 32];

                snprintf(args, sizeof(args), "%s 8250.nr_uarts=1", (const char *)p);
                prop_string(&b, "bootargs", args);
            } else if (!dropped(w, b.strings + name, cmdline != NULL)) {
                put32(&b, PROP);
                put32(&b, n);
                put32(&b, name);
                put(&b, p, n);
            }
            p += ((size_t)n + 3) & ~(size_t)3;
        } else if (token == END) {
            put32(&b, END);
            total = finish(&b, buf, size);
            break;
        } else if (token != 4) {        /* 4: nothing */
            goto out;
        }
    }
out:
    free(b.strings);
    return total;
}
