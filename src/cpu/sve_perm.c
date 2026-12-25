/* SVE: moves, permutations, address generation and selecting elements. */
#include "cpu/sve.h"

static union vreg *zd(struct cpu *cpu, uint32_t insn) { return &cpu->vr[bits(insn, 4, 0)]; }
static union vreg zn(const struct cpu *cpu, uint32_t insn) { return cpu->vr[bits(insn, 9, 5)]; }
static union vreg zm(const struct cpu *cpu, uint32_t insn) { return cpu->vr[bits(insn, 20, 16)]; }

static union vreg fill(const struct cpu *cpu, unsigned es, uint64_t v)
{
    union vreg r = { 0 };

    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, v);
    return r;
}

/* ---- Permutations of two vectors ---- */

/* arg: 0 ZIP, 1 UZP, 2 TRN; plus 4 for the second halves or odd elements */
static enum step_result permute(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), half = nels(cpu, es) / 2, second = op->arg >> 2 & 1;
    union vreg r = { 0 }, src[2] = { zn(cpu, insn), zm(cpu, insn) };

    for (unsigned i = 0; i < nels(cpu, es); i++)
        switch (op->arg & 3) {
        case 0: put(&r, es, i, el(&src[i & 1], es, i / 2 + second * half)); break;
        case 1: put(&r, es, i, el(&src[i / half], es, 2 * (i % half) + second)); break;
        default: put(&r, es, i, el(&src[i & 1], es, (i & ~1u) + second)); break;
        }
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op permute_ops[] = {
    { "zip1", { NULL }, 0, 0 }, { "zip2", { NULL }, 0, 4 }, { "uzp1", { NULL }, 0, 1 },
    { "uzp2", { NULL }, 0, 5 }, { "trn1", { NULL }, 0, 2 }, { "trn2", { NULL }, 0, 6 }, { NULL }
};

/* arg: number of table registers, or 0 for TBX */
static enum step_result table(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), rn = bits(insn, 9, 5), regs = op->arg ? (unsigned)op->arg : 1;
    union vreg r = *zd(cpu, insn), m = zm(cpu, insn);

    for (unsigned i = 0; i < nels(cpu, es); i++) {
        uint64_t index = el(&m, es, i);

        if (index < regs * nels(cpu, es))
            put(&r, es, i, el(&cpu->vr[(rn + index / nels(cpu, es)) % 32], es,
                              (unsigned)index % nels(cpu, es)));
        else if (op->arg)
            put(&r, es, i, 0);
    }
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op tbl1_ops[] = { { "tbl", { NULL }, 0, 1 }, { NULL } };
static const struct sve_op tbl2_ops[] = { { "tbl", { NULL }, 0, 2 }, { NULL } };
static const struct sve_op tbx_ops[] = { { "tbx", { NULL }, 0, 0 }, { NULL } };

/* The pair of vectors that EXT and SPLICE read. arg: consecutive registers */
static void two_vectors(const struct cpu *cpu, uint32_t insn, bool consecutive, union vreg v[2])
{
    unsigned rn = bits(insn, 9, 5);

    v[0] = consecutive ? cpu->vr[rn] : cpu->vr[bits(insn, 4, 0)];
    v[1] = consecutive ? cpu->vr[(rn + 1) % 32] : cpu->vr[rn];
}

static enum step_result ext(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned pos = bits(insn, 20, 16) << 3 | bits(insn, 12, 10);
    union vreg r = { 0 }, v[2];

    two_vectors(cpu, insn, op->arg, v);
    if (pos >= cpu->vl)
        pos = 0;
    for (unsigned i = 0; i < cpu->vl; i++)
        r.b[i] = v[(i + pos) / cpu->vl].b[(i + pos) % cpu->vl];
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op ext_ops[] = { { "ext", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op ext_con_ops[] = { { "ext", { NULL }, 0, 1 }, { NULL } };

/* The first vector from its first to its last active element, then the second one. */
static enum step_result splice(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = pg3(cpu, insn), k = 0;
    int first = sve_first_active(pg, es), last = sve_last_active(pg, es);
    union vreg r = { 0 }, v[2];

    two_vectors(cpu, insn, op->arg, v);
    for (int i = first; first >= 0 && i <= last; i++)
        put(&r, es, k++, el(&v[0], es, (unsigned)i));
    for (unsigned i = 0; k < nels(cpu, es); i++)
        put(&r, es, k++, el(&v[1], es, i));
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op splice_ops[] = { { "splice", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op splice_con_ops[] = { { "splice", { NULL }, 0, 1 }, { NULL } };

/* ---- Permutations of one vector ---- */

static enum step_result rev(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg r = { 0 }, n = zn(cpu, insn);

    (void)op;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, el(&n, es, nels(cpu, es) - 1 - i));
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op rev_ops[] = { { "rev", { NULL } }, { NULL } };

/* arg: 1 unsigned, 2 the upper half */
static enum step_result unpack(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);
    union vreg r = { 0 }, n = zn(cpu, insn);

    if (!es)
        return STEP_UNDEF;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(&r, es, i, (uint64_t)iel(&n, es - 1, i + (op->arg & 2 ? nels(cpu, es) : 0), op->arg & 1));
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op unpack_ops[] = {
    { "sunpklo", { NULL }, 0, 0 }, { "uunpklo", { NULL }, 0, 1 }, { "sunpkhi", { NULL }, 0, 2 },
    { "uunpkhi", { NULL }, 0, 3 }, { NULL }
};

static enum step_result compact(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = 2 + bit(insn, 22), pg = pg3(cpu, insn), k = 0;
    union vreg r = { 0 }, n = zn(cpu, insn);

    (void)op;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(&r, es, k++, el(&n, es, i));
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op compact_ops[] = { { "compact", { NULL } }, { NULL } };

/* arg: from a vector register rather than a general one */
static enum step_result insr(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), rn = bits(insn, 9, 5);
    uint64_t v = op->arg ? cpu->vr[rn].d[0] : reg_zr(cpu, rn);
    union vreg *d = zd(cpu, insn);

    for (unsigned i = nels(cpu, es) - 1; i > 0; i--)
        put(d, es, i, el(d, es, i - 1));
    put(d, es, 0, v);
    return STEP_OK;
}
static const struct sve_op insr_r_ops[] = { { "insr", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op insr_v_ops[] = { { "insr", { NULL }, 0, 1 }, { NULL } };

/* ---- Filling a vector ---- */

static enum step_result dup_element(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned imm = bits(insn, 23, 22) << 5 | bits(insn, 20, 16), es, index;
    union vreg n = zn(cpu, insn);

    (void)op;
    if (!(imm & 0x1f))
        return STEP_UNDEF;
    es = (unsigned)__builtin_ctz(imm);
    index = imm >> (es + 1);
    if (es == 4) {                              /* 128-bit elements */
        union vreg r = { 0 };

        for (unsigned i = 0; i < nels(cpu, 3) && index < cpu->vl / 16; i++)
            r.d[i] = n.d[2 * index + (i & 1)];
        *zd(cpu, insn) = r;
        return STEP_OK;
    }
    *zd(cpu, insn) = fill(cpu, es, index < nels(cpu, es) ? el(&n, es, index) : 0);
    return STEP_OK;
}
static enum step_result dup_register(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    *zd(cpu, insn) = fill(cpu, bits(insn, 23, 22), reg_sp(cpu, bits(insn, 9, 5)));
    return STEP_OK;
}
static enum step_result dup_immediate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), sh = bit(insn, 13);

    (void)op;
    if (!es && sh)
        return STEP_UNDEF;
    *zd(cpu, insn) = fill(cpu, es, (uint64_t)sext(bits(insn, 12, 5), 8) << (8 * sh));
    return STEP_OK;
}
static enum step_result fdup(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);

    (void)op;
    if (!es)
        return STEP_UNDEF;
    *zd(cpu, insn) = fill(cpu, es, fp_expand_imm(fmt_of(es), bits(insn, 12, 5)));
    return STEP_OK;
}
static const struct sve_op dup_ops[] = { { "dup", { NULL } }, { NULL } };
static const struct sve_op fdup_ops[] = { { "fdup", { NULL } }, { NULL } };

/* Copy v into the active elements; the others are zeroed or kept. */
static enum step_result copy(struct cpu *cpu, uint32_t insn, uint64_t pg, uint64_t v, bool zeroing)
{
    unsigned es = bits(insn, 23, 22);

    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(zd(cpu, insn), es, i, v);
        else if (zeroing)
            put(zd(cpu, insn), es, i, 0);
    return STEP_OK;
}
static enum step_result cpy_immediate(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned sh = bit(insn, 13);

    if (!bits(insn, 23, 22) && sh)
        return STEP_UNDEF;
    return copy(cpu, insn, cpu->p[bits(insn, 19, 16)],
                (uint64_t)sext(bits(insn, 12, 5), 8) << (8 * sh), op->arg);
}
static enum step_result fcpy(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22);

    (void)op;
    if (!es)
        return STEP_UNDEF;
    return copy(cpu, insn, cpu->p[bits(insn, 19, 16)],
                fp_expand_imm(fmt_of(es), bits(insn, 12, 5)), false);
}
static enum step_result cpy_register(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned rn = bits(insn, 9, 5);

    return copy(cpu, insn, pg3(cpu, insn), op->arg ? cpu->vr[rn].d[0] : reg_sp(cpu, rn), false);
}
static const struct sve_op cpy_ops[] = { { "cpy", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op cpy_zero_ops[] = { { "cpy", { NULL }, 0, 1 }, { NULL } };
static const struct sve_op fcpy_ops[] = { { "fcpy", { NULL } }, { NULL } };

static enum step_result sel_vectors(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = bits(insn, 23, 22), pg = cpu->p[bits(insn, 13, 10)];
    union vreg r = zm(cpu, insn), n = zn(cpu, insn);

    (void)op;
    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(&r, es, i, el(&n, es, i));
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op sel_ops[] = { { "sel", { NULL } }, { NULL } };

/* MOVPRFX is an ordinary move here, which the architecture allows. */
static enum step_result movprfx(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    uint64_t es = op->arg ? bits(insn, 23, 22) : 3, pg = op->arg ? pg3(cpu, insn) : all_true(cpu);
    union vreg n = zn(cpu, insn);

    for (unsigned i = 0; i < nels(cpu, es); i++)
        if (active(pg, es, i))
            put(zd(cpu, insn), es, i, el(&n, es, i));
        else if (!bit(insn, 16))
            put(zd(cpu, insn), es, i, 0);
    return STEP_OK;
}
static const struct sve_op movprfx_ops[] = { { "movprfx", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op movprfx_pred_ops[] = { { "movprfx", { NULL }, 0, 1 }, { NULL } };

/* ---- Series and addresses ---- */

/* arg: 1 the start is a register, 2 the step is */
static enum step_result index_series(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), rn = bits(insn, 9, 5), rm = bits(insn, 20, 16);
    uint64_t start = op->arg & 1 ? reg_zr(cpu, rn) : (uint64_t)sext(rn, 5);
    uint64_t step = op->arg & 2 ? reg_zr(cpu, rm) : (uint64_t)sext(rm, 5);

    for (unsigned i = 0; i < nels(cpu, es); i++)
        put(zd(cpu, insn), es, i, start + i * step);
    return STEP_OK;
}
static const struct sve_op index_ii_ops[] = { { "index", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op index_ri_ops[] = { { "index", { NULL }, 0, 1 }, { NULL } };
static const struct sve_op index_ir_ops[] = { { "index", { NULL }, 0, 2 }, { NULL } };
static const struct sve_op index_rr_ops[] = { { "index", { NULL }, 0, 3 }, { NULL } };

/* arg: 0 offsets as large as the elements, 1 signed 32 bits, 2 unsigned 32 bits */
static enum step_result adr(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = op->arg ? 3 : 2 + bit(insn, 22);
    union vreg r = { 0 }, n = zn(cpu, insn), m = zm(cpu, insn);

    for (unsigned i = 0; i < nels(cpu, es); i++) {
        uint64_t v = el(&m, es, i);

        if (op->arg)
            v = op->arg == 1 ? (uint64_t)sext(v, 32) : (uint32_t)v;
        put(&r, es, i, el(&n, es, i) + (v << bits(insn, 11, 10)));
    }
    *zd(cpu, insn) = r;
    return STEP_OK;
}
static const struct sve_op adr_ops[] = { { "adr", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op adr_s32_ops[] = { { "adr", { NULL }, 0, 1 }, { NULL } };
static const struct sve_op adr_u32_ops[] = { { "adr", { NULL }, 0, 2 }, { NULL } };

/* ---- The last active element, or the one after it ---- */

enum { AFTER = 1, COND = 2, TO_GPR = 4, TO_VECTOR = 8 };

static enum step_result last(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = bits(insn, 23, 22), rd = bits(insn, 4, 0);
    int k = sve_last_active(pg3(cpu, insn), es);
    union vreg n = zn(cpu, insn);
    uint64_t v;

    if (k < 0 && (op->arg & COND)) {
        /* Nothing active: the destination keeps its value, cut to an element. */
        if (op->arg & TO_VECTOR)
            return STEP_OK;
        v = op->arg & TO_GPR ? reg_zr(cpu, rd) : cpu->vr[rd].d[0];
        v &= ones(8u << es);
    } else {
        if (op->arg & AFTER)
            k = k + 1 == (int)nels(cpu, es) ? 0 : k + 1;
        else if (k < 0)
            k = (int)nels(cpu, es) - 1;
        v = el(&n, es, (unsigned)k);
    }
    if (op->arg & TO_VECTOR)
        cpu->vr[rd] = fill(cpu, es, v);
    else if (op->arg & TO_GPR)
        set_zr(cpu, rd, true, v);
    else
        cpu->vr[rd] = (union vreg){ .d = { v, 0 } };
    return STEP_OK;
}
static const struct sve_op last_v_ops[] = {
    { "lasta", { NULL }, 0, AFTER }, { "lastb", { NULL }, 0, 0 },
    { "clasta", { NULL }, 0, AFTER | COND }, { "clastb", { NULL }, 0, COND }, { NULL }
};
static const struct sve_op last_r_ops[] = {
    { "lasta", { NULL }, 0, AFTER | TO_GPR }, { "lastb", { NULL }, 0, TO_GPR },
    { "clasta", { NULL }, 0, AFTER | COND | TO_GPR }, { "clastb", { NULL }, 0, COND | TO_GPR },
    { NULL }
};
static const struct sve_op last_z_ops[] = {
    { "clasta", { NULL }, 0, AFTER | COND | TO_VECTOR },
    { "clastb", { NULL }, 0, COND | TO_VECTOR }, { NULL }
};

const struct sve_family sve_perm_families[] = {
    { "z_zz_", permute, permute_ops }, { "z_zz_1", table, tbl1_ops }, { "z_zz_2", table, tbl2_ops },
    { "z_zz_", table, tbx_ops }, { "z_zi_des", ext, ext_ops }, { "z_zi_con", ext, ext_con_ops },
    { "z_p_zz_des", splice, splice_ops }, { "z_p_zz_con", splice, splice_con_ops },
    { "z_z_", rev, rev_ops }, { "z_z_", unpack, unpack_ops }, { "z_p_z_", compact, compact_ops },
    { "z_r_", insr, insr_r_ops }, { "z_v_", insr, insr_v_ops }, { "z_zi_", dup_element, dup_ops },
    { "z_r_b_", dup_register, dup_ops }, { "z_r_h_", dup_register, dup_ops },
    { "z_r_s_", dup_register, dup_ops },
    { "z_r_d_", dup_register, dup_ops }, { "z_i_", dup_immediate, dup_ops },
    { "z_i_", fdup, fdup_ops }, { "z_p_i_", cpy_immediate, cpy_ops },
    { "z_o_i_", cpy_immediate, cpy_zero_ops }, { "z_p_i_", fcpy, fcpy_ops },
    { "z_p_r_b_", cpy_register, cpy_ops }, { "z_p_r_h_", cpy_register, cpy_ops },
    { "z_p_r_s_", cpy_register, cpy_ops }, { "z_p_r_d_", cpy_register, cpy_ops },
    { "z_p_v_", cpy_register, cpy_zero_ops },
    { "z_p_zz_", sel_vectors, sel_ops }, { "z_z_", movprfx, movprfx_ops },
    { "z_p_z_", movprfx, movprfx_pred_ops }, { "z_ii_", index_series, index_ii_ops },
    { "z_ri_", index_series, index_ri_ops }, { "z_ir_", index_series, index_ir_ops },
    { "z_rr_", index_series, index_rr_ops }, { "z_az_sd_same_scaled", adr, adr_ops },
    { "z_az_d_s32_scaled", adr, adr_s32_ops }, { "z_az_d_u32_scaled", adr, adr_u32_ops },
    { "v_p_z_", last, last_v_ops }, { "r_p_z_", last, last_r_ops }, { "z_p_zz_", last, last_z_ops },
    { NULL }
};
