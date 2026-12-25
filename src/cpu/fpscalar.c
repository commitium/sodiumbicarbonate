/* Scalar floating point: conversions, arithmetic, compares and moves. */
#include "cpu/internal.h"
#include "cpu/simd.h"

static uint64_t get(const struct cpu *cpu, unsigned r, enum fp_format f)
{
    return cpu->vr[r].d[0] & ones(fp_width(f));
}

static enum step_result put(struct cpu *cpu, unsigned r, enum fp_format f, uint64_t v)
{
    cpu->vr[r] = (union vreg){ .d[0] = v & ones(fp_width(f)) };
    cpu->pc += 4;
    return STEP_OK;
}

static uint64_t neg(enum fp_format f, uint64_t v)
{
    return v ^ 1ull << (fp_width(f) - 1);
}

static enum step_result to_gpr(struct cpu *cpu, unsigned r, bool sf, uint64_t v)
{
    set_zr(cpu, r, sf, v);
    cpu->pc += 4;
    return STEP_OK;
}

static void set_compare_flags(struct cpu *cpu, enum fp_order o)
{
    cpu->n = o == FP_LT;
    cpu->z = o == FP_EQ;
    cpu->c = o != FP_LT;
    cpu->v = o == FP_UNORDERED;
}

static enum step_result fp_int(struct cpu *cpu, uint32_t insn, enum fp_format f)
{
    static const enum fp_round modes[] = { RM_NEAREST, RM_PLUS, RM_MINUS, RM_ZERO };
    bool sf = bit(insn, 31);
    unsigned type = bits(insn, 23, 22), rmode = bits(insn, 20, 19), op = bits(insn, 18, 16);
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5), width = sf ? 64 : 32;

    if (op == 6 && rmode == 3 && type == 1 && !sf) {        /* FJCVTZS */
        bool z;
        uint32_t v = fp_to_int_js(cpu->vr[rn].d[0], &z, &cpu->fp);

        cpu->n = cpu->c = cpu->v = false;
        cpu->z = z;
        return to_gpr(cpu, rd, false, v);
    }
    if (op >= 6 && rmode == 1 && type == 2 && sf) {         /* FMOV Vn.D[1] */
        if (op == 6)
            return to_gpr(cpu, rd, true, cpu->vr[rn].d[1]);
        cpu->vr[rd] = (union vreg){ .d = { cpu->vr[rd].d[0], reg_zr(cpu, rn) } };
        cpu->pc += 4;
        return STEP_OK;
    }
    if (type == 2)
        return STEP_UNDEF;
    if (op >= 6) {                                          /* FMOV */
        if (rmode || (f != FP_HALF && sf != (f == FP_DOUBLE)))
            return STEP_UNDEF;
        if (op == 6)
            return to_gpr(cpu, rd, sf, get(cpu, rn, f));
        return put(cpu, rd, f, reg_zr(cpu, rn));
    }
    if (op < 2)
        return to_gpr(cpu, rd, sf, fp_to_int(f, get(cpu, rn, f), 0, width, op, modes[rmode],
                                             &cpu->fp));
    if (rmode)
        return STEP_UNDEF;
    if (op < 4)
        return put(cpu, rd, f, fp_from_int(f, reg_zr(cpu, rn), 0, width, op & 1, &cpu->fp));
    return to_gpr(cpu, rd, sf, fp_to_int(f, get(cpu, rn, f), 0, width, op & 1, RM_AWAY,
                                         &cpu->fp));
}

static enum step_result fp_fixed(struct cpu *cpu, uint32_t insn, enum fp_format f)
{
    bool sf = bit(insn, 31);
    unsigned scale = bits(insn, 15, 10), fbits = 64 - scale, width = sf ? 64 : 32;
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5);

    if (!sf && scale < 32)
        return STEP_UNDEF;
    switch (bits(insn, 20, 16)) {
    case 0x02: case 0x03:
        return put(cpu, rd, f, fp_from_int(f, reg_zr(cpu, rn), fbits, width, bit(insn, 16),
                                           &cpu->fp));
    case 0x18: case 0x19:
        return to_gpr(cpu, rd, sf, fp_to_int(f, get(cpu, rn, f), fbits, width, bit(insn, 16),
                                             RM_ZERO, &cpu->fp));
    }
    return STEP_UNDEF;
}

static enum step_result fp_one(struct cpu *cpu, uint32_t insn, enum fp_format f)
{
    unsigned rd = bits(insn, 4, 0), op = bits(insn, 20, 15);
    uint64_t a = get(cpu, bits(insn, 9, 5), f);
    struct fp_state *st = &cpu->fp;
    enum fp_format to;

    switch (op) {
    case 0x00: return put(cpu, rd, f, a);
    case 0x01: return put(cpu, rd, f, a & (ones(fp_width(f)) >> 1));
    case 0x02: return put(cpu, rd, f, neg(f, a));
    case 0x03: return put(cpu, rd, f, fp_sqrt(f, a, st));
    case 0x04: case 0x05: case 0x07:
        to = op == 4 ? FP_SINGLE : op == 5 ? FP_DOUBLE : FP_HALF;
        if (to == f)
            return STEP_UNDEF;
        return put(cpu, rd, to, fp_convert(to, f, a, st));
    case 0x06:                              /* BFCVT */
        if (f != FP_DOUBLE)
            return STEP_UNDEF;
        a = get(cpu, bits(insn, 9, 5), FP_SINGLE);
        return put(cpu, rd, FP_HALF, fp_convert(FP_BFLOAT, FP_SINGLE, a, st));
    case 0x08: return put(cpu, rd, f, fp_round_int(f, a, RM_NEAREST, false, st));
    case 0x09: return put(cpu, rd, f, fp_round_int(f, a, RM_PLUS, false, st));
    case 0x0a: return put(cpu, rd, f, fp_round_int(f, a, RM_MINUS, false, st));
    case 0x0b: return put(cpu, rd, f, fp_round_int(f, a, RM_ZERO, false, st));
    case 0x0c: return put(cpu, rd, f, fp_round_int(f, a, RM_AWAY, false, st));
    case 0x0e: return put(cpu, rd, f, fp_round_int(f, a, st->rm, true, st));
    case 0x0f: return put(cpu, rd, f, fp_round_int(f, a, st->rm, false, st));
    case 0x10: case 0x11: case 0x12: case 0x13:     /* FRINT32Z/X, FRINT64Z/X */
        if (f == FP_HALF)
            return STEP_UNDEF;
        return put(cpu, rd, f, fp_round_int_n(f, a, op & 1 ? st->rm : RM_ZERO,
                                              op & 2 ? 64 : 32, st));
    }
    return STEP_UNDEF;
}

static enum step_result fp_two(struct cpu *cpu, uint32_t insn, enum fp_format f)
{
    unsigned rd = bits(insn, 4, 0);
    uint64_t a = get(cpu, bits(insn, 9, 5), f), b = get(cpu, bits(insn, 20, 16), f), r;
    struct fp_state *st = &cpu->fp;

    switch (bits(insn, 15, 12)) {
    case 0: r = fp_mul(f, a, b, st); break;
    case 1: r = fp_div(f, a, b, st); break;
    case 2: r = fp_add(f, a, b, st); break;
    case 3: r = fp_sub(f, a, b, st); break;
    case 4: r = fp_max(f, a, b, st); break;
    case 5: r = fp_min(f, a, b, st); break;
    case 6: r = fp_maxnm(f, a, b, st); break;
    case 7: r = fp_minnm(f, a, b, st); break;
    case 8: r = neg(f, fp_mul(f, a, b, st)); break;
    default: return STEP_UNDEF;
    }
    return put(cpu, rd, f, r);
}

enum step_result exec_fp_scalar(struct cpu *cpu, uint32_t insn)
{
    static const enum fp_format formats[] = { FP_SINGLE, FP_DOUBLE, FP_SINGLE, FP_HALF };
    unsigned type = bits(insn, 23, 22);
    enum fp_format f = formats[type];
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5), rm = bits(insn, 20, 16);

    if (bit(insn, 29))                      /* S must be zero */
        return STEP_UNDEF;
    if ((insn & 0x5f20fc00) == 0x1e200000)
        return fp_int(cpu, insn, f);
    if (type == 2)
        return STEP_UNDEF;
    if ((insn & 0x5f200000) == 0x1e000000)
        return fp_fixed(cpu, insn, f);
    if (bit(insn, 31))
        return STEP_UNDEF;
    if ((insn & 0x5f000000) == 0x1f000000) {
        uint64_t a = get(cpu, rn, f), b = get(cpu, rm, f), c = get(cpu, bits(insn, 14, 10), f);
        bool o1 = bit(insn, 21), o0 = bit(insn, 15);

        return put(cpu, rd, f, fp_muladd(f, o1 ? neg(f, c) : c, o1 != o0 ? neg(f, a) : a, b,
                                         &cpu->fp));
    }
    if ((insn & 0x5f207c00) == 0x1e204000)
        return fp_one(cpu, insn, f);
    if ((insn & 0x5f203c00) == 0x1e202000) {
        unsigned op2 = bits(insn, 4, 0);

        if (bits(insn, 15, 14) || (op2 & 7))
            return STEP_UNDEF;
        set_compare_flags(cpu, fp_compare(f, get(cpu, rn, f), op2 & 8 ? 0 : get(cpu, rm, f),
                                          op2 & 16, &cpu->fp));
        cpu->pc += 4;
        return STEP_OK;
    }
    if ((insn & 0x5f201c00) == 0x1e201000) {
        if (rn)
            return STEP_UNDEF;
        return put(cpu, rd, f, fp_expand_imm(f, bits(insn, 20, 13)));
    }
    switch (bits(insn, 11, 10)) {
    case 1:                                 /* FCCMP, FCCMPE */
        if (cond_holds(cpu, bits(insn, 15, 12))) {
            set_compare_flags(cpu, fp_compare(f, get(cpu, rn, f), get(cpu, rm, f),
                                              bit(insn, 4), &cpu->fp));
        } else {
            cpu->n = bit(insn, 3);
            cpu->z = bit(insn, 2);
            cpu->c = bit(insn, 1);
            cpu->v = bit(insn, 0);
        }
        cpu->pc += 4;
        return STEP_OK;
    case 2:
        return fp_two(cpu, insn, f);
    case 3:                                 /* FCSEL */
        return put(cpu, rd, f, get(cpu, cond_holds(cpu, bits(insn, 15, 12)) ? rn : rm, f));
    }
    return STEP_UNDEF;
}
