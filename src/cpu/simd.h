/* SIMD and floating-point instruction groups, called from cpu.c. */
#ifndef G6_SIMD_H
#define G6_SIMD_H

#include "cpu/cpu.h"

enum step_result exec_simd(struct cpu *cpu, uint32_t insn);
enum step_result exec_fp_scalar(struct cpu *cpu, uint32_t insn);
enum step_result exec_crypto(struct cpu *cpu, uint32_t insn);

#endif
