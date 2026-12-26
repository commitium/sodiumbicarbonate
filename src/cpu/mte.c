/*
 * Memory tagging (FEAT_MTE3): tag generation and arithmetic, and the
 * instructions that load and store tags. The checks of ordinary accesses are
 * in mem/mmu.c.
 */
#include "cpu/internal.h"
#include "mem/mmu.h"
#include "soc/machine.h"

#define GRANULE 16
#define GMID_BS 4               /* LDGM and STGM handle 4 << 4 = 64 bytes */
#define ZVA_SIZE 64

static unsigned tag_of(uint64_t ptr) { return ptr >> 56 & 15; }

static uint64_t with_tag(uint64_t ptr, unsigned tag)
{
    return (ptr & ~(15ull << 56)) | (uint64_t)tag << 56;
}

bool mte_enabled(const struct cpu *cpu, unsigned el)
{
    if (!(cpu->sctlr[el ? el : 1] & (el ? SCTLR_ATA : SCTLR_ATA0)))
        return false;
    if (el < 2 && cpu->m->start_el >= 2 && !(cpu->hcr & HCR_ATA))
        return false;
    return el == 3 || cpu->m->start_el < 3 || (cpu->scr & SCR_ATA);
}

/* Step forward by offset, only counting tags that are not excluded. */
static unsigned choose_tag(unsigned tag, unsigned offset, unsigned exclude)
{
    if (exclude == 0xffff)
        return 0;
    while (!offset && (exclude >> tag & 1))
        tag = (tag + 1) & 15;
    while (offset--) {
        do
            tag = (tag + 1) & 15;
        while (exclude >> tag & 1);
    }
    return tag;
}

/* Four steps of the architecture's shift register. */
static unsigned random_offset(uint32_t *seed)
{
    unsigned v = 0;

    for (unsigned i = 0; i < 4; i++) {
        unsigned top = (*seed >> 5 ^ *seed >> 3 ^ *seed >> 2 ^ *seed) & 1;

        *seed = top << 15 | *seed >> 1;
        v |= top << i;
    }
    return v;
}

/* IRG */
uint64_t mte_random_tag(struct cpu *cpu, uint64_t ptr, uint64_t exclude)
{
    uint32_t seed = cpu->rgsr >> 8 & 0xffff;
    unsigned tag, offset;

    if (!mte_enabled(cpu, cpu->el))
        return with_tag(ptr, 0);
    if (!seed && (cpu->gcr >> 16 & 1))      /* RRND: any source will do, but not a stuck one */
        seed = (uint32_t)(machine_time(cpu->m) * 0x9e3779b1u >> 16 & 0xffff) | 1;
    offset = random_offset(&seed);
    tag = choose_tag(cpu->rgsr & 15, offset, (exclude | cpu->gcr) & 0xffff);
    cpu->rgsr = (uint64_t)seed << 8 | tag;
    return with_tag(ptr, tag);
}

/* ADDG and SUBG */
uint64_t mte_add(struct cpu *cpu, uint64_t ptr, uint64_t offset, unsigned tag_offset)
{
    unsigned tag = tag_of(ptr);

    tag = mte_enabled(cpu, cpu->el) ? choose_tag(tag, tag_offset, cpu->gcr & 0xffff) : 0;
    return with_tag(ptr + offset, tag);
}

static bool misaligned(struct cpu *cpu, uint64_t addr)
{
    cpu->fault = (struct mem_fault){ .va = addr, .fsc = FSC_ALIGNMENT, .write = true };
    return false;
}

bool mte_store_tags(struct cpu *cpu, uint64_t addr, unsigned size, unsigned tag, bool zero,
                    enum mmu_idx idx)
{
    static const uint8_t zeros[GRANULE];
    bool enabled = mte_enabled(cpu, idx == IDX_EL0 ? 0 : cpu->el);

    if (addr & (GRANULE - 1))
        return misaligned(cpu, addr);
    cpu->tag_unchecked = true;
    if (mem_fill_tagged(cpu, addr, size, enabled ? (int)tag : -1, zero, idx))
        return true;
    if (!mem_store_tag(cpu, addr, -1, idx) ||                       /* change all or nothing */
        !mem_store_tag(cpu, addr + size - GRANULE, -1, idx))
        return false;
    for (unsigned i = 0; i < size; i += GRANULE)
        if (!mem_store_tag(cpu, addr + i, enabled ? (int)tag : -1, idx) ||
            (zero && !mem_store(cpu, addr + i, GRANULE, zeros, idx)))
            return false;
    return true;
}

static bool store_pair(struct cpu *cpu, uint64_t addr, uint64_t a, uint64_t b)
{
    return mte_store_tags(cpu, addr, GRANULE, tag_of(addr), false, cpu->idx) &&
           mem_store(cpu, addr, 8, &a, cpu->idx) && mem_store(cpu, addr + 8, 8, &b, cpu->idx);
}

/* STGP: a pair of registers and the tag of the address. */
enum step_result mte_store_pair(struct cpu *cpu, uint32_t insn)
{
    unsigned mode = bits(insn, 24, 23), rn = bits(insn, 9, 5);
    uint64_t offset = (uint64_t)sext(bits(insn, 21, 15), 7) * GRANULE, base;

    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    base = reg_sp(cpu, rn);
    if (!store_pair(cpu, mode == 1 ? base : base + offset, reg_zr(cpu, bits(insn, 4, 0)),
                    reg_zr(cpu, bits(insn, 14, 10))))
        return STEP_FAULT;
    if (mode & 1)
        set_sp(cpu, rn, true, base + offset);
    cpu->pc += 4;
    return STEP_OK;
}

/* LDGM, STGM and STZGM: many tags at once, for the kernel. */
static enum step_result multiple(struct cpu *cpu, unsigned opc, uint64_t addr, unsigned rt)
{
    unsigned block = opc ? 4u << GMID_BS : ZVA_SIZE, shift;
    uint64_t v = opc == 3 ? 0 : reg_zr(cpu, rt);

    if (!cpu->el)
        return STEP_UNDEF;
    addr &= ~(uint64_t)(block - 1);
    shift = (addr >> 4 & 15) * 4;
    if (opc == 0) {
        if (!mte_store_tags(cpu, addr, block, v & 15, true, cpu->idx))
            return STEP_FAULT;
    }
    for (unsigned i = 0; opc && i < block / GRANULE; i++, shift += 4) {
        unsigned tag = v >> shift & 15;

        if (opc == 2) {
            if (!mte_store_tags(cpu, addr + i * GRANULE, GRANULE, tag, false, cpu->idx))
                return STEP_FAULT;
        } else {
            if (!mem_load_tag(cpu, addr + i * GRANULE, &tag, cpu->idx))
                return STEP_FAULT;
            v |= (uint64_t)(mte_enabled(cpu, cpu->el) ? tag : 0) << shift;
        }
    }
    if (opc == 3)
        set_zr(cpu, rt, true, v);
    cpu->pc += 4;
    return STEP_OK;
}

/* LDG, STG, STZG, ST2G, STZ2G and the above. */
enum step_result mte_load_store(struct cpu *cpu, uint32_t insn)
{
    unsigned opc = bits(insn, 23, 22), mode = bits(insn, 11, 10);
    unsigned rn = bits(insn, 9, 5), rt = bits(insn, 4, 0), tag;
    uint64_t offset = (uint64_t)sext(bits(insn, 20, 12), 9) * GRANULE, base, addr;

    if (!mode && opc != 1 && (bits(insn, 20, 12) || !cpu->el))
        return STEP_UNDEF;
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    base = reg_sp(cpu, rn);
    if (!mode && opc != 1)
        return multiple(cpu, opc, base, rt);
    addr = mode == 1 ? base : base + offset;
    if (!mode) {
        if (!mem_load_tag(cpu, addr & ~(uint64_t)(GRANULE - 1), &tag, cpu->idx))
            return STEP_FAULT;
        set_zr(cpu, rt, true, with_tag(reg_zr(cpu, rt), mte_enabled(cpu, cpu->el) ? tag : 0));
    } else if (!mte_store_tags(cpu, addr, opc & 2 ? 2 * GRANULE : GRANULE,
                               tag_of(reg_sp(cpu, rt)), opc & 1, cpu->idx)) {
        return STEP_FAULT;
    }
    if (mode & 1)
        set_sp(cpu, rn, true, base + offset);
    cpu->pc += 4;
    return STEP_OK;
}
