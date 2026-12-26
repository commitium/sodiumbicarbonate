/* AES, SHA-1, SHA-256, SHA-512 and SHA-3 instructions. */
#include <string.h>
#ifdef __x86_64__
#include <cpuid.h>
#include <immintrin.h>
#endif

#include "cpu/internal.h"
#include "cpu/simd.h"

#ifdef __x86_64__
/*
 * SHA-256 (op as in the encodings of three registers, or 0 for SHA256SU0) where the host has such instructions. Those keep the
 * state as ABEF and CDGH, from the highest word down, and do two rounds at a time.
 */
__attribute__((target("sha,sse4.1")))
static __m128i sha256_native(unsigned op, __m128i d, __m128i n, __m128i m)
{
    __m128i abcd = op == 4 ? d : n, efgh = op == 4 ? n : d, low, high, abef, cdgh;

    if (op == 0)                /* SHA256SU0 */
        return _mm_sha256msg1_epu32(d, n);
    if (op == 6)                /* the rest of the schedule */
        return _mm_sha256msg2_epu32(_mm_add_epi32(d, _mm_alignr_epi8(m, n, 4)), m);
    abcd = _mm_shuffle_epi32(abcd, 0xb1);                       /* B A D C, lowest first */
    efgh = _mm_shuffle_epi32(efgh, 0xb1);
    abef = _mm_unpacklo_epi64(efgh, abcd);                      /* F E B A */
    cdgh = _mm_unpackhi_epi64(efgh, abcd);                      /* H G D C */
    cdgh = _mm_sha256rnds2_epu32(cdgh, abef, m);
    abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(m, 0x0e));
    low = _mm_shuffle_epi32(abef, 0xb1);                        /* E F A B */
    high = _mm_shuffle_epi32(cdgh, 0xb1);                       /* G H C D */
    return op == 4 ? _mm_unpackhi_epi64(low, high) : _mm_unpacklo_epi64(low, high);
}

static bool host_sha(void)
{
    static int known = -1;
    unsigned a, b = 0, c, d;

    if (known < 0)
        known = __builtin_cpu_supports("sse4.1") && __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b >> 29 & 1);
    return known;
}
#endif

static uint8_t sbox[256], inv_sbox[256];

static uint8_t gf_mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;

    for (; b; b >>= 1) {
        if (b & 1)
            r ^= a;
        a = (uint8_t)(a << 1 ^ (a >> 7 ? 0x1b : 0));
    }
    return r;
}

__attribute__((constructor)) static void init_sbox(void)
{
    for (int i = 0; i < 256; i++) {
        uint8_t inv = 0, s;

        for (int j = 1; j < 256 && !inv; j++)
            if (gf_mul((uint8_t)i, (uint8_t)j) == 1)
                inv = (uint8_t)j;
        s = inv;
        for (int k = 1; k <= 4; k++)
            s ^= (uint8_t)(inv << k | inv >> (8 - k));
        s ^= 0x63;
        sbox[i] = s;
        inv_sbox[s] = (uint8_t)i;
    }
}

static union vreg mix_columns(union vreg v, const uint8_t c[4])
{
    union vreg r;

    for (int i = 0; i < 16; i++) {
        uint8_t x = 0;

        for (int k = 0; k < 4; k++)
            x ^= gf_mul(v.b[(i & ~3) | ((i + k) & 3)], c[k]);
        r.b[i] = x;
    }
    return r;
}

static enum step_result aes(struct cpu *cpu, uint32_t insn)
{
    static const uint8_t mix[4] = { 2, 3, 1, 1 }, inv_mix[4] = { 14, 11, 13, 9 };
    unsigned rd = bits(insn, 4, 0), op = bits(insn, 16, 12);
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg r, x;

    if (bits(insn, 23, 22) || op < 4 || op > 7)
        return STEP_UNDEF;
    if (op < 6) {                           /* AESE, AESD */
        bool dec = op & 1;

        for (int i = 0; i < 2; i++)
            x.d[i] = cpu->vr[rd].d[i] ^ n.d[i];
        for (int i = 0; i < 16; i++) {      /* shift rows, then substitute */
            int from = (dec ? i - 4 * (i % 4) : i + 4 * (i % 4)) & 15;

            r.b[i] = dec ? inv_sbox[x.b[from]] : sbox[x.b[from]];
        }
    } else {                                /* AESMC, AESIMC */
        r = mix_columns(n, op & 1 ? inv_mix : mix);
    }
    set_v(cpu, rd, &r);
    cpu->pc += 4;
    return STEP_OK;
}

static uint32_t rol32(uint32_t v, unsigned n)
{
    return v << n | v >> (32 - n);
}

static uint32_t ror32(uint32_t v, unsigned n)
{
    return v >> n | v << (32 - n);
}

static uint64_t ror64(uint64_t v, unsigned n)
{
    return v >> n | v << (64 - n);
}

static uint32_t choose(uint32_t x, uint32_t y, uint32_t z)
{
    return ((y ^ z) & x) ^ z;
}

static uint32_t majority(uint32_t x, uint32_t y, uint32_t z)
{
    return (x & y) | ((x | y) & z);
}

static enum step_result sha_3reg(struct cpu *cpu, uint32_t insn)
{
    unsigned rd = bits(insn, 4, 0), op = bits(insn, 14, 12);
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];
    union vreg d = cpu->vr[rd], r = d;

    if (bits(insn, 23, 22))
        return STEP_UNDEF;
#ifdef __x86_64__
    if (op >= 4 && op <= 6 && host_sha()) {
        __m128i result = sha256_native(op, _mm_loadu_si128((const void *)&d), _mm_loadu_si128((const void *)&n),
                                       _mm_loadu_si128((const void *)&m));

        _mm_storeu_si128((void *)&r, result);
        set_v(cpu, rd, &r);
        cpu->pc += 4;
        return STEP_OK;
    }
#endif
    switch (op) {
    case 0: case 1: case 2: {               /* SHA1C, SHA1P, SHA1M */
        uint32_t e = n.s[0];

        for (int i = 0; i < 4; i++) {
            uint32_t f = op == 0 ? choose(r.s[1], r.s[2], r.s[3])
                       : op == 1 ? r.s[1] ^ r.s[2] ^ r.s[3]
                       : majority(r.s[1], r.s[2], r.s[3]);
            uint32_t t = e + rol32(r.s[0], 5) + f + m.s[i];

            e = r.s[3];
            r.s[3] = r.s[2];
            r.s[2] = rol32(r.s[1], 30);
            r.s[1] = r.s[0];
            r.s[0] = t;
        }
        break;
    }
    case 3:                                 /* SHA1SU0 */
        r.d[0] = d.d[1] ^ d.d[0] ^ m.d[0];
        r.d[1] = n.d[0] ^ d.d[1] ^ m.d[1];
        break;
    case 4: case 5: {                       /* SHA256H, SHA256H2 */
        union vreg x = op == 4 ? d : n, y = op == 4 ? n : d;

        for (int i = 0; i < 4; i++) {
            uint32_t s1 = ror32(y.s[0], 6) ^ ror32(y.s[0], 11) ^ ror32(y.s[0], 25);
            uint32_t s0 = ror32(x.s[0], 2) ^ ror32(x.s[0], 13) ^ ror32(x.s[0], 22);
            uint32_t t = y.s[3] + s1 + choose(y.s[0], y.s[1], y.s[2]) + m.s[i];
            uint32_t new_y = t + x.s[3];
            uint32_t new_x = t + s0 + majority(x.s[0], x.s[1], x.s[2]);

            memmove(&x.s[1], &x.s[0], 12);
            memmove(&y.s[1], &y.s[0], 12);
            x.s[0] = new_x;
            y.s[0] = new_y;
        }
        r = op == 4 ? x : y;
        break;
    }
    case 6: {                               /* SHA256SU1 */
        uint32_t t0[4] = { n.s[1], n.s[2], n.s[3], m.s[0] };

        for (int i = 0; i < 4; i++) {
            uint32_t e = i < 2 ? m.s[i + 2] : r.s[i - 2];

            r.s[i] = d.s[i] + t0[i] + (ror32(e, 17) ^ ror32(e, 19) ^ e >> 10);
        }
        break;
    }
    default:
        return STEP_UNDEF;
    }
    set_v(cpu, rd, &r);
    cpu->pc += 4;
    return STEP_OK;
}

static enum step_result sha_2reg(struct cpu *cpu, uint32_t insn)
{
    unsigned rd = bits(insn, 4, 0);
    const union vreg n = cpu->vr[bits(insn, 9, 5)];
    union vreg d = cpu->vr[rd], r = { 0 };

    if (bits(insn, 23, 22))
        return STEP_UNDEF;
    switch (bits(insn, 16, 12)) {
    case 0:                                 /* SHA1H */
        r.s[0] = rol32(n.s[0], 30);
        break;
    case 1:                                 /* SHA1SU1 */
        r.s[0] = rol32(d.s[0] ^ n.s[1], 1);
        r.s[1] = rol32(d.s[1] ^ n.s[2], 1);
        r.s[2] = rol32(d.s[2] ^ n.s[3], 1);
        r.s[3] = rol32(d.s[3], 1) ^ rol32(d.s[0] ^ n.s[1], 2);
        break;
    case 2:                                 /* SHA256SU0 */
#ifdef __x86_64__
        if (host_sha()) {
            _mm_storeu_si128((void *)&r, sha256_native(0, _mm_loadu_si128((const void *)&d),
                                                       _mm_loadu_si128((const void *)&n), _mm_setzero_si128()));
            break;
        }
#endif
        for (int i = 0; i < 4; i++) {
            uint32_t t = i < 3 ? d.s[i + 1] : n.s[0];

            r.s[i] = d.s[i] + (ror32(t, 7) ^ ror32(t, 18) ^ t >> 3);
        }
        break;
    default:
        return STEP_UNDEF;
    }
    set_v(cpu, rd, &r);
    cpu->pc += 4;
    return STEP_OK;
}

static uint32_t rol(uint32_t v, unsigned n) { return v << n | v >> (32 - n); }

/* SM3TT1A, SM3TT1B, SM3TT2A and SM3TT2B: one round for half of the state. */
static union vreg sm3_round(const union vreg *d, uint32_t key, uint32_t w, unsigned op)
{
    uint32_t mix = op == 1 ? majority(d->s[3], d->s[2], d->s[1])
                 : op == 3 ? (d->s[3] & d->s[2]) | (~d->s[3] & d->s[1])
                 : d->s[3] ^ d->s[2] ^ d->s[1];
    uint32_t t = mix + d->s[0] + w + (op < 2 ? key ^ rol(d->s[3], 12) : key);

    return (union vreg){ .s = { d->s[1], rol(d->s[2], op < 2 ? 9 : 19), d->s[3],
                                op < 2 ? t : t ^ rol(t, 9) ^ rol(t, 17) } };
}

static uint32_t sm3_p1(uint32_t v) { return v ^ rol(v, 15) ^ rol(v, 23); }

static uint32_t sm4_substitute(uint32_t v)
{
    static const uint8_t box[256] = {
        0xd6, 0x90, 0xe9, 0xfe, 0xcc, 0xe1, 0x3d, 0xb7, 0x16, 0xb6, 0x14, 0xc2,
        0x28, 0xfb, 0x2c, 0x05, 0x2b, 0x67, 0x9a, 0x76, 0x2a, 0xbe, 0x04, 0xc3,
        0xaa, 0x44, 0x13, 0x26, 0x49, 0x86, 0x06, 0x99, 0x9c, 0x42, 0x50, 0xf4,
        0x91, 0xef, 0x98, 0x7a, 0x33, 0x54, 0x0b, 0x43, 0xed, 0xcf, 0xac, 0x62,
        0xe4, 0xb3, 0x1c, 0xa9, 0xc9, 0x08, 0xe8, 0x95, 0x80, 0xdf, 0x94, 0xfa,
        0x75, 0x8f, 0x3f, 0xa6, 0x47, 0x07, 0xa7, 0xfc, 0xf3, 0x73, 0x17, 0xba,
        0x83, 0x59, 0x3c, 0x19, 0xe6, 0x85, 0x4f, 0xa8, 0x68, 0x6b, 0x81, 0xb2,
        0x71, 0x64, 0xda, 0x8b, 0xf8, 0xeb, 0x0f, 0x4b, 0x70, 0x56, 0x9d, 0x35,
        0x1e, 0x24, 0x0e, 0x5e, 0x63, 0x58, 0xd1, 0xa2, 0x25, 0x22, 0x7c, 0x3b,
        0x01, 0x21, 0x78, 0x87, 0xd4, 0x00, 0x46, 0x57, 0x9f, 0xd3, 0x27, 0x52,
        0x4c, 0x36, 0x02, 0xe7, 0xa0, 0xc4, 0xc8, 0x9e, 0xea, 0xbf, 0x8a, 0xd2,
        0x40, 0xc7, 0x38, 0xb5, 0xa3, 0xf7, 0xf2, 0xce, 0xf9, 0x61, 0x15, 0xa1,
        0xe0, 0xae, 0x5d, 0xa4, 0x9b, 0x34, 0x1a, 0x55, 0xad, 0x93, 0x32, 0x30,
        0xf5, 0x8c, 0xb1, 0xe3, 0x1d, 0xf6, 0xe2, 0x2e, 0x82, 0x66, 0xca, 0x60,
        0xc0, 0x29, 0x23, 0xab, 0x0d, 0x53, 0x4e, 0x6f, 0xd5, 0xdb, 0x37, 0x45,
        0xde, 0xfd, 0x8e, 0x2f, 0x03, 0xff, 0x6a, 0x72, 0x6d, 0x6c, 0x5b, 0x51,
        0x8d, 0x1b, 0xaf, 0x92, 0xbb, 0xdd, 0xbc, 0x7f, 0x11, 0xd9, 0x5c, 0x41,
        0x1f, 0x10, 0x5a, 0xd8, 0x0a, 0xc1, 0x31, 0x88, 0xa5, 0xcd, 0x7b, 0xbd,
        0x2d, 0x74, 0xd0, 0x12, 0xb8, 0xe5, 0xb4, 0xb0, 0x89, 0x69, 0x97, 0x4a,
        0x0c, 0x96, 0x77, 0x7e, 0x65, 0xb9, 0xf1, 0x09, 0xc5, 0x6e, 0xc6, 0x84,
        0x18, 0xf0, 0x7d, 0xec, 0x3a, 0xdc, 0x4d, 0x20, 0x79, 0xee, 0x5f, 0x3e,
        0xd7, 0xcb, 0x39, 0x48,
    };

    return box[v & 255] | box[v >> 8 & 255] << 8 | box[v >> 16 & 255] << 16 | (uint32_t)box[v >> 24] << 24;
}

/* Four rounds of SM4 on data, or of its key schedule. */
static union vreg sm4(const union vreg *state, const union vreg *keys, bool schedule)
{
    union vreg r = { .d = { state->d[0], state->d[1] } };

    for (unsigned i = 0; i < 4; i++) {
        uint32_t t = sm4_substitute(r.s[3] ^ r.s[2] ^ r.s[1] ^ keys->s[i]);

        t ^= schedule ? rol(t, 13) ^ rol(t, 23) : rol(t, 2) ^ rol(t, 10) ^ rol(t, 18) ^ rol(t, 24);
        t ^= r.s[0];
        r = (union vreg){ .s = { r.s[1], r.s[2], r.s[3], t } };
    }
    return r;
}

static uint64_t big_sigma1(uint64_t v)
{
    return ror64(v, 14) ^ ror64(v, 18) ^ ror64(v, 41);
}

static enum step_result crypto_ce(struct cpu *cpu, uint32_t insn)
{
    unsigned rd = bits(insn, 4, 0);
    const union vreg n = cpu->vr[bits(insn, 9, 5)], m = cpu->vr[bits(insn, 20, 16)];
    const union vreg a = cpu->vr[bits(insn, 14, 10)];
    union vreg d = cpu->vr[rd], r = { 0 };

    if ((insn & 0xffe0fc00) == 0xce608000) {            /* SHA512H */
        uint64_t t = d.d[1] + big_sigma1(m.d[1]) + ((m.d[1] & n.d[0]) ^ (~m.d[1] & n.d[1]));
        uint64_t e = t + m.d[0];

        r.d[1] = t;
        r.d[0] = d.d[0] + big_sigma1(e) + ((e & m.d[1]) ^ (~e & n.d[0]));
    } else if ((insn & 0xffe0fc00) == 0xce608400) {     /* SHA512H2 */
        uint64_t s = ror64(m.d[0], 28) ^ ror64(m.d[0], 34) ^ ror64(m.d[0], 39);

        r.d[1] = d.d[1] + s + ((m.d[0] & n.d[0]) ^ (m.d[0] & m.d[1]) ^ (m.d[1] & n.d[0]));
        s = ror64(r.d[1], 28) ^ ror64(r.d[1], 34) ^ ror64(r.d[1], 39);
        r.d[0] = d.d[0] + s + ((r.d[1] & m.d[0]) ^ (r.d[1] & m.d[1]) ^ (m.d[1] & m.d[0]));
    } else if ((insn & 0xffe0fc00) == 0xce608800) {     /* SHA512SU1 */
        for (int i = 0; i < 2; i++)
            r.d[i] = d.d[i] + m.d[i] + (ror64(n.d[i], 19) ^ ror64(n.d[i], 61) ^ n.d[i] >> 6);
    } else if ((insn & 0xfffffc00) == 0xcec08000) {     /* SHA512SU0 */
        uint64_t w1 = d.d[1], w2 = n.d[0];

        r.d[0] = d.d[0] + (ror64(w1, 1) ^ ror64(w1, 8) ^ w1 >> 7);
        r.d[1] = d.d[1] + (ror64(w2, 1) ^ ror64(w2, 8) ^ w2 >> 7);
    } else if ((insn & 0xffe0fc00) == 0xce608c00) {     /* RAX1 */
        for (int i = 0; i < 2; i++)
            r.d[i] = n.d[i] ^ ror64(m.d[i], 63);
    } else if ((insn & 0xffe08000) == 0xce000000) {     /* EOR3 */
        for (int i = 0; i < 2; i++)
            r.d[i] = n.d[i] ^ m.d[i] ^ a.d[i];
    } else if ((insn & 0xffe08000) == 0xce200000) {     /* BCAX */
        for (int i = 0; i < 2; i++)
            r.d[i] = n.d[i] ^ (m.d[i] & ~a.d[i]);
    } else if ((insn & 0xffe00000) == 0xce800000) {     /* XAR */
        for (int i = 0; i < 2; i++)
            r.d[i] = ror(n.d[i] ^ m.d[i], bits(insn, 15, 10), 64);
    } else if ((insn & 0xffe08000) == 0xce400000) {     /* SM3SS1 */
        r.s[3] = rol(rol(n.s[3], 12) + m.s[3] + a.s[3], 7);
    } else if ((insn & 0xffe0c000) == 0xce408000) {     /* SM3TT1A to SM3TT2B */
        r = sm3_round(&d, n.s[3], m.s[bits(insn, 13, 12)], bits(insn, 11, 10));
    } else if ((insn & 0xffe0fc00) == 0xce60c000) {     /* SM3PARTW1 */
        for (int i = 0; i < 4; i++)
            r.s[i] = sm3_p1(d.s[i] ^ n.s[i] ^ rol(i < 3 ? m.s[i + 1] : r.s[0], 15));
    } else if ((insn & 0xffe0fc00) == 0xce60c400) {     /* SM3PARTW2 */
        for (int i = 0; i < 4; i++)
            r.s[i] = d.s[i] ^ n.s[i] ^ rol(m.s[i], 7);
        r.s[3] ^= sm3_p1(rol(n.s[0] ^ rol(m.s[0], 7), 15));
    } else if ((insn & 0xfffffc00) == 0xcec08400) {     /* SM4E */
        r = sm4(&d, &n, false);
    } else if ((insn & 0xffe0fc00) == 0xce60c800) {     /* SM4EKEY */
        r = sm4(&n, &m, true);
    } else {
        return STEP_UNDEF;
    }
    set_v(cpu, rd, &r);
    cpu->pc += 4;
    return STEP_OK;
}

enum step_result exec_crypto(struct cpu *cpu, uint32_t insn)
{
    if ((insn & 0xff3e0c00) == 0x4e280800)
        return aes(cpu, insn);
    if ((insn & 0xff208c00) == 0x5e000000)
        return sha_3reg(cpu, insn);
    if ((insn & 0xff3e0c00) == 0x5e280800)
        return sha_2reg(cpu, insn);
    if ((insn & 0xff000000) == 0xce000000)
        return crypto_ce(cpu, insn);
    return STEP_UNDEF;
}
