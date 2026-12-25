/* One AArch64 core. */
#ifndef G6_CPU_H
#define G6_CPU_H

#include <stdbool.h>
#include <stdint.h>

#include "mem/bus.h"

enum step_result {
    STEP_OK,
    STEP_UNDEF,     /* unallocated or not yet implemented */
    STEP_FAULT,     /* bad memory access; see fault_addr / fault_reason */
    STEP_EXIT,      /* program asked to stop; see exit_code */
};

struct cpu {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    bool n, z, c, v;
    struct bus *bus;

    uint64_t fault_addr;
    const char *fault_reason;
    int exit_code;
};

void cpu_reset(struct cpu *cpu, struct bus *bus, uint64_t pc);
/* Execute one instruction. On anything but STEP_OK, pc still points at it. */
enum step_result cpu_step(struct cpu *cpu);

#endif
