/* Firmware calls (PSCI and SMCCC), answered by the emulator itself. */
#include <stdio.h>

#include "soc/machine.h"

#define PSCI_SUCCESS 0
#define PSCI_NOT_SUPPORTED (-1)
#define PSCI_INVALID_PARAMETERS (-2)
#define PSCI_ALREADY_ON (-4)

enum {
    SMCCC_VERSION = 0x80000000, PSCI_VERSION = 0x84000000, CPU_SUSPEND_32 = 0x84000001,
    CPU_OFF = 0x84000002, CPU_ON_32 = 0x84000003, AFFINITY_INFO_32 = 0x84000004,
    MIGRATE_INFO_TYPE = 0x84000006, SYSTEM_OFF = 0x84000008, SYSTEM_RESET = 0x84000009,
    PSCI_FEATURES = 0x8400000a, SME_SYNC = 0x81000010,
};
#define CALL_64 0x40000000u     /* set in the 64-bit variants of a function ID */

/* Power a core up: everything in it is lost. */
void psci_start(struct cpu *cpu, uint64_t entry, uint64_t context)
{
    cpu_reset(cpu, cpu->m, cpu->index, entry, cpu->m->start_el);
    gic_cpu_reset(&cpu->m->gic, cpu->index);
    cpu->x[0] = context;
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
    psci_start(target, entry, context);
    target->online = true;
    return PSCI_SUCCESS;
}

/*
 * The power state is in the "extended" format on the Pixel, where bit 30 asks
 * for power-down, and in the original one elsewhere, where bit 16 does.
 */
static int64_t cpu_suspend(struct cpu *cpu, uint64_t state, uint64_t entry, uint64_t context)
{
    bool down = state >> (cpu->m->board->firmware_smc ? 30 : 16) & 1;

    if (!down) {
        cpu->waiting = !cpu_irq_pending(cpu);
    } else if (!gic_wake_request(&cpu->m->gic, cpu->index)) {
        cpu->waiting = cpu->powered_down = true;
        cpu->resume_entry = entry;
        /* The core's timers stop as well. */
        cpu->cntv_ctl = cpu->cntp_ctl = cpu->cnthp_ctl = cpu->cntps_ctl = 0;
        cpu->resume_context = context;
    }
    return PSCI_SUCCESS;
}

enum step_result psci_call(struct cpu *cpu)
{
    struct machine *m = cpu->m;
    uint32_t function = (uint32_t)cpu->x[0];
    int64_t result = PSCI_NOT_SUPPORTED;

    cpu->pc += 4;
    switch (function) {
    case PSCI_VERSION: case SMCCC_VERSION:
        result = 0x10001;               /* 1.1 */
        break;
    case CPU_ON_32: case CPU_ON_32 | CALL_64:
        result = cpu_on(m, cpu->x[1], cpu->x[2], cpu->x[3]);
        break;
    case CPU_OFF:
        cpu->online = false;
        cpu->yield = true;
        return STEP_OK;
    case CPU_SUSPEND_32: case CPU_SUSPEND_32 | CALL_64:
        result = cpu_suspend(cpu, cpu->x[1], cpu->x[2], cpu->x[3]);
        break;
    case AFFINITY_INFO_32: case AFFINITY_INFO_32 | CALL_64: {
        const struct cpu *target = find_cpu(m, cpu->x[1]);

        result = !target ? PSCI_INVALID_PARAMETERS : !target->online;
        break;
    }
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
    case SYSTEM_OFF: case SYSTEM_RESET:
        if (m->verbose)
            fprintf(stderr, "g6emu: guest asked for power %s\n",
                    function == SYSTEM_OFF ? "off" : "reset");
        m->exit_code = 0;
        return STEP_EXIT;
    case PSCI_FEATURES:
        switch ((uint32_t)cpu->x[1]) {
        case CPU_SUSPEND_32: case CPU_SUSPEND_32 | CALL_64:
            result = m->board->firmware_smc ? 2 : 0;    /* extended power states */
            break;
        case PSCI_VERSION: case CPU_ON_32: case CPU_ON_32 | CALL_64: case CPU_OFF:
        case AFFINITY_INFO_32:
        case AFFINITY_INFO_32 | CALL_64: case SYSTEM_OFF: case SYSTEM_RESET:
        case PSCI_FEATURES: case SMCCC_VERSION: case MIGRATE_INFO_TYPE:
            result = PSCI_SUCCESS;
        }
        break;
    }
    cpu->x[0] = (uint64_t)result;
    return STEP_OK;
}
