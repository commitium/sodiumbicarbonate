/*
 * All cores together: PSCI, atomics and locks, interrupts between cores,
 * timers and interrupt routing. The output does not depend on timing.
 */
#include "guest.h"

#define INCREMENTS 20000
#define RING_ROUNDS 50
#define TIMER_SHOTS 10
#define VTIMER_IRQ 27

enum { PSCI_CPU_OFF = 0x84000002, PSCI_CPU_ON = 0xc4000003, PSCI_AFFINITY_INFO = 0xc4000004 };
enum { SGI_RING = 1, SGI_BROADCAST = 2, SPI = 40 };

static unsigned ncpus;
static uint64_t affinity[MAX_CPUS];             /* as in MPIDR */
static volatile unsigned phase, arrived;
static volatile uint64_t by_exclusive, by_atomic, by_cas, by_lock;
static volatile uint32_t lock;
static volatile unsigned ring_hops, broadcasts, spi_seen[MAX_CPUS], timer_shots[MAX_CPUS];
static volatile unsigned bad_interrupts, early_timers;
static volatile uint64_t deadline[MAX_CPUS];
static uint64_t data[16];
static volatile unsigned data_ready;

static int64_t psci(uint64_t function, uint64_t a, uint64_t b, uint64_t c)
{
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = a;
    register uint64_t x2 __asm__("x2") = b;
    register uint64_t x3 __asm__("x3") = c;

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
                     "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                     "x15", "x16", "x17", "memory");
    return (int64_t)x0;
}

static unsigned self(void) { return (unsigned)read_sysreg(tpidr_el1); }

static void result(const char *name, uint64_t v)
{
    print(name);
    print(": ");
    print_hex(v);
    putch('\n');
}

/* ---- interrupts ---- */

static void init_gic(unsigned cpu)
{
    uint64_t frame = GICR + cpu * GICR_STRIDE;

    write_sysreg(s3_0_c12_c12_5, 7);
    write32(frame + 0x14, 0);
    while (read32(frame + 0x14) & 4) {}
    write32(frame + 0x10080, ~0u);              /* group 1 */
    write32(frame + 0x10100, 1u << SGI_RING | 1u << SGI_BROADCAST | 1u << VTIMER_IRQ);
    write_sysreg(s3_0_c4_c6_0, 0xf8);
    write_sysreg(s3_0_c12_c12_7, 1);
}

static void send_sgi(unsigned target, unsigned id)
{
    uint64_t a = affinity[target];

    __asm__ volatile("dsb ish");
    write_sysreg(s3_0_c12_c11_5, 1ull << (a & 15) | (a >> 8 & 0xff) << 16 |
                 (a >> 16 & 0xff) << 32 | (uint64_t)id << 24);
}

static void arm_timer(void)
{
    uint64_t when = read_sysreg(cntvct_el0) + read_sysreg(cntfrq_el0) / 5000;

    deadline[self()] = when;
    write_sysreg(cntv_cval_el0, when);
    write_sysreg(cntv_ctl_el0, 1);
}

void irq_handler(bool fiq)
{
    uint32_t id = (uint32_t)read_sysreg(s3_0_c12_c12_0);
    unsigned me = self();

    if (fiq)
        bad_interrupts++;
    if (id == SGI_RING) {
        if (ring_hops % ncpus != me)
            bad_interrupts++;
        if (++ring_hops < RING_ROUNDS * ncpus)
            send_sgi(ring_hops % ncpus, SGI_RING);
    } else if (id == SGI_BROADCAST) {
        __atomic_fetch_add(&broadcasts, 1, __ATOMIC_SEQ_CST);
    } else if (id == VTIMER_IRQ) {
        if (read_sysreg(cntvct_el0) < deadline[me])
            early_timers++;
        if (++timer_shots[me] < TIMER_SHOTS)
            arm_timer();
        else
            write_sysreg(cntv_ctl_el0, 0);
    } else if (id == SPI) {
        spi_seen[me]++;
    } else {
        bad_interrupts++;
    }
    if (id < 1020)
        write_sysreg(s3_0_c12_c12_1, id);
}

#define mask_irq() __asm__ volatile("msr daifset, #2")
#define unmask_irq() __asm__ volatile("msr daifclr, #2; isb")

/* WFI with interrupts masked, so none can slip in between test and wait. */
#define wait_for_interrupts(condition)          \
    do {                                        \
        mask_irq();                             \
        while (!(condition)) {                  \
            __asm__ volatile("dsb sy; wfi");    \
            unmask_irq();                       \
            mask_irq();                         \
        }                                       \
        unmask_irq();                           \
    } while (0)

/* ---- memory ---- */

static void increment_exclusive(volatile uint64_t *p)
{
    uint64_t v;
    uint32_t failed;

    do {
        __asm__ volatile("ldxr %0, %2; add %0, %0, #1; stxr %w1, %0, %2"
                         : "=&r"(v), "=&r"(failed), "+Q"(*p));
    } while (failed);
}

static void take_lock(void)
{
    uint32_t old;

    do
        __asm__ volatile("swpa %w1, %w0, %2" : "=r"(old) : "r"(1), "Q"(lock));
    while (old);
}

static void increments(void)
{
    for (unsigned i = 0; i < INCREMENTS; i++) {
        uint64_t old = by_cas, seen;

        increment_exclusive(&by_exclusive);
        __asm__ volatile("ldadd %0, xzr, %1" : : "r"(1ull), "Q"(by_atomic));
        for (;;) {
            seen = old;
            __asm__ volatile("casal %0, %1, %2"
                             : "+r"(seen) : "r"(old + 1), "Q"(by_cas) : "memory");
            if (seen == old)
                break;
            old = seen;
        }
        take_lock();
        by_lock++;
        __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    }
}

/* Core 0 publishes data; the others wait for it with WFE. */
static void publish(void)
{
    if (self()) {
        while (!__atomic_load_n(&data_ready, __ATOMIC_ACQUIRE))
            __asm__ volatile("wfe");
        for (unsigned i = 0; i < 16; i++)
            if (data[i] != i * 7 + 1)
                bad_interrupts++;
        return;
    }
    for (unsigned i = 0; i < 16; i++)
        data[i] = i * 7 + 1;
    __atomic_store_n(&data_ready, 1, __ATOMIC_RELEASE);
    __asm__ volatile("dsb ish; sev");
}

static void barrier(void)
{
    unsigned now = phase;

    if (__atomic_add_fetch(&arrived, 1, __ATOMIC_ACQ_REL) == ncpus) {
        arrived = 0;
        __atomic_store_n(&phase, now + 1, __ATOMIC_RELEASE);
    }
    while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) == now)
        __asm__ volatile("yield");
}

/* ---- what every core runs ---- */

static void together(void)
{
    unsigned me = self();

    init_gic(me);
    unmask_irq();
    barrier();
    increments();
    barrier();
    publish();
    barrier();
    if (me == 0)
        send_sgi(0, SGI_RING);
    wait_for_interrupts(ring_hops > (RING_ROUNDS - 1) * ncpus + me);
    barrier();
    for (unsigned i = 0; i < ncpus; i++) {      /* take turns, or they may merge */
        if (i == me)
            write_sysreg(s3_0_c12_c11_5, 1ull << 40 | SGI_BROADCAST << 24); /* all others */
        while (broadcasts < (i + 1) * (ncpus - 1))
            __asm__ volatile("yield");
        barrier();
    }
}

void secondary_main(uint64_t context)
{
    write_sysreg(tpidr_el1, context);
    together();
    arm_timer();
    wait_for_interrupts(timer_shots[self()] == TIMER_SHOTS);
    barrier();
    wait_for_interrupts(spi_seen[self()]);
    psci(PSCI_CPU_OFF, 0, 0, 0);
}

static int64_t start(unsigned cpu)
{
    return psci(PSCI_CPU_ON, affinity[cpu], (uintptr_t)secondary_entry, cpu);
}

int main(void)
{
    uint64_t frame = GICR, typer;

    do {
        typer = read64(frame + 8);
        affinity[ncpus++] = typer >> 32 & 0xffffff;
        frame += GICR_STRIDE;
    } while (!(typer >> 4 & 1) && ncpus < MAX_CPUS);
    result("cores", ncpus);
    result("on, bad target", (uint64_t)psci(PSCI_CPU_ON, 0xabcdef, 0, 0));
    result("on, already on", (uint64_t)start(0));
    result("affinity info, bad", (uint64_t)psci(PSCI_AFFINITY_INFO, 0xabcdef, 0, 0));
    write32(GICD, 0x12);
    for (unsigned i = 1; i < ncpus; i++) {
        if (psci(PSCI_AFFINITY_INFO, affinity[i], 0, 0) != 1)
            print("core should be off\n");
        if (start(i))
            print("core did not start\n");
        while (psci(PSCI_AFFINITY_INFO, affinity[i], 0, 0) == 1) {}
    }
    together();
    result("exclusive", by_exclusive);
    result("atomic", by_atomic);
    result("compare and swap", by_cas);
    result("lock", by_lock);
    result("ring hops", ring_hops);
    result("broadcasts", broadcasts);

    arm_timer();
    wait_for_interrupts(timer_shots[0] == TIMER_SHOTS);
    barrier();
    for (unsigned i = 0; i < ncpus; i++)
        result("timer shots", timer_shots[i]);
    result("early", early_timers);

    /* One shared interrupt, sent to each core in turn. */
    write32(GICD + 0x84, ~0u);
    write32(GICD + 0x104, 1u << (SPI - 32));
    for (unsigned i = ncpus; i-- > 0;) {
        write64(GICD + 0x6000 + 8 * SPI, affinity[i]);
        write32(GICD + 0x204, 1u << (SPI - 32));
        while (!spi_seen[i])
            __asm__ volatile("yield");
    }
    for (unsigned i = 0; i < ncpus; i++)
        result("shared interrupt", spi_seen[i]);
    for (unsigned i = 1; i < ncpus; i++)
        while (psci(PSCI_AFFINITY_INFO, affinity[i], 0, 0) != 1) {}
    result("bad", bad_interrupts);
    print("all cores off\n");
    return 0;
}
