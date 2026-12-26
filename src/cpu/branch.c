/* Branches and exception-generating instructions. */
#include "cpu/internal.h"
#include "mem/mmu.h"
#include "soc/logs.h"
#include "soc/machine.h"

#define SYS_EXIT 0x18
#define ADP_STOPPED_APPLICATION_EXIT 0x20026

/* Only SYS_EXIT, so bare-metal tests can report a status (QEMU: -semihosting). */
static enum step_result semihost(struct cpu *cpu)
{
    uint64_t block[2];

    if ((uint32_t)cpu->x[0] != SYS_EXIT)
        return STEP_UNDEF;
    if (!mem_load(cpu, cpu->x[1], 8, &block[0], cpu->idx) ||
        !mem_load(cpu, cpu->x[1] + 8, 8, &block[1], cpu->idx))
        return STEP_FAULT;
    cpu->m->exit_code = block[0] == ADP_STOPPED_APPLICATION_EXIT ? (int)block[1] : 1;
    return STEP_EXIT;
}

/* SVC, HVC, SMC, BRK, HLT. */
static enum step_result exception(struct cpu *cpu, uint32_t insn)
{
    const struct machine *m = cpu->m;
    uint32_t imm = bits(insn, 20, 5);
    enum step_result res;

    switch (insn & 0xffe0001f) {
    case 0xd4000001:                                    /* SVC */
        if (logs_wanted && !cpu->el && !cpu->secure)
            logs_call(cpu);
        res = trap(cpu, EC_SVC, imm);
        break;
    case 0xd4000002:                                    /* HVC */
        if (cpu->el >= 1 && m->psci == PSCI_HVC && m->start_el < 2)
            return psci_call(cpu);
        if (cpu->el == 0 || m->start_el < 2 ||
            (m->start_el == 3 ? !(cpu->scr & SCR_HCE) : (cpu->hcr & HCR_HCD) != 0))
            return STEP_UNDEF;
        res = trap(cpu, EC_HVC, imm);
        cpu->trap.target_el = 2;
        break;
    case 0xd4000003:                                    /* SMC */
        if (cpu->el == 0)
            return STEP_UNDEF;
        if (cpu->el == 1 && m->start_el >= 2 && (cpu->hcr & HCR_TSC)) {
            res = trap(cpu, EC_SMC, imm);
            cpu->trap.target_el = 2;
            return res;                                 /* returns to the SMC itself */
        }
        if (m->psci == PSCI_SMC && m->start_el < 3)
            return psci_call(cpu);
        if (m->start_el < 3 || (cpu->scr & SCR_SMD))
            return STEP_UNDEF;
        res = trap(cpu, EC_SMC, imm);
        cpu->trap.target_el = 3;
        break;
    case 0xd4200000:                                    /* BRK */
        return trap(cpu, EC_BRK, imm);
    default:
        if (insn == 0xd45e0000 && m->semihosting)       /* HLT #0xf000 */
            return semihost(cpu);
        return STEP_UNDEF;
    }
    cpu->trap.after = true;
    return res;
}

/* BR, BLR and RET, once the target is known. Sets PSTATE.BTYPE for BTI. */
static void branch_register(struct cpu *cpu, uint32_t insn, uint64_t target)
{
    unsigned op = bits(insn, 22, 21), rn = bits(insn, 9, 5);

    if (op == 1) {
        cpu->x[30] = cpu->pc + 4;
        cpu->btype = 2;
    } else if (op == 0) {
        /* Linkers put veneers behind X16 and X17, so those may enter functions. */
        cpu->btype = rn == 16 || rn == 17 || !fetch_guarded(cpu) ? 1 : 3;
    }
    cpu->pc = mmu_branch_target(cpu, target);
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

        branch_register(cpu, insn, target);
        return STEP_OK;
    } else if ((insn & 0xfe9ff800) == 0xd61f0800 && bits(insn, 22, 21) != 3) {
        /* BRAA, BLRAA, RETAA and their variants */
        unsigned op = bits(insn, 22, 21), rn = bits(insn, 9, 5), rm = bits(insn, 4, 0);
        bool register_modifier = bit(insn, 24);
        uint64_t target = reg_zr(cpu, rn), modifier = register_modifier ? reg_sp(cpu, rm) : 0;

        if (!register_modifier && rm != 31)
            return STEP_UNDEF;
        if (op == 2) {
            if (register_modifier || rn != 31)
                return STEP_UNDEF;
            target = cpu->x[30];
            modifier = cpu->sp;
        }
        if (!pauth_auth(cpu, &target, modifier, bit(insn, 10) ? PAUTH_IB : PAUTH_IA))
            return STEP_TRAP;
        branch_register(cpu, insn, target);
        return STEP_OK;
    } else if (insn == 0xd69f03e0) {                    /* ERET */
        return cpu->el ? cpu_eret(cpu, cpu->elr[cpu->el]) : STEP_UNDEF;
    } else if ((insn & 0xfffffbff) == 0xd69f0bff) {     /* ERETAA, ERETAB */
        uint64_t target = cpu->elr[cpu->el];

        if (!cpu->el)
            return STEP_UNDEF;
        if (!pauth_auth(cpu, &target, cpu->sp, bit(insn, 10) ? PAUTH_IB : PAUTH_IA))
            return STEP_TRAP;
        return cpu_eret(cpu, target);
    } else if ((insn & 0xff000000) == 0xd4000000) {
        return exception(cpu, insn);
    } else if ((insn & 0xffc00000) == 0xd5000000) {
        return exec_system(cpu, insn);
    } else {
        return STEP_UNDEF;
    }
    cpu->pc = next;
    return STEP_OK;
}
