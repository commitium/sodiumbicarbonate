/*
 * SME arithmetic on the matrix: outer products into tiles, and operations on
 * vectors of the ZA array. What to do is worked out from the instruction's name.
 */
#include <string.h>

#include "cpu/sme.h"

enum shape {
    FULL,               /* element by element, all of the same size */
    DOT,                /* each result sums products of 2 or 4 narrower elements */
    VERTICAL,           /* the same, with a source element from each of the registers */
    LONG,               /* each narrow element's product goes to one of 2 or 4 rows */
    OUTER,              /* every element of one source with every one of the other */
};
enum type { INT, FP, BF, BINARY };
enum second { INDEXED, SINGLE, MULTIPLE, ONLY /* no first operand */ };

struct sme_array {
    enum shape shape;
    enum type type;
    enum second second;
    bool sum;                       /* add or subtract, not multiply */
    bool sub;
    bool uns_n, uns_m;
    uint8_t es, ways, regs;         /* element size of ZA; narrow elements for each; registers */
};

static bool starts(const char **s, const char *prefix)
{
    size_t n = strlen(prefix);

    if (strncmp(*s, prefix, n))
        return false;
    *s += n;
    return true;
}

/* For example FMLAL_ZA_ZZW_2x2 or SMOPA_ZA32_PP_ZZ_16, in lower case. */
const struct sme_array *sme_parse_array(const char *name)
{
    static _Thread_local struct sme_array parsed[400];
    static _Thread_local unsigned count;
    struct sme_array a = { .regs = 1, .es = 2, .ways = 1 };
    const char *s = name, *form = strchr(name, '_');
    bool to32 = starts(&form, "_za32_"), all;

    if (!to32 && !starts(&form, "_za_"))
        return NULL;
    if (starts(&s, "add_") || (a.sub = starts(&s, "sub_"))) {
        a.sum = true;
    } else if (starts(&s, "fadd_") || (a.sub = starts(&s, "fsub_"))) {
        a.sum = true;
        a.type = FP;
    } else {
        if (starts(&s, "bf")) a.type = BF;
        else if (starts(&s, "f")) a.type = FP;
        else if (starts(&s, "bm")) a.type = BINARY, s--;
        else if (starts(&s, "us")) a.uns_n = true;
        else if (starts(&s, "su")) a.uns_m = true;
        else if (starts(&s, "u")) a.uns_n = a.uns_m = true;
        else if (!starts(&s, "s")) return NULL;

        a.ways = a.type == BINARY ? 1 : a.type != INT || to32 ? 2 : 4;
        if (starts(&s, "dot_")) {
            a.shape = DOT;
        } else if (starts(&s, "vdot_")) {
            a.shape = VERTICAL;
        } else if (starts(&s, "mopa_") || (a.sub = starts(&s, "mops_"))) {
            a.shape = OUTER;
            if (a.type == FP && !to32)
                a.ways = 1;
        } else if (starts(&s, "mla") || (a.sub = starts(&s, "mls"))) {
            all = starts(&s, "ll_");
            if (all || starts(&s, "l_"))
                a.shape = LONG;
            a.ways = all ? 4 : a.shape == LONG ? 2 : 1;
        } else {
            return NULL;
        }
    }
    if (starts(&form, "zzi_")) a.second = INDEXED;
    else if (starts(&form, "zzv_")) a.second = SINGLE;
    else if (starts(&form, "zzw_")) a.second = MULTIPLE;
    else if (starts(&form, "zw_")) a.second = ONLY;
    else if (!starts(&form, "pp_zz_")) return NULL;
    if (strstr(form, "4x")) a.regs = 4;
    else if (strstr(form, "2x")) a.regs = 2;
    if (strchr(form, 'd') || strstr(form, "64"))
        a.es = 3;
    if (count == sizeof(parsed) / sizeof(parsed[0]))
        return NULL;
    parsed[count] = a;
    return &parsed[count++];
}

/* Subtracting floating-point products is done by negating the first factors. */
static uint64_t factor(const struct sme_array *a, uint64_t v)
{
    if (!a->sub || a->type == INT || a->type == BINARY)
        return v;
    return v ^ (a->ways == 1 && a->es == 3 ? 1ull << 63 : a->ways == 1 ? 1ull << 31 : 0x8000);
}

/* The products of pairs n[i] and m[i] added to (or taken from) a result. */
static uint64_t accumulate(const struct sme_array *a, uint64_t acc, const uint64_t *n,
                           const uint64_t *m, unsigned pairs, struct fp_state *st)
{
    enum fp_format f = fmt_of(a->es);
    unsigned width = (8u << a->es) / a->ways;

    if (a->type == BINARY) {
        unsigned same = (unsigned)__builtin_popcount(~(uint32_t)(n[0] ^ m[0]));

        return a->sub ? acc - same : acc + same;
    }
    if (a->type == INT) {
        for (unsigned i = 0; i < pairs; i++) {
            uint64_t p = (a->uns_n ? n[i] : (uint64_t)sext(n[i], width)) *
                         (a->uns_m ? m[i] : (uint64_t)sext(m[i], width));

            acc = a->sub ? acc - p : acc + p;
        }
        return acc;
    }
    if (pairs == 2 && a->type == BF)
        return bf_dot((uint32_t)acc, (uint16_t[]){ (uint16_t)n[0], (uint16_t)n[1] },
                      (uint16_t[]){ (uint16_t)m[0], (uint16_t)m[1] });
    if (pairs == 2)
        return fp_dot_h(acc, n[0], n[1], m[0], m[1], st);
    if (a->ways == 1)
        return fp_muladd(f, acc, n[0], m[0], st);
    if (a->type == BF)
        return fp_muladd(FP_SINGLE, acc, n[0] << 16, m[0] << 16, st);
    return fp_muladd_h(acc, n[0], m[0], st);
}

static void outer_product(struct cpu *cpu, uint32_t insn, const struct sme_array *a,
                          struct fp_state *st)
{
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)], *m = &cpu->vr[bits(insn, 20, 16)];
    uint64_t pn = pg3(cpu, insn), pm = cpu->p[bits(insn, 15, 13)] & all_true(cpu);
    unsigned es = a->es, ways = a->ways, tile = bits(insn, es - 1, 0);
    unsigned narrow = es - (ways == 4 ? 2 : ways == 2);

    for (unsigned row = 0; row < nels(cpu, es); row++) {
        union vreg *d = &cpu->za[tile + (row << es)];

        for (unsigned col = 0; col < nels(cpu, es); col++) {
            uint64_t x[4], y[4];
            bool any = false;

            for (unsigned i = 0; i < ways; i++) {
                bool on_n = active(pn, narrow, row * ways + i);
                bool on_m = active(pm, narrow, col * ways + i);

                x[i] = on_n ? factor(a, el(n, narrow, row * ways + i)) : 0;
                y[i] = on_m ? el(m, narrow, col * ways + i) : 0;
                any |= on_n && on_m;
            }
            if (any)
                put(d, es, col, accumulate(a, el(d, es, col), x, y, ways, st));
        }
    }
}

/* Which element, or group of them, the encoding names. */
static unsigned index_field(uint32_t insn, const struct sme_array *a)
{
    if (a->shape == LONG && a->regs == 1)
        return a->ways == 4 && a->es == 2 ? bit(insn, 15) << 3 | bits(insn, 12, 10)
                                          : bit(insn, 15) << 2 | bits(insn, 11, 10);
    if (a->shape == LONG && a->ways == 2)
        return bits(insn, 11, 10) << 1 | bit(insn, 2);
    if (a->shape == LONG)
        return (a->es == 2 ? bits(insn, 11, 10) : bit(insn, 10)) << 2 | bits(insn, 2, 1);
    return a->es == 2 ? bits(insn, 11, 10) : bit(insn, 10);
}

enum step_result sme_array(struct cpu *cpu, uint32_t insn, const struct sme_array *a)
{
    unsigned regs = a->regs, ways = a->ways, es = a->es;
    unsigned narrow = es - (ways == 4 ? 2 : ways == 2), rows = a->shape == LONG ? ways : 1;
    unsigned offset_bits = rows == 1 ? 3 : (rows == 2 ? 2 : 1) + (regs == 1);
    unsigned zn = bits(insn, 9, 5), zm = bits(insn, a->second == MULTIPLE ? 20 : 19, 16);
    unsigned index = a->second == INDEXED ? index_field(insn, a) : 0, row;
    union vreg n[4], m[4];
    /* Nothing is recorded in the FPSR, and NaNs are the default one. */
    struct fp_state st = cpu->fp;

    st.dn = true;
    if (a->shape == OUTER) {
        outer_product(cpu, insn, a, &st);
        return STEP_OK;
    }
    if (a->second != SINGLE)
        zn &= ~(regs - 1);
    if (a->second == MULTIPLE)
        zm &= ~(regs - 1);
    if (a->second == ONLY)
        zm = zn;
    for (unsigned r = 0; r < regs; r++) {
        n[r] = cpu->vr[(zn + r) % 32];
        m[r] = cpu->vr[a->second == MULTIPLE || a->second == ONLY ? zm + r : zm];
    }
    row = sme_array_row(cpu, insn, regs, bits(insn, offset_bits - 1, 0) * rows, rows);
    for (unsigned r = 0; r < regs; r++)
        for (unsigned k = 0; k < rows; k++) {
            union vreg *d = &cpu->za[row + r * (cpu->vl / regs) + k];

            for (unsigned e = 0; e < nels(cpu, es); e++) {
                uint64_t acc = el(d, es, e), x[4], y[4];

                if (a->sum) {
                    uint64_t to = a->second == ONLY ? acc : el(&n[r], es, e), by = el(&m[r], es, e);

                    acc = a->type == FP ? (a->sub ? fp_sub : fp_add)(fmt_of(es), to, by, &st)
                                        : a->sub ? to - by : to + by;
                    put(d, es, e, acc);
                    continue;
                }
                if (a->shape == LONG) {
                    x[0] = factor(a, el(&n[r], narrow, ways * e + k));
                    y[0] = el(&m[r], narrow, a->second == INDEXED ? in_segment(narrow, ways * e, index)
                                                                  : ways * e + k);
                    put(d, es, e, accumulate(a, acc, x, y, 1, &st));
                    continue;
                }
                for (unsigned i = 0; i < ways; i++) {
                    x[i] = factor(a, a->shape == VERTICAL ? el(&n[i], narrow, ways * e + r)
                                                          : el(&n[r], narrow, ways * e + i));
                    y[i] = el(&m[r], narrow, i + (a->second == INDEXED
                                                  ? in_segment(narrow, ways * e, index * ways)
                                                  : ways * e));
                }
                put(d, es, e, accumulate(a, acc, x, y, ways, &st));
            }
        }
    return STEP_OK;
}
