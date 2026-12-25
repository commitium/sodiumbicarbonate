/* SVE floating point. */
#include "cpu/sve.h"

#define FP2(name, expr)                                                                 \
    static uint64_t name(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)           \
    { enum fp_format f = fmt_w(w); struct fp_state *st = &cpu->fp; (void)f; (void)st; return expr; }
#define FP1(name, expr)                                                                 \
    static uint64_t name(struct cpu *cpu, uint64_t a, unsigned w)                       \
    { enum fp_format f = fmt_w(w); struct fp_state *st = &cpu->fp; (void)f; (void)st; return expr; }
#define FP3(name, expr)                                                                 \
    static uint64_t name(struct cpu *cpu, uint64_t acc, uint64_t a, uint64_t b, unsigned w) \
    { enum fp_format f = fmt_w(w); struct fp_state *st = &cpu->fp; return expr; }
#define FPC(name, expr)                                                                 \
    static bool name(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)               \
    { enum fp_format f = fmt_w(w); struct fp_state *st = &cpu->fp; return expr; }

/* Every size but bytes */
#define FP_SIZES 0xe

static enum fp_format fmt_w(unsigned w)
{
    return w == 16 ? FP_HALF : w == 32 ? FP_SINGLE : FP_DOUBLE;
}

static union vreg *zd(struct cpu *cpu, uint32_t insn) { return &cpu->vr[bits(insn, 4, 0)]; }
static union vreg zn(const struct cpu *cpu, uint32_t insn) { return cpu->vr[bits(insn, 9, 5)]; }
static union vreg zm(const struct cpu *cpu, uint32_t insn) { return cpu->vr[bits(insn, 20, 16)]; }

/* ---- Two operands ---- */

FP2(f_add, fp_add(f, a, b, st))
FP2(f_sub, fp_sub(f, a, b, st))
FP2(f_subr, fp_sub(f, b, a, st))
FP2(f_mul, fp_mul(f, a, b, st))
FP2(f_mulx, fp_mulx(f, a, b, st))
FP2(f_div, fp_div(f, a, b, st))
FP2(f_divr, fp_div(f, b, a, st))
FP2(f_maxnm, fp_maxnm(f, a, b, st))
FP2(f_minnm, fp_minnm(f, a, b, st))
FP2(f_max, fp_max(f, a, b, st))
FP2(f_min, fp_min(f, a, b, st))
FP2(f_abd, fabs_bits(f, fp_sub(f, a, b, st)))
FP2(f_scale, fp_scale(f, a, sext(b, w), st))
FP2(f_recps, fp_recps(f, a, b, st))
FP2(f_rsqrts, fp_rsqrts(f, a, b, st))

/* FTSMUL: a square with the sign that bit 0 of b gives, unless it is a NaN. */
static uint64_t f_tsmul(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)
{
    enum fp_format f = fmt_w(w);
    uint64_t infinity = f == FP_HALF ? 0x7c00 : f == FP_SINGLE ? 0x7f800000 : 0x7ffull << 52;
    uint64_t r = fp_mul(f, a, a, &cpu->fp);

    return fabs_bits(f, r) > infinity ? r : fabs_bits(f, r) | (b & 1) << (w - 1);
}

static const struct sve_op pred_ops[] = {
    { "fadd", { f_add }, FP_SIZES, 0 }, { "fsub", { f_sub }, FP_SIZES, 0 },
    { "fsubr", { f_subr }, FP_SIZES, 0 }, { "fmul", { f_mul }, FP_SIZES, 0 },
    { "fmulx", { f_mulx }, FP_SIZES, 0 }, { "fdiv", { f_div }, FP_SIZES, 0 },
    { "fdivr", { f_divr }, FP_SIZES, 0 }, { "fmaxnm", { f_maxnm }, FP_SIZES, 0 },
    { "fminnm", { f_minnm }, FP_SIZES, 0 }, { "fmax", { f_max }, FP_SIZES, 0 },
    { "fmin", { f_min }, FP_SIZES, 0 }, { "fabd", { f_abd }, FP_SIZES, 0 },
    { "fscale", { f_scale }, FP_SIZES, 0 }, { NULL }
};

static enum step_result pred_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = zd(cpu, insn), m = zn(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->binary(cpu, el(d, es, i), el(&m, es, i), 8u << es));
    return STEP_OK;
}

/* The second operand is 0.5 or 1.0; for FMUL 0.5 or 2.0; for the last ones 0.0 or 1.0. */
static enum step_result pred_immediate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = zd(cpu, insn);
    uint64_t imm;

    if (!es)
        return STEP_UNDEF;
    if (op->binary == f_add || op->binary == f_sub || op->binary == f_subr)
        imm = fp_expand_imm(fmt_of(es), bit(insn, 5) ? 0x70 : 0x60);
    else if (op->binary == f_mul)
        imm = fp_expand_imm(fmt_of(es), bit(insn, 5) ? 0x00 : 0x60);
    else
        imm = bit(insn, 5) ? fp_expand_imm(fmt_of(es), 0x70) : 0;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->binary(cpu, el(d, es, i), imm, 8u << es));
    return STEP_OK;
}

static enum step_result pred_pairs(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = zd(cpu, insn), n = *d, m = zn(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++) {
        const union vreg *v = i & 1 ? &m : &n;

        if (active(pg, es, i))
            put(d, es, i, op->binary(cpu, el(v, es, i & ~1u), el(v, es, i | 1), 8u << es));
    }
    return STEP_OK;
}
static const struct sve_op pair_ops[] = {
    { "faddp", { f_add } }, { "fmaxnmp", { f_maxnm } }, { "fminnmp", { f_minnm } },
    { "fmaxp", { f_max } }, { "fminp", { f_min } }, { NULL }
};

static enum step_result vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg r = { 0 }, n = zn(cpu, insn), m = zm(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, op->binary(cpu, el(&n, es, i), el(&m, es, i), 8u << es));
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op vector_ops[] = {
    { "fadd", { f_add } }, { "fsub", { f_sub } }, { "fmul", { f_mul } }, { "frecps", { f_recps } },
    { "frsqrts", { f_rsqrts } }, { "ftsmul", { f_tsmul } }, { NULL }
};

/* ---- One operand ---- */

FP1(f_rintn, fp_round_int(f, a, RM_NEAREST, false, st))
FP1(f_rintp, fp_round_int(f, a, RM_PLUS, false, st))
FP1(f_rintm, fp_round_int(f, a, RM_MINUS, false, st))
FP1(f_rintz, fp_round_int(f, a, RM_ZERO, false, st))
FP1(f_rinta, fp_round_int(f, a, RM_AWAY, false, st))
FP1(f_rintx, fp_round_int(f, a, st->rm, true, st))
FP1(f_rinti, fp_round_int(f, a, st->rm, false, st))
FP1(f_recpx, fp_recpx(f, a, st))
FP1(f_sqrt, fp_sqrt(f, a, st))
FP1(f_logb, fp_logb(f, a, st))
FP1(f_recpe, fp_recpe(f, a, st))
FP1(f_rsqrte, fp_rsqrte(f, a, st))

static const struct sve_op unary_ops[] = {
    { "frintn", { .unary = f_rintn } }, { "frintp", { .unary = f_rintp } },
    { "frintm", { .unary = f_rintm } }, { "frintz", { .unary = f_rintz } },
    { "frinta", { .unary = f_rinta } }, { "frintx", { .unary = f_rintx } },
    { "frinti", { .unary = f_rinti } }, { "frecpx", { .unary = f_recpx } },
    { "fsqrt", { .unary = f_sqrt } }, { "flogb", { .unary = f_logb }, 0, 1 }, { NULL }
};

static enum step_result pred_unary(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = op->arg ? bits(insn, 18, 17) : bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = zd(cpu, insn), n = zn(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->unary(cpu, el(&n, es, i), 8u << es));
    return STEP_OK;
}

/* The fractions of 2^(i/32) and 2^(i/64) for FEXPA. */
static const uint16_t exp_half[32] = {
    0x000, 0x016, 0x02d, 0x045, 0x05d, 0x075, 0x08e, 0x0a8, 0x0c2, 0x0dc, 0x0f8, 0x114,
    0x130, 0x14d, 0x16b, 0x189, 0x1a8, 0x1c8, 0x1e8, 0x209, 0x22b, 0x24e, 0x271, 0x295,
    0x2ba, 0x2e0, 0x306, 0x32e, 0x356, 0x37f, 0x3a9, 0x3d4,
};
static const uint32_t exp_single[64] = {
    0x000000, 0x0164d2, 0x02cd87, 0x043a29, 0x05aac3, 0x071f62, 0x08980f, 0x0a14d5, 0x0b95c2,
    0x0d1adf, 0x0ea43a, 0x1031dc, 0x11c3d3, 0x135a2b, 0x14f4f0, 0x16942d, 0x1837f0, 0x19e046,
    0x1b8d3a, 0x1d3eda, 0x1ef532, 0x20b051, 0x227043, 0x243516, 0x25fed7, 0x27cd94, 0x29a15b,
    0x2b7a3a, 0x2d583f, 0x2f3b79, 0x3123f6, 0x3311c4, 0x3504f3, 0x36fd92, 0x38fbaf, 0x3aff5b,
    0x3d08a4, 0x3f179a, 0x412c4d, 0x4346cd, 0x45672a, 0x478d75, 0x49b9be, 0x4bec15, 0x4e248c,
    0x506334, 0x52a81e, 0x54f35b, 0x5744fd, 0x599d16, 0x5bfbb8, 0x5e60f5, 0x60ccdf, 0x633f89,
    0x65b907, 0x68396a, 0x6ac0c7, 0x6d4f30, 0x6fe4ba, 0x728177, 0x75257d, 0x77d0df, 0x7a83b3,
    0x7d3e0c,
};
static const uint64_t exp_double[64] = {
    0x0000000000000, 0x02c9a3e778061, 0x059b0d3158574, 0x0874518759bc8, 0x0b5586cf9890f,
    0x0e3ec32d3d1a2, 0x11301d0125b51, 0x1429aaea92de0, 0x172b83c7d517b, 0x1a35beb6fcb75,
    0x1d4873168b9aa, 0x2063b88628cd6, 0x2387a6e756238, 0x26b4565e27cdd, 0x29e9df51fdee1,
    0x2d285a6e4030b, 0x306fe0a31b715, 0x33c08b26416ff, 0x371a7373aa9cb, 0x3a7db34e59ff7,
    0x3dea64c123422, 0x4160a21f72e2a, 0x44e086061892d, 0x486a2b5c13cd0, 0x4bfdad5362a27,
    0x4f9b2769d2ca7, 0x5342b569d4f82, 0x56f4736b527da, 0x5ab07dd485429, 0x5e76f15ad2148,
    0x6247eb03a5585, 0x6623882552225, 0x6a09e667f3bcd, 0x6dfb23c651a2f, 0x71f75e8ec5f74,
    0x75feb564267c9, 0x7a11473eb0187, 0x7e2f336cf4e62, 0x82589994cce13, 0x868d99b4492ed,
    0x8ace5422aa0db, 0x8f1ae99157736, 0x93737b0cdc5e5, 0x97d829fde4e50, 0x9c49182a3f090,
    0xa0c667b5de565, 0xa5503b23e255d, 0xa9e6b5579fdbf, 0xae89f995ad3ad, 0xb33a2b84f15fb,
    0xb7f76f2fb5e47, 0xbcc1e904bc1d2, 0xc199bdd85529c, 0xc67f12e57d14b, 0xcb720dcef9069,
    0xd072d4a07897c, 0xd5818dcfba487, 0xda9e603db3285, 0xdfc97337b9b5f, 0xe502ee78b3ff6,
    0xea4afa2a490da, 0xefa1bee615a27, 0xf50765b6e4540, 0xfa7c1819e90d8,
};

FP1(f_expa, f == FP_HALF ? (a >> 5 & 0x1f) << 10 | exp_half[a & 0x1f] :
            f == FP_SINGLE ? (a >> 6 & 0xff) << 23 | exp_single[a & 0x3f] :
            (a >> 6 & 0x7ff) << 52 | exp_double[a & 0x3f])

static const struct sve_op estimate_ops[] = {
    { "frecpe", { .unary = f_recpe } }, { "frsqrte", { .unary = f_rsqrte } },
    { "fexpa", { .unary = f_expa } }, { NULL }
};

static enum step_result unary(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg r = { 0 }, n = zn(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, op->unary(cpu, el(&n, es, i), 8u << es));
    *zd(cpu, insn) = r;
    return STEP_OK;
}

/* ---- Conversions. Each element sits in a container as wide as the wider type. ---- */

/* arg: 1 to the upper half of the container, 2 from it, 4 rounding to odd */
static enum step_result convert(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    static const struct { uint8_t from, to; } types[] = {
        [2 << 2 | 0] = { FP_SINGLE, FP_HALF }, [2 << 2 | 1] = { FP_HALF, FP_SINGLE },
        [2 << 2 | 2] = { FP_SINGLE, FP_BFLOAT }, [3 << 2 | 0] = { FP_DOUBLE, FP_HALF },
        [3 << 2 | 1] = { FP_HALF, FP_DOUBLE }, [3 << 2 | 2] = { FP_DOUBLE, FP_SINGLE },
        [3 << 2 | 3] = { FP_SINGLE, FP_DOUBLE }, [0 << 2 | 2] = { FP_DOUBLE, FP_SINGLE },
    };
    uint64_t type = bits(insn, 23, 22) << 2 | bits(insn, 17, 16), pg = pg3(cpu, insn);
    enum fp_format from = types[type].from, to = types[type].to;
    unsigned wf = fp_width(from), wt = fp_width(to), es = (wf > wt ? wf : wt) == 64 ? 3 : 2;
    union vreg *d = zd(cpu, insn), n = zn(cpu, insn);
    bool ahp = cpu->fp.ahp;

    cpu->fp.ahp = false;                /* SVE has no alternative half-precision */
    for (unsigned i = 0; i < nels(cpu, es); i++) {
        uint64_t v = el(&n, es, i);

        if (!active(pg, es, i))
            continue;
        v = (op->arg & 2 ? v >> wf : v) & ones(wf);
        v = op->arg & 4 ? fcvtxn(cpu, v) : fp_convert(to, from, v, &cpu->fp);
        if (op->arg & 1)
            v = (el(d, es, i) & ones(wt)) | v << wt;
        put(d, es, i, v);
    }
    cpu->fp.ahp = ahp;
    return STEP_OK;
}
static const struct sve_op convert_ops[] = {
    { "fcvt", { NULL }, 0, 0 }, { "bfcvt", { NULL }, 0, 0 }, { "fcvtx", { NULL }, 0, 4 },
    { "fcvtnt", { NULL }, 0, 1 }, { "bfcvtnt", { NULL }, 0, 1 }, { "fcvtlt", { NULL }, 0, 2 },
    { "fcvtxnt", { NULL }, 0, 1 | 4 }, { NULL }
};

/* arg: 1 unsigned, 2 from integer */
static enum step_result convert_integer(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t opc = bits(insn, 23, 22), opc2 = bits(insn, 18, 17), pg = pg3(cpu, insn);
    enum fp_format f = opc == 1 ? FP_HALF : opc == 2 || opc2 == 2 ? FP_SINGLE : FP_DOUBLE;
    unsigned wi = opc == 1 ? 8u << opc2 : opc == 2 || opc2 == 0 ? 32 : 64;
    unsigned es = wi == 64 || f == FP_DOUBLE ? 3 : wi == 32 || f == FP_SINGLE ? 2 : 1;
    union vreg *d = zd(cpu, insn), n = zn(cpu, insn);
    bool uns = op->arg & 1;

    for (unsigned i = 0; i < nels(cpu, es); i++) {
        uint64_t v = el(&n, es, i);

        if (!active(pg, es, i))
            continue;
        if (op->arg & 2) {
            v = fp_from_int(f, v & ones(wi), 0, wi, uns, &cpu->fp);
        } else {
            v = fp_to_int(f, v & ones(fp_width(f)), 0, wi, uns, RM_ZERO, &cpu->fp);
            if (!uns)
                v = (uint64_t)sext(v, wi);
        }
        put(d, es, i, v);
    }
    return STEP_OK;
}
static const struct sve_op convert_integer_ops[] = {
    { "fcvtzs", { NULL }, 0, 0 }, { "fcvtzu", { NULL }, 0, 1 }, { "scvtf", { NULL }, 0, 2 },
    { "ucvtf", { NULL }, 0, 3 }, { NULL }
};

/* ---- Multiply and add ---- */

FP3(f_mla, fp_muladd(f, acc, a, b, st))
FP3(f_mls, fp_muladd(f, acc, fneg(f, a), b, st))
FP3(f_nmla, fp_muladd(f, fneg(f, acc), fneg(f, a), b, st))
FP3(f_nmls, fp_muladd(f, fneg(f, acc), a, b, st))
FP3(f_mul3, ((void)acc, fp_mul(f, a, b, st)))

static const struct sve_op accumulate_ops[] = {
    { "fmla", { .ternary = f_mla } }, { "fmls", { .ternary = f_mls } },
    { "fnmla", { .ternary = f_nmla } }, { "fnmls", { .ternary = f_nmls } },
    { "fmul", { .ternary = f_mul3 } }, { NULL }
};
static const struct sve_op multiply_add_ops[] = {
    { "fmad", { .ternary = f_mla } }, { "fmsb", { .ternary = f_mls } },
    { "fnmad", { .ternary = f_nmla } }, { "fnmsb", { .ternary = f_nmls } }, { NULL }
};

/* Zda, Pg/M, Zn, Zm */
static enum step_result accumulate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = zd(cpu, insn), n = zn(cpu, insn), m = zm(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->ternary(cpu, el(d, es, i), el(&n, es, i), el(&m, es, i), 8u << es));
    return STEP_OK;
}

/* Zdn, Pg/M, Zm, Za */
static enum step_result multiply_add(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = zd(cpu, insn), m = zn(cpu, insn), a = zm(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->ternary(cpu, el(&a, es, i), el(d, es, i), el(&m, es, i), 8u << es));
    return STEP_OK;
}

static enum step_result accumulate_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = !bit(insn, 23) ? 1 : bit(insn, 22) ? 3 : 2;
    unsigned rm = es == 3 ? bits(insn, 19, 16) : bits(insn, 18, 16);
    unsigned index = es == 3 ? bit(insn, 20) : bits(insn, 20, 19);
    union vreg *d = zd(cpu, insn), n = zn(cpu, insn);
    union vreg m = cpu->vr[rm];

    if (es == 1)
        index |= bit(insn, 22) << 2;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, op->ternary(cpu, el(d, es, i), el(&n, es, i),
                                  el(&m, es, in_segment(es, i, index)), 8u << es));
    return STEP_OK;
}

/* FMLALB and others: half-precision operands, single-precision sums. arg: 1 T, 2 subtract */
static void multiply_long(struct cpu *cpu, uint32_t insn, int arg, unsigned rm, int index)
{
    union vreg *d = zd(cpu, insn), n = zn(cpu, insn), m = cpu->vr[rm];

    for (unsigned i = 0; i < nels(cpu, 2); i++) {
        uint64_t a = n.h[2 * i + (arg & 1)];
        uint64_t b = m.h[index < 0 ? 2 * i + (arg & 1) : in_segment(1, 2 * i, (unsigned)index)];

        d->s[i] = (uint32_t)fp_muladd_h(d->s[i], arg & 2 ? fneg(FP_HALF, a) : a, b, &cpu->fp);
    }
}
static enum step_result long_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    multiply_long(cpu, insn, op->arg, bits(insn, 20, 16), -1);
    return STEP_OK;
}
static enum step_result long_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    multiply_long(cpu, insn, op->arg, bits(insn, 18, 16),
                  (int)(bits(insn, 20, 19) << 1 | bit(insn, 11)));
    return STEP_OK;
}
static const struct sve_op long_ops[] = {
    { "fmlalb", { NULL }, 0, 0 }, { "fmlalt", { NULL }, 0, 1 }, { "fmlslb", { NULL }, 0, 2 },
    { "fmlslt", { NULL }, 0, 3 }, { NULL }
};

/* ---- Complex numbers ---- */

static enum step_result complex_add(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    enum fp_format f = fmt_of(es);
    bool minus = bit(insn, 16);
    union vreg *d = zd(cpu, insn), n = *d, m = zn(cpu, insn);

    (void)op;
    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i += 2) {
        uint64_t mr = el(&m, es, i), mi = el(&m, es, i + 1);

        if (active(pg, es, i))
            put(d, es, i, fp_add(f, el(&n, es, i), minus ? mi : fneg(f, mi), &cpu->fp));
        if (active(pg, es, i + 1))
            put(d, es, i + 1, fp_add(f, el(&n, es, i + 1), minus ? fneg(f, mr) : mr, &cpu->fp));
    }
    return STEP_OK;
}
static const struct sve_op complex_add_ops[] = { { "fcadd", { NULL } }, { NULL } };

static void complex_multiply(struct cpu *cpu, uint32_t insn, unsigned es, unsigned rot, uint64_t pg,
                             unsigned rm, int index)
{
    enum fp_format f = fmt_of(es);
    union vreg *d = zd(cpu, insn), n = zn(cpu, insn), m = cpu->vr[rm];

    for (unsigned i = 0; i < nels(cpu, es); i += 2) {
        unsigned j = index < 0 ? i : in_segment(es, i, 2 * (unsigned)index);
        uint64_t a = el(&n, es, i + (rot & 1));
        uint64_t re = el(&m, es, j + (rot & 1)), im = el(&m, es, j + !(rot & 1));

        if (rot == 1 || rot == 2)
            re = fneg(f, re);
        if (rot >= 2)
            im = fneg(f, im);
        if (active(pg, es, i))
            put(d, es, i, fp_muladd(f, el(d, es, i), a, re, &cpu->fp));
        if (active(pg, es, i + 1))
            put(d, es, i + 1, fp_muladd(f, el(d, es, i + 1), a, im, &cpu->fp));
    }
}
static enum step_result complex_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);

    (void)op;
    if (!es)
        return STEP_UNDEF;
    complex_multiply(cpu, insn, es, bits(insn, 14, 13), pg3(cpu, insn), bits(insn, 20, 16), -1);
    return STEP_OK;
}
static enum step_result complex_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned rot = bits(insn, 11, 10);

    (void)op;
    if (bit(insn, 22))
        complex_multiply(cpu, insn, 2, rot, all_true(cpu), bits(insn, 19, 16), (int)bit(insn, 20));
    else
        complex_multiply(cpu, insn, 1, rot, all_true(cpu), bits(insn, 18, 16), (int)bits(insn, 20, 19));
    return STEP_OK;
}
static const struct sve_op complex_ops[] = { { "fcmla", { NULL } }, { NULL } };

/* ---- Reductions ---- */

static uint64_t reduce(struct cpu *cpu, const struct sve_op *op, const uint64_t *v, unsigned n,
                       unsigned w)
{
    if (n == 1)
        return v[0];
    return op->binary(cpu, reduce(cpu, op, v, n / 2, w), reduce(cpu, op, v + n / 2, n / 2, w), w);
}

/* Inactive elements are replaced by a value that changes nothing. */
static enum step_result across(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg n = zn(cpu, insn);
    uint64_t v[MAX_VL / 2], infinity = es == 1 ? 0x7c00 : es == 2 ? 0x7f800000 : 0x7ffull << 52, identity;

    if (!es)
        return STEP_UNDEF;
    if (op->binary == f_add)
        identity = 0;
    else if (op->binary == f_max)
        identity = fneg(fmt_of(es), infinity);
    else if (op->binary == f_min)
        identity = infinity;
    else                                        /* the default NaN */
        identity = infinity | 1ull << (es == 1 ? 9 : es == 2 ? 22 : 51);
    for (unsigned i = 0; i < nels(cpu, es); i++)
        v[i] = active(pg, es, i) ? el(&n, es, i) : identity;
    *zd(cpu, insn) = (union vreg){ .d = { reduce(cpu, op, v, nels(cpu, es), 8u << es), 0 } };
    return STEP_OK;
}
static const struct sve_op across_ops[] = {
    { "faddv", { f_add } }, { "fmaxnmv", { f_maxnm } }, { "fminnmv", { f_minnm } },
    { "fmaxv", { f_max } }, { "fminv", { f_min } }, { NULL }
};

/* FADDA: strictly in order */
static enum step_result add_in_order(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = zd(cpu, insn), m = zn(cpu, insn);
    uint64_t acc = el(d, es, 0);

    (void)op;
    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            acc = fp_add(fmt_of(es), acc, el(&m, es, i), &cpu->fp);
    *d = (union vreg){ .d = { acc, 0 } };
    return STEP_OK;
}
static const struct sve_op add_in_order_ops[] = { { "fadda", { NULL } }, { NULL } };

/* ---- Comparisons ---- */

static bool equal(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return fp_compare(f, a, b, false, st) == FP_EQ;
}
FPC(c_eq, equal(f, a, b, st))
FPC(c_ne, !equal(f, a, b, st))
FPC(c_ge, fcmp_ge(f, a, b, st))
FPC(c_gt, fcmp_gt(f, a, b, st))
FPC(c_le, fcmp_ge(f, b, a, st))
FPC(c_lt, fcmp_gt(f, b, a, st))
FPC(c_uo, fp_compare(f, a, b, false, st) == FP_UNORDERED)
FPC(c_age, fcmp_ge(f, fabs_bits(f, a), fabs_bits(f, b), st))
FPC(c_agt, fcmp_gt(f, fabs_bits(f, a), fabs_bits(f, b), st))

static const struct sve_op compare_ops[] = {
    { "fcmeq", { .compare = c_eq } }, { "fcmne", { .compare = c_ne } },
    { "fcmge", { .compare = c_ge } }, { "fcmgt", { .compare = c_gt } },
    { "fcmle", { .compare = c_le } }, { "fcmlt", { .compare = c_lt } },
    { "fcmuo", { .compare = c_uo } }, { "facge", { .compare = c_age } },
    { "facgt", { .compare = c_agt } }, { NULL }
};

static enum step_result compare(struct cpu *cpu, uint32_t insn, const union vreg *m,
                                const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn), r = 0;
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)];

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i) && op->compare(cpu, el(n, es, i), el(m, es, i), 8u << es))
            r |= 1ull << (i << es);
    cpu->p[bits(insn, 3, 0)] = r;
    return STEP_OK;
}
static enum step_result compare_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    return compare(cpu, insn, &cpu->vr[bits(insn, 20, 16)], op);
}
static enum step_result compare_zero(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    static const union vreg zero;

    return compare(cpu, insn, &zero, op);
}

/* ---- Trigonometry ---- */

/* FTMAD: one step of the series for sine (index 0 to 7) or cosine (8 to 15). */
static enum step_result trig_multiply_add(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    static const uint64_t coefficients[3][16] = {
        { 0x3c00, 0xb155, 0x2030, 0, 0, 0, 0, 0, 0x3c00, 0xb800, 0x293a },
        { 0x3f800000, 0xbe2aaaab, 0x3c088886, 0xb95008b9, 0x36369d6d, 0, 0, 0,
          0x3f800000, 0xbf000000, 0x3d2aaaa6, 0xbab60705, 0x37cd37cc },
        { 0x3ff0000000000000, 0xbfc5555555555543, 0x3f8111111110f30c, 0xbf2a01a019b92fc6,
          0x3ec71de351f3d22b, 0xbe5ae5e2b60f7b91, 0x3de5d8408868552f, 0,
          0x3ff0000000000000, 0xbfe0000000000000, 0x3fa5555555555536, 0xbf56c16c16c13a0b,
          0x3efa01a019b1e8d8, 0xbe927e4f7282f468, 0x3e21ee96d2641b13, 0xbda8f76380fbb401 },
    };
    unsigned es = bits(insn, 23, 22), w = 8u << es, imm = bits(insn, 18, 16);
    enum fp_format f = fmt_of(es);
    union vreg *d = zd(cpu, insn), m = zn(cpu, insn);

    (void)op;
    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++) {
        uint64_t b = el(&m, es, i);
        uint64_t c = coefficients[es - 1][imm + (b >> (w - 1) & 1) * 8];

        put(d, es, i, fp_muladd(f, c, el(d, es, i), fabs_bits(f, b), &cpu->fp));
    }
    return STEP_OK;
}
static const struct sve_op trig_ops[] = { { "ftmad", { NULL } }, { NULL } };

const struct sve_family sve_fp_families[] = {
    { "z_p_zz_", pred_vectors, pred_ops }, { "z_p_zs_", pred_immediate, pred_ops },
    { "z_p_zz_", pred_pairs, pair_ops }, { "z_zz_", vectors, vector_ops },
    { "z_p_z_m", pred_unary, unary_ops }, { "z_z_", unary, estimate_ops },
    { "z_p_z_s2h", convert, convert_ops }, { "z_p_z_h2s", convert, convert_ops },
    { "z_p_z_s2bf", convert, convert_ops }, { "z_p_z_d2h", convert, convert_ops },
    { "z_p_z_h2d", convert, convert_ops }, { "z_p_z_d2s", convert, convert_ops },
    { "z_p_z_s2d", convert, convert_ops },
#define INTEGER_FORM(form) { "z_p_z_" form, convert_integer, convert_integer_ops }
    INTEGER_FORM("w2s"), INTEGER_FORM("w2d"), INTEGER_FORM("x2s"), INTEGER_FORM("x2d"),
    INTEGER_FORM("h2fp16"), INTEGER_FORM("w2fp16"), INTEGER_FORM("x2fp16"), INTEGER_FORM("s2w"),
    INTEGER_FORM("d2w"), INTEGER_FORM("s2x"), INTEGER_FORM("d2x"), INTEGER_FORM("fp162h"),
    INTEGER_FORM("fp162w"), INTEGER_FORM("fp162x"),
    { "z_p_zzz_", accumulate, accumulate_ops }, { "z_p_zzz_", multiply_add, multiply_add_ops },
    { "z_zzzi_h", accumulate_indexed, accumulate_ops },
    { "z_zzzi_s", accumulate_indexed, accumulate_ops },
    { "z_zzzi_d", accumulate_indexed, accumulate_ops },
    { "z_zzi_h", accumulate_indexed, accumulate_ops },
    { "z_zzi_s", accumulate_indexed, accumulate_ops },
    { "z_zzi_d", accumulate_indexed, accumulate_ops },
    { "z_zzz_", long_vectors, long_ops }, { "z_zzzi_s", long_indexed, long_ops },
    { "z_p_zz_", complex_add, complex_add_ops }, { "z_p_zzz_", complex_vectors, complex_ops },
    { "z_zzzi_h", complex_indexed, complex_ops }, { "z_zzzi_s", complex_indexed, complex_ops },
    { "v_p_z_", across, across_ops }, { "v_p_z_", add_in_order, add_in_order_ops },
    { "p_p_zz_", compare_vectors, compare_ops }, { "p_p_z0_", compare_zero, compare_ops },
    { "z_zzi_", trig_multiply_add, trig_ops }, { NULL }
};
