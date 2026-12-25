/*
 * Arm floating point in software: exact results, NaN propagation and
 * cumulative flags, independent of the host FPU.
 */
#ifndef G6_FP_H
#define G6_FP_H

#include <stdbool.h>
#include <stdint.h>

enum fp_format { FP_HALF, FP_SINGLE, FP_DOUBLE, FP_BFLOAT };

enum fp_round { RM_NEAREST, RM_PLUS, RM_MINUS, RM_ZERO, RM_AWAY /* ties away */,
                RM_ODD, RM_ODD_INF /* odd, but overflowing to infinity */ };

/* FPSR cumulative flags. */
enum {
    FPSR_IOC = 1 << 0, FPSR_DZC = 1 << 1, FPSR_OFC = 1 << 2, FPSR_UFC = 1 << 3,
    FPSR_IXC = 1 << 4, FPSR_IDC = 1 << 7, FPSR_QC = 1 << 27,
};

struct fp_state {
    enum fp_round rm;
    bool fz, fz16, dn, ahp;
    uint32_t flags;
};

static inline unsigned fp_width(enum fp_format f)
{
    return f == FP_DOUBLE ? 64 : f == FP_SINGLE ? 32 : 16;
}

uint64_t fp_add(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_sub(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_mul(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_mulx(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_div(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_sqrt(enum fp_format f, uint64_t a, struct fp_state *st);
/* acc + a * b with one rounding. */
uint64_t fp_muladd(enum fp_format f, uint64_t acc, uint64_t a, uint64_t b, struct fp_state *st);
/* Half-precision a and b, single-precision accumulator (FMLAL). */
uint64_t fp_muladd_h(uint64_t acc, uint64_t a, uint64_t b, struct fp_state *st);
/* acc + (a0 * b0 + a1 * b1), rounding the bracket and the sum. Same formats. */
uint64_t fp_dot_h(uint64_t acc, uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1,
                  struct fp_state *st);
uint64_t fp_recps(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_rsqrts(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);

uint64_t fp_max(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_min(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_maxnm(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);
uint64_t fp_minnm(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st);

enum fp_order { FP_LT, FP_EQ, FP_GT, FP_UNORDERED };
enum fp_order fp_compare(enum fp_format f, uint64_t a, uint64_t b, bool signal_qnan,
                         struct fp_state *st);

uint64_t fp_convert(enum fp_format to, enum fp_format from, uint64_t a, struct fp_state *st);
uint64_t fp_to_int(enum fp_format f, uint64_t a, unsigned fbits, unsigned width,
                   bool is_unsigned, enum fp_round rm, struct fp_state *st);
uint64_t fp_from_int(enum fp_format f, uint64_t v, unsigned fbits, unsigned width,
                     bool is_unsigned, struct fp_state *st);
uint64_t fp_round_int(enum fp_format f, uint64_t a, enum fp_round rm, bool exact,
                      struct fp_state *st);
/* FRINT32x / FRINT64x. */
uint64_t fp_round_int_n(enum fp_format f, uint64_t a, enum fp_round rm, unsigned bits,
                        struct fp_state *st);
/* FJCVTZS; *z is set when the conversion was exact. */
uint32_t fp_to_int_js(uint64_t a, bool *z, struct fp_state *st);

uint64_t fp_recpe(enum fp_format f, uint64_t a, struct fp_state *st);
uint64_t fp_rsqrte(enum fp_format f, uint64_t a, struct fp_state *st);
uint64_t fp_recpx(enum fp_format f, uint64_t a, struct fp_state *st);
/* a * 2^n */
uint64_t fp_scale(enum fp_format f, uint64_t a, int64_t n, struct fp_state *st);
/* The exponent as a signed integer of the same width. */
uint64_t fp_logb(enum fp_format f, uint64_t a, struct fp_state *st);
uint32_t fp_urecpe(uint32_t a);
uint32_t fp_ursqrte(uint32_t a);

uint64_t fp_expand_imm(enum fp_format f, unsigned imm8);

#endif
