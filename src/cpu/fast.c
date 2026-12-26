/* Quick handlers for common instructions. All others go through cpu_decode_exec(). */
#include <stdlib.h>

#include "cpu/fast.h"
#include "cpu/internal.h"
#include "mem/mmu.h"

#define HANDLER(name) static enum step_result name(struct cpu *cpu, const struct fast_op *op)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

HANDLER(general) { return cpu_decode_exec(cpu, op->insn); }
HANDLER(general_ldst) { return exec_ldst(cpu, op->insn); }
HANDLER(general_dp_imm) { return exec_dp_imm(cpu, op->insn); }
HANDLER(general_dp_reg) { return exec_dp_reg(cpu, op->insn); }
HANDLER(general_branch) { return exec_branch_sys(cpu, op->insn); }

static inline enum step_result next(struct cpu *cpu)
{
    cpu->pc += 4;
    return STEP_OK;
}

/* ---- Integers. Each has a 64-bit and a 32-bit version. ---- */

#define BOTH(name, body) \
    HANDLER(name##_x) { typedef uint64_t word; typedef int64_t sword; (void)sizeof(sword); body return next(cpu); } \
    HANDLER(name##_w) { typedef uint32_t word; typedef int32_t sword; (void)sizeof(sword); body return next(cpu); }

#define N ((word)cpu->r[op->rn])
#define M ((word)cpu->r[op->rm])
#define SHIFTED ((word)(M << op->extra))
#define SET(v) cpu->r[op->rd] = (word)(v);

/* a + b + carry with flags. */
#define ADD_FLAGS(x, y, carry) { \
        word a = (x), b = (y), r, t; \
        bool c1 = __builtin_add_overflow(a, b, &t), c2 = __builtin_add_overflow(t, (word)(carry), &r); \
        cpu->n = (sword)r < 0; \
        cpu->z = !r; \
        cpu->c = c1 | c2; \
        cpu->v = (sword)(~(a ^ b) & (a ^ r)) < 0; \
        SET(r) }
#define LOGIC_FLAGS(value) { \
        word r = (value); \
        cpu->n = (sword)r < 0; \
        cpu->z = !r; \
        cpu->c = cpu->v = false; \
        SET(r) }

BOTH(add_imm, SET(N + op->imm))
BOTH(adds_imm, ADD_FLAGS(N, (word)op->imm, 0))
BOTH(subs_imm, ADD_FLAGS(N, (word)~op->imm, 1))
BOTH(add_reg, SET(N + SHIFTED))
BOTH(sub_reg, SET(N - SHIFTED))
BOTH(adds_reg, ADD_FLAGS(N, SHIFTED, 0))
BOTH(subs_reg, ADD_FLAGS(N, (word)~SHIFTED, 1))

BOTH(and_imm, SET(N & op->imm))
BOTH(orr_imm, SET(N | op->imm))
BOTH(eor_imm, SET(N ^ op->imm))
BOTH(ands_imm, LOGIC_FLAGS(N & (word)op->imm))
BOTH(and_reg, SET(N & SHIFTED))
BOTH(orr_reg, SET(N | SHIFTED))
BOTH(eor_reg, SET(N ^ SHIFTED))
BOTH(ands_reg, LOGIC_FLAGS(N & SHIFTED))
BOTH(bic_reg, SET(N & ~SHIFTED))
BOTH(orn_reg, SET(N | ~SHIFTED))
BOTH(eon_reg, SET(N ^ ~SHIFTED))
BOTH(bics_reg, LOGIC_FLAGS(N & ~SHIFTED))

BOTH(csel, SET(cond_holds(cpu, op->extra) ? N : M))
BOTH(csinc, SET(cond_holds(cpu, op->extra) ? N : M + 1))
BOTH(csinv, SET(cond_holds(cpu, op->extra) ? N : ~M))
BOTH(csneg, SET(cond_holds(cpu, op->extra) ? N : 0 - M))
BOTH(madd, SET(cpu->r[op->extra] + (uint64_t)N * M))
BOTH(msub, SET(cpu->r[op->extra] - (uint64_t)N * M))
/* Bitfield moves: a shift left to drop the bits above, then one to the right. */
BOTH(ubfm, SET(cpu->r[op->rn] << op->rm >> op->extra))
BOTH(sbfm, SET((int64_t)(cpu->r[op->rn] << op->rm) >> op->extra))
BOTH(movk, SET((cpu->r[op->rd] & ~(0xffffull << op->extra)) | op->imm))

HANDLER(set_imm) { cpu->r[op->rd] = op->imm; return next(cpu); }
HANDLER(adr) { cpu->r[op->rd] = cpu->pc + op->imm; return next(cpu); }
HANDLER(adrp) { cpu->r[op->rd] = (cpu->pc & ~0xfffull) + op->imm; return next(cpu); }

/* ---- Branches ---- */

static inline enum step_result branch_if(struct cpu *cpu, bool taken, const struct fast_op *op)
{
    cpu->pc += taken ? op->imm : 4;
    return STEP_OK;
}
HANDLER(b) { return branch_if(cpu, true, op); }
HANDLER(bl) { cpu->x[30] = cpu->pc + 4; return branch_if(cpu, true, op); }
HANDLER(b_eq) { return branch_if(cpu, cpu->z, op); }
HANDLER(b_ne) { return branch_if(cpu, !cpu->z, op); }
HANDLER(b_cond) { return branch_if(cpu, cond_holds(cpu, op->extra), op); }
HANDLER(cbz_x) { return branch_if(cpu, !cpu->r[op->rd], op); }
HANDLER(cbz_w) { return branch_if(cpu, !(uint32_t)cpu->r[op->rd], op); }
HANDLER(cbnz_x) { return branch_if(cpu, cpu->r[op->rd], op); }
HANDLER(cbnz_w) { return branch_if(cpu, (uint32_t)cpu->r[op->rd], op); }
HANDLER(tbz) { return branch_if(cpu, !(cpu->r[op->rd] >> op->extra & 1), op); }
HANDLER(tbnz) { return branch_if(cpu, cpu->r[op->rd] >> op->extra & 1, op); }
HANDLER(ret) { cpu->pc = mmu_branch_target(cpu, cpu->r[op->rn]); return STEP_OK; }

/* PACIASP, AUTIASP and so on */
HANDLER(pointer_authentication) { return pauth_hint(cpu, op->extra); }

/* Registers that the kernel reads all the time. With op->extra, from which level on. */
HANDLER(mrs_tpidr)
{
    if (UNLIKELY(cpu->el < op->extra))
        return general_branch(cpu, op);
    cpu->r[op->rd] = cpu->tpidr[op->extra];
    return next(cpu);
}
HANDLER(mrs_sp_el0)
{
    if (UNLIKELY(!cpu->el || !cpu->spsel))
        return general_branch(cpu, op);
    cpu->r[op->rd] = cpu->sp_el[0];
    return next(cpu);
}

HANDLER(mrs_tpidrro) { cpu->r[op->rd] = cpu->tpidrro; return next(cpu); }

/* DC ZVA, unless it traps, faults or fails a tag check. */
HANDLER(dc_zva)
{
    if (UNLIKELY((!cpu->el && !(cpu->sctlr[1] & SCTLR_DZE)) || (cpu->el < 2 && (cpu->hcr & HCR_TDZ)) ||
                 !mem_zero(cpu, cpu->r[op->rn] & ~63ull, 64, cpu->idx)))
        return general_branch(cpu, op);
    return next(cpu);
}

/* ---- Loads and stores of general registers ---- */

enum { R_ZERO = 31, R_UNUSED = 32, R_SP = 33 };
enum addressing { OFFSET, PRE, POST, INDEX, INDEX_W };

/* Where an access of this size goes in RAM, if the TLB knows and nothing needs checks. */
static inline uint8_t *ram(struct cpu *cpu, uint64_t va, unsigned size, unsigned align, bool write)
{
    struct tlb_entry *e = &cpu->tlb[cpu->idx][(va >> 12) & (TLB_SIZE - 1)];
    uint64_t tag = write ? e->tag_w : e->tag_r;
    unsigned off = va & PAGE_MASK_4K;

    if (UNLIKELY((va & (align - 1)) || off + size > 4096))
        return NULL;
    if (UNLIKELY(tag != (va & ~PAGE_MASK_4K)))
        return mem_checked(cpu, e, tag, va, size);
    return e->host + off;
}

/* The address, and what the base register becomes. Without RAM behind it, use the full code. */
#define ADDRESS(mode) \
    uint64_t base = cpu->r[op->rn], offset = op->imm, addr; \
    if (UNLIKELY(op->rn == R_SP && (base & 15))) \
        return general_ldst(cpu, op); \
    if ((mode) == INDEX) \
        offset = cpu->r[op->rm] << op->extra; \
    else if ((mode) == INDEX_W) \
        offset = (op->imm ? (uint64_t)(int32_t)cpu->r[op->rm] : (uint32_t)cpu->r[op->rm]) << op->extra; \
    addr = (mode) == POST ? base : base + offset;
#define WRITE_BACK(mode) if ((mode) == PRE || (mode) == POST) cpu->r[op->rn] = base + offset;

#define ONE_LOAD(name, type, to, mode) \
    HANDLER(name) \
    { \
        ADDRESS(mode) \
        const uint8_t *p = ram(cpu, addr, sizeof(type), sizeof(type), false); \
        type v; \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(&v, p, sizeof(v)); \
        WRITE_BACK(mode) \
        cpu->r[op->rd] = (to)v; \
        return next(cpu); \
    }
#define ONE_STORE(name, type, mode) \
    HANDLER(name) \
    { \
        ADDRESS(mode) \
        uint8_t *p = ram(cpu, addr, sizeof(type), sizeof(type), true); \
        type v = (type)cpu->r[op->rd]; \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(p, &v, sizeof(v)); \
        WRITE_BACK(mode) \
        return next(cpu); \
    }
#define MODES(macro, name, ...) \
    macro(name##_offset, __VA_ARGS__, OFFSET) macro(name##_pre, __VA_ARGS__, PRE) \
    macro(name##_post, __VA_ARGS__, POST) macro(name##_index, __VA_ARGS__, INDEX) \
    macro(name##_index_w, __VA_ARGS__, INDEX_W)
#define NAMES(name) { name##_offset, name##_pre, name##_post, name##_index, name##_index_w }

MODES(ONE_STORE, strb, uint8_t)
MODES(ONE_STORE, strh, uint16_t)
MODES(ONE_STORE, str_w, uint32_t)
MODES(ONE_STORE, str_x, uint64_t)
MODES(ONE_LOAD, ldrb, uint8_t, uint64_t)
MODES(ONE_LOAD, ldrh, uint16_t, uint64_t)
MODES(ONE_LOAD, ldr_w, uint32_t, uint64_t)
MODES(ONE_LOAD, ldr_x, uint64_t, uint64_t)
MODES(ONE_LOAD, ldrsb_x, int8_t, uint64_t)
MODES(ONE_LOAD, ldrsh_x, int16_t, uint64_t)
MODES(ONE_LOAD, ldrsw, int32_t, uint64_t)
MODES(ONE_LOAD, ldrsb_w, int8_t, uint32_t)
MODES(ONE_LOAD, ldrsh_w, int16_t, uint32_t)

/* By size and opc: store, load, load signed to 64 and to 32 bits. */
static fast_fn *const singles[4][4][5] = {
    { NAMES(strb), NAMES(ldrb), NAMES(ldrsb_x), NAMES(ldrsb_w) },
    { NAMES(strh), NAMES(ldrh), NAMES(ldrsh_x), NAMES(ldrsh_w) },
    { NAMES(str_w), NAMES(ldr_w), NAMES(ldrsw) },
    { NAMES(str_x), NAMES(ldr_x) },
};

#define PAIR_LOAD(name, type, mode) \
    HANDLER(name) \
    { \
        ADDRESS(mode) \
        const uint8_t *p = ram(cpu, addr, 2 * sizeof(type), sizeof(type), false); \
        type v[2]; \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(v, p, sizeof(v)); \
        cpu->r[op->rd] = v[0]; \
        cpu->r[op->rm] = v[1]; \
        WRITE_BACK(mode) \
        return next(cpu); \
    }
#define PAIR_STORE(name, type, mode) \
    HANDLER(name) \
    { \
        ADDRESS(mode) \
        uint8_t *p = ram(cpu, addr, 2 * sizeof(type), sizeof(type), true); \
        type v[2] = { (type)cpu->r[op->rd], (type)cpu->r[op->rm] }; \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(p, v, sizeof(v)); \
        WRITE_BACK(mode) \
        return next(cpu); \
    }
#define PAIR_MODES(macro, name, type) \
    macro(name##_offset, type, OFFSET) macro(name##_pre, type, PRE) macro(name##_post, type, POST)
#define PAIR_NAMES(name) { name##_offset, name##_pre, name##_post }

PAIR_MODES(PAIR_STORE, stp_w, uint32_t)
PAIR_MODES(PAIR_STORE, stp_x, uint64_t)
PAIR_MODES(PAIR_LOAD, ldp_w, uint32_t)
PAIR_MODES(PAIR_LOAD, ldp_x, uint64_t)

static fast_fn *const pairs[2][2][3] = {
    { PAIR_NAMES(stp_w), PAIR_NAMES(stp_x) }, { PAIR_NAMES(ldp_w), PAIR_NAMES(ldp_x) },
};

/* ---- Loads and stores of vector registers ---- */

HANDLER(general_vector) { return cpu_decode_exec(cpu, op->insn); }

/* Compilers and debuggers place 16-byte values freely, so these may be misaligned. */
static inline uint8_t *vector_ram(struct cpu *cpu, uint64_t va, unsigned size, unsigned align, bool write)
{
    if (UNLIKELY((va & (align - 1)) && cpu->sctlr[cpu->el ? cpu->el : 1] >> 1 & 1))
        return NULL;
    return ram(cpu, va, size, 1, write);
}

#define VECTOR_ADDRESS(mode) \
    if (UNLIKELY(!vectors_ready(cpu))) \
        return general_vector(cpu, op); \
    ADDRESS(mode)
#define VECTOR_LOAD(name, type, mode) \
    HANDLER(name) \
    { \
        VECTOR_ADDRESS(mode) \
        const uint8_t *p = vector_ram(cpu, addr, sizeof(type), sizeof(type), false); \
        union vreg v = { 0 }; \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(&v, p, sizeof(type)); \
        WRITE_BACK(mode) \
        cpu->vr[op->rd] = v; \
        return next(cpu); \
    }
#define VECTOR_STORE(name, type, mode) \
    HANDLER(name) \
    { \
        VECTOR_ADDRESS(mode) \
        uint8_t *p = vector_ram(cpu, addr, sizeof(type), sizeof(type), true); \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(p, &cpu->vr[op->rd], sizeof(type)); \
        WRITE_BACK(mode) \
        return next(cpu); \
    }
#define VECTOR_BOTH(name, type) \
    MODES(VECTOR_STORE, str_##name, type) MODES(VECTOR_LOAD, ldr_##name, type)
typedef unsigned __int128 quad;
VECTOR_BOTH(vb, uint8_t)
VECTOR_BOTH(vh, uint16_t)
VECTOR_BOTH(vs, uint32_t)
VECTOR_BOTH(vd, uint64_t)
VECTOR_BOTH(vq, quad)

/* By size, and whether it is a load. */
static fast_fn *const vectors[5][2][5] = {
    { NAMES(str_vb), NAMES(ldr_vb) }, { NAMES(str_vh), NAMES(ldr_vh) }, { NAMES(str_vs), NAMES(ldr_vs) },
    { NAMES(str_vd), NAMES(ldr_vd) }, { NAMES(str_vq), NAMES(ldr_vq) },
};

#define VECTOR_PAIR_LOAD(name, type, mode) \
    HANDLER(name) \
    { \
        VECTOR_ADDRESS(mode) \
        const uint8_t *p = vector_ram(cpu, addr, 2 * sizeof(type), sizeof(type), false); \
        union vreg a = { 0 }, b = { 0 }; \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(&a, p, sizeof(type)); \
        memcpy(&b, p + sizeof(type), sizeof(type)); \
        cpu->vr[op->rd] = a; \
        cpu->vr[op->rm] = b; \
        WRITE_BACK(mode) \
        return next(cpu); \
    }
#define VECTOR_PAIR_STORE(name, type, mode) \
    HANDLER(name) \
    { \
        VECTOR_ADDRESS(mode) \
        uint8_t *p = vector_ram(cpu, addr, 2 * sizeof(type), sizeof(type), true); \
        if (UNLIKELY(!p)) \
            return general_ldst(cpu, op); \
        memcpy(p, &cpu->vr[op->rd], sizeof(type)); \
        memcpy(p + sizeof(type), &cpu->vr[op->rm], sizeof(type)); \
        WRITE_BACK(mode) \
        return next(cpu); \
    }
PAIR_MODES(VECTOR_PAIR_STORE, stp_vs, uint32_t)
PAIR_MODES(VECTOR_PAIR_STORE, stp_vd, uint64_t)
PAIR_MODES(VECTOR_PAIR_STORE, stp_vq, quad)
PAIR_MODES(VECTOR_PAIR_LOAD, ldp_vs, uint32_t)
PAIR_MODES(VECTOR_PAIR_LOAD, ldp_vd, uint64_t)
PAIR_MODES(VECTOR_PAIR_LOAD, ldp_vq, quad)

static fast_fn *const vector_pairs[2][3][3] = {
    { PAIR_NAMES(stp_vs), PAIR_NAMES(stp_vd), PAIR_NAMES(stp_vq) },
    { PAIR_NAMES(ldp_vs), PAIR_NAMES(ldp_vd), PAIR_NAMES(ldp_vq) },
};

/* ---- Decoding ---- */

static uint8_t dest(unsigned r) { return (uint8_t)(r == 31 ? R_UNUSED : r); }
static uint8_t or_sp(unsigned r) { return (uint8_t)(r == 31 ? R_SP : r); }

#define PICK(name) (sf ? name##_x : name##_w)

/* These leave op->run alone for anything unusual, reserved encodings included. */
static void decode_dp_imm(struct fast_op *op, uint32_t insn)
{
    bool sf = bit(insn, 31);
    unsigned opc = bits(insn, 30, 29), width = sf ? 64 : 32;
    unsigned immr = bits(insn, 21, 16), imms = bits(insn, 15, 10), hw = bits(insn, 22, 21);
    uint64_t mask, unused;

    switch (bits(insn, 25, 23)) {
    case 0: case 1:
        op->imm = (uint64_t)sext((uint64_t)bits(insn, 23, 5) << 2 | opc, 21) << (sf ? 12 : 0);
        op->run = sf ? adrp : adr;
        break;
    case 2:
        op->imm = (uint64_t)bits(insn, 21, 10) << (bit(insn, 22) ? 12 : 0);
        op->rn = or_sp(op->rn);
        if (opc & 1) {
            op->run = opc & 2 ? PICK(subs_imm) : PICK(adds_imm);
        } else {
            op->rd = or_sp(bits(insn, 4, 0));
            op->imm = opc & 2 ? -op->imm : op->imm;
            op->run = PICK(add_imm);
        }
        break;
    case 4:
        if (!decode_bit_masks(bit(insn, 22), imms, immr, true, width, &mask, &unused))
            break;
        op->imm = mask;
        if (opc != 3)
            op->rd = or_sp(bits(insn, 4, 0));
        op->run = opc == 0 ? PICK(and_imm) : opc == 1 ? PICK(orr_imm) : opc == 2 ? PICK(eor_imm) : PICK(ands_imm);
        break;
    case 5:
        if (opc == 1 || (!sf && hw > 1))
            break;
        op->imm = (uint64_t)bits(insn, 20, 5) << (hw * 16);
        if (opc == 3) {
            if (op->rd == R_UNUSED)
                break;
            op->extra = (uint8_t)(hw * 16);
            op->run = PICK(movk);
        } else {
            op->imm = (opc ? op->imm : ~op->imm) & ones(width);
            op->run = set_imm;
        }
        break;
    case 6:
        if ((opc & 1) || opc == 3 || bit(insn, 22) != sf || (!sf && (immr > 31 || imms > 31)))
            break;
        op->rm = (uint8_t)(63 - imms);
        op->extra = (uint8_t)(imms >= immr ? 63 - imms + immr : 63 - imms - (width - immr));
        op->run = opc ? PICK(ubfm) : PICK(sbfm);
        break;
    }
}

static void decode_dp_reg(struct fast_op *op, uint32_t insn)
{
    bool sf = bit(insn, 31);
    unsigned opc = bits(insn, 30, 29), amount = bits(insn, 15, 10);
    static fast_fn *const logic[2][8] = {
        { and_reg_w, orr_reg_w, eor_reg_w, ands_reg_w, bic_reg_w, orn_reg_w, eon_reg_w, bics_reg_w },
        { and_reg_x, orr_reg_x, eor_reg_x, ands_reg_x, bic_reg_x, orn_reg_x, eon_reg_x, bics_reg_x },
    };

    if ((insn & 0x1fc00000) == 0x0a000000) {            /* logical, LSL */
        if (!sf && amount > 31)
            return;
        op->extra = (uint8_t)amount;
        op->run = logic[sf][bit(insn, 21) << 2 | opc];
    } else if ((insn & 0x1fe00000) == 0x0b000000) {     /* add and subtract, LSL */
        if (!sf && amount > 31)
            return;
        op->extra = (uint8_t)amount;
        op->run = opc == 0 ? PICK(add_reg) : opc == 1 ? PICK(adds_reg) : opc == 2 ? PICK(sub_reg) : PICK(subs_reg);
    } else if ((insn & 0x3fe00800) == 0x1a800000) {     /* conditional select */
        op->extra = (uint8_t)bits(insn, 15, 12);
        op->run = bit(insn, 30) ? (bit(insn, 10) ? PICK(csneg) : PICK(csinv))
                                : (bit(insn, 10) ? PICK(csinc) : PICK(csel));
    } else if ((insn & 0x7fe00000) == 0x1b000000) {     /* MADD, MSUB */
        op->extra = (uint8_t)bits(insn, 14, 10);
        op->run = bit(insn, 15) ? PICK(msub) : PICK(madd);
    }
}

static void decode_branch(struct fast_op *op, uint32_t insn)
{
    unsigned rt = bits(insn, 4, 0);

    op->rd = (uint8_t)rt;                               /* only read */
    if ((insn & 0x7c000000) == 0x14000000) {
        op->imm = (uint64_t)sext(bits(insn, 25, 0), 26) * 4;
        op->run = bit(insn, 31) ? bl : b;
    } else if ((insn & 0xff000000) == 0x54000000) {
        op->imm = (uint64_t)sext(bits(insn, 23, 5), 19) * 4;
        op->extra = (uint8_t)bits(insn, 3, 0);
        op->run = op->extra == 0 ? b_eq : op->extra == 1 ? b_ne : b_cond;
    } else if ((insn & 0x7e000000) == 0x34000000) {
        op->imm = (uint64_t)sext(bits(insn, 23, 5), 19) * 4;
        op->run = bit(insn, 24) ? (bit(insn, 31) ? cbnz_x : cbnz_w) : (bit(insn, 31) ? cbz_x : cbz_w);
    } else if ((insn & 0x7e000000) == 0x36000000) {
        op->imm = (uint64_t)sext(bits(insn, 18, 5), 14) * 4;
        op->extra = (uint8_t)(bit(insn, 31) << 5 | bits(insn, 23, 19));
        op->run = bit(insn, 24) ? tbnz : tbz;
    } else if ((insn & 0xfffffc1f) == 0xd65f0000) {
        op->run = ret;
    } else if ((insn & 0xffffff1f) == 0xd503231f) {
        op->extra = (uint8_t)bits(insn, 11, 5);
        op->run = pointer_authentication;
    } else if ((insn & ~31u) == 0xd53bd040 || (insn & ~31u) == 0xd538d080 || (insn & ~31u) == 0xd53cd040) {
        op->rd = dest(rt);
        op->extra = bits(insn, 18, 16) == 3 ? 0 : bits(insn, 18, 16) == 0 ? 1 : 2;
        op->run = mrs_tpidr;
    } else if ((insn & ~31u) == 0xd5384100) {
        op->rd = dest(rt);
        op->run = mrs_sp_el0;
    } else if ((insn & ~31u) == 0xd53bd060) {
        op->rd = dest(rt);
        op->run = mrs_tpidrro;
    } else if ((insn & ~31u) == 0xd50b7420) {
        op->rn = (uint8_t)rt;
        op->run = dc_zva;
    }
}

static void decode_ldst(struct fast_op *op, uint32_t insn)
{
    unsigned size = bits(insn, 31, 30), opc = bits(insn, 23, 22), rt = bits(insn, 4, 0);
    unsigned rn = bits(insn, 9, 5), type = bits(insn, 11, 10), rt2 = bits(insn, 14, 10);
    enum addressing mode;

    op->rn = or_sp(rn);
    if ((insn & 0x3e000000) == 0x28000000) {            /* pairs */
        static const enum addressing modes[] = { OFFSET, POST, OFFSET, PRE };
        bool load = bit(insn, 22);

        mode = modes[bits(insn, 24, 23)];
        if ((size & 1) || size == 3 || (load && rt == rt2) ||
            (mode != OFFSET && rn != 31 && (rt == rn || rt2 == rn)))
            return;
        op->imm = (uint64_t)sext(bits(insn, 21, 15), 7) * (size ? 8 : 4);
        op->rd = load ? dest(rt) : (uint8_t)rt;
        op->rm = load ? dest(rt2) : (uint8_t)rt2;
        op->run = pairs[load][size == 2][mode];
        return;
    }
    if ((insn & 0x3e000000) != 0x38000000)
        return;
    if (bit(insn, 24)) {
        mode = OFFSET;
        op->imm = (uint64_t)bits(insn, 21, 10) << size;
    } else if (!bit(insn, 21)) {
        if (type == 2)                                  /* LDTR and STTR */
            return;
        mode = type == 0 ? OFFSET : type == 1 ? POST : PRE;
        op->imm = (uint64_t)sext(bits(insn, 20, 12), 9);
        if (mode != OFFSET && rn == rt && rn != 31)
            return;
    } else if (type == 2 && bit(insn, 14)) {
        mode = bit(insn, 13) ? INDEX : INDEX_W;
        op->imm = bit(insn, 15);                        /* signed */
        op->extra = (uint8_t)(bit(insn, 12) ? size : 0);
    } else {
        return;
    }
    if (!singles[size][opc][0])                         /* reserved, or a prefetch */
        return;
    op->rd = opc ? dest(rt) : (uint8_t)rt;
    op->run = singles[size][opc][mode];
}

/* The same with vector registers. */
static void decode_vector_ldst(struct fast_op *op, uint32_t insn)
{
    unsigned size = bits(insn, 31, 30), type = bits(insn, 11, 10), rt = bits(insn, 4, 0), rt2 = bits(insn, 14, 10);
    bool load = bit(insn, 22);
    enum addressing mode;

    op->rn = or_sp(bits(insn, 9, 5));
    op->rd = (uint8_t)rt;
    if ((insn & 0x3e000000) == 0x2c000000) {
        static const enum addressing modes[] = { OFFSET, POST, OFFSET, PRE };

        mode = modes[bits(insn, 24, 23)];
        if (size == 3 || (load && rt == rt2))
            return;
        op->imm = (uint64_t)sext(bits(insn, 21, 15), 7) * (4u << size);
        op->rm = (uint8_t)rt2;
        op->run = vector_pairs[load][size][mode];
        return;
    }
    if ((insn & 0x3e000000) != 0x3c000000)
        return;
    if (bit(insn, 23)) {
        if (size)
            return;
        size = 4;
    }
    if (bit(insn, 24)) {
        mode = OFFSET;
        op->imm = (uint64_t)bits(insn, 21, 10) << size;
    } else if (!bit(insn, 21)) {
        if (type == 2)
            return;
        mode = type == 0 ? OFFSET : type == 1 ? POST : PRE;
        op->imm = (uint64_t)sext(bits(insn, 20, 12), 9);
    } else if (type == 2 && bit(insn, 14)) {
        mode = bit(insn, 13) ? INDEX : INDEX_W;
        op->imm = bit(insn, 15);
        op->extra = (uint8_t)(bit(insn, 12) ? size : 0);
    } else {
        return;
    }
    op->run = vectors[size][load][mode];
}

#ifdef G6_HOST_SIMD
static bool host_simd(void)
{
    static int8_t known;                /* finding out takes long */
    int8_t is = __atomic_load_n(&known, __ATOMIC_RELAXED);

    if (!is) {
        is = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("aes") ? 1 : -1;
        __atomic_store_n(&known, is, __ATOMIC_RELAXED);
    }
    return is > 0;
}
#endif

void fast_decode(struct fast_op *op, uint32_t insn)
{
    *op = (struct fast_op){
        .insn = insn, .run = general, .rd = dest(bits(insn, 4, 0)), .rn = (uint8_t)bits(insn, 9, 5),
        .rm = (uint8_t)bits(insn, 20, 16),
    };
    switch (bits(insn, 28, 25)) {
    case 0x8: case 0x9:
        op->run = general_dp_imm;
        decode_dp_imm(op, insn);
        break;
    case 0xa: case 0xb:
        op->run = general_branch;
        decode_branch(op, insn);
        break;
    case 0x4: case 0xc:                                 /* no SIMD registers */
        decode_ldst(op, insn);
        break;
    case 0x6: case 0xe:
        decode_vector_ldst(op, insn);
        break;
#ifdef G6_HOST_SIMD
    case 0x7: case 0xf:
        if (host_simd())
            fast_decode_simd(op, insn, op->rd);
        break;
#endif
    case 0x5: case 0xd:
        op->run = general_dp_reg;
        decode_dp_reg(op, insn);
        break;
    }
}

struct fast_op *fast_page(const uint8_t *host)
{
    /* Pages may share a table, as every entry says which instruction it is for. */
    static _Thread_local struct fast_op *pages[1024];
    uintptr_t n = (uintptr_t)host >> 12;
    struct fast_op **page = &pages[(n ^ n >> 10) % 1024];

    if (!*page) {
        *page = malloc(1024 * sizeof(**page));
        if (!*page)
            abort();
        for (unsigned i = 0; i < 1024; i++)
            fast_decode(&(*page)[i], 0);
    }
    return *page;
}
