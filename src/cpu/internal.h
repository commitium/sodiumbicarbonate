/* Helpers shared by the instruction groups. */
#ifndef G6_CPU_INTERNAL_H
#define G6_CPU_INTERNAL_H

#include "cpu/cpu.h"

/* Bits [hi:lo] of an instruction. */
static inline uint32_t bits(uint32_t insn, unsigned hi, unsigned lo)
{
    return (insn >> lo) & (0xffffffffu >> (31 - (hi - lo)));
}

static inline uint32_t bit(uint32_t insn, unsigned n)
{
    return (insn >> n) & 1;
}

static inline int64_t sext(uint64_t value, unsigned width)
{
    return (int64_t)(value << (64 - width)) >> (64 - width);
}

static inline uint64_t ones(unsigned n)
{
    return n >= 64 ? ~0ull : (1ull << n) - 1;
}

static inline uint64_t ror(uint64_t value, unsigned amount, unsigned width)
{
    value &= ones(width);
    amount %= width;
    if (!amount)
        return value;
    return ((value >> amount) | (value << (width - amount))) & ones(width);
}

/* Register 31 reads as zero in most encodings ... */
static inline uint64_t reg_zr(const struct cpu *cpu, unsigned r)
{
    return r == 31 ? 0 : cpu->x[r];
}

/* ... and is the stack pointer in others. */
static inline uint64_t reg_sp(const struct cpu *cpu, unsigned r)
{
    return r == 31 ? cpu->sp : cpu->x[r];
}

/* A 32-bit write (sf == 0) clears the upper half. */
static inline void set_zr(struct cpu *cpu, unsigned r, bool sf, uint64_t value)
{
    if (r != 31)
        cpu->x[r] = sf ? value : (uint32_t)value;
}

static inline void set_sp(struct cpu *cpu, unsigned r, bool sf, uint64_t value)
{
    if (!sf)
        value = (uint32_t)value;
    if (r == 31)
        cpu->sp = value;
    else
        cpu->x[r] = value;
}

/* a + b + carry in 32 or 64 bits, optionally setting NZCV. */
static inline uint64_t add_with_carry(struct cpu *cpu, bool sf, uint64_t a,
                                      uint64_t b, unsigned carry, bool setflags)
{
    unsigned width = sf ? 64 : 32;
    uint64_t mask = ones(width);
    unsigned __int128 wide;
    uint64_t result;

    a &= mask;
    b &= mask;
    wide = (unsigned __int128)a + b + carry;
    result = (uint64_t)wide & mask;
    if (setflags) {
        cpu->n = result >> (width - 1);
        cpu->z = result == 0;
        cpu->c = (wide >> width) & 1;
        cpu->v = ((~(a ^ b) & (a ^ result)) >> (width - 1)) & 1;
    }
    return result;
}

static inline bool cond_holds(const struct cpu *cpu, unsigned cond)
{
    bool r;

    switch (cond >> 1) {
    case 0: r = cpu->z; break;
    case 1: r = cpu->c; break;
    case 2: r = cpu->n; break;
    case 3: r = cpu->v; break;
    case 4: r = cpu->c && !cpu->z; break;
    case 5: r = cpu->n == cpu->v; break;
    case 6: r = cpu->n == cpu->v && !cpu->z; break;
    default: return true;   /* AL and NV both execute */
    }
    return (cond & 1) ? !r : r;
}

/* Instruction groups. Each advances pc itself when it returns STEP_OK. */
enum step_result exec_dp_imm(struct cpu *cpu, uint32_t insn);
enum step_result exec_dp_reg(struct cpu *cpu, uint32_t insn);
enum step_result exec_branch_sys(struct cpu *cpu, uint32_t insn);
enum step_result exec_ldst(struct cpu *cpu, uint32_t insn);

#endif
