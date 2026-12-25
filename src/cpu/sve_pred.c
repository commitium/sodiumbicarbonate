/* SVE: predicates, comparisons, loops and counting. */
#include "cpu/sve.h"

int sve_last_active(unsigned pg, unsigned es)
{
    pg &= element_mask(es);
    return pg ? (31 - __builtin_clz(pg)) >> es : -1;
}

int sve_first_active(unsigned pg, unsigned es)
{
    pg &= element_mask(es);
    return pg ? __builtin_ctz(pg) >> es : -1;
}

void sve_predicate_test(struct cpu *cpu, unsigned mask, unsigned result, unsigned es)
{
    int first = sve_first_active(mask, es), last = sve_last_active(mask, es);

    cpu->n = first >= 0 && active(result, es, (unsigned)first);
    cpu->z = !(mask & result & element_mask(es));
    cpu->c = last < 0 || !active(result, es, (unsigned)last);
    cpu->v = false;
}

unsigned sve_pattern(unsigned pattern, unsigned es)
{
    unsigned n = nels(es), want;

    switch (pattern) {
    case 0: case 31: return n;                              /* POW2, ALL */
    case 1 ... 8: want = pattern; break;                    /* VL1 to VL8 */
    case 9 ... 13: want = 16u << (pattern - 9); break;      /* VL16 to VL256 */
    case 29: return n & ~3u;                                /* MUL4 */
    case 30: return n - n % 3;                              /* MUL3 */
    default: return 0;
    }
    return want <= n ? want : 0;
}

/* The first n elements. */
static unsigned first_elements(unsigned n, unsigned es)
{
    return ((1u << (n << es)) - 1) & element_mask(es);
}

static uint16_t *pd(struct cpu *cpu, uint32_t insn) { return &cpu->p[bits(insn, 3, 0)]; }
static unsigned pn(const struct cpu *cpu, uint32_t insn) { return cpu->p[bits(insn, 8, 5)]; }
static unsigned pg4(const struct cpu *cpu, uint32_t insn) { return cpu->p[bits(insn, 13, 10)]; }

/* ---- Logical operations. arg: 1 sets flags. ---- */

#define PRED(name, expr)                                                                \
    static uint64_t name(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)           \
    { (void)cpu; (void)w; return (uint64_t)(expr); }
PRED(p_and, a & b)
PRED(p_bic, a & ~b)
PRED(p_eor, a ^ b)
PRED(p_orr, a | b)
PRED(p_orn, a | ~b)
PRED(p_nor, ~(a | b))
PRED(p_nand, ~(a & b))

static enum step_result logical(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned pg = pg4(cpu, insn);
    unsigned r = (unsigned)op->binary(cpu, pn(cpu, insn), cpu->p[bits(insn, 19, 16)], 16) & pg;

    if (op->arg)
        sve_predicate_test(cpu, pg, r, 0);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op logical_ops[] = {
    { "and", { p_and } }, { "bic", { p_bic } }, { "eor", { p_eor } }, { "orr", { p_orr } },
    { "orn", { p_orn } }, { "nor", { p_nor } }, { "nand", { p_nand } },
    { "ands", { p_and }, 0, 1 }, { "bics", { p_bic }, 0, 1 }, { "eors", { p_eor }, 0, 1 },
    { "orrs", { p_orr }, 0, 1 }, { "orns", { p_orn }, 0, 1 }, { "nors", { p_nor }, 0, 1 },
    { "nands", { p_nand }, 0, 1 }, { NULL }
};

static enum step_result select_pred(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned pg = pg4(cpu, insn);

    (void)op;
    *pd(cpu, insn) = (uint16_t)((pn(cpu, insn) & pg) | (cpu->p[bits(insn, 19, 16)] & ~pg));
    return STEP_OK;
}
static const struct sve_op select_ops[] = { { "sel", { NULL } }, { NULL } };

/* ---- Partitioning a loop at the first condition that holds ---- */

/* The active elements before the first one set in n, or also that one. */
static unsigned break_at(unsigned pg, unsigned n, bool after)
{
    unsigned r = 0;

    for (unsigned i = 0; i < 16; i++) {
        bool hit = pg >> i & 1 && n >> i & 1;

        if (hit && !after)
            break;
        r |= (pg >> i & 1) << i;
        if (hit)
            break;
    }
    return r;
}

enum { FLAGS = 1, AFTER = 2 };

static enum step_result brk(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned pg = pg4(cpu, insn), r = break_at(pg, pn(cpu, insn), op->arg & AFTER);

    if (op->arg & FLAGS)
        sve_predicate_test(cpu, pg, r, 0);
    else if (bit(insn, 4))
        r |= *pd(cpu, insn) & ~pg;              /* merging */
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op brk_ops[] = {
    { "brka", { NULL }, 0, AFTER }, { "brkas", { NULL }, 0, AFTER | FLAGS },
    { "brkb", { NULL }, 0, 0 }, { "brkbs", { NULL }, 0, FLAGS }, { NULL }
};

/* The same for the next partition, which is empty if the last one ended early. */
static enum step_result brk_pair(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned pg = pg4(cpu, insn), n = pn(cpu, insn), r = 0;
    int last = sve_last_active(pg, 0);

    if (last >= 0 && active(n, 0, (unsigned)last))
        r = break_at(pg, cpu->p[bits(insn, 19, 16)], op->arg & AFTER);
    if (op->arg & FLAGS)
        sve_predicate_test(cpu, pg, r, 0);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op brk_pair_ops[] = {
    { "brkpa", { NULL }, 0, AFTER }, { "brkpas", { NULL }, 0, AFTER | FLAGS },
    { "brkpb", { NULL }, 0, 0 }, { "brkpbs", { NULL }, 0, FLAGS }, { NULL }
};

static enum step_result brkn(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    int last = sve_last_active(pg4(cpu, insn), 0);

    if (last < 0 || !active(pn(cpu, insn), 0, (unsigned)last))
        *pd(cpu, insn) = 0;
    if (op->arg & FLAGS)
        sve_predicate_test(cpu, ALL_TRUE, *pd(cpu, insn), 0);
    return STEP_OK;
}
static const struct sve_op brkn_ops[] = {
    { "brkn", { NULL }, 0, 0 }, { "brkns", { NULL }, 0, FLAGS }, { NULL }
};

static enum step_result ptest(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    sve_predicate_test(cpu, pg4(cpu, insn), pn(cpu, insn), 0);
    return STEP_OK;
}
static const struct sve_op ptest_ops[] = { { "ptest", { NULL } }, { NULL } };

static enum step_result pfirst(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned pg = pn(cpu, insn);
    int first = sve_first_active(pg, 0);

    (void)op;
    if (first >= 0)
        *pd(cpu, insn) |= (uint16_t)(1u << first);
    sve_predicate_test(cpu, pg, *pd(cpu, insn), 0);
    return STEP_OK;
}
static const struct sve_op pfirst_ops[] = { { "pfirst", { NULL } }, { NULL } };

static enum step_result pnext(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), pg = pn(cpu, insn);
    int next = sve_last_active(*pd(cpu, insn), es) + 1;
    unsigned r = 0;

    (void)op;
    while (next < (int)nels(es) && !active(pg, es, (unsigned)next))
        next++;
    if (next < (int)nels(es))
        r = 1u << (next << es);
    sve_predicate_test(cpu, pg, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op pnext_ops[] = { { "pnext", { NULL } }, { NULL } };

static enum step_result ptrue(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    unsigned r = first_elements(sve_pattern(bits(insn, 9, 5), es), es);

    if (op->arg & FLAGS)
        sve_predicate_test(cpu, r, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op ptrue_ops[] = {
    { "ptrue", { NULL }, 0, 0 }, { "ptrues", { NULL }, 0, FLAGS }, { NULL }
};

static enum step_result pfalse(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    *pd(cpu, insn) = 0;
    return STEP_OK;
}
static const struct sve_op pfalse_ops[] = { { "pfalse", { NULL } }, { NULL } };

/* ---- The first-fault register ---- */

static enum step_result rdffr(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned pg = op->arg & 2 ? pn(cpu, insn) : ALL_TRUE, r = cpu->ffr & pg;

    if (op->arg & FLAGS)
        sve_predicate_test(cpu, pg, r, 0);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op rdffr_ops[] = { { "rdffr", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op rdffr_pred_ops[] = {
    { "rdffr", { NULL }, 0, 2 }, { "rdffrs", { NULL }, 0, 2 | FLAGS }, { NULL }
};

static enum step_result wrffr(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    cpu->ffr = op->arg ? ALL_TRUE : (uint16_t)pn(cpu, insn);
    return STEP_OK;
}
static const struct sve_op wrffr_ops[] = { { "wrffr", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op setffr_ops[] = { { "setffr", { NULL }, 0, 1 }, { NULL } };

/* ---- Permutations of predicates ---- */

static unsigned pel(unsigned p, unsigned es, unsigned i)
{
    return p >> (i << es) & ((1u << (1u << es)) - 1);
}

/* arg: 0 ZIP, 1 UZP, 2 TRN; plus 4 for the second halves or odd elements */
static enum step_result permute_pred(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), half = nels(es) / 2, second = op->arg >> 2 & 1, r = 0;
    unsigned src[2] = { pn(cpu, insn), cpu->p[bits(insn, 19, 16)] };

    for (unsigned i = 0; i < nels(es); i++) {
        unsigned v;

        switch (op->arg & 3) {
        case 0: v = pel(src[i & 1], es, i / 2 + second * half); break;
        case 1: v = pel(src[i / half], es, 2 * (i % half) + second); break;
        default: v = pel(src[i & 1], es, (i & ~1u) + second); break;
        }
        r |= v << (i << es);
    }
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op permute_ops[] = {
    { "zip1", { NULL }, 0, 0 }, { "zip2", { NULL }, 0, 4 }, { "uzp1", { NULL }, 0, 1 },
    { "uzp2", { NULL }, 0, 5 }, { "trn1", { NULL }, 0, 2 }, { "trn2", { NULL }, 0, 6 }, { NULL }
};

static enum step_result rev_pred(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), r = 0;

    (void)op;
    for (unsigned i = 0; i < nels(es); i++)
        r |= pel(pn(cpu, insn), es, i) << ((nels(es) - 1 - i) << es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op rev_ops[] = { { "rev", { NULL } }, { NULL } };

static enum step_result unpack_pred(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned half = pn(cpu, insn) >> op->arg, r = 0;

    for (unsigned i = 0; i < 8; i++)
        r |= (half >> i & 1) << (2 * i);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op unpack_ops[] = {
    { "punpklo", { NULL }, 0, 0 }, { "punpkhi", { NULL }, 0, 8 }, { NULL }
};

/* ---- Integer comparisons ---- */

#define COMPARE(name, expr)                                                             \
    static bool name(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w)               \
    { (void)cpu; (void)w; return expr; }
COMPARE(c_eq, a == b)
COMPARE(c_ne, a != b)
COMPARE(c_ge, sext(a, w) >= sext(b, w))
COMPARE(c_gt, sext(a, w) > sext(b, w))
COMPARE(c_le, sext(a, w) <= sext(b, w))
COMPARE(c_lt, sext(a, w) < sext(b, w))
COMPARE(c_hs, a >= b)
COMPARE(c_hi, a > b)
COMPARE(c_ls, a <= b)
COMPARE(c_lo, a < b)

/* arg: unsigned */
static const struct sve_op compare_ops[] = {
    { "cmpeq", { .compare = c_eq } }, { "cmpne", { .compare = c_ne } },
    { "cmpge", { .compare = c_ge } }, { "cmpgt", { .compare = c_gt } },
    { "cmple", { .compare = c_le } }, { "cmplt", { .compare = c_lt } },
    { "cmphs", { .compare = c_hs }, 0, 1 }, { "cmphi", { .compare = c_hi }, 0, 1 },
    { "cmpls", { .compare = c_ls }, 0, 1 }, { "cmplo", { .compare = c_lo }, 0, 1 }, { NULL }
};

static enum step_result compare(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), pg = pg3(cpu, insn), r = 0;
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)], *m = &cpu->vr[bits(insn, 20, 16)];

    for (unsigned i = 0; i < nels(es); i++)
        if (active(pg, es, i) && op->compare(cpu, el(n, es, i), el(m, es, i), 8u << es))
            r |= 1u << (i << es);
    sve_predicate_test(cpu, pg, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}

/* With 64-bit elements or an immediate, both sides are extended to 64 bits. */
static enum step_result compare_wide(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), pg = pg3(cpu, insn), r = 0;
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)], *m = &cpu->vr[bits(insn, 20, 16)];

    if (es == 3)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(es); i++)
        if (active(pg, es, i) &&
            op->compare(cpu, (uint64_t)iel(n, es, i, op->arg), m->d[(i << es) / 8], 64))
            r |= 1u << (i << es);
    sve_predicate_test(cpu, pg, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}

static enum step_result compare_immediate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), pg = pg3(cpu, insn), r = 0;
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)];
    uint64_t imm = op->arg ? bits(insn, 20, 14) : (uint64_t)sext(bits(insn, 20, 16), 5);

    for (unsigned i = 0; i < nels(es); i++)
        if (active(pg, es, i) && op->compare(cpu, (uint64_t)iel(n, es, i, op->arg), imm, 64))
            r |= 1u << (i << es);
    sve_predicate_test(cpu, pg, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}

/* MATCH: does the element occur anywhere in the segment of Zm? arg: NMATCH */
static enum step_result match(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), pg = pg3(cpu, insn), r = 0;
    const union vreg *n = &cpu->vr[bits(insn, 9, 5)], *m = &cpu->vr[bits(insn, 20, 16)];

    if (es > 1)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(es); i++) {
        bool hit = false;

        for (unsigned j = 0; j < nels(es); j++)
            hit |= el(n, es, i) == el(m, es, j);
        if (active(pg, es, i) && hit != op->arg)
            r |= 1u << (i << es);
    }
    sve_predicate_test(cpu, pg, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op match_ops[] = {
    { "match", { NULL }, 0, 0 }, { "nmatch", { NULL }, 0, 1 }, { NULL }
};

/* ---- Loop control ---- */

/* arg: 1 counts down, filling from the last element */
static enum step_result while_loop(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), w = bit(insn, 12) ? 64 : 32, r = 0;
    uint64_t a = reg_zr(cpu, bits(insn, 9, 5)), b = reg_zr(cpu, bits(insn, 20, 16)) & ones(w);

    for (unsigned i = 0; i < nels(es); i++) {
        if (!op->compare(cpu, a & ones(w), b, w))
            break;
        r |= 1u << ((op->arg ? nels(es) - 1 - i : i) << es);
        a += op->arg ? ~0ull : 1;
    }
    sve_predicate_test(cpu, ALL_TRUE, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op while_ops[] = {
    { "whilelt", { .compare = c_lt } }, { "whilele", { .compare = c_le } },
    { "whilelo", { .compare = c_lo } }, { "whilels", { .compare = c_ls } },
    { "whilege", { .compare = c_ge }, 0, 1 }, { "whilegt", { .compare = c_gt }, 0, 1 },
    { "whilehs", { .compare = c_hs }, 0, 1 }, { "whilehi", { .compare = c_hi }, 0, 1 }, { NULL }
};

/* How many elements can be processed before two pointers conflict. arg: RW */
static enum step_result while_pointers(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), r;
    uint64_t a = reg_zr(cpu, bits(insn, 9, 5)), b = reg_zr(cpu, bits(insn, 20, 16));
    uint64_t distance = (b > a ? b - a : op->arg ? a - b : 0) >> es;

    r = first_elements(!distance || distance > nels(es) ? nels(es) : (unsigned)distance, es);
    sve_predicate_test(cpu, ALL_TRUE, r, es);
    *pd(cpu, insn) = (uint16_t)r;
    return STEP_OK;
}
static const struct sve_op while_pointers_ops[] = {
    { "whilewr", { NULL }, 0, 0 }, { "whilerw", { NULL }, 0, 1 }, { NULL }
};

static enum step_result cterm(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t mask = bit(insn, 22) ? ~0ull : 0xffffffff;
    bool equal = !((reg_zr(cpu, bits(insn, 9, 5)) ^ reg_zr(cpu, bits(insn, 20, 16))) & mask);
    bool end = equal != op->arg;

    cpu->n = end;
    cpu->v = !end && !cpu->c;
    return STEP_OK;
}
static const struct sve_op cterm_ops[] = {
    { "ctermeq", { NULL }, 0, 0 }, { "ctermne", { NULL }, 0, 1 }, { NULL }
};

/* ---- Counting elements ---- */

static unsigned count_active(unsigned pg, unsigned es)
{
    return (unsigned)__builtin_popcount(pg & element_mask(es));
}

/* a + n or a - n. arg: 1 subtract, 2 saturate, 4 unsigned, 8 only 32 bits; bits [5:4] es */
enum { DEC = 1, SAT = 2, UNS = 4, NARROW = 8 };
#define ES(n) ((n) << 4)

static uint64_t count_step(struct cpu *cpu, uint64_t a, unsigned n, int how, unsigned w)
{
    s128 v = how & UNS ? (s128)(a & ones(w)) : (s128)sext(a, w);

    v += how & DEC ? -(s128)n : (s128)n;
    if (how & SAT)
        v = saturate(cpu, v, w, how & UNS);
    return (uint64_t)v;
}

static void count_gpr(struct cpu *cpu, unsigned rd, unsigned n, int how)
{
    unsigned w = how & NARROW ? 32 : 64;
    uint64_t v = count_step(cpu, reg_zr(cpu, rd), n, how, w);

    set_zr(cpu, rd, true, w == 32 && !(how & UNS) ? (uint64_t)sext(v, 32) : v);
}

static void count_vector(struct cpu *cpu, unsigned rd, unsigned es, unsigned n, int how)
{
    union vreg *d = &cpu->vr[rd];

    for (unsigned i = 0; i < nels(es); i++)
        put(d, es, i, count_step(cpu, el(d, es, i), n, how, 8u << es));
}

static unsigned pattern_count(uint32_t insn, unsigned es)
{
    return sve_pattern(bits(insn, 9, 5), es) * (bits(insn, 19, 16) + 1);
}

static enum step_result count_pattern(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    set_zr(cpu, bits(insn, 4, 0), true, pattern_count(insn, (unsigned)op->arg >> 4));
    return STEP_OK;
}
static const struct sve_op count_ops[] = {
    { "cntb", { NULL }, 0, ES(0) }, { "cnth", { NULL }, 0, ES(1) }, { "cntw", { NULL }, 0, ES(2) },
    { "cntd", { NULL }, 0, ES(3) }, { NULL }
};

static enum step_result step_gpr(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    count_gpr(cpu, bits(insn, 4, 0), pattern_count(insn, (unsigned)op->arg >> 4), op->arg);
    return STEP_OK;
}
static enum step_result step_vector(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = (unsigned)op->arg >> 4;

    count_vector(cpu, bits(insn, 4, 0), es, pattern_count(insn, es), op->arg);
    return STEP_OK;
}

#define EACH_SIZE(name, how)                                                            \
    { name "b", { NULL }, 0, (how) | ES(0) }, { name "h", { NULL }, 0, (how) | ES(1) }, \
    { name "w", { NULL }, 0, (how) | ES(2) }, { name "d", { NULL }, 0, (how) | ES(3) }
static const struct sve_op step_ops[] = {
    EACH_SIZE("inc", 0), EACH_SIZE("dec", DEC), EACH_SIZE("sqinc", SAT),
    EACH_SIZE("sqdec", SAT | DEC), EACH_SIZE("uqinc", SAT | UNS),
    EACH_SIZE("uqdec", SAT | UNS | DEC), { NULL }
};
static const struct sve_op step32_ops[] = {
    EACH_SIZE("sqinc", SAT | NARROW), EACH_SIZE("sqdec", SAT | DEC | NARROW),
    EACH_SIZE("uqinc", SAT | UNS | NARROW), EACH_SIZE("uqdec", SAT | UNS | DEC | NARROW), { NULL }
};

static enum step_result cntp(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    set_zr(cpu, bits(insn, 4, 0), true,
           count_active(pg4(cpu, insn) & pn(cpu, insn), bits(insn, 23, 22)));
    return STEP_OK;
}
static const struct sve_op cntp_ops[] = { { "cntp", { NULL } }, { NULL } };

static enum step_result step_pred_gpr(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    count_gpr(cpu, bits(insn, 4, 0), count_active(pn(cpu, insn), bits(insn, 23, 22)), op->arg);
    return STEP_OK;
}
static enum step_result step_pred_vector(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);

    if (!es)
        return STEP_UNDEF;
    count_vector(cpu, bits(insn, 4, 0), es, count_active(pn(cpu, insn), es), op->arg);
    return STEP_OK;
}
static const struct sve_op step_pred_ops[] = {
    { "incp", { NULL }, 0, 0 }, { "decp", { NULL }, 0, DEC }, { "sqincp", { NULL }, 0, SAT },
    { "sqdecp", { NULL }, 0, SAT | DEC }, { "uqincp", { NULL }, 0, SAT | UNS },
    { "uqdecp", { NULL }, 0, SAT | UNS | DEC }, { NULL }
};
static const struct sve_op step_pred32_ops[] = {
    { "sqincp", { NULL }, 0, SAT | NARROW }, { "sqdecp", { NULL }, 0, SAT | DEC | NARROW },
    { "uqincp", { NULL }, 0, SAT | UNS | NARROW },
    { "uqdecp", { NULL }, 0, SAT | UNS | DEC | NARROW }, { NULL }
};

/* ADDVL, ADDPL and RDVL: arg is the unit in bytes. */
static enum step_result add_length(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    set_sp(cpu, bits(insn, 4, 0), true,
           reg_sp(cpu, bits(insn, 20, 16)) + (uint64_t)(sext(bits(insn, 10, 5), 6) * op->arg));
    return STEP_OK;
}
static const struct sve_op add_length_ops[] = {
    { "addvl", { NULL }, 0, SVE_BYTES }, { "addpl", { NULL }, 0, SVE_BYTES / 8 }, { NULL }
};

static enum step_result rdvl(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    set_zr(cpu, bits(insn, 4, 0), true, (uint64_t)(sext(bits(insn, 10, 5), 6) * SVE_BYTES));
    return STEP_OK;
}
static const struct sve_op rdvl_ops[] = { { "rdvl", { NULL } }, { NULL } };

const struct sve_family sve_pred_families[] = {
    { "p_p_pp_z", logical, logical_ops }, { "p_p_pp_", select_pred, select_ops },
    { "p_p_p_", brk, brk_ops }, { "p_p_p_z", brk, brk_ops }, { "p_p_pp_", brk_pair, brk_pair_ops },
    { "p_p_pp_", brkn, brkn_ops }, { "_p_p_", ptest, ptest_ops }, { "p_p_p_", pfirst, pfirst_ops },
    { "p_p_p_", pnext, pnext_ops }, { "p_s_", ptrue, ptrue_ops }, { "p_", pfalse, pfalse_ops },
    { "p_f_", rdffr, rdffr_ops }, { "p_p_f_", rdffr, rdffr_pred_ops }, { "f_p_", wrffr, wrffr_ops },
    { "f_", wrffr, setffr_ops }, { "p_pp_", permute_pred, permute_ops },
    { "p_p_", rev_pred, rev_ops }, { "p_p_", unpack_pred, unpack_ops },
    { "p_p_zz_", compare, compare_ops }, { "p_p_zw_", compare_wide, compare_ops },
    { "p_p_zi_", compare_immediate, compare_ops }, { "p_p_zz_", match, match_ops },
    { "p_p_rr_", while_loop, while_ops }, { "p_rr_", while_pointers, while_pointers_ops },
    { "rr_", cterm, cterm_ops }, { "r_s_", count_pattern, count_ops },
    { "r_rs_", step_gpr, step_ops }, { "r_rs_x", step_gpr, step_ops },
    { "r_rs_sx", step_gpr, step32_ops }, { "r_rs_uw", step_gpr, step32_ops },
    { "z_zs_", step_vector, step_ops }, { "r_p_p_", cntp, cntp_ops },
    { "r_p_r_", step_pred_gpr, step_pred_ops }, { "r_p_r_x", step_pred_gpr, step_pred_ops },
    { "r_p_r_sx", step_pred_gpr, step_pred32_ops }, { "r_p_r_uw", step_pred_gpr, step_pred32_ops },
    { "z_p_z_", step_pred_vector, step_pred_ops }, { "r_ri_", add_length, add_length_ops },
    { "r_i_", rdvl, rdvl_ops }, { NULL }
};
