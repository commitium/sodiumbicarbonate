#include "soc/machine.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define QUANTUM 1000            /* instructions per core per turn */
#define TICK_INTERVAL 1000000   /* between looks at the host terminal */
#define ESCAPE 0x01             /* Ctrl-A, then x to quit */

/* Hardware that is there but not modelled: reads as zero, ignores writes. */
static bool stub_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct machine *m = opaque;

    *value = 0;
    if (m->verbose)
        fprintf(stderr, "g6emu: unknown hardware: read%u  0x%08llx\n", size * 8,
                (unsigned long long)(m->board->stub_base + offset));
    return true;
}

static bool stub_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    const struct machine *m = opaque;

    if (m->verbose)
        fprintf(stderr, "g6emu: unknown hardware: write%u 0x%08llx = 0x%llx\n", size * 8,
                (unsigned long long)(m->board->stub_base + offset), (unsigned long long)value);
    return true;
}

bool machine_init(struct machine *m, const struct board *board, unsigned ncpus,
                  uint64_t ram_size, unsigned start_el, const char *disk)
{
    struct device devices[6];
    pthread_mutexattr_t recursive;

    *m = (struct machine){ .board = board, .ncpus = ncpus, .start_el = start_el };
    m->cpus = calloc(ncpus, sizeof(*m->cpus));
    if (!m->cpus || !bus_init(&m->bus, board->ram_base, ram_size))
        return false;
    pthread_mutexattr_init(&recursive);
    pthread_mutexattr_settype(&recursive, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->lock, &recursive);
    for (unsigned i = 0; i < ncpus; i++) {
        pthread_cond_init(&m->cpus[i].wake, NULL);
        pthread_spin_init(&m->cpus[i].flush_lock, PTHREAD_PROCESS_PRIVATE);
        cpu_reset(&m->cpus[i], m, i, 0, start_el);
    }
    gic_init(&m->gic, m, board->nirqs);
    uart_init(&m->uart, board->uart_kind, stdout, &m->gic, board->uart_irq);
    if (!disk_init(&m->disk, disk, &m->bus, &m->gic, board->disk_irq))
        return false;
    devices[0] = gic_dist_device(&m->gic, board->gicd);
    devices[1] = gic_redist_device(&m->gic, board->gicr, ncpus);
    devices[2] = uart_device(&m->uart, board->uart);
    devices[3] = disk_config_device(&m->disk, board->disk);
    devices[4] = disk_window_device(&m->disk, board->disk);
    /* Last, so that it only gets what nothing else claims. */
    devices[5] = (struct device){
        .name = "stub", .base = board->stub_base, .size = board->stub_size, .opaque = m,
        .read = stub_read, .write = stub_write,
    };
    for (unsigned i = 0; i < 6; i++)
        if (!bus_add_device(&m->bus, &devices[i]))
            return false;
    m->psci = start_el == 3 ? PSCI_NONE
            : start_el == 2 || board->firmware_smc ? PSCI_SMC : PSCI_HVC;
    return true;
}

void machine_free(struct machine *m)
{
    disk_free(&m->disk);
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
    uint64_t now = machine_time(cpu->m), vnow = now - virtual_offset(cpu);

    gic_set_level(gic, cpu->index, G6_IRQ_CNTV, timer_fires(cpu->cntv_ctl, cpu->cntv_cval, vnow));
    gic_set_level(gic, cpu->index, G6_IRQ_CNTP, timer_fires(cpu->cntp_ctl, cpu->cntp_cval, now));
    gic_set_level(gic, cpu->index, G6_IRQ_CNTHP,
                  timer_fires(cpu->cnthp_ctl, cpu->cnthp_cval, now));
    gic_set_level(gic, cpu->index, G6_IRQ_CNTPS,
                  timer_fires(cpu->cntps_ctl, cpu->cntps_cval, now));
    if (cpu->pmu.enable || cpu->pmu.overflow) {
        pmu_update(cpu);
        pmu_update_line(cpu);
    }
}

/* The next time one of a core's enabled timers fires, or UINT64_MAX. */
static uint64_t deadline_of(const struct cpu *c)
{
    uint64_t best = UINT64_MAX, now = machine_time(c->m);
    const uint64_t t[][3] = {
        { c->cntv_ctl, c->cntv_cval, virtual_offset(c) },
        { c->cntp_ctl, c->cntp_cval, 0 },
        { c->cnthp_ctl, c->cnthp_cval, 0 },
        { c->cntps_ctl, c->cntps_cval, 0 },
    };

    for (unsigned k = 0; c->online && k < 4; k++) {
        uint64_t at = t[k][1] + t[k][2];

        if ((t[k][0] & 3) == 1 && at > now && at < best)
            best = at;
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
            __atomic_store_n(&m->stop, true, __ATOMIC_SEQ_CST);
        escaped = false;
        out[n++] = buf[i];
    }
    uart_receive(&m->uart, out, n);
    return true;
}

/* Does a core that is not running have something to do? */
static bool must_run(struct cpu *c)
{
    return c->online && (c->powered_down ? gic_wake_request(&c->m->gic, c->index)
                                         : !c->waiting || cpu_irq_pending(c));
}

static void resume(struct cpu *c)
{
    if (c->powered_down) {
        psci_start(c, c->resume_entry, c->resume_context);
        c->online = true;
    }
    c->waiting = false;
}

/* No core has anything to do: let time pass, up to when that may change. */
static bool idle(struct machine *m)
{
    uint64_t deadline = UINT64_MAX;

    for (unsigned i = 0; i < m->ncpus; i++) {
        uint64_t at = deadline_of(&m->cpus[i]);

        if (at < deadline)
            deadline = at;
    }
    fflush(stdout);
    if (m->uart.rx_count > m->uart.rx_fifo && deadline > m->next_tick)
        deadline = m->next_tick;        /* there is input to hand over */
    if (deadline == UINT64_MAX && !m->input) {
        fprintf(stderr, "g6emu: every core is waiting and nothing can wake them\n");
        return false;
    }
    if (m->interactive || deadline == UINT64_MAX) {
        /* Idle in real time, but keep listening for input. */
        uint64_t ns = deadline == UINT64_MAX ? 100000000 : deadline - m->time, slept;
        struct timespec before, after;

        if (ns > 100000000)
            ns = 100000000;
        clock_gettime(CLOCK_MONOTONIC, &before);
        if (ns >= 1000000)
            m->input = m->input && poll_input(m, (int)(ns / 1000000));
        else
            nanosleep(&(struct timespec){ 0, (long)ns }, NULL);
        clock_gettime(CLOCK_MONOTONIC, &after);
        slept = (uint64_t)(after.tv_sec - before.tv_sec) * 1000000000 +
                (uint64_t)after.tv_nsec - (uint64_t)before.tv_nsec;
        m->time += slept < ns ? slept + 1 : ns;
    } else {
        m->time = deadline;             /* nothing to wait for: skip ahead */
    }
    return true;
}

/* Look at the host's terminal from time to time. */
static void tick(struct machine *m)
{
    m->input = m->input && poll_input(m, 0);
    uart_tick(&m->uart);
    __atomic_store_n(&m->next_tick, machine_time(m) + TICK_INTERVAL, __ATOMIC_RELAXED);
}

static enum step_result run_in_turns(struct machine *m)
{
    while (!m->stop && (!m->limit || m->time < m->limit)) {
        unsigned longest = 0;
        bool busy = false;

        for (unsigned i = 0; i < m->ncpus; i++) {
            struct cpu *c = &m->cpus[i];
            enum step_result res;
            unsigned n;

            if (!must_run(c))
                continue;
            resume(c);
            busy = true;
            res = cpu_run(c, QUANTUM, &n);
            if (res != STEP_OK)
                return res;
            if (n > longest)
                longest = n;
        }
        if (busy)
            m->time += longest;
        else if (!idle(m))
            return STEP_FATAL;
        for (unsigned i = 0; i < m->ncpus; i++)
            machine_update_timers(&m->cpus[i]);
        if (m->time >= m->next_tick)
            tick(m);
    }
    return STEP_OK;
}

/*
 * ---- One thread for each core ----
 *
 * Time is how far the core that has run the most got. One that falls behind by more
 * than LAG is taken along, so that time does not stand still when the first one sleeps.
 */

#define LAG 100000

static void advance(struct cpu *c, unsigned n)
{
    struct machine *m = c->m;
    uint64_t now = machine_time(m);

    if (c->clock + LAG < now)
        c->clock = now - LAG;
    c->clock += n;
    while (c->clock > now &&
           !__atomic_compare_exchange_n(&m->time, &now, c->clock, true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        ;
}

static void stop(struct machine *m, enum step_result res)
{
    machine_lock(m);
    if (m->result == STEP_OK)
        m->result = res;
    __atomic_store_n(&m->stop, true, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < m->ncpus; i++)
        machine_wake(&m->cpus[i]);
    machine_unlock(m);
}

/* Bring the timers of sleeping cores up to date, which may wake them. */
static void check_sleepers(struct machine *m)
{
    uint64_t next = UINT64_MAX;

    machine_lock(m);
    for (unsigned i = 0; i < m->ncpus; i++) {
        struct cpu *c = &m->cpus[i];
        uint64_t at;

        if (!c->asleep)
            continue;
        machine_update_timers(c);
        at = deadline_of(c);
        if (at < next)
            next = at;
        if (must_run(c))
            machine_wake(c);
    }
    __atomic_store_n(&m->next_wake, next, __ATOMIC_SEQ_CST);
    machine_unlock(m);
}

static bool all_idle(struct machine *m)
{
    if (m->sleeping < m->ncpus)
        return false;
    for (unsigned i = 0; i < m->ncpus; i++)
        if (must_run(&m->cpus[i]))
            return false;               /* it only has not noticed yet */
    return true;
}

/* Wait until there is something to do, or the machine stops. */
static void sleep_until_needed(struct cpu *c)
{
    struct machine *m = c->m;

    /* Often it does not take long. */
    for (unsigned i = 0; i < 1000 && c->online && !c->powered_down; i++) {
        if (__atomic_load_n(&c->lines, __ATOMIC_RELAXED) && cpu_irq_pending(c)) {
            resume(c);
            return;
        }
        __builtin_ia32_pause();
    }
    machine_lock(m);
    __atomic_store_n(&c->asleep, true, __ATOMIC_SEQ_CST);
    m->sleeping++;
    check_sleepers(m);
    while (!m->stop && !must_run(c)) {
        if (!all_idle(m)) {
            pthread_cond_wait(&c->wake, &m->lock);
            continue;
        }
        if (m->limit && m->time >= m->limit)
            stop(m, STEP_OK);
        else if (!idle(m))
            stop(m, STEP_FATAL);
        check_sleepers(m);
        if (m->time >= m->next_tick)
            tick(m);
        if (m->stop)
            stop(m, STEP_OK);           /* from the terminal: tell the others */
    }
    m->sleeping--;
    __atomic_store_n(&c->asleep, false, __ATOMIC_SEQ_CST);
    if (!m->stop) {
        resume(c);
        if (c->clock < m->time)
            c->clock = m->time;
    }
    machine_unlock(m);
}

static void *run_core(void *opaque)
{
    struct cpu *c = opaque;
    struct machine *m = c->m;

    while (!__atomic_load_n(&m->stop, __ATOMIC_RELAXED)) {
        enum step_result res;
        unsigned n;
        uint64_t now;

        if (!c->online || c->waiting) {
            sleep_until_needed(c);
            continue;
        }
        res = cpu_run(c, QUANTUM, &n);
        if (res != STEP_OK) {
            stop(m, res);
            break;
        }
        advance(c, n);
        machine_update_timers(c);
        now = machine_time(m);
        if (now >= __atomic_load_n(&m->next_wake, __ATOMIC_RELAXED))
            check_sleepers(m);
        if (now >= __atomic_load_n(&m->next_tick, __ATOMIC_RELAXED) && !pthread_mutex_trylock(&m->lock)) {
            tick(m);
            if (m->stop)
                stop(m, STEP_OK);
            pthread_mutex_unlock(&m->lock);
        }
        if (m->limit && now >= m->limit)
            stop(m, STEP_OK);
    }
    /* Whoever waits for this core's TLB must not do so for ever. */
    __atomic_store_n(&c->asleep, true, __ATOMIC_SEQ_CST);
    return NULL;
}

static enum step_result run_threads(struct machine *m)
{
    pthread_t threads[G6_NCORES];

    m->next_wake = UINT64_MAX;
    for (unsigned i = 0; i < m->ncpus; i++)
        if (pthread_create(&threads[i], NULL, run_core, &m->cpus[i])) {
            fprintf(stderr, "g6emu: cannot start a thread\n");
            exit(1);
        }
    for (unsigned i = 0; i < m->ncpus; i++)
        pthread_join(threads[i], NULL);
    return m->result;
}

enum step_result machine_run(struct machine *m, uint64_t limit)
{
    m->limit = limit;
    m->input = true;
    return m->threaded ? run_threads(m) : run_in_turns(m);
}
