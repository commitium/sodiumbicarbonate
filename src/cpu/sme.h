/* SME and SME2. Decoding is shared with SVE: see sve.h. */
#ifndef G6_SME_H
#define G6_SME_H

#include "cpu/sve.h"

/*
 * The first row of ZA that an instruction on array vectors uses for the first of
 * regs registers: W8 to W11 plus an offset, down to a multiple of rows. The next
 * registers' rows are vl / regs further on each.
 */
unsigned sme_array_row(const struct cpu *cpu, uint32_t insn, unsigned regs, unsigned offset,
                       unsigned rows);

/* Outer products and operations on the array (sme_array.c), described by their name. */
struct sme_array;
const struct sme_array *sme_parse_array(const char *name);
enum step_result sme_array(struct cpu *cpu, uint32_t insn, const struct sme_array *a);

#endif
