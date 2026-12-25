/*
 * Memory copy and set (FEAT_MOPS), using the architecture's option A: after
 * the prologue a forward operation keeps end pointers and a negative count.
 * The prologue moves nothing and the main step does the work a page at a
 * time, so that interrupts can be taken in between.
 */
#include "cpu/internal.h"
#include "mem/mmu.h"

/* Bytes from addr that can be handled without crossing a page, up to n. */
static uint64_t within_page(uint64_t addr, uint64_t n)
{
    uint64_t room = 4096 - (addr & 4095);

    return n < room ? n : room;
}

static uint64_t before_page(uint64_t end, uint64_t n)
{
    uint64_t room = ((end - 1) & 4095) + 1;

    return n < room ? n : room;
}

static enum mmu_idx access_idx(const struct cpu *cpu, bool unprivileged)
{
    return unprivileged && cpu->el == 1 && !cpu->uao ? IDX_EL0 : cpu->idx;
}

/*
 * Returns how many bytes were copied, fewer than n if there was a fault. A
 * failed tag check can stop it anywhere, and an overlapping copy cannot redo
 * what it has done, so the caller must record that progress.
 */
static uint64_t copy_bytes(struct cpu *cpu, uint64_t dst, uint64_t src, uint64_t n, bool backward,
                           enum mmu_idx ridx, enum mmu_idx widx)
{
    const struct tlb_entry *from = &cpu->tlb[ridx][(src >> 12) & (TLB_SIZE - 1)];
    const struct tlb_entry *to = &cpu->tlb[widx][(dst >> 12) & (TLB_SIZE - 1)];

    /* Neither side leaves its page. If both are RAM that needs no checks, it is quick. */
    if (n && from->tag_r == (src & ~PAGE_MASK_4K) && to->tag_w == (dst & ~PAGE_MASK_4K)) {
        const uint8_t *s = from->host + (src & PAGE_MASK_4K);
        uint8_t *d = to->host + (dst & PAGE_MASK_4K);

        if (s + n <= d || d + n <= s) {
            memcpy(d, s, n);
            return n;
        }
    }
    for (uint64_t i = 0; i < n; i++) {
        uint64_t k = backward ? n - 1 - i : i;
        uint8_t b;

        if (!mem_load(cpu, src + k, 1, &b, ridx) || !mem_store(cpu, dst + k, 1, &b, widx))
            return i;
    }
    return n;
}

/* SETG* needs a destination and size that are multiples of 16. */
static bool granule_aligned(struct cpu *cpu, uint64_t dst, uint64_t n)
{
    if (!n || !((dst | n) & 15))
        return true;
    cpu->fault = (struct mem_fault){ .va = dst, .fsc = FSC_ALIGNMENT, .write = true };
    return false;
}

static void clear_flags(struct cpu *cpu)
{
    cpu->n = cpu->z = cpu->c = cpu->v = false;
}

enum step_result exec_mops(struct cpu *cpu, uint32_t insn)
{
    unsigned rd = bits(insn, 4, 0), rn = bits(insn, 9, 5), rs = bits(insn, 20, 16);
    unsigned op1 = bits(insn, 23, 22), op2 = bits(insn, 15, 12);
    bool set = op1 == 3, memmove_form = bit(insn, 26), tag;
    unsigned stage = set ? op2 >> 2 : op1;      /* prologue, main, epilogue */
    uint64_t limit = set || !memmove_form ? 0x7fffffffffffffffull : 0x007fffffffffffffull;
    enum mmu_idx widx = access_idx(cpu, op2 & 1), ridx = access_idx(cpu, op2 & 2);
    uint64_t n, chunk, done, d, s;

    if (bits(insn, 31, 30) || (set && stage == 3))
        return STEP_UNDEF;
    if (rd == rn || rd == rs || rn == rs || rd == 31 || rn == 31 || (!set && rs == 31))
        return STEP_UNDEF;
    if (cpu->el == 0 && !(cpu->sctlr[1] & SCTLR_MSCEN))
        return STEP_UNDEF;
    tag = set && memmove_form;                  /* SETG* */
    memmove_form &= !set;
    cpu->tag_unchecked = tag;

    n = cpu->x[rn];
    if (stage == 0) {
        if (tag && !granule_aligned(cpu, cpu->x[rd], n))
            return STEP_FAULT;
        if (n > limit)
            n = tag ? limit & ~15ull : limit;
        clear_flags(cpu);
        if (memmove_form) {
            uint64_t dd = cpu->x[rd] & ones(56), ss = cpu->x[rs] & ones(56);

            if (ss < dd && ss + n > dd) {       /* overlapping: go backward */
                cpu->x[rn] = n;
                cpu->pc += 4;
                return STEP_OK;
            }
        }
        cpu->x[rd] += n;
        if (!set)
            cpu->x[rs] += n;
        cpu->x[rn] = -n;
        cpu->pc += 4;
        return STEP_OK;
    }

    if (!n) {                                   /* may skip the check below */
        cpu->pc += 4;
        return STEP_OK;
    }
    if (cpu->c) {                               /* state from an option B core */
        uint32_t iss = (uint32_t)set << 24 | (uint32_t)tag << 23 | (set ? op2 & 3 : op2) << 19 | 1u << 17 |
                       (uint32_t)(stage == 2) << 18 | 1u << 16 | rd << 10 | rs << 5 | rn;

        return trap(cpu, EC_MOPS, iss);
    }
    if (set) {
        uint8_t fill[16];

        d = cpu->x[rd] + n;
        if (tag && !granule_aligned(cpu, d, n))
            return STEP_FAULT;
        chunk = within_page(d, -n);
        for (unsigned i = 0; i < 16; i++)
            fill[i] = (uint8_t)reg_zr(cpu, rs);
        for (uint64_t i = 0; i < chunk; ) {
            unsigned step = !((d + i) & 15) && chunk - i >= 16 ? 16 : 1;

            if ((tag && !mte_store_tags(cpu, d + i, 16, cpu->x[rd] >> 56 & 15, false, widx)) ||
                !mem_store(cpu, d + i, step, fill, widx)) {
                cpu->x[rn] = n + i;
                return STEP_FAULT;
            }
            i += step;
        }
        cpu->x[rn] = n + chunk;
    } else if ((int64_t)n < 0) {                /* forward */
        d = cpu->x[rd] + n;
        s = cpu->x[rs] + n;
        chunk = within_page(s, within_page(d, -n));
        done = copy_bytes(cpu, d, s, chunk, false, ridx, widx);
        cpu->x[rn] = n + done;
        if (done < chunk)
            return STEP_FAULT;
    } else {                                    /* backward */
        d = cpu->x[rd] + n;
        s = cpu->x[rs] + n;
        chunk = before_page(s, before_page(d, n));
        done = copy_bytes(cpu, d - chunk, s - chunk, chunk, true, ridx, widx);
        cpu->x[rn] = n - done;
        if (done < chunk)
            return STEP_FAULT;
    }
    if (!cpu->x[rn]) {
        cpu->pc += 4;
    }
    return STEP_OK;                             /* otherwise run it again */
}
