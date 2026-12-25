#include "mem/mmu.h"

#include "cpu/internal.h"

/* Result of a table walk. */
struct walk {
    uint64_t pa;
    unsigned lg_size;
    bool r, w, x;
    bool normal, global;
    bool clean;             /* writable, but the dirty state is not yet set */
    uint8_t attr;
};

static unsigned regime_el(enum mmu_idx idx)
{
    return idx == IDX_EL3 ? 3 : idx == IDX_EL2 ? 2 : 1;
}

static void set_fault(struct cpu *cpu, uint64_t va, unsigned fsc, enum access acc)
{
    cpu->fault = (struct mem_fault){
        .va = va, .fsc = fsc, .write = acc == ACC_WRITE, .fetch = acc == ACC_FETCH,
    };
}

static bool stage2_enabled(const struct cpu *cpu, enum mmu_idx idx)
{
    return idx <= IDX_EL1_PAN && cpu->m && (cpu->hcr & HCR_VM);
}

/* Output address limits by encoded physical address size. */
static unsigned pa_bits(unsigned ps)
{
    static const unsigned sizes[] = { 32, 36, 40, 42, 44, 48, 48, 48 };

    return sizes[ps & 7];
}

/* Read a descriptor from RAM. Tables in device memory are not supported. */
static uint64_t *descriptor(struct cpu *cpu, uint64_t pa)
{
    return bus_ram_ptr(cpu->bus, pa, 8);
}

static bool walk_stage2(struct cpu *cpu, uint64_t ipa, enum access acc, struct walk *w)
{
    uint64_t vtcr = cpu->vtcr, table, desc, *p;
    unsigned t0sz = vtcr & 0x3f, tg = vtcr >> 14 & 3, sl0 = vtcr >> 6 & 3;
    unsigned gran = tg == 0 ? 12 : tg == 1 ? 16 : 14, stride = gran - 3;
    unsigned bits_in = 64 - t0sz, ps = pa_bits(vtcr >> 16 & 7), shift, xn;
    int level = gran == 12 ? 2 - (int)sl0 : 3 - (int)sl0;

    cpu->fault.stage2 = true;
    cpu->fault.ipa = ipa;
    if (ipa >> bits_in || level < 0) {
        cpu->fault.fsc = FSC_TRANSLATION;
        return false;
    }
    table = cpu->vttbr & ones(48) & ~1ull;
    for (;; level++) {
        uint64_t index;

        shift = gran + stride * (unsigned)(3 - level);
        index = ipa >> shift;
        /* Concatenated tables make the first index wider, so do not mask it. */
        if (level != (gran == 12 ? 2 - (int)sl0 : 3 - (int)sl0))
            index &= ones(stride);
        p = descriptor(cpu, table + index * 8);
        if (!p) {
            cpu->fault.fsc = FSC_EXTERNAL_WALK + (unsigned)level;
            return false;
        }
        desc = *p;
        if (!(desc & 1) || (level == 3 && !(desc & 2))) {
            cpu->fault.fsc = FSC_TRANSLATION + (unsigned)level;
            return false;
        }
        if (level == 3 || !(desc & 2))
            break;
        table = desc & ones(48) & ~ones(gran);
    }
    if (level < (gran == 12 ? 1 : 2)) {
        cpu->fault.fsc = FSC_TRANSLATION + (unsigned)level;
        return false;
    }
    w->pa = (desc & ones(48) & ~ones(shift)) | (ipa & ones(shift));
    if (w->pa >> ps) {
        cpu->fault.fsc = FSC_ADDR_SIZE + (unsigned)level;
        return false;
    }
    if (!(desc >> 10 & 1)) {
        if (!(vtcr >> 21 & 1)) {
            cpu->fault.fsc = FSC_ACCESS + (unsigned)level;
            return false;
        }
        *p |= 1ull << 10;
    }
    w->lg_size = shift;
    w->r = desc >> 6 & 1;
    w->w = desc >> 7 & 1;
    if (!w->w && (vtcr >> 22 & 1) && (desc >> 51 & 1) && acc == ACC_WRITE) {
        *p |= 1ull << 7;            /* hardware dirty state */
        w->w = true;
    }
    xn = desc >> 53 & 3;            /* XN[1:0] with FEAT_XNX */
    w->x = cpu->el == 0 ? xn == 0 || xn == 1 : xn == 0 || xn == 3;
    w->normal = (desc >> 2 & 0xf) > 3;
    if (acc == ACC_WRITE ? !w->w : acc == ACC_FETCH ? !w->x || !w->r : !w->r) {
        cpu->fault.fsc = FSC_PERMISSION + (unsigned)level;
        return false;
    }
    cpu->fault.stage2 = false;
    return true;
}

static bool walk_stage1(struct cpu *cpu, uint64_t va, enum access acc, enum mmu_idx idx,
                        struct walk *w)
{
    unsigned el = regime_el(idx), tsz, tg, gran, stride, bits_in, shift, ps, ap;
    bool upper = el == 1 && (va >> 55 & 1), user = idx == IDX_EL0;
    uint64_t tcr = cpu->tcr[el], table, desc, *p, top;
    bool epd, hpd, ha, hd, tbi, s2 = stage2_enabled(cpu, idx);
    bool table_ro = false, table_nouser = false, table_xn = false, table_pxn = false;
    bool uxn, pxn, user_ok, priv_w;
    int level;

    if (upper) {
        static const unsigned tg1[] = { 0, 14, 12, 16 };

        tsz = tcr >> 16 & 0x3f;
        gran = tg1[tcr >> 30 & 3];
        epd = tcr >> 23 & 1;
        tbi = tcr >> 38 & 1;
        hpd = tcr >> 42 & 1;
        table = cpu->ttbr1[1];
        if (user && (tcr >> 56 & 1))    /* E0PD1 */
            epd = true;
    } else {
        tsz = tcr & 0x3f;
        tg = tcr >> 14 & 3;
        gran = tg == 0 ? 12 : tg == 1 ? 16 : tg == 2 ? 14 : 0;
        epd = el == 1 && (tcr >> 7 & 1);
        tbi = tcr >> (el == 1 ? 37 : 20) & 1;
        hpd = tcr >> (el == 1 ? 41 : 24) & 1;
        table = cpu->ttbr0[el];
        if (el == 1 && user && (tcr >> 55 & 1))     /* E0PD0 */
            epd = true;
    }
    ps = pa_bits((unsigned)(tcr >> (el == 1 ? 32 : 16)) & 7);
    ha = tcr >> (el == 1 ? 39 : 21) & 1;
    hd = tcr >> (el == 1 ? 40 : 22) & 1;
    if (!gran)
        gran = 12;
    if (tsz > 39)
        tsz = 39;
    if (tsz < 16)
        tsz = 16;
    bits_in = 64 - tsz;
    top = tbi ? (uint64_t)sext(va, 56) : va;
    if (epd || (upper ? ~top >> bits_in != 0 : top >> bits_in != 0)) {
        cpu->fault.fsc = FSC_TRANSLATION;
        return false;
    }
    stride = gran - 3;
    level = 4 - (int)((bits_in - gran + stride - 1) / stride);
    {
        unsigned first = gran + stride * (unsigned)(3 - level);

        /* The base is aligned to the size of the first-level table. */
        table &= ones(48) & ~ones(bits_in - first + 3) & ~1ull;
    }
    va &= ones(bits_in);
    for (;; level++) {
        uint64_t addr;

        shift = gran + stride * (unsigned)(3 - level);
        addr = table + ((va >> shift) & ones(stride)) * 8;
        if (s2) {
            struct walk w2 = { 0 };
            struct mem_fault saved = cpu->fault;

            cpu->fault.s1ptw = true;
            if (!walk_stage2(cpu, addr, ACC_READ, &w2))
                return false;
            cpu->fault = saved;
            addr = w2.pa;
        }
        p = descriptor(cpu, addr);
        if (!p) {
            cpu->fault.fsc = FSC_EXTERNAL_WALK + (unsigned)level;
            return false;
        }
        desc = *p;
        if (!(desc & 1) || (level == 3 && !(desc & 2)) ||
            (level < (gran == 12 ? 1 : 2) && !(desc & 2))) {
            cpu->fault.fsc = FSC_TRANSLATION + (unsigned)level;
            return false;
        }
        if (level == 3 || !(desc & 2))
            break;
        table = desc & ones(48) & ~ones(gran);
        if (table >> ps) {
            cpu->fault.fsc = FSC_ADDR_SIZE + (unsigned)level;
            return false;
        }
        if (!hpd) {
            table_ro |= desc >> 62 & 1;
            table_nouser |= desc >> 61 & 1;
            table_xn |= desc >> 60 & 1;
            table_pxn |= desc >> 59 & 1;
        }
    }

    w->pa = (desc & ones(48) & ~ones(shift)) | (va & ones(shift));
    if (w->pa >> ps) {
        cpu->fault.fsc = FSC_ADDR_SIZE + (unsigned)level;
        return false;
    }
    if (!(desc >> 10 & 1)) {
        if (!ha) {
            cpu->fault.fsc = FSC_ACCESS + (unsigned)level;
            return false;
        }
    }
    w->lg_size = shift;
    w->attr = (uint8_t)(cpu->mair[el] >> (8 * (desc >> 2 & 7)));
    w->normal = w->attr >> 4 != 0;
    w->global = el != 1 || !(desc >> 11 & 1);

    ap = desc >> 6 & 3;
    if (el != 1)
        ap &= 2;                        /* no unprivileged access in EL2 and EL3 */
    if (table_ro)
        ap |= 2;
    if (table_nouser)
        ap &= ~1u;
    w->clean = hd && (desc >> 51 & 1) && (desc >> 7 & 1) && !table_ro;
    priv_w = !(ap & 2) || w->clean;
    user_ok = ap & 1;
    uxn = (desc >> 54 & 1) || table_xn;
    pxn = el == 1 ? (desc >> 53 & 1) || table_pxn : uxn;
    if (user) {
        w->r = user_ok;
        w->w = user_ok && priv_w;
        w->x = !uxn;
    } else {
        w->r = !(idx == IDX_EL1_PAN && user_ok);
        w->w = w->r && priv_w;
        /* Memory writable from EL0 is never executable at EL1. */
        w->x = !pxn && !(el == 1 && user_ok && priv_w);
    }
    if ((cpu->sctlr[el] & SCTLR_WXN) && w->w)
        w->x = false;
    if (acc == ACC_WRITE ? !w->w : acc == ACC_FETCH ? !w->x : !w->r) {
        cpu->fault.fsc = FSC_PERMISSION + (unsigned)level;
        return false;
    }
    if (!(desc >> 10 & 1))
        *p |= 1ull << 10;
    if (w->clean && acc == ACC_WRITE) {
        *p &= ~(1ull << 7);             /* record the page as dirty */
        w->clean = false;
    }
    return true;
}

static bool translate(struct cpu *cpu, uint64_t va, enum access acc, enum mmu_idx idx,
                      struct walk *w)
{
    unsigned el = regime_el(idx);

    set_fault(cpu, va, 0, acc);
    if (cpu->sctlr[el] & SCTLR_M) {
        if (!walk_stage1(cpu, va, acc, idx, w))
            return false;
    } else {
        unsigned tbi = cpu->tcr[el] >> (el != 1 ? 20 : va >> 55 & 1 ? 38 : 37) & 1;

        w->pa = tbi ? va & ones(56) : va;
        if (w->pa >> 48) {
            cpu->fault.fsc = FSC_ADDR_SIZE;
            return false;
        }
        w->lg_size = 12;
        w->r = w->w = w->x = w->global = true;
        w->normal = acc == ACC_FETCH;
        w->attr = acc == ACC_FETCH ? 0xff : 0;
    }
    if (stage2_enabled(cpu, idx)) {
        struct walk w2 = { 0 };

        if (!walk_stage2(cpu, w->pa, acc, &w2))
            return false;
        w->pa = w2.pa;
        w->r &= w2.r;
        /* Leave writes uncached until one happens, for the dirty state. */
        w->w &= w2.w;
        w->x &= w2.x;
        w->normal &= w2.normal;
        if (w2.lg_size < w->lg_size)
            w->lg_size = w2.lg_size;
        w->global = false;
    }
    return true;
}

/*
 * Drop an ignored top byte, so that the TLB only holds canonical addresses and
 * invalidation by address finds them. Tagged pointers miss the inline lookup.
 */
static uint64_t canonical(const struct cpu *cpu, uint64_t va, enum mmu_idx idx)
{
    unsigned el = regime_el(idx);
    bool tbi = cpu->tcr[el] >> (el != 1 ? 20 : va >> 55 & 1 ? 38 : 37) & 1;

    if (!tbi)
        return va;
    return el == 1 ? (uint64_t)sext(va, 56) : va & ones(56);
}

struct tlb_entry *mmu_lookup(struct cpu *cpu, uint64_t va, enum access acc, enum mmu_idx idx)
{
    uint64_t page = canonical(cpu, va, idx) & ~PAGE_MASK_4K;
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];
    struct walk w = { 0 };

    if ((acc == ACC_READ ? e->tag_r : acc == ACC_WRITE ? e->tag_w : e->tag_x) == page)
        return e;
    if (!translate(cpu, va, acc, idx, &w))
        return NULL;
    w.pa &= ~PAGE_MASK_4K;
    e->tag_r = w.r ? page : TLB_INVALID;
    e->tag_w = w.w && !w.clean ? page : TLB_INVALID;
    e->tag_x = w.x ? page : TLB_INVALID;
    if (!(cpu->sctlr[regime_el(idx)] & SCTLR_M)) {
        /* With the MMU off, fetches are Normal but data is Device. */
        if (acc == ACC_FETCH)
            e->tag_r = e->tag_w = TLB_INVALID;
        else
            e->tag_x = TLB_INVALID;
    }
    e->pa = w.pa;
    e->host = bus_ram_ptr(cpu->bus, w.pa, 4096);
    e->normal = w.normal;
    e->global = w.global;
    e->large = w.lg_size > 12;
    if (e->large)
        cpu->tlb_large[va >> 55 & 1] = true;
    return e;
}

static void drop(struct tlb_entry *e)
{
    e->tag_r = e->tag_w = e->tag_x = TLB_INVALID;
}

void mmu_flush(struct cpu *cpu)
{
    for (unsigned i = 0; i < NUM_IDX; i++)
        for (unsigned j = 0; j < TLB_SIZE; j++)
            drop(&cpu->tlb[i][j]);
    cpu->tlb_large[0] = cpu->tlb_large[1] = false;
    cpu->fetch_va = TLB_INVALID;
}

void mmu_flush_nonglobal(struct cpu *cpu)
{
    for (unsigned i = 0; i <= IDX_EL1_PAN; i++)
        for (unsigned j = 0; j < TLB_SIZE; j++)
            if (!cpu->tlb[i][j].global)
                drop(&cpu->tlb[i][j]);
    cpu->fetch_va = TLB_INVALID;
}

void mmu_flush_va(struct cpu *cpu, uint64_t va)
{
    /* A block mapping may be cached as many 4K entries. */
    if (cpu->tlb_large[va >> 55 & 1]) {
        mmu_flush(cpu);
        return;
    }
    for (unsigned i = 0; i < NUM_IDX; i++)
        drop(&cpu->tlb[i][(va >> 12) & (TLB_SIZE - 1)]);
    cpu->fetch_va = TLB_INVALID;
}

static bool aligned_ok(struct cpu *cpu, const struct tlb_entry *e, uint64_t va, unsigned size,
                       enum mmu_idx idx, enum access acc)
{
    if (!(va & (size - 1)))
        return true;
    if (e->normal && !(cpu->sctlr[regime_el(idx)] & SCTLR_A))
        return true;
    set_fault(cpu, va, FSC_ALIGNMENT, acc);
    return false;
}

static bool bus_failed(struct cpu *cpu, uint64_t va, enum access acc)
{
    set_fault(cpu, va, FSC_EXTERNAL, acc);
    return false;
}

bool mem_load_slow(struct cpu *cpu, uint64_t va, unsigned size, void *out, enum mmu_idx idx)
{
    struct tlb_entry *e = mmu_lookup(cpu, va, ACC_READ, idx);
    unsigned off = va & PAGE_MASK_4K, first = 4096 - off;
    uint64_t v;

    if (!e || !aligned_ok(cpu, e, va, size, idx, ACC_READ))
        return false;
    if (off + size > 4096) {
        const uint8_t *host = e->host;

        if (!host)
            return bus_failed(cpu, va, ACC_READ);
        e = mmu_lookup(cpu, va + first, ACC_READ, idx);
        if (!e)
            return false;
        if (!e->host)
            return bus_failed(cpu, va + first, ACC_READ);
        memcpy(out, host + off, first);
        memcpy((uint8_t *)out + first, e->host, size - first);
        return true;
    }
    if (e->host) {
        memcpy(out, e->host + off, size);
        return true;
    }
    for (unsigned i = 0; i < size; i += 8) {
        unsigned n = size - i < 8 ? size : 8;

        if (!bus_read(cpu->bus, e->pa + off + i, n, &v))
            return bus_failed(cpu, va, ACC_READ);
        memcpy((uint8_t *)out + i, &v, n);
    }
    return true;
}

bool mem_store_slow(struct cpu *cpu, uint64_t va, unsigned size, const void *in,
                    enum mmu_idx idx)
{
    struct tlb_entry *e = mmu_lookup(cpu, va, ACC_WRITE, idx);
    unsigned off = va & PAGE_MASK_4K, first = 4096 - off;

    if (!e || !aligned_ok(cpu, e, va, size, idx, ACC_WRITE))
        return false;
    if (off + size > 4096) {
        uint8_t *host = e->host;

        if (!host)
            return bus_failed(cpu, va, ACC_WRITE);
        e = mmu_lookup(cpu, va + first, ACC_WRITE, idx);
        if (!e)
            return false;
        if (!e->host)
            return bus_failed(cpu, va + first, ACC_WRITE);
        memcpy(host + off, in, first);
        memcpy(e->host, (const uint8_t *)in + first, size - first);
        return true;
    }
    if (e->host) {
        memcpy(e->host + off, in, size);
        return true;
    }
    for (unsigned i = 0; i < size; i += 8) {
        unsigned n = size - i < 8 ? size : 8;
        uint64_t v = 0;

        memcpy(&v, (const uint8_t *)in + i, n);
        if (!bus_write(cpu->bus, e->pa + off + i, n, v))
            return bus_failed(cpu, va, ACC_WRITE);
    }
    return true;
}

uint64_t mmu_address_translate(struct cpu *cpu, uint64_t va, bool write, enum mmu_idx idx,
                               bool stage2)
{
    struct walk w = { 0 };
    uint64_t hcr = cpu->hcr;
    bool ok;

    if (!stage2)
        cpu->hcr &= ~HCR_VM;
    ok = translate(cpu, va, write ? ACC_WRITE : ACC_READ, idx, &w);
    cpu->hcr = hcr;
    if (!ok)
        return 1 | cpu->fault.fsc << 1 | (uint64_t)cpu->fault.s1ptw << 8 |
               (uint64_t)cpu->fault.stage2 << 9 | 1ull << 11;
    /* Attributes, shareability (outer for Device), NS and the address. */
    return (uint64_t)w.attr << 56 | 1ull << 11 | (w.normal ? 3ull : 2ull) << 7 |
           (w.pa & ones(48) & ~PAGE_MASK_4K);
}
