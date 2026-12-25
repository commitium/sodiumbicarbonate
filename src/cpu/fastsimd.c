/*
 * Quick handlers for common vector and floating-point instructions, with the host's own
 * vector unit. This file is compiled for AVX2, FMA and AES, and only used on hosts with them.
 *
 * Floating point: the host's result is what Arm specifies if rounding is to nearest, no
 * operand is a NaN or denormal, and the result is neither tiny nor a NaN. The host's
 * flags and a look at the result tell; everything else goes to the software in fp.c.
 */
#include <immintrin.h>

#include "cpu/fast.h"
#include "cpu/internal.h"
#include "cpu/simd.h"

typedef __m128i V;

_Static_assert(MAX_VL == 64, "out() writes whole registers");

#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define SLOW return cpu_decode_exec(cpu, op->insn)
#define FF(x) ((V)(x))                  /* between the types of vectors */
#define PS(x) ((__m128)(x))
#define PD(x) ((__m128d)(x))

static inline V in(const struct cpu *cpu, unsigned r, bool q)
{
    return q ? _mm_loadu_si128((const V *)(const void *)&cpu->vr[r]) : _mm_loadl_epi64((const V *)(const void *)&cpu->vr[r]);
}

/* The rest of the register, which only SVE has, becomes zero. */
static inline void out(struct cpu *cpu, unsigned r, V v)
{
    __m256i *to = (__m256i *)(void *)&cpu->vr[r];

    _mm256_storeu_si256(to, _mm256_zextsi128_si256(v));
    _mm256_storeu_si256(to + 1, _mm256_setzero_si256());
}

static inline V low(V v) { return _mm_move_epi64(v); }
static inline V high(V v) { return _mm_srli_si128(v, 8); }

static inline enum step_result next(struct cpu *cpu)
{
    cpu->pc += 4;
    return STEP_OK;
}

/* A handler for 128 bits, and one for 64. Q says which it is. */
#define ONE_VEC(name, q, body) \
    static enum step_result name(struct cpu *cpu, const struct fast_op *op) \
    { \
        enum { Q = q }; \
        if (UNLIKELY(!vectors_ready(cpu))) \
            SLOW; \
        V n = in(cpu, op->rn, Q), m = in(cpu, op->rm, Q), d = in(cpu, op->rd, Q), r; \
        (void)n; (void)m; (void)d; \
        body \
        out(cpu, op->rd, Q ? r : low(r)); \
        return next(cpu); \
    }
#define VEC_BODY(name, body) ONE_VEC(name##_q, 1, body) ONE_VEC(name##_d, 0, body)
#define VEC(name, value) VEC_BODY(name, r = (value);)
#define FULL(name, value) ONE_VEC(name##_q, 1, r = (value);)
#define PAIR(name) { name##_d, name##_q }
typedef fast_fn *const fn2[2];

/* ---- Integers ---- */

#define ALL_ONES _mm_set1_epi32(-1)
#define SIGNS(es) (es == 0 ? _mm_set1_epi8(-128) : es == 1 ? _mm_set1_epi16(-32768) : \
                   es == 2 ? _mm_set1_epi32(INT32_MIN) : _mm_set1_epi64x(INT64_MIN))
#define NOT(x) _mm_xor_si128(x, ALL_ONES)
/* a > b, and unsigned. */
#define GT(bits, a, b) _mm_cmpgt_epi##bits(a, b)
#define HI(bits, es, a, b) _mm_cmpgt_epi##bits(_mm_xor_si128(a, SIGNS(es)), _mm_xor_si128(b, SIGNS(es)))

#define EACH_SIZE(bits, es) \
    VEC(add##es, _mm_add_epi##bits(n, m)) \
    VEC(sub##es, _mm_sub_epi##bits(n, m)) \
    VEC(cmeq##es, _mm_cmpeq_epi##bits(n, m)) \
    VEC(cmtst##es, NOT(_mm_cmpeq_epi##bits(_mm_and_si128(n, m), _mm_setzero_si128()))) \
    VEC(cmgt##es, GT(bits, n, m)) \
    VEC(cmge##es, NOT(GT(bits, m, n))) \
    VEC(cmhi##es, HI(bits, es, n, m)) \
    VEC(cmhs##es, NOT(HI(bits, es, m, n))) \
    VEC(cmgt0##es, GT(bits, n, _mm_setzero_si128())) \
    VEC(cmge0##es, NOT(GT(bits, _mm_setzero_si128(), n))) \
    VEC(cmeq0##es, _mm_cmpeq_epi##bits(n, _mm_setzero_si128())) \
    VEC(cmle0##es, NOT(GT(bits, n, _mm_setzero_si128()))) \
    VEC(cmlt0##es, GT(bits, _mm_setzero_si128(), n)) \
    VEC(neg##es, _mm_sub_epi##bits(_mm_setzero_si128(), n)) \
    VEC(shl##es, SHL##es(n, _mm_cvtsi32_si128(op->extra))) \
    VEC(ushr##es, USHR##es(n, op->extra)) \
    VEC(sshr##es, SSHR##es(n, op->extra)) \
    VEC(usra##es, _mm_add_epi##bits(d, USHR##es(n, op->extra))) \
    VEC(ssra##es, _mm_add_epi##bits(d, SSHR##es(n, op->extra)))

#define SHL0(v, c) _mm_and_si128(_mm_sll_epi16(v, c), _mm_set1_epi8((char)(0xff << op->extra)))
#define SHL1 _mm_sll_epi16
#define SHL2 _mm_sll_epi32
#define SHL3 _mm_sll_epi64
#define USHR0(v, by) _mm_and_si128(_mm_srl_epi16(v, _mm_cvtsi32_si128(by)), _mm_set1_epi8((char)(0xff >> (by))))
#define USHR1(v, by) _mm_srl_epi16(v, _mm_cvtsi32_si128(by))
#define USHR2(v, by) _mm_srl_epi32(v, _mm_cvtsi32_si128(by))
#define USHR3(v, by) _mm_srl_epi64(v, _mm_cvtsi32_si128(by))
#define SSHR0(v, by) sshr_8(v, by)
#define SSHR1(v, by) _mm_sra_epi16(v, _mm_cvtsi32_si128(by))
#define SSHR2(v, by) _mm_sra_epi32(v, _mm_cvtsi32_si128(by))
#define SSHR3(v, by) sshr_64(v, by)

/* The host lacks these: shift, then extend the sign from where it is now. */
static inline V sshr_8(V v, unsigned by)
{
    by = by > 7 ? 7 : by;
    V sign = _mm_set1_epi8((char)(0x80 >> by));
    return _mm_sub_epi8(_mm_xor_si128(USHR0(v, (int)by), sign), sign);
}

static inline V sshr_64(V v, unsigned by)
{
    by = by > 63 ? 63 : by;
    V sign = _mm_set1_epi64x((long long)(1ull << (63 - by)));
    return _mm_sub_epi64(_mm_xor_si128(USHR3(v, (int)by), sign), sign);
}

EACH_SIZE(8, 0)
EACH_SIZE(16, 1)
EACH_SIZE(32, 2)
EACH_SIZE(64, 3)
#define SIZES(name) { PAIR(name##0), PAIR(name##1), PAIR(name##2), PAIR(name##3) }

#define THREE_SIZES(bits, es) \
    VEC(smax##es, _mm_max_epi##bits(n, m)) VEC(smin##es, _mm_min_epi##bits(n, m)) \
    VEC(umax##es, _mm_max_epu##bits(n, m)) VEC(umin##es, _mm_min_epu##bits(n, m)) \
    VEC(abs##es, _mm_abs_epi##bits(n))
THREE_SIZES(8, 0)
THREE_SIZES(16, 1)
THREE_SIZES(32, 2)
#define SIZES3(name) { PAIR(name##0), PAIR(name##1), PAIR(name##2) }

VEC(mul1, _mm_mullo_epi16(n, m))
VEC(mul2, _mm_mullo_epi32(n, m))
VEC(mla1, _mm_add_epi16(d, _mm_mullo_epi16(n, m)))
VEC(mla2, _mm_add_epi32(d, _mm_mullo_epi32(n, m)))
VEC(mls1, _mm_sub_epi16(d, _mm_mullo_epi16(n, m)))
VEC(mls2, _mm_sub_epi32(d, _mm_mullo_epi32(n, m)))

/* Did saturating change anything? */
static inline void saturated(struct cpu *cpu, V a, V b)
{
    V x = _mm_xor_si128(a, b);

    if (!_mm_testz_si128(x, x))
        cpu->fp.flags |= FPSR_QC;
}
#define SATURATING(name, bits, op, sign) \
    VEC_BODY(name, r = _mm_##op##s_ep##sign##bits(n, m); saturated(cpu, r, _mm_##op##_epi##bits(n, m));)
SATURATING(sqadd0, 8, add, i)
SATURATING(sqadd1, 16, add, i)
SATURATING(uqadd0, 8, add, u)
SATURATING(uqadd1, 16, add, u)
SATURATING(sqsub0, 8, sub, i)
SATURATING(sqsub1, 16, sub, i)
SATURATING(uqsub0, 8, sub, u)
SATURATING(uqsub1, 16, sub, u)

VEC(and, _mm_and_si128(n, m))
VEC(bic, _mm_andnot_si128(m, n))
VEC(orr, _mm_or_si128(n, m))
VEC(orn, _mm_or_si128(n, NOT(m)))
VEC(eor, _mm_xor_si128(n, m))
VEC(bsl, _mm_xor_si128(m, _mm_and_si128(_mm_xor_si128(m, n), d)))
VEC(bit, _mm_xor_si128(d, _mm_and_si128(_mm_xor_si128(d, n), m)))
VEC(bif, _mm_xor_si128(d, _mm_andnot_si128(m, _mm_xor_si128(d, n))))
VEC(not, NOT(n))
VEC(set_vec, _mm_set1_epi64x((long long)op->imm))

/* ---- Widening and narrowing ---- */

/* These read the lower or the upper half, and always write 128 bits. */
#define HALF(v) (Q ? high(v) : (v))
#define LONG(name, q, value) \
    static enum step_result name(struct cpu *cpu, const struct fast_op *op) \
    { \
        enum { Q = q }; \
        if (UNLIKELY(!vectors_ready(cpu))) \
            SLOW; \
        V n = in(cpu, op->rn, true), m = in(cpu, op->rm, true), d = in(cpu, op->rd, true); \
        (void)m; (void)d; \
        out(cpu, op->rd, value); \
        return next(cpu); \
    }
#define LONGS(s, es, from, to, mul) \
    LONG2(s##addl##es, _mm_add_epi##to(_mm_cvtep##from##_epi##to(HALF(n)), _mm_cvtep##from##_epi##to(HALF(m)))) \
    LONG2(s##addw##es, _mm_add_epi##to(n, _mm_cvtep##from##_epi##to(HALF(m)))) \
    LONG2(s##subl##es, _mm_sub_epi##to(_mm_cvtep##from##_epi##to(HALF(n)), _mm_cvtep##from##_epi##to(HALF(m)))) \
    LONG2(s##subw##es, _mm_sub_epi##to(n, _mm_cvtep##from##_epi##to(HALF(m)))) \
    LONG2(s##mull##es, mul(_mm_cvtep##from##_epi##to(HALF(n)), _mm_cvtep##from##_epi##to(HALF(m)))) \
    LONG2(s##mlal##es, _mm_add_epi##to(d, mul(_mm_cvtep##from##_epi##to(HALF(n)), _mm_cvtep##from##_epi##to(HALF(m))))) \
    LONG2(s##mlsl##es, _mm_sub_epi##to(d, mul(_mm_cvtep##from##_epi##to(HALF(n)), _mm_cvtep##from##_epi##to(HALF(m))))) \
    LONG2(s##shll##es, _mm_sll_epi##to(_mm_cvtep##from##_epi##to(HALF(n)), _mm_cvtsi32_si128(op->extra)))
#define LONG2(name, value) LONG(name##_d, 0, value) LONG(name##_q, 1, value)
LONGS(s, 0, i8, 16, _mm_mullo_epi16)
LONGS(u, 0, u8, 16, _mm_mullo_epi16)
LONGS(s, 1, i16, 32, _mm_mullo_epi32)
LONGS(u, 1, u16, 32, _mm_mullo_epi32)
LONGS(s, 2, i32, 64, _mm_mul_epi32)
LONGS(u, 2, u32, 64, _mm_mul_epu32)

/* The lower half of each element, together in the lower half of the result. */
#define XTN0(v) _mm_shuffle_epi8(v, _mm_set_epi64x(-1, 0x0e0c0a0806040200))
#define XTN1(v) _mm_shuffle_epi8(v, _mm_set_epi64x(-1, 0x0d0c090805040100))
#define XTN2(v) low(_mm_shuffle_epi32(v, 0x08))
#define NARROW(v) (Q ? _mm_unpacklo_epi64(d, v) : (v))
LONG2(xtn0, NARROW(XTN0(n)))
LONG2(xtn1, NARROW(XTN1(n)))
LONG2(xtn2, NARROW(XTN2(n)))
LONG2(shrn0, NARROW(XTN0(USHR1(n, op->extra))))
LONG2(shrn1, NARROW(XTN1(USHR2(n, op->extra))))
LONG2(shrn2, NARROW(XTN2(USHR3(n, op->extra))))
LONG2(rshrn0, NARROW(XTN0(USHR1(_mm_add_epi16(n, _mm_set1_epi16((short)op->imm)), op->extra))))
LONG2(rshrn1, NARROW(XTN1(USHR2(_mm_add_epi32(n, _mm_set1_epi32((int)op->imm)), op->extra))))
LONG2(rshrn2, NARROW(XTN2(USHR3(_mm_add_epi64(n, _mm_set1_epi64x((long long)op->imm)), op->extra))))

/* Saturate, check by widening again, and return the narrow half. */
#define SATURATED(name, pack, widen) \
    static inline V name(struct cpu *cpu, V n) \
    { \
        V r = pack(n, _mm_setzero_si128()); \
        saturated(cpu, widen(r), n); \
        return r; \
    }
SATURATED(narrow_s8, _mm_packs_epi16, _mm_cvtepi8_epi16)
SATURATED(narrow_s16, _mm_packs_epi32, _mm_cvtepi16_epi32)
SATURATED(narrow_su8, _mm_packus_epi16, _mm_cvtepu8_epi16)
SATURATED(narrow_su16, _mm_packus_epi32, _mm_cvtepu16_epi32)
static inline V narrow_u8(struct cpu *cpu, V n)
{
    V r = _mm_min_epu16(n, _mm_set1_epi16(0xff));

    saturated(cpu, r, n);
    return XTN0(r);
}
static inline V narrow_u16(struct cpu *cpu, V n)
{
    V r = _mm_min_epu32(n, _mm_set1_epi32(0xffff));

    saturated(cpu, r, n);
    return XTN1(r);
}
LONG2(sqxtn0, NARROW(narrow_s8(cpu, n)))
LONG2(sqxtn1, NARROW(narrow_s16(cpu, n)))
LONG2(sqxtun0, NARROW(narrow_su8(cpu, n)))
LONG2(sqxtun1, NARROW(narrow_su16(cpu, n)))
LONG2(uqxtn0, NARROW(narrow_u8(cpu, n)))
LONG2(uqxtn1, NARROW(narrow_u16(cpu, n)))

/* ---- Moving elements ---- */

/* Interleaving 64-bit registers gives all of the result in one go. */
#define ZIP(bits, es) \
    VEC(zip1##es, _mm_unpacklo_epi##bits(n, m)) \
    VEC(zip2##es, Q ? _mm_unpackhi_epi##bits(n, m) : high(_mm_unpacklo_epi##bits(n, m)))
ZIP(8, 0)
ZIP(16, 1)
ZIP(32, 2)
ZIP(64, 3)
/* First all of n, then m. */
#define JOIN(a, b) (Q ? _mm_unpacklo_epi64(a, b) : _mm_unpacklo_epi32(a, b))
VEC(uzp10, JOIN(XTN0(n), XTN0(m)))
VEC(uzp11, JOIN(XTN1(n), XTN1(m)))
VEC(uzp12, Q ? FF(_mm_shuffle_ps(PS(n), PS(m), 0x88)) : _mm_unpacklo_epi32(n, m))
VEC(uzp13, _mm_unpacklo_epi64(n, m))
VEC(uzp20, JOIN(XTN0(_mm_srli_epi16(n, 8)), XTN0(_mm_srli_epi16(m, 8))))
VEC(uzp21, JOIN(XTN1(_mm_srli_epi32(n, 16)), XTN1(_mm_srli_epi32(m, 16))))
VEC(uzp22, Q ? FF(_mm_shuffle_ps(PS(n), PS(m), 0xdd)) : high(_mm_unpacklo_epi32(n, m)))
VEC(uzp23, _mm_unpackhi_epi64(n, m))
VEC(trn10, _mm_blendv_epi8(n, _mm_slli_epi16(m, 8), _mm_set1_epi16(-256)))
VEC(trn11, _mm_blend_epi16(n, _mm_slli_epi32(m, 16), 0xaa))
VEC(trn12, _mm_blend_epi16(n, _mm_slli_epi64(m, 32), 0xcc))
VEC(trn20, _mm_blendv_epi8(_mm_srli_epi16(n, 8), m, _mm_set1_epi16(-256)))
VEC(trn21, _mm_blend_epi16(_mm_srli_epi32(n, 16), m, 0xaa))
VEC(trn22, _mm_blend_epi16(_mm_srli_epi64(n, 32), m, 0xcc))

/* A shuffle with the bytes from by to by + 15 takes these from a register, others are 0. */
static const uint8_t window[48] = {
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
};
static inline V part(V v, const uint8_t *at)
{
    return _mm_shuffle_epi8(v, _mm_loadu_si128((const V *)(const void *)at));
}
VEC(ext, _mm_or_si128(part(Q ? n : _mm_unpacklo_epi64(n, m), window + 16 + op->extra),
                      Q ? part(m, window + op->extra) : _mm_setzero_si128()))
VEC(tbl1, _mm_shuffle_epi8(in(cpu, op->rn, true), _mm_adds_epu8(m, _mm_set1_epi8(0x70))))
VEC(tbl2, _mm_or_si128(_mm_shuffle_epi8(in(cpu, op->rn, true), _mm_adds_epu8(m, _mm_set1_epi8(0x70))),
                       _mm_shuffle_epi8(in(cpu, (op->rn + 1) % 32, true),
                                        _mm_adds_epu8(_mm_sub_epi8(m, _mm_set1_epi8(16)), _mm_set1_epi8(0x70)))))

VEC(dup_b, _mm_set1_epi8((char)cpu->vr[op->rn].b[op->extra]))
VEC(dup_h, _mm_set1_epi16((short)cpu->vr[op->rn].h[op->extra]))
VEC(dup_s, _mm_set1_epi32((int)cpu->vr[op->rn].s[op->extra]))
VEC(dup_x, _mm_set1_epi64x((long long)cpu->vr[op->rn].d[op->extra]))
/* From general registers. */
VEC(dupr_b, _mm_set1_epi8((char)cpu->r[op->rn]))
VEC(dupr_h, _mm_set1_epi16((short)cpu->r[op->rn]))
VEC(dupr_s, _mm_set1_epi32((int)cpu->r[op->rn]))
VEC(dupr_x, _mm_set1_epi64x((long long)cpu->r[op->rn]))

/* Replace bytes from imm to imm + 1, 2, 4 or 8. */
static const uint8_t runs[4][48] = {
    { [16] = 255 }, { [16] = 255, 255 }, { [16] = 255, 255, 255, 255 },
    { [16] = 255, 255, 255, 255, 255, 255, 255, 255 },
};
#define INSERT(es, v) _mm_blendv_epi8(d, v, _mm_loadu_si128((const V *)(const void *)(runs[es] + 16 - op->imm)))
FULL(ins_b, INSERT(0, _mm_set1_epi8((char)cpu->vr[op->rn].b[op->extra])))
FULL(ins_h, INSERT(1, _mm_set1_epi16((short)cpu->vr[op->rn].h[op->extra])))
FULL(ins_s, INSERT(2, _mm_set1_epi32((int)cpu->vr[op->rn].s[op->extra])))
FULL(ins_x, INSERT(3, _mm_set1_epi64x((long long)cpu->vr[op->rn].d[op->extra])))
FULL(insr_b, INSERT(0, _mm_set1_epi8((char)cpu->r[op->rn])))
FULL(insr_h, INSERT(1, _mm_set1_epi16((short)cpu->r[op->rn])))
FULL(insr_s, INSERT(2, _mm_set1_epi32((int)cpu->r[op->rn])))
FULL(insr_x, INSERT(3, _mm_set1_epi64x((long long)cpu->r[op->rn])))

/* To general registers. */
#define SCALAR(name, body) \
    static enum step_result name(struct cpu *cpu, const struct fast_op *op) \
    { \
        if (UNLIKELY(!vectors_ready(cpu))) \
            SLOW; \
        body \
        return next(cpu); \
    }
SCALAR(umov_b, cpu->r[op->rd] = cpu->vr[op->rn].b[op->extra];)
SCALAR(umov_h, cpu->r[op->rd] = cpu->vr[op->rn].h[op->extra];)
SCALAR(umov_s, cpu->r[op->rd] = cpu->vr[op->rn].s[op->extra];)
SCALAR(umov_x, cpu->r[op->rd] = cpu->vr[op->rn].d[op->extra];)
/* To the lowest element, the others become zero. */
SCALAR(fmov_to_s, out(cpu, op->rd, _mm_cvtsi32_si128((int)cpu->r[op->rn]));)
SCALAR(fmov_to_d, out(cpu, op->rd, _mm_cvtsi64_si128((long long)cpu->r[op->rn]));)
SCALAR(fmov_s, out(cpu, op->rd, _mm_cvtsi32_si128((int)cpu->vr[op->rn].s[0]));)
SCALAR(fmov_d, out(cpu, op->rd, in(cpu, op->rn, false));)

/* The largest or smallest byte. */
VEC_BODY(umaxv, r = _mm_max_epu8(n, _mm_srli_si128(n, Q ? 8 : 0)); r = _mm_max_epu8(r, _mm_srli_epi64(r, 32));
         r = _mm_max_epu8(r, _mm_srli_epi32(r, 16)); r = _mm_max_epu8(r, _mm_srli_epi16(r, 8));
         r = _mm_and_si128(r, _mm_cvtsi32_si128(0xff));)
VEC_BODY(uminv, r = _mm_min_epu8(n, _mm_srli_si128(n, Q ? 8 : 0)); r = _mm_min_epu8(r, _mm_srli_epi64(r, 32));
         r = _mm_min_epu8(r, _mm_srli_epi32(r, 16)); r = _mm_min_epu8(r, _mm_srli_epi16(r, 8));
         r = _mm_and_si128(r, _mm_cvtsi32_si128(0xff));)

/* ---- AES ---- */

FULL(aese, _mm_aesenclast_si128(_mm_xor_si128(d, n), _mm_setzero_si128()))
FULL(aesd, _mm_aesdeclast_si128(_mm_xor_si128(d, n), _mm_setzero_si128()))
FULL(aesmc, _mm_aesenc_si128(_mm_aesdeclast_si128(n, _mm_setzero_si128()), _mm_setzero_si128()))
FULL(aesimc, _mm_aesimc_si128(n))

/* ---- Floating point ---- */

#define CSR_CLEAR 0x1f80                /* round to nearest, no exceptions */
enum { CSR_INEXACT = 0x20, CSR_OTHERS = 0x1f };

/* The compiler does not know that arithmetic changes the flags. */
#define KEEP(v) __asm__ volatile("" : "+x"(v))

/* The inexact flag stays set once it is, and then need not be looked at. */
static inline bool fp_start(const struct cpu *cpu)
{
    if (!(cpu->fp.flags & FPSR_IXC))
        _mm_setcsr(CSR_CLEAR);
    return cpu->fp.rm == RM_NEAREST;
}

static inline bool fp_fine(struct cpu *cpu)
{
    unsigned flags = _mm_getcsr();

    if (UNLIKELY(flags & CSR_OTHERS)) {
        _mm_setcsr(CSR_CLEAR);
        return false;
    }
    if (flags & CSR_INEXACT)
        cpu->fp.flags |= FPSR_IXC;
    return true;
}

/* Is something a NaN, denormal or the smallest normal number (which may be rounded up)? */
static inline bool odd_ps(V v)
{
    V a = _mm_and_si128(v, _mm_set1_epi32(INT32_MAX)), b = _mm_sub_epi32(a, _mm_set1_epi32(1));
    V tiny = _mm_cmpeq_epi32(_mm_min_epu32(b, _mm_set1_epi32(0x007fffff)), b);
    V bad = _mm_or_si128(tiny, _mm_cmpgt_epi32(a, _mm_set1_epi32(0x7f800000)));

    return !_mm_testz_si128(bad, bad);
}

static inline bool odd_pd(V v)
{
    V a = _mm_and_si128(v, _mm_set1_epi64x(INT64_MAX));
    V tiny = _mm_and_si128(_mm_cmpgt_epi64(a, _mm_setzero_si128()),
                           _mm_cmpgt_epi64(_mm_set1_epi64x(0x0010000000000001), a));
    V bad = _mm_or_si128(tiny, _mm_cmpgt_epi64(a, _mm_set1_epi64x(0x7ff0000000000000)));

    return !_mm_testz_si128(bad, bad);
}

/* The flags are only changed when all is known to be fine. */
#define FP_BODY(before, value, after) \
    if (UNLIKELY(!fp_start(cpu) || (before))) \
        SLOW; \
    KEEP(n); KEEP(m); KEEP(d); \
    r = FF(value); \
    KEEP(r); \
    if (UNLIKELY((after) || !fp_fine(cpu))) \
        SLOW;

#define FP_VEC(name, before, value, after) VEC_BODY(name, FP_BODY(before, value, after))
#define ARITHMETIC(name, op3) \
    FP_VEC(name##_4s, false, _mm_##op3##_ps(PS(n), PS(m)), odd_ps(r)) \
    ONE_VEC(name##_2d, 1, FP_BODY(false, _mm_##op3##_pd(PD(n), PD(m)), odd_pd(r))) \
    ONE_VEC(name##_s, 0, FP_BODY(false, _mm_move_ss(PS(_mm_setzero_si128()), _mm_##op3##_ss(PS(n), PS(m))), odd_ps(r))) \
    ONE_VEC(name##_d, 0, FP_BODY(false, _mm_##op3##_sd(PD(n), PD(m)), odd_pd(low(r))))
ARITHMETIC(fadd, add)
ARITHMETIC(fsub, sub)
ARITHMETIC(fmul, mul)
#define DIVIDE(a, b) _mm_div_ps(a, Q ? (b) : _mm_movelh_ps(b, _mm_set1_ps(1)))   /* rather than 0 / 0 */
FP_VEC(fdiv_4s, false, DIVIDE(PS(n), PS(m)), odd_ps(Q ? r : low(r)))
ONE_VEC(fdiv_2d, 1, FP_BODY(false, _mm_div_pd(PD(n), PD(m)), odd_pd(r)))
ONE_VEC(fdiv_s, 0, FP_BODY(false, _mm_move_ss(PS(_mm_setzero_si128()), _mm_div_ss(PS(n), PS(m))), odd_ps(r)))
ONE_VEC(fdiv_d, 0, FP_BODY(false, _mm_div_sd(PD(n), PD(m)), odd_pd(low(r))))

FP_VEC(fmla_4s, false, _mm_fmadd_ps(PS(n), PS(m), PS(d)), odd_ps(r))
FP_VEC(fmls_4s, false, _mm_fnmadd_ps(PS(n), PS(m), PS(d)), odd_ps(r))
ONE_VEC(fmla_2d, 1, FP_BODY(false, _mm_fmadd_pd(PD(n), PD(m), PD(d)), odd_pd(r)))
ONE_VEC(fmls_2d, 1, FP_BODY(false, _mm_fnmadd_pd(PD(n), PD(m), PD(d)), odd_pd(r)))
/* By an element, which m becomes. */
#define ELEMENT_S m = _mm_set1_epi32((int)cpu->vr[op->rm].s[op->extra]);
#define ELEMENT_D m = _mm_set1_epi64x((long long)cpu->vr[op->rm].d[op->extra]);
VEC_BODY(fmul_es, ELEMENT_S FP_BODY(false, _mm_mul_ps(PS(n), PS(m)), odd_ps(r)))
VEC_BODY(fmla_es, ELEMENT_S FP_BODY(false, _mm_fmadd_ps(PS(n), PS(m), PS(d)), odd_ps(r)))
VEC_BODY(fmls_es, ELEMENT_S FP_BODY(false, _mm_fnmadd_ps(PS(n), PS(m), PS(d)), odd_ps(r)))
ONE_VEC(fmul_ed, 1, ELEMENT_D FP_BODY(false, _mm_mul_pd(PD(n), PD(m)), odd_pd(r)))
ONE_VEC(fmla_ed, 1, ELEMENT_D FP_BODY(false, _mm_fmadd_pd(PD(n), PD(m), PD(d)), odd_pd(r)))
ONE_VEC(fmls_ed, 1, ELEMENT_D FP_BODY(false, _mm_fnmadd_pd(PD(n), PD(m), PD(d)), odd_pd(r)))

/* The scalar ones have the register to add in extra. */
#define MULADD(name, op3) \
    ONE_VEC(name##_s, 0, d = in(cpu, op->extra, false); \
            FP_BODY(false, _mm_move_ss(PS(_mm_setzero_si128()), _mm_##op3##_ss(PS(n), PS(m), PS(d))), odd_ps(r))) \
    ONE_VEC(name##_d, 0, d = in(cpu, op->extra, false); \
            FP_BODY(false, _mm_##op3##_sd(PD(n), PD(m), PD(d)), odd_pd(low(r))))
MULADD(fmadd, fmadd)
MULADD(fmsub, fnmadd)
MULADD(fnmadd, fnmsub)
MULADD(fnmsub, fmsub)

FP_VEC(fsqrt_4s, false, _mm_sqrt_ps(PS(n)), odd_ps(r))
ONE_VEC(fsqrt_2d, 1, FP_BODY(false, _mm_sqrt_pd(PD(n)), odd_pd(r)))
ONE_VEC(fsqrt_s, 0, FP_BODY(false, _mm_move_ss(PS(_mm_setzero_si128()), _mm_sqrt_ss(PS(n))), odd_ps(r)))
ONE_VEC(fsqrt_d, 0, FP_BODY(false, _mm_sqrt_sd(PD(n), PD(n)), odd_pd(low(r))))

/*
 * Without NaNs, for which the host raises a flag, there is one kind of these. Of equal
 * operands the host returns the second, but +0 is greater than -0.
 */
#define EXTREME(op2, both) _mm_blendv_ps(_mm_##op2##_ps(PS(n), PS(m)), PS(_mm_##both##_si128(n, m)), \
                                         _mm_cmpeq_ps(PS(n), PS(m)))
FP_VEC(fmax_4s, false, EXTREME(max, and), false)
FP_VEC(fmin_4s, false, EXTREME(min, or), false)

FP_VEC(fcmeq_4s, false, _mm_cmpeq_ps(PS(n), PS(m)), false)
FP_VEC(fcmge_4s, false, _mm_cmpge_ps(PS(n), PS(m)), false)
FP_VEC(fcmgt_4s, false, _mm_cmpgt_ps(PS(n), PS(m)), false)

#define ABS_S _mm_set1_epi32(INT32_MAX)
#define ABS_D _mm_set1_epi64x(INT64_MAX)
VEC(fabs_4s, _mm_and_si128(n, ABS_S))
VEC(fabs_2d, _mm_and_si128(n, ABS_D))
VEC(fneg_4s, _mm_xor_si128(n, SIGNS(2)))
VEC(fneg_2d, _mm_xor_si128(n, SIGNS(3)))

/* Conversions. For denormal numbers the host raises no flag, so look for these first. */
FP_VEC(scvtf_4s, false, _mm_cvtepi32_ps(n), false)
FP_VEC(fcvtzs_4s, odd_ps(n), _mm_cvttps_epi32(PS(n)), false)
/* With imm = 2^n or 2^-n as a float. */
#define SCALE _mm_castsi128_ps(_mm_set1_epi32((int)op->imm))
FP_VEC(scvtf_fixed, false, _mm_mul_ps(_mm_cvtepi32_ps(n), SCALE), false)
FP_VEC(fcvtzs_fixed, odd_ps(n), _mm_cvttps_epi32(_mm_mul_ps(PS(n), SCALE)), false)

#define ROUND(name, how) \
    FP_VEC(name##_4s, odd_ps(n), _mm_round_ps(PS(n), how | _MM_FROUND_NO_EXC), false) \
    ONE_VEC(name##_2d, 1, FP_BODY(odd_pd(n), _mm_round_pd(PD(n), how | _MM_FROUND_NO_EXC), false))
ROUND(frintn, _MM_FROUND_TO_NEAREST_INT)        /* also FRINTI */
ROUND(frintm, _MM_FROUND_TO_NEG_INF)
ROUND(frintp, _MM_FROUND_TO_POS_INF)
ROUND(frintz, _MM_FROUND_TO_ZERO)

ONE_VEC(fcvt_sd, 0, FP_BODY(false, _mm_cvtss_sd(PD(_mm_setzero_si128()), PS(n)), odd_pd(r)))
ONE_VEC(fcvt_ds, 0, FP_BODY(false, _mm_cvtsd_ss(PS(_mm_setzero_si128()), PD(n)), odd_ps(r)))

/* Between general registers and the lowest element. */
#define FROM_INT(name, to, value) \
    SCALAR(name, V r; if (!fp_start(cpu)) SLOW; \
           r = FF(value); KEEP(r); if (UNLIKELY(!fp_fine(cpu))) SLOW; out(cpu, op->rd, r);)
#define ZERO_S PS(_mm_setzero_si128())
#define ZERO_D PD(_mm_setzero_si128())
FROM_INT(scvtf_ws, s, _mm_cvtsi32_ss(ZERO_S, (int)cpu->r[op->rn]))
FROM_INT(scvtf_xs, s, _mm_cvtsi64_ss(ZERO_S, (long long)cpu->r[op->rn]))
FROM_INT(scvtf_wd, d, _mm_cvtsi32_sd(ZERO_D, (int)cpu->r[op->rn]))
FROM_INT(scvtf_xd, d, _mm_cvtsi64_sd(ZERO_D, (long long)cpu->r[op->rn]))
FROM_INT(ucvtf_ws, s, _mm_cvtsi64_ss(ZERO_S, (long long)(uint32_t)cpu->r[op->rn]))
FROM_INT(ucvtf_wd, d, _mm_cvtsi64_sd(ZERO_D, (long long)(uint32_t)cpu->r[op->rn]))

#define TO_INT(name, odd, value) \
    SCALAR(name, V n = in(cpu, op->rn, false); uint64_t r; if (!fp_start(cpu)) SLOW; \
           KEEP(n); if (UNLIKELY(odd)) SLOW; \
           r = (uint64_t)(value); __asm__ volatile("" : "+r"(r)); \
           if (UNLIKELY(!fp_fine(cpu))) SLOW; cpu->r[op->rd] = r;)
#define LOWEST_S(v) _mm_move_epi64(_mm_cvtsi32_si128(_mm_cvtsi128_si32(v)))
TO_INT(fcvtzs_sw, odd_ps(LOWEST_S(n)), (uint32_t)_mm_cvttss_si32(PS(n)))
TO_INT(fcvtzs_sx, odd_ps(LOWEST_S(n)), _mm_cvttss_si64(PS(n)))
TO_INT(fcvtzs_dw, odd_pd(n), (uint32_t)_mm_cvttsd_si32(PD(n)))
TO_INT(fcvtzs_dx, odd_pd(n), _mm_cvttsd_si64(PD(n)))

/* If either is a NaN, leave it to the software. */
#define COMPARE(name, type, second) \
    SCALAR(name, V n = in(cpu, op->rn, false); V m = second; bool lt; bool eq; \
           fp_start(cpu); KEEP(n); KEEP(m); \
           lt = _mm_comilt_##type(CAST_##type(n), CAST_##type(m)); \
           eq = _mm_comieq_##type(CAST_##type(n), CAST_##type(m)); \
           __asm__ volatile("" : "+q"(lt), "+q"(eq)); \
           if (UNLIKELY(!fp_fine(cpu))) SLOW; \
           cpu->n = lt; cpu->z = eq; cpu->c = !lt; cpu->v = false;)
#define CAST_ss PS
#define CAST_sd PD
COMPARE(fcmp_s, ss, in(cpu, op->rm, false))
COMPARE(fcmp_d, sd, in(cpu, op->rm, false))
COMPARE(fcmp0_s, ss, _mm_setzero_si128())
COMPARE(fcmp0_d, sd, _mm_setzero_si128())

SCALAR(fabs_s, out(cpu, op->rd, _mm_cvtsi32_si128((int)(cpu->vr[op->rn].s[0] & INT32_MAX)));)
SCALAR(fneg_s, out(cpu, op->rd, _mm_cvtsi32_si128((int)(cpu->vr[op->rn].s[0] ^ 1u << 31)));)
SCALAR(fcsel_s, out(cpu, op->rd, _mm_cvtsi32_si128((int)cpu->vr[cond_holds(cpu, op->extra) ? op->rn : op->rm].s[0]));)
SCALAR(fcsel_d, out(cpu, op->rd, in(cpu, cond_holds(cpu, op->extra) ? op->rn : op->rm, false));)

/* ---- Decoding: NULL for whatever has no handler here ---- */

static fast_fn *three_same(uint32_t insn)
{
    static fn2 logic[] = { PAIR(and), PAIR(bic), PAIR(orr), PAIR(orn), PAIR(eor), PAIR(bsl), PAIR(bit), PAIR(bif) };
    static fn2 add[] = SIZES(add), sub[] = SIZES(sub), cmgt[] = SIZES(cmgt), cmge[] = SIZES(cmge);
    static fn2 cmhi[] = SIZES(cmhi), cmhs[] = SIZES(cmhs), cmeq[] = SIZES(cmeq), cmtst[] = SIZES(cmtst);
    static fn2 smax[4] = SIZES3(smax), smin[4] = SIZES3(smin), umax[4] = SIZES3(umax), umin[4] = SIZES3(umin);
    static fn2 mul[4] = { [1] = PAIR(mul1), PAIR(mul2) }, mla[4] = { [1] = PAIR(mla1), PAIR(mla2) };
    static fn2 mls[4] = { [1] = PAIR(mls1), PAIR(mls2) };
    static fn2 sqadd[4] = { PAIR(sqadd0), PAIR(sqadd1) }, uqadd[4] = { PAIR(uqadd0), PAIR(uqadd1) };
    static fn2 sqsub[4] = { PAIR(sqsub0), PAIR(sqsub1) }, uqsub[4] = { PAIR(uqsub0), PAIR(uqsub1) };
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 15, 11);

    if (op == 0x03)
        return logic[(unsigned)u << 2 | size][q];
    if (op >= 0x18) {                   /* single precision is there for both widths */
        bool dbl = size & 1;

        if (dbl && !q)
            return NULL;
        switch ((unsigned)u << 5 | (size >> 1) << 4 | (op & 7)) {
        case 0x01: return dbl ? fmla_2d : q ? fmla_4s_q : fmla_4s_d;
        case 0x11: return dbl ? fmls_2d : q ? fmls_4s_q : fmls_4s_d;
        case 0x02: return dbl ? fadd_2d : q ? fadd_4s_q : fadd_4s_d;
        case 0x12: return dbl ? fsub_2d : q ? fsub_4s_q : fsub_4s_d;
        case 0x23: return dbl ? fmul_2d : q ? fmul_4s_q : fmul_4s_d;
        case 0x27: return dbl ? fdiv_2d : q ? fdiv_4s_q : fdiv_4s_d;
        case 0x00: case 0x06: return dbl ? NULL : q ? fmax_4s_q : fmax_4s_d;    /* FMAXNM, FMAX */
        case 0x10: case 0x16: return dbl ? NULL : q ? fmin_4s_q : fmin_4s_d;
        case 0x04: return dbl ? NULL : q ? fcmeq_4s_q : fcmeq_4s_d;
        case 0x24: return dbl ? NULL : q ? fcmge_4s_q : fcmge_4s_d;
        case 0x34: return dbl ? NULL : q ? fcmgt_4s_q : fcmgt_4s_d;
        }
        return NULL;
    }
    if (size == 3 && !q)
        return NULL;
    switch ((unsigned)u << 5 | op) {
    case 0x01: return sqadd[size][q];
    case 0x21: return uqadd[size][q];
    case 0x05: return sqsub[size][q];
    case 0x25: return uqsub[size][q];
    case 0x06: return cmgt[size][q];
    case 0x26: return cmhi[size][q];
    case 0x07: return cmge[size][q];
    case 0x27: return cmhs[size][q];
    case 0x0c: return smax[size][q];
    case 0x2c: return umax[size][q];
    case 0x0d: return smin[size][q];
    case 0x2d: return umin[size][q];
    case 0x10: return add[size][q];
    case 0x30: return sub[size][q];
    case 0x11: return cmtst[size][q];
    case 0x31: return cmeq[size][q];
    case 0x12: return mla[size][q];
    case 0x32: return mls[size][q];
    case 0x13: return mul[size][q];
    }
    return NULL;
}

#define LONG_SIZES(name) { PAIR(name##0), PAIR(name##1), PAIR(name##2) }
#define LONG_BOTH(name) { LONG_SIZES(s##name), LONG_SIZES(u##name) }

static fast_fn *three_different(uint32_t insn)
{
    static fn2 addl[2][4] = LONG_BOTH(addl), addw[2][4] = LONG_BOTH(addw), subl[2][4] = LONG_BOTH(subl);
    static fn2 subw[2][4] = LONG_BOTH(subw), mull[2][4] = LONG_BOTH(mull), mlal[2][4] = LONG_BOTH(mlal);
    static fn2 mlsl[2][4] = LONG_BOTH(mlsl);
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22);

    switch (bits(insn, 15, 12)) {
    case 0x0: return addl[u][size][q];
    case 0x1: return addw[u][size][q];
    case 0x2: return subl[u][size][q];
    case 0x3: return subw[u][size][q];
    case 0x8: return mlal[u][size][q];
    case 0xa: return mlsl[u][size][q];
    case 0xc: return mull[u][size][q];
    }
    return NULL;
}

static fast_fn *two_misc(uint32_t insn)
{
    static fn2 zero[5][4] = { SIZES(cmgt0), SIZES(cmge0), SIZES(cmeq0), SIZES(cmle0), SIZES(cmlt0) };
    static fn2 neg[] = SIZES(neg), abs[4] = SIZES3(abs);
    static fn2 xtn[4] = SIZES3(xtn), sqxtun[4] = { PAIR(sqxtun0), PAIR(sqxtun1) };
    static fn2 sqxtn[4] = { PAIR(sqxtn0), PAIR(sqxtn1) }, uqxtn[4] = { PAIR(uqxtn0), PAIR(uqxtn1) };
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned size = bits(insn, 23, 22), op = bits(insn, 16, 12);

    if ((op >= 0x18 || op == 0x0f) && (size & 1)) {     /* double precision */
        if (!q)
            return NULL;
        switch ((unsigned)u << 5 | op) {
        case 0x0f: return size >> 1 ? fabs_2d_q : NULL;
        case 0x2f: return size >> 1 ? fneg_2d_q : NULL;
        case 0x18: return size >> 1 ? frintp_2d : frintn_2d;
        case 0x19: return size >> 1 ? frintz_2d : frintm_2d;
        case 0x39: return size >> 1 ? frintn_2d : NULL;
        case 0x3f: return size >> 1 ? fsqrt_2d : NULL;
        }
        return NULL;
    }
    if (op >= 0x18 || op == 0x0f || (op == 0x1d && !u)) {
        switch ((unsigned)u << 6 | (size >> 1) << 5 | op) {
        case 0x2f: return q ? fabs_4s_q : fabs_4s_d;
        case 0x6f: return q ? fneg_4s_q : fneg_4s_d;
        case 0x18: return q ? frintn_4s_q : frintn_4s_d;
        case 0x38: return q ? frintp_4s_q : frintp_4s_d;
        case 0x19: return q ? frintm_4s_q : frintm_4s_d;
        case 0x39: return q ? frintz_4s_q : frintz_4s_d;
        case 0x79: return q ? frintn_4s_q : frintn_4s_d;        /* FRINTI, to nearest */
        case 0x7f: return q ? fsqrt_4s_q : fsqrt_4s_d;
        case 0x1d: return q ? scvtf_4s_q : scvtf_4s_d;
        case 0x3b: return q ? fcvtzs_4s_q : fcvtzs_4s_d;
        }
        return NULL;
    }
    if (op == 0x12)
        return (u ? sqxtun : xtn)[size][q];
    if (op == 0x14)
        return (u ? uqxtn : sqxtn)[size][q];
    if (op == 0x05)
        return u && !size ? (q ? not_q : not_d) : NULL;
    if (size == 3 && !q)
        return NULL;
    switch ((unsigned)u << 5 | op) {
    case 0x08: return zero[0][size][q];
    case 0x28: return zero[1][size][q];
    case 0x09: return zero[2][size][q];
    case 0x29: return zero[3][size][q];
    case 0x0a: return zero[4][size][q];
    case 0x0b: return abs[size][q];
    case 0x2b: return neg[size][q];
    }
    return NULL;
}

static fast_fn *shift_by_immediate(struct fast_op *o, uint32_t insn)
{
    static fn2 shl[] = SIZES(shl), sshr[] = SIZES(sshr), ushr[] = SIZES(ushr);
    static fn2 ssra[] = SIZES(ssra), usra[] = SIZES(usra);
    static fn2 shrn[4] = SIZES3(shrn), rshrn[4] = SIZES3(rshrn), shll[2][4] = LONG_BOTH(shll);
    bool q = bit(insn, 30), u = bit(insn, 29);
    unsigned by = bits(insn, 22, 16), op = bits(insn, 15, 11), es, width;

    if (by < 8)
        return NULL;
    es = 28 - (unsigned)__builtin_clz(by);
    width = 8u << es;
    if (es == 3 && !q && op < 0x10)
        return NULL;
    switch (op) {
    case 0x00: case 0x02: case 0x10: case 0x11:
        o->extra = (uint8_t)(2 * width - by);
        o->imm = 1ull << (o->extra - 1);
        break;
    case 0x0a: case 0x14:
        o->extra = (uint8_t)(by - width);
        break;
    case 0x1c: case 0x1f: {             /* fixed point: 2^-n or 2^n, single precision */
        unsigned n = 2 * width - by;

        if (es != 2 || u)
            return NULL;
        o->imm = (op == 0x1c ? 127 - n : 127 + n) << 23;
        return op == 0x1c ? (q ? scvtf_fixed_q : scvtf_fixed_d) : q ? fcvtzs_fixed_q : fcvtzs_fixed_d;
    }
    }
    switch (op) {
    case 0x00: return (u ? ushr : sshr)[es][q];
    case 0x02: return (u ? usra : ssra)[es][q];
    case 0x0a: return u ? NULL : shl[es][q];
    case 0x10: return u ? NULL : shrn[es][q];
    case 0x11: return u ? NULL : rshrn[es][q];
    case 0x14: return shll[u][es][q];
    }
    return NULL;
}

static fast_fn *permute(uint32_t insn)
{
    static fn2 all[8][4] = { [1] = SIZES(uzp1), [2] = { PAIR(trn10), PAIR(trn11), PAIR(trn12), PAIR(uzp13) },
                             [3] = SIZES(zip1), [5] = SIZES(uzp2),
                             [6] = { PAIR(trn20), PAIR(trn21), PAIR(trn22), PAIR(uzp23) }, [7] = SIZES(zip2) };
    bool q = bit(insn, 30);
    unsigned es = bits(insn, 23, 22);

    return es == 3 && !q ? NULL : all[bits(insn, 14, 12)][es][q];
}

static fast_fn *copy(struct fast_op *o, uint32_t insn, uint8_t general_rd)
{
    static fn2 dup[] = { PAIR(dup_b), PAIR(dup_h), PAIR(dup_s), PAIR(dup_x) };
    static fn2 dupr[] = { PAIR(dupr_b), PAIR(dupr_h), PAIR(dupr_s), PAIR(dupr_x) };
    static fast_fn *const ins[] = { ins_b_q, ins_h_q, ins_s_q, ins_x_q };
    static fast_fn *const insr[] = { insr_b_q, insr_h_q, insr_s_q, insr_x_q };
    static fast_fn *const umov[] = { umov_b, umov_h, umov_s, umov_x };
    bool q = bit(insn, 30);
    unsigned imm5 = bits(insn, 20, 16), imm4 = bits(insn, 14, 11), es;

    if (!(imm5 & 0xf))
        return NULL;
    es = (unsigned)__builtin_ctz(imm5);
    o->extra = (uint8_t)(imm5 >> (es + 1));
    o->imm = (uint64_t)o->extra << es;          /* a place in bytes */
    if (bit(insn, 29)) {
        o->extra = (uint8_t)(imm4 >> es);
        return q ? ins[es] : NULL;
    }
    switch (imm4) {
    case 0: return es == 3 && !q ? NULL : dup[es][q];
    case 1: return es == 3 && !q ? NULL : dupr[es][q];
    case 3: return q ? insr[es] : NULL;
    case 7:
        o->rd = general_rd;
        return q != (es == 3) ? NULL : umov[es];
    }
    return NULL;
}

static fast_fn *by_element(struct fast_op *o, uint32_t insn)
{
    bool q = bit(insn, 30), dbl = bit(insn, 22);

    if (bit(insn, 29) || !bit(insn, 23) || (dbl && (!q || bit(insn, 21))))
        return NULL;
    o->extra = (uint8_t)(dbl ? bit(insn, 11) : (unsigned)bit(insn, 11) << 1 | bit(insn, 21));
    switch (bits(insn, 15, 12)) {
    case 0x1: return dbl ? fmla_ed : q ? fmla_es_q : fmla_es_d;
    case 0x5: return dbl ? fmls_ed : q ? fmls_es_q : fmls_es_d;
    case 0x9: return dbl ? fmul_ed : q ? fmul_es_q : fmul_es_d;
    }
    return NULL;
}

static fast_fn *scalar(struct fast_op *o, uint32_t insn, uint8_t general_rd)
{
    static fast_fn *const two[][2] = { { fmul_s, fmul_d }, { fdiv_s, fdiv_d }, { fadd_s, fadd_d }, { fsub_s, fsub_d } };
    static fast_fn *const muladd[][2] = { { fmadd_s, fmadd_d }, { fmsub_s, fmsub_d },
                                          { fnmadd_s, fnmadd_d }, { fnmsub_s, fnmsub_d } };
    bool dbl = bit(insn, 22), sf = bit(insn, 31);

    if (bit(insn, 29) || bit(insn, 23))         /* half precision, or something else */
        return NULL;
    if ((insn & 0x5f20fc00) == 0x1e200000) {
        switch (bits(insn, 20, 16)) {           /* type of rounding, and operation */
        case 0x02: return dbl ? (sf ? scvtf_xd : scvtf_wd) : sf ? scvtf_xs : scvtf_ws;
        case 0x03: return sf ? NULL : dbl ? ucvtf_wd : ucvtf_ws;
        case 0x07: return dbl != sf ? NULL : sf ? fmov_to_d : fmov_to_s;
        case 0x06:
            if (dbl != sf)
                return NULL;
            o->rd = general_rd;
            o->extra = 0;
            return sf ? umov_x : umov_s;
        case 0x18:
            o->rd = general_rd;
            return dbl ? (sf ? fcvtzs_dx : fcvtzs_dw) : sf ? fcvtzs_sx : fcvtzs_sw;
        }
        return NULL;
    }
    if (sf)
        return NULL;
    if ((insn & 0x5f000000) == 0x1f000000) {
        o->extra = (uint8_t)bits(insn, 14, 10);
        return muladd[(unsigned)bit(insn, 21) << 1 | bit(insn, 15)][dbl];
    }
    if (!bit(insn, 21))
        return NULL;
    if ((insn & 0x5f207c00) == 0x1e204000) {
        switch (bits(insn, 20, 15)) {
        case 0x00: return dbl ? fmov_d : fmov_s;
        case 0x01: return dbl ? fabs_2d_d : fabs_s;
        case 0x02: return dbl ? fneg_2d_d : fneg_s;
        case 0x03: return dbl ? fsqrt_d : fsqrt_s;
        case 0x04: return dbl ? fcvt_ds : NULL;
        case 0x05: return dbl ? NULL : fcvt_sd;
        }
        return NULL;
    }
    if ((insn & 0x5f20fc07) == 0x1e202000)      /* FCMPE only differs for NaNs */
        return bit(insn, 3) ? (dbl ? fcmp0_d : fcmp0_s) : dbl ? fcmp_d : fcmp_s;
    if ((insn & 0x5f201fe0) == 0x1e201000) {    /* FMOV with an immediate */
        o->imm = fp_expand_imm(dbl ? FP_DOUBLE : FP_SINGLE, bits(insn, 20, 13));
        return set_vec_d;
    }
    if (bits(insn, 11, 10) == 3) {
        o->extra = (uint8_t)bits(insn, 15, 12);
        return dbl ? fcsel_d : fcsel_s;
    }
    return bits(insn, 11, 10) == 2 && bits(insn, 15, 12) < 4 ? two[bits(insn, 15, 12)][dbl] : NULL;
}

bool fast_decode_simd(struct fast_op *op, uint32_t insn, uint8_t general_rd)
{
    struct fast_op o = *op;
    bool q = bit(insn, 30);

    o.rd = (uint8_t)bits(insn, 4, 0);
    o.rn = (uint8_t)bits(insn, 9, 5);          /* 31 is zero in cpu->r too */
    o.rm = (uint8_t)bits(insn, 20, 16);
    o.run = NULL;
    if ((insn & 0x5e000000) == 0x1e000000 && !bit(insn, 30)) {
        o.run = scalar(&o, insn, general_rd);
    } else if ((insn & 0xffffcc00) == 0x4e284800) {
        static fast_fn *const aes[] = { aese_q, aesd_q, aesmc_q, aesimc_q };

        o.run = aes[bits(insn, 13, 12)];
    } else if (!bit(insn, 28) && !bit(insn, 31)) {      /* the order is that of exec_simd() */
        if ((insn & 0xbf208c00) == 0x0e000000) {
            if (!bits(insn, 23, 22) && !bit(insn, 12) && !bit(insn, 14))
                o.run = bit(insn, 13) ? (q ? tbl2_q : tbl2_d) : q ? tbl1_q : tbl1_d;
        } else if ((insn & 0xbf208c00) == 0x0e000800) {
            o.run = permute(insn);
        } else if ((insn & 0xbf208400) == 0x2e000000) {
            o.extra = (uint8_t)bits(insn, 14, 11);
            if (!bits(insn, 23, 22) && o.extra < (q ? 16 : 8))
                o.run = q ? ext_q : ext_d;
        } else if ((insn & 0x9fe08400) == 0x0e000400) {
            o.run = copy(&o, insn, general_rd);
        } else if ((insn & 0x9f60c400) == 0x0e400400 || (insn & 0x9f7e0c00) == 0x0e780800 ||
                   (insn & 0x9f208400) == 0x0e008400) {
            return false;
        } else if ((insn & 0x9f3e0c00) == 0x0e200800) {
            o.run = two_misc(insn);
        } else if ((insn & 0x9f3e0c00) == 0x0e300800) {
            if ((insn & 0xbffffc00) == 0x2e30a800)
                o.run = q ? umaxv_q : umaxv_d;
            else if ((insn & 0xbffffc00) == 0x2e31a800)
                o.run = q ? uminv_q : uminv_d;
        } else if ((insn & 0x9f200c00) == 0x0e200000) {
            o.run = three_different(insn);
        } else if ((insn & 0x9f200400) == 0x0e200400) {
            o.run = three_same(insn);
        } else if ((insn & 0x9ff80400) == 0x0f000400) {
            if (simd_constant(insn, &o.imm))
                o.run = q ? set_vec_q : set_vec_d;
        } else if ((insn & 0x9f800400) == 0x0f000400) {
            o.run = shift_by_immediate(&o, insn);
        } else if ((insn & 0x9f000400) == 0x0f000000) {
            o.run = by_element(&o, insn);
        }
    }
    if (!o.run)
        return false;
    *op = o;
    return true;
}
