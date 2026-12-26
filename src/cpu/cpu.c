#include "cpu/cpu.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cpu/fast.h"
#include "cpu/internal.h"
#include "cpu/jit.h"
#include "cpu/simd.h"
#include "mem/mmu.h"
#include "soc/machine.h"
#include "soc/trusty.h"

void cpu_pstate_changed(struct cpu *cpu)
{
    pmu_update(cpu);
    cpu->idx = cpu->el == 3 ? IDX_EL3 : cpu->el == 2 ? IDX_EL2 :
               cpu->el == 0 ? IDX_EL0 : cpu->pan ? IDX_EL1_PAN : IDX_EL1;
    cpu->fetch_va = TLB_INVALID;
}

static unsigned sp_index(const struct cpu *cpu)
{
    return cpu->spsel ? cpu->el : 0;
}

void cpu_set_spsel(struct cpu *cpu, bool spsel)
{
    cpu->sp_el[sp_index(cpu)] = cpu->sp;
    cpu->spsel = spsel;
    cpu->sp = cpu->sp_el[sp_index(cpu)];
}

static void set_el(struct cpu *cpu, unsigned el, bool spsel)
{
    cpu->sp_el[sp_index(cpu)] = cpu->sp;
    if (el != cpu->el)
        cpu_pauth_changed(cpu);
    cpu->el = el;
    cpu->spsel = spsel;
    cpu->sp = cpu->sp_el[sp_index(cpu)];
}

void cpu_set_fpcr(struct cpu *cpu, uint32_t value)
{
    static const enum fp_round modes[] = { RM_NEAREST, RM_PLUS, RM_MINUS, RM_ZERO };

    value &= 0x07c80000;    /* AHP, DN, FZ, RMode, FZ16 */
    cpu->jit_fp = false;
    cpu->fpcr = value;
    cpu->fp.rm = modes[value >> 22 & 3];
    cpu->fp.fz = value >> 24 & 1;
    cpu->fp.fz16 = value >> 19 & 1;
    cpu->fp.dn = value >> 25 & 1;
    cpu->fp.ahp = value >> 26 & 1;
}

void cpu_reset(struct cpu *cpu, struct machine *m, unsigned index, uint64_t pc, unsigned el)
{
    /* Part numbers and revisions from the TRMs: C1-Ultra r1p1, C1-Pro r1p2. */
    uint64_t midr = g6_cores[index].type == CORE_C1_ULTRA ? 0x411fd8c1 : 0x411fd8b2;

    memset(cpu, 0, offsetof(struct cpu, jit));
    __atomic_fetch_and(&cpu->lines, LINE_FLUSH, __ATOMIC_SEQ_CST);
    cpu->m = m;
    cpu->bus = &m->bus;
    cpu->tag_bias = (uintptr_t)m->bus.tags - ((uintptr_t)m->bus.ram >> 4);
    cpu->index = index;
    cpu_pauth_changed(cpu);
    cpu->pc = pc;
    cpu->el = el;
    cpu->spsel = true;
    cpu->daif = 0xf;
    cpu->midr = cpu->vpidr = midr;
    cpu->mpidr = cpu->vmpidr = 1ull << 31 | 1ull << 24 | (uint64_t)index << 8;
    for (unsigned i = 1; i < 4; i++)
        cpu->sctlr[i] = 0x30d00800 | SCTLR_SPAN;
    pmu_reset(cpu);
    cpu->oslsr = 0xa;       /* OS lock implemented and locked */
    cpu_set_fpcr(cpu, 0);
    cpu->tlb_used = ~0u;                /* zeros are not empty entries */
    mmu_flush(cpu);
    cpu_pstate_changed(cpu);
}

uint32_t cpu_pack_pstate(const struct cpu *cpu)
{
    return (uint32_t)cpu->n << 31 | (uint32_t)cpu->z << 30 | (uint32_t)cpu->c << 29 |
           (uint32_t)cpu->v << 28 | (uint32_t)cpu->tco << 25 | (uint32_t)cpu->dit << 24 | (uint32_t)cpu->uao << 23 |
           (uint32_t)cpu->pan << 22 | (uint32_t)cpu->ss << 21 | (uint32_t)cpu->il << 20 |
           (uint32_t)cpu->ssbs << 12 | cpu->btype << 10 | cpu->daif << 6 | cpu->el << 2 | cpu->spsel;
}

/* The exception level that debug exceptions go to. */
static unsigned debug_target(const struct cpu *cpu)
{
    return cpu->m->start_el >= 2 && (cpu->hcr & HCR_TGE || cpu->mdcr[2] >> 8 & 1) ? 2 : 1;
}

/* Is software step on for code at this level, with this value of PSTATE.D? */
static bool step_enabled(const struct cpu *cpu, unsigned el, bool masked)
{
    unsigned target = debug_target(cpu);

    return (cpu->mdscr & 1) && !(cpu->oslsr & 2) &&
           (el < target || (el == target && cpu->mdscr >> 13 & 1 && !masked));
}

enum step_result cpu_eret(struct cpu *cpu, uint64_t target)
{
    unsigned from = cpu->el;
    uint64_t spsr = cpu->spsr[from];
    unsigned mode = spsr & 0x1f, el = mode >> 2 & 3;
    bool illegal = (mode & 0x10) || (mode & 2) || (mode & 3 && !el) || el > from ||
                   (el == 2 && cpu->m->start_el < 2) || (el == 1 && (cpu->hcr & HCR_TGE) &&
                   cpu->m->start_el >= 2);

    cpu->ss = spsr >> 21 & 1 && !step_enabled(cpu, cpu->el, cpu->daif & 8) &&
              step_enabled(cpu, illegal ? cpu->el : el, spsr >> 9 & 1);
    cpu->n = spsr >> 31 & 1;
    cpu->z = spsr >> 30 & 1;
    cpu->c = spsr >> 29 & 1;
    cpu->v = spsr >> 28 & 1;
    cpu->tco = spsr >> 25 & 1;
    cpu->dit = spsr >> 24 & 1;
    cpu->pan = spsr >> 22 & 1;
    cpu->uao = spsr >> 23 & 1;
    cpu->ssbs = spsr >> 12 & 1;
    cpu->daif = spsr >> 6 & 0xf;
    cpu->btype = spsr >> 10 & 3;
    cpu->il = illegal || (spsr >> 20 & 1);
    if (!illegal)
        set_el(cpu, el, mode & 1);
    cpu->excl_valid = false;
    cpu_pstate_changed(cpu);
    cpu->pc = mmu_branch_target(cpu, target);
    return STEP_OK;
}

enum vector { VEC_SYNC = 0x000, VEC_IRQ = 0x080, VEC_FIQ = 0x100, VEC_SERROR = 0x180 };

static void enter_exception(struct cpu *cpu, unsigned target, enum vector vec, uint64_t ret)
{
    uint32_t pstate = cpu_pack_pstate(cpu);
    unsigned offset = vec;

    if (target > cpu->el)
        offset += 0x400;
    else if (cpu->spsel)
        offset += 0x200;
    set_el(cpu, target, true);
    cpu->spsr[target] = pstate;
    cpu->elr[target] = ret;
    cpu->daif = 0xf;
    cpu->btype = 0;
    cpu->tco = true;
    cpu->il = cpu->ss = cpu->uao = cpu->stepped = false;
    if (target == 1 && !(cpu->sctlr[1] & SCTLR_SPAN))
        cpu->pan = true;
    cpu->ssbs = (cpu->sctlr[target] & SCTLR_DSSBS) != 0;
    cpu->pc = (cpu->vbar[target] & ~0x7ffull) + offset;
    cpu_pstate_changed(cpu);
}

/* The level that takes a synchronous exception from the current one. */
static unsigned sync_target(const struct cpu *cpu, unsigned minimum)
{
    unsigned target = cpu->el ? cpu->el : 1;

    if (cpu->el == 0 && (cpu->hcr & HCR_TGE) && cpu->m->start_el >= 2)
        target = 2;
    return target < minimum ? minimum : target;
}

static enum step_result fatal(struct cpu *cpu, const char *what)
{
    uint64_t insn = 0;
    struct tlb_entry *e = mmu_lookup(cpu, cpu->pc, ACC_FETCH, cpu->idx);

    if (e && e->host)
        memcpy(&insn, e->host + (cpu->pc & 0xffc), 4);
    fprintf(stderr, "g6emu: core %u: %s at pc 0x%llx (instruction %08llx, EL%u)\n",
            cpu->index, what, (unsigned long long)cpu->pc, (unsigned long long)insn, cpu->el);
    return STEP_FATAL;
}

/* Take a synchronous exception, unless its vector cannot even be fetched. */
static enum step_result take_sync(struct cpu *cpu, unsigned target, unsigned ec, uint32_t iss,
                                  uint64_t ret, bool has_far, uint64_t far)
{
    struct mem_fault saved = cpu->fault;
    static const enum mmu_idx idx_of[] = { IDX_EL0, IDX_EL1, IDX_EL2, IDX_EL3 };
    uint64_t vector = cpu->vbar[target] & ~0x7ffull;
    struct tlb_entry *e = mmu_lookup(cpu, vector, ACC_FETCH, idx_of[target]);

    /* A vector that stage 2 does not map is for the hypervisor to handle. */
    if (e ? !e->host : !cpu->fault.stage2) {
        char msg[128];

        snprintf(msg, sizeof(msg), "no handler for exception class 0x%x, syndrome 0x%x, "
                 "address 0x%llx", ec, iss, (unsigned long long)(has_far ? far : 0));
        return fatal(cpu, msg);
    }
    cpu->fault = saved;
    enter_exception(cpu, target, VEC_SYNC, ret);
    cpu->esr[target] = (uint64_t)ec << 26 | 1ull << 25 | iss;
    if (has_far)
        cpu->far[target] = far;
    return STEP_OK;
}

/*
 * A hypervisor emulates devices from the syndrome alone: for loads and stores
 * of one general-purpose register without writeback, it describes the access.
 */
static uint32_t access_syndrome(uint32_t insn)
{
    unsigned size = bits(insn, 31, 30), opc = bits(insn, 23, 22);
    bool sign = opc >= 2, wide = opc == 2 || (opc < 2 && size == 3), ordered = false;

    if ((insn & 0x3f000000) == 0x39000000 ||            /* unsigned offset */
        (insn & 0x3f200400) == 0x38000000 ||            /* unscaled, unprivileged */
        (insn & 0x3f200c00) == 0x38200800) {            /* register offset */
        if (size == 3 && sign)
            return 0;                                   /* prefetch */
    } else if ((insn & 0x3f000000) == 0x18000000) {     /* literal */
        if (size == 3)
            return 0;
        sign = size == 2;
        wide = size != 0;
        size = size == 1 ? 3 : 2;
    } else if ((insn & 0x3fa00000) == 0x08800000) {     /* LDAR, STLR, LDLAR, STLLR */
        sign = false;
        wide = size == 3;
        ordered = bit(insn, 15);
    } else if ((insn & 0x3ffffc00) == 0x38bfc000) {     /* LDAPR */
        sign = false;
        wide = size == 3;
        ordered = true;
    } else if ((insn & 0x3f200c00) == 0x19000000) {     /* LDAPUR, STLUR */
        ordered = true;
    } else {
        return 0;
    }
    return 1u << 24 | size << 22 | (uint32_t)sign << 21 | bits(insn, 4, 0) << 16 |
           (uint32_t)wide << 15 | (uint32_t)ordered << 14;
}

static enum step_result take_mem_fault(struct cpu *cpu, uint32_t insn)
{
    const struct mem_fault *f = &cpu->fault;
    unsigned target = sync_target(cpu, f->stage2 ? 2 : 0);
    bool lower = target > cpu->el;
    unsigned ec = f->fetch ? (lower ? EC_IABT_LOWER : EC_IABT)
                           : (lower ? EC_DABT_LOWER : EC_DABT);
    uint32_t iss = f->fsc | (uint32_t)f->s1ptw << 7;

    if (!f->fetch)
        iss |= (uint32_t)(f->write || f->cache_op) << 6 | (uint32_t)f->cache_op << 8;
    if (f->stage2) {
        cpu->hpfar = f->ipa >> 12 << 4;
        if (!f->fetch && !f->s1ptw)
            iss |= access_syndrome(insn);
    }
    if (cpu->m->verbose && f->fsc == FSC_EXTERNAL)
        fprintf(stderr, "g6emu: core %u: %s unmapped physical memory, va 0x%llx, pc 0x%llx\n",
                cpu->index, f->write ? "store to" : "load from",
                (unsigned long long)f->va, (unsigned long long)cpu->pc);
    return take_sync(cpu, target, ec, iss, cpu->pc, true, f->va);
}

/*
 * The decode probe test checks that nothing Arm allocates to a supported
 * feature ends up here by omission; -v shows what the guest tried.
 */
static enum step_result take_undef(struct cpu *cpu, uint32_t insn)
{
    const struct a64_encoding *e = a64_lookup(insn);

    if (cpu->m->verbose && e)
        fprintf(stderr, "g6emu: core %u: undefined %s (%08x) at pc 0x%llx\n", cpu->index,
                e->name, insn, (unsigned long long)cpu->pc);
    return take_sync(cpu, sync_target(cpu, 0), EC_UNKNOWN, 0, cpu->pc, false, 0);
}

/* Virtual interrupts that exist for the current exception level. */
static unsigned virtual_lines(const struct cpu *cpu)
{
    unsigned l = cpu->lines;

    if (cpu->el >= 2 || cpu->m->start_el < 2 || (cpu->hcr & HCR_TGE))
        return 0;
    return (cpu->hcr & HCR_IMO ? l & (LINE_VIRQ | LINE_VI) : 0) |
           (cpu->hcr & HCR_FMO ? l & (LINE_VFIQ | LINE_VF) : 0) |
           (cpu->hcr & HCR_AMO ? l & LINE_VSE : 0);
}

bool cpu_irq_pending(const struct cpu *cpu)
{
    return cpu->lines && ((cpu->lines & (LINE_IRQ | LINE_FIQ | LINE_SECURE)) || virtual_lines(cpu));
}

/* Deliver a pending interrupt if it is not masked. */
static bool take_interrupt(struct cpu *cpu)
{
    unsigned virtual;

    for (int fiq = 1; fiq >= 0; fiq--) {
        unsigned target = 1;

        if (!(cpu->lines & (fiq ? LINE_FIQ : LINE_IRQ)))
            continue;
        if (cpu->m->start_el >= 3 && (cpu->scr & (fiq ? SCR_FIQ : SCR_IRQ)))
            target = 3;
        else if (cpu->m->start_el >= 2 &&
                 (cpu->hcr & (HCR_TGE | (fiq ? HCR_FMO : HCR_IMO))))
            target = 2;
        if (target < cpu->el)
            continue;
        if ((target == cpu->el || target == 1) && (cpu->daif & (fiq ? 1 : 2)))
            continue;
        enter_exception(cpu, target, fiq ? VEC_FIQ : VEC_IRQ, cpu->pc);
        return true;
    }
    virtual = virtual_lines(cpu);
    if ((virtual & (LINE_VIRQ | LINE_VI)) && !(cpu->daif & 2)) {
        enter_exception(cpu, 1, VEC_IRQ, cpu->pc);
    } else if ((virtual & (LINE_VFIQ | LINE_VF)) && !(cpu->daif & 1)) {
        enter_exception(cpu, 1, VEC_FIQ, cpu->pc);
    } else if ((virtual & LINE_VSE) && !(cpu->daif & 4)) {
        cpu->hcr &= ~HCR_VSE;
        cpu_set_line(cpu, LINE_VSE, false);
        cpu->esr[1] = (uint64_t)EC_SERROR << 26 | 1u << 25 | (cpu->vsesr & 0x1ffffff);
        enter_exception(cpu, 1, VEC_SERROR, cpu->pc);
    } else {
        return false;
    }
    return true;
}

bool fp_enabled(struct cpu *cpu)
{
    unsigned fpen = cpu->cpacr >> 20 & 3, target = 0;

    if (cpu->el <= 1 && !(cpu->hcr & HCR_TGE) && (!(fpen & 1) || (fpen == 1 && !cpu->el)))
        target = 1;
    else if (cpu->m->start_el >= 2 && cpu->el <= 2 && (cpu->cptr[2] >> 10 & 1))
        target = 2;
    else if (cpu->m->start_el >= 3 && (cpu->cptr[3] >> 10 & 1))
        target = 3;
    if (!target)
        return true;
    trap(cpu, EC_FP, 0x1e << 20);       /* condition code valid, always */
    cpu->trap.target_el = target;
    return false;
}

/*
 * An Advanced SIMD instruction that streaming mode lacks. Reserved encodings are still
 * undefined, which only running it tells.
 */
static enum step_result illegal_simd(struct cpu *cpu, uint32_t insn)
{
    union vreg vr[32];
    uint64_t x[31], pc = cpu->pc;
    uint32_t flags = cpu->fp.flags;
    bool n = cpu->n, z = cpu->z, c = cpu->c, v = cpu->v;
    enum step_result res;

    memcpy(vr, cpu->vr, sizeof(vr));
    memcpy(x, cpu->x, sizeof(x));
    if ((insn & 0x5e000000) == 0x1e000000 && !bit(insn, 30))
        res = exec_fp_scalar(cpu, insn);        /* FJCVTZS */
    else if ((res = exec_simd(cpu, insn)) == STEP_UNDEF)
        res = exec_crypto(cpu, insn);
    memcpy(cpu->vr, vr, sizeof(vr));
    memcpy(cpu->x, x, sizeof(x));
    cpu->pc = pc;
    cpu->fp.flags = flags;
    cpu->n = n;
    cpu->z = z;
    cpu->c = c;
    cpu->v = v;
    return res == STEP_UNDEF ? STEP_UNDEF : sme_illegal(cpu);
}

enum step_result cpu_decode_exec(struct cpu *cpu, uint32_t insn)
{
    enum step_result res;

    /* Top-level A64 decode on op0, bits [28:25]. */
    switch (bits(insn, 28, 25)) {
    case 0x8: case 0x9:
        return exec_dp_imm(cpu, insn);
    case 0xa: case 0xb:
        return exec_branch_sys(cpu, insn);
    case 0x4: case 0x6: case 0xc: case 0xe:
        if ((insn & 0xfb200c00) == 0x19000400)
            return exec_mops(cpu, insn);
        if (bit(insn, 26) && !fp_enabled(cpu))
            return STEP_TRAP;
        return exec_ldst(cpu, insn);
    case 0x5: case 0xd:
        return exec_dp_reg(cpu, insn);
    case 0x7: case 0xf:
        if (!fp_enabled(cpu))
            return STEP_TRAP;
        if (cpu->sm && !sme_simd_allowed(insn))
            return illegal_simd(cpu, insn);
        if ((insn & 0x5e000000) == 0x1e000000 && !bit(insn, 30))
            return exec_fp_scalar(cpu, insn);
        res = exec_simd(cpu, insn);
        return res == STEP_UNDEF ? exec_crypto(cpu, insn) : res;
    case 0x2:
        return exec_sve(cpu, insn);
    case 0x0:                               /* SME */
        return bit(insn, 31) ? exec_sve(cpu, insn) : STEP_UNDEF;
    default:
        return STEP_UNDEF;
    }
}

bool cpu_fetch_page(struct cpu *cpu)
{
    struct tlb_entry *e;

    if (cpu->pc & 3)
        return false;
    e = mmu_lookup(cpu, cpu->pc, ACC_FETCH, cpu->idx);
    if (!e)
        return false;
    if (!e->host) {
        cpu->fault = (struct mem_fault){ .va = cpu->pc, .fsc = FSC_EXTERNAL, .fetch = true };
        return false;
    }
    if (cpu->jit)
        cpu->fetch_code = e->code = jit_page(cpu->jit, e->host);
    cpu->fetch_va = cpu->pc & ~0xfffull;
    cpu->fetch_host = e->host;
    cpu->fetch_ops = fast_page(e->host);
    cpu->fetch_flags = (uint64_t)e->guarded << 48;
    return true;
}

bool cpu_valid_landing(const struct cpu *cpu, uint32_t insn, unsigned btype)
{
    bool strict = cpu->sctlr[cpu->el ? cpu->el : 1] >> (cpu->el ? 36 : 35) & 1;

    switch (insn) {
    case 0xd503233f: case 0xd503237f:               /* PACIASP, PACIBSP */
        return !strict || btype != 3;
    case 0xd503245f: return btype != 3;             /* BTI c */
    case 0xd503249f: return btype != 2;             /* BTI j */
    case 0xd50324df: return true;                   /* BTI jc */
    }
    insn &= 0xffe0001f;
    return insn == 0xd4200000 || insn == 0xd4400000;    /* BRK, HLT */
}

/* What follows an instruction that did not simply succeed. */
static enum step_result finish(struct cpu *cpu, uint32_t insn, enum step_result res)
{
    switch (res) {
    case STEP_UNDEF:
        return take_undef(cpu, insn);
    case STEP_FAULT:
        return take_mem_fault(cpu, insn);
    case STEP_TRAP:
        if (cpu->trap.after)
            cpu->ss = false;            /* the instruction is complete */
        return take_sync(cpu, sync_target(cpu, cpu->trap.target_el), cpu->trap.ec,
                         cpu->trap.iss, cpu->pc + (cpu->trap.after ? 4 : 0),
                         cpu->trap.has_far, cpu->trap.far);
    default:
        return res;
    }
}

static enum step_result step(struct cpu *cpu)
{
    uint32_t insn;
    unsigned btype;
    struct fast_op *op;
    enum step_result res;

    if (__builtin_expect(cpu->il, 0))
        return take_sync(cpu, sync_target(cpu, 0), EC_ILLEGAL, 0, cpu->pc, false, 0);
    /* This also finds a misaligned PC. */
    if (__builtin_expect((cpu->pc & ~0xffcull) != cpu->fetch_va, 0) && !cpu_fetch_page(cpu)) {
        if (cpu->pc & 3)
            return take_sync(cpu, sync_target(cpu, 0), EC_PC_ALIGN, 0, cpu->pc, true, cpu->pc);
        return take_mem_fault(cpu, 0);
    }
    memcpy(&insn, cpu->fetch_host + (cpu->pc & 0xfff), 4);
    op = &cpu->fetch_ops[cpu->pc >> 2 & 1023];
    if (__builtin_expect(op->insn != insn, 0))
        fast_decode(op, insn);
    btype = cpu->btype;
    if (__builtin_expect(btype, 0)) {
        if (fetch_guarded(cpu) && !cpu_valid_landing(cpu, insn, btype))
            return take_sync(cpu, sync_target(cpu, 0), EC_BTI, btype, cpu->pc, false, 0);
        cpu->btype = 0;
    }
    res = op->run(cpu, op);
    if (__builtin_expect(res == STEP_OK, 1))
        return res;
    cpu->btype = btype;                 /* goes into SPSR_ELx */
    return finish(cpu, insn, res);
}

/*
 * One instruction with MDSCR_EL1.SS set. PSTATE.SS says whether it may still run,
 * after that comes the exception.
 */
static enum step_result debugged_step(struct cpu *cpu)
{
    enum step_result res;
    unsigned target = debug_target(cpu);
    uint32_t insn;

    if (!step_enabled(cpu, cpu->el, cpu->daif & 8))
        return step(cpu);
    if (!cpu->ss)
        return take_sync(cpu, target, EC_STEP + (cpu->el == target),
                         0x22 | (uint32_t)cpu->stepped << 24 | (uint32_t)(cpu->stepped && cpu->stepped_exclusive) << 6,
                         cpu->pc, false, 0);
    cpu->stepped = true;                /* unless there is an exception */
    cpu->stepped_exclusive = false;
    if ((cpu->pc & ~0xffcull) == cpu->fetch_va || cpu_fetch_page(cpu)) {
        memcpy(&insn, cpu->fetch_host + (cpu->pc & 0xfff), 4);
        /* LDXR, LDAXR, LDXP and LDAXP, but not CASP */
        cpu->stepped_exclusive = (insn & 0x3fc00000) == 0x08400000 && (insn >> 31 || !(insn >> 21 & 1));
    }
    res = step(cpu);
    cpu->ss = false;
    cpu->waiting = false;               /* WFI may end at any time */
    return res;
}

/*
 * Translated code, as far as it goes. Returns false if the next instruction has to be
 * interpreted, and otherwise the result in *res.
 */
static bool translated(struct cpu *cpu, unsigned lines, unsigned *left, enum step_result *res)
{
    unsigned reason, ran;
    uint32_t insn;

    cpu->jit_left = (int)*left;
    cpu->jit_lines = lines;
    cpu->landing_btype = 0;
    reason = jit_run(cpu);
    ran = *left - (unsigned)cpu->jit_left;
    cpu->ticks += ran;
    *left = (unsigned)cpu->jit_left;
    /* Did the last indirect branch lead to an instruction that is not complete? */
    if (cpu->landing_btype && cpu->jit_left == cpu->landing_left - (reason < JIT_AGAIN))
        cpu->btype = cpu->landing_btype;
    if (reason >= JIT_AGAIN) {
        /* With threads, a turn may as well end a little early as interpret what is left of it. */
        if (reason == JIT_BUDGET && ran && cpu->m && cpu->m->threaded)
            cpu->yield = true;
        return reason == JIT_AGAIN || cpu->yield || !*left;
    }
    memcpy(&insn, cpu->fetch_host + (cpu->pc & 0xfff), 4);
    *res = finish(cpu, insn, reason);
    return true;
}

enum step_result cpu_run(struct cpu *cpu, unsigned n, unsigned *executed)
{
    enum step_result res = STEP_OK;
    unsigned left = n;

    cpu->yield = false;
    while (left && res == STEP_OK && !cpu->yield && !cpu->waiting) {
        unsigned lines = __atomic_load_n(&cpu->lines, __ATOMIC_RELAXED);

        if (__builtin_expect(lines, 0)) {
            if (lines & LINE_FLUSH)
                mmu_serve_flush(cpu);
            if (lines & LINE_SECURE)
                trusty_interrupt(cpu);
            take_interrupt(cpu);
            lines &= ~(unsigned)LINE_FLUSH;
        }
        if (cpu->jit && !(lines & LINE_STEP) && !cpu->il && translated(cpu, lines, &left, &res))
            continue;
        left--;
        cpu->ticks++;                   /* first, as the exception level may change */
        res = __builtin_expect(lines & LINE_STEP, 0) ? debugged_step(cpu) : step(cpu);
    }
    *executed = n - left;
    return res;
}
