/* Data processing with register operands. */
#include "cpu/internal.h"

static uint64_t shift_reg(uint64_t value, unsigned type, unsigned amount, unsigned width)
{
    value &= ones(width);
    switch (type) {
    case 0: return (value << amount) & ones(width);
    case 1: return value >> amount;
    case 2: return (uint64_t)(sext(value, width) >> amount) & ones(width);
    default: return ror(value, amount, width);
    }
}

static uint64_t extend_reg(uint64_t value, unsigned option, unsigned shift)
{
    unsigned len = 8u << (option & 3);

    if (len < 64)
        value = option & 4 ? (uint64_t)sext(value, len) : value & ones(len);
    return value << shift;
}

/* CRC32 with the bit-reflected polynomial, as the CRC32* instructions define it. */
static uint32_t crc32_reflected(uint32_t crc, uint64_t data, unsigned nbytes, uint32_t poly)
{
    for (unsigned i = 0; i < nbytes; i++) {
        crc ^= (data >> (8 * i)) & 0xff;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (poly & -(crc & 1));
    }
    return crc;
}

static uint64_t reverse_bits(uint64_t v)
{
    v = ((v >> 1) & 0x5555555555555555ull) | ((v & 0x5555555555555555ull) << 1);
    v = ((v >> 2) & 0x3333333333333333ull) | ((v & 0x3333333333333333ull) << 2);
    v = ((v >> 4) & 0x0f0f0f0f0f0f0f0full) | ((v & 0x0f0f0f0f0f0f0f0full) << 4);
    return __builtin_bswap64(v);
}

static enum step_result two_source(struct cpu *cpu, uint32_t insn)
{
    bool sf = bit(insn, 31);
    unsigned width = sf ? 64 : 32;
    unsigned rd = bits(insn, 4, 0), opcode = bits(insn, 15, 10);
    uint64_t a = reg_zr(cpu, bits(insn, 9, 5)) & ones(width);
    uint64_t b = reg_zr(cpu, bits(insn, 20, 16)) & ones(width);
    uint64_t r;

    if (opcode == 2) {                  /* UDIV */
        r = b ? a / b : 0;
    } else if (opcode == 3) {           /* SDIV */
        int64_t sa = sext(a, width), sb = sext(b, width);

        if (!sb)
            r = 0;
        else if (sb == -1)              /* avoid overflow on the most negative value */
            r = -(uint64_t)sa;
        else
            r = (uint64_t)(sa / sb);
    } else if (opcode >= 8 && opcode <= 11) {   /* LSLV, LSRV, ASRV, RORV */
        r = shift_reg(a, opcode - 8, b % width, width);
    } else if (opcode >= 16 && opcode <= 23) {  /* CRC32{B,H,W,X}, CRC32C* */
        unsigned sz = opcode & 3;
        uint32_t poly = opcode & 4 ? 0x82f63b78u : 0xedb88320u;

        if (sf != (sz == 3))
            return STEP_UNDEF;
        r = crc32_reflected((uint32_t)a, reg_zr(cpu, bits(insn, 20, 16)), 1u << sz, poly);
        sf = false;
    } else if (sf && opcode == 0) {     /* SUBP */
        r = (uint64_t)(sext(reg_sp(cpu, bits(insn, 9, 5)), 56) -
                       sext(reg_sp(cpu, bits(insn, 20, 16)), 56));
    } else if (sf && opcode == 4) {     /* IRG */
        set_sp(cpu, rd, true, mte_random_tag(cpu, reg_sp(cpu, bits(insn, 9, 5)), b));
        cpu->pc += 4;
        return STEP_OK;
    } else if (sf && opcode == 5) {     /* GMI */
        r = b | 1ull << (reg_sp(cpu, bits(insn, 9, 5)) >> 56 & 15);
    } else if (opcode == 12 && sf) {    /* PACGA */
        if (!pauth_generic(cpu, a, reg_sp(cpu, bits(insn, 20, 16)), &r))
            return STEP_TRAP;
    } else {
        return STEP_UNDEF;
    }
    set_zr(cpu, rd, sf, r);
    cpu->pc += 4;
    return STEP_OK;
}

static enum step_result one_source(struct cpu *cpu, uint32_t insn)
{
    bool sf = bit(insn, 31);
    unsigned width = sf ? 64 : 32;
    unsigned rd = bits(insn, 4, 0), opcode = bits(insn, 15, 10);
    uint64_t a = reg_zr(cpu, bits(insn, 9, 5)) & ones(width);
    uint64_t r;

    if (bits(insn, 20, 16))
        return pauth_one_source(cpu, insn);
    switch (opcode) {
    case 0:     /* RBIT */
        r = reverse_bits(a) >> (64 - width);
        break;
    case 1:     /* REV16 */
        r = ((a >> 8) & 0x00ff00ff00ff00ffull) | ((a & 0x00ff00ff00ff00ffull) << 8);
        break;
    case 2:     /* REV (32-bit) or REV32 */
        r = __builtin_bswap64(a);
        r = sf ? ror(r, 32, 64) : r >> 32;
        break;
    case 3:     /* REV (64-bit) */
        if (!sf)
            return STEP_UNDEF;
        r = __builtin_bswap64(a);
        break;
    case 4:     /* CLZ */
        r = a ? (unsigned)__builtin_clzll(a) - (64 - width) : width;
        break;
    case 5: {   /* CLS: leading bits equal to the sign bit, excluding it */
        uint64_t x = (a ^ (a >> 1)) & ones(width - 1);

        r = x ? (unsigned)__builtin_clzll(x) - (64 - width) - 1 : width - 1;
        break;
    }
    default:
        return STEP_UNDEF;
    }
    set_zr(cpu, rd, sf, r);
    cpu->pc += 4;
    return STEP_OK;
}

static enum step_result three_source(struct cpu *cpu, uint32_t insn)
{
    bool sf = bit(insn, 31), sub = bit(insn, 15);
    unsigned op31 = bits(insn, 23, 21);
    unsigned rd = bits(insn, 4, 0);
    uint64_t n = reg_zr(cpu, bits(insn, 9, 5));
    uint64_t m = reg_zr(cpu, bits(insn, 20, 16));
    uint64_t a = reg_zr(cpu, bits(insn, 14, 10));
    uint64_t product, r;

    if (bits(insn, 30, 29) || (op31 && !sf))
        return STEP_UNDEF;
    switch (op31) {
    case 0:     /* MADD, MSUB */
        product = n * m;
        break;
    case 1:     /* SMADDL, SMSUBL */
        product = (uint64_t)((int64_t)(int32_t)n * (int32_t)m);
        break;
    case 5:     /* UMADDL, UMSUBL */
        product = (uint64_t)(uint32_t)n * (uint32_t)m;
        break;
    case 2:     /* SMULH */
    case 6:     /* UMULH */
        if (sub)
            return STEP_UNDEF;
        if (op31 == 2)
            r = (uint64_t)(((__int128)(int64_t)n * (int64_t)m) >> 64);
        else
            r = (uint64_t)(((unsigned __int128)n * m) >> 64);
        set_zr(cpu, rd, true, r);
        cpu->pc += 4;
        return STEP_OK;
    default:
        return STEP_UNDEF;
    }
    set_zr(cpu, rd, sf, sub ? a - product : a + product);
    cpu->pc += 4;
    return STEP_OK;
}

enum step_result exec_dp_reg(struct cpu *cpu, uint32_t insn)
{
    bool sf = bit(insn, 31);
    unsigned width = sf ? 64 : 32;
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5), rm = bits(insn, 20, 16);
    uint64_t a, b, r;

    if ((insn & 0x1f000000) == 0x0a000000) {            /* logical, shifted */
        unsigned opc = bits(insn, 30, 29), amount = bits(insn, 15, 10);

        if (amount >= width)
            return STEP_UNDEF;
        a = reg_zr(cpu, rn);
        b = shift_reg(reg_zr(cpu, rm), bits(insn, 23, 22), amount, width);
        if (bit(insn, 21))
            b = ~b;
        r = opc == 1 ? a | b : opc == 2 ? a ^ b : a & b;
        r &= ones(width);
        if (opc == 3) {
            cpu->n = r >> (width - 1);
            cpu->z = r == 0;
            cpu->c = cpu->v = false;
        }
        set_zr(cpu, rd, sf, r);
    } else if ((insn & 0x1f200000) == 0x0b000000) {     /* add/sub, shifted */
        unsigned type = bits(insn, 23, 22), amount = bits(insn, 15, 10);
        bool sub = bit(insn, 30);

        if (type == 3 || amount >= width)
            return STEP_UNDEF;
        b = shift_reg(reg_zr(cpu, rm), type, amount, width);
        r = add_with_carry(cpu, sf, reg_zr(cpu, rn), sub ? ~b : b, sub, bit(insn, 29));
        set_zr(cpu, rd, sf, r);
    } else if ((insn & 0x1f200000) == 0x0b200000) {     /* add/sub, extended */
        unsigned amount = bits(insn, 12, 10);
        bool sub = bit(insn, 30), s = bit(insn, 29);

        if (bits(insn, 23, 22) || amount > 4)
            return STEP_UNDEF;
        b = extend_reg(reg_zr(cpu, rm), bits(insn, 15, 13), amount);
        r = add_with_carry(cpu, sf, reg_sp(cpu, rn), sub ? ~b : b, sub, s);
        if (s)
            set_zr(cpu, rd, sf, r);
        else
            set_sp(cpu, rd, sf, r);
    } else if ((insn & 0x1fe0fc00) == 0x1a000000) {     /* ADC, SBC */
        bool sub = bit(insn, 30);

        b = reg_zr(cpu, rm);
        r = add_with_carry(cpu, sf, reg_zr(cpu, rn), sub ? ~b : b, cpu->c, bit(insn, 29));
        set_zr(cpu, rd, sf, r);
    } else if ((insn & 0xffe07c10) == 0xba000400) {     /* RMIF */
        unsigned nzcv = (unsigned)ror(reg_zr(cpu, rn), bits(insn, 20, 15), 64);

        if (bit(insn, 3))
            cpu->n = nzcv >> 3 & 1;
        if (bit(insn, 2))
            cpu->z = nzcv >> 2 & 1;
        if (bit(insn, 1))
            cpu->c = nzcv >> 1 & 1;
        if (bit(insn, 0))
            cpu->v = nzcv & 1;
    } else if ((insn & 0xffffbc1f) == 0x3a00080d) {     /* SETF8, SETF16 */
        unsigned top = bit(insn, 14) ? 15 : 7;

        a = reg_zr(cpu, rn);
        cpu->n = a >> top & 1;
        cpu->z = !(a & ones(top + 1));
        cpu->v = (a >> (top + 1) ^ a >> top) & 1;
    } else if ((insn & 0x3fe00410) == 0x3a400000) {     /* CCMN, CCMP */
        bool sub = bit(insn, 30);

        if (cond_holds(cpu, bits(insn, 15, 12))) {
            b = bit(insn, 11) ? rm : reg_zr(cpu, rm);   /* imm5 or register */
            add_with_carry(cpu, sf, reg_zr(cpu, rn), sub ? ~b : b, sub, true);
        } else {
            cpu->n = bit(insn, 3);
            cpu->z = bit(insn, 2);
            cpu->c = bit(insn, 1);
            cpu->v = bit(insn, 0);
        }
    } else if ((insn & 0x3fe00800) == 0x1a800000) {     /* CSEL, CSINC, CSINV, CSNEG */
        if (cond_holds(cpu, bits(insn, 15, 12))) {
            r = reg_zr(cpu, rn);
        } else {
            r = reg_zr(cpu, rm);
            if (bit(insn, 30))
                r = ~r;
            if (bit(insn, 10))
                r += 1;
        }
        set_zr(cpu, rd, sf, r);
    } else if ((insn & 0x7fe00000) == 0x1ac00000) {
        return two_source(cpu, insn);
    } else if ((insn & 0xffe0fc00) == 0xbac00000) {     /* SUBPS */
        uint64_t a = (uint64_t)sext(reg_sp(cpu, bits(insn, 9, 5)), 56);
        uint64_t b = (uint64_t)sext(reg_sp(cpu, bits(insn, 20, 16)), 56);

        set_zr(cpu, bits(insn, 4, 0), true, add_with_carry(cpu, true, a, ~b, 1, true));
    } else if ((insn & 0x7fe00000) == 0x5ac00000) {
        return one_source(cpu, insn);
    } else if ((insn & 0x1f000000) == 0x1b000000) {
        return three_source(cpu, insn);
    } else {
        return STEP_UNDEF;
    }
    cpu->pc += 4;
    return STEP_OK;
}
