/* Data processing with an immediate operand. */
#include "cpu/internal.h"

/* The ARM ARM's DecodeBitMasks(). */
static bool decode_bit_masks(unsigned immn, unsigned imms, unsigned immr,
                             bool logical_imm, unsigned datasize,
                             uint64_t *wmask, uint64_t *tmask)
{
    unsigned pattern = (immn << 6) | (~imms & 0x3f);
    unsigned len, esize, levels, s, r;
    uint64_t welem, telem;

    if (pattern < 2)
        return false;
    len = 31 - __builtin_clz(pattern);
    esize = 1u << len;
    if (esize > datasize)
        return false;
    levels = esize - 1;
    if (logical_imm && (imms & levels) == levels)
        return false;
    s = imms & levels;
    r = immr & levels;
    welem = ones(s + 1);
    telem = ones(((s - r) & levels) + 1);
    welem = ror(welem, r, esize);
    for (unsigned w = esize; w < 64; w *= 2) {
        welem |= welem << w;
        telem |= telem << w;
    }
    *wmask = welem;
    *tmask = telem;
    return true;
}

enum step_result exec_dp_imm(struct cpu *cpu, uint32_t insn)
{
    bool sf = bit(insn, 31);
    unsigned opc = bits(insn, 30, 29);
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5);
    unsigned datasize = sf ? 64 : 32;
    uint64_t wmask, tmask, result;

    switch (bits(insn, 25, 23)) {
    case 0: case 1: {   /* ADR, ADRP */
        int64_t imm = sext((uint64_t)bits(insn, 23, 5) << 2 | bits(insn, 30, 29), 21);
        uint64_t base = cpu->pc;

        if (sf) {       /* bit 31 selects ADRP here */
            imm = (int64_t)((uint64_t)imm << 12);
            base &= ~0xfffull;
        }
        set_zr(cpu, rd, true, base + (uint64_t)imm);
        break;
    }
    case 2: {           /* ADD, ADDS, SUB, SUBS */
        uint64_t imm = bits(insn, 21, 10);
        bool sub = bit(insn, 30), s = bit(insn, 29);

        if (bit(insn, 22))
            imm <<= 12;
        result = add_with_carry(cpu, sf, reg_sp(cpu, rn), sub ? ~imm : imm, sub, s);
        if (s)
            set_zr(cpu, rd, sf, result);
        else
            set_sp(cpu, rd, sf, result);
        break;
    }
    case 4: {           /* AND, ORR, EOR, ANDS */
        if (!decode_bit_masks(bit(insn, 22), bits(insn, 15, 10),
                              bits(insn, 21, 16), true, datasize, &wmask, &tmask))
            return STEP_UNDEF;
        result = reg_zr(cpu, rn);
        if (opc == 1)
            result |= wmask;
        else if (opc == 2)
            result ^= wmask;
        else
            result &= wmask;
        result &= ones(datasize);
        if (opc == 3) {
            cpu->n = result >> (datasize - 1);
            cpu->z = result == 0;
            cpu->c = cpu->v = false;
            set_zr(cpu, rd, sf, result);
        } else {
            set_sp(cpu, rd, sf, result);
        }
        break;
    }
    case 5: {           /* MOVN, MOVZ, MOVK */
        unsigned hw = bits(insn, 22, 21);
        uint64_t imm = (uint64_t)bits(insn, 20, 5) << (hw * 16);

        if (opc == 1 || (!sf && hw > 1))
            return STEP_UNDEF;
        if (opc == 0)
            result = ~imm;
        else if (opc == 2)
            result = imm;
        else
            result = (reg_zr(cpu, rd) & ~(0xffffull << (hw * 16))) | imm;
        set_zr(cpu, rd, sf, result);
        break;
    }
    case 6: {           /* SBFM, BFM, UBFM */
        unsigned immr = bits(insn, 21, 16), imms = bits(insn, 15, 10);
        uint64_t src, dst, rot, top;

        if (opc == 3 || bit(insn, 22) != sf || (!sf && (immr > 31 || imms > 31)))
            return STEP_UNDEF;
        if (!decode_bit_masks(bit(insn, 22), imms, immr, false, datasize,
                              &wmask, &tmask))
            return STEP_UNDEF;
        src = reg_zr(cpu, rn) & ones(datasize);
        dst = opc == 1 ? reg_zr(cpu, rd) : 0;
        rot = (dst & ~wmask) | (ror(src, immr, datasize) & wmask);
        top = opc == 0 ? ((src >> imms) & 1 ? ~0ull : 0) : dst;
        set_zr(cpu, rd, sf, (top & ~tmask) | (rot & tmask));
        break;
    }
    case 7: {           /* EXTR */
        unsigned rm = bits(insn, 20, 16), lsb = bits(insn, 15, 10);
        uint64_t hi, lo;

        if (opc != 0 || bit(insn, 21) || bit(insn, 22) != sf || lsb >= datasize)
            return STEP_UNDEF;
        hi = reg_zr(cpu, rn) & ones(datasize);
        lo = reg_zr(cpu, rm) & ones(datasize);
        result = lsb ? (lo >> lsb) | (hi << (datasize - lsb)) : lo;
        set_zr(cpu, rd, sf, result);
        break;
    }
    default: {          /* ADDG, SUBG */
        uint64_t offset = bits(insn, 21, 16) * 16;

        if (!sf || !bit(insn, 23) || bit(insn, 22) || bit(insn, 29) || bits(insn, 15, 14))
            return STEP_UNDEF;
        set_sp(cpu, rd, true, mte_add(cpu, reg_sp(cpu, rn), opc >> 1 ? -offset : offset,
                                      bits(insn, 13, 10)));
    }
    }
    cpu->pc += 4;
    return STEP_OK;
}
