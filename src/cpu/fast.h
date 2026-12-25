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

/*
 * May vector instructions run without a closer look? False is always safe: it means that
 * there may be a trap, or streaming mode.
 */
static inline bool vectors_ready(const struct cpu *cpu)
{
    return (cpu->cpacr >> 20 & 3) == 3 && !((cpu->cptr[2] | cpu->cptr[3]) >> 10 & 1) && !cpu->sm;
}

/*
 * Set op to a handler that uses the host's vector unit, or return false. Only there if
 * G6_HOST_SIMD is defined, and for hosts with AVX2, FMA and AES. general_rd is the
 * index of the destination for instructions that write a general register.
 */
bool fast_decode_simd(struct fast_op *op, uint32_t insn, uint8_t general_rd);

/* The table for a page of RAM. */
struct fast_op *fast_page(const uint8_t *host);
/* Fill in an entry. */
void fast_decode(struct fast_op *op, uint32_t insn);

#endif
