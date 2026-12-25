/*
 * Pointer authentication (FEAT_PAuth2, FEAT_FPACCOMBINE) with the QARMA3
 * algorithm, FEAT_PACQARMA3. Structure and names follow the Arm ARM.
 */
#include "cpu/internal.h"
#include "soc/machine.h"

#define ROUNDS 2                /* QARMA3; QARMA5 has 4 and another S-box */
#define ALPHA 0xc0ac29b7c97c50ddull

static unsigned nibble(uint64_t v, unsigned i)
{
    return v >> (4 * i) & 0xf;
}

/* Output nibble i is input nibble map[i]. */
static uint64_t shuffle(uint64_t v, const uint8_t map[16])
{
    uint64_t r = 0;

    for (unsigned i = 0; i < 16; i++)
        r |= (uint64_t)nibble(v, map[i]) << (4 * i);
    return r;
}

static uint64_t cell_shuffle(uint64_t v)
{
    static const uint8_t map[16] = { 13, 6, 11, 0, 7, 12, 1, 10, 8, 3, 14, 5, 2, 9, 4, 15 };

    return shuffle(v, map);
}

static uint64_t cell_inv_shuffle(uint64_t v)
{
    static const uint8_t map[16] = { 3, 6, 12, 9, 14, 11, 1, 4, 8, 13, 7, 2, 5, 0, 10, 15 };

    return shuffle(v, map);
}

/* An involution, so it is its own inverse. */
static uint64_t substitute(uint64_t v)
{
    static const uint8_t box[16] = { 10, 13, 14, 6, 15, 7, 3, 5, 9, 8, 0, 12, 11, 1, 2, 4 };
    uint64_t r = 0;

    for (unsigned i = 0; i < 16; i++)
        r |= (uint64_t)box[nibble(v, i)] << (4 * i);
    return r;
}

static unsigned rotate_cell(unsigned cell, unsigned n)
{
    return (cell << n | cell >> (4 - n)) & 0xf;
}

static uint64_t multiply(uint64_t v)
{
    uint64_t r = 0;

    for (unsigned i = 0; i < 4; i++) {
        unsigned a = nibble(v, i), b = nibble(v, i + 4), c = nibble(v, i + 8), d = nibble(v, i + 12);

        r |= (uint64_t)(rotate_cell(c, 1) ^ rotate_cell(b, 2) ^ rotate_cell(a, 1)) << (4 * i + 48);
        r |= (uint64_t)(rotate_cell(d, 1) ^ rotate_cell(b, 1) ^ rotate_cell(a, 2)) << (4 * i + 32);
        r |= (uint64_t)(rotate_cell(d, 2) ^ rotate_cell(c, 1) ^ rotate_cell(a, 1)) << (4 * i + 16);
        r |= (uint64_t)(rotate_cell(d, 1) ^ rotate_cell(c, 2) ^ rotate_cell(b, 1)) << (4 * i);
    }
    return r;
}

static const uint8_t tweak_map[16] = { 4, 5, 6, 7, 11, 2, 3, 8, 12, 13, 14, 15, 0, 1, 10, 9 };
static const uint16_t tweak_rotated = 1 << 2 | 1 << 4 | 1 << 7 | 1 << 11 | 1 << 12 | 1 << 14 | 1 << 15;

static uint64_t tweak_shuffle(uint64_t v)
{
    uint64_t r = 0;

    for (unsigned i = 0; i < 16; i++) {
        unsigned cell = nibble(v, tweak_map[i]);

        if (tweak_rotated >> i & 1)
            cell = cell >> 1 | ((cell ^ cell >> 1) & 1) << 3;
        r |= (uint64_t)cell << (4 * i);
    }
    return r;
}

static uint64_t tweak_inv_shuffle(uint64_t v)
{
    uint64_t r = 0;

    for (unsigned i = 0; i < 16; i++) {
        unsigned cell = nibble(v, i);

        if (tweak_rotated >> i & 1)
            cell = (cell << 1 & 0xf) | ((cell ^ cell >> 3) & 1);
        r |= (uint64_t)cell << (4 * tweak_map[i]);
    }
    return r;
}

static uint64_t qarma3(uint64_t data, uint64_t modifier, struct pauth_key key)
{
    static const uint64_t rc[] = { 0, 0x13198a2e03707344ull, 0xa4093822299f31d0ull };
    uint64_t k0 = key.hi, k1 = key.lo, tweak = modifier, v = data ^ k0;
    uint64_t modk0 = k0 << 63 | (k0 >> 2) << 1 | ((k0 >> 63 ^ k0 >> 1) & 1);

    for (unsigned i = 0; i <= ROUNDS; i++) {
        v ^= k1 ^ tweak ^ rc[i];
        if (i)
            v = multiply(cell_shuffle(v));
        v = substitute(v);
        tweak = tweak_shuffle(tweak);
    }
    v ^= modk0 ^ tweak;
    v = substitute(multiply(cell_shuffle(v)));
    v = multiply(cell_shuffle(v)) ^ k1;
    v = substitute(cell_inv_shuffle(v));
    v = cell_inv_shuffle(multiply(v)) ^ k0 ^ tweak;
    for (unsigned i = 0; i <= ROUNDS; i++) {
        v = substitute(v);
        if (i < ROUNDS)
            v = cell_inv_shuffle(multiply(v));
        tweak = tweak_inv_shuffle(tweak);
        v ^= rc[ROUNDS - i] ^ k1 ^ tweak ^ ALPHA;
    }
    return v ^ modk0;
}

static uint64_t compute_pac(struct cpu *cpu, uint64_t data, uint64_t modifier, enum pauth_kind k)
{
    struct pauth_key key = cpu->pauth_keys[k];
    uint64_t hash = (data ^ modifier << 7 ^ (uint64_t)k << 5) * 0x9e3779b97f4a7c15ull;
    struct pauth_result *r = &cpu->pauth_cache[hash >> 32 & (PAUTH_CACHE - 1)];

    /* An entry of zeros is not a result: it would claim that QARMA3 maps zeros to zero. */
    if (r->data != data || r->modifier != modifier || r->key.lo != key.lo || r->key.hi != key.hi || !r->code)
        *r = (struct pauth_result){ data, modifier, qarma3(data, modifier, key), key };
    return r->code;
}

/* The bits of a pointer that hold its code: [54:low], and [63:56] without a tag. */
struct layout {
    unsigned low;
    bool tagged;
};

static struct layout pointer_layout(const struct cpu *cpu, uint64_t ptr, bool data)
{
    unsigned el = cpu->el ? cpu->el : 1;
    uint64_t tcr = cpu->tcr[el];
    bool upper = el == 1 && (ptr >> 55 & 1), tbi, tbid;
    unsigned tsz = (upper ? tcr >> 16 : tcr) & 0x3f;

    if (el == 1) {
        tbi = tcr >> (upper ? 38 : 37) & 1;
        tbid = tcr >> (upper ? 52 : 51) & 1;
    } else {
        tbi = tcr >> 20 & 1;
        tbid = tcr >> 29 & 1;
    }
    tsz = tsz < 16 ? 16 : tsz > 39 ? 39 : tsz;
    return (struct layout){ .low = 64 - tsz, .tagged = tbi && (data || !tbid) };
}

static uint64_t code_mask(struct layout l)
{
    return (l.tagged ? ones(56) : ~0ull) & ~ones(l.low);
}

static uint64_t strip(uint64_t ptr, struct layout l)
{
    return ptr >> 55 & 1 ? ptr | code_mask(l) : ptr & ~code_mask(l);
}

static uint64_t add_pac(struct cpu *cpu, uint64_t ptr, uint64_t modifier, enum pauth_kind k)
{
    struct layout l = pointer_layout(cpu, ptr, k >= PAUTH_DA);
    uint64_t mask = code_mask(l), sign = ptr >> (l.tagged ? 55 : 63) & 1;
    uint64_t extended = (ptr & ~mask) | (sign ? mask : 0);
    uint64_t pac = compute_pac(cpu, extended, modifier, k) ^ ptr;
    uint64_t code = mask & ~(1ull << 55);

    /* Bit 55 keeps the half of the address space the pointer belongs to. */
    return (ptr & ~mask) | (pac & code) | sign << 55;
}

/* False, with the trap filled in, if the code is wrong. */
static bool authenticate(struct cpu *cpu, uint64_t ptr, uint64_t modifier, enum pauth_kind k,
                         uint64_t *result)
{
    struct layout l = pointer_layout(cpu, ptr, k >= PAUTH_DA);
    uint64_t code = code_mask(l) & ~(1ull << 55);
    uint64_t pac = compute_pac(cpu, strip(ptr, l), modifier, k);

    uint64_t plain = ptr ^ (pac & code);

    if (((plain ^ (uint64_t)-(plain >> 55 & 1)) & code) == 0) {
        *result = plain;
        return true;
    }
    trap(cpu, EC_PACFAIL, (uint32_t)(k >= PAUTH_DA) << 1 | (k & 1));
    return false;
}

static bool key_enabled(const struct cpu *cpu, enum pauth_kind k)
{
    static const uint8_t enable[] = { 31, 30, 27, 13 };

    return cpu->sctlr[cpu->el ? cpu->el : 1] >> enable[k] & 1;
}

/* HCR_EL2.API and SCR_EL3.API clear trap the instructions. */
static bool trapped(struct cpu *cpu)
{
    unsigned target = 0;

    if (cpu->el < 2 && cpu->m->start_el >= 2 && !(cpu->hcr & HCR_API) &&
        !(cpu->el == 0 && (cpu->hcr & HCR_TGE)))
        target = 2;
    else if (cpu->el < 3 && cpu->m->start_el >= 3 && !(cpu->scr & SCR_API))
        target = 3;
    if (!target)
        return false;
    trap(cpu, EC_PAUTH, 0);
    cpu->trap.target_el = target;
    return true;
}

bool pauth_sign(struct cpu *cpu, uint64_t *ptr, uint64_t modifier, enum pauth_kind k)
{
    if (!key_enabled(cpu, k))
        return true;
    if (trapped(cpu))
        return false;
    *ptr = add_pac(cpu, *ptr, modifier, k);
    return true;
}

bool pauth_auth(struct cpu *cpu, uint64_t *ptr, uint64_t modifier, enum pauth_kind k)
{
    if (!key_enabled(cpu, k))
        return true;
    return !trapped(cpu) && authenticate(cpu, *ptr, modifier, k, ptr);
}

uint64_t pauth_strip(const struct cpu *cpu, uint64_t ptr, bool data)
{
    return strip(ptr, pointer_layout(cpu, ptr, data));
}

bool pauth_generic(struct cpu *cpu, uint64_t data, uint64_t modifier, uint64_t *result)
{
    if (trapped(cpu))
        return false;
    *result = compute_pac(cpu, data, modifier, PAUTH_GA) & ~0xffffffffull;
    return true;
}

/* PAC*, AUT* and XPAC in the "data-processing (1 source)" group. */
enum step_result pauth_one_source(struct cpu *cpu, uint32_t insn)
{
    unsigned opcode = bits(insn, 15, 10), rd = bits(insn, 4, 0), rn = bits(insn, 9, 5);
    uint64_t v = reg_zr(cpu, rd), modifier = opcode < 8 ? reg_sp(cpu, rn) : 0;
    enum pauth_kind k = opcode & 3;

    if (!bit(insn, 31) || bits(insn, 20, 16) != 1 || opcode > 17 || (opcode >= 8 && rn != 31))
        return STEP_UNDEF;
    if (opcode >= 16)
        v = pauth_strip(cpu, v, opcode & 1);
    else if (!(opcode & 4 ? pauth_auth : pauth_sign)(cpu, &v, modifier, k))
        return STEP_TRAP;
    set_zr(cpu, rd, true, v);
    cpu->pc += 4;
    return STEP_OK;
}

/* The forms in the hint space, which older cores ignore. */
enum step_result pauth_hint(struct cpu *cpu, unsigned hint)
{
    enum pauth_kind k = hint >> 1 & 1;
    unsigned reg = hint < 16 ? 17 : 30;
    uint64_t modifier = hint < 16 ? cpu->x[16] : hint & 1 ? cpu->sp : 0;

    if (hint == 7) {                            /* XPACLRI */
        cpu->x[30] = pauth_strip(cpu, cpu->x[30], false);
    } else if (hint == 8 || hint == 10 || hint == 12 || hint == 14 || (hint >= 24 && hint < 32)) {
        if (!(hint & 4 ? pauth_auth : pauth_sign)(cpu, &cpu->x[reg], modifier, k))
            return STEP_TRAP;
    }
    cpu->pc += 4;
    return STEP_OK;
}
