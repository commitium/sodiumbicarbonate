/* SVE loads, stores and prefetches. */
#include <stdlib.h>
#include <string.h>

#include "cpu/sve.h"
#include "mem/mmu.h"

/* What the name of an encoding says about an access. */
struct sve_access {
    enum { ELEMENTS, BROADCAST, QUADWORD, WHOLE_VECTOR, WHOLE_PREDICATE, PREFETCH } what;
    enum { BASE_IMM, BASE_REG, VECTOR_IMM, VECTOR_REG, BASE_VECTOR } address;
    enum { FAULTING, FIRST_FAULT, NON_FAULT } fault;
    bool store, sign;
    bool scaled, offsets32;         /* of BASE_VECTOR; 32-bit offsets are extended by "xs" */
    unsigned msz;                   /* log2 of the bytes in memory */
    int es;                         /* log2 of the bytes in the register, -1 for bits [22:21] */
    unsigned regs;
};

static unsigned size_letter(char c)
{
    return c == 'b' ? 0 : c == 'h' ? 1 : c == 'w' ? 2 : 3;
}

const struct sve_access *sve_parse_access(const char *name)
{
    struct sve_access *a = calloc(1, sizeof(*a));
    const char *form = strchr(name, '_') + 1, *p = name;

    if (!a)
        abort();
    if (!strncmp(name, "prf", 3)) {
        a->what = PREFETCH;
        a->address = strstr(form, "_br_") ? BASE_REG : BASE_IMM;
        return a;
    }
    a->store = *p == 's';
    p += 2;
    if (*p == 'r') {
        a->what = *form == 'z' ? WHOLE_VECTOR : WHOLE_PREDICATE;
        return a;
    }
    if (!strncmp(p, "ff", 2) || !strncmp(p, "nf", 2))
        a->fault = *p == 'f' ? FIRST_FAULT : NON_FAULT;
    p += strcspn(p, "1234");
    a->regs = (unsigned)(*p++ - '0');
    if (*p == 'r') {
        a->what = p[1] == 'q' ? QUADWORD : BROADCAST;
        p += p[1] == 'q' ? 2 : 1;
    }
    if (*p == 's') {
        a->sign = true;
        p++;
    }
    a->msz = size_letter(*p);

    form += strlen("z_p_");
    if (!strncmp(form, "bz", 2)) {
        a->address = BASE_VECTOR;
        a->scaled = !strstr(form, "unscaled");
        a->offsets32 = strstr(form, "x32") != NULL;
    } else if (!strncmp(form, "bi", 2)) {
        a->address = BASE_IMM;
    } else if (!strncmp(form, "br", 2)) {
        a->address = BASE_REG;
    } else {
        a->address = form[1] == 'i' ? VECTOR_IMM : VECTOR_REG;
    }
    form += strlen("bz_");
    if (*form == 's' && (form[1] == '_' || !form[1]))
        a->es = 2;
    else if (*form == 'd' && (form[1] == '_' || !form[1]))
        a->es = 3;
    else if (*form == 'u' || *form == 's')              /* such as u16 */
        a->es = form[1] == '8' ? 0 : form[1] == '1' ? 1 : form[1] == '3' ? 2 : 3;
    else
        a->es = !*form && a->msz < 3 ? -1 : (int)a->msz;
    return a;
}

/* LDR and STR of a whole register. */
static enum step_result whole(struct cpu *cpu, uint32_t insn, const struct sve_access *a)
{
    unsigned rn = bits(insn, 9, 5), size = a->what == WHOLE_VECTOR ? cpu->vl : cpu->vl / 8;
    void *reg = a->what == WHOLE_VECTOR ? (void *)&cpu->vr[bits(insn, 4, 0)]
                                        : (void *)&cpu->p[bits(insn, 3, 0)];
    uint64_t addr;
    int64_t offset = sext(bits(insn, 21, 16) << 3 | bits(insn, 12, 10), 9);

    if (!check_sp(cpu, rn))
        return STEP_TRAP;
    addr = reg_sp(cpu, rn) + (uint64_t)(offset * size);
    cpu->tag_unchecked = rn == 31;
    if (a->store ? !mem_store(cpu, addr, size, reg, cpu->idx)
                 : !mem_load(cpu, addr, size, reg, cpu->idx))
        return STEP_FAULT;
    return STEP_OK;
}

bool sve_can_store(struct cpu *cpu, const uint64_t *addr, uint64_t pg, unsigned es, unsigned size)
{
    for (unsigned i = 0; i < nels(cpu, es); i++) {
        uint64_t next_page = (addr[i] | 4095) + 1;

        if (!active(pg, es, i))
            continue;
        if (!mmu_lookup(cpu, addr[i], ACC_WRITE, cpu->idx) ||
            (addr[i] + size > next_page && !mmu_lookup(cpu, next_page, ACC_WRITE, cpu->idx)) ||
            !mem_check_tags(cpu, addr[i], size, true, cpu->idx))
            return false;
    }
    return true;
}

/*
 * Is this ordinary memory, where a load that may be suppressed is allowed? Any such load
 * may be, so an element that crosses into another page always is.
 */
static bool speculative_ok(struct cpu *cpu, uint64_t addr, unsigned size)
{
    const struct tlb_entry *e;

    if ((addr & 4095) + size > 4096)
        return false;
    e = mmu_lookup(cpu, addr, ACC_READ, cpu->idx);

    return e && e->normal && e->host;
}

enum step_result sve_memory(struct cpu *cpu, uint32_t insn, const struct sve_access *a)
{
    unsigned es = a->es < 0 ? bits(insn, 22, 21) : (unsigned)a->es, n = a->what == QUADWORD ? 16u >> es : nels(cpu, es);
    unsigned rn = bits(insn, 9, 5), rm = bits(insn, 20, 16), rt = bits(insn, 4, 0);
    uint64_t pg = pg3(cpu, insn) & element_mask(es), size = 1u << a->msz;
    int first = sve_first_active(a->what == QUADWORD ? pg & 0xffff : pg, es);
    uint64_t addr[MAX_VL], base = 0;
    union vreg data[4] = { 0 };

    if (a->address == BASE_REG && rm == 31 && a->fault != FIRST_FAULT)
        return STEP_UNDEF;
    if (a->what == PREFETCH)
        return STEP_OK;
    if (a->what == WHOLE_VECTOR || a->what == WHOLE_PREDICATE)
        return whole(cpu, insn, a);
    if (es < a->msz)
        return STEP_UNDEF;
    if (a->address != VECTOR_IMM && a->address != VECTOR_REG) {
        if (!check_sp(cpu, rn))
            return STEP_TRAP;
        base = reg_sp(cpu, rn);
    }
    cpu->tag_unchecked = a->address == BASE_IMM && rn == 31;

    if (a->what == BROADCAST) {
        uint64_t v = 0;

        if (first >= 0 && !mem_load(cpu, base + ((uint64_t)bits(insn, 21, 16) << a->msz), size, &v,
                                    cpu->idx))
            return STEP_FAULT;
        if (a->sign)
            v = (uint64_t)sext(v, 8 * size);
        for (unsigned i = 0; i < n; i++)
            put(&data[0], es, i, active(pg, es, i) ? v : 0);
        cpu->vr[rt] = data[0];
        return STEP_OK;
    }

    if (a->address == BASE_IMM)
        base += (uint64_t)(sext(bits(insn, 19, 16), 4) * (int64_t)(n * a->regs * size));
    else if (a->address == BASE_REG)
        base += reg_zr(cpu, rm) << a->msz;
    for (unsigned i = 0; i < n; i++) {
        uint64_t v;

        switch (a->address) {
        case BASE_IMM: case BASE_REG:
            addr[i] = base + i * a->regs * size;
            break;
        case VECTOR_IMM:
            addr[i] = el(&cpu->vr[rn], es, i) + ((uint64_t)rm << a->msz);
            break;
        case VECTOR_REG:
            addr[i] = el(&cpu->vr[rn], es, i) + reg_zr(cpu, rm);
            break;
        case BASE_VECTOR:
            v = el(&cpu->vr[rm], es, i);
            if (a->offsets32)
                v = bit(insn, a->store ? 14 : 22) ? (uint64_t)sext(v, 32) : (uint32_t)v;
            addr[i] = base + (v << (a->scaled ? a->msz : 0));
            break;
        }
    }

    if (a->store) {
        if (!sve_can_store(cpu, addr, pg, es, a->regs * size))
            return STEP_FAULT;
        for (unsigned i = 0; i < n; i++)
            for (unsigned r = 0; active(pg, es, i) && r < a->regs; r++) {
                uint64_t v = el(&cpu->vr[(rt + r) % 32], es, i);

                if (!mem_store(cpu, addr[i] + r * size, size, &v, cpu->idx))
                    return STEP_FAULT;
            }
        return STEP_OK;
    }

    for (unsigned i = 0; i < n; i++)
        for (unsigned r = 0; active(pg, es, i) && r < a->regs; r++) {
            bool must = a->fault == FAULTING || (a->fault == FIRST_FAULT && (int)i == first);
            uint64_t v = 0;

            if ((!must && !speculative_ok(cpu, addr[i], size)) ||
                !mem_load(cpu, addr[i] + r * size, size, &v, cpu->idx)) {
                if (must)
                    return STEP_FAULT;
                cpu->ffr &= ones(i << es);
                goto loaded;                    /* the other elements are zero */
            }
            put(&data[r], es, i, a->sign ? (uint64_t)sext(v, 8 * size) : v);
        }
loaded:
    if (a->what == QUADWORD)
        for (unsigned i = 2; i < nels(cpu, 3); i++)
            data[0].d[i] = data[0].d[i & 1];
    for (unsigned r = 0; r < a->regs; r++)
        cpu->vr[(rt + r) % 32] = data[r];
    return STEP_OK;
}
