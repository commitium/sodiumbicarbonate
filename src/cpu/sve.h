/*
 * SVE and SVE2. A predicate has a bit for each byte of a vector.
 *
 * Instructions are found by the name of their encoding in the generated table.
 * The part up to the first underscore says what to do with elements; the rest
 * (the form) says where the operands are, for example "Z_P_ZZ_".
 */
#ifndef G6_SVE_H
#define G6_SVE_H

#include "cpu/velem.h"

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
                               sve_fp_families[], sme_families[], sme_multi_families[];

/* Loads, stores and prefetches (sve_mem.c), described by their name. */
struct sve_access;
const struct sve_access *sve_parse_access(const char *name);
/* Could anything stop a store of size bytes to these? Then nothing should be written. */
bool sve_can_store(struct cpu *cpu, const uint64_t *addr, uint64_t pg, unsigned es, unsigned size);
enum step_result sve_memory(struct cpu *cpu, uint32_t insn, const struct sve_access *a);

static inline unsigned nels(const struct cpu *cpu, unsigned es) { return cpu->vl >> es; }

static inline uint64_t all_true(const struct cpu *cpu) { return ones(cpu->vl); }

static inline bool active(uint64_t p, unsigned es, unsigned i)
{
    return p >> (i << es) & 1;
}

/* The predicate bits that matter for elements of this size. */
static inline uint64_t element_mask(unsigned es)
{
    static const uint64_t masks[] = {
        ~0ull, 0x5555555555555555, 0x1111111111111111, 0x0101010101010101,
    };

    return masks[es];
}

/* Elements are often picked within each 128 bits: element `index` of i's segment. */
static inline unsigned in_segment(unsigned es, unsigned i, unsigned index)
{
    return (i & ~((16u >> es) - 1)) + index;
}

static inline bool size_ok(const struct sve_op *op, unsigned es)
{
    return !op->sizes || (op->sizes >> es & 1);
}

static inline uint64_t pg3(const struct cpu *cpu, uint32_t insn)
{
    return cpu->p[bits(insn, 12, 10)] & all_true(cpu);
}

/* Index of the last or first active element, or -1. */
int sve_last_active(uint64_t pg, unsigned es);
int sve_first_active(uint64_t pg, unsigned es);
/* The elements of up to four vectors that a predicate used as a counter selects. */
void sve_counter_mask(const struct cpu *cpu, unsigned pn, uint64_t mask[4]);
/* Set NZCV as a predicate-setting instruction does. */
void sve_predicate_test(struct cpu *cpu, uint64_t mask, uint64_t result, unsigned es);
/* Shift amounts from the tsz:imm3 field. False if the encoding is reserved. */
bool sve_shift_amount(unsigned tsz_imm, unsigned *es, unsigned *left, unsigned *right);
/* The number of elements that a pattern such as VL4 or ALL names. */
unsigned sve_pattern(const struct cpu *cpu, unsigned pattern, unsigned es);

#endif
