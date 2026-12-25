/* SME: streaming mode, and moving data to and from the matrix (ZA) and ZT0. */
#include <string.h>

#include "cpu/sme.h"
#include "mem/mmu.h"
#include "soc/machine.h"

/* Why an SME instruction is trapped, in the syndrome. */
enum { TRAP_ACCESS, TRAP_STREAMING, TRAP_NOT_STREAMING, TRAP_ZA_OFF, TRAP_ZT0 };

enum { SMCR_EZT0 = 1 << 30 };

static bool sme_trap(struct cpu *cpu, unsigned why, unsigned target)
{
    trap(cpu, EC_SME, why);
    cpu->trap.target_el = target;
    return false;
}

bool sme_enabled(struct cpu *cpu, unsigned need)
{
    unsigned smen = cpu->cpacr >> 24 & 3, target = 0;

    /* Only EL3 controls the priority registers. */
    if (need & SME_PRIORITY)
        return cpu->m->start_el < 3 || cpu->cptr[3] >> 12 & 1 || sme_trap(cpu, TRAP_ACCESS, 3);
    if (cpu->el <= 1 && !(cpu->hcr & HCR_TGE) && (!(smen & 1) || (smen == 1 && !cpu->el)))
        target = 1;
    else if (cpu->m->start_el >= 2 && cpu->el <= 2 && (cpu->cptr[2] >> 12 & 1))
        target = 2;
    else if (cpu->m->start_el >= 3 && !(cpu->cptr[3] >> 12 & 1))
        target = 3;
    /* A trap of FP and SIMD to a lower level comes first. */
    if ((need & SME_ACCESS) && !fp_enabled(cpu) && (!target || cpu->trap.target_el < target))
        return false;
    if (target)
        return sme_trap(cpu, TRAP_ACCESS, target);
    if ((need & SME_STREAMING) && !cpu->sm)
        return sme_trap(cpu, TRAP_NOT_STREAMING, 0);
    if ((need & SME_ZA) && !cpu->za_on)
        return sme_trap(cpu, TRAP_ZA_OFF, 0);
    for (unsigned el = cpu->el ? cpu->el : 1; (need & SME_ZT0) && el <= cpu->m->start_el; el++)
        if (!(cpu->smcr[el] & SMCR_EZT0) && !(el == 1 && !cpu->el && (cpu->hcr & HCR_TGE)))
            return sme_trap(cpu, TRAP_ZT0, el);
    return true;
}

enum step_result sme_illegal(struct cpu *cpu)
{
    sme_trap(cpu, TRAP_STREAMING, 0);
    return STEP_TRAP;
}

/*
 * Streaming mode has scalar floating point, but hardly any of Advanced SIMD.
 * Loads and stores of structures check for themselves.
 */
bool sme_simd_allowed(uint32_t insn)
{
    static const struct { uint32_t mask, value; bool allowed; } rules[] = {
        { 0xbffffc00, 0x0e012c00, true }, { 0xbffffc00, 0x0e022c00, true },     /* SMOV */
        { 0xfffffc00, 0x4e042c00, true },
        { 0xfffffc00, 0x0e013c00, true }, { 0xfffffc00, 0x0e023c00, true },     /* UMOV */
        { 0xfffffc00, 0x0e043c00, true }, { 0xfffffc00, 0x4e083c00, true },
        { 0x9e000000, 0x0e000000, false },              /* vectors */
        { 0xdf20dc00, 0x5e20dc00, true },               /* FMULX, FRECPS, FRSQRTS */
        { 0xdf60dc00, 0x5e401c00, true },
        { 0xdfbffc00, 0x5ea1d800, true }, { 0xdfbffc00, 0x5ea1f800, true },     /* FRECPE ... */
        { 0xdffffc00, 0x5ef9d800, true }, { 0xdffffc00, 0x5ef9f800, true },
        { 0xde000000, 0x5e000000, false },              /* single elements */
        { 0xff000000, 0xce000000, false },              /* cryptography */
        { 0xfffffc00, 0x1e7e0000, false },              /* FJCVTZS */
    };

    for (unsigned i = 0; i < sizeof(rules) / sizeof(rules[0]); i++)
        if ((insn & rules[i].mask) == rules[i].value)
            return rules[i].allowed;
    return true;
}

void sme_set_mode(struct cpu *cpu, bool sm, bool za)
{
    if (sm != cpu->sm) {
        memset(cpu->vr, 0, sizeof(cpu->vr));
        memset(cpu->p, 0, sizeof(cpu->p));
        cpu->ffr = 0;
        cpu->fp.flags = 0x0800009f;
    }
    if (za && !cpu->za_on) {
        memset(cpu->za, 0, sizeof(cpu->za));
        memset(&cpu->zt0, 0, sizeof(cpu->zt0));
    }
    cpu->sm = sm;
    cpu->za_on = za;
}

/* ---- Tiles. Tile t of 1 << es byte elements has every (1 << es)th row of ZA. ---- */

/* W12 to W15 and an offset choose a row or, if vertical, a column. */
static unsigned slice_index(const struct cpu *cpu, uint32_t insn, unsigned es, unsigned offset)
{
    return ((unsigned)cpu->x[12 + bits(insn, 14, 13)] + offset) % nels(cpu, es);
}

static uint64_t *quad(struct cpu *cpu, unsigned row, unsigned i)
{
    return &cpu->za[row].d[2 * i];
}

/* Element i of a slice. For es = 4, half is which 64 bits of it. */
static uint64_t tile_get(struct cpu *cpu, unsigned es, unsigned tile, bool vertical,
                         unsigned slice, unsigned i, unsigned half)
{
    unsigned row = tile + ((vertical ? i : slice) << es), column = vertical ? slice : i;

    return es == 4 ? quad(cpu, row, column)[half] : el(&cpu->za[row], es, column);
}

static void tile_put(struct cpu *cpu, unsigned es, unsigned tile, bool vertical, unsigned slice,
                     unsigned i, unsigned half, uint64_t v)
{
    unsigned row = tile + ((vertical ? i : slice) << es), column = vertical ? slice : i;

    if (es == 4)
        quad(cpu, row, column)[half] = v;
    else
        put(&cpu->za[row], es, column, v);
}

/* MOVA between a slice and a predicated vector. arg: element size, + 8 from ZA */
static enum step_result mova_slice(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = op->arg & 7;
    bool vertical = bit(insn, 15), from = op->arg & 8;
    unsigned field = from ? bits(insn, 8, 5) : bits(insn, 3, 0);
    unsigned tile = field >> (4 - es), slice = slice_index(cpu, insn, es, field & (15 >> es));
    union vreg *z = &cpu->vr[from ? bits(insn, 4, 0) : bits(insn, 9, 5)];
    uint64_t pg = pg3(cpu, insn);

    for (unsigned i = 0; i < nels(cpu, es); i++)
        for (unsigned half = 0; half < (es == 4 ? 2 : 1); half++) {
            if (!active(pg, es, i))
                continue;
            if (es == 4 && from)
                z->d[2 * i + half] = tile_get(cpu, 4, tile, vertical, slice, i, half);
            else if (from)
                put(z, es, i, tile_get(cpu, es, tile, vertical, slice, i, 0));
            else
                tile_put(cpu, es, tile, vertical, slice, i, half,
                         es == 4 ? z->d[2 * i + half] : el(z, es, i));
        }
    return STEP_OK;
}
static const struct sve_op mova_slice_ops[][2] = {
    { { "mova", { NULL }, 0, 0 } }, { { "mova", { NULL }, 0, 1 } }, { { "mova", { NULL }, 0, 2 } },
    { { "mova", { NULL }, 0, 3 } }, { { "mova", { NULL }, 0, 4 } }, { { "mova", { NULL }, 0, 8 } },
    { { "mova", { NULL }, 0, 9 } }, { { "mova", { NULL }, 0, 10 } },
    { { "mova", { NULL }, 0, 11 } }, { { "mova", { NULL }, 0, 12 } },
};

/* The same for two or four slices and vectors. arg: element size, + 8 from ZA, + 16 four */
static enum step_result mova_slices(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = op->arg & 7, regs = op->arg & 16 ? 4 : 2, field, tile, slice, z;
    unsigned offsets = (16u >> es) / regs;      /* how many can be encoded */
    bool from = op->arg & 8;

    if (nels(cpu, es) < regs)
        return STEP_UNDEF;
    offsets = offsets ? offsets : 1;
    field = from ? bits(insn, 7, 5) : bits(insn, 2, 0);
    z = (from ? bits(insn, 4, 0) : bits(insn, 9, 5)) & ~(regs - 1);
    tile = field / offsets;
    slice = (unsigned)cpu->x[12 + bits(insn, 14, 13)];
    slice = (slice - slice % regs + field % offsets * regs) % nels(cpu, es);
    for (unsigned r = 0; r < regs; r++)
        for (unsigned i = 0; i < nels(cpu, es); i++)
            if (from)
                put(&cpu->vr[z + r], es, i, tile_get(cpu, es, tile, bit(insn, 15), slice + r, i, 0));
            else
                tile_put(cpu, es, tile, bit(insn, 15), slice + r, i, 0, el(&cpu->vr[z + r], es, i));
    return STEP_OK;
}
#define SLICES(form, arg) { form, mova_slices, (const struct sve_op[]){ { "mova", { NULL }, 0, arg }, { NULL } } }

/* MOVA between the array and two or four vectors. arg as above. */
static enum step_result mova_array(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned regs = op->arg & 16 ? 4 : 2, z;
    bool from = op->arg & 8;
    unsigned row = sme_array_row(cpu, insn, regs, from ? bits(insn, 7, 5) : bits(insn, 2, 0), 1);

    z = (from ? bits(insn, 4, 0) : bits(insn, 9, 5)) & ~(regs - 1);
    for (unsigned r = 0; r < regs; r++, row += cpu->vl / regs)
        if (from)
            memcpy(&cpu->vr[z + r], &cpu->za[row], cpu->vl);
        else
            memcpy(&cpu->za[row], &cpu->vr[z + r], cpu->vl);
    return STEP_OK;
}
#define ARRAY(form, arg) { form, mova_array, (const struct sve_op[]){ { "mova", { NULL }, 0, arg }, { NULL } } }

unsigned sme_array_row(const struct cpu *cpu, uint32_t insn, unsigned regs, unsigned offset,
                       unsigned rows)
{
    unsigned row = ((unsigned)cpu->x[8 + bits(insn, 14, 13)] + offset) % (cpu->vl / regs);

    return row - row % rows;
}

/* ZERO { mask }: each bit is one of the eight 64-bit tiles. */
static enum step_result zero_tiles(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)op;
    for (unsigned row = 0; row < cpu->vl; row++)
        if (bit(insn, row % 8))
            memset(&cpu->za[row], 0, cpu->vl);
    return STEP_OK;
}
static const struct sve_op zero_ops[] = { { "zero", { NULL } }, { NULL } };

static enum step_result zero_table(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    (void)insn;
    (void)op;
    memset(&cpu->zt0, 0, sizeof(cpu->zt0));
    return STEP_OK;
}

static enum step_result movt(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned rt = bits(insn, 4, 0), i = bits(insn, 14, 12);

    if (op->arg)
        cpu->zt0.d[i] = reg_zr(cpu, rt);
    else
        set_zr(cpu, rt, true, cpu->zt0.d[i]);
    return STEP_OK;
}
static const struct sve_op movt_r_ops[] = { { "movt", { NULL }, 0, 0 }, { NULL } };
static const struct sve_op movt_zt_ops[] = { { "movt", { NULL }, 0, 1 }, { NULL } };

/* LDR and STR of a row of ZA or of ZT0. arg: 1 store, 2 ZT0 */
static enum step_result load_row(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned rn = bits(insn, 9, 5), offset = op->arg & 2 ? 0 : bits(insn, 3, 0);
    unsigned size = op->arg & 2 ? 64 : cpu->vl;
    unsigned row = ((unsigned)cpu->x[12 + bits(insn, 14, 13)] + offset) % cpu->vl;
    union vreg *reg = op->arg & 2 ? &cpu->zt0 : &cpu->za[row];
    uint64_t addr;

    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    addr = reg_sp(cpu, rn) + offset * size;
    if (op->arg & 1 ? !mem_store(cpu, addr, size, reg, cpu->idx)
                    : !mem_load(cpu, addr, size, reg, cpu->idx))
        return STEP_FAULT;
    return STEP_OK;
}
static const struct sve_op load_row_ops[] = {
    { "ldr", { NULL }, 0, 0 }, { "str", { NULL }, 0, 1 }, { NULL }
};
static const struct sve_op load_table_ops[] = {
    { "ldr", { NULL }, 0, 2 }, { "str", { NULL }, 0, 3 }, { NULL }
};

/* LD1 and ST1 of a slice. arg: element size, + 8 store */
static enum step_result load_slice(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    unsigned es = op->arg & 7, rn = bits(insn, 9, 5), size = 1u << es, n = nels(cpu, es);
    unsigned field = bits(insn, 3, 0), tile = field >> (4 - es);
    unsigned slice = slice_index(cpu, insn, es, field & (15 >> es));
    bool vertical = bit(insn, 15), store = op->arg & 8;
    uint64_t pg = pg3(cpu, insn), base, addr[MAX_VL], data[MAX_VL][2] = { 0 };

    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    base = reg_sp(cpu, rn) + (reg_zr(cpu, bits(insn, 20, 16)) << es);
    for (unsigned i = 0; i < n; i++)
        addr[i] = base + i * size;
    if (store && !sve_can_store(cpu, addr, pg, es, size))
        return STEP_FAULT;
    for (unsigned i = 0; i < n; i++) {
        if (!active(pg, es, i))
            continue;
        for (unsigned half = 0; store && half < 2; half++)
            data[i][half] = tile_get(cpu, es, tile, vertical, slice, i, half);
        if (store ? !mem_store(cpu, addr[i], size, data[i], cpu->idx)
                  : !mem_load(cpu, addr[i], size, data[i], cpu->idx))
            return STEP_FAULT;
    }
    for (unsigned i = 0; !store && i < n; i++)
        for (unsigned half = 0; half < (es == 4 ? 2 : 1); half++)
            tile_put(cpu, es, tile, vertical, slice, i, half, data[i][half]);
    return STEP_OK;
}
static const struct sve_op load_slice_ops[] = {
    { "ld1b", { NULL }, 0, 0 }, { "ld1h", { NULL }, 0, 1 }, { "ld1w", { NULL }, 0, 2 },
    { "ld1d", { NULL }, 0, 3 }, { "ld1q", { NULL }, 0, 4 }, { "st1b", { NULL }, 0, 8 },
    { "st1h", { NULL }, 0, 9 }, { "st1w", { NULL }, 0, 10 }, { "st1d", { NULL }, 0, 11 },
    { "st1q", { NULL }, 0, 12 }, { NULL }
};

/* ADDSVL, ADDSPL and RDSVL: arg is how many units there are in a vector, or 0 for RDSVL. */
static enum step_result add_length(struct cpu *cpu, uint32_t insn, const struct sve_op *op)
{
    int64_t n = sext(bits(insn, 10, 5), 6) * (int64_t)cpu->vl;

    if (op->arg)
        set_sp(cpu, bits(insn, 4, 0), true,
               reg_sp(cpu, bits(insn, 20, 16)) + (uint64_t)(n / op->arg));
    else
        set_zr(cpu, bits(insn, 4, 0), true, (uint64_t)n);
    return STEP_OK;
}
static const struct sve_op add_length_ops[] = {
    { "addsvl", { NULL }, 0, 1 }, { "addspl", { NULL }, 0, 8 }, { NULL }
};
static const struct sve_op rdsvl_ops[] = { { "rdsvl", { NULL }, 0, 0 }, { NULL } };

const struct sve_family sme_families[] = {
    { "za_p_rz_b", mova_slice, mova_slice_ops[0] }, { "za_p_rz_h", mova_slice, mova_slice_ops[1] },
    { "za_p_rz_w", mova_slice, mova_slice_ops[2] }, { "za_p_rz_d", mova_slice, mova_slice_ops[3] },
    { "za_p_rz_q", mova_slice, mova_slice_ops[4] }, { "z_p_rza_b", mova_slice, mova_slice_ops[5] },
    { "z_p_rza_h", mova_slice, mova_slice_ops[6] }, { "z_p_rza_w", mova_slice, mova_slice_ops[7] },
    { "z_p_rza_d", mova_slice, mova_slice_ops[8] }, { "z_p_rza_q", mova_slice, mova_slice_ops[9] },
    SLICES("za2_z_b1", 0), SLICES("za2_z_h1", 1), SLICES("za2_z_w1", 2), SLICES("za2_z_d1", 3),
    SLICES("mz2_za_b1", 8), SLICES("mz2_za_h1", 9), SLICES("mz2_za_w1", 10),
    SLICES("mz2_za_d1", 11), SLICES("za4_z_b1", 16), SLICES("za4_z_h1", 17),
    SLICES("za4_z_w1", 18), SLICES("za4_z_d1", 19), SLICES("mz4_za_b1", 24),
    SLICES("mz4_za_h1", 25), SLICES("mz4_za_w1", 26), SLICES("mz4_za_d1", 27),
    ARRAY("za_mz2_1", 0), ARRAY("za_mz4_1", 16), ARRAY("mz_za2_1", 8), ARRAY("mz_za4_1", 24),
    { "za_i_", zero_tiles, zero_ops }, { "zt_i_", zero_table, zero_ops },
    { "r_zt_", movt, movt_r_ops }, { "zt_r_", movt, movt_zt_ops },
    { "za_ri_", load_row, load_row_ops }, { "zt_br_", load_row, load_table_ops },
    { "za_p_rrr_", load_slice, load_slice_ops }, { "r_ri_", add_length, add_length_ops },
    { "r_i_", add_length, rdsvl_ops }, { NULL }
};
