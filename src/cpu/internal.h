/* Helpers shared by the instruction groups. */
#ifndef G6_CPU_INTERNAL_H
#define G6_CPU_INTERNAL_H

#include "cpu/cpu.h"

/* Bits [hi:lo] of an instruction. */
static inline uint32_t bits(uint32_t insn, unsigned hi, unsigned lo)
{
    return (insn >> lo) & (0xffffffffu >> (31 - (hi - lo)));
}

static inline uint32_t bit(uint32_t insn, unsigned n)
{
    return (insn >> n) & 1;
}

static inline int64_t sext(uint64_t value, unsigned width)
{
    return (int64_t)(value << (64 - width)) >> (64 - width);
}

static inline uint64_t ones(unsigned n)
{
    return n >= 64 ? ~0ull : (1ull << n) - 1;
}

static inline uint64_t ror(uint64_t value, unsigned amount, unsigned width)
{
    value &= ones(width);
    amount %= width;
    if (!amount)
        return value;
    return ((value >> amount) | (value << (width - amount))) & ones(width);
}

/* Register 31 reads as zero in most encodings ... */
static inline uint64_t reg_zr(const struct cpu *cpu, unsigned r)
{
    return r == 31 ? 0 : cpu->x[r];
}

/* ... and is the stack pointer in others. */
static inline uint64_t reg_sp(const struct cpu *cpu, unsigned r)
{
    return r == 31 ? cpu->sp : cpu->x[r];
}

/* A 32-bit write (sf == 0) clears the upper half. */
static inline void set_zr(struct cpu *cpu, unsigned r, bool sf, uint64_t value)
{
    if (r != 31)
        cpu->x[r] = sf ? value : (uint32_t)value;
}

static inline void set_sp(struct cpu *cpu, unsigned r, bool sf, uint64_t value)
{
    if (!sf)
        value = (uint32_t)value;
    if (r == 31)
        cpu->sp = value;
    else
        cpu->x[r] = value;
}

/* a + b + carry in 32 or 64 bits, optionally setting NZCV. */
static inline uint64_t add_with_carry(struct cpu *cpu, bool sf, uint64_t a,
                                      uint64_t b, unsigned carry, bool setflags)
{
    unsigned width = sf ? 64 : 32;
    uint64_t mask = ones(width);
    unsigned __int128 wide;
    uint64_t result;

    a &= mask;
    b &= mask;
    wide = (unsigned __int128)a + b + carry;
    result = (uint64_t)wide & mask;
    if (setflags) {
        cpu->n = result >> (width - 1);
        cpu->z = result == 0;
        cpu->c = (wide >> width) & 1;
        cpu->v = ((~(a ^ b) & (a ^ result)) >> (width - 1)) & 1;
    }
    return result;
}

static inline bool cond_holds(const struct cpu *cpu, unsigned cond)
{
    bool r;

    switch (cond >> 1) {
    case 0: r = cpu->z; break;
    case 1: r = cpu->c; break;
    case 2: r = cpu->n; break;
    case 3: r = cpu->v; break;
    case 4: r = cpu->c && !cpu->z; break;
    case 5: r = cpu->n == cpu->v; break;
    case 6: r = cpu->n == cpu->v && !cpu->z; break;
    default: return true;   /* AL and NV both execute */
    }
    return (cond & 1) ? !r : r;
}

/* Write V<r>, the low 128 bits of Z<r>, which clears the rest. */
static inline void set_v(struct cpu *cpu, unsigned r, const union vreg *v)
{
    cpu->vr[r] = (union vreg){ .d = { v->d[0], v->d[1] } };
}

/* Raise a synchronous exception with this syndrome. */
static inline enum step_result trap(struct cpu *cpu, unsigned ec, uint32_t iss)
{
    cpu->trap = (struct trap){ .ec = ec, .iss = iss };
    return STEP_TRAP;
}

enum {
    EC_UNKNOWN = 0x00, EC_WFX = 0x01, EC_FP = 0x07, EC_PAUTH = 0x09, EC_BTI = 0x0d, EC_ILLEGAL = 0x0e, EC_SVC = 0x15,
    EC_HVC = 0x16, EC_SMC = 0x17, EC_SYSREG = 0x18, EC_SVE = 0x19, EC_IABT_LOWER = 0x20, EC_IABT = 0x21,
    EC_PC_ALIGN = 0x22, EC_DABT_LOWER = 0x24, EC_DABT = 0x25, EC_SP_ALIGN = 0x26,
    EC_PACFAIL = 0x1c, EC_SME = 0x1d, EC_MOPS = 0x27, EC_SERROR = 0x2f, EC_STEP = 0x32, EC_BRK = 0x3c,
};

/* SCTLR_ELx bits. */
enum {
    SCTLR_M = 1 << 0, SCTLR_A = 1 << 1, SCTLR_SA = 1 << 3, SCTLR_SA0 = 1 << 4,
    SCTLR_UMA = 1 << 9, SCTLR_DZE = 1 << 14, SCTLR_UCT = 1 << 15, SCTLR_NTWI = 1 << 16,
    SCTLR_NTWE = 1 << 18, SCTLR_WXN = 1 << 19, SCTLR_SPAN = 1 << 23, SCTLR_UCI = 1 << 26,
};
#define SCTLR_MSCEN (1ull << 33)
#define SCTLR_DSSBS (1ull << 44)

/* HCR_EL2 bits. */
#define HCR_VM   (1ull << 0)
#define HCR_FMO  (1ull << 3)
#define HCR_IMO  (1ull << 4)
#define HCR_AMO  (1ull << 5)
#define HCR_VF   (1ull << 6)
#define HCR_VI   (1ull << 7)
#define HCR_VSE  (1ull << 8)
#define HCR_TWI  (1ull << 13)
#define HCR_TWE  (1ull << 14)
#define HCR_TSC  (1ull << 19)
#define HCR_TGE  (1ull << 27)
#define HCR_TID1 (1ull << 16)
#define HCR_TID2 (1ull << 17)
#define HCR_TID3 (1ull << 18)
#define HCR_TIDCP (1ull << 20)
#define HCR_TACR (1ull << 21)
#define HCR_TSW  (1ull << 22)
#define HCR_TPC  (1ull << 23)
#define HCR_TPU  (1ull << 24)
#define HCR_TTLB (1ull << 25)
#define HCR_TVM  (1ull << 26)
#define HCR_TDZ  (1ull << 28)
#define HCR_HCD  (1ull << 29)
#define HCR_TRVM (1ull << 30)
#define HCR_TLOR (1ull << 35)
#define HCR_APK  (1ull << 40)
#define HCR_API  (1ull << 41)
#define HCR_FWB  (1ull << 46)
#define HCR_TID4 (1ull << 49)
#define HCR_ATA  (1ull << 56)
#define HCR_TID5 (1ull << 58)
#define HCR_TICAB (1ull << 50)
#define HCR_TOCU (1ull << 52)
#define HCR_TTLBIS (1ull << 54)
#define HCR_TTLBOS (1ull << 55)

/* SCR_EL3 bits. */
#define SCR_IRQ (1ull << 1)
#define SCR_FIQ (1ull << 2)
#define SCR_EA  (1ull << 3)
#define SCR_SMD (1ull << 7)
#define SCR_HCE (1ull << 8)
#define SCR_TWI (1ull << 12)
#define SCR_TWE (1ull << 13)
#define SCR_APK (1ull << 16)
#define SCR_API (1ull << 17)
#define SCR_ATA (1ull << 26)

#define SCTLR_ATA0 (1ull << 42)
#define SCTLR_ATA  (1ull << 43)

/* cpu.c */
void cpu_pstate_changed(struct cpu *cpu);   /* after changing EL, PAN or SPSel */
void cpu_set_spsel(struct cpu *cpu, bool spsel);
void cpu_set_fpcr(struct cpu *cpu, uint32_t value);
enum step_result cpu_eret(struct cpu *cpu, uint64_t target);

/* sysreg.c: MRS, MSR, SYS, SYSL and MSR (immediate). */
enum step_result exec_system(struct cpu *cpu, uint32_t insn);

/* pmu.c: the performance monitors. */
bool amu_is_register(unsigned key);
int amu_trap(const struct cpu *cpu, unsigned key);
bool amu_read(const struct cpu *cpu, unsigned key, uint64_t *v);
bool amu_write(struct cpu *cpu, unsigned key, uint64_t v);

void pmu_reset(struct cpu *cpu);
bool pmu_is_register(unsigned key);
int pmu_trap(const struct cpu *cpu, unsigned key, bool read);
bool pmu_read(struct cpu *cpu, unsigned key, uint64_t *v);
bool pmu_write(struct cpu *cpu, unsigned key, uint64_t v);

/* mops.c: CPY* and SET*. */
enum step_result exec_mops(struct cpu *cpu, uint32_t insn);

/* ldst.c: traps a misaligned SP used as a base register. False if trapped. */
bool check_sp(struct cpu *cpu, unsigned rn);

/* dp_imm.c: the immediates of logical instructions and bitfield moves. */
bool decode_bit_masks(unsigned immn, unsigned imms, unsigned immr, bool logical_imm,
                      unsigned datasize, uint64_t *wmask, uint64_t *tmask);

/* Instruction groups. Each advances pc itself when it returns STEP_OK. */
enum step_result exec_dp_imm(struct cpu *cpu, uint32_t insn);
enum step_result exec_dp_reg(struct cpu *cpu, uint32_t insn);
enum step_result exec_branch_sys(struct cpu *cpu, uint32_t insn);
enum step_result exec_ldst(struct cpu *cpu, uint32_t insn);
enum step_result exec_sve(struct cpu *cpu, uint32_t insn);     /* and SME */

/* sme.c */
enum sme_need { SME_REGISTERS, SME_ACCESS, SME_STREAMING = 1 << 2, SME_ZA = 1 << 3, SME_ZT0 = 1 << 4,
                SME_PRIORITY = 1 << 5 };
/* Is SME usable at this exception level, in the needed mode? If not, a trap is set up. */
bool sme_enabled(struct cpu *cpu, unsigned need);
/* Is an Advanced SIMD instruction legal in streaming mode? */
bool sme_simd_allowed(uint32_t insn);
enum step_result sme_illegal(struct cpu *cpu);
/* Change PSTATE.SM and ZA. */
void sme_set_mode(struct cpu *cpu, bool sm, bool za);
unsigned sme_length(const struct cpu *cpu);     /* bytes in a streaming vector */

/*
 * CPACR_EL1, CPTR_EL2 and CPTR_EL3 can trap FP and SIMD: false, with the trap
 * filled in, if they do.
 */
bool fp_enabled(struct cpu *cpu);
/* The same for SVE instructions, or only for access to its control registers. */
bool sve_enabled(struct cpu *cpu, bool registers_only);

/* Memory tagging. Are allocation tags accessible at this level? */
bool mte_enabled(const struct cpu *cpu, unsigned el);
uint64_t mte_random_tag(struct cpu *cpu, uint64_t ptr, uint64_t exclude);
uint64_t mte_add(struct cpu *cpu, uint64_t ptr, uint64_t offset, unsigned tag_offset);
/* Tag, and maybe zero, memory. addr and size must be multiples of 16. */
bool mte_store_tags(struct cpu *cpu, uint64_t addr, unsigned size, unsigned tag, bool zero,
                    enum mmu_idx idx);
enum step_result mte_load_store(struct cpu *cpu, uint32_t insn);
enum step_result mte_store_pair(struct cpu *cpu, uint32_t insn);

/* Pointer authentication. Bit 0 is the B key; instruction keys come first. */
enum pauth_kind { PAUTH_IA, PAUTH_IB, PAUTH_DA, PAUTH_DB, PAUTH_GA };
/* These return false, with the trap filled in, if there is one to take. */
bool pauth_sign(struct cpu *cpu, uint64_t *ptr, uint64_t modifier, enum pauth_kind k);
bool pauth_auth(struct cpu *cpu, uint64_t *ptr, uint64_t modifier, enum pauth_kind k);
bool pauth_generic(struct cpu *cpu, uint64_t data, uint64_t modifier, uint64_t *result);
uint64_t pauth_strip(const struct cpu *cpu, uint64_t ptr, bool data);
enum step_result pauth_one_source(struct cpu *cpu, uint32_t insn);
enum step_result pauth_hint(struct cpu *cpu, unsigned hint);

#endif
