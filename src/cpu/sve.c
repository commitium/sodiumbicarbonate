/* SVE: finding the function for an instruction, and integer arithmetic. */
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cpu/simd.h"
#include "cpu/sme.h"
#include "soc/machine.h"

#define BINARY(name, expr)                                                              \
    static uint64_t name(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)           \
    { (void)cpu; (void)w; return (uint64_t)(expr); }
#define UNARY(name, expr)                                                               \
    static uint64_t name(struct cpu *cpu, uint64_t a, unsigned w)                       \
    { (void)cpu; (void)w; return (uint64_t)(expr); }
#define SA sext(a, w)
#define SB sext(b, w)

/* ---- Elementwise operations ---- */

/* Shift by a signed element, limited to where nothing changes any more. */
static uint64_t shift_by(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w, bool uns, bool round,
                         bool sat)
{
    int64_t sh = SB, limit = w + 1;

    sh = sh > limit ? limit : sh < -limit ? -limit : sh;
    return shift_var(cpu, uns ? (s128)a : (s128)SA, (int)sh, w, uns, round, sat);
}

static uint64_t divide_signed(int64_t a, int64_t b)
{
    if (!b)
        return 0;
    return b == -1 ? -(uint64_t)a : (uint64_t)(a / b);
}

BINARY(op_add, a + b)
BINARY(op_sub, a - b)
BINARY(op_subr, b - a)
BINARY(op_smax, SA > SB ? a : b)
BINARY(op_smin, SA < SB ? a : b)
BINARY(op_umax, a > b ? a : b)
BINARY(op_umin, a < b ? a : b)
BINARY(op_sabd, SA > SB ? a - b : b - a)
BINARY(op_uabd, a > b ? a - b : b - a)
BINARY(op_mul, a * b)
BINARY(op_smulh, (s128)SA * SB >> w)
BINARY(op_umulh, (u128)a * b >> w)
BINARY(op_sdiv, divide_signed(SA, SB))
BINARY(op_sdivr, divide_signed(SB, SA))
BINARY(op_udiv, b ? a / b : 0)
BINARY(op_udivr, a ? b / a : 0)
BINARY(op_orr, a | b)
BINARY(op_eor, a ^ b)
BINARY(op_and, a & b)
BINARY(op_bic, a & ~b)
BINARY(op_asr, SA >> (b >= w ? w - 1 : b))
BINARY(op_lsr, b >= w ? 0 : a >> b)
BINARY(op_lsl, b >= w ? 0 : a << b)
BINARY(op_asrr, SB >> (a >= w ? w - 1 : a))
BINARY(op_lsrr, a >= w ? 0 : b >> a)
BINARY(op_lslr, a >= w ? 0 : b << a)
BINARY(op_srshl, shift_by(cpu, a, b, w, false, true, false))
BINARY(op_urshl, shift_by(cpu, a, b, w, true, true, false))
BINARY(op_sqshl, shift_by(cpu, a, b, w, false, false, true))
BINARY(op_uqshl, shift_by(cpu, a, b, w, true, false, true))
BINARY(op_sqrshl, shift_by(cpu, a, b, w, false, true, true))
BINARY(op_uqrshl, shift_by(cpu, a, b, w, true, true, true))
BINARY(op_srshlr, op_srshl(cpu, b, a, w))
BINARY(op_urshlr, op_urshl(cpu, b, a, w))
BINARY(op_sqshlr, op_sqshl(cpu, b, a, w))
BINARY(op_uqshlr, op_uqshl(cpu, b, a, w))
BINARY(op_sqrshlr, op_sqrshl(cpu, b, a, w))
BINARY(op_uqrshlr, op_uqrshl(cpu, b, a, w))
BINARY(op_shadd, ((s128)SA + SB) >> 1)
BINARY(op_uhadd, ((s128)a + b) >> 1)
BINARY(op_shsub, ((s128)SA - SB) >> 1)
BINARY(op_uhsub, ((s128)a - b) >> 1)
BINARY(op_shsubr, ((s128)SB - SA) >> 1)
BINARY(op_uhsubr, ((s128)b - a) >> 1)
BINARY(op_srhadd, ((s128)SA + SB + 1) >> 1)
BINARY(op_urhadd, ((s128)a + b + 1) >> 1)
BINARY(op_sqadd, saturate(cpu, (s128)SA + SB, w, false))
BINARY(op_uqadd, saturate(cpu, (s128)a + b, w, true))
BINARY(op_sqsub, saturate(cpu, (s128)SA - SB, w, false))
BINARY(op_uqsub, saturate(cpu, (s128)a - b, w, true))
BINARY(op_sqsubr, op_sqsub(cpu, b, a, w))
BINARY(op_uqsubr, op_uqsub(cpu, b, a, w))
BINARY(op_suqadd, saturate(cpu, (s128)SA + b, w, false))
BINARY(op_usqadd, saturate(cpu, (s128)a + SB, w, true))
BINARY(op_sqdmulh, sqdmulh(cpu, SA, SB, w, false))
BINARY(op_sqrdmulh, sqdmulh(cpu, SA, SB, w, true))
BINARY(op_pmul, poly_mul(a, b, NULL))
/* Trigonometric select: 1.0 or the operand, maybe negated. */
BINARY(op_ftssel, (b & 1 ? fp_expand_imm(fmt_of(w == 16 ? 1 : w == 32 ? 2 : 3), 0x70) : a) ^
                  (b >> 1 & 1) << (w - 1))

static const struct sve_op binary_ops[] = {
    { "add", { op_add } }, { "sub", { op_sub } }, { "subr", { op_subr } },
    { "smax", { op_smax } }, { "smin", { op_smin } }, { "umax", { op_umax } },
    { "umin", { op_umin } }, { "sabd", { op_sabd } }, { "uabd", { op_uabd } },
    { "mul", { op_mul } }, { "smulh", { op_smulh } }, { "umulh", { op_umulh } },
    { "sdiv", { op_sdiv }, 0xc, 0 }, { "udiv", { op_udiv }, 0xc, 0 },
    { "sdivr", { op_sdivr }, 0xc, 0 }, { "udivr", { op_udivr }, 0xc, 0 },
    { "orr", { op_orr } }, { "eor", { op_eor } }, { "and", { op_and } }, { "bic", { op_bic } },
    { "asr", { op_asr } }, { "lsr", { op_lsr } }, { "lsl", { op_lsl } },
    { "asrr", { op_asrr } }, { "lsrr", { op_lsrr } }, { "lslr", { op_lslr } },
    { "srshl", { op_srshl } }, { "urshl", { op_urshl } }, { "sqshl", { op_sqshl } },
    { "uqshl", { op_uqshl } }, { "sqrshl", { op_sqrshl } }, { "uqrshl", { op_uqrshl } },
    { "srshlr", { op_srshlr } }, { "urshlr", { op_urshlr } }, { "sqshlr", { op_sqshlr } },
    { "uqshlr", { op_uqshlr } }, { "sqrshlr", { op_sqrshlr } }, { "uqrshlr", { op_uqrshlr } },
    { "shadd", { op_shadd } }, { "uhadd", { op_uhadd } }, { "shsub", { op_shsub } },
    { "uhsub", { op_uhsub } }, { "shsubr", { op_shsubr } }, { "uhsubr", { op_uhsubr } },
    { "srhadd", { op_srhadd } }, { "urhadd", { op_urhadd } }, { "sqadd", { op_sqadd } },
    { "uqadd", { op_uqadd } }, { "sqsub", { op_sqsub } }, { "uqsub", { op_uqsub } },
    { "sqsubr", { op_sqsubr } }, { "uqsubr", { op_uqsubr } }, { "suqadd", { op_suqadd } },
    { "usqadd", { op_usqadd } }, { "sqdmulh", { op_sqdmulh } }, { "sqrdmulh", { op_sqrdmulh } },
    { "pmul", { op_pmul }, 1, 0 }, { "ftssel", { op_ftssel }, 0xe, 0 },
    { NULL }
};

/* Zdn, Pg/M, Zdn, Zm */
static enum step_result pred_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], m = cpu->vr[bits(insn, 9, 5)];

    if (!size_ok(op, es))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->binary(cpu, el(d, es, i), el(&m, es, i), 8u << es));
    return STEP_OK;
}

/* The same, but pairs from both operands are interleaved. */
static enum step_result pred_pairs(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = *d, m = cpu->vr[bits(insn, 9, 5)];

    if (!size_ok(op, es))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++) {
        const union vreg *v = i & 1 ? &m : &n;

        if (active(pg, es, i))
            put(d, es, i, op->binary(cpu, el(v, es, i & ~1u), el(v, es, i | 1), 8u << es));
    }
    return STEP_OK;
}

/* Zd, Zn, Zm */
static enum step_result vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    if (!size_ok(op, es))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, op->binary(cpu, el(&n, es, i), el(&m, es, i), 8u << es));
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}

/* Shifts by 64-bit elements, predicated or not. */
static enum step_result pred_wide(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], m = cpu->vr[bits(insn, 9, 5)];

    if (es == 3)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->binary(cpu, el(d, es, i), m.d[(i << es) / 8], 8u << es));
    return STEP_OK;
}

static enum step_result wide(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    if (es == 3)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, op->binary(cpu, el(&n, es, i), m.d[(i << es) / 8], 8u << es));
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}

/* Zdn, Zdn, #imm8 with an optional shift by 8 */
static enum step_result add_immediate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), sh = bit(insn, 13);
    uint64_t imm = (uint64_t)bits(insn, 12, 5) << (8 * sh);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];

    if (!es && sh)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, op->binary(cpu, el(d, es, i), imm, 8u << es));
    return STEP_OK;
}

/* The immediate is unsigned even where the elements are signed. */
BINARY(op_sqsub_imm, saturate(cpu, (s128)SA - b, w, false))

static const struct sve_op add_immediate_ops[] = {
    { "add", { op_add } }, { "sub", { op_sub } }, { "subr", { op_subr } },
    { "sqadd", { op_suqadd } }, { "uqadd", { op_uqadd } }, { "sqsub", { op_sqsub_imm } },
    { "uqsub", { op_uqsub } }, { NULL }
};

/* Zdn, Zdn, #imm8, signed unless arg is set */
static enum step_result max_immediate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), w = 8u << es;
    uint64_t imm = bits(insn, 12, 5);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];

    if (!op->arg)
        imm = (uint64_t)sext(imm, 8) & ones(w);
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, op->binary(cpu, el(d, es, i), imm, w));
    return STEP_OK;
}

static const struct sve_op max_immediate_ops[] = {
    { "smax", { op_smax } }, { "smin", { op_smin } }, { "mul", { op_mul } },
    { "umax", { op_umax }, 0, 1 }, { "umin", { op_umin }, 0, 1 }, { NULL }
};

static enum step_result logical_immediate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    uint64_t imm, unused;

    if (!decode_bit_masks(bit(insn, 17), bits(insn, 10, 5), bits(insn, 16, 11), true, 64,
                          &imm, &unused))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, 3); i++)
        d->d[i] = op->binary ? op->binary(cpu, d->d[i], imm, 64) : imm;
    return STEP_OK;
}

static const struct sve_op logical_immediate_ops[] = {
    { "orr", { op_orr } }, { "eor", { op_eor } }, { "and", { op_and } }, { NULL }
};
static const struct sve_op dupm_ops[] = { { "dupm", { NULL } }, { NULL } };

/* ---- Shifts by immediate ---- */

bool sve_shift_amount(unsigned tsz_imm, unsigned *es, unsigned *left, unsigned *right)
{
    if (tsz_imm < 8)
        return false;
    *es = 28 - (unsigned)__builtin_clz(tsz_imm);
    *left = tsz_imm - (8u << *es);
    *right = (16u << *es) - tsz_imm;
    return true;
}

BINARY(op_asrd, (SA < 0 ? (s128)SA + (((s128)1 << b) - 1) : (s128)SA) >> b)
BINARY(op_srshr, ((s128)SA + ((s128)1 << (b - 1))) >> b)
BINARY(op_urshr, ((u128)a + ((u128)1 << (b - 1))) >> b)
BINARY(op_sqshl_imm, shift_var(cpu, SA, (int)b, w, false, false, true))
BINARY(op_uqshl_imm, shift_var(cpu, a, (int)b, w, true, false, true))
BINARY(op_sqshlu, saturate(cpu, (s128)SA * ((s128)1 << b), w, true))

/* arg: a shift to the left */
static const struct sve_op shift_ops[] = {
    { "asr", { op_asr } }, { "lsr", { op_lsr } }, { "lsl", { op_lsl }, 0, 1 },
    { "asrd", { op_asrd } }, { "srshr", { op_srshr } }, { "urshr", { op_urshr } },
    { "sqshl", { op_sqshl_imm }, 0, 1 }, { "uqshl", { op_uqshl_imm }, 0, 1 },
    { "sqshlu", { op_sqshlu }, 0, 1 }, { NULL }
};

static enum step_result pred_shift(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es, left, right;
    uint64_t pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];

    if (!sve_shift_amount(bits(insn, 23, 22) << 5 | bits(insn, 9, 5), &es, &left, &right))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->binary(cpu, el(d, es, i), op->arg ? left : right, 8u << es));
    return STEP_OK;
}

static enum step_result shift(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es, left, right;
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)];

    if (!sve_shift_amount(bits(insn, 23, 22) << 5 | bits(insn, 20, 16), &es, &left, &right))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, op->binary(cpu, el(&n, es, i), op->arg ? left : right, 8u << es));
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}

/* Shift and accumulate or insert. The third operand is the shift amount. */
#define TERNARY(name, expr)                                                             \
    static uint64_t name(struct cpu *cpu, uint64_t acc, uint64_t a, uint64_t b, unsigned w) \
    { (void)cpu; (void)w; return (uint64_t)(expr); }
TERNARY(op_ssra, acc + op_asr(cpu, a, b, w))
TERNARY(op_usra, acc + op_lsr(cpu, a, b, w))
TERNARY(op_srsra, acc + op_srshr(cpu, a, b, w))
TERNARY(op_ursra, acc + op_urshr(cpu, a, b, w))
TERNARY(op_sri, (acc & ~(b == w ? 0 : ones(w) >> b)) | op_lsr(cpu, a, b, w))
TERNARY(op_sli, (acc & ones((unsigned)b)) | a << b)

static const struct sve_op shift_insert_ops[] = {
    { "ssra", { .ternary = op_ssra } }, { "usra", { .ternary = op_usra } },
    { "srsra", { .ternary = op_srsra } }, { "ursra", { .ternary = op_ursra } },
    { "sri", { .ternary = op_sri } }, { "sli", { .ternary = op_sli }, 0, 1 }, { NULL }
};

static enum step_result shift_insert(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es, left, right;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];

    if (!sve_shift_amount(bits(insn, 23, 22) << 5 | bits(insn, 20, 16), &es, &left, &right))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, op->ternary(cpu, el(d, es, i), el(&n, es, i), op->arg ? left : right,
                                  8u << es));
    return STEP_OK;
}

static enum step_result xar(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es, left, right;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], m = cpu->vr[bits(insn, 9, 5)];

    (void)op;
    if (!sve_shift_amount(bits(insn, 23, 22) << 5 | bits(insn, 20, 16), &es, &left, &right))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, ror(el(d, es, i) ^ el(&m, es, i), right, 8u << es));
    return STEP_OK;
}
static const struct sve_op xar_ops[] = { { "xar", { NULL } }, { NULL } };

/* ---- One operand ---- */

UNARY(op_abs, SA < 0 ? -a : a)
UNARY(op_neg, -a)
UNARY(op_sxtb, sext(a, 8))
UNARY(op_sxth, sext(a, 16))
UNARY(op_sxtw, sext(a, 32))
UNARY(op_uxtb, (uint8_t)a)
UNARY(op_uxth, (uint16_t)a)
UNARY(op_uxtw, (uint32_t)a)
UNARY(op_cnt, __builtin_popcountll(a))
UNARY(op_cnot, !a)
UNARY(op_not, ~a)
UNARY(op_fabs, a & ~(1ull << (w - 1)))
UNARY(op_fneg, a ^ 1ull << (w - 1))
UNARY(op_clz, a ? (unsigned)__builtin_clzll(a) - (64 - w) : w)
UNARY(op_cls, op_clz(cpu, (a ^ (uint64_t)(SA >> 1)) & ones(w - 1), w) - 1)
UNARY(op_sqabs, saturate(cpu, SA < 0 ? -(s128)SA : SA, w, false))
UNARY(op_sqneg, saturate(cpu, -(s128)SA, w, false))
UNARY(op_urecpe, fp_urecpe((uint32_t)a))
UNARY(op_ursqrte, fp_ursqrte((uint32_t)a))
UNARY(op_revb, __builtin_bswap64(a) >> (64 - w))
UNARY(op_revw, ror(a, 32, 64))

static uint64_t op_revh(struct cpu *cpu, uint64_t a, unsigned w)
{
    uint64_t r = 0;

    (void)cpu;
    for (unsigned i = 0; i < w; i += 16)
        r = r << 16 | (a >> i & 0xffff);
    return r;
}

static uint64_t op_rbit(struct cpu *cpu, uint64_t a, unsigned w)
{
    uint64_t r = 0;

    (void)cpu;
    for (unsigned i = 0; i < w; i++)
        r = r << 1 | (a >> i & 1);
    return r;
}

static const struct sve_op unary_ops[] = {
    { "abs", { .unary = op_abs } }, { "neg", { .unary = op_neg } },
    { "sxtb", { .unary = op_sxtb }, 0xe, 0 }, { "sxth", { .unary = op_sxth }, 0xc, 0 },
    { "sxtw", { .unary = op_sxtw }, 0x8, 0 }, { "uxtb", { .unary = op_uxtb }, 0xe, 0 },
    { "uxth", { .unary = op_uxth }, 0xc, 0 }, { "uxtw", { .unary = op_uxtw }, 0x8, 0 },
    { "cls", { .unary = op_cls } }, { "clz", { .unary = op_clz } },
    { "cnt", { .unary = op_cnt } }, { "cnot", { .unary = op_cnot } },
    { "not", { .unary = op_not } }, { "fabs", { .unary = op_fabs }, 0xe, 0 },
    { "fneg", { .unary = op_fneg }, 0xe, 0 }, { "rbit", { .unary = op_rbit } },
    { "revb", { .unary = op_revb }, 0xe, 0 }, { "revh", { .unary = op_revh }, 0xc, 0 },
    { "revw", { .unary = op_revw }, 0x8, 0 }, { "sqabs", { .unary = op_sqabs } },
    { "sqneg", { .unary = op_sqneg } }, { "urecpe", { .unary = op_urecpe }, 0x4, 0 },
    { "ursqrte", { .unary = op_ursqrte }, 0x4, 0 }, { NULL }
};

/* Zd, Pg/M, Zn */
static enum step_result pred_unary(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];

    if (!size_ok(op, es))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->unary(cpu, el(&n, es, i), 8u << es));
    return STEP_OK;
}

/* ---- Multiply and accumulate, and other operations with three operands ---- */

TERNARY(op_mla, acc + a * b)
TERNARY(op_mls, acc - a * b)
TERNARY(op_sqrdmlah, sqrdmlah(cpu, sext(acc, w), SA, SB, w, false))
TERNARY(op_sqrdmlsh, sqrdmlah(cpu, sext(acc, w), SA, SB, w, true))
TERNARY(op_saba, acc + op_sabd(cpu, a, b, w))
TERNARY(op_uaba, acc + op_uabd(cpu, a, b, w))
TERNARY(op_mul3, ((void)acc, a * b))
TERNARY(op_sqdmulh3, ((void)acc, op_sqdmulh(cpu, a, b, w)))
TERNARY(op_sqrdmulh3, ((void)acc, op_sqrdmulh(cpu, a, b, w)))

static const struct sve_op ternary_ops[] = {
    { "mla", { .ternary = op_mla } }, { "mls", { .ternary = op_mls } },
    { "sqrdmlah", { .ternary = op_sqrdmlah } }, { "sqrdmlsh", { .ternary = op_sqrdmlsh } },
    { "saba", { .ternary = op_saba } }, { "uaba", { .ternary = op_uaba } },
    { "mul", { .ternary = op_mul3 } }, { "sqdmulh", { .ternary = op_sqdmulh3 } },
    { "sqrdmulh", { .ternary = op_sqrdmulh3 } }, { NULL }
};
static const struct sve_op mad_ops[] = {
    { "mad", { .ternary = op_mla } }, { "msb", { .ternary = op_mls } }, { NULL }
};

/* Zda, Pg/M, Zn, Zm */
static enum step_result pred_accumulate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->ternary(cpu, el(d, es, i), el(&n, es, i), el(&m, es, i), 8u << es));
    return STEP_OK;
}

/* Zdn, Pg/M, Zm, Za */
static enum step_result pred_multiply_add(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg a = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, op->ternary(cpu, el(&a, es, i), el(d, es, i), el(&m, es, i), 8u << es));
    return STEP_OK;
}

static enum step_result accumulate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, op->ternary(cpu, el(d, es, i), el(&n, es, i), el(&m, es, i), 8u << es));
    return STEP_OK;
}

/* The second operand is one element of Zm. Bit 23 is clear for 16-bit elements. */
static enum step_result accumulate_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = !bit(insn, 23) ? 1 : bit(insn, 22) ? 3 : 2;
    unsigned rm = es == 3 ? bits(insn, 19, 16) : bits(insn, 18, 16);
    unsigned index = es == 3 ? bit(insn, 20) : bits(insn, 20, 19);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];
    union vreg m = cpu->vr[rm];

    if (es == 1)
        index |= bit(insn, 22) << 2;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, op->ternary(cpu, el(d, es, i), el(&n, es, i),
                                  el(&m, es, in_segment(es, i, index)), 8u << es));
    return STEP_OK;
}

/* Bitwise operations on three registers: Zdn, Zdn, Zm, Zk. */
static enum step_result bitwise3(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg k = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    for (unsigned i = 0; i < nels(cpu, 3); i++)
        d->d[i] = op->ternary(cpu, d->d[i], m.d[i], k.d[i], 64);
    return STEP_OK;
}

TERNARY(op_eor3, acc ^ a ^ b)
TERNARY(op_bcax, acc ^ (a & ~b))
TERNARY(op_bsl, (acc & b) | (a & ~b))
TERNARY(op_bsl1n, (~acc & b) | (a & ~b))
TERNARY(op_bsl2n, (acc & b) | (~a & ~b))
TERNARY(op_nbsl, ~((acc & b) | (a & ~b)))

static const struct sve_op bitwise3_ops[] = {
    { "eor3", { .ternary = op_eor3 } }, { "bcax", { .ternary = op_bcax } },
    { "bsl", { .ternary = op_bsl } }, { "bsl1n", { .ternary = op_bsl1n } },
    { "bsl2n", { .ternary = op_bsl2n } }, { "nbsl", { .ternary = op_nbsl } }, { NULL }
};

/* ---- Widening and narrowing. B forms use even elements, T forms odd ones. ---- */

static s128 wide_add(s128 a, s128 b) { return a + b; }
static s128 wide_sub(s128 a, s128 b) { return a - b; }
static s128 wide_abd(s128 a, s128 b) { return a > b ? a - b : b - a; }
static s128 wide_mul(s128 a, s128 b) { return a * b; }

enum {
    TOP_N = 1, TOP_M = 2, TOP = 3, UNS = 4,
    ADD = 8, SUB = 16,              /* accumulate */
    DOUBLE = 32,                    /* saturating, doubled product */
};

#define B_AND_T(name, fn, flags)                                                        \
    { name "b", { .wide = fn }, 0xe, flags }, { name "t", { .wide = fn }, 0xe, (flags) | TOP }

static const struct sve_op long_ops[] = {
    B_AND_T("saddl", wide_add, 0), B_AND_T("uaddl", wide_add, UNS),
    B_AND_T("ssubl", wide_sub, 0), B_AND_T("usubl", wide_sub, UNS),
    B_AND_T("sabdl", wide_abd, 0), B_AND_T("uabdl", wide_abd, UNS),
    B_AND_T("smull", wide_mul, 0), B_AND_T("umull", wide_mul, UNS),
    B_AND_T("sqdmull", wide_mul, DOUBLE),
    { "saddlbt", { .wide = wide_add }, 0xe, TOP_M },
    { "ssublbt", { .wide = wide_sub }, 0xe, TOP_M },
    { "ssubltb", { .wide = wide_sub }, 0xe, TOP_N },
    { NULL }
};
static const struct sve_op long_accumulate_ops[] = {
    B_AND_T("smlal", wide_mul, ADD), B_AND_T("umlal", wide_mul, ADD | UNS),
    B_AND_T("smlsl", wide_mul, SUB), B_AND_T("umlsl", wide_mul, SUB | UNS),
    B_AND_T("sqdmlal", wide_mul, ADD | DOUBLE), B_AND_T("sqdmlsl", wide_mul, SUB | DOUBLE),
    B_AND_T("sabal", wide_abd, ADD), B_AND_T("uabal", wide_abd, ADD | UNS),
    { "sqdmlalbt", { .wide = wide_mul }, 0xe, ADD | DOUBLE | TOP_M },
    { "sqdmlslbt", { .wide = wide_mul }, 0xe, SUB | DOUBLE | TOP_M },
    { NULL }
};

/* One result element of 1 << es bytes from elements of half that size. */
static uint64_t long_element(struct cpu *cpu, const struct sve_op *op, unsigned es, uint64_t acc,
                             s128 a, s128 b)
{
    unsigned w = 8u << es;
    s128 v = op->wide(a, b);

    if (op->arg & DOUBLE)
        v = sext(saturate(cpu, 2 * v, w, false), w);
    if (!(op->arg & (ADD | SUB)))
        return (uint64_t)v;
    if (op->arg & DOUBLE)
        return saturate(cpu, sext(acc, w) + (op->arg & SUB ? -v : v), w, false);
    return op->arg & SUB ? acc - (uint64_t)v : acc + (uint64_t)v;
}

static enum step_result long_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, long_element(cpu, op, es, el(d, es, i),
                                   iel(&n, es - 1, 2 * i + !!(op->arg & TOP_N), op->arg & UNS),
                                   iel(&m, es - 1, 2 * i + !!(op->arg & TOP_M), op->arg & UNS)));
    return STEP_OK;
}

static enum step_result long_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    unsigned rm = es == 3 ? bits(insn, 19, 16) : bits(insn, 18, 16);
    unsigned index = (es == 3 ? bit(insn, 20) : bits(insn, 20, 19)) << 1 | bit(insn, 11);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];
    union vreg m = cpu->vr[rm];

    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(d, es, i, long_element(cpu, op, es, el(d, es, i),
                                   iel(&n, es - 1, 2 * i + !!(op->arg & TOP_N), op->arg & UNS),
                                   iel(&m, es - 1, in_segment(es - 1, 2 * i, index),
                                       op->arg & UNS)));
    return STEP_OK;
}

/* The first operand is already wide. */
static enum step_result wide_and_narrow(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, (uint64_t)op->wide(iel(&n, es, i, op->arg & UNS),
                                          iel(&m, es - 1, 2 * i + !!(op->arg & TOP_M),
                                              op->arg & UNS)));
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}

static const struct sve_op wide_and_narrow_ops[] = {
    B_AND_T("saddw", wide_add, 0), B_AND_T("uaddw", wide_add, UNS),
    B_AND_T("ssubw", wide_sub, 0), B_AND_T("usubw", wide_sub, UNS), { NULL }
};

/* SSHLLB and others: widen and shift to the left. arg as above. */
static enum step_result shift_long(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es, left, right;
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)];

    if (!sve_shift_amount(bits(insn, 23, 22) << 5 | bits(insn, 20, 16), &es, &left, &right))
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es + 1); i++)
        put(&r, es + 1, i, (uint64_t)iel(&n, es, 2 * i + !!(op->arg & TOP), op->arg & UNS) << left);
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}

static const struct sve_op shift_long_ops[] = {
    B_AND_T("sshll", NULL, 0), B_AND_T("ushll", NULL, UNS), { NULL }
};

/* Narrow: B forms zero the odd elements, T forms leave the even ones alone. */
static void put_narrow(union vreg *d, unsigned es, unsigned i, bool top, uint64_t v)
{
    put(d, es, 2 * i + top, v);
    if (!top)
        put(d, es, 2 * i + 1, 0);
}

enum { ROUND = 64, SAT = 128, SAT_UNS = 256 };

static enum step_result shift_narrow(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es, left, right, w;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];

    if (!sve_shift_amount(bit(insn, 22) << 5 | bits(insn, 20, 16), &es, &left, &right))
        return STEP_UNDEF;
    w = 8u << es;
    for (unsigned i = 0; i < nels(cpu, es + 1); i++) {
        s128 v = iel(&n, es + 1, i, op->arg & UNS);

        if (op->arg & ROUND)
            v += (s128)1 << (right - 1);
        v >>= right;
        if (op->arg & (SAT | SAT_UNS))
            v = saturate(cpu, v, w, op->arg & SAT_UNS);
        put_narrow(d, es, i, op->arg & TOP, (uint64_t)v);
    }
    return STEP_OK;
}

static const struct sve_op shift_narrow_ops[] = {
    B_AND_T("shrn", NULL, UNS), B_AND_T("rshrn", NULL, UNS | ROUND),
    B_AND_T("sqshrn", NULL, SAT), B_AND_T("sqrshrn", NULL, SAT | ROUND),
    B_AND_T("uqshrn", NULL, UNS | SAT_UNS), B_AND_T("uqrshrn", NULL, UNS | SAT_UNS | ROUND),
    B_AND_T("sqshrun", NULL, SAT_UNS), B_AND_T("sqrshrun", NULL, SAT_UNS | ROUND), { NULL }
};

static enum step_result extract_narrow(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es, tsz = bit(insn, 22) << 2 | bits(insn, 20, 19);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];

    if (tsz != 1 && tsz != 2 && tsz != 4)
        return STEP_UNDEF;
    es = tsz >> 1;
    for (unsigned i = 0; i < nels(cpu, es + 1); i++)
        put_narrow(d, es, i, op->arg & TOP, saturate(cpu, iel(&n, es + 1, i, op->arg & UNS),
                                                     8u << es, op->arg & SAT_UNS));
    return STEP_OK;
}

static const struct sve_op extract_narrow_ops[] = {
    B_AND_T("sqxtn", NULL, SAT), B_AND_T("uqxtn", NULL, UNS | SAT_UNS),
    B_AND_T("sqxtun", NULL, SAT_UNS), { NULL }
};

/* The upper half of a sum or difference. */
static enum step_result high_narrow(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), w = 4u << es;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++) {
        uint64_t v = (uint64_t)op->wide(el(&n, es, i), el(&m, es, i));

        if (op->arg & ROUND)
            v += 1ull << (w - 1);
        put_narrow(d, es - 1, i, op->arg & TOP, v >> w);
    }
    return STEP_OK;
}

static const struct sve_op high_narrow_ops[] = {
    B_AND_T("addhn", wide_add, 0), B_AND_T("raddhn", wide_add, ROUND),
    B_AND_T("subhn", wide_sub, 0), B_AND_T("rsubhn", wide_sub, ROUND), { NULL }
};

/* Pairwise add and accumulate into wide elements. */
static enum step_result pairwise_long(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(d, es, i, el(d, es, i) + (uint64_t)(iel(&n, es - 1, 2 * i, op->arg) +
                                                    iel(&n, es - 1, 2 * i + 1, op->arg)));
    return STEP_OK;
}
static const struct sve_op pairwise_long_ops[] = {
    { "sadalp", { NULL }, 0, 0 }, { "uadalp", { NULL }, 0, 1 }, { NULL }
};

/* Add or subtract with the carry in the odd elements of Zm. arg: 1 T, 2 subtract. */
static enum step_result add_carry_long(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = 2 + bit(insn, 22), w = 8u << es;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    for (unsigned i = 0; i < nels(cpu, es); i += 2) {
        uint64_t a = el(&n, es, i + (op->arg & 1));
        u128 sum;

        if (op->arg & 2)
            a = ~a & ones(w);
        sum = (u128)el(d, es, i) + a + (el(&m, es, i + 1) & 1);
        put(d, es, i, (uint64_t)sum);
        put(d, es, i + 1, (uint64_t)(sum >> w) & 1);
    }
    return STEP_OK;
}
static const struct sve_op add_carry_long_ops[] = {
    { "adclb", { NULL }, 0, 0 }, { "adclt", { NULL }, 0, 1 },
    { "sbclb", { NULL }, 0, 2 }, { "sbclt", { NULL }, 0, 3 }, { NULL }
};

/* EORBT and EORTB: arg is where the result and the element of Zn are. */
static enum step_result interleaved_eor(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), top = (unsigned)op->arg;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)];
    union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    for (unsigned i = 0; i < nels(cpu, es); i += 2)
        put(d, es, i + top, el(&n, es, i + top) ^ el(&m, es, i + 1 - top));
    return STEP_OK;
}
static const struct sve_op interleaved_eor_ops[] = {
    { "eorbt", { NULL }, 0, 0 }, { "eortb", { NULL }, 0, 1 }, { NULL }
};

/* PMULLB and PMULLT. The size field is 0 for a 128-bit result. */
static enum step_result poly_long(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), top = (unsigned)op->arg;
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    if (es == 2)
        return STEP_UNDEF;
    for (unsigned i = 0; es == 0 && i < nels(cpu, 3); i += 2)
        r.d[i] = poly_mul(n.d[i + top], m.d[i + top], &r.d[i + 1]);
    for (unsigned i = 0; es && i < nels(cpu, es); i++)
        put(&r, es, i, poly_mul(el(&n, es - 1, 2 * i + top), el(&m, es - 1, 2 * i + top), NULL));
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}
static const struct sve_op poly_long_ops[] = {
    { "pmullb", { NULL }, 0, 0 }, { "pmullt", { NULL }, 0, 1 }, { NULL }
};

/* ---- Complex numbers ---- */

/* CADD and SQCADD: rotate the second operand by 90 or 270 degrees. */
static enum step_result complex_add(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), w = 8u << es;
    bool minus = bit(insn, 10);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], m = cpu->vr[bits(insn, 9, 5)];

    for (unsigned i = 0; i < nels(cpu, es); i += 2) {
        s128 re = sel(d, es, i), im = sel(d, es, i + 1);
        s128 mr = sel(&m, es, i), mi = sel(&m, es, i + 1);

        re = minus ? re + mi : re - mi;
        im = minus ? im - mr : im + mr;
        put(d, es, i, op->arg ? saturate(cpu, re, w, false) : (uint64_t)re);
        put(d, es, i + 1, op->arg ? saturate(cpu, im, w, false) : (uint64_t)im);
    }
    return STEP_OK;
}
static const struct sve_op complex_add_ops[] = {
    { "cadd", { NULL }, 0, 0 }, { "sqcadd", { NULL }, 0, 1 }, { NULL }
};

/* CMLA and SQRDCMLAH; index is the pair of Zm to use, or -1. */
static void complex_multiply(struct cpu *cpu, uint32_t insn, const struct sve_op *op, unsigned es,
                             unsigned rm, int index)
{
    unsigned rot = bits(insn, 11, 10), w = 8u << es;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[rm];

    for (unsigned i = 0; i < nels(cpu, es); i += 2) {
        unsigned j = index < 0 ? i : in_segment(es, i, 2 * (unsigned)index);
        int64_t a = sel(&n, es, i + (rot & 1));
        int64_t b[2] = { sel(&m, es, j + (rot & 1)), sel(&m, es, j + !(rot & 1)) };
        bool sub[2] = { rot == 1 || rot == 2, rot >= 2 };

        for (unsigned k = 0; k < 2; k++) {
            uint64_t acc = el(d, es, i + k);

            if (op->arg)
                acc = sqrdmlah(cpu, sext(acc, w), a, b[k], w, sub[k]);
            else if (sub[k])
                acc -= (uint64_t)a * (uint64_t)b[k];
            else
                acc += (uint64_t)a * (uint64_t)b[k];
            put(d, es, i + k, acc);
        }
    }
}

static enum step_result complex_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    complex_multiply(cpu, insn, op, bits(insn, 23, 22), bits(insn, 20, 16), -1);
    return STEP_OK;
}

static enum step_result complex_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    if (bit(insn, 22))
        complex_multiply(cpu, insn, op, 2, bits(insn, 19, 16), (int)bit(insn, 20));
    else
        complex_multiply(cpu, insn, op, 1, bits(insn, 18, 16), (int)bits(insn, 20, 19));
    return STEP_OK;
}
static const struct sve_op complex_ops[] = {
    { "cmla", { NULL }, 0, 0 }, { "sqrdcmlah", { NULL }, 0, 1 }, { NULL }
};

/* ---- Dot products ---- */

/* arg: 1 the first operand is unsigned, 2 the second is. */
static void dot_product(struct cpu *cpu, uint32_t insn, unsigned es, unsigned rm, int index,
                        unsigned uns)
{
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[rm];

    for (unsigned i = 0; i < nels(cpu, es); i++) {
        unsigned j = index < 0 ? i : in_segment(es, i, (unsigned)index);
        uint64_t acc = el(d, es, i);

        for (unsigned k = 0; k < 4; k++)
            acc += (uint64_t)(iel(&n, es - 2, 4 * i + k, uns & 1) *
                              iel(&m, es - 2, 4 * j + k, uns & 2));
        put(d, es, i, acc);
    }
}

static enum step_result dot_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);

    if (es < 2)
        return STEP_UNDEF;
    dot_product(cpu, insn, es, bits(insn, 20, 16), -1, (unsigned)op->arg);
    return STEP_OK;
}

static enum step_result dot_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    if (bit(insn, 22))
        dot_product(cpu, insn, 3, bits(insn, 19, 16), (int)bit(insn, 20), (unsigned)op->arg);
    else
        dot_product(cpu, insn, 2, bits(insn, 18, 16), (int)bits(insn, 20, 19), (unsigned)op->arg);
    return STEP_OK;
}
static const struct sve_op dot_ops[] = {
    { "sdot", { NULL }, 0, 0 }, { "udot", { NULL }, 0, 3 }, { "usdot", { NULL }, 0, 1 },
    { "sudot", { NULL }, 0, 2 }, { NULL }
};

static void complex_dot(struct cpu *cpu, uint32_t insn, unsigned es, unsigned rm, int index)
{
    unsigned rot = bits(insn, 11, 10);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[rm];

    for (unsigned i = 0; i < nels(cpu, es); i++) {
        unsigned j = index < 0 ? i : in_segment(es, i, (unsigned)index);
        uint64_t acc = el(d, es, i);

        for (unsigned k = 0; k < 4; k += 2) {
            acc += (uint64_t)(sel(&n, es - 2, 4 * i + k) * sel(&m, es - 2, 4 * j + k + (rot & 1)));
            if (rot == 0 || rot == 3)
                acc -= (uint64_t)(sel(&n, es - 2, 4 * i + k + 1) *
                                  sel(&m, es - 2, 4 * j + k + !(rot & 1)));
            else
                acc += (uint64_t)(sel(&n, es - 2, 4 * i + k + 1) *
                                  sel(&m, es - 2, 4 * j + k + !(rot & 1)));
        }
        put(d, es, i, acc);
    }
}

static enum step_result cdot_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);

    (void)op;
    if (es < 2)
        return STEP_UNDEF;
    complex_dot(cpu, insn, es, bits(insn, 20, 16), -1);
    return STEP_OK;
}

static enum step_result cdot_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    if (bit(insn, 22))
        complex_dot(cpu, insn, 3, bits(insn, 19, 16), (int)bit(insn, 20));
    else
        complex_dot(cpu, insn, 2, bits(insn, 18, 16), (int)bits(insn, 20, 19));
    return STEP_OK;
}
static const struct sve_op cdot_ops[] = { { "cdot", { NULL } }, { NULL } };

/* ---- Instructions that do what an Advanced SIMD one does, on every 128 bits ---- */

typedef enum step_result simd_exec(struct cpu *cpu, uint32_t insn);

static enum step_result each_segment(struct cpu *cpu, simd_exec *exec, uint32_t simd, unsigned rm)
{
    unsigned regs[3] = { bits(simd, 4, 0), bits(simd, 9, 5), rm };
    union vreg saved[3], r = { 0 };
    enum step_result res = STEP_OK;

    for (unsigned k = 0; k < 3; k++)
        saved[k] = cpu->vr[regs[k]];
    for (unsigned i = 0; res == STEP_OK && i < nels(cpu, 3); i += 2) {
        for (unsigned k = 0; k < 3; k++)
            memcpy(&cpu->vr[regs[k]], &saved[k].d[i], 16);
        res = exec(cpu, simd);
        memcpy(&r.d[i], &cpu->vr[regs[0]], 16);
        if (res == STEP_OK)
            cpu->pc -= 4;               /* the caller advances it */
    }
    for (unsigned k = 0; k < 3; k++)
        cpu->vr[regs[k]] = saved[k];
    if (res == STEP_OK)
        cpu->vr[regs[0]] = r;
    return res;
}

/* arg is its encoding without registers: Vd, Vn and, except for AES, Vm are the same. */
static enum step_result as_simd(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    return each_segment(cpu, exec_simd, (uint32_t)op->arg | (insn & 0x1f03ff), bits(insn, 20, 16));
}
static const struct sve_op simd_ops[] = {
    { "smmla", { NULL }, 0, 0x4e80a400 }, { "ummla", { NULL }, 0, 0x6e80a400 },
    { "usmmla", { NULL }, 0, 0x4e80ac00 }, { "bfdot", { NULL }, 0, 0x6e40fc00 },
    { "bfmmla", { NULL }, 0, 0x6e40ec00 }, { "bfmlalb", { NULL }, 0, 0x2ec0fc00 },
    { "bfmlalt", { NULL }, 0, 0x6ec0fc00 }, { NULL }
};

/* The index is H:L:M or, for BFDOT, H:L. */
static enum step_result as_simd_indexed(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned index = bits(insn, 20, 19) << 1 | bit(insn, 11);
    uint32_t simd = (uint32_t)op->arg | (insn & 0x703ff);

    if (!strcmp(op->name, "bfdot"))
        index = bits(insn, 20, 19) << 1;
    simd |= (index >> 2) << 11 | (index >> 1 & 1) << 21 | (index & 1) << 20;
    return each_segment(cpu, exec_simd, simd, bits(insn, 18, 16));
}
static const struct sve_op simd_indexed_ops[] = {
    { "bfdot", { NULL }, 0, 0x4f40f000 }, { "bfmlalb", { NULL }, 0, 0x0fc0f000 },
    { "bfmlalt", { NULL }, 0, 0x4fc0f000 }, { NULL }
};

static enum step_result sm4_key(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    return each_segment(cpu, exec_crypto, 0xce60c800 | (insn & 0x1f03ff),
                        bits(insn, 20, 16));
}
static const struct sve_op sm4_key_ops[] = { { "sm4ekey", { NULL } }, { NULL } };

static enum step_result aes(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned rd = bits(insn, 4, 0), rn = op->arg & 0x2000 ? rd : bits(insn, 9, 5);

    return each_segment(cpu, exec_crypto, (uint32_t)op->arg | rn << 5 | rd, rd);
}
static const struct sve_op aes_ops[] = {
    { "aese", { NULL }, 0, 0x4e284800 }, { "aesd", { NULL }, 0, 0x4e285800 },
    { "sm4e", { NULL }, 0, (int)0xcec08400 }, { NULL }
};
static const struct sve_op aesmc_ops[] = {
    { "aesmc", { NULL }, 0, 0x4e286800 }, { "aesimc", { NULL }, 0, 0x4e287800 }, { NULL }
};

/* ---- Bit permutation and histograms ---- */

BINARY(op_rax1, a ^ ror(b, 63, 64))

static uint64_t op_bext(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)
{
    uint64_t r = 0;

    (void)cpu;
    for (unsigned i = 0, k = 0; i < w; i++)
        if (b >> i & 1)
            r |= (a >> i & 1) << k++;
    return r;
}

static uint64_t op_bdep(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)
{
    uint64_t r = 0;

    (void)cpu;
    for (unsigned i = 0, k = 0; i < w; i++)
        if (b >> i & 1)
            r |= (a >> k++ & 1) << i;
    return r;
}

static uint64_t op_bgrp(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)
{
    unsigned n = (unsigned)__builtin_popcountll(b);

    return op_bext(cpu, a, b, w) | (n < w ? op_bext(cpu, a, ~b & ones(w), w) << n : 0);
}

static const struct sve_op bit_ops[] = {
    { "bext", { op_bext } }, { "bdep", { op_bdep } }, { "bgrp", { op_bgrp } }, { NULL }
};

static enum step_result rax1(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    (void)op;
    for (unsigned i = 0; i < nels(cpu, 3); i++)
        r.d[i] = op_rax1(cpu, n.d[i], m.d[i], 64);
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}
static const struct sve_op rax1_ops[] = { { "rax1", { NULL } }, { NULL } };

/* How many active elements of Zm up to this one equal the element of Zn. */
static enum step_result histcnt(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn);
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    (void)op;
    if (es < 2)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++) {
        unsigned count = 0;

        for (unsigned j = 0; active(pg, es, i) && j <= i; j++)
            count += active(pg, es, j) && el(&n, es, i) == el(&m, es, j);
        put(&r, es, i, count);
    }
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}
static const struct sve_op histcnt_ops[] = { { "histcnt", { NULL } }, { NULL } };

static enum step_result histseg(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    union vreg r = { 0 }, n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    (void)op;
    if (bits(insn, 23, 22))
        return STEP_UNDEF;
    for (unsigned i = 0; i < cpu->vl; i++)
        for (unsigned j = 0; j < 16; j++)
            r.b[i] += n.b[i] == m.b[in_segment(0, i, j)];
    cpu->vr[bits(insn, 4, 0)] = r;
    return STEP_OK;
}
static const struct sve_op histseg_ops[] = { { "histseg", { NULL } }, { NULL } };

/* ---- Reductions to a scalar ---- */

/* arg: 1 signed sum, 2 unsigned sum, both to 64 bits; 0 anything else */
static enum step_result reduce(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn), w = 8u << es;
    union vreg n = cpu->vr[bits(insn, 9, 5)];
    uint64_t acc = 0;

    if (!size_ok(op, es))
        return STEP_UNDEF;
    if (op->binary == op_smax)
        acc = 1ull << (w - 1);
    else if (op->binary == op_smin)
        acc = ones(w - 1);
    else if (op->binary == op_umin || op->binary == op_and)
        acc = ones(w);
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i)) {
            if (op->arg)
                acc += (uint64_t)iel(&n, es, i, op->arg == 2);
            else
                acc = op->binary(cpu, acc, el(&n, es, i), w) & ones(w);
        }
    cpu->vr[bits(insn, 4, 0)] = (union vreg){ .d = { acc, 0 } };
    return STEP_OK;
}
static const struct sve_op reduce_ops[] = {
    { "saddv", { op_add }, 0x7, 1 }, { "uaddv", { op_add }, 0, 2 }, { "smaxv", { op_smax } },
    { "sminv", { op_smin } }, { "umaxv", { op_umax } }, { "uminv", { op_umin } },
    { "orv", { op_orr } }, { "eorv", { op_eor } }, { "andv", { op_and } }, { NULL }
};

static const struct sve_op pair_ops[] = {
    { "addp", { op_add } }, { "smaxp", { op_smax } }, { "sminp", { op_smin } },
    { "umaxp", { op_umax } }, { "uminp", { op_umin } }, { NULL }
};

const struct sve_family sve_int_families[] = {
    { "z_p_zz_", pred_vectors, binary_ops }, { "z_zz_", vectors, binary_ops },
    { "z_p_zz_", pred_pairs, pair_ops }, { "z_p_zw_", pred_wide, binary_ops },
    { "z_zw_", wide, binary_ops }, { "z_zi_", add_immediate, add_immediate_ops },
    { "z_zi_", max_immediate, max_immediate_ops },
    { "z_zi_", logical_immediate, logical_immediate_ops }, { "z_i_", logical_immediate, dupm_ops },
    { "z_p_zi_", pred_shift, shift_ops }, { "z_zi_", shift, shift_ops },
    { "z_zi_", shift_insert, shift_insert_ops }, { "z_zzi_", shift_insert, shift_insert_ops },
    { "z_zzi_", xar, xar_ops }, { "z_p_z_m", pred_unary, unary_ops },
    { "z_z_m", pred_unary, unary_ops }, { "z_p_zzz_", pred_accumulate, ternary_ops },
    { "z_p_zzz_", pred_multiply_add, mad_ops }, { "z_zzz_", accumulate, ternary_ops },
    { "z_zzzi_h", accumulate_indexed, ternary_ops }, { "z_zzzi_s", accumulate_indexed, ternary_ops },
    { "z_zzzi_d", accumulate_indexed, ternary_ops }, { "z_zzi_h", accumulate_indexed, ternary_ops },
    { "z_zzi_s", accumulate_indexed, ternary_ops }, { "z_zzi_d", accumulate_indexed, ternary_ops },
    { "z_zzz_", bitwise3, bitwise3_ops }, { "z_zz_", long_vectors, long_ops },
    { "z_zzz_", long_vectors, long_accumulate_ops }, { "z_zzi_s", long_indexed, long_ops },
    { "z_zzi_d", long_indexed, long_ops }, { "z_zzzi_s", long_indexed, long_accumulate_ops },
    { "z_zzzi_d", long_indexed, long_accumulate_ops },
    { "z_zz_", wide_and_narrow, wide_and_narrow_ops }, { "z_zi_", shift_long, shift_long_ops },
    { "z_zi_", shift_narrow, shift_narrow_ops }, { "z_zz_", extract_narrow, extract_narrow_ops },
    { "z_zz_", high_narrow, high_narrow_ops }, { "z_p_z_", pairwise_long, pairwise_long_ops },
    { "z_zzz_", add_carry_long, add_carry_long_ops },
    { "z_zz_", interleaved_eor, interleaved_eor_ops }, { "z_zz_", poly_long, poly_long_ops },
    { "z_zz_q", poly_long, poly_long_ops }, { "z_zz_", complex_add, complex_add_ops },
    { "z_zzz_", complex_vectors, complex_ops }, { "z_zzzi_h", complex_indexed, complex_ops },
    { "z_zzzi_s", complex_indexed, complex_ops }, { "z_zzz_", dot_vectors, dot_ops },
    { "z_zzz_s", dot_vectors, dot_ops }, { "z_zzzi_s", dot_indexed, dot_ops },
    { "z_zzzi_d", dot_indexed, dot_ops }, { "z_zzz_", cdot_vectors, cdot_ops },
    { "z_zzzi_s", cdot_indexed, cdot_ops }, { "z_zzzi_d", cdot_indexed, cdot_ops },
    { "z_zzz_", as_simd, simd_ops }, { "z_zzzi_", as_simd_indexed, simd_indexed_ops },
    { "z_zz_", sm4_key, sm4_key_ops }, { "z_zz_", aes, aes_ops }, { "z_z_", aes, aesmc_ops }, { "z_zz_", vectors, bit_ops },
    { "z_zz_", rax1, rax1_ops }, { "z_p_zz_", histcnt, histcnt_ops },
    { "z_zz_", histseg, histseg_ops }, { "r_p_z_", reduce, reduce_ops },
    { NULL }
};

/* ---- Finding the function ---- */

struct found {
    bool known;
    bool illegal;                   /* in streaming mode */
    bool accesses;                  /* memory */
    unsigned needs;                 /* for instructions of SME: enum sme_need */
    sve_form *run;                  /* null if it is not implemented */
    const struct sve_op *op;
    const struct sve_access *memory;
    const struct sme_array *array;
};

/* What an instruction needs beyond SVE being enabled, from its features and name. */
static unsigned sme_needs(const char *features, const char *name)
{
    const char *form = strchr(name, '_');

    if (strstr(features, "FEAT_SVE|") || strstr(features, "FEAT_SVE2|") ||
        !strstr(features, "FEAT_SME"))
        return 0;
    if (strstr(name, "zt") && !strncmp(name, "luti", 4))
        return SME_ACCESS | SME_STREAMING | SME_ZA | SME_ZT0;
    if (strstr(form, "_zt"))
        return SME_ACCESS | SME_ZA | SME_ZT0;
    if (!strcmp(form, "_za_ri_") || !strcmp(form, "_za_i_"))
        return SME_ACCESS | SME_ZA;
    if (!strcmp(form, "_r_i_") || !strcmp(form, "_r_ri_"))
        return SME_ACCESS;
    return SME_ACCESS | SME_STREAMING | (strstr(form, "za") ? SME_ZA : 0);
}

/* Is an instruction legal in streaming mode? Later versions of SME add some more. */
static bool in_streaming_mode(const char *features)
{
    static const char *const known[] = {
        "FEAT_SME", "FEAT_SME2", "FEAT_SME_I16I64", "FEAT_SME_F64F64"
    };

    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        size_t n = strlen(known[i]);

        for (const char *p = features; (p = strstr(p, known[i])); p += n)
            if (!p[n] || p[n] == '|' || p[n] == ' ')
                return true;
    }
    return false;
}

static void find(struct found *f, const char *name)
{
    static const struct sve_family *const all[] = {
        sve_int_families, sve_perm_families, sve_pred_families, sve_fp_families,
        sme_families, sme_multi_families,
    };
    const char *form = strchr(name, '_') + 1;
    size_t len = (size_t)(form - 1 - name);

    f->known = true;
    if ((f->needs & SME_ZA) && (f->array = sme_parse_array(name)))
        return;
    if ((f->needs & SME_ZA) || strstr(name, "_zt") || strstr(name, "_mz"))
        ;                           /* sme.c and sme_multi.c have those */
    else if (!strncmp(name, "ld", 2) || !strncmp(name, "st", 2) || !strncmp(name, "prf", 3)) {
        f->memory = sve_parse_access(name);
        return;
    }
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        for (const struct sve_family *fam = all[i]; fam->form; fam++) {
            if (strcasecmp(fam->form, form))
                continue;
            for (const struct sve_op *op = fam->ops; op->name; op++)
                if (strlen(op->name) == len && !strncasecmp(op->name, name, len)) {
                    f->run = fam->run;
                    f->op = op;
                    return;
                }
        }
}

/* Bytes in a vector: a power of two not above any of the limits. */
static unsigned vector_length(const struct cpu *cpu, const uint64_t control[4], unsigned bytes)
{

    for (unsigned el = cpu->el ? cpu->el : 1; el <= cpu->m->start_el || el == 1; el++) {
        unsigned limit = ((unsigned)(control[el] & 15) + 1) * 16;

        if (el == 1 && !cpu->el && (cpu->hcr & HCR_TGE))
            continue;
        bytes = limit < bytes ? limit : bytes;
    }
    return 1u << (31 - __builtin_clz(bytes));
}

static unsigned sve_length(const struct cpu *cpu)
{
    return vector_length(cpu, cpu->zcr, cpu->m->max_vl);
}

unsigned sme_length(const struct cpu *cpu)
{
    return vector_length(cpu, cpu->smcr, MAX_VL);
}

bool sve_enabled(struct cpu *cpu, bool registers_only)
{
    unsigned zen = cpu->cpacr >> 16 & 3, target = 0;

    if (cpu->el <= 1 && !(cpu->hcr & HCR_TGE) && (!(zen & 1) || (zen == 1 && !cpu->el)))
        target = 1;
    else if (cpu->m->start_el >= 2 && cpu->el <= 2 && (cpu->cptr[2] >> 8 & 1))
        target = 2;
    else if (cpu->m->start_el >= 3 && !(cpu->cptr[3] >> 8 & 1))
        target = 3;
    /* A trap of FP and SIMD to a lower level comes first. */
    if (!registers_only && !fp_enabled(cpu) && (!target || cpu->trap.target_el < target))
        return false;
    if (!target)
        return true;
    trap(cpu, EC_SVE, 0);
    cpu->trap.target_el = target;
    return false;
}

/* When an instruction traps, reserved encodings are still undefined; only running them tells. */
static bool reserved(const struct cpu *cpu, uint32_t insn, const struct found *f)
{
    static _Thread_local struct cpu copy;

    if (!f->run || f->accesses)
        return false;
    memcpy(&copy, cpu, sizeof(copy));
    copy.vl = MAX_VL;           /* that a vector is too short is found out after traps */
    return f->run(&copy, insn, f->op) == STEP_UNDEF;
}

enum step_result exec_sve(struct cpu *cpu, uint32_t insn)
{
    static _Thread_local struct { uint32_t insn; const struct found *f; } cache[4096];
    static _Thread_local struct found *found;           /* for each row of the table */
    static const struct found missing = { .known = true };
    unsigned slot = (insn * 0x9e3779b1u) >> 20;
    const struct found *f;
    enum step_result res;
    uint32_t qc;

    if (!cache[slot].f || cache[slot].insn != insn) {
        const struct a64_encoding *e = a64_lookup(insn);

        if (!found && !(found = calloc(a64_nencodings, sizeof(*found))))
            abort();
        cache[slot].insn = insn;
        cache[slot].f = &missing;
        if (e && a64_supported(e)) {
            struct found *row = &found[e - a64_encodings];

            if (!row->known) {
                row->accesses = !strncmp(e->name, "ld", 2) || !strncmp(e->name, "st", 2);
                row->needs = sme_needs(e->features, e->name);
                row->illegal = !in_streaming_mode(e->features);
                find(row, e->name);
            }
            cache[slot].f = row;
        }
    }
    f = cache[slot].f;
    if (!f->run && !f->memory && !f->array)
        return STEP_UNDEF;
    if (cpu->sm || f->needs) {
        /* In streaming mode, SME's controls apply. */
        if (!sme_enabled(cpu, f->needs | SME_ACCESS) || (f->illegal && sme_illegal(cpu)))
            return reserved(cpu, insn, f) ? STEP_UNDEF : STEP_TRAP;
        cpu->vl = sme_length(cpu);
    } else {
        if (!sve_enabled(cpu, false))
            return reserved(cpu, insn, f) ? STEP_UNDEF : STEP_TRAP;
        cpu->vl = sve_length(cpu);
    }
    qc = cpu->fp.flags & FPSR_QC;           /* SVE saturates without recording it */
    res = f->memory ? sve_memory(cpu, insn, f->memory) :
          f->array ? sme_array(cpu, insn, f->array) : f->run(cpu, insn, f->op);
    cpu->fp.flags = (cpu->fp.flags & ~(uint32_t)FPSR_QC) | qc;
    if (res == STEP_OK)
        cpu->pc += 4;
    return res;
}
