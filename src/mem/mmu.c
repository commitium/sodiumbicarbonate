#include "mem/mmu.h"
#include "soc/machine.h"

#include "cpu/internal.h"

/* Result of a table walk. */
struct walk {
    uint64_t pa;
    unsigned lg_size;
    bool r, w, x;
    bool normal, global, guarded, tagged;
    bool clean;             /* writable, but the dirty state is not yet set */
    uint8_t attr;           /* as in MAIR_ELx */
    uint8_t share;          /* 0 none, 2 outer, 3 inner */
    bool probe;             /* AT instruction: do not modify the tables */
    bool unaligned;         /* the access faults if the memory is Device */
    bool ipa_only;          /* stop after stage 1, except for the table reads */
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
static unsigned pa_bits(const struct cpu *cpu, unsigned ps)
{
    static const unsigned sizes[] = { 32, 36, 40, 42, 44, 48, 48, 48 };
    unsigned implemented = cpu->m->board->pa_bits;

    return sizes[ps & 7] < implemented ? sizes[ps & 7] : implemented;
}

/* Read a descriptor from RAM. Tables in device memory are not supported. */
static uint64_t *descriptor(struct cpu *cpu, uint64_t pa)
{
    return bus_ram_ptr(cpu->bus, pa & ~7ull, 8);
}

/* Set flags in a descriptor. False if somebody else has changed it. */
static bool update_descriptor(uint64_t *p, uint64_t old, uint64_t new)
{
    return old == new ||
           __atomic_compare_exchange_n(p, &old, new, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* Stage 2 MemAttr[3:0] in the format of MAIR_ELx, without FEAT_S2FWB. */
static uint8_t stage2_attr(unsigned a)
{
    static const uint8_t nibble[] = { 0, 0x4, 0xb, 0xf };

    return a < 4 ? (uint8_t)(a << 2) : (uint8_t)(nibble[a >> 2] << 4 | nibble[a & 3]);
}

/* The weaker cacheability of two inner or outer halves, with stage 1's hints. */
static unsigned combine_nibble(unsigned s1, unsigned s2)
{
    if (s1 == 4 || s2 == 4)
        return 4;
    if (!(s1 >> 2 & 1))             /* stage 1 is Write-Through */
        return s1;
    return s2 >> 2 == 2 ? 8 | (s1 & 3) : s1;
}

/* Combine the memory types of both stages into w. */
static void combine_attrs(const struct cpu *cpu, struct walk *w, uint64_t desc)
{
    unsigned a = desc >> 2 & 0xf, share = desc >> 8 & 3;
    bool device = w->attr >> 4 == 0;

    if (cpu->hcr & HCR_FWB) {
        a &= 7;
        if (a < 4)
            w->attr = device && w->attr < a << 2 ? w->attr : (uint8_t)(a << 2);
        else if (a == 6)            /* Write-Back whatever stage 1 says */
            w->attr = device || w->attr == 0x44 ? 0xff : w->attr | 0x44;
        else if (a != 7 && !device)
            w->attr = 0x44;
    } else {
        uint8_t s2 = stage2_attr(a);

        if (device || s2 >> 4 == 0)
            w->attr = !device ? s2 : s2 >> 4 || w->attr < s2 ? w->attr : s2;
        else
            w->attr = (uint8_t)(combine_nibble(w->attr >> 4, s2 >> 4) << 4 |
                                combine_nibble(w->attr & 0xf, s2 & 0xf));
    }
    w->normal = w->attr >> 4 != 0;
    if (!w->normal || w->attr == 0x44 || w->share == 2 || share == 2)
        w->share = 2;
    else
        w->share = w->share == 3 || share == 3 ? 3 : 0;
}

static bool walk_stage2(struct cpu *cpu, uint64_t ipa, enum access acc, bool user,
                        struct walk *w)
{
    uint64_t vtcr = cpu->vtcr, table, desc, *p, set_dirty = 0;
    unsigned t0sz = vtcr & 0x3f, tg = vtcr >> 14 & 3, sl0 = vtcr >> 6 & 3;
    unsigned gran = tg == 0 ? 12 : tg == 1 ? 16 : 14, stride = gran - 3;
    unsigned bits_in = 64 - t0sz, ps = pa_bits(cpu, vtcr >> 16 & 7), shift, xn;
    const struct walk before = *w;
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
        desc = __atomic_load_n(p, __ATOMIC_RELAXED);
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
    if (!(desc >> 10 & 1) && !(vtcr >> 21 & 1)) {
        cpu->fault.fsc = FSC_ACCESS + (unsigned)level;
        return false;
    }
    w->lg_size = shift;
    w->r = desc >> 6 & 1;
    w->w = desc >> 7 & 1;
    if (!w->w && (vtcr >> 22 & 1) && (desc >> 51 & 1) && acc == ACC_WRITE) {
        set_dirty = 1ull << 7;
        w->w = true;
    }
    xn = desc >> 53 & 3;            /* XN[1:0] with FEAT_XNX */
    w->x = user ? xn == 0 || xn == 1 : xn == 0 || xn == 3;
    combine_attrs(cpu, w, desc);
    if (w->unaligned && !w->normal) {       /* comes before permission faults */
        cpu->fault.fsc = FSC_ALIGNMENT;
        return false;
    }
    if (acc == ACC_WRITE ? !w->w : acc == ACC_FETCH ? !w->x : !w->r) {
        cpu->fault.fsc = FSC_PERMISSION + (unsigned)level;
        return false;
    }
    if (!w->probe && !update_descriptor(p, desc, desc | 1ull << 10 | set_dirty)) {  /* accessed, maybe dirty */
        *w = before;
        return walk_stage2(cpu, ipa, acc, user, w);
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
    bool uxn, pxn, user_ok, priv_w, set_af, set_dirty;
    uint64_t entry_ipa;
    const struct walk before = *w;
    const uint64_t whole = va;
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
    ps = pa_bits(cpu, (unsigned)(tcr >> (el == 1 ? 32 : 16)) & 7);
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
        addr = entry_ipa = table + ((va >> shift) & ones(stride)) * 8;
        if (s2) {
            struct walk w2 = { 0 };
            struct mem_fault saved = cpu->fault;

            cpu->fault.s1ptw = true;
            if (!walk_stage2(cpu, addr, ACC_READ, false, &w2))
                return false;
            cpu->fault = saved;
            addr = w2.pa;
        }
        p = descriptor(cpu, addr);
        if (!p) {
            cpu->fault.fsc = FSC_EXTERNAL_WALK + (unsigned)level;
            return false;
        }
        desc = __atomic_load_n(p, __ATOMIC_RELAXED);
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
    w->tagged = w->attr == 0xf0;        /* tagged Normal Write-Back */
    if (w->tagged)
        w->attr = 0xff;
    w->normal = w->attr >> 4 != 0;
    /* Device and Non-cacheable memory is always outer shareable. */
    w->share = !w->normal || w->attr == 0x44 ? 2 : desc >> 8 & 3;
    w->guarded = desc >> 50 & 1;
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
    if (w->unaligned && !w->normal) {       /* comes before permission faults */
        cpu->fault.fsc = FSC_ALIGNMENT;
        return false;
    }
    if (acc == ACC_WRITE ? !w->w : acc == ACC_FETCH ? !w->x : !w->r) {
        cpu->fault.fsc = FSC_PERMISSION + (unsigned)level;
        return false;
    }
    if (w->probe)
        return true;
    set_af = !(desc >> 10 & 1);
    set_dirty = w->clean && acc == ACC_WRITE;
    if (s2 && (set_af || set_dirty)) {
        struct walk w2 = { 0 };             /* the update is a write */
        struct mem_fault saved = cpu->fault;

        cpu->fault.s1ptw = true;
        if (!walk_stage2(cpu, entry_ipa, ACC_WRITE, false, &w2))
            return false;
        cpu->fault = saved;
    }
    if (!update_descriptor(p, desc, (desc | (uint64_t)set_af << 10) & ~((uint64_t)set_dirty << 7))) {
        *w = before;
        return walk_stage1(cpu, whole, acc, idx, w);
    }
    if (set_dirty)
        w->clean = false;               /* it is recorded as dirty now */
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
        if (w->pa >> cpu->m->board->pa_bits) {
            cpu->fault.fsc = FSC_ADDR_SIZE;
            return false;
        }
        w->lg_size = 12;
        w->r = w->w = w->x = w->global = true;
        w->normal = acc == ACC_FETCH;
        w->attr = acc == ACC_FETCH ? 0xff : 0;
        w->share = 2;
    }
    if (w->unaligned && !w->normal) {
        cpu->fault.fsc = FSC_ALIGNMENT;
        return false;
    }
    if (stage2_enabled(cpu, idx) && !w->ipa_only) {
        struct walk w2 = { .probe = w->probe, .unaligned = w->unaligned,
                           .attr = w->attr, .share = w->share };

        if (!walk_stage2(cpu, w->pa, acc, idx == IDX_EL0, &w2))
            return false;
        w->pa = w2.pa;
        w->r &= w2.r;
        /* Leave writes uncached until one happens, for the dirty state. */
        w->w &= w2.w;
        w->x &= w2.x;
        w->normal = w2.normal;
        w->attr = w2.attr;
        w->tagged &= w2.attr == 0xff;
        w->share = w2.share;
        w->global = false;
    }
    return true;
}

/* What failed tag checks do: 0 nothing, 1 fault, 2 set a flag, 3 fault on reads only. */
static unsigned tag_check_mode(const struct cpu *cpu, enum mmu_idx idx)
{
    return cpu->sctlr[regime_el(idx)] >> (idx == IDX_EL0 ? 38 : 40) & 3;
}

static uint8_t *tags_at(struct cpu *cpu, const struct tlb_entry *e, uint64_t va)
{
    return &cpu->bus->tags[(((uint64_t)e->frame << 12) + (va & PAGE_MASK_4K) - cpu->bus->ram_base) / 16];
}

/* Compare the tag in va with those of the bytes it leads to, all in one page. */
static bool tags_match(struct cpu *cpu, const struct tlb_entry *e, uint64_t va, unsigned size,
                       enum access acc, enum mmu_idx idx)
{
    unsigned el = regime_el(idx), upper = va >> 55 & 1, mode = tag_check_mode(cpu, idx);
    unsigned tag = va >> 56 & 15, level = idx == IDX_EL0 ? 0 : el;
    uint64_t tcr = cpu->tcr[el];
    const uint8_t *tags;

    if (!e->tagged || !e->host || cpu->tag_unchecked || cpu->tco || !mode ||
        !mte_enabled(cpu, level) || !(tcr >> (el != 1 ? 20 : upper ? 38 : 37) & 1))
        return true;
    if ((tcr >> (el != 1 ? 30 : upper ? 58 : 57) & 1) && tag == (el == 1 && upper ? 15 : 0))
        return true;                    /* TCMA: this tag matches everything */
    tags = tags_at(cpu, e, va);
    for (unsigned i = 0; i <= ((va & 15) + size - 1) / 16; i++) {
        if (tags[i] == tag)
            continue;
        if (mode == 2 || (mode == 3 && acc == ACC_WRITE)) {
            cpu->tfsr[level] |= 1ull << (el == 1 ? upper : 0);
            return true;
        }
        set_fault(cpu, i ? (va & ~15ull) + 16 * i : va, FSC_TAG, acc);
        return false;
    }
    return true;
}

static bool top_byte_ignored(const struct cpu *cpu, uint64_t va, enum mmu_idx idx)
{
    unsigned el = regime_el(idx);

    return cpu->tcr[el] >> (el != 1 ? 20 : va >> 55 & 1 ? 38 : 37) & 1;
}

/* Drop an ignored top byte. */
static uint64_t canonical(const struct cpu *cpu, uint64_t va, enum mmu_idx idx)
{
    if (!top_byte_ignored(cpu, va, idx))
        return va;
    return regime_el(idx) == 1 ? (uint64_t)sext(va, 56) : va & ones(56);
}

static void retag(uint64_t *tag, uint64_t page)
{
    if (*tag != TLB_INVALID)
        *tag = page | (*tag & (TLB_CHECKED | TLB_DEVICE | TLB_OTHER_CHECK));
}

static bool allows(const struct tlb_entry *e, uint64_t page, enum access acc, bool unaligned)
{
    return e->page == page && (e->normal || !unaligned) &&
           (acc == ACC_READ ? e->tag_r : acc == ACC_WRITE ? e->tag_w : e->tag_x) != TLB_INVALID;
}

/* The inline lookups expect the page as it was last addressed, perhaps with another top byte. */
static void set_addressed(struct tlb_entry *e, uint64_t addressed)
{
    retag(&e->tag_r, addressed);
    retag(&e->tag_w, addressed);
    retag(&e->tag_x, addressed);
    e->addend = (uintptr_t)e->host - addressed;
}

/* Note in the tags if accesses may need tag checks. The second level does not know. */
static void set_checked(const struct cpu *cpu, struct tlb_entry *e, uint64_t va, enum mmu_idx idx)
{
    uint64_t check = regime_el(idx) == 1 ? TLB_CHECKED : TLB_CHECKED | TLB_OTHER_CHECK;

    if (!e->tagged || !tag_check_mode(cpu, idx) || !top_byte_ignored(cpu, va, idx))
        return;
    if (e->tag_r != TLB_INVALID)
        e->tag_r |= check;
    if (e->tag_w != TLB_INVALID)
        e->tag_w |= check;
}

static uint16_t current_asid(const struct cpu *cpu)
{
    uint64_t tcr = cpu->tcr[1], ttbr = tcr >> 22 & 1 ? cpu->ttbr1[1] : cpu->ttbr0[1];

    return (uint16_t)(ttbr >> 48 & (tcr >> 36 & 1 ? 0xffff : 0xff));
}

static struct tlb2_entry *tlb2_set(struct cpu *cpu, uint64_t page, enum mmu_idx idx)
{
    return cpu->tlb2[((page >> 12) + (unsigned)idx * 341) % TLB2_SETS];
}

static unsigned *generation_of(struct cpu *cpu, const struct tlb_entry *e)
{
    return &cpu->tlb2_generation[e->global + 2 * (e->lg_size > 12)];
}

static struct tlb2_entry *tlb2_find(struct cpu *cpu, uint64_t page, enum mmu_idx idx, uint16_t asid)
{
    struct tlb2_entry *set = tlb2_set(cpu, page, idx);

    for (unsigned i = 0; i < TLB2_WAYS; i++)
        if (set[i].e.page == page && set[i].idx == idx && set[i].generation == *generation_of(cpu, &set[i].e) &&
            (set[i].e.global || set[i].asid == asid))
            return &set[i];
    return NULL;
}

static struct tlb_entry *lookup(struct cpu *cpu, uint64_t va, enum access acc,
                                enum mmu_idx idx, bool unaligned)
{
    uint64_t page = canonical(cpu, va, idx) & ~PAGE_MASK_4K, addressed = va & ~PAGE_MASK_4K;
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];
    struct walk w = { .unaligned = unaligned };
    uint16_t asid = current_asid(cpu);
    struct tlb2_entry *second;

    if (allows(e, page, acc, unaligned)) {
        set_addressed(e, addressed);
        return e;
    }
    second = tlb2_find(cpu, page, idx, asid);
    cpu->tlb_used |= 1u << idx;
    if (second && allows(&second->e, page, acc, unaligned)) {
        *e = second->e;
        set_addressed(e, addressed);
        set_checked(cpu, e, va, idx);
        if (e->lg_size > 12)
            cpu->tlb_large[va >> 55 & 1] = true;
        return e;
    }
    if (!translate(cpu, va, acc, idx, &w))
        return NULL;
    w.pa &= ~PAGE_MASK_4K;
    e->page = page;
    e->tag_r = w.r ? addressed : TLB_INVALID;
    e->tag_w = w.w && !w.clean ? addressed : TLB_INVALID;
    e->tag_x = w.x ? addressed : TLB_INVALID;
    if (!(cpu->sctlr[regime_el(idx)] & SCTLR_M)) {
        /* With the MMU off, fetches are Normal but data is Device. */
        if (acc == ACC_FETCH)
            e->tag_r = e->tag_w = TLB_INVALID;
        else
            e->tag_x = TLB_INVALID;
    }
    e->tagged = w.tagged;
    e->frame = w.pa >> 12;
    e->host = bus_ram_ptr(cpu->bus, w.pa, 4096);
    e->addend = (uintptr_t)e->host - addressed;
    e->code = NULL;
    if (!e->host) {
        if (e->tag_r != TLB_INVALID)
            e->tag_r |= TLB_DEVICE;
        if (e->tag_w != TLB_INVALID)
            e->tag_w |= TLB_DEVICE;
    }
    e->normal = w.normal;
    e->global = w.global;
    e->guarded = w.guarded;
    e->lg_size = w.lg_size & 63;
    if (e->lg_size > 12)
        cpu->tlb_large[va >> 55 & 1] = cpu->tlb2_large[va >> 55 & 1] = true;
    if (!second)
        second = &tlb2_set(cpu, page, idx)[cpu->tlb2_next++ % TLB2_WAYS];
    *second = (struct tlb2_entry){ .e = *e, .idx = (uint8_t)idx, .asid = asid,
                                   .generation = *generation_of(cpu, e) };
    set_checked(cpu, e, va, idx);
    return e;
}

struct tlb_entry *mmu_lookup(struct cpu *cpu, uint64_t va, enum access acc, enum mmu_idx idx)
{
    return lookup(cpu, va, acc, idx, false);
}

static void drop(struct tlb_entry *e)
{
    e->tag_r = e->tag_w = e->tag_x = e->page = TLB_INVALID;
}

/* Empty the first level for one context, which it often is already. */
static void drop_context(struct cpu *cpu, unsigned idx)
{
    if (!(cpu->tlb_used >> idx & 1))
        return;
    for (unsigned j = 0; j < TLB_SIZE; j++)
        drop(&cpu->tlb[idx][j]);
    cpu->tlb_used &= ~(1u << idx);
}

void mmu_flush(struct cpu *cpu)
{
    for (unsigned i = 0; i < NUM_IDX; i++)
        drop_context(cpu, i);
    cpu->tlb_large[0] = cpu->tlb_large[1] = cpu->tlb2_large[0] = cpu->tlb2_large[1] = false;
    for (unsigned i = 0; i < 4; i++)
        cpu->tlb2_generation[i]++;
    cpu->fetch_va = TLB_INVALID;
}

void mmu_switch_space(struct cpu *cpu)
{
    for (unsigned i = 0; i <= IDX_EL1_PAN; i++)
        for (unsigned j = 0; (cpu->tlb_used >> i & 1) && j < TLB_SIZE; j++)
            if (!cpu->tlb[i][j].global)
                drop(&cpu->tlb[i][j]);
    cpu->fetch_va = TLB_INVALID;
}

void mmu_tag_checks_changed(struct cpu *cpu, enum mmu_idx idx)
{
    drop_context(cpu, idx);
    cpu->fetch_va = TLB_INVALID;
}

/* Is any of these pages in the entry's block? */
static bool overlaps(const struct tlb_entry *e, uint64_t va, unsigned pages)
{
    uint64_t block = (e->page & ones(56)) >> e->lg_size;

    va &= ones(56);
    return block >= va >> e->lg_size && block <= (va + 4096ull * pages - 1) >> e->lg_size;
}

void mmu_flush_request(struct cpu *cpu, uint64_t request)
{
    unsigned pages = request & PAGE_MASK_4K, half = request >> 55 & 1;
    uint64_t va = request & ~PAGE_MASK_4K;
    bool scan = cpu->tlb_large[half] || pages >= TLB_SIZE;      /* a block may be there as many pages */

    if (request == FLUSH_NONGLOBAL) {
        mmu_switch_space(cpu);
        cpu->tlb2_generation[0]++;
        cpu->tlb2_generation[2]++;
        return;
    }
    cpu->fetch_va = TLB_INVALID;
    if (scan)
        cpu->tlb_large[half] = false;
    for (unsigned i = 0; i < NUM_IDX; i++) {
        if (!(cpu->tlb_used >> i & 1))
            continue;
        if (scan) {
            for (unsigned j = 0; j < TLB_SIZE; j++) {
                struct tlb_entry *e = &cpu->tlb[i][j];

                if (e->page == TLB_INVALID)
                    continue;
                if (overlaps(e, va, pages))
                    drop(e);
                else if (e->lg_size > 12 && (e->page >> 55 & 1) == half)
                    cpu->tlb_large[half] = true;
            }
        } else {
            for (unsigned j = 0; j < pages; j++)
                drop(&cpu->tlb[i][((va >> 12) + j) & (TLB_SIZE - 1)]);
        }
    }
    if (cpu->tlb2_large[half] || pages > 256) {
        cpu->tlb2_generation[2]++;
        cpu->tlb2_generation[3]++;
        cpu->tlb2_large[0] = cpu->tlb2_large[1] = false;
    }
    if (pages > 256) {
        cpu->tlb2_generation[0]++;
        cpu->tlb2_generation[1]++;
        return;
    }
    for (unsigned i = 0; i < NUM_IDX; i++)
        for (unsigned j = 0; j < pages; j++) {
            struct tlb2_entry *set = tlb2_set(cpu, va + 4096ull * j, i);

            for (unsigned k = 0; k < TLB2_WAYS; k++)
                if (!((set[k].e.page ^ (va + 4096ull * j)) & ones(56)))
                    set[k].e.page = TLB_INVALID;
        }
}

void mmu_serve_flush(struct cpu *cpu)
{
    pthread_spin_lock(&cpu->flush_lock);
    if (cpu->nflush > FLUSH_MAX)
        mmu_flush(cpu);
    else
        for (unsigned i = 0; i < cpu->nflush; i++)
            mmu_flush_request(cpu, cpu->flush[i]);
    cpu->nflush = 0;
    cpu_set_line(cpu, LINE_FLUSH, false);       /* last: the others wait for this */
    pthread_spin_unlock(&cpu->flush_lock);
}

static bool misaligned(struct cpu *cpu, uint64_t va, enum access acc)
{
    set_fault(cpu, va, FSC_ALIGNMENT, acc);
    return false;
}

/* SCTLR_ELx.A makes every unaligned access fault, before translation. */
static bool alignment_checked(const struct cpu *cpu, uint64_t va, unsigned size,
                              enum mmu_idx idx)
{
    return (va & (size - 1)) && (cpu->sctlr[regime_el(idx)] & SCTLR_A);
}

uint64_t mmu_branch_target(const struct cpu *cpu, uint64_t va)
{
    uint64_t top = va >> 55;

    return top == 0 || top == 0x1ff ? va : canonical(cpu, va, cpu->idx);
}

static bool bus_failed(struct cpu *cpu, uint64_t va, enum access acc)
{
    set_fault(cpu, va, FSC_EXTERNAL, acc);
    return false;
}

bool mem_load_slow(struct cpu *cpu, uint64_t va, unsigned size, void *out, enum mmu_idx idx)
{
    struct tlb_entry *e;
    unsigned off = va & PAGE_MASK_4K, first = 4096 - off;
    uint64_t v;
    bool done;

    if (alignment_checked(cpu, va, size, idx))
        return misaligned(cpu, va, ACC_READ);
    e = lookup(cpu, va, ACC_READ, idx, (va & (size - 1)) != 0);
    if (!e)
        return false;
    if (off + size > 4096) {
        struct tlb_entry low = *e;
        const uint8_t *host = e->host;

        e = mmu_lookup(cpu, va + first, ACC_READ, idx);
        if (!e || !tags_match(cpu, &low, va, first, ACC_READ, idx) ||
            !tags_match(cpu, e, va + first, size - first, ACC_READ, idx))
            return false;
        if (!host)
            return bus_failed(cpu, va, ACC_READ);
        if (!e->host)
            return bus_failed(cpu, va + first, ACC_READ);
        memcpy(out, host + off, first);
        memcpy((uint8_t *)out + first, e->host, size - first);
        return true;
    }
    if (!tags_match(cpu, e, va, size, ACC_READ, idx))
        return false;
    if (e->host) {
        copy_from_ram(out, e->host + off, size);
        return true;
    }
    for (unsigned i = 0; i < size; i += 8) {
        unsigned n = size - i < 8 ? size : 8;

        machine_lock(cpu->m);
        cpu->bus->secure = cpu->secure;
        done = bus_read(cpu->bus, ((uint64_t)e->frame << 12) + off + i, n, &v);
        machine_unlock(cpu->m);
        if (!done)
            return bus_failed(cpu, va, ACC_READ);
        memcpy((uint8_t *)out + i, &v, n);
    }
    return true;
}

bool mem_store_slow(struct cpu *cpu, uint64_t va, unsigned size, const void *in,
                    enum mmu_idx idx)
{
    struct tlb_entry *e;
    unsigned off = va & PAGE_MASK_4K, first = 4096 - off;
    bool done;

    if (alignment_checked(cpu, va, size, idx))
        return misaligned(cpu, va, ACC_WRITE);
    e = lookup(cpu, va, ACC_WRITE, idx, (va & (size - 1)) != 0);
    if (!e)
        return false;
    if (off + size > 4096) {
        struct tlb_entry low = *e;
        uint8_t *host = e->host;

        e = mmu_lookup(cpu, va + first, ACC_WRITE, idx);
        if (!e || !tags_match(cpu, &low, va, first, ACC_WRITE, idx) ||
            !tags_match(cpu, e, va + first, size - first, ACC_WRITE, idx))
            return false;
        if (!host)
            return bus_failed(cpu, va, ACC_WRITE);
        if (!e->host)
            return bus_failed(cpu, va + first, ACC_WRITE);
        memcpy(host + off, in, first);
        memcpy(e->host, (const uint8_t *)in + first, size - first);
        return true;
    }
    if (!tags_match(cpu, e, va, size, ACC_WRITE, idx))
        return false;
    if (e->host) {
        copy_to_ram(e->host + off, in, size);
        return true;
    }
    for (unsigned i = 0; i < size; i += 8) {
        unsigned n = size - i < 8 ? size : 8;
        uint64_t v = 0;

        memcpy(&v, (const uint8_t *)in + i, n);
        machine_lock(cpu->m);
        cpu->bus->secure = cpu->secure;
        done = bus_write(cpu->bus, ((uint64_t)e->frame << 12) + off + i, n, v);
        machine_unlock(cpu->m);
        if (!done)
            return bus_failed(cpu, va, ACC_WRITE);
    }
    return true;
}

bool mem_tags_matter(const struct cpu *cpu, enum mmu_idx idx)
{
    return !cpu->tag_unchecked && !cpu->tco && tag_check_mode(cpu, idx);
}

bool mem_check_tags(struct cpu *cpu, uint64_t va, unsigned size, bool write, enum mmu_idx idx)
{
    enum access acc = write ? ACC_WRITE : ACC_READ;

    if (!mem_tags_matter(cpu, idx))
        return true;
    /* Translation and permission faults come first, wherever they are. */
    for (unsigned done = 0, n; done < size; done += n) {
        n = 4096 - ((va + done) & PAGE_MASK_4K);
        if (!mmu_lookup(cpu, va + done, acc, idx))
            return false;
    }
    for (unsigned done = 0, n; done < size; done += n) {
        struct tlb_entry *e = mmu_lookup(cpu, va + done, acc, idx);

        n = 4096 - ((va + done) & PAGE_MASK_4K);
        if (n > size - done)
            n = size - done;
        if (!e || !tags_match(cpu, e, va + done, n, acc, idx))
            return false;
    }
    return true;
}

bool mem_load_tag(struct cpu *cpu, uint64_t va, unsigned *tag, enum mmu_idx idx)
{
    struct tlb_entry *e = mmu_lookup(cpu, va, ACC_READ, idx);

    if (!e)
        return false;
    *tag = e->tagged && e->host ? *tags_at(cpu, e, va) : 0;
    return true;
}

bool mem_store_tag(struct cpu *cpu, uint64_t va, int tag, enum mmu_idx idx)
{
    struct tlb_entry *e = mmu_lookup(cpu, va, ACC_WRITE, idx);

    if (!e)
        return false;
    if (tag >= 0 && e->tagged && e->host)
        *tags_at(cpu, e, va) = (uint8_t)tag;
    return true;
}

/* Zero memory, 16 bytes at a time as other cores see it. */
static void zero_granules(uint8_t *p, unsigned size)
{
    static const uint8_t zeros[16];

    for (unsigned i = 0; i < size; i += 16)
        copy_to_ram(p + i, zeros, 16);
}

bool mem_fill_tagged(struct cpu *cpu, uint64_t va, unsigned size, int tag, bool zero, enum mmu_idx idx)
{
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];

    if ((va & 15) || (va & PAGE_MASK_4K) + size > 4096)
        return false;
    if ((e->tag_w & ~(TLB_CHECKED | TLB_OTHER_CHECK)) != (va & ~PAGE_MASK_4K)) {
        e = mmu_lookup(cpu, va, ACC_WRITE, idx);
        if (!e || !e->host)
            return false;
    }
    if (tag >= 0 && e->tagged)
        memset(tags_at(cpu, e, va), tag, size / 16);
    if (zero)
        zero_granules(e->host + (va & PAGE_MASK_4K), size);
    return true;
}

bool mem_zero(struct cpu *cpu, uint64_t va, unsigned size, enum mmu_idx idx)
{
    struct tlb_entry *e = &cpu->tlb[idx][(va >> 12) & (TLB_SIZE - 1)];
    uint8_t *p = e->host + (va & PAGE_MASK_4K);

    if (e->tag_w != (va & ~PAGE_MASK_4K)) {
        if (!(e->tag_w & TLB_CHECKED))
            return false;
        p = mem_checked(cpu, e, e->tag_w, va, size);
        if (!p)
            return false;
    }
    zero_granules(p, size);
    return true;
}

bool mmu_address_translate(struct cpu *cpu, uint64_t va, bool write, enum mmu_idx idx,
                           bool stage2, uint64_t *par)
{
    struct walk w = { .probe = true, .ipa_only = !stage2 };

    if (!translate(cpu, va, write ? ACC_WRITE : ACC_READ, idx, &w)) {
        const struct mem_fault *f = &cpu->fault;

        if (f->stage2 && f->s1ptw && cpu->el == 1) {
            /* The hypervisor has to map the table first. */
            cpu->fault.cache_op = true;
            return false;
        }
        *par = 1 | f->fsc << 1 | (uint64_t)f->s1ptw << 8 | (uint64_t)f->stage2 << 9 |
               1ull << 11;
        return true;
    }
    /* Attributes, address, NS and shareability. */
    *par = (uint64_t)(w.tagged ? 0xf0 : w.attr) << 56 | 1ull << 11 | 1ull << 9 | (uint64_t)w.share << 7 |
           (w.pa & ones(48) & ~PAGE_MASK_4K);
    return true;
}
