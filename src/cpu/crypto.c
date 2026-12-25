/* AES, SHA-1, SHA-256, SHA-512 and SHA-3 instructions. */
#include <string.h>

#include "cpu/internal.h"
#include "cpu/simd.h"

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

static void init_sbox(void)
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

    if (!sbox[0])
        init_sbox();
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
    } else {
        return STEP_UNDEF;                              /* SM3 and SM4 are absent */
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
