#include "soc/machine.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define QUANTUM 1000            /* instructions per core per turn */
#define TICK_INTERVAL 1000000   /* between looks at the host terminal */
#define ESCAPE 0x01             /* Ctrl-A, then x to quit */

bool machine_init(struct machine *m, unsigned ncpus, uint64_t ram_size, unsigned start_el)
{
    struct device devices[3];

    *m = (struct machine){ .ncpus = ncpus, .start_el = start_el };
    m->cpus = calloc(ncpus, sizeof(*m->cpus));
    if (!m->cpus || !bus_init(&m->bus, G6_RAM_BASE, ram_size))
        return false;
    for (unsigned i = 0; i < ncpus; i++)
        cpu_reset(&m->cpus[i], m, i, 0, start_el);
    gic_init(&m->gic, m);
    uart_init(&m->uart, stdout, &m->gic, G6_IRQ_UART);
    devices[0] = gic_dist_device(&m->gic, G6_GICD_BASE);
    devices[1] = gic_redist_device(&m->gic, G6_GICR_BASE, ncpus);
    devices[2] = uart_device(&m->uart, G6_UART_BASE);
    for (unsigned i = 0; i < 3; i++)
        if (!bus_add_device(&m->bus, &devices[i]))
            return false;
    m->psci = start_el == 1 ? PSCI_HVC : start_el == 2 ? PSCI_SMC : PSCI_NONE;
    return true;
}

void machine_free(struct machine *m)
{
    bus_free(&m->bus);
    free(m->cpus);
}

static bool timer_fires(uint64_t ctl, uint64_t cval, uint64_t now)
{
    return (ctl & 3) == 1 && now >= cval;
}

static uint64_t virtual_offset(const struct cpu *cpu)
{
    return cpu->m->start_el >= 2 ? cpu->cntvoff : 0;
}

void machine_update_timers(struct cpu *cpu)
{
    struct gic *gic = &cpu->m->gic;
    uint64_t now = cpu->m->time, vnow = now - virtual_offset(cpu);

    gic_set_level(gic, cpu->index, G6_IRQ_CNTV, timer_fires(cpu->cntv_ctl, cpu->cntv_cval, vnow));
    gic_set_level(gic, cpu->index, G6_IRQ_CNTP, timer_fires(cpu->cntp_ctl, cpu->cntp_cval, now));
    gic_set_level(gic, cpu->index, G6_IRQ_CNTHP,
                  timer_fires(cpu->cnthp_ctl, cpu->cnthp_cval, now));
    gic_set_level(gic, cpu->index, G6_IRQ_CNTPS,
                  timer_fires(cpu->cntps_ctl, cpu->cntps_cval, now));
}

/* The next time any enabled timer fires, or UINT64_MAX. */
static uint64_t next_deadline(const struct machine *m)
{
    uint64_t best = UINT64_MAX;

    for (unsigned i = 0; i < m->ncpus; i++) {
        const struct cpu *c = &m->cpus[i];
        const uint64_t t[][3] = {
            { c->cntv_ctl, c->cntv_cval, virtual_offset(c) },
            { c->cntp_ctl, c->cntp_cval, 0 },
            { c->cnthp_ctl, c->cnthp_cval, 0 },
            { c->cntps_ctl, c->cntps_cval, 0 },
        };

        if (!c->online)
            continue;
        for (unsigned k = 0; k < 4; k++) {
            uint64_t at = t[k][1] + t[k][2];

            if ((t[k][0] & 3) == 1 && at > m->time && at < best)
                best = at;
        }
    }
    return best;
}

/* Move host input to the UART, waiting up to timeout_ms. False once it has ended. */
static bool poll_input(struct machine *m, int timeout_ms)
{
    static bool escaped;
    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    uint8_t buf[256], out[256];
    unsigned n = 0;
    ssize_t len;

    if (m->uart.rx_count > sizeof(m->uart.rx) - sizeof(buf))
        return true;
    if (poll(&p, 1, timeout_ms) <= 0)
        return true;
    len = read(STDIN_FILENO, buf, sizeof(buf));
    if (len <= 0)
        return false;
    for (ssize_t i = 0; i < len; i++) {
        if (m->interactive && !escaped && buf[i] == ESCAPE) {
            escaped = true;
            continue;
        }
        if (escaped && buf[i] == 'x')
            m->stop = true;
        escaped = false;
        out[n++] = buf[i];
    }
    uart_receive(&m->uart, out, n);
    return true;
}

enum step_result machine_run(struct machine *m, uint64_t limit)
{
    uint64_t next_tick = 0;
    bool input = true;

    while (!m->stop && (!limit || m->time < limit)) {
        unsigned longest = 0;
        bool busy = false;

        for (unsigned i = 0; i < m->ncpus; i++) {
            struct cpu *c = &m->cpus[i];
            enum step_result res;
            unsigned n;

            if (!c->online)
                continue;
            if (c->waiting && !cpu_irq_pending(c))
                continue;
            c->waiting = false;
            busy = true;
            res = cpu_run(c, QUANTUM, &n);
            if (res != STEP_OK)
                return res;
            if (n > longest)
                longest = n;
        }
        if (busy) {
            m->time += longest;
        } else {
            uint64_t deadline = next_deadline(m);

            fflush(stdout);
            if (m->uart.rx_count > m->uart.rx_fifo && deadline > next_tick)
                deadline = next_tick;       /* there is input to hand over */
            if (deadline == UINT64_MAX && !input) {
                fprintf(stderr, "g6emu: every core is waiting and nothing can wake them\n");
                return STEP_FATAL;
            }
            if (m->interactive || deadline == UINT64_MAX) {
                /* Idle in real time, but keep listening for input. */
                uint64_t ns = deadline == UINT64_MAX ? 100000000 : deadline - m->time;
                struct timespec before, after;

                if (ns > 100000000)
                    ns = 100000000;
                clock_gettime(CLOCK_MONOTONIC, &before);
                if (ns >= 1000000)
                    input = input && poll_input(m, (int)(ns / 1000000));
                else
                    nanosleep(&(struct timespec){ 0, (long)ns }, NULL);
                clock_gettime(CLOCK_MONOTONIC, &after);
                uint64_t slept = (uint64_t)(after.tv_sec - before.tv_sec) * 1000000000 +
                                 (uint64_t)after.tv_nsec - (uint64_t)before.tv_nsec;
                m->time += slept < ns ? slept + 1 : ns;
            } else {
                m->time = deadline;     /* nothing to wait for: skip ahead */
            }
        }
        for (unsigned i = 0; i < m->ncpus; i++)
            machine_update_timers(&m->cpus[i]);
        if (m->time >= next_tick) {
            input = input && poll_input(m, 0);
            uart_tick(&m->uart);
            next_tick = m->time + TICK_INTERVAL;
        }
    }
    return STEP_OK;
}
