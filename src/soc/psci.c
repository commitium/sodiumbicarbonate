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
    PSCI_FEATURES = 0x8400000a,
};
#define CALL_64 0x40000000u     /* set in the 64-bit variants of a function ID */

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
    cpu_reset(target, m, target->index, entry, m->start_el);
    target->x[0] = context;
    target->online = true;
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
        cpu->waiting = !cpu_irq_pending(cpu);
        result = PSCI_SUCCESS;
        break;
    case AFFINITY_INFO_32: case AFFINITY_INFO_32 | CALL_64: {
        const struct cpu *target = find_cpu(m, cpu->x[1]);

        result = !target ? PSCI_INVALID_PARAMETERS : !target->online;
        break;
    }
    case MIGRATE_INFO_TYPE:
        result = 2;                     /* no trusted OS that needs migrating */
        break;
    case SYSTEM_OFF: case SYSTEM_RESET:
        if (m->verbose)
            fprintf(stderr, "g6emu: guest asked for power %s\n",
                    function == SYSTEM_OFF ? "off" : "reset");
        m->exit_code = 0;
        return STEP_EXIT;
    case PSCI_FEATURES:
        switch ((uint32_t)cpu->x[1]) {
        case PSCI_VERSION: case CPU_ON_32: case CPU_ON_32 | CALL_64: case CPU_OFF:
        case CPU_SUSPEND_32: case CPU_SUSPEND_32 | CALL_64: case AFFINITY_INFO_32:
        case AFFINITY_INFO_32 | CALL_64: case SYSTEM_OFF: case SYSTEM_RESET:
        case PSCI_FEATURES: case SMCCC_VERSION: case MIGRATE_INFO_TYPE:
            result = PSCI_SUCCESS;
        }
        break;
    }
    cpu->x[0] = (uint64_t)result;
    return STEP_OK;
}
