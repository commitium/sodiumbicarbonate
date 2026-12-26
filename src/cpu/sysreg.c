/* System instructions and registers. */
#include <sched.h>
#include <stdio.h>

#include "cpu/internal.h"
#include "mem/mmu.h"
#include "soc/machine.h"

/* Matches instruction bits [20:5]. */
#define SR(op0, op1, crn, crm, op2) \
    ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

/* The same register at EL1, EL2 and EL3. */
#define SR_BANKED(crn, crm, op2) \
    SR(3, 0, crn, crm, op2): case SR(3, 4, crn, crm, op2): case SR(3, 6, crn, crm, op2)

static unsigned bank_of(unsigned key)
{
    unsigned op1 = key >> 11 & 7;

    return op1 == 6 ? 3 : op1 == 4 ? 2 : 1;
}

/* ID registers. Fields claim only what is implemented. */
static uint64_t id_register(const struct cpu *cpu, unsigned key)
{
    unsigned levels = cpu->m->start_el;

    switch (key) {
    case SR(3, 0, 0, 4, 0):         /* ID_AA64PFR0: CSV3 CSV2 DIT AMU SVE RAS GIC SIMD FP ELs */
        return 1ull << 60 | 1ull << 56 | 1ull << 48 | 1ull << 44 | 1ull << 32 | 1ull << 28 | 1ull << 24 | 1 << 20 |
               1 << 16 | (levels >= 3) << 12 | (levels >= 2) << 8 | 1 << 4 | 1;
    case SR(3, 0, 0, 4, 1):         /* ID_AA64PFR1: SME MTE SSBS BT */
        return 2 << 24 | 3 << 8 | 2 << 4 | 1;
    case SR(3, 0, 0, 4, 4):         /* ID_AA64ZFR0: I8MM SM4 SHA3 BF16 BitPerm AES SVE2 */
        return 1ull << 44 | 1ull << 40 | 1ull << 32 | 1 << 20 | 1 << 16 | 2 << 4 | 1;
    case SR(3, 0, 0, 4, 5):         /* ID_AA64SMFR0: SME2 I16I64 F64F64 I16I32 I8I32 F16F32 B16F32 BI32I32 F32F32 */
        return 1ull << 56 | 15ull << 52 | 1ull << 48 | 5ull << 44 | 15ull << 36 | 15ull << 32;
    case SR(3, 0, 0, 5, 0):         /* ID_AA64DFR0: two breakpoints and watchpoints, PMUv3 for 8.5 */
        return 1 << 20 | 1 << 12 | 6 << 8 | 6;
    case SR(3, 0, 0, 6, 0):         /* ID_AA64ISAR0 */
        return 2ull << 56 | 2ull << 52 | 1ull << 48 | 1ull << 44 | 1ull << 40 | 1ull << 36 |
               1ull << 32 | 1ull << 28 |
               2 << 20 | 1 << 16 | 2 << 12 | 1 << 8 | 2 << 4;
    case SR(3, 0, 0, 6, 1):         /* ID_AA64ISAR1 */
        return 1ull << 56 | 1ull << 52 | 1ull << 48 | 1ull << 44 | 1ull << 36 | 1ull << 32 |
               2 << 20 | 1 << 16 | 1 << 12 | 2;
    case SR(3, 0, 0, 6, 2):         /* ID_AA64ISAR2: BC MOPS APA3 GPA3 WFxT */
        return 1 << 20 | 1 << 16 | 5 << 12 | 1 << 8 | 2;
    case SR(3, 0, 0, 7, 0):         /* ID_AA64MMFR0: 4K, 16K, 64K, 16-bit ASID, PA size */
        return 1 << 20 | 2 << 4 | (cpu->m->board->pa_bits == 40 ? 2 : 5);
    case SR(3, 0, 0, 7, 1):         /* ID_AA64MMFR1: ETS XNX PAN LO HPDS VMID HAFDBS */
        return 1ull << 36 | 1ull << 28 | 2 << 20 | 1 << 16 | 1 << 12 | 2 << 4 | 2;
    case SR(3, 0, 0, 7, 2):         /* ID_AA64MMFR2: E0PD BBM TTL IDS AT UAO CnP */
        return 1ull << 60 | 2ull << 52 | 1ull << 48 | 1ull << 36 | 1ull << 32 | 1 << 4 | 1;
    default:
        return 0;                   /* reserved or AArch32: reads as zero */
    }
}

static uint64_t virtual_time(const struct cpu *cpu)
{
    return machine_time(cpu->m) - (cpu->m->start_el >= 2 ? cpu->cntvoff : 0);
}

struct timer {
    uint64_t *ctl, *cval, now;
};

/* Generic timer registers: TVAL, CTL and CVAL for op2 0, 1 and 2. */
static uint64_t timer_read(const struct timer *t, unsigned op2)
{
    if (op2 == 0)
        return (uint32_t)(*t->cval - t->now);
    if (op2 == 2)
        return *t->cval;
    return (*t->ctl & 3) | (uint64_t)((*t->ctl & 1) && t->now >= *t->cval) << 2;
}

static void timer_write(struct cpu *cpu, const struct timer *t, unsigned op2, uint64_t v)
{
    if (op2 == 0)
        *t->cval = t->now + (uint64_t)sext(v, 32);
    else if (op2 == 2)
        *t->cval = v;
    else
        *t->ctl = v & 3;
    machine_update_timers(cpu);
}

static bool find_timer(struct cpu *cpu, unsigned key, struct timer *t)
{
    if ((key & 7) > 2)
        return false;
    switch (key & ~7u) {
    case SR(3, 3, 14, 2, 0): *t = (struct timer){ &cpu->cntp_ctl, &cpu->cntp_cval, machine_time(cpu->m) }; break;
    case SR(3, 3, 14, 3, 0): *t = (struct timer){ &cpu->cntv_ctl, &cpu->cntv_cval, virtual_time(cpu) }; break;
    case SR(3, 4, 14, 2, 0): *t = (struct timer){ &cpu->cnthp_ctl, &cpu->cnthp_cval, machine_time(cpu->m) }; break;
    case SR(3, 7, 14, 2, 0): *t = (struct timer){ &cpu->cntps_ctl, &cpu->cntps_cval, machine_time(cpu->m) }; break;
    default: return false;
    }
    return true;
}

static uint64_t *pauth_key_half(struct cpu *cpu, unsigned key)
{
    struct pauth_key *k;

    if (key >= SR(3, 0, 2, 1, 0) && key <= SR(3, 0, 2, 1, 3))
        k = &cpu->pauth_keys[PAUTH_IA + (key >> 1 & 1)];
    else if (key >= SR(3, 0, 2, 2, 0) && key <= SR(3, 0, 2, 2, 3))
        k = &cpu->pauth_keys[PAUTH_DA + (key >> 1 & 1)];
    else if (key == SR(3, 0, 2, 3, 0) || key == SR(3, 0, 2, 3, 1))
        k = &cpu->pauth_keys[PAUTH_GA];
    else
        return NULL;
    return key & 1 ? &k->hi : &k->lo;
}

/* Does EL1 see virtual interrupts of the type that this HCR_EL2 bit routes? */
static bool is_virtual(const struct cpu *cpu, uint64_t hcr_bit)
{
    return cpu->el == 1 && cpu->m->start_el >= 2 && (cpu->hcr & hcr_bit);
}

static bool virtual_serror(const struct cpu *cpu)
{
    return is_virtual(cpu, HCR_AMO);
}

/* Registers that simply hold a value. */
static uint64_t *plain_register(struct cpu *cpu, unsigned key)
{
    unsigned el = bank_of(key);

    if (pauth_key_half(cpu, key))
        return pauth_key_half(cpu, key);
    switch (key) {
    case SR_BANKED(1, 0, 1): return &cpu->actlr[el];
    case SR(3, 0, 1, 0, 2): return &cpu->cpacr;
    case SR_BANKED(1, 2, 0): return &cpu->zcr[el];
    case SR_BANKED(1, 2, 6): return &cpu->smcr[el];
    case SR(3, 4, 1, 2, 5): return &cpu->smprimap;
    case SR(3, 3, 13, 0, 5): return &cpu->tpidr2;
    case SR(3, 0, 1, 0, 5): return &cpu->rgsr;
    case SR(3, 0, 1, 0, 6): return &cpu->gcr;
    case SR_BANKED(5, 6, 0): return &cpu->tfsr[el];
    case SR(3, 0, 5, 6, 1): return &cpu->tfsr[0];
    case SR_BANKED(4, 0, 0): return &cpu->spsr[el];
    case SR_BANKED(4, 0, 1): return &cpu->elr[el];
    case SR(3, 4, 4, 1, 0): return &cpu->sp_el[1];
    case SR(3, 6, 4, 1, 0): return &cpu->sp_el[2];
    case SR_BANKED(5, 1, 0): return &cpu->afsr0[el];
    case SR_BANKED(5, 1, 1): return &cpu->afsr1[el];
    case SR_BANKED(5, 2, 0): return &cpu->esr[el];
    case SR_BANKED(6, 0, 0): return &cpu->far[el];
    case SR(3, 4, 6, 0, 4): return &cpu->hpfar;
    case SR(3, 0, 7, 4, 0): return &cpu->par;
    case SR_BANKED(10, 3, 0): return &cpu->amair[el];
    case SR(3, 0, 10, 4, 0): return &cpu->lor[0];
    case SR(3, 0, 10, 4, 1): return &cpu->lor[1];
    case SR(3, 0, 10, 4, 2): return &cpu->lor[2];
    case SR(3, 0, 10, 4, 3): return &cpu->lor[3];
    case SR_BANKED(12, 0, 0): return &cpu->vbar[el];
    case SR(3, 0, 12, 1, 1):
        return virtual_serror(cpu) ? &cpu->vdisr : &cpu->disr;
    case SR(3, 4, 5, 2, 3): return &cpu->vsesr;
    case SR(3, 4, 12, 1, 1): return &cpu->vdisr;
    case SR(3, 0, 13, 0, 1): return &cpu->contextidr[1];
    case SR(3, 0, 13, 0, 4): return &cpu->tpidr[1];
    case SR(3, 4, 13, 0, 2): return &cpu->tpidr[2];
    case SR(3, 6, 13, 0, 2): return &cpu->tpidr[3];
    case SR(3, 3, 13, 0, 2): return &cpu->tpidr[0];
    case SR(3, 3, 13, 0, 3): return &cpu->tpidrro;
    case SR(3, 0, 14, 1, 0): return &cpu->cntkctl;
    case SR(3, 2, 0, 0, 0): return &cpu->csselr;
    case SR(3, 4, 0, 0, 0): return &cpu->vpidr;
    case SR(3, 4, 0, 0, 5): return &cpu->vmpidr;
    case SR(3, 4, 1, 1, 1): return &cpu->mdcr[2];
    case SR(3, 4, 1, 1, 2): return &cpu->cptr[2];
    case SR(3, 4, 1, 1, 3): return &cpu->hstr;
    case SR(3, 4, 14, 0, 3): return &cpu->cntvoff;
    case SR(3, 4, 14, 1, 0): return &cpu->cnthctl;
    case SR(3, 6, 1, 1, 0): return &cpu->scr;
    case SR(3, 6, 1, 1, 2): return &cpu->cptr[3];
    case SR(3, 6, 1, 3, 1): return &cpu->mdcr[3];
    case SR(2, 0, 0, 2, 2): return &cpu->mdscr;
    case SR(2, 0, 1, 3, 4): return &cpu->osdlr;
    case SR(2, 0, 0, 0, 4): return &cpu->dbgbvr[0];
    case SR(2, 0, 0, 1, 4): return &cpu->dbgbvr[1];
    case SR(2, 0, 0, 0, 5): return &cpu->dbgbcr[0];
    case SR(2, 0, 0, 1, 5): return &cpu->dbgbcr[1];
    case SR(2, 0, 0, 0, 6): return &cpu->dbgwvr[0];
    case SR(2, 0, 0, 1, 6): return &cpu->dbgwvr[1];
    case SR(2, 0, 0, 0, 7): return &cpu->dbgwcr[0];
    case SR(2, 0, 0, 1, 7): return &cpu->dbgwcr[1];
    }
    return NULL;
}

/* Registers whose writes change address translation. */
static uint64_t *translation_register(struct cpu *cpu, unsigned key)
{
    unsigned el = bank_of(key);

    switch (key) {
    case SR_BANKED(1, 0, 0): return &cpu->sctlr[el];
    case SR_BANKED(2, 0, 0): return &cpu->ttbr0[el];
    case SR(3, 0, 2, 0, 1): return &cpu->ttbr1[1];
    case SR_BANKED(2, 0, 2): return &cpu->tcr[el];
    case SR_BANKED(10, 2, 0): return &cpu->mair[el];
    case SR(3, 4, 1, 1, 0): return &cpu->hcr;
    case SR(3, 4, 2, 1, 0): return &cpu->vttbr;
    case SR(3, 4, 2, 1, 2): return &cpu->vtcr;
    }
    return NULL;
}

static uint64_t cache_size(uint64_t csselr)
{
    /* 64-byte lines. Sizes are placeholders: L1 64K, L2 2M, L3 16M. */
    unsigned level = csselr >> 1 & 7;
    unsigned sets = level == 0 ? 256 : level == 1 ? 4096 : 16384;
    unsigned ways = level == 0 ? 4 : level == 1 ? 8 : 16;

    return level > 2 ? 0 : (uint64_t)(sets - 1) << 13 | (ways - 1) << 3 | 2;
}

static bool read_register(struct cpu *cpu, unsigned key, uint64_t *v)
{
    const uint64_t *p = plain_register(cpu, key);
    struct timer t;

    if (!p)
        p = translation_register(cpu, key);
    if (p) {
        *v = *p;
        return true;
    }
    if (find_timer(cpu, key, &t)) {
        *v = timer_read(&t, key & 7);
        return true;
    }
    /* The ID space: op0 = 3, op1 = 0, CRn = 0, CRm = 1 to 7. */
    if ((key & ~0x3fu) == SR(3, 0, 0, 0, 0) || (key & ~0x3fu) == SR(3, 0, 0, 8, 0)) {
        unsigned crm = key >> 3 & 15;

        if (crm >= 1 && crm <= 7) {
            *v = id_register(cpu, key);
            return true;
        }
    }
    switch (key) {
    case SR(3, 0, 0, 0, 0): *v = cpu->el == 1 ? cpu->vpidr : cpu->midr; break;
    case SR(3, 0, 0, 0, 5): *v = cpu->el == 1 ? cpu->vmpidr : cpu->mpidr; break;
    case SR(3, 0, 0, 0, 6): *v = 0; break;                          /* REVIDR */
    case SR(3, 1, 0, 0, 0): *v = cache_size(cpu->csselr); break;    /* CCSIDR */
    case SR(3, 1, 0, 0, 1): *v = 3 << 24 | 4 << 6 | 4 << 3 | 3; break;  /* CLIDR */
    case SR(3, 1, 0, 0, 4): *v = 4; break;                          /* GMID: 64 bytes */
    case SR(3, 1, 0, 0, 6): *v = 0x41000000; break;                 /* SMIDR */
    case SR(3, 0, 1, 2, 4): *v = 0; break;                          /* SMPRI */
    case SR(3, 1, 0, 0, 7): *v = 0; break;                          /* AIDR */
    /* CTR: caches need no maintenance for coherence (DIC, IDC); 64-byte lines. */
    case SR(3, 3, 0, 0, 1): *v = 1u << 31 | 3 << 28 | 4 << 24 | 4 << 20 | 4 << 16 | 3 << 14 | 4; break;
    case SR(3, 3, 0, 0, 7): *v = 4; break;                          /* DCZID: 64 bytes */
    case SR(3, 0, 4, 1, 0):
        if (!cpu->spsel)
            return false;
        *v = cpu->sp_el[0];
        break;
    case SR(3, 0, 4, 2, 0): *v = cpu->spsel; break;
    case SR(3, 0, 4, 2, 2): *v = cpu->el << 2; break;
    case SR(3, 0, 4, 2, 3): *v = (uint64_t)cpu->pan << 22; break;
    case SR(3, 0, 4, 2, 4): *v = (uint64_t)cpu->uao << 23; break;
    case SR(3, 3, 4, 2, 0): *v = cpu_pack_pstate(cpu) & 0xf0000000; break;
    case SR(3, 3, 4, 2, 1): *v = cpu->daif << 6; break;
    case SR(3, 3, 4, 2, 2): *v = cpu->sm | (uint64_t)cpu->za_on << 1; break;    /* SVCR */
    case SR(3, 3, 4, 2, 5): *v = (uint64_t)cpu->dit << 24; break;
    case SR(3, 3, 4, 2, 6): *v = (uint64_t)cpu->ssbs << 12; break;
    case SR(3, 3, 4, 2, 7): *v = (uint64_t)cpu->tco << 25; break;
    case SR(3, 3, 4, 4, 0): *v = cpu->fpcr; break;
    case SR(3, 3, 4, 4, 1): *v = cpu->fp.flags; break;
    case SR(3, 0, 5, 3, 0): *v = 0; break;                          /* ERRIDR: no records */
    case SR(3, 0, 10, 4, 7): *v = 0; break;                         /* LORID */
    case SR(3, 0, 12, 1, 0):                                        /* ISR */
        *v = 0;
        for (unsigned fiq = 0; fiq < 2; fiq++) {
            unsigned lines = !is_virtual(cpu, fiq ? HCR_FMO : HCR_IMO) ? (fiq ? LINE_FIQ : LINE_IRQ)
                           : fiq ? LINE_VFIQ | LINE_VF : LINE_VIRQ | LINE_VI;

            *v |= (uint64_t)((cpu->lines & lines) != 0) << (7 - fiq);
        }
        *v |= (uint64_t)(virtual_serror(cpu) && (cpu->lines & LINE_VSE)) << 8;
        break;
    case SR(3, 3, 14, 0, 0): *v = CNTFRQ; break;
    case SR(3, 3, 14, 0, 1): *v = machine_time(cpu->m); break;
    case SR(3, 3, 14, 0, 2): *v = virtual_time(cpu); break;
    case SR(2, 0, 1, 1, 4): *v = cpu->oslsr; break;
    case SR(2, 0, 1, 0, 0): *v = 0; break;                          /* MDRAR */
    case SR(2, 0, 7, 14, 6): *v = 0; break;                         /* DBGAUTHSTATUS */
    case SR(2, 3, 0, 1, 0): *v = 0; break;                          /* MDCCSR */
    case SR(3, 4, 1, 1, 7): *v = 0; break;                          /* HACR */
    default: return gic_cpu_read(cpu, key, v);
    }
    return true;
}

static bool write_register(struct cpu *cpu, unsigned key, uint64_t v)
{
    uint64_t *p = translation_register(cpu, key);
    struct timer t;

    if (p) {
        uint64_t changed = *p ^ v;

        if (!changed)
            return true;
        *p = v;
        cpu_pauth_changed(cpu);
        /* The kernel turns keys for pointer authentication on and off for each task. */
        if (p == &cpu->sctlr[1] && !(changed & ~(1ull << 31 | 1ull << 30 | 1ull << 27 | 1ull << 13)))
            return true;
        /* And what tag checks of programs do. */
        if (p == &cpu->sctlr[1] && !(changed & ~(1ull << 31 | 1ull << 30 | 1ull << 27 | 1ull << 13 | 3ull << 38))) {
            mmu_tag_checks_changed(cpu, IDX_EL0);
            return true;
        }
        if (p == &cpu->hcr) {
            cpu_set_line(cpu, LINE_VF, v & HCR_VF);
            cpu_set_line(cpu, LINE_VI, v & HCR_VI);
            cpu_set_line(cpu, LINE_VSE, v & HCR_VSE);
        }
        /* Changing the EL1 table base or ASID leaves global entries valid. */
        if (key == SR(3, 0, 2, 0, 0) || key == SR(3, 0, 2, 0, 1))
            mmu_switch_space(cpu);
        else
            mmu_flush(cpu);
        return true;
    }
    p = plain_register(cpu, key);
    if (p) {
        if (p >= cpu->zcr && p < cpu->zcr + 4)
            v &= 15;
        else if (p >= cpu->smcr && p < cpu->smcr + 4)
            v &= 15 | 1 << 30;                              /* LEN, EZT0 */
        *p = v;
        if (p == &cpu->scr || pauth_key_half(cpu, key))
            cpu_pauth_changed(cpu);
        if (p == &cpu->mdscr)
            cpu_set_line(cpu, LINE_STEP, v & 1);
        if (p == &cpu->cntvoff)
            machine_update_timers(cpu);
        return true;
    }
    if (find_timer(cpu, key, &t)) {
        timer_write(cpu, &t, key & 7, v);
        return true;
    }
    switch (key) {
    case SR(3, 0, 4, 1, 0):
        if (!cpu->spsel)
            return false;
        cpu->sp_el[0] = v;
        break;
    case SR(3, 0, 4, 2, 0): cpu_set_spsel(cpu, v & 1); break;
    case SR(3, 0, 4, 2, 3):
        cpu->pan = v >> 22 & 1;
        cpu_pstate_changed(cpu);
        break;
    case SR(3, 0, 4, 2, 4): cpu->uao = v >> 23 & 1; break;
    case SR(3, 3, 4, 2, 0):
        cpu->n = v >> 31 & 1;
        cpu->z = v >> 30 & 1;
        cpu->c = v >> 29 & 1;
        cpu->v = v >> 28 & 1;
        break;
    case SR(3, 3, 4, 2, 1): cpu->daif = v >> 6 & 0xf; cpu_check_lines(cpu); break;
    case SR(3, 3, 4, 2, 2): sme_set_mode(cpu, v & 1, v >> 1 & 1); break;
    case SR(3, 0, 1, 2, 4): break;
    case SR(3, 3, 4, 2, 5): cpu->dit = v >> 24 & 1; break;
    case SR(3, 3, 4, 2, 6): cpu->ssbs = v >> 12 & 1; break;
    case SR(3, 3, 4, 2, 7): cpu->tco = v >> 25 & 1; break;
    case SR(3, 3, 4, 4, 0): cpu_set_fpcr(cpu, (uint32_t)v); break;
    case SR(3, 3, 4, 4, 1): cpu->fp.flags = v & 0x0800009f; cpu->jit_fp = false; break;
    case SR(3, 3, 14, 0, 0): break;                         /* CNTFRQ: informational */
    case SR(2, 0, 1, 0, 4):                                 /* OSLAR */
        cpu->oslsr = (cpu->oslsr & ~2ull) | (v & 1) << 1;
        break;
    case SR(3, 4, 1, 1, 7): break;
    default: return gic_cpu_write(cpu, key, v);
    }
    return true;
}

/* Registers EL0 can reach depend on controls set by EL1. */
static bool el0_allowed(struct cpu *cpu, unsigned key, bool read)
{
    uint64_t sctlr = cpu->sctlr[1], cntkctl = cpu->cntkctl;

    switch (key) {
    case SR(3, 3, 0, 0, 1): return sctlr & SCTLR_UCT;
    case SR(3, 3, 4, 2, 1): return sctlr & SCTLR_UMA;
    case SR(3, 3, 13, 0, 3): return read;
    case SR(3, 3, 13, 0, 5): return sctlr >> 60 & 1;        /* EnTP2 */
    case SR(3, 3, 14, 0, 0): return read && (cntkctl & 3);
    case SR(3, 3, 14, 0, 1): return cntkctl & 1;
    case SR(3, 3, 14, 0, 2): return cntkctl & 2;
    case SR(3, 3, 14, 2, 0): case SR(3, 3, 14, 2, 1): case SR(3, 3, 14, 2, 2):
        return cntkctl >> 9 & 1;
    case SR(3, 3, 14, 3, 0): case SR(3, 3, 14, 3, 1): case SR(3, 3, 14, 3, 2):
        return cntkctl >> 8 & 1;
    }
    return true;
}

static enum step_result sysreg_trap(struct cpu *cpu, uint32_t insn, unsigned target)
{
    uint32_t iss = bits(insn, 20, 19) << 20 | bits(insn, 7, 5) << 17 | bits(insn, 18, 16) << 14 |
                   bits(insn, 15, 12) << 10 | bits(insn, 4, 0) << 5 | bits(insn, 11, 8) << 1 |
                   bit(insn, 21);

    trap(cpu, EC_SYSREG, iss);
    cpu->trap.target_el = target;
    return STEP_TRAP;
}

static unsigned minimum_el(unsigned key)
{
    static const uint8_t levels[] = { 1, 1, 1, 0, 2, 2, 3, 1 };

    return levels[key >> 11 & 7];
}

/* HCR_EL2 bits that make an MRS or MSR at EL1 or EL0 trap to EL2. */
static uint64_t register_traps(unsigned key, bool read)
{
    unsigned crn = key >> 7 & 15, crm = key >> 3 & 15;

    switch (key) {
    case SR(3, 0, 1, 0, 0):                                 /* SCTLR */
    case SR(3, 0, 2, 0, 0): case SR(3, 0, 2, 0, 1): case SR(3, 0, 2, 0, 2):     /* TTBR, TCR */
    case SR(3, 0, 5, 1, 0): case SR(3, 0, 5, 1, 1): case SR(3, 0, 5, 2, 0):     /* AFSR, ESR */
    case SR(3, 0, 6, 0, 0): case SR(3, 0, 10, 2, 0): case SR(3, 0, 10, 3, 0):   /* FAR, MAIR */
    case SR(3, 0, 13, 0, 1):                                /* CONTEXTIDR */
        return read ? HCR_TRVM : HCR_TVM;
    case SR(3, 0, 1, 0, 1): return HCR_TACR;
    case SR(3, 0, 0, 0, 6): case SR(3, 1, 0, 0, 7): return HCR_TID1;
    case SR(3, 3, 0, 0, 1): return HCR_TID2;
    case SR(3, 1, 0, 0, 4): return HCR_TID5;
    case SR(3, 1, 0, 0, 0): case SR(3, 1, 0, 0, 1): case SR(3, 2, 0, 0, 0):
        return HCR_TID2 | HCR_TID4;
    case SR(3, 0, 10, 4, 0): case SR(3, 0, 10, 4, 1): case SR(3, 0, 10, 4, 2):
    case SR(3, 0, 10, 4, 3): case SR(3, 0, 10, 4, 7):
        return HCR_TLOR;
    }
    if (key >> 11 == 0x18 && crn == 0 && crm >= 1 && crm <= 7 && read)
        return HCR_TID3;
    if (key >> 14 == 3 && (crn == 11 || crn == 15))
        return HCR_TIDCP;
    return 0;
}

/* The same for cache and TLB maintenance. */
static uint64_t system_op_traps(unsigned key)
{
    unsigned crn = key >> 7 & 15, crm = key >> 3 & 15;

    if (crn == 8 || crn == 9)
        return HCR_TTLB | (crm == 3 || crm == 2 ? HCR_TTLBIS :
                           crm == 1 || crm == 5 ? HCR_TTLBOS : 0);
    switch (key) {
    case SR(1, 0, 7, 6, 2): case SR(1, 0, 7, 10, 2): case SR(1, 0, 7, 14, 2):
        return HCR_TSW;
    case SR(1, 0, 7, 6, 1): case SR(1, 3, 7, 10, 1): case SR(1, 3, 7, 12, 1):
    case SR(1, 3, 7, 13, 1): case SR(1, 3, 7, 14, 1):
        return HCR_TPC;
    case SR(1, 0, 7, 1, 0): return HCR_TPU | HCR_TICAB;
    case SR(1, 0, 7, 5, 0): case SR(1, 3, 7, 5, 1): case SR(1, 3, 7, 11, 1):
        return HCR_TPU | HCR_TOCU;
    case SR(1, 3, 7, 4, 1): case SR(1, 3, 7, 4, 3): case SR(1, 3, 7, 4, 4): return HCR_TDZ;
    }
    return 0;
}

/* CPTR_ELx.TCPAC traps accesses to the FP controls of lower levels. */
static unsigned fp_control_trap(const struct cpu *cpu, unsigned key)
{
    if (key == SR(3, 0, 1, 0, 2) && cpu->el == 1 && cpu->m->start_el >= 2 &&
        (cpu->cptr[2] >> 31 & 1))
        return 2;
    if ((key == SR(3, 0, 1, 0, 2) || key == SR(3, 4, 1, 1, 2)) && cpu->el < 3 &&
        cpu->m->start_el >= 3 && (cpu->cptr[3] >> 31 & 1))
        return 3;
    return 0;
}

/* Which exception level an access to the interrupt controller traps to, or 0. */
static unsigned gic_trap(const struct cpu *cpu, unsigned key)
{
    bool fiq, irq, sgi = (key & ~7u) == SR(3, 0, 12, 11, 0) && (key & 7) >= 5;

    if (key >> 11 != 0x18 || cpu->el == 3 ||
        ((key >> 7 & 15) != 12 && key != SR(3, 0, 4, 6, 0)) || (key >> 3 & 15) < 6)
        return 0;
    if (cpu->el == 1 && cpu->m->start_el >= 2 && !cpu->secure) {
        if (gic_hyp_traps(&cpu->m->gic, cpu->index, key) ||
            (sgi && (cpu->hcr & (HCR_IMO | HCR_FMO))))
            return 2;
    }
    if (cpu->m->start_el < 3)
        return 0;
    /* Registers of one group care about one interrupt type, the others about both. */
    fiq = (key & ~7u) == SR(3, 0, 12, 8, 0) || key == SR(3, 0, 12, 12, 6);
    irq = !fiq && ((key & ~7u) == SR(3, 0, 12, 9, 0) || (key & ~7u) == SR(3, 0, 12, 12, 0)) &&
          key != SR(3, 0, 12, 12, 4);
    if (key == SR(3, 0, 12, 12, 5))                 /* SRE */
        return 0;
    if ((fiq && !(cpu->scr & SCR_FIQ)) || (irq && !(cpu->scr & SCR_IRQ)) ||
        (!fiq && !irq && (cpu->scr & (SCR_FIQ | SCR_IRQ)) != (SCR_FIQ | SCR_IRQ)))
        return 0;
    if (cpu->el == 1 && (cpu->hcr & (fiq ? HCR_FMO : irq ? HCR_IMO : HCR_FMO | HCR_IMO)))
        return 0;                                   /* the virtual interface */
    return 3;
}

/* GCR, RGSR, TFSR_ELx and TFSRE0 */
static bool tag_register(unsigned key)
{
    return key == SR(3, 0, 1, 0, 5) || key == SR(3, 0, 1, 0, 6) || key == SR(3, 0, 5, 6, 0) ||
           key == SR(3, 0, 5, 6, 1) || key == SR(3, 4, 5, 6, 0);
}

static bool fp_register(unsigned key)
{
    return key == SR(3, 3, 4, 4, 0) || key == SR(3, 3, 4, 4, 1);
}

static enum step_result move_register(struct cpu *cpu, uint32_t insn)
{
    unsigned key = insn >> 5 & 0xffff, rt = bits(insn, 4, 0);
    bool read = bit(insn, 21), ok;
    uint64_t v;

    if (cpu->el < minimum_el(key)) {
        /* FEAT_IDST: reads of the ID registers from EL0 trap with a syndrome. */
        if (cpu->el == 0 && read && (key >> 14) == 3 && (key >> 7 & 15) == 0 &&
            (key >> 11 & 7) <= 1)
            return sysreg_trap(cpu, insn, 0);
        return STEP_UNDEF;
    }
    if (cpu->el == 0 && !el0_allowed(cpu, key, read)) {
        if (key == SR(3, 3, 13, 0, 3) || (key == SR(3, 3, 14, 0, 0) && !read))
            return STEP_UNDEF;
        return sysreg_trap(cpu, insn, 0);
    }
    if (key == SR(3, 7, 14, 2, 0) || key == SR(3, 7, 14, 2, 1) || key == SR(3, 7, 14, 2, 2))
        if (cpu->el < 3 && !(cpu->secure && cpu->el == 1))
            return STEP_UNDEF;
    if (fp_control_trap(cpu, key))
        return sysreg_trap(cpu, insn, fp_control_trap(cpu, key));
    if (pauth_key_half(cpu, key)) {
        if (cpu->m->start_el >= 2 && cpu->el < 2 && !(cpu->hcr & HCR_APK))
            return sysreg_trap(cpu, insn, 2);
        if (cpu->m->start_el >= 3 && cpu->el < 3 && !(cpu->scr & SCR_APK))
            return sysreg_trap(cpu, insn, 3);
    }
    if (tag_register(key) && cpu->el < 3) {
        if (cpu->el == 1 && cpu->m->start_el >= 2 && !(cpu->hcr & HCR_ATA))
            return sysreg_trap(cpu, insn, 2);
        if (cpu->m->start_el >= 3 && !(cpu->scr & SCR_ATA))
            return sysreg_trap(cpu, insn, 3);
    }
    if (cpu->m->start_el >= 2 && cpu->el < 2 && (cpu->hcr & register_traps(key, read)))
        return sysreg_trap(cpu, insn, 2);
    if (gic_trap(cpu, key))
        return sysreg_trap(cpu, insn, gic_trap(cpu, key));
    if (cpu->m->start_el >= 2 && cpu->el < 2) {     /* physical timer traps to EL2 */
        if (key == SR(3, 3, 14, 0, 1) && !(cpu->cnthctl & 1))
            return sysreg_trap(cpu, insn, 2);
        if ((key & ~7u) == SR(3, 3, 14, 2, 0) && !(cpu->cnthctl & 2))
            return sysreg_trap(cpu, insn, 2);
    }
    if (fp_register(key) && !fp_enabled(cpu))
        return STEP_TRAP;
    if ((key & ~(7u << 11)) == SR(3, 0, 1, 2, 0) && !sve_enabled(cpu, true))    /* ZCR_ELx */
        return STEP_TRAP;

    if (((key & ~(7u << 11)) == SR(3, 0, 1, 2, 6) || key == SR(3, 3, 4, 2, 2)) &&   /* SMCR_ELx, SVCR */
        !sme_enabled(cpu, SME_REGISTERS))
        return STEP_TRAP;
    if ((key == SR(3, 0, 1, 2, 4) || key == SR(3, 4, 1, 2, 5)) &&                   /* SMPRI, SMPRIMAP */
        !sme_enabled(cpu, SME_PRIORITY))
        return STEP_TRAP;
    if (key == SR(3, 3, 13, 0, 5) && cpu->m->start_el >= 3 && cpu->el < 3 && !(cpu->scr >> 41 & 1))
        return sysreg_trap(cpu, insn, 3);

    if (pmu_is_register(key)) {
        int target = pmu_trap(cpu, key, read);

        if (target >= 0 && !(key == SR(3, 3, 9, 14, 0) && !read && !cpu->el))
            return sysreg_trap(cpu, insn, (unsigned)target);
    }

    if (amu_is_register(key) && amu_trap(cpu, key) >= 0)
        return sysreg_trap(cpu, insn, (unsigned)amu_trap(cpu, key));

    if (read) {
        ok = pmu_is_register(key) ? pmu_read(cpu, key, &v) : amu_is_register(key) ? amu_read(cpu, key, &v) : read_register(cpu, key, &v);
        if (ok)
            set_zr(cpu, rt, true, v);
    } else {
        /* What was counted so far depends on the old value of MDCR_EL2. */
        if (key == SR(3, 4, 1, 1, 1))
            pmu_update(cpu);
        ok = pmu_is_register(key) ? pmu_write(cpu, key, reg_zr(cpu, rt))
           : amu_is_register(key) ? amu_write(cpu, key, reg_zr(cpu, rt))
                                  : write_register(cpu, key, reg_zr(cpu, rt));
    }
    if (!ok) {
        /*
         * Registers of Arm's own design, such as those of the cluster's performance monitor.
         * Like the rest of a phone's unknown hardware, they read as zero.
         */
        bool own = key >> 14 == 3 && (key >> 7 & 15) == 15 && cpu->m->board->stub_size;

        if (own && read)
            set_zr(cpu, rt, true, 0);
        if (cpu->m->verbose)
            fprintf(stderr, "g6emu: core %u: %s of unimplemented register "
                    "S%u_%u_C%u_C%u_%u at pc 0x%llx\n", cpu->index, read ? "read" : "write",
                    key >> 14, key >> 11 & 7, key >> 7 & 15, key >> 3 & 15, key & 7,
                    (unsigned long long)cpu->pc);
        if (!own)
            return STEP_UNDEF;
    }
    cpu->pc += 4;
    return STEP_OK;
}

/* With threads, only a core's own one touches its TLB. */
static void ask_for_flush(struct cpu *cpu, struct cpu *other, bool all, uint64_t request)
{
    pthread_spin_lock(&other->flush_lock);
    if (!all && other->nflush < FLUSH_MAX)
        other->flush[other->nflush++] = request;
    else
        other->nflush = FLUSH_MAX + 1;
    cpu_set_line(other, LINE_FLUSH, true);
    pthread_spin_unlock(&other->flush_lock);
    cpu->flush_asked |= 1u << other->index;
}

/*
 * DSB: wait until the others have done that. One that sleeps will before it goes on.
 * They may be waiting for this core at the same time.
 */
static void wait_for_flush(struct cpu *cpu)
{
    for (unsigned spins = 0; cpu->flush_asked; spins++) {
        struct cpu *other = &cpu->m->cpus[__builtin_ctz(cpu->flush_asked)];

        if (!(__atomic_load_n(&other->lines, __ATOMIC_SEQ_CST) & LINE_FLUSH) ||
            __atomic_load_n(&other->asleep, __ATOMIC_SEQ_CST))
            cpu->flush_asked &= cpu->flush_asked - 1;
        if (__atomic_load_n(&cpu->lines, __ATOMIC_RELAXED) & LINE_FLUSH)
            mmu_serve_flush(cpu);
        if (spins % 1000 == 999)
            sched_yield();
        else
            __builtin_ia32_pause();
    }
}

static void tlb_invalidate(struct cpu *cpu, unsigned key, uint64_t arg)
{
    unsigned op1 = key >> 11 & 7, crm = key >> 3 & 15, op2 = key & 7;
    bool page = (crm == 1 || crm == 3 || crm == 7) && (op2 & 1);
    bool range = (crm == 2 || crm == 5 || crm == 6) && (op2 & 1);
    bool broadcast = crm != 7 && crm != 6, all = false;
    uint64_t request = 0;

    /* Invalidating more than asked is always allowed. */
    if (page) {
        request = (uint64_t)sext(arg << 12, 56) + 1;
    } else if (range && bits((uint32_t)(arg >> 46), 1, 0) == 1) {       /* with 4K pages */
        uint64_t pages = ((arg >> 39 & 31) + 1) << (5 * (arg >> 44 & 3) + 1);

        request = (uint64_t)sext(arg << 12, 49) + pages;
        all = pages > 4095;
    } else if (op1 == 0 && op2 == 2 && (crm == 1 || crm == 3 || crm == 7)) {
        request = FLUSH_NONGLOBAL;                              /* by ASID */
    } else {
        all = true;
    }
    for (unsigned i = 0; i < cpu->m->ncpus; i++) {
        struct cpu *c = &cpu->m->cpus[i];

        if (c != cpu && !broadcast)
            continue;
        if (c != cpu && cpu->m->threaded)
            ask_for_flush(cpu, c, all, request);
        else if (all)
            mmu_flush(c);
        else
            mmu_flush_request(c, request);
    }
}

/* Data cache operations only need to report faults. Only programs need permission to clean. */
static enum step_result cache_op(struct cpu *cpu, uint64_t va, bool write)
{
    if (!mmu_lookup(cpu, va, write ? ACC_WRITE : ACC_READ, cpu->idx) &&
        (write || !cpu->el || cpu->fault.stage2 || (cpu->fault.fsc & ~3u) != FSC_PERMISSION)) {
        cpu->fault.cache_op = true;
        return STEP_FAULT;
    }
    cpu->pc += 4;
    return STEP_OK;
}

/* AT: translate an address into PAR_EL1. */
static enum step_result translate_op(struct cpu *cpu, uint64_t va, bool write,
                                     enum mmu_idx idx, bool stage2)
{
    if (!mmu_address_translate(cpu, va, write, idx, stage2, &cpu->par))
        return STEP_FAULT;
    cpu->pc += 4;
    return STEP_OK;
}

/* DC ZVA, GVA and GZVA: zero a block, set its tags, or both. */
static bool zero_block(struct cpu *cpu, uint64_t va, bool data, bool tags)
{
    static const uint8_t zero[16];
    uint64_t block = va & ~63ull;

    if (tags)
        return mte_store_tags(cpu, block, 64, va >> 56 & 15, data, cpu->idx);
    if (mem_zero(cpu, block, 64, cpu->idx))
        return true;
    if (!mem_check_tags(cpu, block, 64, true, cpu->idx))
        return false;
    for (unsigned i = 0; i < 64; i += 16)
        if (!mem_store(cpu, block + i, 16, zero, cpu->idx))
            return false;
    return true;
}

/*
 * Cache maintenance of tags, or of data and tags, does what it would do for
 * data: nothing but trap and fault.
 */
static unsigned untagged_op(unsigned key)
{
    switch (key) {
    case SR(1, 0, 7, 6, 3): case SR(1, 0, 7, 6, 5): return SR(1, 0, 7, 6, 1);
    case SR(1, 0, 7, 6, 4): case SR(1, 0, 7, 6, 6): return SR(1, 0, 7, 6, 2);
    case SR(1, 0, 7, 10, 4): case SR(1, 0, 7, 10, 6): return SR(1, 0, 7, 10, 2);
    case SR(1, 0, 7, 14, 4): case SR(1, 0, 7, 14, 6): return SR(1, 0, 7, 14, 2);
    case SR(1, 3, 7, 10, 3): case SR(1, 3, 7, 10, 5): return SR(1, 3, 7, 10, 1);
    case SR(1, 3, 7, 12, 3): case SR(1, 3, 7, 12, 5): return SR(1, 3, 7, 12, 1);
    case SR(1, 3, 7, 13, 3): case SR(1, 3, 7, 13, 5): return SR(1, 3, 7, 13, 1);
    case SR(1, 3, 7, 14, 3): case SR(1, 3, 7, 14, 5): return SR(1, 3, 7, 14, 1);
    }
    return key;
}

static enum step_result system_op(struct cpu *cpu, uint32_t insn)
{
    unsigned key = insn >> 5 & 0xffff, rt = bits(insn, 4, 0);
    uint64_t arg = reg_zr(cpu, rt), sctlr = cpu->sctlr[1];
    enum mmu_idx el1 = cpu->pan ? IDX_EL1_PAN : IDX_EL1;

    if (bit(insn, 21) || cpu->el < minimum_el(key))
        return STEP_UNDEF;                  /* no SYSL is implemented */
    key = untagged_op(key);
    cpu->tag_unchecked = false;
    if (cpu->el == 0 && !(sctlr & ((key & ~7u) == SR(1, 3, 7, 4, 0) ? SCTLR_DZE : SCTLR_UCI)))
        return sysreg_trap(cpu, insn, 0);
    if (cpu->m->start_el >= 2 && cpu->el < 2 && (cpu->hcr & system_op_traps(key)))
        return sysreg_trap(cpu, insn, 2);
    if ((key >> 7 & 15) == 8 || (key >> 7 & 15) == 9) {
        unsigned op1 = key >> 11 & 7;

        if (op1 != 0 && op1 != 4 && op1 != 6)
            return STEP_UNDEF;
        tlb_invalidate(cpu, key, arg);
        cpu->pc += 4;
        return STEP_OK;
    }
    switch (key) {
    case SR(1, 3, 7, 5, 1):                 /* IC IVAU */
    case SR(1, 3, 7, 10, 1): case SR(1, 3, 7, 11, 1): case SR(1, 3, 7, 12, 1):
    case SR(1, 3, 7, 13, 1): case SR(1, 3, 7, 14, 1):   /* DC CVAC, CVAU, CVAP, CVADP, CIVAC */
        return cache_op(cpu, arg, false);
    case SR(1, 0, 7, 6, 1):                 /* DC IVAC */
        return cache_op(cpu, arg, true);
    case SR(1, 3, 7, 4, 1): case SR(1, 3, 7, 4, 3): case SR(1, 3, 7, 4, 4):
        if (!zero_block(cpu, arg, (key & 7) != 3, (key & 7) != 1)) {
            cpu->fault.va = arg;            /* not where in the block it was */
            return STEP_FAULT;
        }
        break;
    case SR(1, 0, 7, 1, 0): case SR(1, 0, 7, 5, 0):     /* IC IALLUIS, IALLU */
    case SR(1, 0, 7, 6, 2): case SR(1, 0, 7, 10, 2): case SR(1, 0, 7, 14, 2):   /* set/way */
        break;
    case SR(1, 0, 7, 8, 0): return translate_op(cpu, arg, false, IDX_EL1, false);
    case SR(1, 0, 7, 8, 1): return translate_op(cpu, arg, true, IDX_EL1, false);
    case SR(1, 0, 7, 8, 2): return translate_op(cpu, arg, false, IDX_EL0, false);
    case SR(1, 0, 7, 8, 3): return translate_op(cpu, arg, true, IDX_EL0, false);
    case SR(1, 0, 7, 9, 0): return translate_op(cpu, arg, false, el1, false);
    case SR(1, 0, 7, 9, 1): return translate_op(cpu, arg, true, el1, false);
    case SR(1, 4, 7, 8, 0): return translate_op(cpu, arg, false, IDX_EL2, false);
    case SR(1, 4, 7, 8, 1): return translate_op(cpu, arg, true, IDX_EL2, false);
    case SR(1, 4, 7, 8, 4): return translate_op(cpu, arg, false, IDX_EL1, true);
    case SR(1, 4, 7, 8, 5): return translate_op(cpu, arg, true, IDX_EL1, true);
    case SR(1, 4, 7, 8, 6): return translate_op(cpu, arg, false, IDX_EL0, true);
    case SR(1, 4, 7, 8, 7): return translate_op(cpu, arg, true, IDX_EL0, true);
    case SR(1, 6, 7, 8, 0): return translate_op(cpu, arg, false, IDX_EL3, false);
    case SR(1, 6, 7, 8, 1): return translate_op(cpu, arg, true, IDX_EL3, false);
    default:
        return STEP_UNDEF;
    }
    cpu->pc += 4;
    return STEP_OK;
}

/* MSR (immediate): PSTATE fields. */
static enum step_result pstate_op(struct cpu *cpu, uint32_t insn)
{
    unsigned imm = bits(insn, 11, 8);

    switch (bits(insn, 18, 16) << 3 | bits(insn, 7, 5)) {
    case 0 << 3 | 5:                        /* SPSel */
        if (!cpu->el || imm > 1)
            return STEP_UNDEF;
        cpu_set_spsel(cpu, imm);
        break;
    case 0 << 3 | 3:                        /* UAO */
        if (!cpu->el || imm > 1)
            return STEP_UNDEF;
        cpu->uao = imm;
        break;
    case 0 << 3 | 4:                        /* PAN */
        if (!cpu->el || imm > 1)
            return STEP_UNDEF;
        cpu->pan = imm;
        cpu_pstate_changed(cpu);
        break;
    case 3 << 3 | 1:                        /* SSBS */
        if (imm > 1)
            return STEP_UNDEF;
        cpu->ssbs = imm;
        break;
    case 3 << 3 | 2:                        /* DIT */
        if (imm > 1)
            return STEP_UNDEF;
        cpu->dit = imm;
        break;
    case 3 << 3 | 3:                        /* SMSTART, SMSTOP */
        if (!(imm & 6) || (imm & 8))
            return STEP_UNDEF;
        if (!sme_enabled(cpu, SME_REGISTERS))
            return STEP_TRAP;
        sme_set_mode(cpu, imm & 2 ? imm & 1 : cpu->sm, imm & 4 ? imm & 1 : cpu->za_on);
        break;
    case 3 << 3 | 4:                        /* TCO */
        if (imm > 1)
            return STEP_UNDEF;
        cpu->tco = imm;
        break;
    case 3 << 3 | 6: case 3 << 3 | 7:       /* DAIFSet, DAIFClr */
        if (!cpu->el && !(cpu->sctlr[1] & SCTLR_UMA))
            return sysreg_trap(cpu, insn, 0);
        if (insn & 0x20)
            cpu->daif &= ~imm;
        else
            cpu->daif |= imm;
        cpu_check_lines(cpu);
        break;
    default:
        return STEP_UNDEF;
    }
    cpu->pc += 4;
    return STEP_OK;
}

/* WFI, WFE and their timed forms. ti: 0 WFI, 1 WFE, 2 WFIT, 3 WFET. */
static enum step_result wait_event(struct cpu *cpu, unsigned ti, unsigned rt)
{
    unsigned target = 0;
    bool wfe = ti & 1;

    if (wfe && cpu->event) {                /* so does this, after SEVL */
        cpu->event = false;
        cpu->pc += 4;
        return STEP_OK;
    }
    if (!wfe && cpu_irq_pending(cpu)) {     /* completes at once, without trapping */
        cpu->pc += 4;
        return STEP_OK;
    }
    if (cpu->el == 0 && !(cpu->sctlr[1] & (wfe ? SCTLR_NTWE : SCTLR_NTWI)))
        target = 1;
    else if (cpu->el < 2 && cpu->m->start_el >= 2 && (cpu->hcr & (wfe ? HCR_TWE : HCR_TWI)))
        target = 2;
    else if (cpu->el < 3 && cpu->m->start_el >= 3 && (cpu->scr & (wfe ? SCR_TWE : SCR_TWI)))
        target = 3;
    if (target) {
        trap(cpu, EC_WFX, 1u << 24 | 0xeu << 20 | ti);
        cpu->trap.target_el = target;
        return STEP_TRAP;
    }
    cpu->pc += 4;
    /*
     * WFE may return at any time, so it just gives up this core's turn. So
     * does WFIT, whose timeout would otherwise need its own wake-up.
     */
    (void)rt;
    if (ti == 0)
        cpu->waiting = true;
    else
        cpu->yield = true;
    return STEP_OK;
}

enum step_result exec_system(struct cpu *cpu, uint32_t insn)
{
    unsigned rt = bits(insn, 4, 0);

    if (bits(insn, 20, 19) >= 2)
        return move_register(cpu, insn);
    if (bits(insn, 20, 19) == 1)
        return system_op(cpu, insn);
    if ((insn & 0xfffff01f) == 0xd503201f) {            /* hints */
        unsigned hint = bits(insn, 11, 5);

        if (hint == 2)
            return wait_event(cpu, 1, 31);
        if (hint == 3)
            return wait_event(cpu, 0, 31);
        if (hint == 16 && virtual_serror(cpu) && (cpu->lines & LINE_VSE)) {
            /* ESB: a pending virtual SError that is masked is only recorded. */
            cpu->vdisr = 1ull << 31 | (cpu->vsesr & 0x1ffffff);
            cpu->hcr &= ~HCR_VSE;
            cpu_set_line(cpu, LINE_VSE, false);
        }
        if (hint == 5)                                  /* SEVL */
            cpu->event = true;
        cpu->yield = hint == 1;                         /* YIELD */
        return pauth_hint(cpu, hint);                   /* or nothing at all */
    } else if ((insn & 0xffffffc0) == 0xd5031000) {     /* WFET, WFIT */
        return wait_event(cpu, 2 | !bit(insn, 5), rt);
    } else if ((insn & 0xfffff01f) == 0xd503301f) {
        switch (bits(insn, 7, 5)) {
        case 2: cpu->excl_valid = false; break;         /* CLREX */
        case 6: break;                                  /* ISB */
        case 4: case 5:                                 /* DSB, DMB */
            /* The host only lets loads overtake earlier stores. */
            if (cpu->m->threaded && (bits(insn, 9, 8) == 3 || !bits(insn, 9, 8)))
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (!bit(insn, 5))
                wait_for_flush(cpu);
            break;
        case 7:                                         /* SB */
            if (bits(insn, 11, 8))
                return STEP_UNDEF;
            break;
        case 1:                                         /* DSB nXS */
            if (bits(insn, 9, 8) != 2)
                return STEP_UNDEF;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            wait_for_flush(cpu);
            break;
        default: return STEP_UNDEF;
        }
    } else if (insn == 0xd500401f) {                    /* CFINV */
        cpu->c = !cpu->c;
    } else if (insn == 0xd500403f) {                    /* XAFLAG */
        bool z = cpu->z, c = cpu->c;

        cpu->n = !c && !z;
        cpu->z = z && c;
        cpu->c = c || z;
        cpu->v = !c && z;
    } else if (insn == 0xd500405f) {                    /* AXFLAG */
        cpu->n = false;
        cpu->z |= cpu->v;
        cpu->c = cpu->c && !cpu->v;
        cpu->v = false;
    } else if ((insn & 0xfff8f01f) == 0xd500401f) {
        return pstate_op(cpu, insn);
    } else {
        return STEP_UNDEF;
    }
    cpu->pc += 4;
    return STEP_OK;
}
