/*
 * Decoded instructions. Each page of code has a table with one entry for every
 * instruction, which is filled in when it is first run. An entry is compared with
 * the instruction in memory each time, so changes to code need no attention.
 */
#ifndef G6_FAST_H
#define G6_FAST_H

#include "cpu/cpu.h"

struct fast_op;
typedef enum step_result fast_fn(struct cpu *cpu, const struct fast_op *op);

struct fast_op {
    fast_fn *run;
    uint64_t imm;
    uint32_t insn;
    uint8_t rd, rn, rm, extra;      /* indexes of cpu->r; the rest depends on run */
};

/* The table for a page of RAM. */
struct fast_op *fast_page(const uint8_t *host);
/* Fill in an entry. */
void fast_decode(struct fast_op *op, uint32_t insn);

#endif
