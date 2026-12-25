/*
 * SVE and SVE2 with a vector length of 128 bits, so that the Z registers are
 * the V registers and a predicate has 16 bits, one for each byte.
 *
 * Instructions are found by the name of their encoding in the generated table.
 * The part up to the first underscore says what to do with elements; the rest
 * (the form) says where the operands are, for example "Z_P_ZZ_".
 */
#ifndef G6_SVE_H
#define G6_SVE_H

#include "cpu/velem.h"

#define SVE_BYTES 16
#define ALL_TRUE 0xffff

/* The tables of operations leave out fields that are zero. */
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

struct sve_op {
    const char *name;               /* mnemonic */
    union {
        /* On zero-extended elements of w bits; excess result bits are dropped. */
        uint64_t (*binary)(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w);
        uint64_t (*unary)(struct cpu *cpu, uint64_t a, unsigned w);
        s128 (*wide)(s128 a, s128 b);
        bool (*compare)(struct cpu *cpu, uint64_t a, uint64_t b, unsigned w);
        uint64_t (*ternary)(struct cpu *cpu, uint64_t acc, uint64_t a, uint64_t b, unsigned w);
    };
    uint8_t sizes;                  /* bit n: elements of 1 << n bytes exist; 0 is all */
    int arg;                        /* anything else the form's function needs */
};

/* Executes an instruction except for advancing the PC. */
typedef enum step_result sve_form(struct cpu *cpu, uint32_t insn, const struct sve_op *op);

struct sve_family {
    const char *form;
    sve_form *run;
    const struct sve_op *ops;       /* ends with a null name */
};

extern const struct sve_family sve_int_families[], sve_perm_families[], sve_pred_families[],
                               sve_fp_families[];

/* Loads, stores and prefetches (sve_mem.c), described by their name. */
struct sve_access;
const struct sve_access *sve_parse_access(const char *name);
enum step_result sve_memory(struct cpu *cpu, uint32_t insn, const struct sve_access *a);

static inline unsigned nels(unsigned es) { return SVE_BYTES >> es; }

static inline bool active(unsigned p, unsigned es, unsigned i)
{
    return p >> (i << es) & 1;
}

/* The predicate bits that matter for elements of this size. */
static inline unsigned element_mask(unsigned es)
{
    static const uint16_t masks[] = { 0xffff, 0x5555, 0x1111, 0x0101 };

    return masks[es];
}

static inline bool size_ok(const struct sve_op *op, unsigned es)
{
    return !op->sizes || (op->sizes >> es & 1);
}

static inline unsigned pg3(const struct cpu *cpu, uint32_t insn)
{
    return cpu->p[bits(insn, 12, 10)];
}

/* Index of the last or first active element, or -1. */
int sve_last_active(unsigned pg, unsigned es);
int sve_first_active(unsigned pg, unsigned es);
/* Set NZCV as a predicate-setting instruction does. */
void sve_predicate_test(struct cpu *cpu, unsigned mask, unsigned result, unsigned es);
/* Shift amounts from the tsz:imm3 field. False if the encoding is reserved. */
bool sve_shift_amount(unsigned tsz_imm, unsigned *es, unsigned *left, unsigned *right);
/* The number of elements that a pattern such as VL4 or ALL names. */
unsigned sve_pattern(unsigned pattern, unsigned es);

#endif
