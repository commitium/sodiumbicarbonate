/* Vector elements, and operations on them that Advanced SIMD and SVE share. */
#ifndef G6_VELEM_H
#define G6_VELEM_H

#include "cpu/internal.h"

typedef __int128 s128;
typedef unsigned __int128 u128;

/* Element access; es is log2 of the element size in bytes. */
static inline uint64_t el(const union vreg *v, unsigned es, unsigned i)
{
    switch (es) {
    case 0: return v->b[i];
    case 1: return v->h[i];
    case 2: return v->s[i];
    default: return v->d[i];
    }
}

static inline int64_t sel(const union vreg *v, unsigned es, unsigned i)
{
    return sext(el(v, es, i), 8u << es);
}

/* Element as a mathematical integer. */
static inline s128 iel(const union vreg *v, unsigned es, unsigned i, bool uns)
{
    return uns ? (s128)el(v, es, i) : (s128)sel(v, es, i);
}

static inline void put(union vreg *v, unsigned es, unsigned i, uint64_t x)
{
    switch (es) {
    case 0: v->b[i] = (uint8_t)x; break;
    case 1: v->h[i] = (uint16_t)x; break;
    case 2: v->s[i] = (uint32_t)x; break;
    default: v->d[i] = x;
    }
}

static inline uint64_t saturate(struct cpu *cpu, s128 v, unsigned width, bool uns)
{
    s128 max = uns ? ((s128)1 << width) - 1 : ((s128)1 << (width - 1)) - 1;
    s128 min = uns ? 0 : -((s128)1 << (width - 1));

    if (v > max || v < min) {
        cpu->fp.flags |= FPSR_QC;
        v = v > max ? max : min;
    }
    return (uint64_t)v & ones(width);
}

static inline enum fp_format fmt_of(unsigned es)
{
    return es == 1 ? FP_HALF : es == 2 ? FP_SINGLE : FP_DOUBLE;
}

static inline uint64_t fneg(enum fp_format f, uint64_t v)
{
    return v ^ 1ull << (fp_width(f) - 1);
}

static inline uint64_t fabs_bits(enum fp_format f, uint64_t v)
{
    return v & ~(1ull << (fp_width(f) - 1));
}

/* SSHL and friends: shift by a signed amount, left when positive. */
static inline uint64_t shift_var(struct cpu *cpu, s128 a, int sh, unsigned width, bool uns,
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

static inline uint64_t poly_mul(uint64_t a, uint64_t b, uint64_t *hi)
{
    u128 r = 0;

    for (int i = 0; i < 64; i++)
        if (b >> i & 1)
            r ^= (u128)a << i;
    if (hi)
        *hi = (uint64_t)(r >> 64);
    return (uint64_t)r;
}

static inline uint64_t sqdmulh(struct cpu *cpu, int64_t a, int64_t b, unsigned width, bool round)
{
    s128 v = (s128)a * b;               /* doubling it could overflow */

    if (round)
        v += (s128)1 << (width - 2);
    return saturate(cpu, v >> (width - 1), width, false);
}

static inline uint64_t sqrdmlah(struct cpu *cpu, int64_t acc, int64_t a, int64_t b, unsigned width,
                                bool sub)
{
    s128 p = (s128)a * b;

    p = (sub ? -p : p) + ((s128)1 << (width - 2));
    return saturate(cpu, acc + (p >> (width - 1)), width, false);
}

static inline uint64_t cmp_mask(bool r)
{
    return r ? ~0ull : 0;
}

static inline bool fcmp_ge(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    enum fp_order o = fp_compare(f, a, b, true, st);

    return o == FP_GT || o == FP_EQ;
}

static inline bool fcmp_gt(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return fp_compare(f, a, b, true, st) == FP_GT;
}

static inline uint64_t fcvtxn(struct cpu *cpu, uint64_t a)
{
    enum fp_round rm = cpu->fp.rm;
    uint64_t r;

    cpu->fp.rm = RM_ODD;
    r = fp_convert(FP_SINGLE, FP_DOUBLE, a, &cpu->fp);
    cpu->fp.rm = rm;
    return r;
}

/* FCMLA on one complex pair. rot is in units of 90 degrees. */
static inline void fcmla(struct cpu *cpu, enum fp_format f, unsigned rot, uint64_t *re, uint64_t *im,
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

/* acc + a[0] * b[0] + a[1] * b[1] on BFloat16 (simd.c). */
uint32_t bf_dot(uint32_t acc, const uint16_t *a, const uint16_t *b);

#endif
