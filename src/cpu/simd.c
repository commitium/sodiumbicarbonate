/* Advanced SIMD data processing. Scalar floating point is in fpscalar.c. */
#include <string.h>

#include "cpu/internal.h"
#include "cpu/simd.h"

typedef __int128 s128;
typedef unsigned __int128 u128;

/* Element access; es is log2 of the element size in bytes. */
static uint64_t el(const union vreg *v, unsigned es, unsigned i)
{
    switch (es) {
    case 0: return v->b[i];
    case 1: return v->h[i];
    case 2: return v->s[i];
    default: return v->d[i];
    }
}

static int64_t sel(const union vreg *v, unsigned es, unsigned i)
{
    return sext(el(v, es, i), 8u << es);
}

/* Element as a mathematical integer. */
static s128 iel(const union vreg *v, unsigned es, unsigned i, bool uns)
{
    return uns ? (s128)el(v, es, i) : (s128)sel(v, es, i);
}

static void put(union vreg *v, unsigned es, unsigned i, uint64_t x)
{
    switch (es) {
    case 0: v->b[i] = (uint8_t)x; break;
    case 1: v->h[i] = (uint16_t)x; break;
    case 2: v->s[i] = (uint32_t)x; break;
    default: v->d[i] = x;
    }
}

static enum step_result done(struct cpu *cpu, unsigned rd, const union vreg *r)
{
    cpu->vr[rd] = *r;
    cpu->pc += 4;
    return STEP_OK;
}

static uint64_t saturate(struct cpu *cpu, s128 v, unsigned width, bool uns)
{
    s128 max = uns ? ((s128)1 << width) - 1 : ((s128)1 << (width - 1)) - 1;
    s128 min = uns ? 0 : -((s128)1 << (width - 1));

    if (v > max || v < min) {
        cpu->fp.flags |= FPSR_QC;
        v = v > max ? max : min;
    }
    return (uint64_t)v & ones(width);
}

static enum fp_format fmt_of(unsigned es)
{
    return es == 1 ? FP_HALF : es == 2 ? FP_SINGLE : FP_DOUBLE;
}

static uint64_t fneg(enum fp_format f, uint64_t v)
{
    return v ^ 1ull << (fp_width(f) - 1);
}

static uint64_t fabs_bits(enum fp_format f, uint64_t v)
{
    return v & ~(1ull << (fp_width(f) - 1));
}

/* SSHL and friends: shift by a signed amount, left when positive. */
static uint64_t shift_var(struct cpu *cpu, s128 a, int sh, unsigned width, bool uns,
                          bool round, bool sat)
{
    s128 v;

    if (sh >= 0) {
        if (sh >= (int)width) {
            if (!sat || !a)
                return 0;
            v = a > 0 ? ((s128)1 << 100) : -((s128)1 << 100);
        } else {
            v = a * ((s128)1 << sh);
        }
        return sat ? saturate(cpu, v, width, uns) : (uint64_t)v & ones(width);
    }
    sh = -sh > 65 ? 65 : -sh;
    if (round)
        a += (s128)1 << (sh - 1);
    v = a >> sh;
    return sat ? saturate(cpu, v, width, uns) : (uint64_t)v & ones(width);
}

static uint64_t poly_mul(uint64_t a, uint64_t b, uint64_t *hi)
{
    u128 r = 0;

    for (int i = 0; i < 64; i++)
        if (b >> i & 1)
            r ^= (u128)a << i;
    if (hi)
        *hi = (uint64_t)(r >> 64);
    return (uint64_t)r;
}

static uint64_t sqdmulh(struct cpu *cpu, int64_t a, int64_t b, unsigned width, bool round)
{
    s128 v = (s128)a * b * 2;

    if (round)
        v += (s128)1 << (width - 1);
    return saturate(cpu, v >> width, width, false);
}

static uint64_t sqrdmlah(struct cpu *cpu, int64_t acc, int64_t a, int64_t b, unsigned width,
                         bool sub)
{
    s128 p = (s128)a * b * 2;
    s128 v = (s128)acc * ((s128)1 << width) + (sub ? -p : p) + ((s128)1 << (width - 1));

    return saturate(cpu, v >> width, width, false);
}

/* One lane of an integer three-same operation. False if unallocated. */
static bool int3(struct cpu *cpu, bool u, unsigned op, unsigned es, uint64_t *d,
                 const union vreg *n, const union vreg *m, unsigned i)
{
    unsigned width = 8u << es;
    uint64_t mask = ones(width);
    s128 a = iel(n, es, i, u), b = iel(m, es, i, u);
    int sh = (int8_t)el(m, es, i);
    uint64_t t = mask;

    switch (op) {
    case 0x00: *d = (uint64_t)((a + b) >> 1); break;
    case 0x01: *d = saturate(cpu, a + b, width, u); break;
    case 0x02: *d = (uint64_t)((a + b + 1) >> 1); break;
    case 0x04: *d = (uint64_t)((a - b) >> 1); break;
    case 0x05: *d = saturate(cpu, a - b, width, u); break;
    case 0x06: *d = a > b ? t : 0; break;
    case 0x07: *d = a >= b ? t : 0; break;
    case 0x08: *d = shift_var(cpu, a, sh, width, u, false, false); break;
    case 0x09: *d = shift_var(cpu, a, sh, width, u, false, true); break;
    case 0x0a: *d = shift_var(cpu, a, sh, width, u, true, false); break;
    case 0x0b: *d = shift_var(cpu, a, sh, width, u, true, true); break;
    case 0x0c: *d = (uint64_t)(a > b ? a : b); break;
    case 0x0d: *d = (uint64_t)(a < b ? a : b); break;
    case 0x0e: *d = (uint64_t)(a > b ? a - b : b - a); break;
    case 0x0f: *d += (uint64_t)(a > b ? a - b : b - a); break;
    case 0x10: *d = (uint64_t)(u ? a - b : a + b); break;
    case 0x11:
        if (u)
            *d = a == b ? t : 0;
        else
            *d = (uint64_t)a & (uint64_t)b & mask ? t : 0;
        break;
    case 0x12: *d = u ? *d - (uint64_t)a * (uint64_t)b : *d + (uint64_t)a * (uint64_t)b; break;
    case 0x13: *d = u ? poly_mul((uint64_t)a, (uint64_t)b, NULL) : (uint64_t)a * (uint64_t)b; break;
    case 0x16: *d = sqdmulh(cpu, sel(n, es, i), sel(m, es, i), width, u); break;
    default: return false;
    }
    *d &= mask;
    return true;
}

static uint64_t cmp_mask(bool r)
{
    return r ? ~0ull : 0;
}

static bool fcmp_ge(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    enum fp_order o = fp_compare(f, a, b, true, st);

    return o == FP_GT || o == FP_EQ;
}

static bool fcmp_gt(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return fp_compare(f, a, b, true, st) == FP_GT;
}

/*
 * One lane of a floating-point three-same operation that is not pairwise.
 * hi is bit 23 of the instruction. False if unallocated.
 */
static bool fp3(struct cpu *cpu, bool u, bool hi, unsigned op, enum fp_format f,
                uint64_t *d, uint64_t a, uint64_t b)
{
    struct fp_state *st = &cpu->fp;

    switch ((unsigned)u << 5 | (unsigned)hi << 4 | (op & 0xf)) {
    case 0x08: *d = fp_maxnm(f, a, b, st); break;
    case 0x09: *d = fp_muladd(f, *d, a, b, st); break;
    case 0x0a: *d = fp_add(f, a, b, st); break;
    case 0x0b: *d = fp_mulx(f, a, b, st); break;
    case 0x0c: *d = cmp_mask(fp_compare(f, a, b, false, st) == FP_EQ); break;
    case 0x0e: *d = fp_max(f, a, b, st); break;
    case 0x0f: *d = fp_recps(f, a, b, st); break;
    case 0x18: *d = fp_minnm(f, a, b, st); break;
    case 0x19: *d = fp_muladd(f, *d, fneg(f, a), b, st); break;
    case 0x1a: *d = fp_sub(f, a, b, st); break;
    case 0x1e: *d = fp_min(f, a, b, st); break;
    case 0x1f: *d = fp_rsqrts(f, a, b, st); break;
    case 0x2b: *d = fp_mul(f, a, b, st); break;
    case 0x2c: *d = cmp_mask(fcmp_ge(f, a, b, st)); break;
    case 0x2d: *d = cmp_mask(fcmp_ge(f, fabs_bits(f, a), fabs_bits(f, b), st)); break;
    case 0x2f: *d = fp_div(f, a, b, st); break;
    case 0x3a: *d = fabs_bits(f, fp_sub(f, a, b, st)); break;
    case 0x3c: *d = cmp_mask(fcmp_gt(f, a, b, st)); break;
    case 0x3d: *d = cmp_mask(fcmp_gt(f, fabs_bits(f, a), fabs_bits(f, b), st)); break;
    default: return false;
    }
    return true;
}

static bool fp_pair(struct cpu *cpu, bool hi, unsigned op, enum fp_format f,
                    uint64_t *d, uint64_t a, uint64_t b)
{
    struct fp_state *st = &cpu->fp;

    switch ((unsigned)hi << 4 | (op & 0xf)) {
    case 0x08: *d = fp_maxnm(f, a, b, st); break;
    case 0x0a: *d = fp_add(f, a, b, st); break;
    case 0x0e: *d = fp_max(f, a, b, st); break;
    case 0x18: *d = fp_minnm(f, a, b, st); break;
    case 0x1e: *d = fp_min(f, a, b, st); break;
    default: return false;
    }
    return true;
}

/* FMLAL{2}, FMLSL{2}: widening half-precision multiply-add. index < 0: by vector. */
static enum step_result fmlal(struct cpu *cpu, uint32_t insn, bool sub, bool top, unsigned rm,
                              int index)
{
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5);
    unsigned lanes = bit(insn, 30) ? 4 : 2;
    union vreg r = { 0 };

    for (unsigned i = 0; i < lanes; i++) {
        unsigned j = i + (top ? lanes : 0);
        uint64_t a = cpu->vr[rn].h[j], b = cpu->vr[rm].h[index < 0 ? j : (unsigned)index];

        r.s[i] = (uint32_t)fp_muladd_h(cpu->vr[rd].s[i], sub ? a ^ 0x8000 : a, b, &cpu->fp);
    }
    return done(cpu, rd, &r);
}

static bool is_pairwise_fp(bool u, bool hi, unsigned op)
{
    return u && (op == 0x18 || op == 0x1e || (op == 0x1a && !hi));
}

static enum step_result vec_3same(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 15, 11);
    unsigned rd = bits(insn, 4, 0);
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];
    union vreg d = cpu->vr[rd], r = { 0 };
    unsigned bytes = q ? 16 : 8, lanes = bytes >> size;

    if (op == 0x03) {                       /* bitwise */
        for (unsigned i = 0; i < bytes / 8; i++) {
            uint64_t a = n.d[i], b = m.d[i], c = d.d[i];

            switch ((unsigned)u << 2 | size) {
            case 0: r.d[i] = a & b; break;
            case 1: r.d[i] = a & ~b; break;
            case 2: r.d[i] = a | b; break;
            case 3: r.d[i] = a | ~b; break;
            case 4: r.d[i] = a ^ b; break;
            case 5: r.d[i] = b ^ ((b ^ a) & c); break;      /* BSL */
            case 6: r.d[i] = c ^ ((c ^ a) & b); break;      /* BIT */
            default: r.d[i] = c ^ ((c ^ a) & ~b); break;    /* BIF */
            }
        }
        return done(cpu, rd, &r);
    }
    if (op >= 0x18) {                       /* floating point */
        unsigned es = 2 + (size & 1);
        bool hi = size >> 1;

        if (op == (u ? 0x19 : 0x1d) && !(size & 1))
            return fmlal(cpu, insn, hi, u, bits(insn, 20, 16), -1);
        if (es == 3 && !q)
            return STEP_UNDEF;
        lanes = bytes >> es;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = el(&d, es, i);
            bool ok;

            if (is_pairwise_fp(u, hi, op)) {
                const union vreg *s = i < lanes / 2 ? &n : &m;
                unsigned j = (i * 2) % lanes;

                ok = fp_pair(cpu, hi, op, fmt_of(es), &x, el(s, es, j), el(s, es, j + 1));
            } else {
                ok = fp3(cpu, u, hi, op, fmt_of(es), &x, el(&n, es, i), el(&m, es, i));
            }
            if (!ok)
                return STEP_UNDEF;
            put(&r, es, i, x);
        }
        return done(cpu, rd, &r);
    }

    if (size == 3 && !q)
        return STEP_UNDEF;
    switch (op) {
    case 0x00: case 0x02: case 0x04: case 0x0c: case 0x0d: case 0x0e: case 0x0f:
    case 0x12: case 0x14: case 0x15:
        if (size == 3)
            return STEP_UNDEF;
        break;
    case 0x13:
        if (size == 3 || (u && size))
            return STEP_UNDEF;
        break;
    case 0x16:
        if (size == 0 || size == 3)
            return STEP_UNDEF;
        break;
    case 0x17:
        if (u)
            return STEP_UNDEF;
    }
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x = el(&d, size, i);

        if (op == 0x14 || op == 0x15 || op == 0x17) {       /* pairwise */
            const union vreg *s = i < lanes / 2 ? &n : &m;
            unsigned j = (i * 2) % lanes;
            s128 a = iel(s, size, j, u), b = iel(s, size, j + 1, u);

            x = (uint64_t)(op == 0x17 ? a + b : (a > b) == (op == 0x14) ? a : b);
        } else if (!int3(cpu, u, op, size, &x, &n, &m, i)) {
            return STEP_UNDEF;
        }
        put(&r, size, i, x);
    }
    return done(cpu, rd, &r);
}

static enum step_result vec_3same_fp16(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), u = bit(insn, 29), hi = bit(insn, 23);
    unsigned op = 0x18 | bits(insn, 13, 11), rd = bits(insn, 4, 0);
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];
    union vreg d = cpu->vr[rd], r = { 0 };
    unsigned lanes = q ? 8 : 4;

    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x = d.h[i];
        bool ok;

        if (is_pairwise_fp(u, hi, op)) {
            const union vreg *s = i < lanes / 2 ? &n : &m;
            unsigned j = (i * 2) % lanes;

            ok = fp_pair(cpu, hi, op, FP_HALF, &x, s->h[j], s->h[j + 1]);
        } else {
            ok = fp3(cpu, u, hi, op, FP_HALF, &x, n.h[i], m.h[i]);
        }
        if (!ok)
            return STEP_UNDEF;
        r.h[i] = (uint16_t)x;
    }
    return done(cpu, rd, &r);
}

static enum step_result scalar_3same(struct cpu *cpu, uint32_t insn, bool fp16)
{
    bool u = bit(insn, 29), hi = bit(insn, 23);
    unsigned size = bits(insn, 23, 22);
    unsigned op = fp16 ? 0x18 | bits(insn, 13, 11) : bits(insn, 15, 11);
    unsigned rd = bits(insn, 4, 0);
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)], *m = &cpu->vr[bits(insn, 20, 16)];
    uint64_t x = cpu->vr[rd].d[0];
    union vreg r = { 0 };

    if (op >= 0x18) {
        unsigned es = fp16 ? 1 : 2 + (size & 1);

        switch ((unsigned)u << 5 | (unsigned)hi << 4 | (op & 0xf)) {
        case 0x0b: case 0x0c: case 0x0f: case 0x1f: case 0x2c: case 0x2d:
        case 0x3a: case 0x3c: case 0x3d:
            break;
        default:
            return STEP_UNDEF;
        }
        fp3(cpu, u, hi, op, fmt_of(es), &x, el(n, es, 0), el(m, es, 0));
        put(&r, es, 0, x);
        return done(cpu, rd, &r);
    }
    switch (op) {
    case 0x01: case 0x05: case 0x09: case 0x0b:
        break;
    case 0x06: case 0x07: case 0x08: case 0x0a: case 0x10: case 0x11:
        if (size != 3)
            return STEP_UNDEF;
        break;
    case 0x16:
        if (size == 0 || size == 3)
            return STEP_UNDEF;
        break;
    default:
        return STEP_UNDEF;
    }
    if (!int3(cpu, u, op, size, &x, n, m, 0))
        return STEP_UNDEF;
    put(&r, size, 0, x);
    return done(cpu, rd, &r);
}

/* Rounding mode encoded in the FRINT* and FCVT* opcodes, from bits hi and op[0]. */
static enum fp_round rint_mode(bool hi, unsigned low)
{
    static const enum fp_round modes[] = { RM_NEAREST, RM_MINUS, RM_PLUS, RM_ZERO };

    return modes[(unsigned)hi << 1 | low];
}

/*
 * One lane of a floating-point two-register operation that keeps the element
 * size. False if unallocated.
 */
static bool fp2(struct cpu *cpu, bool u, bool hi, unsigned op, unsigned es, uint64_t *d,
                uint64_t a)
{
    enum fp_format f = fmt_of(es);
    struct fp_state *st = &cpu->fp;
    unsigned width = 8u << es;

    switch ((unsigned)hi << 5 | op) {
    case 0x2c: *d = cmp_mask(u ? fcmp_ge(f, a, 0, st) : fcmp_gt(f, a, 0, st)); break;
    case 0x2d:
        *d = cmp_mask(u ? fcmp_ge(f, 0, a, st) : fp_compare(f, a, 0, false, st) == FP_EQ);
        break;
    case 0x2e:
        if (u)
            return false;
        *d = cmp_mask(fcmp_gt(f, 0, a, st));
        break;
    case 0x2f: *d = u ? fneg(f, a) : fabs_bits(f, a); break;
    case 0x18:                              /* FRINTN, FRINTA */
        *d = fp_round_int(f, a, u ? RM_AWAY : RM_NEAREST, false, st);
        break;
    case 0x19:                              /* FRINTM, FRINTX */
        *d = fp_round_int(f, a, u ? st->rm : RM_MINUS, u, st);
        break;
    case 0x38:                              /* FRINTP */
        if (u)
            return false;
        *d = fp_round_int(f, a, RM_PLUS, false, st);
        break;
    case 0x39:                              /* FRINTZ, FRINTI */
        *d = fp_round_int(f, a, u ? st->rm : RM_ZERO, false, st);
        break;
    case 0x1e: case 0x1f:                   /* FRINT32Z/X, FRINT64Z/X */
        if (es == 1)
            return false;
        *d = fp_round_int_n(f, a, u ? st->rm : RM_ZERO, op & 1 ? 64 : 32, st);
        break;
    case 0x1a: case 0x1b: case 0x3a: case 0x3b:
        *d = fp_to_int(f, a, 0, width, u, rint_mode(hi, op & 1), st);
        break;
    case 0x1c: *d = fp_to_int(f, a, 0, width, u, RM_AWAY, st); break;
    case 0x1d: *d = fp_from_int(f, a, 0, width, u, st); break;
    case 0x3c:                              /* URECPE, URSQRTE */
        if (es != 2)
            return false;
        *d = u ? fp_ursqrte((uint32_t)a) : fp_urecpe((uint32_t)a);
        break;
    case 0x3d: *d = u ? fp_rsqrte(f, a, st) : fp_recpe(f, a, st); break;
    case 0x3f:
        if (!u)
            return false;
        *d = fp_sqrt(f, a, st);
        break;
    default: return false;
    }
    return true;
}

static uint64_t fcvtxn(struct cpu *cpu, uint64_t a)
{
    enum fp_round rm = cpu->fp.rm;
    uint64_t r;

    cpu->fp.rm = RM_ODD;
    r = fp_convert(FP_SINGLE, FP_DOUBLE, a, &cpu->fp);
    cpu->fp.rm = rm;
    return r;
}

/* One lane of an integer two-register operation that keeps the element size. */
static bool int2(struct cpu *cpu, bool u, unsigned op, unsigned es, uint64_t *d,
                 const union vreg *n, unsigned i)
{
    unsigned width = 8u << es;
    int64_t a = sel(n, es, i);
    uint64_t v = el(n, es, i), t;

    switch (op) {
    case 0x03:                              /* SUQADD, USQADD */
        if (u)
            *d = saturate(cpu, (s128)(*d & ones(width)) + a, width, true);
        else
            *d = saturate(cpu, (s128)sext(*d, width) + v, width, false);
        break;
    case 0x04:                              /* CLS, CLZ */
        t = u ? v : (v ^ (uint64_t)(a >> 1)) & ones(width - 1);
        t = t ? (unsigned)__builtin_clzll(t) - (64 - width) : width;
        *d = u ? t : t - 1;
        break;
    case 0x07: *d = saturate(cpu, u ? -(s128)a : a < 0 ? -(s128)a : a, width, false); break;
    case 0x08: *d = (u ? a >= 0 : a > 0) ? ~0ull : 0; break;
    case 0x09: *d = (u ? a <= 0 : a == 0) ? ~0ull : 0; break;
    case 0x0a:
        if (u)
            return false;
        *d = a < 0 ? ~0ull : 0;
        break;
    case 0x0b: *d = u || a < 0 ? -(uint64_t)a : (uint64_t)a; break;
    default: return false;
    }
    return true;
}

/* XTN, SQXTN, SQXTUN, UQXTN on one double-width lane. */
static uint64_t narrow(struct cpu *cpu, bool u, unsigned op, unsigned es, const union vreg *n,
                       unsigned i)
{
    unsigned width = 8u << es;

    if (op == 0x12 && !u)
        return el(n, es + 1, i);
    return saturate(cpu, iel(n, es + 1, i, u && op == 0x14), width, u);
}

static enum step_result vec_2misc(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 16, 12);
    unsigned rd = bits(insn, 4, 0), bytes = q ? 16 : 8, lanes = bytes >> size;
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg d = cpu->vr[rd], r = { 0 };

    switch (op) {
    case 0x00: case 0x01: {                 /* REV64, REV32, REV16 */
        unsigned group = op == 1 ? 1 : u ? 2 : 3;   /* log2 bytes */

        if (size >= group || (op == 1 && u))
            return STEP_UNDEF;
        for (unsigned i = 0; i < lanes; i++)
            put(&r, size, i ^ ((1u << (group - size)) - 1), el(&n, size, i));
        return done(cpu, rd, &r);
    }
    case 0x02: case 0x06:                   /* [SU]ADDLP, [SU]ADALP */
        if (size == 3)
            return STEP_UNDEF;
        for (unsigned i = 0; i < lanes / 2; i++) {
            uint64_t s = (uint64_t)(iel(&n, size, 2 * i, u) + iel(&n, size, 2 * i + 1, u));

            put(&r, size + 1, i, op == 6 ? s + el(&d, size + 1, i) : s);
        }
        return done(cpu, rd, &r);
    case 0x05:                              /* CNT, NOT, RBIT */
        if (size > u)
            return STEP_UNDEF;
        for (unsigned i = 0; i < bytes; i++) {
            uint8_t b = n.b[i];

            if (!u) {
                r.b[i] = (uint8_t)__builtin_popcount(b);
            } else if (!size) {
                r.b[i] = (uint8_t)~b;
            } else {
                for (int k = 0; k < 8; k++)
                    r.b[i] |= (uint8_t)((b >> k & 1) << (7 - k));
            }
        }
        return done(cpu, rd, &r);
    case 0x12: case 0x14:                   /* narrowing; Q selects the half */
        if (size == 3)
            return STEP_UNDEF;
        if (q)
            r.d[0] = d.d[0];
        for (unsigned i = 0; i < 8u >> size; i++)
            put(&r, size, i + (q ? 8u >> size : 0), narrow(cpu, u, op, size, &n, i));
        return done(cpu, rd, &r);
    case 0x13:                              /* SHLL */
        if (!u || size == 3)
            return STEP_UNDEF;
        for (unsigned i = 0; i < 8u >> size; i++)
            put(&r, size + 1, i, el(&n, size, i + (q ? 8u >> size : 0)) << (8u << size));
        return done(cpu, rd, &r);
    case 0x16:                              /* FCVTN, FCVTXN, BFCVTN */
        if (size > 2 || (u && size != 1))
            return STEP_UNDEF;
        if (q)
            r.d[0] = d.d[0];
        if (size == 1) {
            for (unsigned i = 0; i < 2; i++)
                r.s[i + (q ? 2 : 0)] = (uint32_t)(u ? fcvtxn(cpu, n.d[i])
                    : fp_convert(FP_SINGLE, FP_DOUBLE, n.d[i], &cpu->fp));
        } else {
            for (unsigned i = 0; i < 4; i++)
                r.h[i + (q ? 4 : 0)] = (uint16_t)fp_convert(size ? FP_BFLOAT : FP_HALF,
                                                            FP_SINGLE, n.s[i], &cpu->fp);
        }
        return done(cpu, rd, &r);
    case 0x17:                              /* FCVTL */
        if (u || size > 1)
            return STEP_UNDEF;
        if (size)
            for (unsigned i = 0; i < 2; i++)
                r.d[i] = fp_convert(FP_DOUBLE, FP_SINGLE, n.s[i + (q ? 2 : 0)], &cpu->fp);
        else
            for (unsigned i = 0; i < 4; i++)
                r.s[i] = (uint32_t)fp_convert(FP_SINGLE, FP_HALF, n.h[i + (q ? 4 : 0)], &cpu->fp);
        return done(cpu, rd, &r);
    }

    if (op >= 0x18 || (op >= 0x0c && op <= 0x0f)) {
        unsigned es = 2 + (size & 1);

        if (es == 3 && !q)
            return STEP_UNDEF;
        for (unsigned i = 0; i < bytes >> es; i++) {
            uint64_t x;

            if (!fp2(cpu, u, size >> 1, op, es, &x, el(&n, es, i)))
                return STEP_UNDEF;
            put(&r, es, i, x);
        }
        return done(cpu, rd, &r);
    }
    if (size == 3 && (!q || op == 4))
        return STEP_UNDEF;
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x = el(&d, size, i);

        if (!int2(cpu, u, op, size, &x, &n, i))
            return STEP_UNDEF;
        put(&r, size, i, x);
    }
    return done(cpu, rd, &r);
}

static enum step_result vec_2misc_fp16(struct cpu *cpu, uint32_t insn)
{
    unsigned op = bits(insn, 16, 12), lanes = bit(insn, 30) ? 8 : 4;
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg r = { 0 };

    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x;

        if (!fp2(cpu, bit(insn, 29), bit(insn, 23), op, 1, &x, n.h[i]))
            return STEP_UNDEF;
        r.h[i] = (uint16_t)x;
    }
    return done(cpu, bits(insn, 4, 0), &r);
}

static enum step_result scalar_2misc(struct cpu *cpu, uint32_t insn, bool fp16)
{
    bool u = bit(insn, 29), hi = bit(insn, 23);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 16, 12), rd = bits(insn, 4, 0);
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    uint64_t x = cpu->vr[rd].d[0];
    union vreg r = { 0 };
    unsigned es = size;

    if (op == 0x12 || op == 0x14) {
        if (fp16 || size == 3 || (op == 0x12 && !u))
            return STEP_UNDEF;
        x = narrow(cpu, u, op, size, &n, 0);
    } else if (op == 0x16) {
        if (fp16 || !u || size != 1)
            return STEP_UNDEF;
        x = fcvtxn(cpu, n.d[0]);
        es = 2;
    } else if (op >= 0x18 || op >= 0x0c) {
        es = fp16 ? 1 : 2 + (size & 1);
        switch ((unsigned)hi << 5 | op) {
        case 0x3f:                          /* FRECPX */
            if (u)
                return STEP_UNDEF;
            x = fp_recpx(fmt_of(es), el(&n, es, 0), &cpu->fp);
            break;
        case 0x2c: case 0x2d: case 0x2e: case 0x1a: case 0x1b: case 0x1c: case 0x1d:
        case 0x3a: case 0x3b: case 0x3d:
            if (!fp2(cpu, u, hi, op, es, &x, el(&n, es, 0)))
                return STEP_UNDEF;
            break;
        default:
            return STEP_UNDEF;
        }
    } else {
        if (fp16 || op == 4 || (op >= 8 && size != 3))
            return STEP_UNDEF;
        if (!int2(cpu, u, op, size, &x, &n, 0))
            return STEP_UNDEF;
    }
    put(&r, es, 0, x);
    return done(cpu, rd, &r);
}

static enum step_result scalar_pairwise(struct cpu *cpu, uint32_t insn)
{
    bool u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 16, 12);
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg r = { 0 };
    uint64_t x;
    unsigned es;

    if (op == 0x1b) {                       /* ADDP */
        if (u || size != 3)
            return STEP_UNDEF;
        r.d[0] = n.d[0] + n.d[1];
        return done(cpu, bits(insn, 4, 0), &r);
    }
    /* FMAXNMP, FADDP, FMAXP and the minimum forms. */
    if (!u && (size & 1))
        return STEP_UNDEF;
    es = u ? 2 + (size & 1) : 1;
    if (op == 0x0d && size >> 1)
        return STEP_UNDEF;
    if (op == 0x0c)
        op = 0x18;
    else if (op == 0x0d)
        op = 0x1a;
    else if (op == 0x0f)
        op = 0x1e;
    else
        return STEP_UNDEF;
    if (!fp_pair(cpu, size >> 1, op, fmt_of(es), &x, el(&n, es, 0), el(&n, es, 1)))
        return STEP_UNDEF;
    put(&r, es, 0, x);
    return done(cpu, bits(insn, 4, 0), &r);
}

static enum step_result vec_across(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 16, 12);
    unsigned lanes = (q ? 16u : 8u) >> size;
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg r = { 0 };

    if (op == 0x0c || op == 0x0f) {         /* FMAXNMV, FMAXV, minimums */
        unsigned es = u ? 2 : 1;
        uint64_t v[8];

        if ((size & 1) || (u && !q))
            return STEP_UNDEF;
        lanes = (q ? 16u : 8u) >> es;
        for (unsigned i = 0; i < lanes; i++)
            v[i] = el(&n, es, i);
        /* The reduction is a balanced tree. */
        for (; lanes > 1; lanes /= 2)
            for (unsigned i = 0; i < lanes / 2; i++)
                fp_pair(cpu, size >> 1, op == 0x0c ? 0x18 : 0x1e, fmt_of(es), &v[i],
                        v[2 * i], v[2 * i + 1]);
        put(&r, es, 0, v[0]);
        return done(cpu, bits(insn, 4, 0), &r);
    }
    if (size == 3 || (size == 2 && !q))
        return STEP_UNDEF;
    s128 acc = iel(&n, size, 0, u);
    for (unsigned i = 1; i < lanes; i++) {
        s128 v = iel(&n, size, i, u);

        switch (op) {
        case 0x03: case 0x1b: acc += v; break;
        case 0x0a: acc = v > acc ? v : acc; break;
        case 0x1a: acc = v < acc ? v : acc; break;
        default: return STEP_UNDEF;
        }
    }
    if (op == 0x1b && u)
        return STEP_UNDEF;
    put(&r, op == 0x03 ? size + 1 : size, 0, (uint64_t)acc);
    return done(cpu, bits(insn, 4, 0), &r);
}

/* SQDMULL and its accumulating forms on widened lanes. */
static uint64_t sqdmull(struct cpu *cpu, unsigned op, int64_t acc, int64_t a, int64_t b,
                        unsigned wide)
{
    int64_t p = sext(saturate(cpu, (s128)a * b * 2, wide, false), wide);

    if (op == 0)
        return (uint64_t)p;
    return saturate(cpu, op == 1 ? (s128)acc + p : (s128)acc - p, wide, false);
}

static enum step_result vec_3diff(struct cpu *cpu, uint32_t insn, bool scalar)
{
    bool q = bit(insn, 30) && !scalar, u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 15, 12);
    unsigned rd = bits(insn, 4, 0), width = 8u << size;
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];
    union vreg d = cpu->vr[rd], r = { 0 };
    unsigned lanes = 8u >> size, off = q ? lanes : 0;

    if (scalar) {
        if (u || (op != 0x9 && op != 0xb && op != 0xd))
            return STEP_UNDEF;
        lanes = 1;
    }
    if (op == 0xe) {                        /* PMULL */
        if (u || (size != 0 && size != 3))
            return STEP_UNDEF;
        if (size == 3) {
            r.d[0] = poly_mul(n.d[q], m.d[q], &r.d[1]);
        } else {
            for (unsigned i = 0; i < 8; i++)
                r.h[i] = (uint16_t)poly_mul(n.b[i + off], m.b[i + off], NULL);
        }
        return done(cpu, rd, &r);
    }
    if (size == 3 || op == 0xf)
        return STEP_UNDEF;
    if (op == 0x9 || op == 0xb || op == 0xd)
        if (u || size == 0)
            return STEP_UNDEF;
    if (op == 4 || op == 6) {               /* narrowing: [R]ADDHN, [R]SUBHN */
        if (q)
            r.d[0] = d.d[0];
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t a = el(&n, size + 1, i), b = el(&m, size + 1, i);
            uint64_t v = op == 4 ? a + b : a - b;

            if (u)
                v += 1ull << (width - 1);
            put(&r, size, i + off, v >> width);
        }
        return done(cpu, rd, &r);
    }
    for (unsigned i = 0; i < lanes; i++) {
        s128 a = iel(&n, size, i + off, u), b = iel(&m, size, i + off, u);
        uint64_t acc = el(&d, size + 1, i), v;

        switch (op) {
        case 0x0: v = (uint64_t)(a + b); break;
        case 0x1: v = el(&n, size + 1, i) + (uint64_t)b; break;
        case 0x2: v = (uint64_t)(a - b); break;
        case 0x3: v = el(&n, size + 1, i) - (uint64_t)b; break;
        case 0x5: v = acc + (uint64_t)(a > b ? a - b : b - a); break;
        case 0x7: v = (uint64_t)(a > b ? a - b : b - a); break;
        case 0x8: v = acc + (uint64_t)(a * b); break;
        case 0xa: v = acc - (uint64_t)(a * b); break;
        case 0xc: v = (uint64_t)(a * b); break;
        default:
            v = sqdmull(cpu, op == 0xd ? 0 : op == 0x9 ? 1 : 2, sext(acc, 2 * width),
                        (int64_t)a, (int64_t)b, 2 * width);
        }
        put(&r, size + 1, i, v);
    }
    return done(cpu, rd, &r);
}

static enum step_result vec_shift_imm(struct cpu *cpu, uint32_t insn, bool scalar)
{
    bool q = bit(insn, 30) && !scalar, u = bit(insn, 29);
    unsigned immhb = bits(insn, 22, 16), op = bits(insn, 15, 11), rd = bits(insn, 4, 0);
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg d = cpu->vr[rd], r = { 0 };
    unsigned immh = immhb >> 3, es, width, lanes, right, left;

    if (!immh)
        return STEP_UNDEF;
    es = 31 - (unsigned)__builtin_clz(immh);
    width = 8u << es;
    right = 2 * width - immhb;
    left = immhb - width;

    if (op >= 0x10 && op <= 0x14) {         /* size-changing */
        if (es == 3)
            return STEP_UNDEF;
        lanes = 8u >> es;
        if (op == 0x14) {                   /* SSHLL, USHLL */
            if (scalar)
                return STEP_UNDEF;
            for (unsigned i = 0; i < lanes; i++)
                put(&r, es + 1, i, (uint64_t)iel(&n, es, i + (q ? lanes : 0), u) << left);
            return done(cpu, rd, &r);
        }
        if (scalar && !u && op < 0x12)
            return STEP_UNDEF;
        if (q)
            r.d[0] = d.d[0];
        for (unsigned i = 0; i < (scalar ? 1 : lanes); i++) {
            bool src_uns = u && op >= 0x12;
            s128 v = iel(&n, es + 1, i, src_uns);

            if (op & 1)
                v += (s128)1 << (right - 1);
            v >>= right;
            /* 0x10/0x11 with U=0 are plain SHRN/RSHRN; the rest saturate. */
            put(&r, es, i + (q ? lanes : 0),
                !u && op < 0x12 ? (uint64_t)v : saturate(cpu, v, width, u));
        }
        return done(cpu, rd, &r);
    }

    if (!scalar && es == 3 && !q)
        return STEP_UNDEF;
    lanes = scalar ? 1 : (q ? 16u : 8u) >> es;
    if (op == 0x1c || op == 0x1f) {         /* fixed-point conversions */
        if (es == 0)
            return STEP_UNDEF;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t a = el(&n, es, i);

            put(&r, es, i, op == 0x1c ? fp_from_int(fmt_of(es), a, right, width, u, &cpu->fp)
                : fp_to_int(fmt_of(es), a, right, width, u, RM_ZERO, &cpu->fp));
        }
        return done(cpu, rd, &r);
    }
    if (scalar && es != 3 && op != 0x0c && op != 0x0e)
        return STEP_UNDEF;
    for (unsigned i = 0; i < lanes; i++) {
        s128 a = iel(&n, es, i, u);
        uint64_t old = el(&d, es, i), v;

        switch (op) {
        case 0x00: v = (uint64_t)(a >> right); break;
        case 0x02: v = old + (uint64_t)(a >> right); break;
        case 0x04: v = (uint64_t)((a + ((s128)1 << (right - 1))) >> right); break;
        case 0x06: v = old + (uint64_t)((a + ((s128)1 << (right - 1))) >> right); break;
        case 0x08:                          /* SRI */
            if (!u)
                return STEP_UNDEF;
            v = right == 64 ? old
                : (old & ~(ones(width) >> right)) | (el(&n, es, i) >> right);
            break;
        case 0x0a:                          /* SHL, SLI */
            v = el(&n, es, i) << left;
            if (u)
                v |= old & ones(left);
            break;
        case 0x0c:                          /* SQSHLU */
            if (!u)
                return STEP_UNDEF;
            v = saturate(cpu, (s128)sel(&n, es, i) * ((s128)1 << left), width, true);
            break;
        case 0x0e: v = saturate(cpu, a * ((s128)1 << left), width, u); break;
        default: return STEP_UNDEF;
        }
        put(&r, es, i, v);
    }
    return done(cpu, rd, &r);
}

/* Four-way dot product of one 32-bit lane. */
static uint32_t dot(uint32_t acc, const uint8_t *a, const uint8_t *b, bool ua, bool ub)
{
    for (int k = 0; k < 4; k++)
        acc += (uint32_t)((ua ? a[k] : (int8_t)a[k]) * (ub ? b[k] : (int8_t)b[k]));
    return acc;
}

/* BFDOT and BFMMLA use fixed rounding and never set flags. */
static uint32_t bfdot(uint32_t acc, const uint16_t *a, const uint16_t *b)
{
    struct fp_state st = { .rm = RM_ODD_INF, .fz = true, .dn = true };
    uint64_t p = fp_mul(FP_SINGLE, (uint64_t)a[0] << 16, (uint64_t)b[0] << 16, &st);
    uint64_t q = fp_mul(FP_SINGLE, (uint64_t)a[1] << 16, (uint64_t)b[1] << 16, &st);

    return (uint32_t)fp_add(FP_SINGLE, acc, fp_add(FP_SINGLE, p, q, &st), &st);
}

/* FCMLA on one complex pair. rot is in units of 90 degrees. */
static void fcmla(struct cpu *cpu, enum fp_format f, unsigned rot, uint64_t *re, uint64_t *im,
                  uint64_t nr, uint64_t ni, uint64_t mr, uint64_t mi)
{
    uint64_t a = rot & 1 ? ni : nr;
    uint64_t b1 = rot & 1 ? mi : mr, b2 = rot & 1 ? mr : mi;

    if (rot == 1 || rot == 2)
        b1 = fneg(f, b1);
    if (rot >= 2)
        b2 = fneg(f, b2);
    *re = fp_muladd(f, *re, a, b1, &cpu->fp);
    *im = fp_muladd(f, *im, a, b2, &cpu->fp);
}

static enum step_result bfmlal(struct cpu *cpu, uint32_t insn, unsigned rm, int index)
{
    unsigned rd = bits(insn, 4, 0), top = bit(insn, 30);
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[rm];
    union vreg r = cpu->vr[rd];

    for (unsigned i = 0; i < 4; i++) {
        uint64_t b = m.h[index < 0 ? 2 * i + top : (unsigned)index];

        r.s[i] = (uint32_t)fp_muladd(FP_SINGLE, r.s[i], (uint64_t)n.h[2 * i + top] << 16,
                                     b << 16, &cpu->fp);
    }
    return done(cpu, rd, &r);
}

static enum step_result vec_3same_extra(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 14, 11), rd = bits(insn, 4, 0);
    unsigned rm = bits(insn, 20, 16), bytes = q ? 16 : 8;
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[rm];
    union vreg d = cpu->vr[rd], r = { 0 };

    if (u && op <= 1) {                     /* SQRDMLAH, SQRDMLSH */
        if (size == 0 || size == 3)
            return STEP_UNDEF;
        for (unsigned i = 0; i < bytes >> size; i++)
            put(&r, size, i, sqrdmlah(cpu, sel(&d, size, i), sel(&n, size, i),
                                      sel(&m, size, i), 8u << size, op));
        return done(cpu, rd, &r);
    }
    if ((op == 2 || (op == 3 && !u)) && size == 2) {        /* SDOT, UDOT, USDOT */
        for (unsigned i = 0; i < bytes / 4; i++)
            r.s[i] = dot(d.s[i], &n.b[4 * i], &m.b[4 * i], u || op == 3, u);
        return done(cpu, rd, &r);
    }
    if ((op == 4 || (op == 5 && !u)) && size == 2 && q) {   /* SMMLA, UMMLA, USMMLA */
        for (unsigned i = 0; i < 4; i++) {
            uint32_t acc = d.s[i];

            for (unsigned k = 0; k < 8; k++) {
                uint8_t a = n.b[(i / 2) * 8 + k], b = m.b[(i % 2) * 8 + k];

                acc += (uint32_t)((u || op == 5 ? a : (int8_t)a) * (u ? b : (int8_t)b));
            }
            r.s[i] = acc;
        }
        return done(cpu, rd, &r);
    }
    if (u && op >= 8 && op <= 0xe && op != 0xd) {           /* FCMLA, FCADD */
        enum fp_format f;

        if (size == 0 || (size == 3 && !q))
            return STEP_UNDEF;
        f = fmt_of(size);
        for (unsigned i = 0; i < bytes >> size; i += 2) {
            uint64_t re = el(&d, size, i), im = el(&d, size, i + 1);
            uint64_t nr = el(&n, size, i), ni = el(&n, size, i + 1);
            uint64_t mr = el(&m, size, i), mi = el(&m, size, i + 1);

            if (op < 0xc) {
                fcmla(cpu, f, op & 3, &re, &im, nr, ni, mr, mi);
            } else {
                re = fp_add(f, nr, op == 0xc ? fneg(f, mi) : mi, &cpu->fp);
                im = fp_add(f, ni, op == 0xc ? mr : fneg(f, mr), &cpu->fp);
            }
            put(&r, size, i, re);
            put(&r, size, i + 1, im);
        }
        return done(cpu, rd, &r);
    }
    if (u && op == 0xd && size == 1 && q) {                 /* BFMMLA */
        for (unsigned i = 0; i < 4; i++)
            r.s[i] = bfdot(bfdot(d.s[i], &n.h[(i / 2) * 4], &m.h[(i % 2) * 4]),
                           &n.h[(i / 2) * 4 + 2], &m.h[(i % 2) * 4 + 2]);
        return done(cpu, rd, &r);
    }
    if (u && op == 0xf && size == 1) {                      /* BFDOT */
        for (unsigned i = 0; i < bytes / 4; i++)
            r.s[i] = bfdot(d.s[i], &n.h[2 * i], &m.h[2 * i]);
        return done(cpu, rd, &r);
    }
    if (u && op == 0xf && size == 3)
        return bfmlal(cpu, insn, rm, -1);
    return STEP_UNDEF;
}

static enum step_result scalar_3same_extra(struct cpu *cpu, uint32_t insn)
{
    unsigned size = bits(insn, 23, 22), op = bits(insn, 14, 11), rd = bits(insn, 4, 0);
    union vreg r = { 0 };

    if (!bit(insn, 29) || op > 1 || size == 0 || size == 3)
        return STEP_UNDEF;
    put(&r, size, 0, sqrdmlah(cpu, sel(&cpu->vr[rd], size, 0),
                              sel(&cpu->vr[bits(insn, 9, 5)], size, 0),
                              sel(&cpu->vr[bits(insn, 20, 16)], size, 0), 8u << size, op));
    return done(cpu, rd, &r);
}

static enum step_result vec_indexed(struct cpu *cpu, uint32_t insn, bool scalar)
{
    bool q = bit(insn, 30) && !scalar, u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 15, 12), rd = bits(insn, 4, 0);
    unsigned h = bit(insn, 11), l = bit(insn, 21), m4 = bits(insn, 19, 16), m1 = bit(insn, 20);
    unsigned rm5 = m1 << 4 | m4;
    unsigned hlm = h << 2 | l << 1 | m1, hl = h << 1 | l;
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg d = cpu->vr[rd], r = { 0 };
    unsigned bytes = q ? 16 : 8;

    if (op == 1 || op == 5 || op == 9) {
        bool cmla = u && op != 9;
        unsigned es = size == 0 ? 1 : size;
        unsigned rm = es == 1 ? m4 : rm5;
        unsigned index = es == 1 ? hlm : es == 2 ? hl : h;
        enum fp_format f = fmt_of(es);
        uint64_t b;

        if (cmla)
            goto complex;
        if (size == 1 || (es == 3 && (l || (!q && !scalar))))
            return STEP_UNDEF;
        b = el(&cpu->vr[rm], es, index);
        for (unsigned i = 0; i < (scalar ? 1 : bytes >> es); i++) {
            uint64_t a = el(&n, es, i), acc = el(&d, es, i);

            if (op == 9)
                acc = u ? fp_mulx(f, a, b, &cpu->fp) : fp_mul(f, a, b, &cpu->fp);
            else
                acc = fp_muladd(f, acc, op == 5 ? fneg(f, a) : a, b, &cpu->fp);
            put(&r, es, i, acc);
        }
        return done(cpu, rd, &r);
    }
    if (u && !scalar && (op == 3 || op == 7)) {
complex:;
        /* FCMLA by element: rotation in bits [14:13], index counts pairs. */
        unsigned index = size == 1 ? hl : h;
        const union vreg m = cpu->vr[rm5];
        uint64_t mr, mi;

        if (scalar || size == 0 || size == 3 || (size == 1 && h && !q) || (size == 2 && (l || !q)))
            return STEP_UNDEF;
        mr = el(&m, size, 2 * index);
        mi = el(&m, size, 2 * index + 1);
        for (unsigned i = 0; i < bytes >> size; i += 2) {
            uint64_t re = el(&d, size, i), im = el(&d, size, i + 1);

            fcmla(cpu, fmt_of(size), bits(insn, 14, 13), &re, &im,
                  el(&n, size, i), el(&n, size, i + 1), mr, mi);
            put(&r, size, i, re);
            put(&r, size, i + 1, im);
        }
        return done(cpu, rd, &r);
    }
    if (size == 2 && !scalar && op == (u ? op | 8 : op & ~8u) && (op & 3) == 0 &&
        (u ? op == 8 || op == 0xc : op == 0 || op == 4))
        return fmlal(cpu, insn, op & 4, u, m4, (int)hlm);

    if (op == 0xe || (op == 0xf && !u)) {   /* dot products, BFDOT, BFMLAL */
        const union vreg m = cpu->vr[rm5];

        if (scalar)
            return STEP_UNDEF;
        if (op == 0xf && size == 3)
            return bfmlal(cpu, insn, m4, (int)hlm);
        if (op == 0xe ? size != 2 : size == 3)
            return STEP_UNDEF;
        for (unsigned i = 0; i < bytes / 4; i++) {
            if (op == 0xe)
                r.s[i] = dot(d.s[i], &n.b[4 * i], &m.b[4 * hl], u, u);
            else if (size == 1)
                r.s[i] = bfdot(d.s[i], &n.h[2 * i], &m.h[2 * hl]);
            else                            /* SUDOT, USDOT */
                r.s[i] = dot(d.s[i], &n.b[4 * i], &m.b[4 * hl], size == 2, size == 0);
        }
        return done(cpu, rd, &r);
    }

    if (size != 1 && size != 2)
        return STEP_UNDEF;
    unsigned index = size == 1 ? hlm : hl, width = 8u << size;
    const union vreg *mv = &cpu->vr[size == 1 ? m4 : rm5];
    int64_t sb = sel(mv, size, index);
    s128 b = iel(mv, size, index, u);
    unsigned lanes = scalar ? 1 : bytes >> size, half = 8u >> size;

    switch (op) {
    case 0x8: case 0x0: case 0x4: case 0xc: case 0xd: case 0xf:
        if ((op == 8 && u) || ((op == 0 || op == 4) && !u) || (op == 0xc && u))
            return STEP_UNDEF;
        if (scalar && op != 0xc && op != 0xd && op != 0xf)
            return STEP_UNDEF;
        for (unsigned i = 0; i < lanes; i++) {
            int64_t a = sel(&n, size, i), acc = sel(&d, size, i);
            uint64_t p = (uint64_t)a * (uint64_t)sb, v;

            switch (op) {
            case 0x8: v = p; break;
            case 0x0: v = (uint64_t)acc + p; break;
            case 0x4: v = (uint64_t)acc - p; break;
            case 0xc: v = sqdmulh(cpu, a, sb, width, false); break;
            case 0xd: v = u ? sqrdmlah(cpu, acc, a, sb, width, false)
                            : sqdmulh(cpu, a, sb, width, true); break;
            default: v = sqrdmlah(cpu, acc, a, sb, width, true);
            }
            put(&r, size, i, v);
        }
        return done(cpu, rd, &r);
    case 0x2: case 0x6: case 0xa: case 0x3: case 0x7: case 0xb: {
        bool sat = op & 1;

        if ((sat && u) || (scalar && !sat))
            return STEP_UNDEF;
        for (unsigned i = 0; i < (scalar ? 1 : half); i++) {
            s128 a = iel(&n, size, i + (q ? half : 0), u);
            uint64_t acc = el(&d, size + 1, i), v;

            if (sat)
                v = sqdmull(cpu, op == 0xb ? 0 : op == 3 ? 1 : 2, sext(acc, 2 * width),
                            (int64_t)a, sb, 2 * width);
            else
                v = op == 0xa ? (uint64_t)(a * b)
                    : op == 2 ? acc + (uint64_t)(a * b) : acc - (uint64_t)(a * b);
            put(&r, size + 1, i, v);
        }
        return done(cpu, rd, &r);
    }
    }
    return STEP_UNDEF;
}

static enum step_result vec_copy(struct cpu *cpu, uint32_t insn, bool scalar)
{
    bool q = bit(insn, 30), op = bit(insn, 29);
    unsigned imm5 = bits(insn, 20, 16), imm4 = bits(insn, 14, 11);
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5), es, index;
    union vreg r = { 0 };

    if (!(imm5 & 0xf))
        return STEP_UNDEF;
    es = (unsigned)__builtin_ctz(imm5);
    index = imm5 >> (es + 1);
    if (scalar) {                           /* DUP (scalar) */
        if (op || imm4)
            return STEP_UNDEF;
        put(&r, es, 0, el(&cpu->vr[rn], es, index));
        return done(cpu, rd, &r);
    }
    if (op) {                               /* INS (element) */
        if (!q)
            return STEP_UNDEF;
        r = cpu->vr[rd];
        put(&r, es, index, el(&cpu->vr[rn], es, imm4 >> es));
        return done(cpu, rd, &r);
    }
    switch (imm4) {
    case 0: case 1: {                       /* DUP (element), DUP (general) */
        uint64_t v = imm4 ? reg_zr(cpu, rn) : el(&cpu->vr[rn], es, index);

        if (es == 3 && !q)
            return STEP_UNDEF;
        for (unsigned i = 0; i < (q ? 16u : 8u) >> es; i++)
            put(&r, es, i, v);
        return done(cpu, rd, &r);
    }
    case 3:                                 /* INS (general) */
        if (!q)
            return STEP_UNDEF;
        r = cpu->vr[rd];
        put(&r, es, index, reg_zr(cpu, rn));
        return done(cpu, rd, &r);
    case 5:                                 /* SMOV */
        if (es > (q ? 2u : 1u))
            return STEP_UNDEF;
        set_zr(cpu, rd, q, (uint64_t)sel(&cpu->vr[rn], es, index));
        break;
    case 7:                                 /* UMOV */
        if (q != (es == 3))
            return STEP_UNDEF;
        set_zr(cpu, rd, true, el(&cpu->vr[rn], es, index));
        break;
    default:
        return STEP_UNDEF;
    }
    cpu->pc += 4;
    return STEP_OK;
}

static enum step_result vec_modified_imm(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), op = bit(insn, 29), o2 = bit(insn, 11);
    unsigned cmode = bits(insn, 15, 12), rd = bits(insn, 4, 0);
    unsigned imm8 = bits(insn, 18, 16) << 5 | bits(insn, 9, 5);
    uint64_t imm;
    union vreg r = { 0 };

    if (o2) {                               /* FMOV (vector, half precision) */
        if (op || cmode != 0xf)
            return STEP_UNDEF;
        imm = fp_expand_imm(FP_HALF, imm8) * 0x0001000100010001ull;
    } else if (cmode < 0x8) {
        imm = ((uint64_t)imm8 << (8 * (cmode >> 1))) * 0x0000000100000001ull;
    } else if (cmode < 0xc) {
        imm = ((uint64_t)imm8 << (8 * (cmode >> 1 & 1))) * 0x0001000100010001ull;
    } else if (cmode < 0xe) {
        imm = cmode & 1 ? (uint64_t)imm8 << 16 | 0xffff : (uint64_t)imm8 << 8 | 0xff;
        imm *= 0x0000000100000001ull;
    } else if (cmode == 0xe) {
        if (op) {
            imm = 0;
            for (int i = 0; i < 8; i++)
                if (imm8 >> i & 1)
                    imm |= 0xffull << (8 * i);
            for (unsigned i = 0; i < (q ? 2 : 1); i++)
                r.d[i] = imm;
            return done(cpu, rd, &r);
        }
        imm = imm8 * 0x0101010101010101ull;
    } else if (op) {
        if (!q)
            return STEP_UNDEF;
        imm = fp_expand_imm(FP_DOUBLE, imm8);
    } else {
        imm = fp_expand_imm(FP_SINGLE, imm8) * 0x0000000100000001ull;
    }
    for (unsigned i = 0; i < (q ? 2 : 1); i++) {
        if (cmode < 0xc && (cmode & 1))     /* ORR, BIC */
            r.d[i] = op ? cpu->vr[rd].d[i] & ~imm : cpu->vr[rd].d[i] | imm;
        else
            r.d[i] = op && cmode < 0xe ? ~imm : imm;
    }
    return done(cpu, rd, &r);
}

static enum step_result vec_table(struct cpu *cpu, uint32_t insn)
{
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5), regs = bits(insn, 14, 13) + 1;
    const union vreg m = cpu->vr[bits(insn, 20, 16)];
    union vreg r = { 0 };

    if (bits(insn, 23, 22))
        return STEP_UNDEF;
    for (unsigned i = 0; i < (bit(insn, 30) ? 16 : 8); i++) {
        unsigned idx = m.b[i];

        if (idx < 16 * regs)
            r.b[i] = cpu->vr[(rn + idx / 16) % 32].b[idx % 16];
        else if (bit(insn, 12))             /* TBX keeps the old byte */
            r.b[i] = cpu->vr[rd].b[i];
    }
    return done(cpu, rd, &r);
}

static enum step_result vec_permute(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30);
    unsigned es = bits(insn, 23, 22), op = bits(insn, 14, 12);
    unsigned lanes = (q ? 16u : 8u) >> es, part = op >> 2;
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];
    union vreg r = { 0 };

    if (es == 3 && !q)
        return STEP_UNDEF;
    for (unsigned i = 0; i < lanes; i++) {
        const union vreg *s;
        unsigned j;

        switch (op & 3) {
        case 1:                             /* UZP */
            s = i < lanes / 2 ? &n : &m;
            j = 2 * (i % (lanes / 2)) + part;
            break;
        case 2:                             /* TRN */
            s = i & 1 ? &m : &n;
            j = (i & ~1u) + part;
            break;
        case 3:                             /* ZIP */
            s = i & 1 ? &m : &n;
            j = i / 2 + part * lanes / 2;
            break;
        default:
            return STEP_UNDEF;
        }
        put(&r, es, i, el(s, es, j));
    }
    return done(cpu, bits(insn, 4, 0), &r);
}

static enum step_result vec_ext(struct cpu *cpu, uint32_t insn)
{
    unsigned bytes = bit(insn, 30) ? 16 : 8, pos = bits(insn, 14, 11);
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];
    union vreg r = { 0 };

    if (bits(insn, 23, 22) || pos >= bytes)
        return STEP_UNDEF;
    for (unsigned i = 0; i < bytes; i++)
        r.b[i] = i + pos < bytes ? n.b[i + pos] : m.b[i + pos - bytes];
    return done(cpu, bits(insn, 4, 0), &r);
}

enum step_result exec_simd(struct cpu *cpu, uint32_t insn)
{
    if (!bit(insn, 28)) {                   /* vector */
        if (bit(insn, 31))
            return STEP_UNDEF;
        if ((insn & 0xbf208c00) == 0x0e000000)
            return vec_table(cpu, insn);
        if ((insn & 0xbf208c00) == 0x0e000800)
            return vec_permute(cpu, insn);
        if ((insn & 0xbf208400) == 0x2e000000)
            return vec_ext(cpu, insn);
        if ((insn & 0x9fe08400) == 0x0e000400)
            return vec_copy(cpu, insn, false);
        if ((insn & 0x9f60c400) == 0x0e400400)
            return vec_3same_fp16(cpu, insn);
        if ((insn & 0x9f7e0c00) == 0x0e780800)
            return vec_2misc_fp16(cpu, insn);
        if ((insn & 0x9f208400) == 0x0e008400)
            return vec_3same_extra(cpu, insn);
        if ((insn & 0x9f3e0c00) == 0x0e200800)
            return vec_2misc(cpu, insn);
        if ((insn & 0x9f3e0c00) == 0x0e300800)
            return vec_across(cpu, insn);
        if ((insn & 0x9f200c00) == 0x0e200000)
            return vec_3diff(cpu, insn, false);
        if ((insn & 0x9f200400) == 0x0e200400)
            return vec_3same(cpu, insn);
        if ((insn & 0x9ff80400) == 0x0f000400)
            return vec_modified_imm(cpu, insn);
        if ((insn & 0x9f800400) == 0x0f000400)
            return vec_shift_imm(cpu, insn, false);
        if ((insn & 0x9f000400) == 0x0f000000)
            return vec_indexed(cpu, insn, false);
        return STEP_UNDEF;
    }
    if ((insn & 0xdfe08400) == 0x5e000400)
        return vec_copy(cpu, insn, true);
    if ((insn & 0xdf60c400) == 0x5e400400)
        return scalar_3same(cpu, insn, true);
    if ((insn & 0xdf7e0c00) == 0x5e780800)
        return scalar_2misc(cpu, insn, true);
    if ((insn & 0xdf208400) == 0x5e008400)
        return scalar_3same_extra(cpu, insn);
    if ((insn & 0xdf3e0c00) == 0x5e200800)
        return scalar_2misc(cpu, insn, false);
    if ((insn & 0xdf3e0c00) == 0x5e300800)
        return scalar_pairwise(cpu, insn);
    if ((insn & 0xdf200c00) == 0x5e200000)
        return vec_3diff(cpu, insn, true);
    if ((insn & 0xdf200400) == 0x5e200400)
        return scalar_3same(cpu, insn, false);
    if ((insn & 0xdf800400) == 0x5f000400)
        return vec_shift_imm(cpu, insn, true);
    if ((insn & 0xdf000400) == 0x5f000000)
        return vec_indexed(cpu, insn, true);
    return STEP_UNDEF;
}
