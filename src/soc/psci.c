/* Firmware calls (PSCI, SMCCC and random numbers), answered by the emulator itself. */
#include <sched.h>
#include <stdio.h>
#include <sys/random.h>

#include "soc/machine.h"

#define PSCI_SUCCESS 0
#define PSCI_NOT_SUPPORTED (-1)
#define PSCI_INVALID_PARAMETERS (-2)
#define PSCI_ALREADY_ON (-4)

enum {
    SMCCC_VERSION = 0x80000000, PSCI_VERSION = 0x84000000, CPU_SUSPEND_32 = 0x84000001,
    CPU_OFF = 0x84000002, CPU_ON_32 = 0x84000003, AFFINITY_INFO_32 = 0x84000004,
    MIGRATE_INFO_TYPE = 0x84000006, SYSTEM_OFF = 0x84000008, SYSTEM_RESET = 0x84000009,
    PSCI_FEATURES = 0x8400000a, SET_SUSPEND_MODE = 0x8400000f, SME_SYNC = 0x81000010,
    TRNG_VERSION = 0x84000050, TRNG_FEATURES = 0x84000051, TRNG_GET_UUID = 0x84000052,
    TRNG_RND_32 = 0x84000053,
};
#define CALL_64 0x40000000u     /* set in the 64-bit variants of a function ID */

/* Power a core up: everything in it is lost. */
void psci_start(struct cpu *cpu, uint64_t entry, uint64_t context)
{
    cpu_reset(cpu, cpu->m, cpu->index, entry, cpu->m->start_el);
    gic_cpu_reset(&cpu->m->gic, cpu->index);
    cpu->x[0] = context;
    trusty_power_up(cpu);
}

static struct cpu *find_cpu(struct machine *m, uint64_t affinity)
{
    for (unsigned i = 0; i < m->ncpus; i++)
        if ((m->cpus[i].mpidr & 0xff00ffffffull) == affinity)
            return &m->cpus[i];
    return NULL;
}

static int64_t cpu_on(struct machine *m, uint64_t affinity, uint64_t entry, uint64_t context)
{
    struct cpu *target = find_cpu(m, affinity);

    if (!target)
        return PSCI_INVALID_PARAMETERS;
    if (target->online)
        return PSCI_ALREADY_ON;
    while (m->threaded && !target->asleep) {        /* it has only just been turned off */
        machine_unlock(m);
        sched_yield();
        machine_lock(m);
    }
    psci_start(target, entry, context);
    target->online = true;
    machine_wake(target);
    return PSCI_SUCCESS;
}

bool psci_power_down(struct cpu *cpu, uint64_t entry, uint64_t context)
{
    if (gic_wake_request(&cpu->m->gic, cpu->index))
        return false;
    cpu->waiting = cpu->powered_down = true;
    cpu->resume_entry = entry;
    cpu->resume_context = context;
    /* The core's timers stop as well. */
    cpu->cntv_ctl = cpu->cntp_ctl = cpu->cnthp_ctl = cpu->cntps_ctl = 0;
    return true;
}

/*
 * The power state is in the "extended" format on the Pixel, where bit 30 asks
 * for power-down, and in the original one elsewhere, where bit 16 does.
 */
static int64_t cpu_suspend(struct cpu *cpu, uint64_t state, uint64_t entry, uint64_t context)
{
    bool down = state >> (cpu->m->board->firmware_smc ? 30 : 16) & 1;

    if (down)
        psci_power_down(cpu, entry, context);
    else
        cpu->waiting = !cpu_irq_pending(cpu);
    return PSCI_SUCCESS;
}

/*
 * Up to three registers full of random bits (Arm DEN0098), the first ones in x3.
 * Without this Linux has no source of them, as time is the same in every run.
 */
static int64_t random_bits(struct cpu *cpu, bool wide)
{
    unsigned width = wide ? 64 : 32;
    uint64_t wanted = cpu->x[1], v[3];

    if (!wide)
        wanted &= 0xffffffff;
    if (!wanted || wanted > 3 * width)
        return -2;                      /* invalid parameters */
    if (getrandom(v, sizeof(v), 0) != sizeof(v))
        return -3;                      /* no entropy */
    for (unsigned i = 0; i < 3; i++) {
        unsigned n = wanted < width ? (unsigned)wanted : width;

        cpu->x[3 - i] = n == 64 ? v[i] : v[i] & ((1ull << n) - 1);
        wanted -= n;
    }
    return 0;
}

static enum step_result firmware_call(struct cpu *cpu)
{
    struct machine *m = cpu->m;
    uint32_t function = (uint32_t)cpu->x[0];
    int64_t result = PSCI_NOT_SUPPORTED;

    cpu->pc += 4;
    if (m->extras.storage && trusty_call(cpu))
        return STEP_OK;
    switch (function) {
    case PSCI_VERSION: case SMCCC_VERSION:
        result = 0x10001;               /* 1.1 */
        break;
    case CPU_ON_32: case CPU_ON_32 | CALL_64:
        result = cpu_on(m, cpu->x[1], cpu->x[2], cpu->x[3]);
        break;
    case CPU_OFF:
        if (m->extras.storage && trusty_power_down(cpu, false))
            return STEP_OK;
        cpu->online = false;
        cpu->yield = true;
        return STEP_OK;
    case CPU_SUSPEND_32: case CPU_SUSPEND_32 | CALL_64:
        if (m->extras.storage && (cpu->x[1] >> 30 & 1) && trusty_power_down(cpu, true))
            return STEP_OK;
        result = cpu_suspend(cpu, cpu->x[1], cpu->x[2], cpu->x[3]);
        break;
    case AFFINITY_INFO_32: case AFFINITY_INFO_32 | CALL_64: {
        const struct cpu *target = find_cpu(m, cpu->x[1]);

        result = !target ? PSCI_INVALID_PARAMETERS : !target->online;
        break;
    }
    case SET_SUSPEND_MODE:
        /*
         * Who decides when a whole cluster sleeps: this, or the last core to go to sleep.
         * Clusters have no power of their own here, so there is nothing to do.
         */
        if (m->board->firmware_smc)
            result = (uint32_t)cpu->x[1] <= 1 ? PSCI_SUCCESS : PSCI_INVALID_PARAMETERS;
        break;
    case MIGRATE_INFO_TYPE:
        result = 2;                     /* no trusted OS that needs migrating */
        break;
    case SME_SYNC:
        /*
         * The workaround for C1-Pro erratum 4193714 waits for SME accesses that TLB
         * maintenance missed. That does not happen here, but Android's hypervisor
         * does not start without this call.
         */
        if (m->board->firmware_smc)
            result = PSCI_SUCCESS;
        break;
    case TRNG_VERSION:
        result = 0x10000;               /* 1.0 */
        break;
    case TRNG_FEATURES:
        switch ((uint32_t)cpu->x[1]) {
        case TRNG_VERSION: case TRNG_FEATURES: case TRNG_GET_UUID: case TRNG_RND_32:
        case TRNG_RND_32 | CALL_64:
            result = 0;
        }
        break;
    case TRNG_GET_UUID:                 /* made up */
        cpu->x[1] = 0x4cc24a8f;
        cpu->x[2] = 0x92b5e0d1;
        cpu->x[3] = 0x6c1f3e77;
        result = 0x36cd1e02;
        break;
    case TRNG_RND_32: case TRNG_RND_32 | CALL_64:
        result = random_bits(cpu, function & CALL_64);
        break;
    case SYSTEM_OFF: case SYSTEM_RESET:
        if (m->verbose)
            fprintf(stderr, "g6emu: guest asked for power %s\n",
                    function == SYSTEM_OFF ? "off" : "reset");
        m->exit_code = 0;
        return STEP_EXIT;
    case PSCI_FEATURES:
        switch ((uint32_t)cpu->x[1]) {
        case CPU_SUSPEND_32: case CPU_SUSPEND_32 | CALL_64:
            result = m->board->firmware_smc ? 3 : 0;    /* extended power states; SET_SUSPEND_MODE */
            break;
        case SET_SUSPEND_MODE:
            if (m->board->firmware_smc)
                result = PSCI_SUCCESS;
            break;
        case PSCI_VERSION: case CPU_ON_32: case CPU_ON_32 | CALL_64: case CPU_OFF:
        case AFFINITY_INFO_32:
        case AFFINITY_INFO_32 | CALL_64: case SYSTEM_OFF: case SYSTEM_RESET:
        case PSCI_FEATURES: case SMCCC_VERSION: case MIGRATE_INFO_TYPE:
            result = PSCI_SUCCESS;
        }
        break;
    default:
        if (m->extras.storage && phone_call(&m->phone, function, cpu->x))
            return STEP_OK;
    }
    cpu->x[0] = (uint64_t)result;
    return STEP_OK;
}

enum step_result psci_call(struct cpu *cpu)
{
    enum step_result res;

    machine_lock(cpu->m);
    res = firmware_call(cpu);
    machine_unlock(cpu->m);
    return res;
}
