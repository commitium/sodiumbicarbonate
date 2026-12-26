/* One AArch64 core. */
#ifndef G6_CPU_H
#define G6_CPU_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "cpu/fp.h"
#include "mem/bus.h"

struct machine;

enum step_result {
    STEP_OK,
    STEP_UNDEF,     /* unallocated, or not implemented */
    STEP_FAULT,     /* memory access failed; see cpu->fault */
    STEP_TRAP,      /* synchronous exception; see cpu->trap */
    STEP_EXIT,      /* program asked to stop; see machine exit_code */
    STEP_FATAL,     /* emulator cannot continue; message already printed */
};

#define MAX_VL 64       /* bytes in the longest vector */

/* A Z register. The lowest 16 bytes are the V register. */
union vreg {
    uint64_t d[MAX_VL / 8];
    uint32_t s[MAX_VL / 4];
    uint16_t h[MAX_VL / 2];
    uint8_t b[MAX_VL];
};

/* Fault status codes, without the level where there is one. */
enum {
    FSC_ADDR_SIZE = 0x00, FSC_TRANSLATION = 0x04, FSC_ACCESS = 0x08, FSC_PERMISSION = 0x0c,
    FSC_EXTERNAL = 0x10, FSC_TAG = 0x11, FSC_EXTERNAL_WALK = 0x14, FSC_ALIGNMENT = 0x21,
};

struct mem_fault {
    uint64_t va, ipa;
    unsigned fsc;
    bool write;
    bool fetch;
    bool cache_op;
    bool stage2, s1ptw;
};

struct trap {
    unsigned ec;
    uint32_t iss;
    unsigned target_el;     /* minimum target; 0 means the usual routing */
    bool after;             /* return address is the next instruction */
    bool has_far;
    uint64_t far;
};

#define TLB_BITS 9
#define TLB_SIZE (1u << TLB_BITS)
/*
 * Flags in tags, which make them different from any page's address. Not in the lowest
 * bits, as translated code leaves those of a misaligned address in what it compares.
 */
#define TLB_INVALID 0x100ull
#define TLB_CHECKED 0x200ull    /* tag checks may be needed */
#define TLB_DEVICE 0x400ull     /* not RAM */
#define TLB_OTHER_CHECK 0x800ull        /* with TLB_CHECKED: by other rules than those of EL1 */

struct tlb_entry {
    uint64_t tag_r, tag_w, tag_x;   /* the page as last addressed, with an ignored top byte */
    uint64_t addend;                /* from an address in that page to the host's */
    struct jit_page *code;          /* its translations, or NULL */
    uint8_t *host;                  /* NULL when the page is not RAM */
    uint64_t page;                  /* without the top byte */
    uint64_t frame : 48;            /* physical page number */
    bool guarded : 1;               /* BTI applies to code in this page */
    bool normal : 1;                /* unaligned accesses allowed */
    bool global : 1;
    bool tagged : 1;                /* the memory has allocation tags */
    unsigned lg_size : 6;           /* of the mapping: 12, or more for a block */
};
_Static_assert(sizeof(struct tlb_entry) == 64, "jit.c relies on this");

/*
 * The second level, which keeps the entries of several address spaces. An entry is valid
 * if it is of the current generation of its kind, so that all of a kind can go at once.
 */
#define TLB2_SETS 1024
#define TLB2_WAYS 4
struct tlb2_entry {
    struct tlb_entry e;
    unsigned generation;
    uint16_t asid;                  /* unless the entry is global */
    uint8_t idx;
};

struct pauth_key {
    uint64_t lo, hi;
};

/* Codes computed lately: most are for a function's return address, twice. */
#define PAUTH_CACHE 256
struct pauth_result {
    uint64_t data, modifier, code;
    struct pauth_key key;
};

/*
 * Pointers signed or authenticated lately with one of the keys for instructions, where
 * translated code looks. It stands for the key and all else that matters, and 1 for not known.
 */
#define PAUTH_KNOWN 512
#define PAUTH_UNKNOWN 1
struct pauth_known {
    uint64_t pointer, modifier, result, context;
};

/* The first four are driven by the interrupt controller, the rest is HCR_EL2.{VF,VI,VSE}. */
enum cpu_line {
    LINE_IRQ = 1, LINE_FIQ = 2, LINE_VIRQ = 4, LINE_VFIQ = 8,
    LINE_VF = 16, LINE_VI = 32, LINE_VSE = 64,
    LINE_STEP = 128,        /* not an interrupt: software step may be on */
    LINE_FLUSH = 256,       /* nor this: another core's TLB maintenance is waiting */
    LINE_SECURE = 512,      /* an interrupt for the secure world, which this core is not in */
};

/* Translation contexts with separate TLBs. */
enum mmu_idx { IDX_EL0, IDX_EL1, IDX_EL1_PAN, IDX_EL2, IDX_EL3, NUM_IDX };

#define PMU_COUNTERS 6
#define FLUSH_MAX 16

/* Performance monitors. Bit 31 of the masks is the cycle counter, count[PMU_COUNTERS]. */
struct pmu {
    uint64_t count[PMU_COUNTERS + 1], type[PMU_COUNTERS + 1];
    uint64_t control, enable, overflow, interrupt, select, user;
    uint64_t last;          /* cpu->ticks up to where they have been counted */
    unsigned el;            /* the exception level since then */
};

struct cpu {
    union {
        struct {
            uint64_t x[31];
            uint64_t zero;      /* always 0 */
            uint64_t unused;    /* writes to register 31 may go here */
            uint64_t sp;        /* the selected stack pointer */
        };
        uint64_t r[34];         /* all of these by number, for fast.c */
    };
    uint64_t pc;
    bool n, z, c, v;

    /* Instruction fetch window: one page. */
    uint64_t fetch_va;
    const uint8_t *fetch_host;
    struct fast_op *fetch_ops;  /* the decoded instructions of the page */
    struct jit_page *fetch_code;    /* and their translations */
    uint64_t fetch_flags;           /* bit 48: guarded, as in the TLB entry */

    /* For translated code; see jit.c. */
    int jit_left;                   /* instructions that may still run */
    unsigned jit_lines;             /* the interrupt lines that have been dealt with */
    unsigned landing_btype;         /* BTYPE after the last indirect branch, */
    int landing_left;               /* and jit_left then */
    bool jit_vectors;               /* vectors_ready(), and nothing checks alignment */
    bool jit_fp;                    /* floating point is as on the host; see jit.c */

    bool waiting;               /* in WFI */
    bool powered_down;          /* by a PSCI suspend; resumes as follows */
    uint64_t resume_entry, resume_context;
    bool online;
    bool yield;                 /* end this core's turn */
    bool event;                 /* the event register, for WFE */

    union vreg vr[32];
    uint64_t p[16], ffr;    /* SVE predicates, a bit for each byte */
    unsigned vl;            /* vector length in bytes, set for each SVE instruction */
    uint64_t zcr[4];

    /* SME. In streaming mode (sm), vectors have the length that SMCR_ELx gives. */
    bool sm, za_on;                     /* PSTATE.SM and PSTATE.ZA */
    uint64_t smcr[4], smprimap, tpidr2;
    union vreg za[MAX_VL], zt0;         /* rows of the matrix, and the lookup table */
    struct fp_state fp;     /* FPSR flags and decoded FPCR */
    uint32_t fpcr;

    bool secure;            /* in the secure world: see trusty.h */

    /* PSTATE */
    unsigned el;
    bool spsel;
    unsigned daif;          /* D = 8, A = 4, I = 2, F = 1 */
    bool pan, uao, dit, ssbs, ss, il, tco;
    unsigned btype;         /* how the last instruction branched here, for BTI */
    enum mmu_idx idx;       /* derived: context for normal data accesses */

    /* Registers banked by exception level; index 0 is only used by some. */
    uint64_t sp_el[4], elr[4], spsr[4], esr[4], far[4], vbar[4], sctlr[4], tcr[4];
    uint64_t ttbr0[4], ttbr1[4], mair[4], amair[4], afsr0[4], afsr1[4], actlr[4];
    uint64_t tpidr[4], tpidrro, contextidr[4];
    uint64_t cpacr, cptr[4], hcr, vttbr, vtcr, hpfar, mdcr[4], hstr, scr, par;
    uint64_t vpidr, vmpidr, mdscr, osdlr, oslsr, csselr, disr, vsesr, vdisr;
    bool stepped, stepped_exclusive;    /* an instruction ran since the last exception, a load-exclusive */
    uint64_t dbgbvr[2], dbgbcr[2], dbgwvr[2], dbgwcr[2], lor[4];
    uint64_t cntkctl, cnthctl, cntvoff, cntps_ctl, cntps_cval;
    uint64_t cntp_ctl, cntp_cval, cntv_ctl, cntv_cval, cnthp_ctl, cnthp_cval;
    uint64_t midr, mpidr;

    uint64_t ticks;         /* instructions run, for the performance monitors */
    struct pmu pmu;
    uint32_t amcr, amuserenr;   /* activity monitors */

    uint64_t gcr, rgsr, tfsr[4];        /* MTE; tfsr[0] is TFSRE0_EL1 */
    bool tag_unchecked;     /* accesses of the current instruction are not tag checked */

    struct pauth_key pauth_keys[5];     /* by enum pauth_kind */
    struct pauth_result pauth_cache[PAUTH_CACHE];
    uint64_t pauth_context[2];          /* for keys A and B */
    struct pauth_known pauth_known[2][PAUTH_KNOWN];     /* signed, authenticated */

    /* Exclusive monitor. Success requires memory to still hold the value. */
    bool excl_valid;
    uint64_t excl_addr, excl_val[2];
    unsigned excl_size;

    struct tlb_entry tlb[NUM_IDX][TLB_SIZE];
    unsigned tlb_used;      /* contexts with anything in there, a bit for each */
    bool tlb_large[2];      /* block mappings cached in the low / high VA half, */
    bool tlb2_large[2];     /* and in the second level */
    unsigned tlb2_generation[4], tlb2_next;     /* + 1 for global entries, + 2 for blocks */
    struct tlb2_entry tlb2[TLB2_SETS][TLB2_WAYS];

    struct mem_fault fault;
    struct trap trap;

    unsigned flush_asked;       /* cores whose TLB maintenance a DSB must wait for */

    struct bus *bus;
    uintptr_t tag_bias;     /* a sixteenth of a host address plus this is where its tag is */
    struct machine *m;
    unsigned index;

    /* From here on, other cores' threads take part, and a reset changes nothing. */
    struct jit *jit;            /* NULL to interpret everything */
    bool in_jit;                /* may be using translations */
    unsigned jit_generation;    /* the one that pointers to translations are from */
    unsigned lines;             /* pending interrupts: enum cpu_line */
    bool asleep;                /* its thread is not running guest code */
    pthread_cond_t wake;
    uint64_t clock;             /* guest time that this core has got to */
    pthread_spinlock_t flush_lock;
    /* What to drop from the TLB: see mmu_flush_request(). More than fit is everything. */
    unsigned nflush;
    uint64_t flush[FLUSH_MAX];
};

void cpu_reset(struct cpu *cpu, struct machine *m, unsigned index, uint64_t pc, unsigned el);
/* Run up to n instructions; stops early on anything but STEP_OK, WFI or yield. */
enum step_result cpu_run(struct cpu *cpu, unsigned n, unsigned *executed);
/* Execute one instruction without taking exceptions; used by the decode probe. */
enum step_result cpu_decode_exec(struct cpu *cpu, uint32_t insn);

/* Does BTI apply to the code being run? */
static inline bool fetch_guarded(const struct cpu *cpu) { return cpu->fetch_flags >> 48 & 1; }
/* Make the PC's page the fetch window. False if that faults. */
bool cpu_fetch_page(struct cpu *cpu);
/* Whether BTI lets an indirect branch of this type land on an instruction. */
bool cpu_valid_landing(const struct cpu *cpu, uint32_t insn, unsigned btype);

uint32_t cpu_pack_pstate(const struct cpu *cpu);
static inline void cpu_set_line(struct cpu *cpu, enum cpu_line line, bool on)
{
    if (on)
        __atomic_fetch_or(&cpu->lines, line, __ATOMIC_SEQ_CST);
    else
        __atomic_fetch_and(&cpu->lines, ~(unsigned)line, __ATOMIC_SEQ_CST);
}
/* After a change of a key, the exception level or the registers that control these. */
static inline void cpu_pauth_changed(struct cpu *cpu)
{
    cpu->pauth_context[0] = cpu->pauth_context[1] = PAUTH_UNKNOWN;
}

/*
 * After a change of what is masked: make translated code stop, as an interrupt may be due.
 * At once, because it may be masked again two instructions later.
 */
static inline void cpu_check_lines(struct cpu *cpu)
{
    if (__atomic_load_n(&cpu->lines, __ATOMIC_RELAXED))
        cpu->jit_lines = ~0u;
}
bool cpu_irq_pending(const struct cpu *cpu);    /* wakes WFI even when masked */

/* a64_table.c: the generated encoding table. */
struct a64_encoding {
    uint32_t mask, value;
    const char *name, *features;
    uint32_t exclude[3][2];
};
const struct a64_encoding *a64_lookup(uint32_t insn);
bool a64_supported(const struct a64_encoding *e);
extern const struct a64_encoding a64_encodings[];
extern const unsigned a64_nencodings;

/* pmu.c */
void pmu_update(struct cpu *cpu);           /* count up to now; needed at changes of EL */
void pmu_update_line(struct cpu *cpu);      /* the interrupt */

#endif
