/* The whole machine: cores, bus, interrupt controller and time. */
#ifndef G6_MACHINE_H
#define G6_MACHINE_H

#include "cpu/cpu.h"
#include "mem/bus.h"
#include "soc/console.h"
#include "soc/disk.h"
#include "soc/display.h"
#include "soc/gic.h"
#include "soc/input.h"
#include "soc/net.h"
#include "soc/phone.h"
#include "soc/tensor_g6.h"
#include "soc/uart.h"
#include "soc/vnc.h"

/* The Armv8.6+ generic timer runs at 1 GHz: here, one tick per instruction. */
#define CNTFRQ 1000000000ull

/* How firmware calls are made; see psci.c. */
enum psci_conduit { PSCI_NONE, PSCI_HVC, PSCI_SMC };

/* Devices that phones do not have. */
struct extras {
    const char *disk;           /* a disk image, or NULL */
    const char *log;            /* serial ports for Android, and where to write its log, or NULL */
    unsigned width, height;     /* of the display; 0 for none */
    unsigned vnc_port;          /* where to show it; 0 for nowhere */
    bool net;                   /* a network card */
    const char *picture;        /* a file for a copy of the screen, or NULL */
    const char *storage;        /* be a whole phone, with this image of its storage; or NULL */
};

struct machine {
    const struct board *board;
    struct bus bus;
    struct gic gic;
    struct uart uart;
    struct extras extras;
    struct pci pci;
    struct disk disk;
    struct console console;
    struct display display;
    struct input touch, keyboard;
    struct vnc vnc;
    struct net net;
    struct phone phone;         /* if extras.storage */
    uint64_t picture_changes, picture_time;     /* when it was last written */
    struct cpu *cpus;
    unsigned ncpus;
    uint64_t time;          /* counter value */
    unsigned start_el;      /* highest implemented exception level */
    enum psci_conduit psci;
    bool semihosting;
    bool interactive;       /* read the host terminal, sleep when idle */
    bool verbose;
    unsigned max_vl;            /* bytes in the longest SVE vector outside streaming mode */
    bool interpret;             /* do not translate code */
    bool stop;
    int exit_code;

    /*
     * With one host thread for each core, the lock is for the interrupt controller,
     * the devices, firmware calls and whatever is said to need it below.
     */
    bool threaded;
    pthread_mutex_t lock;
    unsigned sleeping;          /* cores whose threads wait; with the lock */
    uint64_t next_wake;         /* when a timer of one of those fires, at the earliest */
    uint64_t next_tick;
    uint64_t alarm;             /* when a device wants a tick, at the latest; UINT64_MAX for never */
    uint64_t limit;
    bool input;                 /* there may be more from the host's terminal */
    enum step_result result;
};

static inline uint64_t machine_time(const struct machine *m)
{
    return __atomic_load_n(&m->time, __ATOMIC_RELAXED);
}

/* The lock may be taken more than once. */
static inline void machine_lock(struct machine *m)
{
    if (m->threaded)
        pthread_mutex_lock(&m->lock);
}

static inline void machine_unlock(struct machine *m)
{
    if (m->threaded)
        pthread_mutex_unlock(&m->lock);
}

/* Make a core's thread look whether it has to go on. Needs the lock. */
static inline void machine_wake(struct cpu *cpu)
{
    if (cpu->asleep)
        pthread_cond_signal(&cpu->wake);
}

/*
 * start_el also decides which exception levels exist: 1, 2 or 3. extras may be NULL.
 */
bool machine_init(struct machine *m, const struct board *board, unsigned ncpus,
                  uint64_t ram_size, unsigned start_el, const struct extras *extras);
void machine_free(struct machine *m);
/*
 * Run until exit, a fatal error or the per-core instruction limit (0: none). The cores
 * take turns, in the same way each time, or have a thread each if m->threaded.
 */
enum step_result machine_run(struct machine *m, uint64_t limit);

/* For devices: have tick() called at this time. With the lock. */
void machine_alarm(struct machine *m, uint64_t at);

/* Recompute one core's timer interrupt lines. */
void machine_update_timers(struct cpu *cpu);

/* Handle a firmware call; the result goes to x0. */
enum step_result psci_call(struct cpu *cpu);

/*
 * Take a core's power away until an interrupt, after which it starts at entry. False if there
 * is one already.
 */
bool psci_power_down(struct cpu *cpu, uint64_t entry, uint64_t context);

/* Power a core up at entry, with context in x0. */
void psci_start(struct cpu *cpu, uint64_t entry, uint64_t context);

#endif
