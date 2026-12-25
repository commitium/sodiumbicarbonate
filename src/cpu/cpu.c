#include <string.h>

#include "cpu/internal.h"

void cpu_reset(struct cpu *cpu, struct bus *bus, uint64_t pc)
{
    memset(cpu, 0, sizeof(*cpu));
    cpu->bus = bus;
    cpu->pc = pc;
}

enum step_result cpu_step(struct cpu *cpu)
{
    uint64_t word;
    uint32_t insn;

    if ((cpu->pc & 3) || !bus_ram_ptr(cpu->bus, cpu->pc, 4)) {
        cpu->fault_addr = cpu->pc;
        cpu->fault_reason = "instruction fetch";
        return STEP_FAULT;
    }
    bus_read(cpu->bus, cpu->pc, 4, &word);
    insn = (uint32_t)word;

    /* Top-level A64 decode on op0, bits [28:25]. */
    switch (bits(insn, 28, 25)) {
    case 0x8: case 0x9:
        return exec_dp_imm(cpu, insn);
    case 0xa: case 0xb:
        return exec_branch_sys(cpu, insn);
    case 0x4: case 0x6: case 0xc: case 0xe:
        return exec_ldst(cpu, insn);
    case 0x5: case 0xd:
        return exec_dp_reg(cpu, insn);
    default:
        return STEP_UNDEF;  /* reserved, SME, SVE, SIMD/FP */
    }
}
