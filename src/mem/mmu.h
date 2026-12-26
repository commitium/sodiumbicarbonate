/* Virtual memory: translation, TLB and guest memory access. */
#ifndef G6_MMU_H
#define G6_MMU_H

#include <immintrin.h>
#include <string.h>

#include "cpu/cpu.h"

#define PAGE_MASK_4K 0xfffull

enum access { ACC_READ, ACC_WRITE, ACC_FETCH };

/* Translate and cache; NULL with cpu->fault set on failure. */
struct tlb_entry *mmu_lookup(struct cpu *cpu, uint64_t va, enum access acc, enum mmu_idx idx);

void mmu_flush(struct cpu *cpu);
/* After a change of what failed tag checks do in a context. */
void mmu_tag_checks_changed(struct cpu *cpu, enum mmu_idx idx);
/* After a change of the EL1 translation table or address space: the second level stays. */
void mmu_switch_space(struct cpu *cpu);
/*
 * Part of the TLB: an address, page-aligned, plus the number of pages from there, up to
 * 4095. FLUSH_NONGLOBAL is all that belongs to an address space.
 */
#define FLUSH_NONGLOBAL 0ull
void mmu_flush_request(struct cpu *cpu, uint64_t request);

/* Handle what other cores asked for with LINE_FLUSH. */
void mmu_serve_flush(struct cpu *cpu);

/*
 * Copy between memory and a register. Aligned accesses must not come apart, as
 * another core may be looking.
 */
static inline void copy_from_ram(void *out, const uint8_t *p, unsigned size)
{
    uint64_t v;

    if ((uintptr_t)p & (size - 1)) {
        memcpy(out, p, size);
        return;
    }
    switch (size) {
    case 1: *(uint8_t *)out = __atomic_load_n(p, __ATOMIC_RELAXED); break;
    case 2: v = __atomic_load_n((const uint16_t *)(const void *)p, __ATOMIC_RELAXED); memcpy(out, &v, 2); break;
    case 4: v = __atomic_load_n((const uint32_t *)(const void *)p, __ATOMIC_RELAXED); memcpy(out, &v, 4); break;
    case 8: v = __atomic_load_n((const uint64_t *)(const void *)p, __ATOMIC_RELAXED); memcpy(out, &v, 8); break;
    case 16:
        __asm__("" : "+r"(out));        /* or GCC warns of callers that never ask for 16 */
        _mm_storeu_si128(out, _mm_load_si128((const __m128i *)(const void *)p)); break;
    default: memcpy(out, p, size);
    }
}

static inline void copy_to_ram(uint8_t *p, const void *in, unsigned size)
{
    uint64_t v = 0;

    if ((uintptr_t)p & (size - 1)) {
        memcpy(p, in, size);
        return;
    }
    switch (size) {
    case 1: __atomic_store_n(p, *(const uint8_t *)in, __ATOMIC_RELAXED); break;
    case 2: memcpy(&v, in, 2); __atomic_store_n((uint16_t *)(void *)p, (uint16_t)v, __ATOMIC_RELAXED); break;
    case 4: memcpy(&v, in, 4); __atomic_store_n((uint32_t *)(void *)p, (uint32_t)v, __ATOMIC_RELAXED); break;
    case 8: memcpy(&v, in, 8); __atomic_store_n((uint64_t *)(void *)p, v, __ATOMIC_RELAXED); break;
    case 16:
        __asm__("" : "+r"(in));
        _mm_store_si128((__m128i *)(void *)p, _mm_loadu_si128(in)); break;
    default: memcpy(p, in, size);
    }
}

bool mem_load_slow(struct cpu *cpu, uint64_t va, unsigned size, void *out, enum mmu_idx idx);
bool mem_store_slow(struct cpu *cpu, uint64_t va, unsigned size, const void *in,
                    enum mmu_idx idx);

/*
 * Where an access within a page goes in RAM if it needs a tag check and passes it, given
 * the TLB entry for its page and its tag_r or tag_w. NULL if that takes a closer look.
 */
static inline uint8_t *mem_checked(const struct cpu *cpu, const struct tlb_entry *e, uint64_t tag,
                                   uint64_t va, unsigned size)
{
    uint8_t *p;

    if ((tag ^ (va & ~PAGE_MASK_4K)) << 8 != TLB_CHECKED << 8)
        return NULL;
    p = e->host + (va & PAGE_MASK_4K);
    for (uintptr_t i = (uintptr_t)p >> 4; i <= ((uintptr_t)p + size - 1) >> 4; i++)
        if (*(const uint8_t *)(i + cpu->tag_bias) != (va >> 56 & 15))
            /* TCMA1: the kernel's pointers with the tag 15 go everywhere. */
            return (va >> 55 & 31) == 31 && (cpu->tcr[1] >> 58 & 1) ? p : NULL;
    return p;
}

/*
 * Guest accesses of 1 to 16 bytes in little-endian order. On failure they
 * return false with cpu->fault filled in, and memory is unchanged.
 */
static inline bool mem_load(struct cpu *cpu, uint64_t va, unsigned size, void *out,
                            enum mmu_idx idx)
{
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];
    unsigned off = va & PAGE_MASK_4K;

    if (!(va & (size - 1))) {
        if (e->tag_r == (va & ~PAGE_MASK_4K)) {
            copy_from_ram(out, e->host + off, size);
            return true;
        }
        if ((e->tag_r & TLB_CHECKED) && !cpu->tag_unchecked) {
            uint8_t *p = mem_checked(cpu, e, e->tag_r, va, size);

            if (p) {
                copy_from_ram(out, p, size);
                return true;
            }
        }
    }
    return mem_load_slow(cpu, va, size, out, idx);
}

static inline bool mem_store(struct cpu *cpu, uint64_t va, unsigned size, const void *in,
                             enum mmu_idx idx)
{
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];
    unsigned off = va & PAGE_MASK_4K;

    if (!(va & (size - 1))) {
        if (e->tag_w == (va & ~PAGE_MASK_4K)) {
            copy_to_ram(e->host + off, in, size);
            return true;
        }
        if ((e->tag_w & TLB_CHECKED) && !cpu->tag_unchecked) {
            uint8_t *p = mem_checked(cpu, e, e->tag_w, va, size);

            if (p) {
                copy_to_ram(p, in, size);
                return true;
            }
        }
    }
    return mem_store_slow(cpu, va, size, in, idx);
}

/*
 * The allocation tag of a granule of 16 bytes: 0 when reading, and ignored when
 * writing, unless the memory is tagged. A negative tag only checks for faults.
 */
bool mem_load_tag(struct cpu *cpu, uint64_t va, unsigned *tag, enum mmu_idx idx);
bool mem_store_tag(struct cpu *cpu, uint64_t va, int tag, enum mmu_idx idx);
/*
 * Set the tags of some granules within a page of RAM, unless tag is negative, and zero them
 * if asked to. All that does not take a closer look: false if it does, with nothing changed.
 */
bool mem_fill_tagged(struct cpu *cpu, uint64_t va, unsigned size, int tag, bool zero, enum mmu_idx idx);
/* Zero size bytes, which is their alignment too, with a tag check. False as above. */
bool mem_zero(struct cpu *cpu, uint64_t va, unsigned size, enum mmu_idx idx);
/* Could tag checks have any effect here? */
bool mem_tags_matter(const struct cpu *cpu, enum mmu_idx idx);
/* Do the tag check of an access that will be made in pieces, before the first one. */
bool mem_check_tags(struct cpu *cpu, uint64_t va, unsigned size, bool write, enum mmu_idx idx);

/* A branch target with its ignored tag removed, as it goes into the PC. */
uint64_t mmu_branch_target(const struct cpu *cpu, uint64_t va);

/*
 * AT instructions: the PAR_EL1 value for a stage 1 or a two-stage translation.
 * False if it raises an exception instead.
 */
bool mmu_address_translate(struct cpu *cpu, uint64_t va, bool write, enum mmu_idx idx,
                           bool stage2, uint64_t *par);

#endif
