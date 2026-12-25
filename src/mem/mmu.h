/* Virtual memory: translation, TLB and guest memory access. */
#ifndef G6_MMU_H
#define G6_MMU_H

#include <string.h>

#include "cpu/cpu.h"

#define PAGE_MASK_4K 0xfffull

enum access { ACC_READ, ACC_WRITE, ACC_FETCH };

/* Translate and cache; NULL with cpu->fault set on failure. */
struct tlb_entry *mmu_lookup(struct cpu *cpu, uint64_t va, enum access acc, enum mmu_idx idx);

void mmu_flush(struct cpu *cpu);
void mmu_flush_nonglobal(struct cpu *cpu);
void mmu_flush_va(struct cpu *cpu, uint64_t va);

bool mem_load_slow(struct cpu *cpu, uint64_t va, unsigned size, void *out, enum mmu_idx idx);
bool mem_store_slow(struct cpu *cpu, uint64_t va, unsigned size, const void *in,
                    enum mmu_idx idx);

/*
 * Guest accesses of 1 to 16 bytes in little-endian order. On failure they
 * return false with cpu->fault filled in, and memory is unchanged.
 */
static inline bool mem_load(struct cpu *cpu, uint64_t va, unsigned size, void *out,
                            enum mmu_idx idx)
{
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];
    unsigned off = va & PAGE_MASK_4K;

    if (e->tag_r == (va & ~PAGE_MASK_4K) && e->host && !(va & (size - 1))) {
        memcpy(out, e->host + off, size);
        return true;
    }
    return mem_load_slow(cpu, va, size, out, idx);
}

static inline bool mem_store(struct cpu *cpu, uint64_t va, unsigned size, const void *in,
                             enum mmu_idx idx)
{
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];
    unsigned off = va & PAGE_MASK_4K;

    if (e->tag_w == (va & ~PAGE_MASK_4K) && e->host && !(va & (size - 1))) {
        memcpy(e->host + off, in, size);
        return true;
    }
    return mem_store_slow(cpu, va, size, in, idx);
}

/* A branch target with its ignored tag removed, as it goes into the PC. */
uint64_t mmu_branch_target(const struct cpu *cpu, uint64_t va);

/*
 * AT instructions: the PAR_EL1 value for a stage 1 or a two-stage translation.
 * False if it raises an exception instead.
 */
bool mmu_address_translate(struct cpu *cpu, uint64_t va, bool write, enum mmu_idx idx,
                           bool stage2, uint64_t *par);

#endif
