/* Integer loads and stores. */
#include "cpu/internal.h"

/*
 * The MMU is off, so all data memory behaves as Device memory and unaligned
 * accesses fault, as on hardware.
 */
static bool access_mem(struct cpu *cpu, uint64_t addr, unsigned size,
                       bool load, uint64_t *value)
{
    const char *reason;

    if (addr & (size - 1))
        reason = "unaligned access";
    else if (load ? bus_read(cpu->bus, addr, size, value)
                  : bus_write(cpu->bus, addr, size, *value))
        return true;
    else
        reason = load ? "load from unmapped address" : "store to unmapped address";
    cpu->fault_addr = addr;
    cpu->fault_reason = reason;
    return false;
}

static enum step_result literal(struct cpu *cpu, uint32_t insn)
{
    unsigned opc = bits(insn, 31, 30), rt = bits(insn, 4, 0);
    uint64_t addr = cpu->pc + (uint64_t)(sext(bits(insn, 23, 5), 19) * 4);
    uint64_t v;

    if (opc != 3) {     /* 3 is PRFM */
        if (!access_mem(cpu, addr, opc == 1 ? 8 : 4, true, &v))
            return STEP_FAULT;
        if (opc == 2)
            v = (uint64_t)sext(v, 32);
        set_zr(cpu, rt, true, v);
    }
    cpu->pc += 4;
    return STEP_OK;
}

static enum step_result pair(struct cpu *cpu, uint32_t insn)
{
    unsigned opc = bits(insn, 31, 30), mode = bits(insn, 24, 23);
    bool load = bit(insn, 22);
    unsigned rt = bits(insn, 4, 0), rn = bits(insn, 9, 5), rt2 = bits(insn, 14, 10);
    bool ldpsw = opc == 1;
    bool writeback = mode & 1;
    unsigned size = opc == 2 ? 8 : 4;
    uint64_t offset = (uint64_t)sext(bits(insn, 21, 15), 7) * size;
    uint64_t base, addr, v1, v2;

    /* opc 1 without L is STGP (MTE), and there is no non-temporal LDPSW. */
    if (opc == 3 || (ldpsw && (!load || mode == 0)))
        return STEP_UNDEF;
    /* CONSTRAINED UNPREDICTABLE forms: stop rather than guess. */
    if ((load && rt == rt2) || (writeback && rn != 31 && (rt == rn || rt2 == rn)))
        return STEP_UNDEF;

    base = reg_sp(cpu, rn);
    addr = mode == 1 ? base : base + offset;
    v1 = reg_zr(cpu, rt);
    v2 = reg_zr(cpu, rt2);
    if (!access_mem(cpu, addr, size, load, &v1) ||
        !access_mem(cpu, addr + size, size, load, &v2))
        return STEP_FAULT;
    if (load) {
        if (ldpsw) {
            v1 = (uint64_t)sext(v1, 32);
            v2 = (uint64_t)sext(v2, 32);
        }
        set_zr(cpu, rt, true, v1);
        set_zr(cpu, rt2, true, v2);
    }
    if (writeback)
        set_sp(cpu, rn, true, base + offset);
    cpu->pc += 4;
    return STEP_OK;
}

static enum step_result single(struct cpu *cpu, uint32_t insn)
{
    unsigned size = bits(insn, 31, 30), opc = bits(insn, 23, 22);
    unsigned rt = bits(insn, 4, 0), rn = bits(insn, 9, 5);
    unsigned bytes = 1u << size;
    bool writeback = false, post = false, prefetch_ok = true;
    uint64_t base = reg_sp(cpu, rn), offset, addr, v;

    if (bit(insn, 24)) {                        /* unsigned scaled immediate */
        offset = (uint64_t)bits(insn, 21, 10) << size;
    } else if (!bit(insn, 21)) {                /* signed 9-bit immediate */
        unsigned type = bits(insn, 11, 10);

        offset = (uint64_t)sext(bits(insn, 20, 12), 9);
        if (type == 2)                          /* LDTR/STTR need EL0: M3 */
            return STEP_UNDEF;
        writeback = type & 1;
        post = type == 1;
        prefetch_ok = type == 0;                /* PRFUM */
    } else if (bits(insn, 11, 10) == 2) {       /* register offset */
        unsigned option = bits(insn, 15, 13);
        uint64_t m = reg_zr(cpu, bits(insn, 20, 16));

        if (!(option & 2))
            return STEP_UNDEF;
        if (!(option & 1))                      /* UXTW or SXTW */
            m = option & 4 ? (uint64_t)sext(m, 32) : (uint32_t)m;
        offset = m << (bit(insn, 12) ? size : 0);
    } else {
        return STEP_UNDEF;                      /* atomics (M2), PAC loads (M6) */
    }

    if (size == 3 && opc == 2) {                /* prefetch: a hint */
        if (!prefetch_ok)
            return STEP_UNDEF;
        cpu->pc += 4;
        return STEP_OK;
    }
    if (opc == 3 && size >= 2)
        return STEP_UNDEF;
    if (writeback && rn == rt && rn != 31)
        return STEP_UNDEF;

    addr = post ? base : base + offset;
    v = reg_zr(cpu, rt);
    if (!access_mem(cpu, addr, bytes, opc != 0, &v))
        return STEP_FAULT;
    if (opc == 1) {
        set_zr(cpu, rt, true, v);
    } else if (opc >= 2) {                      /* sign-extend to 64 or 32 bits */
        set_zr(cpu, rt, opc == 2, (uint64_t)sext(v, 8 * bytes));
    }
    if (writeback)
        set_sp(cpu, rn, true, base + offset);
    cpu->pc += 4;
    return STEP_OK;
}

/* LDAR, STLR, LDLAR, STLLR. One core, so ordering needs no extra work. */
static enum step_result ordered(struct cpu *cpu, uint32_t insn)
{
    unsigned bytes = 1u << bits(insn, 31, 30);
    bool load = bit(insn, 22);
    unsigned rt = bits(insn, 4, 0);
    uint64_t addr = reg_sp(cpu, bits(insn, 9, 5));
    uint64_t v = reg_zr(cpu, rt);

    if (!access_mem(cpu, addr, bytes, load, &v))
        return STEP_FAULT;
    if (load)
        set_zr(cpu, rt, true, v);
    cpu->pc += 4;
    return STEP_OK;
}

enum step_result exec_ldst(struct cpu *cpu, uint32_t insn)
{
    if (bit(insn, 26))
        return STEP_UNDEF;                      /* SIMD/FP: M2 */
    if ((insn & 0x3b000000) == 0x18000000)
        return literal(cpu, insn);
    if ((insn & 0x3a000000) == 0x28000000)
        return pair(cpu, insn);
    if ((insn & 0x3a000000) == 0x38000000)
        return single(cpu, insn);
    /* o2 = 1, o1 = 0, Rs and Rt2 all ones. Exclusives and CAS are M2. */
    if ((insn & 0x3fbf7c00) == 0x089f7c00)
        return ordered(cpu, insn);
    return STEP_UNDEF;
}
