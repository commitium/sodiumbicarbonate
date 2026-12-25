/* Branches, hints, barriers and semihosting. */
#include "cpu/internal.h"

#define SYS_EXIT 0x18
#define ADP_STOPPED_APPLICATION_EXIT 0x20026

/* Only SYS_EXIT, so bare-metal tests can report a status (QEMU: -semihosting). */
static enum step_result semihost(struct cpu *cpu)
{
    uint64_t reason, code;

    if ((uint32_t)cpu->x[0] != SYS_EXIT)
        return STEP_UNDEF;
    if (!bus_read(cpu->bus, cpu->x[1], 8, &reason) ||
        !bus_read(cpu->bus, cpu->x[1] + 8, 8, &code)) {
        cpu->fault_addr = cpu->x[1];
        cpu->fault_reason = "semihosting parameter block";
        return STEP_FAULT;
    }
    cpu->exit_code = reason == ADP_STOPPED_APPLICATION_EXIT ? (int)code : 1;
    return STEP_EXIT;
}

enum step_result exec_branch_sys(struct cpu *cpu, uint32_t insn)
{
    uint64_t next = cpu->pc + 4;
    unsigned rt = bits(insn, 4, 0);

    if ((insn & 0x7c000000) == 0x14000000) {            /* B, BL */
        if (bit(insn, 31))
            cpu->x[30] = next;
        next = cpu->pc + (uint64_t)(sext(bits(insn, 25, 0), 26) * 4);
    } else if ((insn & 0xff000000) == 0x54000000) {     /* B.cond, BC.cond */
        if (cond_holds(cpu, bits(insn, 3, 0)))
            next = cpu->pc + (uint64_t)(sext(bits(insn, 23, 5), 19) * 4);
    } else if ((insn & 0x7e000000) == 0x34000000) {     /* CBZ, CBNZ */
        uint64_t v = reg_zr(cpu, rt);

        if (!bit(insn, 31))
            v = (uint32_t)v;
        if ((v != 0) == bit(insn, 24))
            next = cpu->pc + (uint64_t)(sext(bits(insn, 23, 5), 19) * 4);
    } else if ((insn & 0x7e000000) == 0x36000000) {     /* TBZ, TBNZ */
        unsigned n = bit(insn, 31) << 5 | bits(insn, 23, 19);

        if (((reg_zr(cpu, rt) >> n) & 1) == bit(insn, 24))
            next = cpu->pc + (uint64_t)(sext(bits(insn, 18, 5), 14) * 4);
    } else if ((insn & 0xff9ffc1f) == 0xd61f0000 && bits(insn, 22, 21) != 3) {
        /* BR, BLR, RET */
        uint64_t target = reg_zr(cpu, bits(insn, 9, 5));

        if (bits(insn, 22, 21) == 1)
            cpu->x[30] = next;
        next = target;
    } else if (insn == 0xd45e0000) {                    /* HLT #0xf000 */
        return semihost(cpu);
    } else if ((insn & 0xfffff01f) == 0xd503201f) {
        /* Hint space: NOP, YIELD, WFE... No interrupts or events yet. */
    } else if ((insn & 0xfffff01f) == 0xd503301f) {
        unsigned op2 = bits(insn, 7, 5);    /* CLREX, DSB, DMB, ISB */

        if (op2 != 2 && op2 != 4 && op2 != 5 && op2 != 6)
            return STEP_UNDEF;
    } else {
        return STEP_UNDEF;  /* exceptions and system registers: M3 */
    }
    cpu->pc = next;
    return STEP_OK;
}
