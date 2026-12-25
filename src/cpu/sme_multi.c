/* SME2 instructions on groups of two or four vectors, and those of ZT0. */
#include <string.h>

#include "cpu/sme.h"
#include "mem/mmu.h"

/* ---- Arithmetic ---- */

static enum fp_format fmt_w(unsigned w) { return w == 16 ? FP_HALF : w == 32 ? FP_SINGLE : FP_DOUBLE; }

#define FLOAT(name, fn) \
    static uint64_t name(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w) \
    { \
        return fn(fmt_w(w), a, b, &cpu->fp); \
    }
FLOAT(f_max, fp_max)
FLOAT(f_min, fp_min)
FLOAT(f_maxnm, fp_maxnm)
FLOAT(f_minnm, fp_minnm)

#define INTEGER(name, expr) \
    static uint64_t name(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w) \
    { \
        int64_t sa = sext(a, w), sb = sext(b, w); \
        int shift = (int)(sb < -128 ? -128 : sb > 128 ? 128 : sb); \
        (void)cpu; (void)sa; (void)shift; \
        return expr; \
    }
INTEGER(i_add, a + b)
INTEGER(i_smax, sa > sb ? a : b)
INTEGER(i_smin, sa < sb ? a : b)
INTEGER(i_umax, a > b ? a : b)
INTEGER(i_umin, a < b ? a : b)
INTEGER(i_srshl, shift_var(cpu, sa, shift, w, false, true, false))
INTEGER(i_urshl, shift_var(cpu, (s128)a, shift, w, true, true, false))
INTEGER(i_sqdmulh, sqdmulh(cpu, sa, sb, w, false))

/* The second operand is a group of registers if bit 12 is set, and otherwise one. */
static enum step_result multi_binary(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), regs = bit(insn, 11) ? 4 : 2;
    unsigned zdn = bits(insn, 4, 0) & ~(regs - 1);
    unsigned zm = bit(insn, 12) ? bits(insn, 20, 16) & ~(regs - 1) : bits(insn, 19, 16);
    union vreg m[4];

    if (!size_ok(op, es))
        return STEP_UNDEF;
    for (unsigned r = 0; r < regs; r++)
        m[r] = cpu->vr[bit(insn, 12) ? zm + r : zm];
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < nels(cpu, es); i++)
            put(&cpu->vr[zdn + r], es, i,
                op->binary(cpu, el(&cpu->vr[zdn + r], es, i), el(&m[r], es, i), 8u << es));
    return STEP_OK;
}
#define NOT_BYTES 0xe
static const struct sve_op multi_binary_ops[] = {
    { "smax", { i_smax } }, { "smin", { i_smin } }, { "umax", { i_umax } }, { "umin", { i_umin } },
    { "fmax", { f_max }, NOT_BYTES }, { "fmin", { f_min }, NOT_BYTES },
    { "fmaxnm", { f_maxnm }, NOT_BYTES }, { "fminnm", { f_minnm }, NOT_BYTES },
    { "srshl", { i_srshl } }, { "urshl", { i_urshl } }, { "add", { i_add } },
    { "sqdmulh", { i_sqdmulh } }, { NULL }
};

/* Limit elements of Zd between those of Zn and Zm. arg: registers */
static enum step_result clamp(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), regs = (unsigned)op->arg, w = 8u << es;
    unsigned zd = bits(insn, 4, 0) & ~(regs - 1);
    union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];

    if (!size_ok(op, es))
        return STEP_UNDEF;
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < nels(cpu, es); i++) {
            uint64_t v = el(&cpu->vr[zd + r], es, i);

            if (op->binary == f_maxnm)
                v = f_minnm(cpu, f_maxnm(cpu, el(&n, es, i), v, w), el(&m, es, i), w);
            else if (op->binary == i_smax)
                v = i_smin(cpu, i_smax(cpu, el(&n, es, i), v, w), el(&m, es, i), w);
            else
                v = i_umin(cpu, i_umax(cpu, el(&n, es, i), v, w), el(&m, es, i), w);
            put(&cpu->vr[zd + r], es, i, v);
        }
    return STEP_OK;
}
#define CLAMPS(regs) (const struct sve_op[]){ \
        { "sclamp", { i_smax }, 0, regs }, { "uclamp", { i_umax }, 0, regs }, \
        { "fclamp", { f_maxnm }, NOT_BYTES, regs }, { NULL } }

/* SEL: from the first group where the counter says so, else from the second. */
static enum step_result select_multi(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), regs = (unsigned)op->arg, n = nels(cpu, es);
    unsigned zn = bits(insn, 9, 5) & ~(regs - 1), zm = bits(insn, 20, 16) & ~(regs - 1);
    unsigned zd = bits(insn, 4, 0) & ~(regs - 1);
    uint64_t mask[4];
    union vreg d[4];

    sve_counter_mask(cpu, 8 + bits(insn, 12, 10), mask);
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < n; i++)
            put(&d[r], es, i, el(&cpu->vr[(active(mask[r], es, i) ? zn : zm) + r], es, i));
    for (unsigned r = 0; r < regs; r++)
        memcpy(&cpu->vr[zd + r], &d[r], cpu->vl);
    return STEP_OK;
}
#define SELECT(regs) (const struct sve_op[]){ { "sel", { NULL }, 0, regs }, { NULL } }

/* ---- Rearranging ---- */

/* Element i of size 1 << es bytes, for es up to 4 (128 bits). */
static void copy_element(union vreg *d, unsigned to, const union vreg *s, unsigned from, unsigned es)
{
    memcpy(&d->b[to << es], &s->b[from << es], 1u << es);
}

/* Interleave the registers of a group, or undo that. arg: registers, + 8 to undo, + 16 for .Q */
static enum step_result zip(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = op->arg & 16 ? 4 : bits(insn, 23, 22), regs = op->arg & 7;
    unsigned zd = bits(insn, 4, 0) & ~(regs - 1), part = nels(cpu, es) / regs;
    union vreg s[4], d[4];

    if (!part)
        return STEP_UNDEF;
    if (regs == 2) {
        s[0] = cpu->vr[bits(insn, 9, 5)];
        s[1] = cpu->vr[bits(insn, 20, 16)];
    } else {
        memcpy(s, &cpu->vr[bits(insn, 9, 7) << 2], sizeof(s));
    }
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < part; i++)
            for (unsigned k = 0; k < regs; k++)
                if (op->arg & 8)
                    copy_element(&d[k], r * part + i, &s[r], regs * i + k, es);
                else
                    copy_element(&d[r], regs * i + k, &s[k], r * part + i, es);
    for (unsigned r = 0; r < regs; r++)
        memcpy(&cpu->vr[zd + r], &d[r], cpu->vl);
    return STEP_OK;
}
#define ZIPS(arg) (const struct sve_op[]){ { "zip", { NULL }, 0, arg }, { "uzp", { NULL }, 0, arg + 8 }, { NULL } }

/* SUNPK and UUNPK: widen the elements of one or two registers. arg: registers, + 8 unsigned */
static enum step_result unpack(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), regs = op->arg & 7, zd = bits(insn, 4, 0) & ~(regs - 1);
    unsigned zn = bits(insn, 9, 5) & ~(regs / 2 - 1), n = nels(cpu, es);
    union vreg s[2] = { cpu->vr[zn], cpu->vr[(zn + 1) % 32] };

    if (!es)
        return STEP_UNDEF;
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < n; i++)
            put(&cpu->vr[zd + r], es, i, (uint64_t)iel(&s[r / 2], es - 1, r % 2 * n + i, op->arg & 8));
    return STEP_OK;
}
#define UNPACKS(regs) (const struct sve_op[]){ \
        { "sunpk", { NULL }, 0, regs }, { "uunpk", { NULL }, 0, regs + 8 }, { NULL } }

/* Look 2- or 4-bit indexes up in ZT0. arg: bits in one, + 8 * registers */
static enum step_result look_up(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned width = op->arg & 7, regs = (unsigned)op->arg >> 3, es = bits(insn, 13, 12);
    unsigned zd = bits(insn, 4, 0) & ~(regs - 1), n;
    /* The number of the segment of Zn to use ends just above a fixed bit. */
    unsigned part = bits(insn, width == 2 ? 17 : 16, regs == 1 ? 14 : regs == 2 ? 15 : 16);
    unsigned parts = (8u << es) / (width * regs);
    union vreg s = cpu->vr[bits(insn, 9, 5)];

    if (es == 3 || !parts)
        return STEP_UNDEF;
    n = nels(cpu, es);
    part %= parts;
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < n; i++) {
            unsigned at = ((part * regs + r) * n + i) * width;

            put(&cpu->vr[zd + r], es, i, cpu->zt0.s[s.b[at / 8] >> at % 8 & ones(width)]);
        }
    return STEP_OK;
}
#define LUTS(regs) (const struct sve_op[]){ \
        { "luti2", { NULL }, 0, 2 + 8 * regs }, { "luti4", { NULL }, 0, 4 + 8 * regs }, { NULL } }

/* ---- Conversion ---- */

enum { TO_SIGNED, TO_UNSIGNED, FROM_SIGNED, FROM_UNSIGNED, ROUND };

/* Between single precision and integers, or to integral values. arg: which, and the rounding */
static enum step_result convert(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned regs = bit(insn, 20) ? 4 : 2, how = op->arg & 7;
    unsigned zn = bits(insn, 9, 5) & ~(regs - 1), zd = bits(insn, 4, 0) & ~(regs - 1);
    union vreg s[4];

    memcpy(s, &cpu->vr[zn], regs * sizeof(s[0]));
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < nels(cpu, 2); i++) {
            uint32_t v = s[r].s[i];

            if (how == ROUND)
                v = (uint32_t)fp_round_int(FP_SINGLE, v, op->arg >> 3, false, &cpu->fp);
            else if (how >= FROM_SIGNED)
                v = (uint32_t)fp_from_int(FP_SINGLE, v, 0, 32, how == FROM_UNSIGNED, &cpu->fp);
            else
                v = (uint32_t)fp_to_int(FP_SINGLE, v, 0, 32, how == TO_UNSIGNED, RM_ZERO, &cpu->fp);
            cpu->vr[zd + r].s[i] = v;
        }
    return STEP_OK;
}
static const struct sve_op convert_ops[] = {
    { "fcvtzs", { NULL }, 0, TO_SIGNED }, { "fcvtzu", { NULL }, 0, TO_UNSIGNED },
    { "scvtf", { NULL }, 0, FROM_SIGNED }, { "ucvtf", { NULL }, 0, FROM_UNSIGNED },
    { "frintn", { NULL }, 0, ROUND | RM_NEAREST << 3 }, { "frintp", { NULL }, 0, ROUND | RM_PLUS << 3 },
    { "frintm", { NULL }, 0, ROUND | RM_MINUS << 3 }, { "frinta", { NULL }, 0, ROUND | RM_AWAY << 3 },
    { NULL }
};

/*
 * Narrow a group of registers into one, after a rounding shift right. Results are in
 * order, or interleaved (names ending in N).
 */
enum { FROM_UNS = 1, TO_UNS = 2, INTERLEAVE = 4, FLOAT16 = 8, BFLOAT16 = 16 };

static void narrow(struct cpu *cpu, uint32_t insn, int how, unsigned regs, unsigned es,
                   unsigned to, unsigned shift)
{
    unsigned zn = bits(insn, 9, 5) & ~(regs - 1), n = nels(cpu, es);
    union vreg s[4], *d = &cpu->vr[bits(insn, 4, 0)];

    memcpy(s, &cpu->vr[zn], regs * sizeof(s[0]));
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < n; i++) {
            s128 v = iel(&s[r], es, i, how & FROM_UNS);
            uint64_t x;

            if (shift)
                v = (v + ((s128)1 << (shift - 1))) >> shift;
            if (how & (FLOAT16 | BFLOAT16)) {
                bool ahp = cpu->fp.ahp;

                cpu->fp.ahp = false;
                x = fp_convert(how & FLOAT16 ? FP_HALF : FP_BFLOAT, FP_SINGLE, el(&s[r], es, i), &cpu->fp);
                cpu->fp.ahp = ahp;
            } else {
                x = saturate(cpu, v, 8u << to, how & TO_UNS);
            }
            put(d, to, how & INTERLEAVE ? regs * i + r : r * n + i, x);
        }
}

static enum step_result narrow_two(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    narrow(cpu, insn, op->arg, 2, 2, 1, 0);
    return STEP_OK;
}
static const struct sve_op narrow_two_ops[] = {
    { "fcvt", { NULL }, 0, FLOAT16 }, { "fcvtn", { NULL }, 0, FLOAT16 | INTERLEAVE },
    { "bfcvt", { NULL }, 0, BFLOAT16 }, { "bfcvtn", { NULL }, 0, BFLOAT16 | INTERLEAVE },
    { "sqcvt", { NULL }, 0, 0 }, { "sqcvtu", { NULL }, 0, TO_UNS },
    { "uqcvt", { NULL }, 0, FROM_UNS | TO_UNS }, { "sqcvtn", { NULL }, 0, INTERLEAVE },
    { "sqcvtun", { NULL }, 0, TO_UNS | INTERLEAVE },
    { "uqcvtn", { NULL }, 0, FROM_UNS | TO_UNS | INTERLEAVE }, { NULL }
};

static enum step_result narrow_four(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bit(insn, 23) ? 3 : 2;

    narrow(cpu, insn, op->arg, 4, es, es - 2, 0);
    return STEP_OK;
}
static const struct sve_op narrow_four_ops[] = {
    { "sqcvt", { NULL }, 0, 0 }, { "sqcvtu", { NULL }, 0, TO_UNS },
    { "uqcvt", { NULL }, 0, FROM_UNS | TO_UNS }, { "sqcvtn", { NULL }, 0, INTERLEAVE },
    { "sqcvtun", { NULL }, 0, TO_UNS | INTERLEAVE },
    { "uqcvtn", { NULL }, 0, FROM_UNS | TO_UNS | INTERLEAVE }, { NULL }
};

static const struct sve_op shift_narrow_ops[] = {
    { "sqrshr", { NULL }, 0, 0 }, { "sqrshru", { NULL }, 0, TO_UNS },
    { "uqrshr", { NULL }, 0, FROM_UNS | TO_UNS }, { "sqrshrn", { NULL }, 0, INTERLEAVE },
    { "sqrshrun", { NULL }, 0, TO_UNS | INTERLEAVE },
    { "uqrshrn", { NULL }, 0, FROM_UNS | TO_UNS | INTERLEAVE }, { NULL }
};
static enum step_result shift_narrow_two(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    narrow(cpu, insn, op->arg, 2, 2, 1, 16 - bits(insn, 19, 16));
    return STEP_OK;
}
static enum step_result shift_narrow_four(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bit(insn, 23) ? 3 : 2;

    if (!bits(insn, 23, 22))
        return STEP_UNDEF;
    narrow(cpu, insn, op->arg, 4, es, es - 2,
           es == 3 ? 64 - (bit(insn, 22) << 5 | bits(insn, 20, 16)) : 32 - bits(insn, 20, 16));
    return STEP_OK;
}

/* ---- Widening products into one vector ---- */

/* arg: 0 SDOT, 3 UDOT, 4 FDOT */
static enum step_result dot_two(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    bool fp = op->arg & 4, uns = op->arg & 1;
    bool indexed = fp ? !bit(insn, 15) : bit(insn, 23);
    unsigned zm = indexed ? bits(insn, 18, 16) : bits(insn, 20, 16), index = bits(insn, 20, 19);
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[zm];

    for (unsigned i = 0; i < nels(cpu, 2); i++) {
        unsigned j = indexed ? in_segment(1, 2 * i, 2 * index) : 2 * i;

        if (fp)
            d->s[i] = (uint32_t)fp_dot_h(d->s[i], n.h[2 * i], n.h[2 * i + 1], m.h[j], m.h[j + 1],
                                         &cpu->fp);
        else
            d->s[i] += (uint32_t)(iel(&n, 1, 2 * i, uns) * iel(&m, 1, j, uns) +
                                  iel(&n, 1, 2 * i + 1, uns) * iel(&m, 1, j + 1, uns));
    }
    return STEP_OK;
}
static const struct sve_op dot_two_ops[] = {
    { "sdot", { NULL }, 0, 0 }, { "udot", { NULL }, 0, 3 }, { NULL }
};
static const struct sve_op fdot_ops[] = { { "fdot", { NULL }, 0, 4 }, { NULL } };

/* BFMLSLB and BFMLSLT. arg: 1 odd elements */
static enum step_result bf_subtract(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    bool indexed = !bit(insn, 15);
    unsigned zm = indexed ? bits(insn, 18, 16) : bits(insn, 20, 16);
    unsigned index = bits(insn, 20, 19) << 1 | bit(insn, 11), odd = (unsigned)op->arg;
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[zm];

    for (unsigned i = 0; i < nels(cpu, 2); i++) {
        uint32_t a = (n.h[2 * i + odd] ^ 0x8000u) << 16;
        uint32_t b = (uint32_t)m.h[indexed ? in_segment(1, 2 * i, index) : 2 * i + odd] << 16;

        d->s[i] = (uint32_t)fp_muladd(FP_SINGLE, d->s[i], a, b, &cpu->fp);
    }
    return STEP_OK;
}
static const struct sve_op bf_subtract_ops[] = {
    { "bfmlslb", { NULL }, 0, 0 }, { "bfmlslt", { NULL }, 0, 1 }, { NULL }
};

/* REVD: swap the halves of each 128 bits. */
static enum step_result reverse_doublewords(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    union vreg *d = &cpu->vr[bits(insn, 4, 0)], n = cpu->vr[bits(insn, 9, 5)];

    (void)op;
    for (unsigned i = 0; i < nels(cpu, 4); i++)
        if (active(pg3(cpu, insn), 4, i)) {
            d->d[2 * i] = n.d[2 * i + 1];
            d->d[2 * i + 1] = n.d[2 * i];
        }
    return STEP_OK;
}
static const struct sve_op revd_ops[] = { { "revd", { NULL } }, { NULL } };

/* ADDHA and ADDVA: add a vector to every row or column of a tile. arg: 1 to columns */
static enum step_result add_to_tile(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bit(insn, 22) ? 3 : 2, tile = bits(insn, es - 1, 0);
    uint64_t pn = pg3(cpu, insn), pm = cpu->p[bits(insn, 15, 13)] & all_true(cpu);
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)];

    for (unsigned row = 0; row < nels(cpu, es); row++)
        for (unsigned col = 0; col < nels(cpu, es); col++) {
            union vreg *d = &cpu->za[tile + (row << es)];

            if (active(pn, es, row) && active(pm, es, col))
                put(d, es, col, el(d, es, col) + el(n, es, op->arg ? row : col));
        }
    return STEP_OK;
}
static const struct sve_op add_to_tile_ops[] = {
    { "addha", { NULL }, 0, 0 }, { "addva", { NULL }, 0, 1 }, { NULL }
};

/* ---- Loads and stores of two or four vectors, consecutive or spread out ---- */

static enum step_result load_multi(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned regs = bit(insn, 15) ? 4 : 2, es = bits(insn, 14, 13), n = nels(cpu, es);
    unsigned rn = bits(insn, 9, 5), size = 1u << es, z[4];
    bool spread = bit(insn, 24), store = bit(insn, 21);
    uint64_t base, mask[4], addr[4][MAX_VL];
    union vreg data[4] = { 0 };

    (void)op;
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    base = reg_sp(cpu, rn);
    if (bit(insn, 22))
        base += (uint64_t)(sext(bits(insn, 19, 16), 4) * (int64_t)(regs * cpu->vl));
    else
        base += reg_zr(cpu, bits(insn, 20, 16)) << es;
    cpu->tag_unchecked = rn == 31 && bit(insn, 22);
    sve_counter_mask(cpu, 8 + bits(insn, 12, 10), mask);
    for (unsigned r = 0; r < regs; r++) {
        z[r] = spread ? (bits(insn, 4, 0) & (15 + 16 / regs)) + r * (16 / regs)
                      : (bits(insn, 4, 0) & ~(regs - 1)) + r;
        for (unsigned i = 0; i < n; i++)
            addr[r][i] = base + (r * n + i) * size;
        if (store && !sve_can_store(cpu, addr[r], mask[r], es, size))
            return STEP_FAULT;
    }
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < n; i++)
            if (active(mask[r], es, i) &&
                (store ? !mem_store(cpu, addr[r][i], size, &cpu->vr[z[r]].b[i * size], cpu->idx)
                       : !mem_load(cpu, addr[r][i], size, &data[r].b[i * size], cpu->idx)))
                return STEP_FAULT;
    for (unsigned r = 0; !store && r < regs; r++)
        memcpy(&cpu->vr[z[r]], &data[r], cpu->vl);
    return STEP_OK;
}
#define SIZES(name) { name "b", { NULL } }, { name "h", { NULL } }, { name "w", { NULL } }, { name "d", { NULL } }
static const struct sve_op load_multi_ops[] = {
    SIZES("ld1"), SIZES("ldnt1"), SIZES("st1"), SIZES("stnt1"), { NULL }
};

const struct sve_family sme_multi_families[] = {
    { "mz_zzv_2x1", multi_binary, multi_binary_ops }, { "mz_zzv_4x1", multi_binary, multi_binary_ops },
    { "mz_zzw_2x2", multi_binary, multi_binary_ops }, { "mz_zzw_4x4", multi_binary, multi_binary_ops },
    { "z_zz_", clamp, CLAMPS(1) }, { "mz_zz_2", clamp, CLAMPS(2) }, { "mz_zz_4", clamp, CLAMPS(4) },
    { "mz_p_zz_2", select_multi, SELECT(2) }, { "mz_p_zz_4", select_multi, SELECT(4) },
    { "mz_zz_2", zip, ZIPS(2) }, { "mz_zz_2q", zip, ZIPS(2 + 16) }, { "mz_z_4", zip, ZIPS(4) },
    { "mz_z_4q", zip, ZIPS(4 + 16) }, { "mz_z_2", unpack, UNPACKS(2) },
    { "mz_z_4", unpack, UNPACKS(4) }, { "z_ztz_", look_up, LUTS(1) },
    { "mz2_ztz_1", look_up, LUTS(2) }, { "mz4_ztz_1", look_up, LUTS(4) },
    { "mz_z_2", convert, convert_ops }, { "mz_z_4", convert, convert_ops },
    { "z_mz2_", narrow_two, narrow_two_ops }, { "z_mz4_", narrow_four, narrow_four_ops },
    { "z_mz2_", shift_narrow_two, shift_narrow_ops },
    { "z_mz4_", shift_narrow_four, shift_narrow_ops }, { "z32_zzz_", dot_two, dot_two_ops },
    { "z32_zzzi_", dot_two, dot_two_ops }, { "z_zzz_", dot_two, fdot_ops },
    { "z_zzzi_", dot_two, fdot_ops }, { "z_zzz_", bf_subtract, bf_subtract_ops },
    { "z_zzzi_", bf_subtract, bf_subtract_ops }, { "z_p_z_m", reverse_doublewords, revd_ops },
    { "za_pp_z_32", add_to_tile, add_to_tile_ops }, { "za_pp_z_64", add_to_tile, add_to_tile_ops },
    { "mz_p_br_2", load_multi, load_multi_ops }, { "mz_p_br_4", load_multi, load_multi_ops },
    { "mz_p_bi_2", load_multi, load_multi_ops }, { "mz_p_bi_4", load_multi, load_multi_ops },
    { "mzx_p_br_2x8", load_multi, load_multi_ops }, { "mzx_p_br_4x4", load_multi, load_multi_ops },
    { "mzx_p_bi_2x8", load_multi, load_multi_ops }, { "mzx_p_bi_4x4", load_multi, load_multi_ops },
    { NULL }
};
