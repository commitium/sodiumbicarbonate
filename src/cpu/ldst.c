/* Loads, stores and atomics, for general and SIMD registers. */
#include "cpu/internal.h"
#include "mem/mmu.h"
#include "soc/machine.h"

bool check_sp(struct cpu *cpu, unsigned rn)
{
    unsigned el = cpu->el ? cpu->el : 1;

    if (rn != 31 || !(cpu->sp & 15) ||
        !(cpu->sctlr[el] & (cpu->el ? SCTLR_SA : SCTLR_SA0)))
        return true;
    trap(cpu, EC_SP_ALIGN, 0);
    return false;
}

static bool load(struct cpu *cpu, uint64_t addr, unsigned size, uint64_t *v)
{
    *v = 0;
    return mem_load(cpu, addr, size, v, cpu->idx);
}

static bool store(struct cpu *cpu, uint64_t addr, unsigned size, uint64_t v)
{
    return mem_store(cpu, addr, size, &v, cpu->idx);
}

/* With FEAT_LSE2, atomics may be unaligned inside a 16-byte granule. */
static bool atomic_aligned(struct cpu *cpu, uint64_t addr, unsigned size, bool write)
{
    if (!(addr & (size - 1)) || (addr & 15) + size <= 16)
        return true;
    cpu->fault = (struct mem_fault){ .va = addr, .fsc = FSC_ALIGNMENT, .write = write };
    return false;
}

/*
 * A failed tag check of an atomic counts as a read, because a read would have
 * failed too, but permission to write is checked before the tags are.
 */
static bool check_atomic_tags(struct cpu *cpu, uint64_t addr, unsigned size)
{
    return !mem_tags_matter(cpu, cpu->idx) ||
           (mmu_lookup(cpu, addr, ACC_READ, cpu->idx) &&
            mmu_lookup(cpu, addr, ACC_WRITE, cpu->idx) &&
            mem_check_tags(cpu, addr, size, false, cpu->idx));
}

/*
 * Find a place that an atomic instruction changes. It is NULL for devices, which only
 * see a read and a write.
 */
static bool writable(struct cpu *cpu, uint64_t addr, uint8_t **host)
{
    struct tlb_entry *e = mmu_lookup(cpu, addr, ACC_WRITE, cpu->idx);

    if (!e)
        return false;
    *host = e->host ? e->host + (addr & PAGE_MASK_4K) : NULL;
    return true;
}

/* Replace memory that still holds *old, or else put what it does hold there. */
static bool swap_if(uint8_t *host, unsigned bytes, uint64_t *old, uint64_t new)
{
    void *p = host;
    uint8_t v1 = (uint8_t)*old;
    uint16_t v2 = (uint16_t)*old;
    uint32_t v4 = (uint32_t)*old;
    bool done;

#define SWAP(type, v) \
    done = __atomic_compare_exchange_n((type *)p, &v, (type)new, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
    *old = v; \
    return done;
    switch (bytes) {
    case 1: SWAP(uint8_t, v1)
    case 2: SWAP(uint16_t, v2)
    case 4: SWAP(uint32_t, v4)
    default: SWAP(uint64_t, *old)
    }
#undef SWAP
}

/* The same for two registers. */
static bool swap_pair_if(uint8_t *host, unsigned bytes, uint64_t old[2], const uint64_t new[2])
{
    bool done;

    if (bytes == 4) {
        uint64_t both = (uint32_t)old[0] | old[1] << 32;

        done = swap_if(host, 8, &both, (uint32_t)new[0] | new[1] << 32);
        old[0] = (uint32_t)both;
        old[1] = both >> 32;
        return done;
    }
    __asm__ volatile("lock cmpxchg16b %1" : "=@ccz"(done), "+m"(*(unsigned __int128 *)(void *)host),
                     "+a"(old[0]), "+d"(old[1]) : "b"(new[0]), "c"(new[1]) : "memory");
    return done;
}

/* The two registers of a pair, at once if they are aligned as a whole. */
static bool load_pair(struct cpu *cpu, uint64_t addr, unsigned bytes, uint64_t v[2])
{
    uint64_t both[2] = { 0 };

    if (addr & (2 * bytes - 1))
        return load(cpu, addr, bytes, &v[0]) && load(cpu, addr + bytes, bytes, &v[1]);
    if (!mem_load(cpu, addr, 2 * bytes, both, cpu->idx))
        return false;
    v[0] = bytes == 4 ? (uint32_t)both[0] : both[0];
    v[1] = bytes == 4 ? both[0] >> 32 : both[1];
    return true;
}

/* Store-release: a later load-acquire must not come first, which this host allows. */
static void after_release(const struct cpu *cpu)
{
    if (cpu->m->threaded)
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static enum step_result ok(struct cpu *cpu)
{
    cpu->pc += 4;
    return STEP_OK;
}

static enum step_result literal(struct cpu *cpu, uint32_t insn)
{
    unsigned opc = bits(insn, 31, 30), rt = bits(insn, 4, 0);
    uint64_t addr = cpu->pc + (uint64_t)(sext(bits(insn, 23, 5), 19) * 4);
    uint64_t v;

    cpu->tag_unchecked = true;
    if (bit(insn, 26)) {
        union vreg r = { 0 };

        if (opc == 3)
            return STEP_UNDEF;
        if (!mem_load(cpu, addr, 4u << opc, &r, cpu->idx))
            return STEP_FAULT;
        set_v(cpu, rt, &r);
        return ok(cpu);
    }
    if (opc != 3) {     /* 3 is PRFM */
        if (!load(cpu, addr, opc == 1 ? 8 : 4, &v))
            return STEP_FAULT;
        if (opc == 2)
            v = (uint64_t)sext(v, 32);
        set_zr(cpu, rt, true, v);
    }
    return ok(cpu);
}

static enum step_result pair(struct cpu *cpu, uint32_t insn)
{
    unsigned opc = bits(insn, 31, 30), mode = bits(insn, 24, 23);
    bool is_load = bit(insn, 22), simd = bit(insn, 26);
    unsigned rt = bits(insn, 4, 0), rn = bits(insn, 9, 5), rt2 = bits(insn, 14, 10);
    bool ldpsw = opc == 1 && !simd;
    bool writeback = mode & 1;
    unsigned size = simd ? 4u << opc : opc == 2 ? 8 : 4;
    uint64_t offset = (uint64_t)sext(bits(insn, 21, 15), 7) * size;
    uint64_t base, addr;
    union vreg r1 = { 0 }, r2 = { 0 };

    if (ldpsw && !is_load && mode)
        return mte_store_pair(cpu, insn);
    /* There is no non-temporal LDPSW. */
    if (opc == 3 || (ldpsw && (!is_load || mode == 0)))
        return STEP_UNDEF;
    /* CONSTRAINED UNPREDICTABLE forms are treated as undefined. */
    if ((is_load && rt == rt2) ||
        (!simd && writeback && rn != 31 && (rt == rn || rt2 == rn)))
        return STEP_UNDEF;
    if (!check_sp(cpu, rn))
        return STEP_TRAP;

    base = reg_sp(cpu, rn);
    addr = mode == 1 ? base : base + offset;
    cpu->tag_unchecked = rn == 31 && !writeback;
    if (!mem_check_tags(cpu, addr, 2 * size, !is_load, cpu->idx))
        return STEP_FAULT;
    if (is_load) {
        if (!mem_load(cpu, addr, size, &r1, cpu->idx) ||
            !mem_load(cpu, addr + size, size, &r2, cpu->idx))
            return STEP_FAULT;
        if (simd) {
            set_v(cpu, rt, &r1);
            set_v(cpu, rt2, &r2);
        } else {
            set_zr(cpu, rt, true, ldpsw ? (uint64_t)sext(r1.d[0], 32) : r1.d[0]);
            set_zr(cpu, rt2, true, ldpsw ? (uint64_t)sext(r2.d[0], 32) : r2.d[0]);
        }
    } else {
        if (simd) {
            r1 = cpu->vr[rt];
            r2 = cpu->vr[rt2];
        } else {
            r1.d[0] = reg_zr(cpu, rt);
            r2.d[0] = reg_zr(cpu, rt2);
        }
        if (!mem_store(cpu, addr, size, &r1, cpu->idx) ||
            !mem_store(cpu, addr + size, size, &r2, cpu->idx))
            return STEP_FAULT;
    }
    if (writeback)
        set_sp(cpu, rn, true, base + offset);
    return ok(cpu);
}

/* Shared tail of the single-register forms: opc as in LDR/STR encodings. */
static enum step_result transfer(struct cpu *cpu, uint64_t addr, unsigned size, unsigned opc,
                                 unsigned rt, enum mmu_idx idx)
{
    unsigned bytes = 1u << size;
    uint64_t v = 0;

    if (opc == 0) {
        v = reg_zr(cpu, rt);
        return mem_store(cpu, addr, bytes, &v, idx) ? STEP_OK : STEP_FAULT;
    }
    if (!mem_load(cpu, addr, bytes, &v, idx))
        return STEP_FAULT;
    if (opc == 1)
        set_zr(cpu, rt, true, v);
    else                /* sign-extend to 64 or 32 bits */
        set_zr(cpu, rt, opc == 2, (uint64_t)sext(v, 8 * bytes));
    return STEP_OK;
}

static enum step_result atomic_op(struct cpu *cpu, uint32_t insn)
{
    unsigned size = bits(insn, 31, 30), bytes = 1u << size, width = 8 * bytes;
    unsigned rs = bits(insn, 20, 16), rn = bits(insn, 9, 5), rt = bits(insn, 4, 0);
    unsigned op = bits(insn, 15, 12);
    uint64_t addr, old, val, r;
    uint8_t *host;

    if (bit(insn, 26))
        return STEP_UNDEF;
    if (op == 0xc) {                            /* LDAPR */
        if (bits(insn, 23, 22) != 2 || rs != 31)
            return STEP_UNDEF;
    } else if (op > 8) {
        return STEP_UNDEF;
    }
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    addr = reg_sp(cpu, rn);
    if (!atomic_aligned(cpu, addr, bytes, op != 0xc) ||
        (op != 0xc && !check_atomic_tags(cpu, addr, bytes)) || !load(cpu, addr, bytes, &old))
        return STEP_FAULT;
    val = reg_zr(cpu, rs) & ones(width);
    if (op == 0xc) {
        set_zr(cpu, rt, true, old);
        return ok(cpu);
    }
    if (!writable(cpu, addr, &host))
        return STEP_FAULT;
again:
    switch (op) {
    case 0x0: r = old + val; break;
    case 0x1: r = old & ~val; break;
    case 0x2: r = old ^ val; break;
    case 0x3: r = old | val; break;
    case 0x4: r = sext(old, width) > sext(val, width) ? old : val; break;
    case 0x5: r = sext(old, width) < sext(val, width) ? old : val; break;
    case 0x6: r = old > val ? old : val; break;
    case 0x7: r = old < val ? old : val; break;
    default: r = val;                           /* SWP */
    }
    if (host) {
        if (!swap_if(host, bytes, &old, r))
            goto again;
    } else if (!store(cpu, addr, bytes, r)) {
        return STEP_FAULT;
    }
    set_zr(cpu, rt, true, old);
    return ok(cpu);
}

/* LDRAA, LDRAB */
static enum step_result load_authenticated(struct cpu *cpu, uint32_t insn)
{
    unsigned rn = bits(insn, 9, 5), rt = bits(insn, 4, 0);
    int64_t offset = sext(bit(insn, 22) << 9 | bits(insn, 20, 12), 10) * 8;
    bool writeback = bit(insn, 11);
    uint64_t addr, v;

    if ((insn & 0xff200400) != 0xf8200400)
        return STEP_UNDEF;
    if (writeback && rn == rt && rn != 31)      /* CONSTRAINED UNPREDICTABLE */
        return STEP_UNDEF;
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    addr = reg_sp(cpu, rn);
    if (!pauth_auth(cpu, &addr, 0, bit(insn, 23) ? PAUTH_DB : PAUTH_DA))
        return STEP_TRAP;
    addr += (uint64_t)offset;
    cpu->tag_unchecked = rn == 31 && !writeback;
    if (!load(cpu, addr, 8, &v))
        return STEP_FAULT;
    if (writeback)
        set_sp(cpu, rn, true, addr);
    set_zr(cpu, rt, true, v);
    return ok(cpu);
}

static enum step_result single(struct cpu *cpu, uint32_t insn)
{
    unsigned size = bits(insn, 31, 30), opc = bits(insn, 23, 22);
    unsigned rt = bits(insn, 4, 0), rn = bits(insn, 9, 5), scale = size;
    bool simd = bit(insn, 26);
    bool writeback = false, post = false, prefetch_ok = true;
    enum mmu_idx idx = cpu->idx;
    uint64_t base, offset, addr;

    if (simd && (opc & 2)) {
        if (size)
            return STEP_UNDEF;
        scale = 4;
    }
    cpu->tag_unchecked = rn == 31;
    if (bit(insn, 24)) {                        /* unsigned scaled immediate */
        offset = (uint64_t)bits(insn, 21, 10) << scale;
    } else if (!bit(insn, 21)) {                /* signed 9-bit immediate */
        unsigned type = bits(insn, 11, 10);

        offset = (uint64_t)sext(bits(insn, 20, 12), 9);
        if (type == 2) {                        /* LDTR, STTR */
            if (simd)
                return STEP_UNDEF;
            if (cpu->el == 1 && !cpu->uao)
                idx = IDX_EL0;
        }
        writeback = type & 1;
        cpu->tag_unchecked &= !writeback;
        post = type == 1;
        prefetch_ok = type == 0;                /* PRFUM */
    } else if (bits(insn, 11, 10) == 2) {       /* register offset */
        unsigned option = bits(insn, 15, 13);
        uint64_t m = reg_zr(cpu, bits(insn, 20, 16));

        if (!(option & 2))
            return STEP_UNDEF;
        if (!(option & 1))                      /* UXTW or SXTW */
            m = option & 4 ? (uint64_t)sext(m, 32) : (uint32_t)m;
        offset = m << (bit(insn, 12) ? scale : 0);
        cpu->tag_unchecked = false;
    } else if (bits(insn, 11, 10) == 0) {
        return atomic_op(cpu, insn);
    } else {
        return load_authenticated(cpu, insn);
    }

    if (!simd) {
        if (size == 3 && opc == 2)              /* prefetch: a hint */
            return prefetch_ok ? ok(cpu) : STEP_UNDEF;
        if (opc == 3 && size >= 2)
            return STEP_UNDEF;
        if (writeback && rn == rt && rn != 31)
            return STEP_UNDEF;
    }
    if (!check_sp(cpu, rn))
        return STEP_TRAP;

    base = reg_sp(cpu, rn);
    addr = post ? base : base + offset;
    if (simd) {
        union vreg r = { 0 };

        if (opc & 1) {
            if (!mem_load(cpu, addr, 1u << scale, &r, idx))
                return STEP_FAULT;
            set_v(cpu, rt, &r);
        } else if (!mem_store(cpu, addr, 1u << scale, &cpu->vr[rt], idx)) {
            return STEP_FAULT;
        }
    } else if (transfer(cpu, addr, size, opc, rt, idx) != STEP_OK) {
        return STEP_FAULT;
    }
    if (writeback)
        set_sp(cpu, rn, true, base + offset);
    return ok(cpu);
}

/* LDAPUR and STLUR families. */
static enum step_result rcpc_unscaled(struct cpu *cpu, uint32_t insn)
{
    unsigned size = bits(insn, 31, 30), opc = bits(insn, 23, 22), rn = bits(insn, 9, 5);
    uint64_t addr;

    if ((size == 3 && opc >= 2) || (size == 2 && opc == 3))
        return STEP_UNDEF;
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    addr = reg_sp(cpu, rn) + (uint64_t)sext(bits(insn, 20, 12), 9);
    cpu->tag_unchecked = rn == 31;
    if (!atomic_aligned(cpu, addr, 1u << size, opc == 0) ||
        transfer(cpu, addr, size, opc, bits(insn, 4, 0), cpu->idx) != STEP_OK)
        return STEP_FAULT;
    if (opc == 0)
        after_release(cpu);
    return ok(cpu);
}

static enum step_result compare_swap(struct cpu *cpu, uint32_t insn, bool is_pair)
{
    unsigned size = is_pair ? 2 + bit(insn, 30) : bits(insn, 31, 30);
    unsigned bytes = 1u << size, count = is_pair ? 2 : 1;
    unsigned rs = bits(insn, 20, 16), rn = bits(insn, 9, 5), rt = bits(insn, 4, 0);
    uint64_t addr, old[2] = { 0 }, wanted[2] = { 0 }, new[2] = { 0 };
    uint8_t *host;

    if (bits(insn, 14, 10) != 31 || (is_pair && ((rs | rt) & 1)))
        return STEP_UNDEF;
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    addr = reg_sp(cpu, rn);
    cpu->tag_unchecked = rn == 31;
    if (!atomic_aligned(cpu, addr, bytes * count, true) ||
        !check_atomic_tags(cpu, addr, bytes * count))
        return STEP_FAULT;
    for (unsigned i = 0; i < count; i++) {
        wanted[i] = reg_zr(cpu, rs + i) & ones(8 * bytes);
        new[i] = reg_zr(cpu, rt + i) & ones(8 * bytes);
    }
    if (is_pair ? !load_pair(cpu, addr, bytes, old) : !load(cpu, addr, bytes, &old[0]))
        return STEP_FAULT;
    while (old[0] == wanted[0] && old[1] == wanted[1]) {
        if (!writable(cpu, addr, &host))
            return STEP_FAULT;
        if (!host) {
            for (unsigned i = 0; i < count; i++)
                if (!store(cpu, addr + i * bytes, bytes, new[i]))
                    return STEP_FAULT;
            break;
        }
        if (is_pair ? swap_pair_if(host, bytes, old, new) : swap_if(host, bytes, &old[0], new[0]))
            break;
    }
    for (unsigned i = 0; i < count; i++)
        set_zr(cpu, rs + i, true, old[i]);
    return ok(cpu);
}

static enum step_result exclusive(struct cpu *cpu, uint32_t insn)
{
    unsigned size = bits(insn, 31, 30);
    bool o2 = bit(insn, 23), is_load = bit(insn, 22), o1 = bit(insn, 21);
    unsigned rs = bits(insn, 20, 16), rt2 = bits(insn, 14, 10);
    unsigned rn = bits(insn, 9, 5), rt = bits(insn, 4, 0);
    unsigned bytes = 1u << size, count = o1 ? 2 : 1;
    uint64_t addr, v[2] = { 0 };

    if (o2 && o1)
        return compare_swap(cpu, insn, false);
    if (o1 && size < 2)
        return compare_swap(cpu, insn, true);
    if (is_load && o1 && rt == rt2)
        return STEP_UNDEF;
    if (!is_load && !o2 && (rs == rt || (o1 && rs == rt2) || (rs == rn && rn != 31)))
        return STEP_UNDEF;                      /* CONSTRAINED UNPREDICTABLE */
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    addr = reg_sp(cpu, rn);
    cpu->tag_unchecked = rn == 31;
    if (!atomic_aligned(cpu, addr, bytes * count, !is_load))
        return STEP_FAULT;

    if (o2) {                                   /* LDAR, LDLAR, STLR, STLLR */
        if (transfer(cpu, addr, size, is_load, rt, cpu->idx) != STEP_OK)
            return STEP_FAULT;
        if (!is_load)
            after_release(cpu);
        return ok(cpu);
    }
    if (is_load) {
        if (o1 ? !load_pair(cpu, addr, bytes, v) : !load(cpu, addr, bytes, &v[0]))
            return STEP_FAULT;
        cpu->excl_valid = true;
        cpu->excl_addr = addr;
        cpu->excl_size = bytes * count;
        cpu->excl_val[0] = v[0];
        cpu->excl_val[1] = v[1];
        set_zr(cpu, rt, true, v[0]);
        if (o1)
            set_zr(cpu, rt2, true, v[1]);
        return ok(cpu);
    }
    /* Memory that changed and changed back is accepted, unlike on hardware. */
    bool pass = cpu->excl_valid && cpu->excl_addr == addr && cpu->excl_size == bytes * count;
    if (pass && !mem_check_tags(cpu, addr, bytes * count, true, cpu->idx))
        return STEP_FAULT;
    if (pass && (o1 ? !load_pair(cpu, addr, bytes, v) : !load(cpu, addr, bytes, &v[0])))
        return STEP_FAULT;
    pass = pass && v[0] == cpu->excl_val[0] && v[1] == cpu->excl_val[1];
    if (pass) {
        const uint64_t new[2] = { reg_zr(cpu, rt), o1 ? reg_zr(cpu, rt2) : 0 };
        uint8_t *host;

        if (!writable(cpu, addr, &host))
            return STEP_FAULT;
        if (host)
            pass = o1 ? swap_pair_if(host, bytes, v, new) : swap_if(host, bytes, &v[0], new[0]);
        else if (!store(cpu, addr, bytes, new[0]) || (o1 && !store(cpu, addr + bytes, bytes, new[1])))
            return STEP_FAULT;
    }
    cpu->excl_valid = false;
    set_zr(cpu, rs, false, !pass);
    return ok(cpu);
}

/* LD1-LD4, ST1-ST4 on whole registers. */
static enum step_result simd_multiple(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), is_load = bit(insn, 22), post = bit(insn, 23);
    unsigned rm = bits(insn, 20, 16), size = bits(insn, 11, 10);
    unsigned rn = bits(insn, 9, 5), rt = bits(insn, 4, 0);
    unsigned rpt, selem, bytes = 1u << size, elements = (q ? 16u : 8u) >> size;
    uint64_t base, addr;
    union vreg r[4] = { 0 };

    if (!post && rm)
        return STEP_UNDEF;
    switch (bits(insn, 15, 12)) {
    case 0x0: rpt = 1; selem = 4; break;
    case 0x2: rpt = 4; selem = 1; break;
    case 0x4: rpt = 1; selem = 3; break;
    case 0x6: rpt = 3; selem = 1; break;
    case 0x7: rpt = 1; selem = 1; break;
    case 0x8: rpt = 1; selem = 2; break;
    case 0xa: rpt = 2; selem = 1; break;
    default: return STEP_UNDEF;
    }
    if (size == 3 && !q && selem != 1)
        return STEP_UNDEF;
    if (cpu->sm)
        return sme_illegal(cpu);
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    base = addr = reg_sp(cpu, rn);
    cpu->tag_unchecked = rn == 31 && !post;
    if (!mem_check_tags(cpu, addr, rpt * selem * elements * bytes, !is_load, cpu->idx))
        return STEP_FAULT;
    if (!is_load)
        for (unsigned i = 0; i < rpt * selem; i++)
            r[i] = cpu->vr[(rt + i) % 32];
    for (unsigned k = 0; k < rpt; k++) {
        for (unsigned e = 0; e < elements; e++) {
            for (unsigned s = 0; s < selem; s++, addr += bytes) {
                uint8_t *p = &r[k + s].b[e * bytes];

                if (is_load ? !mem_load(cpu, addr, bytes, p, cpu->idx)
                            : !mem_store(cpu, addr, bytes, p, cpu->idx))
                    return STEP_FAULT;
            }
        }
    }
    if (is_load)
        for (unsigned i = 0; i < rpt * selem; i++)
            set_v(cpu, (rt + i) % 32, &r[i]);
    if (post)
        set_sp(cpu, rn, true, base + (rm == 31 ? addr - base : cpu->x[rm]));
    return ok(cpu);
}

/* LD1-LD4, ST1-ST4 on one lane, and LD1R-LD4R. */
static enum step_result simd_single(struct cpu *cpu, uint32_t insn)
{
    bool q = bit(insn, 30), is_load = bit(insn, 22), post = bit(insn, 23), s = bit(insn, 12);
    unsigned rm = bits(insn, 20, 16), op = bits(insn, 15, 13), size = bits(insn, 11, 10);
    unsigned rn = bits(insn, 9, 5), rt = bits(insn, 4, 0);
    unsigned selem = ((op & 1) << 1 | bit(insn, 21)) + 1, scale = op >> 1, index = 0, bytes;
    bool replicate = false;
    uint64_t base, addr;
    union vreg r[4];

    if (!post && rm)
        return STEP_UNDEF;
    switch (scale) {
    case 0: index = (unsigned)q << 3 | (unsigned)s << 2 | size; break;
    case 1:
        if (size & 1)
            return STEP_UNDEF;
        index = (unsigned)q << 2 | (unsigned)s << 1 | size >> 1;
        break;
    case 2:
        if (size & 2)
            return STEP_UNDEF;
        if (size == 0) {
            index = (unsigned)q << 1 | s;
        } else {
            if (s)
                return STEP_UNDEF;
            index = q;
            scale = 3;
        }
        break;
    default:
        if (!is_load || s)
            return STEP_UNDEF;
        scale = size;
        replicate = true;
    }
    if (cpu->sm)
        return sme_illegal(cpu);
    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    bytes = 1u << scale;
    base = addr = reg_sp(cpu, rn);
    cpu->tag_unchecked = rn == 31 && !post;
    if (!mem_check_tags(cpu, addr, selem * bytes, !is_load, cpu->idx))
        return STEP_FAULT;
    for (unsigned i = 0; i < selem; i++, addr += bytes) {
        r[i] = cpu->vr[(rt + i) % 32];
        if (replicate) {
            uint8_t e[8];

            if (!mem_load(cpu, addr, bytes, e, cpu->idx))
                return STEP_FAULT;
            r[i] = (union vreg){ 0 };
            for (unsigned k = 0; k < (q ? 16 : 8); k++)
                r[i].b[k] = e[k % bytes];
        } else if (is_load ? !mem_load(cpu, addr, bytes, &r[i].b[index * bytes], cpu->idx)
                           : !mem_store(cpu, addr, bytes, &r[i].b[index * bytes], cpu->idx)) {
            return STEP_FAULT;
        }
    }
    if (is_load)
        for (unsigned i = 0; i < selem; i++)
            set_v(cpu, (rt + i) % 32, &r[i]);
    if (post)
        set_sp(cpu, rn, true, base + (rm == 31 ? addr - base : cpu->x[rm]));
    return ok(cpu);
}

enum step_result exec_ldst(struct cpu *cpu, uint32_t insn)
{
    if ((insn & 0x3b000000) == 0x18000000)
        return literal(cpu, insn);
    if ((insn & 0x3a000000) == 0x28000000)
        return pair(cpu, insn);
    if ((insn & 0x3a000000) == 0x38000000)
        return single(cpu, insn);
    if ((insn & 0x3f000000) == 0x08000000)
        return exclusive(cpu, insn);
    if ((insn & 0xff200000) == 0xd9200000)
        return mte_load_store(cpu, insn);
    if ((insn & 0x3f200c00) == 0x19000000)
        return rcpc_unscaled(cpu, insn);
    if ((insn & 0xbf200000) == 0x0c000000)
        return simd_multiple(cpu, insn);
    if ((insn & 0xbf000000) == 0x0d000000)
        return simd_single(cpu, insn);
    return STEP_UNDEF;
}
