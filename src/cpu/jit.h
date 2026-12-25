/*
 * Translation of guest code to x86-64. jit.c explains how it works. On other hosts,
 * and those without AVX2 and BMI2, jit_new() returns NULL and everything is interpreted.
 */
#ifndef G6_JIT_H
#define G6_JIT_H

#include "cpu/cpu.h"

/* What a run of translated code ended with, besides the values of enum step_result. */
enum {
    JIT_AGAIN = 16,         /* look at the interrupt lines, then go on */
    JIT_STEP,               /* the next instruction is one to interpret */
    JIT_BUDGET,             /* the next block has more instructions than may still run */
};

struct jit;
struct jit_page;

struct jit *jit_new(void);
void jit_free(struct jit *j);
/* A core that will run this code. Any number of threads may, after this. */
void jit_add(struct jit *j, struct cpu *cpu);
/* The translations of a page of RAM. NULL if there is no room, until jit_run() makes some. */
struct jit_page *jit_page(struct jit *j, const uint8_t *host);
/*
 * Run translated code from the PC, up to cpu->jit_left instructions, of which there is
 * the number left afterwards. An exception is only reported, with the PC at the instruction.
 */
unsigned jit_run(struct cpu *cpu);

#endif
