/*
 * The translator. Its unit is the block: instructions that run one after the other, up to
 * a branch or the end of the page.
 *
 * - Guest registers live in struct cpu. Within a block, host registers hold those in use,
 *   and changed ones are written back at its end and before anything outside is called.
 * - Common instructions become host instructions. For others the block calls the
 *   interpreter's handler, and those that may change how code runs (most system
 *   instructions, exceptions) end the block and are left to the interpreter.
 * - Each block first compares the instructions it was made from with those in memory. So
 *   changes to code need no attention, and a page's translations hold wherever it is mapped.
 * - It also looks at the interrupt lines and at how many instructions may still run.
 * - A block ends with a jump to the next one if that is in the same page. Otherwise it finds
 *   it through the TLB, whose entries lead to a table of the page's blocks.
 * - cpu->pc is only right when something needs it: a block knows its offset in the page, and
 *   cpu->fetch_va is the page.
 *
 * All cores share the translations. Making one takes a lock, finding and running one does
 * not: a block is published when it is complete, and jumps are changed in one write. When
 * the memory for them is full, all are thrown away, once no core is running any.
 *
 * What is rarely needed goes to a memory area of its own, to keep the rest close together.
 */
#include "cpu/jit.h"

#ifndef __x86_64__

struct jit *jit_new(void) { return NULL; }
void jit_free(struct jit *j) { (void)j; }
void jit_add(struct jit *j, struct cpu *cpu) { (void)j; (void)cpu; }
struct jit_page *jit_page(struct jit *j, const uint8_t *host) { (void)j; (void)host; return NULL; }
unsigned jit_run(struct cpu *cpu) { (void)cpu; return JIT_STEP; }

#else

#include <immintrin.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "cpu/fast.h"
#include "cpu/internal.h"
#include "cpu/simd.h"
#include "mem/mmu.h"
#include "soc/machine.h"

/* All of this has to be within the 1 GB that MAP_32BIT is good for. Used as needed. */
#define CODE_SIZE (256u << 20)
#define COLD_SIZE (384u << 20)      /* what is rarely needed, behind the code */
#define DATA_SIZE (160u << 20)      /* constants and struct fast_op, behind that */
#define BLOCK_ROOM (64u << 10)      /* more than one block can take, of each */
#define MAX_PAGES 65536
#define HASH_SIZE 65536
#define MAX_INSNS 64

struct jit_page {
    uint32_t block[1024];           /* addresses of translations; 0 for none yet */
    const uint8_t *host;
    struct jit_page *next;
};

/* A detour of a block, for what is rare. Emitted behind it. */
struct detour {
    uint8_t *jump[4];               /* the jumps to it: where their distances are */
    unsigned jumps;
    uint8_t *resume;
    unsigned index;                 /* of the instruction in the block */
    uint32_t op;
    bool only_fail;                 /* the handler was called already, and failed */
    bool leave;                     /* it was, and the block ends here: see cpu_check_lines() */
    /* For memory accesses: the jump here when the TLB says no, the check of the tag that may
       be the reason, and where to go on if it is fine. */
    uint8_t *no_match, *check, *match;
    /* For floating point: a result that is not a normal number may still be a right one. */
    uint8_t *doubtful, *fine;       /* the jump here, and where to go if it is */
    enum { ALL_ZEROS, IF_ONE_IS, IF_FIRST_IS, IF_ALL_ARE, NO_ZERO } zeros;     /* which zeros are right */
    enum fp_type { S_SCALAR, D_SCALAR, S_VECTOR, S_PAIR, D_VECTOR } type;
    uint8_t rn, ra;
    int8_t before[16], after[16];   /* guest registers in the host's registers */
    uint16_t dirty;
};

/* A jump to a block that there was no translation of yet. */
struct missing {
    uint8_t *site;                  /* where its distance is */
    int offset;
};

struct jit {
    uint8_t *base, *p, *start;      /* p: where to write; start: behind the shared parts */
    uint8_t *cold;                  /* goes up from base + CODE_SIZE */
    uint8_t *data;                  /* and this from the end of that */
    struct jit_page *pages, *hash[HASH_SIZE];
    unsigned npages, generation;
    pthread_mutex_t lock;           /* for all of this, except to read hash */
    bool full, closing;             /* no room; being emptied, so keep out */
    struct cpu *cpus[G6_NCORES];
    unsigned ncpus;
    /* Shared parts. */
    uint8_t *enter, *leave, *leave_step, *lookup, *lookup_indirect, *miss, *fault, *link, *stale, *undo;
    uint8_t *check_tags[2][3];      /* for reads and writes, by how many granules they can touch */

    /* The block being translated. */
    const struct cpu *cpu;
    struct jit_page *page;
    unsigned offset;                /* of its first instruction in the page */
    unsigned index;                 /* of the current one in the block */
    int8_t guest[16];               /* which guest register a host register holds, or -1 */
    int8_t where[34];               /* and the other way around */
    uint16_t dirty, pinned;
    unsigned used[16], clock;       /* to find the one not used for longest */
    enum { NONE, AFTER_ADD, AFTER_SUB, AFTER_LOGIC } flags;     /* what the host's flags are */
    bool sp_aligned;                /* known to be */
    struct detour detours[MAX_INSNS * 2];
    unsigned ndetours;
    struct missing missing[4];
    unsigned nmissing;
    uint32_t entry;
};

/* ---- Writing x86-64 instructions ---- */

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
/*
 * RBX is the struct cpu, R12 the TLB of the current translation context, R13 the page
 * of code in host memory. RAX, RCX and RDX are for use within an instruction.
 */
#define POOL (1u << RBP | 1u << R14 | 1u << R15 | 1u << RSI | 1u << RDI | 1u << R8 | 1u << R9 | \
              1u << R10 | 1u << R11)
#define PRESERVED (1u << RBP | 1u << R14 | 1u << R15)   /* by C functions */

/* Opcodes: the byte, and these. */
enum { OF = 0x0f00, P66 = 0x10000, PF3 = 0x20000, BYTE = 0x40000 };
enum {
    ADD = 0x01, OR = 0x09, AND = 0x21, SUB = 0x29, XOR = 0x31, CMP = 0x39, TEST = 0x85, MOV = 0x89,
    LOAD = 0x8b, LEA = 0x8d, MOVSXD = 0x63, IMUL = OF | 0xaf, MOVZXB = OF | 0xb6, MOVZXH = OF | 0xb7,
    MOVSXB = OF | 0xbe, MOVSXH = OF | 0xbf, STOREB = BYTE | 0x88, STOREH = P66 | 0x89, LZCNT = PF3 | OF | 0xbd,
};
/* Conditions. */
enum { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G,
       ALWAYS, NEVER };
/* Shifts and other operations that are the reg field of an opcode. */
enum { ROL, ROR, X2, X3, SHL, SHR, X6, SAR };

#define CPU(field) ((int)offsetof(struct cpu, field))
#define TLB(field) ((int)offsetof(struct tlb_entry, field))

static void byte(struct jit *j, unsigned v) { *j->p++ = (uint8_t)v; }
static void word(struct jit *j, uint32_t v) { memcpy(j->p, &v, 4); j->p += 4; }
static void quad(struct jit *j, uint64_t v) { memcpy(j->p, &v, 8); j->p += 8; }

static uint32_t address(const void *p) { return (uint32_t)(uintptr_t)p; }   /* all is below 2 GB */

/* Prefixes, REX and the opcode. */
static void opcode(struct jit *j, bool wide, int op, int reg, int index, int base, bool rm_is_reg)
{
    unsigned rex = (unsigned)wide << 3 | (reg >> 3 & 1) << 2 | (index >> 3 & 1) << 1 | (base >> 3 & 1);
    int low = op & 0xffff;

    if (low != MOV && low != LOAD && low != LEA && low != MOVSXD && low != 0x88 && low != 0xc7 && low != 0xc6 &&
        (low < 0x0f40 || low > 0x0f4f) && (low < 0x0f90 || low > 0x0f9f) && low != MOVZXB && low != MOVZXH &&
        low != MOVSXB && low != MOVSXH)
        j->flags = NONE;
    if (op & P66)
        byte(j, 0x66);
    if (op & PF3)
        byte(j, 0xf3);
    /* Without REX, 4 to 7 would be AH to BH. */
    if (rex || ((op & BYTE) && reg >= 4) || (rm_is_reg && base >= 4 && (low == MOVZXB || low == MOVSXB || (op & BYTE))))
        byte(j, 0x40 | rex);
    if (op & OF)
        byte(j, 0x0f);
    byte(j, op & 0xff);
}

/* op with a register as its other operand; for op MOV and the like, to = from. */
static void rr(struct jit *j, bool wide, int op, int reg, int rm)
{
    opcode(j, wide, op, reg, 0, rm, true);
    byte(j, 0xc0 | (reg & 7) << 3 | (rm & 7));
}

static void memory_operand(struct jit *j, int reg, int base, int index, int scale, int disp)
{
    unsigned mod = !disp && (base & 7) != RBP ? 0 : disp == (int8_t)disp ? 1 : 2;

    if (index >= 0 || (base & 7) == RSP) {
        byte(j, mod << 6 | (reg & 7) << 3 | 4);
        byte(j, (unsigned)scale << 6 | (index >= 0 ? index & 7 : 4) << 3 | (base & 7));
    } else {
        byte(j, mod << 6 | (reg & 7) << 3 | (base & 7));
    }
    if (mod == 1)
        byte(j, (unsigned)disp);
    else if (mod == 2)
        word(j, (uint32_t)disp);
}

/* With [base + (index << scale) + disp]; index -1 for none. */
static void rx(struct jit *j, bool wide, int op, int reg, int base, int index, int scale, int disp)
{
    opcode(j, wide, op, reg, index < 0 ? 0 : index, base, false);
    memory_operand(j, reg, base, index, scale, disp);
}

static void rm(struct jit *j, bool wide, int op, int reg, int base, int disp)
{
    rx(j, wide, op, reg, base, -1, 0, disp);
}

static void mov(struct jit *j, bool wide, int to, int from)
{
    if (to != from || !wide)
        rr(j, wide, MOV, from, to);
}

/* op: ADD, OR, AND, SUB, XOR or CMP. */
static void alu_imm(struct jit *j, bool wide, int op, int reg, int32_t imm)
{
    bool small = imm == (int8_t)imm;

    opcode(j, wide, small ? 0x83 : 0x81, 0, 0, reg, true);
    byte(j, 0xc0 | (op & 0x38) | (reg & 7));
    if (small)
        byte(j, (unsigned)imm);
    else
        word(j, (uint32_t)imm);
}

static void alu_mem_imm(struct jit *j, bool wide, int op, int base, int disp, int32_t imm)
{
    bool small = imm == (int8_t)imm;

    opcode(j, wide, small ? 0x83 : 0x81, 0, 0, base, false);
    memory_operand(j, op >> 3 & 7, base, -1, 0, disp);
    if (small)
        byte(j, (unsigned)imm);
    else
        word(j, (uint32_t)imm);
}

static void cmp_byte(struct jit *j, int disp, unsigned imm)
{
    opcode(j, false, 0x80, 0, 0, RBX, false);
    memory_operand(j, 7, RBX, -1, 0, disp);
    byte(j, imm);
}

static void shift_imm(struct jit *j, bool wide, int kind, int reg, unsigned amount)
{
    if (!amount)
        return;
    opcode(j, wide, 0xc1, 0, 0, reg, true);
    byte(j, 0xc0 | (unsigned)kind << 3 | (reg & 7));
    byte(j, amount);
}

static void mov_imm(struct jit *j, int reg, uint64_t v)
{
    if (v == (uint32_t)v) {
        if (reg >= 8)
            byte(j, 0x41);
        byte(j, 0xb8 | (reg & 7));
        word(j, (uint32_t)v);
    } else if ((int64_t)v == (int32_t)v) {
        opcode(j, true, 0xc7, 0, 0, reg, true);
        byte(j, 0xc0 | (reg & 7));
        word(j, (uint32_t)v);
    } else {
        byte(j, 0x48 | (reg >= 8));
        byte(j, 0xb8 | (reg & 7));
        quad(j, v);
    }
}

/* NOT, which leaves the flags alone. */
static void invert(struct jit *j, bool wide, int reg)
{
    int flags = j->flags;

    opcode(j, wide, 0xf7, 0, 0, reg, true);
    byte(j, 0xc0 | 2 << 3 | (reg & 7));
    j->flags = flags;
}

/* MUL or IMUL of RAX to RDX:RAX. */
static void multiply(struct jit *j, bool is_signed, int reg)
{
    opcode(j, true, 0xf7, 0, 0, reg, true);
    byte(j, 0xc0 | (is_signed ? 5 : 4) << 3 | (reg & 7));
}

static void setcc_mem(struct jit *j, int cc, int disp)
{
    opcode(j, false, OF | 0x90 | cc, 0, 0, RBX, false);
    memory_operand(j, 0, RBX, -1, 0, disp);
}

enum { WHOLE_YMM = 4 };
/* VEX, for 128-bit vectors and general registers. pp: 1 for 66, 2 for F3, 3 for F2. */
static void vex(struct jit *j, bool wide, int pp, int map, int op, int reg, int v, int index, int base)
{
    byte(j, 0xc4);
    byte(j, (~reg >> 3 & 1) << 7 | (~index >> 3 & 1) << 6 | (~base >> 3 & 1) << 5 | (unsigned)map);
    byte(j, (unsigned)wide << 7 | (~v & 15) << 3 | (unsigned)pp);
    byte(j, (unsigned)op);
}

static void vex_rr(struct jit *j, bool wide, int pp, int map, int op, int reg, int v, int rm)
{
    vex(j, wide, pp, map, op, reg, v, 0, rm);
    byte(j, 0xc0 | (reg & 7) << 3 | (rm & 7));
}

static void vex_rm(struct jit *j, int pp, int map, int op, int reg, int v, int base, int index, int disp)
{
    vex(j, false, pp, map, op, reg, v, index < 0 ? 0 : index, base);
    memory_operand(j, reg, base, index, 0, disp);
}

/* With an operand at an absolute address. */
static void vex_abs(struct jit *j, int pp, int map, int op, int reg, int v, uint32_t at)
{
    vex(j, false, pp, map, op, reg, v, 0, 0);
    byte(j, (reg & 7) << 3 | 4);
    byte(j, 0x25);
    word(j, at);
}

/* Jumps return where their distance is, for land(). */
static uint8_t *jump(struct jit *j, int cc)
{
    if (cc == ALWAYS) {
        byte(j, 0xe9);
    } else {
        byte(j, 0x0f);
        byte(j, 0x80 | (unsigned)cc);
    }
    word(j, 0);
    return j->p - 4;
}

static void set_target(uint8_t *distance, const uint8_t *target)
{
    int32_t d = (int32_t)(target - (distance + 4));

    memcpy(distance, &d, 4);
}

static void land(struct jit *j, uint8_t *distance) { set_target(distance, j->p); }
static void jump_to(struct jit *j, const uint8_t *target) { set_target(jump(j, ALWAYS), target); }

static void call(struct jit *j, uintptr_t function)
{
    mov_imm(j, RAX, function);
    byte(j, 0xff);
    byte(j, 0xd0);
    j->flags = NONE;
}

/* ---- Guest registers in host registers ---- */

enum { R_ZERO = 31, R_UNUSED = 32, R_SP = 33 };

static int reg_disp(int g) { return CPU(r) + 8 * g; }

static void forget(struct jit *j, int h)
{
    if (j->guest[h] >= 0)
        j->where[(int)j->guest[h]] = -1;
    j->guest[h] = -1;
    j->dirty &= (uint16_t)~(1u << h);
}

static void write_back(struct jit *j, int h)
{
    if (j->dirty >> h & 1)
        rm(j, true, MOV, h, RBX, reg_disp(j->guest[h]));
    j->dirty &= (uint16_t)~(1u << h);
}

/* Write back the registers of a set; also forget them if asked to. */
static void flush(struct jit *j, unsigned set, bool drop)
{
    for (int h = 0; h < 16; h++)
        if (set >> h & 1 && j->guest[h] >= 0) {
            write_back(j, h);
            if (drop)
                forget(j, h);
        }
}

static int allocate(struct jit *j, int g)
{
    static const int8_t order[] = { RBP, R14, R15, RSI, RDI, R8, R9, R10, R11 };
    int best = -1;

    for (unsigned i = 0; i < sizeof(order); i++) {
        int h = order[i];

        if (j->pinned >> h & 1)
            continue;
        if (j->guest[h] < 0) {
            best = h;
            break;
        }
        if (best < 0 || j->used[h] < j->used[best])
            best = h;
    }
    if (j->guest[best] >= 0) {
        write_back(j, best);
        forget(j, best);
    }
    j->guest[best] = (int8_t)g;
    j->where[g] = (int8_t)best;
    return best;
}

static int touch(struct jit *j, int h)
{
    j->used[h] = ++j->clock;
    j->pinned |= (uint16_t)(1u << h);
    return h;
}

/* A host register with the value of a guest register, which stays until the instruction is done. */
static int use(struct jit *j, int g)
{
    int h = j->where[g];

    if (h < 0) {
        h = allocate(j, g);
        if (g == R_ZERO)
            mov_imm(j, h, 0);
        else
            rm(j, true, LOAD, h, RBX, reg_disp(g));
    }
    return touch(j, h);
}

/* One to put a new value in. If the guest register is in use already, it is the same. */
static int def(struct jit *j, int g)
{
    int h = j->where[g];

    if (h < 0)
        h = allocate(j, g);
    if (g != R_UNUSED)
        j->dirty |= (uint16_t)(1u << h);
    if (g == R_SP)
        j->sp_aligned = false;
    return touch(j, h);
}

/* ---- Leaving a block ---- */

static unsigned here(const struct jit *j) { return j->offset + 4 * j->index; }

/* cpu->pc = an address in or near the page. Changes the host's flags. */
static void set_pc(struct jit *j, int offset, int temp)
{
    rm(j, true, LOAD, temp, RBX, CPU(fetch_va));
    rm(j, true, LEA, temp, temp, offset);
    rm(j, true, MOV, temp, RBX, CPU(pc));
}

static uint32_t get_block(const struct jit_page *page, unsigned offset)
{
    return __atomic_load_n(&page->block[offset / 4], __ATOMIC_ACQUIRE);
}

/* To an address in or near the page, if the condition holds. Registers have been written back. */
static void go_to(struct jit *j, int cc, int offset)
{
    bool inside = offset >= 0 && offset < 4096;
    uint32_t block = !inside ? 0 : (unsigned)offset == j->offset ? j->entry : get_block(j->page, (unsigned)offset);

    if (block) {
        set_target(jump(j, cc), (const uint8_t *)(uintptr_t)block);
    } else if (cc == ALWAYS && !inside) {
        rm(j, true, LOAD, RAX, RBX, CPU(fetch_va));
        rm(j, true, LEA, RAX, RAX, offset);
        jump_to(j, j->lookup);
    } else {
        /* link_block() writes its distance, in one piece as it is aligned, while others may run it. */
        while (((uintptr_t)j->p + (cc == ALWAYS ? 1 : 2)) & 3)
            byte(j, 0x90);
        j->missing[j->nmissing++] = (struct missing){ jump(j, cc), offset };
    }
}

static void emit_missing(struct jit *j, const struct missing *m)
{
    land(j, m->site);
    if (m->offset >= 0 && m->offset < 4096) {
        set_pc(j, m->offset, RAX);
        mov_imm(j, RSI, address(m->site));
        jump_to(j, j->link);
    } else {
        rm(j, true, LOAD, RAX, RBX, CPU(fetch_va));
        rm(j, true, LEA, RAX, RAX, m->offset);
        jump_to(j, j->lookup);
    }
}

static struct detour *new_detour(struct jit *j, uint32_t op)
{
    struct detour *d = &j->detours[j->ndetours++];

    *d = (struct detour){ .index = j->index, .op = op, .dirty = j->dirty };
    memcpy(d->before, j->guest, sizeof(d->before));
    return d;
}

static void detour_if(struct jit *j, struct detour *d, int cc) { d->jump[d->jumps++] = jump(j, cc); }

static void detour_returns(struct jit *j, struct detour *d)
{
    d->resume = j->p;
    memcpy(d->after, j->guest, sizeof(d->after));
}

static void call_handler(struct jit *j, uint32_t op)
{
    const struct fast_op *o = (const struct fast_op *)(uintptr_t)op;

    rr(j, true, MOV, RBX, RDI);
    mov_imm(j, RSI, op);
    call(j, (uintptr_t)o->run);
    rr(j, false, TEST, RAX, RAX);
}

static void emit_doubtful(struct jit *j, const struct detour *d);

static void emit_detour(struct jit *j, const struct detour *d, unsigned n)
{
    uint8_t *ok = NULL;

    if (d->doubtful)
        emit_doubtful(j, d);
    if (d->no_match) {
        land(j, d->no_match);
        byte(j, 0xe8);                                  /* CALL */
        word(j, 0);
        set_target(j->p - 4, d->check);
        set_target(jump(j, CC_E), d->match);
    }
    for (unsigned i = 0; i < d->jumps; i++)
        land(j, d->jump[i]);
    if (d->leave) {
        mov_imm(j, RCX, n - 1 - d->index);
        mov_imm(j, RAX, JIT_AGAIN);
        jump_to(j, j->fault);
        return;
    }
    for (int h = 0; h < 16; h++)
        if (d->dirty >> h & 1)
            rm(j, true, MOV, h, RBX, reg_disp(d->before[h]));
    set_pc(j, (int)(j->offset + 4 * d->index), RCX);
    if (!d->only_fail) {
        call_handler(j, d->op);
        ok = jump(j, CC_E);
    }
    mov_imm(j, RCX, n - 1 - d->index);
    jump_to(j, j->fault);
    if (d->only_fail)
        return;
    land(j, ok);
    /* A device may have raised an interrupt, which then comes before the next instruction. */
    mov_imm(j, RCX, n - 1 - d->index);
    rm(j, false, LOAD, RDX, RBX, CPU(lines));
    rm(j, false, 0x3b, RDX, RBX, CPU(jit_lines));
    mov_imm(j, RAX, JIT_AGAIN);
    set_target(jump(j, CC_NE), j->fault);
    for (int h = 0; h < 16; h++)
        if (d->after[h] >= 0 && d->after[h] != R_UNUSED)
            rm(j, true, LOAD, h, RBX, reg_disp(d->after[h]));
    jump_to(j, d->resume);
}

/* ---- Condition flags ---- */

/* Keep the host's flags after an ADD, SUB or logical operation in the guest's. */
static void save_flags(struct jit *j, int kind)
{
    setcc_mem(j, CC_S, CPU(n));
    setcc_mem(j, CC_E, CPU(z));
    if (kind == AFTER_LOGIC) {
        opcode(j, false, P66 | 0xc7, 0, 0, RBX, false);
        memory_operand(j, 0, RBX, -1, 0, CPU(c));
        byte(j, 0);
        byte(j, 0);
    } else {
        setcc_mem(j, kind == AFTER_ADD ? CC_B : CC_AE, CPU(c));
        setcc_mem(j, CC_O, CPU(v));
    }
    j->flags = kind;
}
_Static_assert(offsetof(struct cpu, v) == offsetof(struct cpu, n) + 3 && offsetof(struct cpu, c) == offsetof(struct cpu, n) + 2,
               "the flags must be in order");

/* The host condition for a guest condition. May use RCX. */
static int condition(struct jit *j, unsigned cond)
{
    static const uint8_t after_sub[] = { CC_E, CC_NE, CC_AE, CC_B, CC_S, CC_NS, CC_O, CC_NO,
                                         CC_A, CC_BE, CC_GE, CC_L, CC_G, CC_LE };
    static const uint8_t after_logic[] = { CC_E, CC_NE, NEVER, ALWAYS, CC_S, CC_NS, NEVER, ALWAYS,
                                           NEVER, ALWAYS, CC_GE, CC_L, CC_G, CC_LE };
    unsigned odd = cond & 1;

    if (cond >= 14)
        return ALWAYS;
    if (j->flags == AFTER_SUB)
        return after_sub[cond];
    if (j->flags == AFTER_LOGIC)
        return after_logic[cond];
    if (j->flags == AFTER_ADD && cond >> 1 != 4)
        return cond >> 1 == 1 ? (odd ? CC_AE : CC_B) : after_sub[cond];
    switch (cond >> 1) {
    case 0: cmp_byte(j, CPU(z), 0); return odd ? CC_E : CC_NE;
    case 1: cmp_byte(j, CPU(c), 0); return odd ? CC_E : CC_NE;
    case 2: cmp_byte(j, CPU(n), 0); return odd ? CC_E : CC_NE;
    case 3: cmp_byte(j, CPU(v), 0); return odd ? CC_E : CC_NE;
    case 4:                                             /* C and not Z: C > Z */
        rm(j, false, MOVZXB, RCX, RBX, CPU(c));
        rm(j, false, BYTE | 0x3a, RCX, RBX, CPU(z));
        return odd ? CC_BE : CC_A;
    case 5:
        rm(j, false, MOVZXB, RCX, RBX, CPU(n));
        rm(j, false, BYTE | 0x3a, RCX, RBX, CPU(v));
        return odd ? CC_NE : CC_E;
    default:
        rm(j, false, MOVZXB, RCX, RBX, CPU(n));
        rm(j, false, BYTE | 0x32, RCX, RBX, CPU(v));
        rm(j, false, BYTE | 0x0a, RCX, RBX, CPU(z));
        return odd ? CC_NE : CC_E;
    }
}

/* ---- Integer instructions. These return false for what they leave to the interpreter. ---- */

static int dest(unsigned r) { return r == 31 ? R_UNUSED : (int)r; }
static int or_sp(unsigned r) { return r == 31 ? R_SP : (int)r; }

/* to = a op b. */
static void three(struct jit *j, bool wide, int op, int to, int a, int b)
{
    if (to == b && to != a) {
        if (op == SUB) {
            mov(j, true, RCX, a);
            rr(j, wide, SUB, b, RCX);
            mov(j, true, to, RCX);
            return;
        }
        b = a;                      /* all others do not mind */
    } else if (to != a) {
        mov(j, true, to, a);
    }
    rr(j, wide, op, b, to);
}

static void three_imm(struct jit *j, bool wide, int op, int to, int a, uint64_t imm)
{
    if (wide && (int64_t)imm != (int32_t)imm) {
        mov_imm(j, RAX, imm);
        three(j, true, op, to, a, RAX);
        return;
    }
    if (to != a)
        mov(j, true, to, a);
    alu_imm(j, wide, op, to, (int32_t)imm);
}

static bool dp_imm(struct jit *j, uint32_t insn, const struct fast_op *op)
{
    bool sf = bit(insn, 31);
    unsigned opc = bits(insn, 30, 29), immr = bits(insn, 21, 16), imms = bits(insn, 15, 10), width = sf ? 64 : 32;
    unsigned rn = bits(insn, 9, 5), rd = bits(insn, 4, 0);
    int a, d;

    switch (bits(insn, 25, 23)) {
    case 0: case 1:
        d = def(j, dest(rd));
        rm(j, true, LOAD, d, RBX, CPU(fetch_va));
        /* Both offsets fit into 33 bits. */
        if (sf && (int64_t)op->imm != (int32_t)op->imm) {
            mov_imm(j, RAX, op->imm);
            rx(j, true, LEA, d, d, RAX, 0, 0);
        } else {
            rm(j, true, LEA, d, d, (int)(int64_t)op->imm + (sf ? 0 : (int)here(j)));
        }
        return true;
    case 2: {
        uint32_t imm = bits(insn, 21, 10) << (bit(insn, 22) ? 12 : 0);
        bool sub = opc & 2;

        if (!(opc & 1)) {
            bool aligned = j->sp_aligned && rn == 31 && !(imm & 15);

            a = use(j, or_sp(rn));
            d = def(j, or_sp(rd));
            if (imm)
                rm(j, sf, LEA, d, a, sub ? -(int)imm : (int)imm);
            else
                mov(j, sf, d, a);
            if (rd == 31)
                j->sp_aligned = aligned && sf;
            return true;
        }
        a = use(j, or_sp(rn));
        if (sub && rd == 31) {
            alu_imm(j, sf, CMP, a, (int32_t)imm);
        } else {
            d = def(j, dest(rd));
            three_imm(j, sf, sub ? SUB : ADD, d, a, imm);
        }
        save_flags(j, sub ? AFTER_SUB : AFTER_ADD);
        return true;
    }
    case 4: {
        static const int ops[] = { AND, OR, XOR, AND };
        uint64_t mask, unused;

        if (!decode_bit_masks(bit(insn, 22), imms, immr, true, width, &mask, &unused) || (!sf && bit(insn, 22)))
            return false;
        mask &= ones(width);
        if (opc == 1 && rn == 31) {
            mov_imm(j, def(j, or_sp(rd)), mask);
            return true;
        }
        a = use(j, (int)rn);
        d = def(j, opc == 3 ? dest(rd) : or_sp(rd));
        three_imm(j, sf, ops[opc], d, a, mask);
        if (opc == 3)
            save_flags(j, AFTER_LOGIC);
        return true;
    }
    case 5: {
        unsigned hw = bits(insn, 22, 21) * 16;
        uint64_t imm = (uint64_t)bits(insn, 20, 5) << hw;

        if (opc == 1 || (!sf && hw > 16) || rd == 31)
            return false;
        if (opc != 3) {
            mov_imm(j, def(j, (int)rd), op->imm);
            return true;
        }
        d = use(j, (int)rd);
        def(j, (int)rd);
        if (!sf)
            mov(j, false, d, d);
        if (!hw) {
            opcode(j, false, P66 | 0xc7, 0, 0, d, true);
            byte(j, 0xc0 | (d & 7));
            byte(j, (unsigned)imm);
            byte(j, (unsigned)imm >> 8);
            return true;
        }
        mov_imm(j, RAX, ~(0xffffull << hw));
        rr(j, true, AND, RAX, d);
        mov_imm(j, RAX, imm);
        rr(j, true, OR, RAX, d);
        return true;
    }
    case 6: {
        unsigned left, right;

        if (opc == 3 || bit(insn, 22) != sf || (!sf && (immr > 31 || imms > 31)))
            return false;
        a = use(j, (int)rn);
        if (opc == 1) {                                 /* BFM */
            unsigned length = imms >= immr ? imms - immr + 1 : imms + 1, low = imms >= immr ? 0 : width - immr;
            uint64_t field = length == 64 ? ~0ull : (1ull << length) - 1;

            if (rd == 31)
                return true;
            mov(j, true, RCX, a);
            shift_imm(j, true, SHL, RCX, 63 - imms);
            shift_imm(j, true, SHR, RCX, 64 - length);
            shift_imm(j, true, SHL, RCX, low);
            d = use(j, (int)rd);
            def(j, (int)rd);
            three_imm(j, true, AND, d, d, ~(field << low) & (sf ? ~0ull : 0xffffffff));
            rr(j, true, OR, RCX, d);
            return true;
        }
        d = def(j, dest(rd));
        if (!immr && opc == 0 && imms == 31 && sf) {
            rr(j, true, MOVSXD, d, a);
        } else if (!immr && (imms == 7 || imms == 15)) {
            rr(j, sf && !opc, opc ? (imms == 7 ? MOVZXB : MOVZXH) : (imms == 7 ? MOVSXB : MOVSXH), d, a);
        } else if (!immr && opc && imms < 31) {
            three_imm(j, false, AND, d, a, (1u << (imms + 1)) - 1);
        } else if (imms == width - 1) {                 /* LSR, ASR */
            if (d != a || !sf)
                mov(j, sf, d, a);
            shift_imm(j, sf, opc ? SHR : SAR, d, immr);
        } else if (opc && imms + 1 == immr) {           /* LSL */
            if (d != a || !sf)
                mov(j, sf, d, a);
            shift_imm(j, sf, SHL, d, width - immr);
        } else {
            left = 63 - imms;
            right = imms >= immr ? left + immr : left - (width - immr);
            mov(j, true, d, a);
            shift_imm(j, true, SHL, d, left);
            shift_imm(j, true, opc ? SHR : SAR, d, right);
            if (!sf)
                mov(j, false, d, d);
        }
        return true;
    }
    case 7: {                                           /* EXTR */
        unsigned m = bits(insn, 20, 16);
        int low;

        if (opc || bit(insn, 21) || bit(insn, 22) != sf || (!sf && imms > 31))
            return false;
        low = use(j, (int)m);
        a = use(j, (int)rn);
        d = def(j, dest(rd));
        mov(j, sf, RAX, low);
        if (m == rn) {
            shift_imm(j, sf, ROR, RAX, imms);
        } else if (imms) {
            rr(j, sf, OF | 0xac, a, RAX);               /* SHRD */
            byte(j, imms);
        }
        mov(j, true, d, RAX);
        return true;
    }
    }
    return false;
}

/* A register shifted by a constant: another host register if there is something to do. */
static int shifted(struct jit *j, bool sf, unsigned r, unsigned type, unsigned amount)
{
    static const int kinds[] = { SHL, SHR, SAR, ROR };
    int h = use(j, (int)r);

    if (!amount)
        return h;
    mov(j, sf, RAX, h);
    shift_imm(j, sf, kinds[type], RAX, amount);
    return RAX;
}

/* A register extended and shifted, in RAX. */
static void extended(struct jit *j, unsigned r, unsigned option, unsigned amount)
{
    static const int ops[] = { MOVZXB, MOVZXH, LOAD, LOAD, MOVSXB, MOVSXH, MOVSXD, LOAD };
    int h = use(j, (int)r);

    rr(j, option >= 3, ops[option], RAX, h);
    shift_imm(j, true, SHL, RAX, amount);
}

static void add_sub(struct jit *j, bool sf, unsigned opc, unsigned rd, int a, int b)
{
    bool sub = opc & 2;
    int d;

    if (!(opc & 1)) {
        d = def(j, (int)rd);
        if (sub)
            three(j, sf, SUB, d, a, b);
        else if (d == a)
            rr(j, sf, ADD, b, d);
        else
            rx(j, sf, LEA, d, a, b, 0, 0);
        return;
    }
    if (sub && rd == R_UNUSED)
        rr(j, sf, CMP, b, a);
    else
        three(j, sf, sub ? SUB : ADD, def(j, (int)rd), a, b);
}

static bool dp_reg(struct jit *j, uint32_t insn)
{
    bool sf = bit(insn, 31);
    unsigned opc = bits(insn, 30, 29), amount = bits(insn, 15, 10), type = bits(insn, 23, 22);
    unsigned m = bits(insn, 20, 16), n = bits(insn, 9, 5), rd = bits(insn, 4, 0);
    int a, b, d, cc;

    if ((insn & 0x1f000000) == 0x0a000000) {            /* logical, shifted register */
        static const int ops[] = { AND, OR, XOR, AND };
        bool negate = bit(insn, 21);

        if (!sf && amount > 31)
            return false;
        if (opc == 1 && n == 31) {                      /* MOV, MVN */
            b = shifted(j, sf, m, type, amount);
            d = def(j, dest(rd));
            mov(j, sf, d, b);
            if (negate)
                invert(j, sf, d);
            return true;
        }
        a = use(j, (int)n);
        b = shifted(j, sf, m, type, amount);
        if (negate) {
            if (b != RAX)
                mov(j, true, RAX, b);
            invert(j, true, RAX);
            b = RAX;
        }
        if (opc == 3 && rd == 31) {
            rr(j, sf, TEST, a, b);
        } else {
            d = def(j, dest(rd));
            if (a == b && opc != 2)
                mov(j, sf, d, a);
            if (a != b || opc == 2)
                three(j, sf, ops[opc], d, a, b);
            else if (opc == 3)
                rr(j, sf, TEST, d, d);
        }
        if (opc == 3)
            save_flags(j, AFTER_LOGIC);
        return true;
    }
    if ((insn & 0x1f200000) == 0x0b000000) {            /* add and subtract, shifted register */
        if (type == 3 || (!sf && amount > 31))
            return false;
        a = use(j, (int)n);
        if (!opc && !type && amount && amount <= 3) {
            b = use(j, (int)m);
            rx(j, sf, LEA, def(j, dest(rd)), a, b, (int)amount, 0);
            return true;
        }
        b = shifted(j, sf, m, type, amount);
        add_sub(j, sf, opc, (unsigned)dest(rd), a, b);
        if (opc & 1)
            save_flags(j, opc & 2 ? AFTER_SUB : AFTER_ADD);
        return true;
    }
    if ((insn & 0x1fe0fc00) == 0x1a000000) {            /* ADC, SBC */
        bool subtract = opc & 2;

        a = use(j, (int)n);
        b = use(j, (int)m);
        mov(j, true, RAX, a);
        cmp_byte(j, CPU(c), 1);                         /* the host's carry is the opposite of c */
        if (!subtract)
            byte(j, 0xf5);                              /* CMC */
        rr(j, sf, subtract ? 0x19 : 0x11, b, RAX);      /* SBB, ADC */
        if (opc & 1)
            save_flags(j, subtract ? AFTER_SUB : AFTER_ADD);
        d = def(j, dest(rd));
        mov(j, sf, d, RAX);
        return true;
    }
    if ((insn & 0x1fe00000) == 0x0b200000) {            /* add and subtract, extended register */
        unsigned shift = bits(insn, 12, 10);

        if (shift > 4)
            return false;
        a = use(j, or_sp(n));
        extended(j, m, bits(insn, 15, 13), shift);
        add_sub(j, sf, opc, (unsigned)(opc & 1 ? dest(rd) : or_sp(rd)), a, RAX);
        if (opc & 1)
            save_flags(j, opc & 2 ? AFTER_SUB : AFTER_ADD);
        return true;
    }
    if ((insn & 0x3fe00800) == 0x1a800000) {            /* conditional select */
        unsigned cond = bits(insn, 15, 12);
        bool inverted = bit(insn, 30), plus = bit(insn, 10);

        if (n == 31 && m == 31 && cond < 14 && inverted != plus) {      /* CSET, CSETM */
            cc = condition(j, cond ^ 1);
            if (cc == ALWAYS || cc == NEVER) {
                mov_imm(j, def(j, dest(rd)), cc == NEVER ? 0 : !inverted ? 1 : sf ? ~0ull : 0xffffffff);
                return true;
            }
            opcode(j, false, OF | 0x90 | cc, 0, 0, RAX, true);
            byte(j, 0xc0);
            d = def(j, dest(rd));
            rr(j, false, MOVZXB, d, RAX);
            if (inverted) {
                opcode(j, sf, 0xf7, 0, 0, d, true);     /* NEG */
                byte(j, 0xc0 | 3 << 3 | (d & 7));
            }
            return true;
        }
        a = use(j, (int)n);
        b = use(j, (int)m);
        mov(j, true, RAX, b);
        if (inverted)
            invert(j, true, RAX);
        if (plus)
            rm(j, true, LEA, RAX, RAX, 1);
        cc = condition(j, cond);
        d = def(j, dest(rd));
        if (cc == ALWAYS) {
            mov(j, sf, d, a);
            return true;
        }
        if (cc != NEVER)
            rr(j, sf, OF | 0x40 | cc, RAX, a);
        mov(j, sf, d, RAX);
        return true;
    }
    if ((insn & 0x3fe00410) == 0x3a400000) {            /* CCMP, CCMN */
        unsigned flags = bits(insn, 3, 0);
        bool sub = bit(insn, 30), immediate = bit(insn, 11);
        uint8_t *skip = NULL, *done = NULL;

        a = use(j, (int)n);
        b = immediate ? -1 : use(j, (int)m);
        cc = condition(j, bits(insn, 15, 12));
        if (cc != ALWAYS) {
            if (cc != NEVER)
                skip = jump(j, cc);
            opcode(j, false, 0xc7, 0, 0, RBX, false);
            memory_operand(j, 0, RBX, -1, 0, CPU(n));
            word(j, (flags >> 3 & 1) | (flags >> 2 & 1) << 8 | (flags >> 1 & 1) << 16 | (flags & 1) << 24);
            if (cc == NEVER) {
                j->flags = NONE;
                return true;
            }
            done = jump(j, ALWAYS);
            land(j, skip);
        }
        if (sub) {
            if (immediate)
                alu_imm(j, sf, CMP, a, (int32_t)m);
            else
                rr(j, sf, CMP, b, a);
        } else {
            mov(j, true, RAX, a);
            if (immediate)
                alu_imm(j, sf, ADD, RAX, (int32_t)m);
            else
                rr(j, sf, ADD, b, RAX);
        }
        save_flags(j, sub ? AFTER_SUB : AFTER_ADD);
        if (done) {
            land(j, done);
            j->flags = NONE;
        }
        return true;
    }
    if ((insn & 0x7f000000) == 0x1b000000) {            /* multiply */
        unsigned kind = bits(insn, 23, 21), ra = bits(insn, 14, 10);
        bool subtract = bit(insn, 15), is_signed = kind < 4;

        if (kind == 0) {
            a = use(j, (int)n);
            b = use(j, (int)m);
            mov(j, true, RAX, a);
            rr(j, sf, IMUL, RAX, b);
        } else if (sf && (kind == 1 || kind == 5)) {    /* SMADDL, UMADDL and so on */
            a = use(j, (int)n);
            b = use(j, (int)m);
            rr(j, is_signed, is_signed ? MOVSXD : LOAD, RAX, a);
            rr(j, is_signed, is_signed ? MOVSXD : LOAD, RCX, b);
            rr(j, true, IMUL, RAX, RCX);
        } else if (sf && (kind == 2 || kind == 6) && !subtract) {       /* SMULH, UMULH */
            a = use(j, (int)n);
            b = use(j, (int)m);
            mov(j, true, RAX, a);
            multiply(j, is_signed, b);
            mov(j, true, def(j, dest(rd)), RDX);
            return true;
        } else {
            return false;
        }
        if (ra == 31 && !subtract) {
            mov(j, sf, def(j, dest(rd)), RAX);
            return true;
        }
        a = use(j, (int)ra);
        d = def(j, dest(rd));
        if (!subtract) {
            rx(j, sf, LEA, d, a, RAX, 0, 0);
        } else {
            mov(j, true, RCX, a);
            rr(j, sf, SUB, RAX, RCX);
            mov(j, true, d, RCX);
        }
        return true;
    }
    if ((insn & 0x7fe0f000) == 0x1ac02000) {            /* LSLV, LSRV, ASRV, RORV */
        unsigned kind = bits(insn, 11, 10);

        a = use(j, (int)n);
        b = use(j, (int)m);
        if (kind == 3) {
            mov(j, true, RCX, b);
            mov(j, true, RAX, a);
            opcode(j, sf, 0xd3, 0, 0, RAX, true);
            byte(j, 0xc0 | ROR << 3);
            mov(j, true, def(j, dest(rd)), RAX);
        } else {
            static const int prefixes[] = { 1, 3, 2 };  /* SHLX, SHRX, SARX */

            vex_rr(j, sf, prefixes[kind], 2, 0xf7, def(j, dest(rd)), b, a);
        }
        return true;
    }
    if ((insn & 0x7fe0fc00) == 0x1ac00800) {            /* UDIV */
        uint8_t *zero;

        a = use(j, (int)n);
        b = use(j, (int)m);
        d = def(j, dest(rd));
        mov(j, sf, RCX, b);
        mov_imm(j, RAX, 0);
        mov_imm(j, RDX, 0);
        rr(j, true, TEST, RCX, RCX);
        zero = jump(j, CC_E);
        mov(j, sf, RAX, a);
        opcode(j, sf, 0xf7, 0, 0, RCX, true);
        byte(j, 0xc0 | 6 << 3 | RCX);
        land(j, zero);
        mov(j, true, d, RAX);
        return true;
    }
    if ((insn & 0x7ffff000) == 0x5ac00000 || (insn & 0x7ffff000) == 0x5ac01000) {
        unsigned kind = bits(insn, 15, 10);

        if (kind == 4) {                                /* CLZ */
            a = use(j, (int)n);
            rr(j, sf, LZCNT, def(j, dest(rd)), a);
            return true;
        }
        if (kind == 2 || (sf && kind == 3)) {           /* REV32, REV */
            a = use(j, (int)n);
            mov(j, true, RAX, a);
            if (sf)
                byte(j, 0x48);
            byte(j, 0x0f);
            byte(j, 0xc8);                              /* BSWAP */
            if (sf && kind == 2)
                shift_imm(j, true, ROR, RAX, 32);
            mov(j, true, def(j, dest(rd)), RAX);
            return true;
        }
    }
    return false;
}

/*
 * Sign or authenticate the return address with the stack pointer, if the result is known.
 * It goes to RAX.
 */
static struct detour *return_address(struct jit *j, uint32_t op, bool auth, unsigned key)
{
    int pointer = use(j, 30), modifier = use(j, R_SP), table = CPU(pauth_known) + (int)(auth * sizeof(j->cpu->pauth_known[0]));
    struct detour *d = new_detour(j, op);

    _Static_assert(sizeof(struct pauth_known) == 32, "this is a shift");
    rr(j, false, MOV, pointer, RAX);
    shift_imm(j, false, SHR, RAX, 2);
    rr(j, false, MOV, modifier, RCX);
    shift_imm(j, false, SHR, RCX, 4);
    rr(j, false, XOR, RCX, RAX);
    alu_imm(j, false, AND, RAX, PAUTH_KNOWN - 1);
    shift_imm(j, false, SHL, RAX, 5);
    rx(j, true, LEA, RAX, RBX, RAX, 0, table);
    rm(j, true, CMP, pointer, RAX, (int)offsetof(struct pauth_known, pointer));
    detour_if(j, d, CC_NE);
    rm(j, true, CMP, modifier, RAX, (int)offsetof(struct pauth_known, modifier));
    detour_if(j, d, CC_NE);
    rm(j, true, LOAD, RCX, RBX, CPU(pauth_context) + (int)(8 * key));
    rm(j, true, CMP, RCX, RAX, (int)offsetof(struct pauth_known, context));
    detour_if(j, d, CC_NE);
    rm(j, true, LOAD, RAX, RAX, (int)offsetof(struct pauth_known, result));
    return d;
}

/* The system instructions that are worth it. */
static bool system_instruction(struct jit *j, uint32_t insn, uint32_t op)
{
    int rd = dest(bits(insn, 4, 0));
    struct detour *d;

    switch (insn & ~31u) {
    case 0xd53bd040: rm(j, true, LOAD, def(j, rd), RBX, CPU(tpidr[0])); return true;    /* MRS TPIDR_EL0 */
    case 0xd53bd060: rm(j, true, LOAD, def(j, rd), RBX, CPU(tpidrro)); return true;     /* TPIDRRO_EL0 */
    case 0xd538d080:                                    /* TPIDR_EL1 */
        d = new_detour(j, op);
        alu_mem_imm(j, false, CMP, RBX, CPU(el), 1);
        detour_if(j, d, CC_B);
        rm(j, true, LOAD, def(j, rd), RBX, CPU(tpidr[1]));
        detour_returns(j, d);
        return true;
    case 0xd5384100:                                    /* SP_EL0 */
        d = new_detour(j, op);
        alu_mem_imm(j, false, CMP, RBX, CPU(el), 1);
        detour_if(j, d, CC_B);
        cmp_byte(j, CPU(spsel), 0);
        detour_if(j, d, CC_E);
        rm(j, true, LOAD, def(j, rd), RBX, CPU(sp_el[0]));
        detour_returns(j, d);
        return true;
    }
    if ((insn & 0xffffff3f) == 0xd503233f) {            /* PACIASP, PACIBSP, AUTIASP, AUTIBSP */
        d = return_address(j, op, bit(insn, 7), bit(insn, 6));
        mov(j, true, def(j, 30), RAX);
        detour_returns(j, d);
        return true;
    }
    return false;
}

/* ---- Loads and stores ---- */

enum addressing { OFFSET, PRE, POST, INDEX, LITERAL };

/*
 * Look up the address in RAX, for an access of size bytes in units of align. Afterwards
 * [RAX + RCX] is where it goes in host memory.
 */
static void find_memory(struct jit *j, struct detour *d, unsigned size, unsigned align, bool write)
{
    rr(j, false, MOV, RAX, RCX);
    shift_imm(j, false, SHR, RCX, 6);
    alu_imm(j, false, AND, RCX, (TLB_SIZE - 1) << 6);
    /* The tag comes out wrong if the access is misaligned or goes into the next page. */
    if (size > align)
        rm(j, true, LEA, RDX, RAX, (int)(size - align));
    else
        rr(j, true, MOV, RAX, RDX);
    alu_imm(j, true, AND, RDX, (int32_t)(~0xfffu | (align - 1)));
    rx(j, true, CMP, RDX, R12, RCX, 0, write ? TLB(tag_w) : TLB(tag_r));
    d->no_match = jump(j, CC_NE);
    d->check = j->check_tags[write][size > 16 ? 2 : size > align];
    rx(j, true, LOAD, RCX, R12, RCX, 0, TLB(addend));
    d->match = j->p;
}

/* The address goes to RAX. */
static void find_address(struct jit *j, uint32_t insn, enum addressing mode, int64_t imm, unsigned scale,
                        struct detour *d)
{
    unsigned rn = bits(insn, 9, 5);
    int base, index = -1;

    if (mode == LITERAL) {
        rm(j, true, LOAD, RAX, RBX, CPU(fetch_va));
        rm(j, true, LEA, RAX, RAX, (int)here(j) + (int)imm);
        return;
    }
    /* No register may move after the first jump to the detour. */
    base = use(j, or_sp(rn));
    if (mode == INDEX)
        index = use(j, (int)bits(insn, 20, 16));
    d->dirty = j->dirty;
    memcpy(d->before, j->guest, sizeof(d->before));
    if (rn == 31 && !j->sp_aligned) {
        opcode(j, false, BYTE | 0xf6, 0, 0, base, true);
        byte(j, 0xc0 | (base & 7));
        byte(j, 15);
        detour_if(j, d, CC_NE);
        j->sp_aligned = true;
    }
    switch (mode) {
    case OFFSET: case PRE:
        rm(j, true, LEA, RAX, base, (int)imm);
        break;
    case INDEX: {
        unsigned option = bits(insn, 15, 13);

        if (option != 3 && option != 7) {
            rr(j, option == 6, option == 6 ? MOVSXD : LOAD, RAX, index);
            index = RAX;
        }
        if (scale > 3) {
            mov(j, true, RAX, index);
            shift_imm(j, true, SHL, RAX, scale);
            rx(j, true, LEA, RAX, base, RAX, 0, 0);
        } else {
            rx(j, true, LEA, RAX, base, index, (int)scale, 0);
        }
        break;
    }
    default:
        mov(j, true, RAX, base);
    }
}

static void write_back_base(struct jit *j, uint32_t insn, enum addressing mode, int64_t imm)
{
    unsigned rn = bits(insn, 9, 5);
    bool aligned = rn == 31 && !(imm & 15);

    if (mode != PRE && mode != POST)
        return;
    def(j, or_sp(rn));
    rm(j, true, LEA, j->where[or_sp(rn)], j->where[or_sp(rn)], (int)imm);
    if (rn == 31)
        j->sp_aligned = aligned;
}

/* XMM0 or 1 to a vector register, and clear the rest. */
static void set_vector(struct jit *j, int x, unsigned r)
{
    int at = CPU(vr) + (int)(r * sizeof(union vreg));

    if (j->cpu->m->max_vl == 16) {
        vex_rm(j, 2, 1, 0x7f, x, 0, RBX, -1, at);       /* VMOVDQU */
        return;
    }
    /* All instructions here clear the upper half of the YMM register. */
    vex_rr(j, false, 1, 1, 0xef, 2, 2, 2);              /* VPXOR */
    for (int i = 0; i < MAX_VL; i += 32) {
        vex(j, false, 2 | WHOLE_YMM, 1, 0x7f, i ? 2 : x, 0, 0, RBX);
        memory_operand(j, i ? 2 : x, RBX, -1, 0, at + i);
    }
}

/* Load 1 << size bytes from [RAX + RCX + disp] to a vector register. */
static void load_vector(struct jit *j, int x, unsigned size, int disp)
{
    switch (size) {
    case 0: case 1:
        rx(j, false, size ? MOVZXH : MOVZXB, RDX, RAX, RCX, 0, disp);
        vex_rr(j, false, 1, 1, 0x6e, x, 0, RDX);        /* VMOVD */
        break;
    case 2: vex_rm(j, 1, 1, 0x6e, x, 0, RAX, RCX, disp); break;
    case 3: vex_rm(j, 2, 1, 0x7e, x, 0, RAX, RCX, disp); break;         /* VMOVQ */
    default: vex_rm(j, 2, 1, 0x6f, x, 0, RAX, RCX, disp);
    }
}

static void store_vector(struct jit *j, unsigned r, unsigned size, int disp)
{
    static const int ops[] = { STOREB, STOREH, MOV, MOV };
    int at = CPU(vr) + (int)(r * sizeof(union vreg));

    if (size < 4) {
        rm(j, size == 3, LOAD, RDX, RBX, at);
        rx(j, size == 3, ops[size], RDX, RAX, RCX, 0, disp);
    } else {
        vex_rm(j, 2, 1, 0x6f, 0, 0, RBX, -1, at);
        vex_rm(j, 2, 1, 0x7f, 0, 0, RAX, RCX, disp);
    }
}

static void load_general(struct jit *j, int to, unsigned size, bool sign, bool sf, int disp)
{
    static const int plain[] = { MOVZXB, MOVZXH, LOAD, LOAD }, extend[] = { MOVSXB, MOVSXH, MOVSXD };

    if (sign)
        rx(j, sf, extend[size], to, RAX, RCX, 0, disp);
    else
        rx(j, size == 3, plain[size], to, RAX, RCX, 0, disp);
}

/* The same from struct cpu. */
static void load_from(struct jit *j, int to, unsigned size, bool sign, bool sf, int disp)
{
    static const int plain[] = { MOVZXB, MOVZXH, LOAD, LOAD }, extend[] = { MOVSXB, MOVSXH, MOVSXD };

    rm(j, sign ? sf : size == 3, (sign ? extend : plain)[size], to, RBX, disp);
}

static bool load_store(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned size = bits(insn, 31, 30), opc = bits(insn, 23, 22), rt = bits(insn, 4, 0), rn = bits(insn, 9, 5);
    unsigned type = bits(insn, 11, 10), rt2 = bits(insn, 14, 10), scale = 0;
    bool vector = bit(insn, 26), load, sign = false, sf = true, indexed;
    static const int stores[] = { STOREB, STOREH, MOV, MOV };
    enum addressing mode;
    struct detour *d;
    int64_t imm = 0;
    int v, v2;

    if ((insn & 0x3a000000) == 0x28000000) {            /* pairs */
        static const enum addressing modes[] = { OFFSET, POST, OFFSET, PRE };

        load = bit(insn, 22);
        mode = modes[bits(insn, 24, 23)];
        indexed = mode != OFFSET;
        if (size == 3 || (load && rt == rt2))
            return false;
        if (vector) {
            size += 2;
        } else {
            if (size == 1 || (indexed && rn != 31 && (rt == rn || rt2 == rn)))
                return false;
            size = size ? 3 : 2;
        }
        imm = sext(bits(insn, 21, 15), 7) * (1 << size);
        if (!load && !vector) {
            use(j, (int)rt);
            use(j, (int)rt2);
        }
        d = new_detour(j, op);
        find_address(j, insn, mode, imm, 0, d);
        find_memory(j, d, 2u << size, vector ? 1 : 1u << size, !load);
        if (vector && load) {
            load_vector(j, 0, size, 0);
            load_vector(j, 1, size, 1 << size);
            set_vector(j, 0, rt);
            set_vector(j, 1, rt2);
        } else if (vector) {
            store_vector(j, rt, size, 0);
            store_vector(j, rt2, size, 1 << size);
        } else if (load) {
            /* Both before the registers change. */
            v = def(j, dest(rt));
            if (rt2 == 31) {
                load_general(j, v, size, false, true, 0);
            } else {
                v2 = def(j, dest(rt2));
                load_general(j, v, size, false, true, 0);
                load_general(j, v2, size, false, true, 1 << size);
            }
        } else {
            rx(j, size == 3, MOV, j->where[rt], RAX, RCX, 0, 0);
            rx(j, size == 3, MOV, j->where[rt2], RAX, RCX, 0, 1 << size);
        }
        write_back_base(j, insn, mode, imm);
        detour_returns(j, d);
        return true;
    }
    if ((insn & 0x3b000000) == 0x18000000) {            /* literals */
        mode = LITERAL;
        imm = sext(bits(insn, 23, 5), 19) * 4;
        load = true;
        if (size == 3)
            return false;
        if (vector) {
            size += 2;
        } else {
            sign = size == 2;
            size = size == 1 ? 3 : 2;
        }
    } else if ((insn & 0x3ffffc00) == 0x08dffc00 || (insn & 0x3ffffc00) == 0x38bfc000) {        /* LDAR, LDAPR */
        mode = OFFSET;                                  /* the host's loads are in order */
        load = true;
    } else if ((insn & 0x3a000000) == 0x38000000) {
        if (vector) {
            if (bit(insn, 23)) {
                if (size)
                    return false;
                size = 4;
            }
            load = bit(insn, 22);
        } else {
            load = opc != 0;
            sign = opc >= 2;
            sf = opc == 2;
            if (sign && (size == 3 || (size == 2 && opc == 3)))
                return false;
        }
        if (bit(insn, 24)) {
            mode = OFFSET;
            imm = (int64_t)bits(insn, 21, 10) << size;
        } else if (!bit(insn, 21)) {
            if (type == 2)
                return false;
            mode = type == 0 ? OFFSET : type == 1 ? POST : PRE;
            imm = sext(bits(insn, 20, 12), 9);
            if (mode != OFFSET && rn == rt && rn != 31 && !vector)
                return false;
        } else if (type == 2 && bit(insn, 14)) {
            mode = INDEX;
            scale = bit(insn, 12) ? size : 0;
        } else {
            return false;
        }
    } else {
        return false;
    }
    v = !load && !vector ? use(j, (int)rt) : -1;
    d = new_detour(j, op);
    find_address(j, insn, mode, imm, scale, d);
    find_memory(j, d, 1u << size, vector ? 1 : 1u << size, !load);
    if (vector && load) {
        load_vector(j, 0, size, 0);
        set_vector(j, 0, rt);
    } else if (vector) {
        store_vector(j, rt, size, 0);
    } else if (load) {
        load_general(j, def(j, dest(rt)), size, sign, sf, 0);
    } else {
        rx(j, size == 3, stores[size], v, RAX, RCX, 0, 0);
    }
    write_back_base(j, insn, mode, imm);
    detour_returns(j, d);
    return true;
}

/* ---- Vector instructions ---- */

static int vector_disp(unsigned r) { return CPU(vr) + (int)(r * sizeof(union vreg)); }

/* The result in XMM0, of which only the lower half counts unless q. */
static void finish_vector(struct jit *j, bool q, unsigned rd)
{
    if (!q)
        vex_rr(j, false, 2, 1, 0x7e, 0, 0, 0);          /* VMOVQ */
    set_vector(j, 0, rd);
}

/* XMM0 = Vn op Vm. The opcode with 0x100 is from the 0F38 map. */
static void vector_op(struct jit *j, int op, unsigned n, unsigned m)
{
    vex_rm(j, 2, 1, 0x6f, 0, 0, RBX, -1, vector_disp(n));
    vex_rm(j, 1, op & 0x100 ? 2 : 1, op & 0xff, 0, 0, RBX, -1, vector_disp(m));
}

/* Constants, which are at the start of the translations' memory. */
enum constant {
    ONES, SIGN_S, SIGN_D, ABS_S, ABS_D, NARROW_H, NARROW_S, TABLE_LIMIT, SIXTEEN,
    LOW_SIGN_S, LOW_SIGN_D, NORMAL_S, RANGE_S, NORMAL_D, RANGE_D, FLOAT_ONE_HIGH, NCONSTANTS
};
#define EACH(x) { x, x, x, x }
static const uint32_t constants[NCONSTANTS][4] __attribute__((aligned(16))) = {
    [ONES] = EACH(0xffffffff),
    [SIGN_S] = EACH(0x80000000), [SIGN_D] = { 0, 0x80000000, 0, 0x80000000 },
    [LOW_SIGN_S] = { 0x80000000, 0, 0, 0 }, [LOW_SIGN_D] = { 0, 0x80000000, 0, 0 },
    [ABS_S] = EACH(0x7fffffff), [ABS_D] = { 0xffffffff, 0x7fffffff, 0xffffffff, 0x7fffffff },
    /* For VPSHUFB: the lower half of each element. */
    [NARROW_H] = { 0x06040200, 0x0e0c0a08, 0xffffffff, 0xffffffff },
    [NARROW_S] = { 0x05040100, 0x0d0c0908, 0xffffffff, 0xffffffff },
    [TABLE_LIMIT] = EACH(0x70707070), [SIXTEEN] = EACH(0x10101010),
    /* Magnitudes from NORMAL to NORMAL + RANGE are certainly right: above the smallest normal
       number, to which a smaller one may have been rounded, and finite. For double precision
       these are for the exponents. */
    [NORMAL_S] = EACH(0x00800001), [RANGE_S] = EACH(0x7f7fffff - 0x00800001),
    [NORMAL_D] = { 2, 0, 2, 0 }, [RANGE_D] = { 0x7fc, 0, 0x7fc, 0 },
    [FLOAT_ONE_HIGH] = { 0, 0, 0x3f800000, 0x3f800000 },
};

/* The opcodes here are from map 1 (0F), or with MAP2 or MAP3 from 0F38 and 0F3A. */
enum { MAP2 = 0x100, MAP3 = 0x200, WIDE = 0x1000 };
static int map_of(int op) { return op & MAP3 ? 3 : op & MAP2 ? 2 : 1; }

static void vector_rr(struct jit *j, int pp, int op, int to, int a, int b)
{
    vex_rr(j, op & WIDE, pp, map_of(op), op & 0xff, to, a, b);
}

/* With guest register r as the last operand. */
static void vector_rm(struct jit *j, int pp, int op, int to, int a, unsigned r)
{
    vex(j, op & WIDE, pp, map_of(op), op & 0xff, to, a, 0, RBX);
    memory_operand(j, to, RBX, -1, 0, vector_disp(r));
}

static void vector_const(struct jit *j, int pp, int op, int to, int a, enum constant c)
{
    vex(j, op & WIDE, pp, map_of(op), op & 0xff, to, a, 0, 0);
    byte(j, (to & 7) << 3 | 4);
    byte(j, 0x25);
    word(j, address(j->base) + (uint32_t)c * 16);
}

static void get_vector(struct jit *j, int x, unsigned r) { vector_rm(j, 2, 0x6f, x, 0, r); }
static void get_low(struct jit *j, int x, unsigned r) { vector_rm(j, 2, 0x7e, x, 0, r); }          /* VMOVQ */
static void get_part(struct jit *j, int x, unsigned r, bool q) { q ? get_vector(j, x, r) : get_low(j, x, r); }
static void zero_vector(struct jit *j, int x) { vector_rr(j, 1, 0xef, x, x, x); }
static void invert_vector(struct jit *j, int x) { vector_const(j, 1, 0xef, x, x, ONES); }

/* kind: 2 for right, 4 for right with sign, 6 for left, 3 for right by bytes. */
static void shift_vector(struct jit *j, int op, int kind, int to, int from, unsigned by)
{
    vector_rr(j, 1, op, kind, to, from);
    byte(j, by);
}

/* ---- Floating point ---- */

/*
 * The host gives the results that Arm specifies when rounding is to nearest, denormals are
 * not flushed, and no NaN is involved; cpu->jit_fp is set for the first two. It is also only
 * set when FPSR.IXC already is, so inexact results leave no trace. Results that are infinite,
 * NaNs or tiny may raise other flags, and are left to the interpreter.
 */
static struct detour *fp_detour(struct jit *j, uint32_t op)
{
    struct detour *d = new_detour(j, op);

    cmp_byte(j, CPU(jit_fp), 0);
    detour_if(j, d, CC_E);
    return d;
}

/* EAX = a bit for each lane whose magnitude is that of a normal number, in XMM1 as a mask. */
static void normal_lanes(struct jit *j, enum fp_type type)
{
    bool dbl = type == D_VECTOR;

    if (dbl) {
        shift_vector(j, 0x73, 6, 1, 0, 1);
        shift_vector(j, 0x73, 2, 1, 1, 53);             /* the exponent */
    } else {
        vector_const(j, 1, 0xdb, 1, 0, ABS_S);
    }
    vector_const(j, 1, 0xfa, 1, 1, dbl ? NORMAL_D : NORMAL_S);
    vector_const(j, 1, MAP2 | 0x3b, 3, 1, dbl ? RANGE_D : RANGE_S);     /* VPMINUD */
    vector_rr(j, 1, 0x76, 1, 1, 3);
}

static void all_lanes(struct jit *j, enum fp_type type)
{
    vector_rr(j, 0, 0x50, RAX, 0, 1);                   /* VMOVMSKPS */
    if (type == S_PAIR)
        alu_imm(j, false, AND, RAX, 3);
    alu_imm(j, false, CMP, RAX, type == S_PAIR ? 3 : 15);
}

/* Take the detour unless the result in XMM0 is beyond doubt. */
static void check_result(struct jit *j, struct detour *d, enum fp_type type, int zeros, unsigned rn, unsigned ra)
{
    bool dbl = type == D_SCALAR;

    d->type = type;
    d->zeros = zeros;
    d->rn = (uint8_t)rn;
    d->ra = (uint8_t)ra;
    if (type == S_SCALAR || dbl) {
        vex_rr(j, dbl, 1, 1, 0x7e, 0, 0, RAX);          /* VMOVD, VMOVQ */
        shift_imm(j, dbl, SHR, RAX, dbl ? 52 : 23);
        alu_imm(j, false, AND, RAX, dbl ? 0x7ff : 0xff);
        alu_imm(j, false, SUB, RAX, 2);
        alu_imm(j, false, CMP, RAX, dbl ? 0x7fc : 0xfc);
        d->doubtful = jump(j, CC_A);
    } else {
        normal_lanes(j, type);
        all_lanes(j, type);
        d->doubtful = jump(j, CC_NE);
    }
    d->fine = j->p;
}

/* The lanes of XMM register x that are zero, to register to, which is not x. XMM4 is zero. */
static void zero_lanes(struct jit *j, int to, int x, bool dbl)
{
    vector_const(j, 1, 0xdb, to, x, dbl ? ABS_D : ABS_S);
    vector_rr(j, 1, dbl ? MAP2 | 0x29 : 0x76, to, to, 4);
}

/*
 * XMM0 has zeros, or worse. Zeros are right if they come from zeros; otherwise they may be
 * tiny results. XMM6 has the second operand. Continue behind this code if in doubt.
 */
static void emit_doubtful(struct jit *j, const struct detour *d)
{
    bool scalar = d->type == S_SCALAR || d->type == D_SCALAR, dbl = d->type == D_SCALAR || d->type == D_VECTOR;

    land(j, d->doubtful);
    if (d->zeros == NO_ZERO)
        return;
    zero_vector(j, 4);
    if (scalar)
        zero_vector(j, 1);                              /* only look at the lowest one */
    zero_lanes(j, 3, 0, dbl);
    if (d->zeros != ALL_ZEROS) {
        get_vector(j, 5, d->rn);
        zero_lanes(j, 7, 5, dbl);
        if (d->zeros != IF_FIRST_IS) {
            zero_lanes(j, 5, 6, dbl);
            vector_rr(j, 1, 0xeb, 7, 7, 5);
        }
        if (d->zeros == IF_ALL_ARE) {
            get_vector(j, 5, d->ra);
            zero_lanes(j, 6, 5, dbl);
            vector_rr(j, 1, 0xdb, 7, 7, 6);
        }
        vector_rr(j, 1, 0xdb, 3, 3, 7);
    }
    vector_rr(j, 1, 0xeb, 1, 1, 3);
    if (scalar) {
        vector_rr(j, 0, 0x50, RAX, 0, 1);
        alu_imm(j, false, AND, RAX, 1);
        set_target(jump(j, CC_NE), d->fine);
    } else {
        all_lanes(j, d->type);
        set_target(jump(j, CC_E), d->fine);
    }
}

/* Take the detour if a lane of XMM register a or b is a NaN. */
static void check_nan(struct jit *j, struct detour *d, int a, int b)
{
    vector_rr(j, 0, 0xc2, 1, a, b);                     /* VCMPPS, unordered */
    byte(j, 3);
    vector_rr(j, 0, 0x50, RAX, 0, 1);
    rr(j, false, TEST, RAX, RAX);
    detour_if(j, d, CC_NE);
}

static void compare_fp(struct jit *j, int to, int a, int b, int how)
{
    vector_rr(j, 0, 0xc2, to, a, b);
    byte(j, (unsigned)how);
}

enum { FP_ADD = 0x58, FP_MUL = 0x59, FP_SUB = 0x5c, FP_MIN = 0x5d, FP_DIV = 0x5e, FP_MAX = 0x5f, FP_SQRT = 0x51 };

/* Arithmetic with two operands, of which the second is in XMM6, or three for fused (0 if not). */
static void fp_arithmetic(struct jit *j, uint32_t op, enum fp_type type, int opcode, int fused, unsigned rd,
                          unsigned rn, unsigned ra)
{
    static const int prefix[] = { [S_SCALAR] = 2, [D_SCALAR] = 3, [S_VECTOR] = 0, [S_PAIR] = 0, [D_VECTOR] = 1 };
    bool dbl = type == D_SCALAR || type == D_VECTOR, scalar = type == S_SCALAR || type == D_SCALAR;
    struct detour *d = fp_detour(j, op);
    int zeros;

    if (fused) {
        /* to = to op first * second */
        type == S_SCALAR ? vector_rm(j, 1, 0x6e, 0, 0, ra) : get_part(j, 0, ra, type != D_SCALAR && type != S_PAIR);
        vector_rm(j, 1, MAP2 | (dbl ? WIDE : 0) | (fused + scalar), 0, 6, rn);
        zeros = IF_ALL_ARE;
        if (type == S_PAIR)
            vector_rr(j, 2, 0x7e, 0, 0, 0);
    } else {
        if (type == S_SCALAR)
            vector_rm(j, 1, 0x6e, 0, 0, rn);            /* VMOVD */
        else
            get_part(j, 0, rn, type != D_SCALAR && type != S_PAIR);
        if (opcode == FP_DIV && type == S_PAIR)
            vector_const(j, 1, 0xeb, 6, 6, FLOAT_ONE_HIGH);     /* rather than 0 / 0 */
        vector_rr(j, prefix[type], opcode, 0, 0, 6);
        zeros = opcode == FP_MUL ? IF_ONE_IS : opcode == FP_DIV ? IF_FIRST_IS : ALL_ZEROS;
    }
    check_result(j, d, type, zeros, rn, ra);
    set_vector(j, 0, rd);
    detour_returns(j, d);
}

static void get_operand(struct jit *j, int x, enum fp_type type, unsigned r)
{
    if (type == S_SCALAR)
        vector_rm(j, 1, 0x6e, x, 0, r);
    else
        get_part(j, x, r, type != D_SCALAR && type != S_PAIR);
}

static bool fp_three_same(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned rd = bits(insn, 4, 0), n = bits(insn, 9, 5), m = bits(insn, 20, 16);
    bool q = bit(insn, 30), dbl = bit(insn, 22);
    unsigned kind = (unsigned)bit(insn, 29) << 5 | (unsigned)bit(insn, 23) << 4 | bits(insn, 13, 11);
    enum fp_type type = dbl ? D_VECTOR : q ? S_VECTOR : S_PAIR;
    struct detour *d;
    int opcode = 0, fused = 0;

    if (dbl && !q)
        return false;
    switch (kind) {
    case 0x01: fused = 0xb8; break;                     /* FMLA, FMLS */
    case 0x11: fused = 0xbc; break;
    case 0x02: opcode = FP_ADD; break;
    case 0x12: opcode = FP_SUB; break;
    case 0x23: opcode = FP_MUL; break;
    case 0x27: opcode = FP_DIV; break;
    }
    if (opcode || fused) {
        get_part(j, 6, m, q);
        fp_arithmetic(j, op, type, opcode, fused, rd, n, rd);
        return true;
    }
    if (dbl)
        return false;
    switch (kind) {
    case 0x00: case 0x06: case 0x10: case 0x16: {       /* FMAXNM, FMAX, FMINNM, FMIN */
        bool max = kind < 0x10;

        d = fp_detour(j, op);
        get_part(j, 5, n, q);
        get_part(j, 6, m, q);
        check_nan(j, d, 5, 6);
        /* Of equal ones the host returns the second, but +0 is greater than -0. */
        vector_rr(j, 0, max ? FP_MAX : FP_MIN, 0, 5, 6);
        compare_fp(j, 1, 5, 6, 0);
        vector_rr(j, 1, max ? 0xdb : 0xeb, 3, 5, 6);
        vector_rr(j, 1, MAP3 | 0x4a, 0, 0, 3);          /* VBLENDVPS */
        byte(j, 1 << 4);
        break;
    }
    case 0x04: case 0x24: case 0x34:                    /* FCMEQ, FCMGE, FCMGT */
        d = fp_detour(j, op);
        get_part(j, 5, n, q);
        get_part(j, 6, m, q);
        check_nan(j, d, 5, 6);
        kind == 0x04 ? compare_fp(j, 0, 5, 6, 0) : compare_fp(j, 0, 6, 5, kind == 0x24 ? 2 : 1);
        break;
    default:
        return false;
    }
    finish_vector(j, q, rd);
    detour_returns(j, d);
    return true;
}

static bool fp_by_element(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned rd = bits(insn, 4, 0), n = bits(insn, 9, 5), m = bits(insn, 20, 16), opc = bits(insn, 15, 12), index;
    bool q = bit(insn, 30), dbl = bit(insn, 22);

    if (bit(insn, 29) || !bit(insn, 23) || (dbl && (!q || bit(insn, 21))) || (opc != 1 && opc != 5 && opc != 9))
        return false;
    index = dbl ? bit(insn, 11) : (unsigned)bit(insn, 11) << 1 | bit(insn, 21);
    vex_rm(j, 1, 2, dbl ? 0x59 : 0x58, 6, 0, RBX, -1, vector_disp(m) + (int)(index << (dbl ? 3 : 2)));  /* VPBROADCAST */
    if (!q)
        vector_rr(j, 2, 0x7e, 6, 0, 6);
    fp_arithmetic(j, op, dbl ? D_VECTOR : q ? S_VECTOR : S_PAIR, FP_MUL, opc == 9 ? 0 : opc == 1 ? 0xb8 : 0xbc, rd, n, rd);
    return true;
}

/* Conversion to an integer: the host has a value of its own for all that does not fit. */
static bool fp_to_general(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned rd = bits(insn, 4, 0), n = bits(insn, 9, 5);
    bool dbl = bit(insn, 22), sf = bit(insn, 31);
    struct detour *d = fp_detour(j, op);
    int h;

    vex(j, sf, dbl ? 3 : 2, 1, 0x2c, RAX, 0, 0, RBX);   /* VCVTTSS2SI, VCVTTSD2SI */
    memory_operand(j, RAX, RBX, -1, 0, vector_disp(n));
    if (sf) {
        mov_imm(j, RCX, 1ull << 63);
        rr(j, true, CMP, RCX, RAX);
    } else {
        alu_imm(j, false, CMP, RAX, INT32_MIN);
    }
    detour_if(j, d, CC_E);
    h = def(j, dest(rd));
    mov(j, true, h, RAX);
    detour_returns(j, d);
    return true;
}

static bool fp_scalar(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned rd = bits(insn, 4, 0), n = bits(insn, 9, 5), m = bits(insn, 20, 16);
    bool dbl = bit(insn, 22), sf = bit(insn, 31);
    enum fp_type type = dbl ? D_SCALAR : S_SCALAR;
    static const uint8_t two[] = { FP_MUL, FP_DIV, FP_ADD, FP_SUB };
    static const uint8_t fused[] = { 0xb8, 0xbc, 0xbe, 0xba };  /* FMADD, FMSUB, FNMADD, FNMSUB */
    struct detour *d;

    if (bit(insn, 23))
        return false;
    if ((insn & 0x7f000000) == 0x1f000000) {
        if (sf)
            return false;
        get_operand(j, 6, type, m);
        fp_arithmetic(j, op, type, 0, fused[(unsigned)bit(insn, 21) << 1 | bit(insn, 15)], rd, n, bits(insn, 14, 10));
        return true;
    }
    if ((insn & 0x7f20fc00) == 0x1e200000) {
        switch (m) {
        case 0x02: case 0x03: {                         /* SCVTF, UCVTF */
            int h = use(j, (int)n);

            if (m == 3 && sf)
                return false;
            d = fp_detour(j, op);
            if (m == 3) {
                rr(j, false, MOV, h, RAX);              /* clears the upper half */
                h = RAX;
            }
            zero_vector(j, 0);
            vex_rr(j, sf || m == 3, dbl ? 3 : 2, 1, 0x2a, 0, 0, h);     /* VCVTSI2SS, VCVTSI2SD */
            set_vector(j, 0, rd);
            detour_returns(j, d);
            return true;
        }
        case 0x18:
            return fp_to_general(j, insn, op);
        }
        return false;
    }
    if (sf || !bit(insn, 21))
        return false;
    if ((insn & 0x7f207c00) == 0x1e204000) {
        switch (bits(insn, 20, 15)) {
        case 0x01: case 0x02: {                         /* FABS, FNEG */
            bool neg = bit(insn, 16);

            get_operand(j, 0, type, n);
            vector_const(j, 1, neg ? 0xef : 0xdb, 0, 0, neg ? (dbl ? LOW_SIGN_D : LOW_SIGN_S) : dbl ? ABS_D : ABS_S);
            set_vector(j, 0, rd);
            return true;
        }
        case 0x03:                                      /* FSQRT */
            get_operand(j, 6, type, n);
            d = fp_detour(j, op);
            zero_vector(j, 0);
            vector_rr(j, dbl ? 3 : 2, FP_SQRT, 0, 0, 6);
            check_result(j, d, type, IF_FIRST_IS, n, 0);
            break;
        case 0x04:                                      /* FCVT, to single */
            if (!dbl)
                return false;
            d = fp_detour(j, op);
            zero_vector(j, 0);
            vector_rm(j, 3, 0x5a, 0, 0, n);
            check_result(j, d, S_SCALAR, NO_ZERO, n, 0);
            break;
        case 0x05:                                      /* and to double */
            if (dbl)
                return false;
            d = fp_detour(j, op);
            zero_vector(j, 0);
            vector_rm(j, 2, 0x5a, 0, 0, n);
            check_result(j, d, D_SCALAR, ALL_ZEROS, n, 0);
            break;
        default:
            return false;
        }
        set_vector(j, 0, rd);
        detour_returns(j, d);
        return true;
    }
    if ((insn & 0x7f20fc07) == 0x1e202000) {            /* FCMP, FCMPE */
        d = fp_detour(j, op);
        get_operand(j, 0, type, n);
        if (bit(insn, 3))
            zero_vector(j, 1);
        else
            get_operand(j, 1, type, m);
        vector_rr(j, dbl, 0x2e, 0, 0, 1);               /* VUCOMISS, VUCOMISD */
        detour_if(j, d, CC_P);
        setcc_mem(j, CC_B, CPU(n));
        setcc_mem(j, CC_E, CPU(z));
        setcc_mem(j, CC_AE, CPU(c));
        opcode(j, false, 0xc6, 0, 0, RBX, false);
        memory_operand(j, 0, RBX, -1, 0, CPU(v));
        byte(j, 0);
        detour_returns(j, d);
        /* After the detour the host's flags would be others. */
        j->flags = NONE;
        return true;
    }
    if ((insn & 0x7f201fe0) == 0x1e201000) {            /* FMOV with an immediate */
        mov_imm(j, RAX, fp_expand_imm(dbl ? FP_DOUBLE : FP_SINGLE, bits(insn, 20, 13)));
        vex_rr(j, true, 1, 1, 0x6e, 0, 0, RAX);
        set_vector(j, 0, rd);
        return true;
    }
    if (bits(insn, 11, 10) == 3) {                      /* FCSEL */
        int cc = condition(j, bits(insn, 15, 12));
        uint8_t *skip = NULL;

        get_operand(j, 0, type, cc == NEVER ? m : n);
        if (cc < ALWAYS) {
            skip = jump(j, cc);
            get_operand(j, 0, type, m);
            land(j, skip);
        }
        set_vector(j, 0, rd);
        return true;
    }
    if (bits(insn, 11, 10) == 2 && bits(insn, 15, 12) < 4) {
        get_operand(j, 6, type, m);
        fp_arithmetic(j, op, type, two[bits(insn, 15, 12)], 0, rd, n, 0);
        return true;
    }
    return false;
}

/* ---- More on integers ---- */

/* XMM0 = the elements of half of a register, widened. */
static void widen(struct jit *j, int x, unsigned r, unsigned size, bool u, bool upper)
{
    static const int ops[2][3] = { { 0x20, 0x23, 0x25 }, { 0x30, 0x33, 0x35 } };

    vex_rm(j, 1, 2, ops[u][size], x, 0, RBX, -1, vector_disp(r) + (upper ? 8 : 0));     /* VPMOVSX, VPMOVZX */
}

static bool three_different(struct jit *j, uint32_t insn)
{
    static const int add[] = { 0xfd, 0xfe, 0xd4 }, sub[] = { 0xf9, 0xfa, 0xfb };
    unsigned size = bits(insn, 23, 22), rd = bits(insn, 4, 0), n = bits(insn, 9, 5), m = bits(insn, 20, 16);
    unsigned kind = bits(insn, 15, 12);
    bool q = bit(insn, 30), u = bit(insn, 29), wide = kind == 1 || kind == 3;

    if (size == 3 || !(1u << kind & 0x150f))
        return false;
    if (wide)
        get_vector(j, 0, n);
    else
        widen(j, 0, n, size, u, q);
    widen(j, 1, m, size, u, q);
    if (kind < 4) {
        vector_rr(j, 1, (kind & 2 ? sub : add)[size], 0, 0, 1);
    } else {
        vector_rr(j, 1, size == 0 ? 0xd5 : size == 1 ? MAP2 | 0x40 : u ? 0xf4 : MAP2 | 0x28, 0, 0, 1);
        if (kind != 12) {                               /* MLAL, MLSL */
            get_vector(j, 1, rd);
            vector_rr(j, 1, (kind == 10 ? sub : add)[size], 0, 1, 0);
        }
    }
    set_vector(j, 0, rd);
    return true;
}

/* The lower halves of the elements of XMM0, to the lower half or behind that of Vd. */
static void narrow(struct jit *j, unsigned size, bool upper, unsigned rd)
{
    if (size == 2) {
        vector_rr(j, 1, 0x70, 0, 0, 0);                 /* VPSHUFD */
        byte(j, 0x08);
        vector_rr(j, 2, 0x7e, 0, 0, 0);
    } else {
        vector_const(j, 1, MAP2 | 0x00, 0, 0, size ? NARROW_S : NARROW_H);
    }
    if (upper) {
        get_low(j, 1, rd);
        vector_rr(j, 1, 0x6c, 0, 1, 0);
    }
    set_vector(j, 0, rd);
}

static bool permute(struct jit *j, uint32_t insn)
{
    static const int low_halves[] = { 0x60, 0x61, 0x62, 0x6c }, high_halves[] = { 0x68, 0x69, 0x6a, 0x6d };
    unsigned size = bits(insn, 23, 22), rd = bits(insn, 4, 0), n = bits(insn, 9, 5), m = bits(insn, 20, 16);
    unsigned kind = bits(insn, 13, 12);
    bool q = bit(insn, 30), second = bit(insn, 14);

    if (!kind || (size == 3 && !q))
        return false;
    if (size == 3 || (size == 2 && !q))
        kind = 3;                                       /* they are all the same */
    get_part(j, 0, n, q);
    if (kind == 3) {                                    /* ZIP */
        get_part(j, 1, m, q);
        vector_rr(j, 1, (q && second ? high_halves : low_halves)[size], 0, 0, 1);
        if (!q && second)
            shift_vector(j, 0x73, 3, 0, 0, 8);
    } else if (kind == 1 && size == 2) {                /* UZP */
        vector_rm(j, 0, 0xc6, 0, 0, m);                 /* VSHUFPS */
        byte(j, second ? 0xdd : 0x88);
    } else if (kind == 1) {
        get_part(j, 1, m, q);
        for (int x = 0; x < 2; x++) {
            if (second)
                shift_vector(j, size ? 0x72 : 0x71, 2, x, x, 8u << size);
            vector_const(j, 1, MAP2 | 0x00, x, x, size ? NARROW_S : NARROW_H);
        }
        vector_rr(j, 1, q ? 0x6c : 0x62, 0, 0, 1);
    } else {                                            /* TRN */
        int shift = size == 2 ? 0x73 : 0x72;

        if (!size)
            return false;
        get_part(j, 1, m, q);
        if (second)
            shift_vector(j, shift, 2, 0, 0, 8u << size);
        else
            shift_vector(j, shift, 6, 1, 1, 8u << size);
        vector_rr(j, 1, MAP3 | 0x0e, 0, 0, 1);          /* VPBLENDW */
        byte(j, size == 2 ? 0xcc : 0xaa);
    }
    finish_vector(j, q, rd);
    return true;
}

static bool table(struct jit *j, uint32_t insn)
{
    unsigned n = bits(insn, 9, 5), m = bits(insn, 20, 16);

    if (bits(insn, 23, 22) || bit(insn, 12) || bit(insn, 14))
        return false;
    get_vector(j, 3, m);
    vector_const(j, 1, 0xdc, 1, 3, TABLE_LIMIT);        /* VPADDUSB: above 15 the highest bit is set */
    get_vector(j, 0, n);
    vector_rr(j, 1, MAP2 | 0x00, 0, 0, 1);
    if (bit(insn, 13)) {
        vector_const(j, 1, 0xf8, 3, 3, SIXTEEN);
        vector_const(j, 1, 0xdc, 3, 3, TABLE_LIMIT);
        get_vector(j, 1, (n + 1) % 32);
        vector_rr(j, 1, MAP2 | 0x00, 1, 1, 3);
        vector_rr(j, 1, 0xeb, 0, 0, 1);
    }
    finish_vector(j, bit(insn, 30), bits(insn, 4, 0));
    return true;
}

static bool two_misc(struct jit *j, uint32_t insn, uint32_t op)
{
    static const int eq[] = { 0x74, 0x75, 0x76, MAP2 | 0x29 }, gt[] = { 0x64, 0x65, 0x66, MAP2 | 0x37 };
    static const int sub[] = { 0xf8, 0xf9, 0xfa, 0xfb };
    unsigned size = bits(insn, 23, 22), rd = bits(insn, 4, 0), n = bits(insn, 9, 5), kind = bits(insn, 16, 12);
    bool q = bit(insn, 30), u = bit(insn, 29);
    struct detour *d;

    if (size == 3 && !q)
        return false;
    kind |= (unsigned)u << 5;
    if ((kind & 31) >= 0x0c && (kind & 31) != 0x12 && (kind & 31) != 0x14 && (kind & 31) != 0x13) {
        bool dbl = size & 1;
        enum constant c;

        if (dbl && !q)
            return false;
        kind |= (size >> 1) << 6;
        if (kind == 0x4f || kind == 0x6f) {             /* FABS, FNEG */
            c = kind == 0x4f ? (dbl ? ABS_D : ABS_S) : dbl ? SIGN_D : SIGN_S;
            get_part(j, 0, n, q);
            vector_const(j, 1, kind == 0x4f ? 0xdb : 0xef, 0, 0, c);
            finish_vector(j, q, rd);
            return true;
        }
        if (dbl)
            return false;
        switch (kind) {
        case 0x4c: case 0x4d: case 0x4e: case 0x6c: case 0x6d:      /* compare with zero: GT, EQ, LT, GE, LE */
            d = fp_detour(j, op);
            get_part(j, 5, n, q);
            zero_vector(j, 6);
            check_nan(j, d, 5, 5);
            if (kind == 0x4c || kind == 0x6c)
                compare_fp(j, 0, 6, 5, kind == 0x4c ? 1 : 2);
            else
                compare_fp(j, 0, 5, 6, kind == 0x4d ? 0 : kind == 0x4e ? 1 : 2);
            break;
        case 0x18: case 0x58: case 0x19: case 0x59: case 0x79:      /* FRINTN, FRINTP, FRINTM, FRINTZ, FRINTI */
            d = fp_detour(j, op);
            get_part(j, 5, n, q);
            check_nan(j, d, 5, 5);
            vector_rr(j, 1, MAP3 | 0x08, 0, 0, 5);                  /* VROUNDPS */
            byte(j, 8 | (kind == 0x58 ? 2 : kind == 0x19 ? 1 : kind == 0x59 ? 3 : 0));
            break;
        case 0x1d:                                                  /* SCVTF */
            d = fp_detour(j, op);
            get_part(j, 0, n, q);
            vector_rr(j, 0, 0x5b, 0, 0, 0);                         /* VCVTDQ2PS */
            break;
        case 0x5b:                                                  /* FCVTZS */
            d = fp_detour(j, op);
            get_part(j, 0, n, q);
            vector_rr(j, 2, 0x5b, 0, 0, 0);                         /* VCVTTPS2DQ */
            vector_const(j, 1, 0x76, 1, 0, SIGN_S);
            vector_rr(j, 0, 0x50, RAX, 0, 1);
            rr(j, false, TEST, RAX, RAX);
            detour_if(j, d, CC_NE);
            break;
        case 0x7f:                                                  /* FSQRT */
            get_part(j, 6, n, q);
            d = fp_detour(j, op);
            vector_rr(j, 0, FP_SQRT, 0, 0, 6);
            check_result(j, d, q ? S_VECTOR : S_PAIR, IF_FIRST_IS, n, 0);
            break;
        default:
            return false;
        }
        finish_vector(j, q, rd);
        detour_returns(j, d);
        return true;
    }
    if (kind == 0x12) {                                 /* XTN */
        if (size == 3)
            return false;
        get_vector(j, 0, n);
        narrow(j, size, q, rd);
        return true;
    }
    if (kind == 0x33) {                                 /* SHLL */
        if (size == 3)
            return false;
        widen(j, 0, n, size, true, q);
        shift_vector(j, 0x71 + (int)size, 6, 0, 0, 8u << size);
        set_vector(j, 0, rd);
        return true;
    }
    if (kind == 0x25 && size)
        return false;
    get_part(j, 0, n, q);
    switch (kind) {
    case 0x25: invert_vector(j, 0); break;              /* NOT */
    case 0x08: case 0x29:                               /* CMGT, and CMLE, with zero */
        zero_vector(j, 1);
        vector_rr(j, 1, gt[size], 0, 0, 1);
        if (kind == 0x29)
            invert_vector(j, 0);
        break;
    case 0x0a: case 0x28:                               /* CMLT, CMGE */
        zero_vector(j, 1);
        vector_rr(j, 1, gt[size], 0, 1, 0);
        if (kind == 0x28)
            invert_vector(j, 0);
        break;
    case 0x09:                                          /* CMEQ */
        zero_vector(j, 1);
        vector_rr(j, 1, eq[size], 0, 0, 1);
        break;
    case 0x2b:                                          /* NEG */
        zero_vector(j, 1);
        vector_rr(j, 1, sub[size], 0, 1, 0);
        break;
    case 0x0b:                                          /* ABS */
        if (size == 3)
            return false;
        vector_rr(j, 1, MAP2 | (0x1c + (int)size), 0, 0, 0);
        break;
    default:
        return false;
    }
    finish_vector(j, q, rd);
    return true;
}

static bool three_same(struct jit *j, uint32_t insn)
{
    unsigned size = bits(insn, 23, 22), rd = bits(insn, 4, 0), n = bits(insn, 9, 5), m = bits(insn, 20, 16);
    bool u = bit(insn, 29), q = bit(insn, 30);
    static const int16_t add[] = { 0xfc, 0xfd, 0xfe, 0xd4 }, sub[] = { 0xf8, 0xf9, 0xfa, 0xfb };
    static const int16_t eq[] = { 0x74, 0x75, 0x76, 0x129 }, gt[] = { 0x64, 0x65, 0x66, 0x137 };
    static const int16_t max[2][3] = { { 0x13c, 0xee, 0x13d }, { 0xde, 0x13e, 0x13f } };
    static const int16_t min[2][3] = { { 0x138, 0xea, 0x139 }, { 0xda, 0x13a, 0x13b } };
    static const int16_t mul[] = { 0, 0xd5, 0x140 };

    switch (bits(insn, 15, 11)) {
    case 3:
        if (u && size) {                                /* BSL, BIT, BIF */
            get_vector(j, 0, n);
            get_vector(j, 1, size == 1 ? m : rd);
            vector_rr(j, 1, 0xef, 0, 0, 1);
            if (size == 3) {
                get_vector(j, 3, m);
                vector_rr(j, 1, 0xdf, 0, 3, 0);         /* VPANDN inverts the first */
            } else {
                vector_rm(j, 1, 0xdb, 0, 0, size == 1 ? rd : m);
            }
            vector_rr(j, 1, 0xef, 0, 0, 1);
            break;
        }
        if (u)
            vector_op(j, 0xef, n, m);                   /* EOR */
        else if (size == 0)
            vector_op(j, 0xdb, n, m);                   /* AND */
        else if (size == 1)
            vector_op(j, 0xdf, m, n);                   /* BIC: VPANDN inverts the first */
        else if (size == 2)
            vector_op(j, 0xeb, n, m);                   /* ORR */
        else {                                          /* ORN */
            get_vector(j, 0, m);
            invert_vector(j, 0);
            vector_rm(j, 1, 0xeb, 0, 0, n);
        }
        break;
    case 6: case 7:                                     /* CMGT, CMHI, CMGE, CMHS */
        if (size == 3 && (u || !q))
            return false;
        if (!u) {
            bit(insn, 11) ? vector_op(j, gt[size], m, n) : vector_op(j, gt[size], n, m);
        } else {                                        /* the smaller one is ... */
            vector_op(j, min[1][size], n, m);
            vector_rm(j, 1, eq[size], 0, 0, bit(insn, 11) ? m : n);
        }
        if (u != bit(insn, 11))
            invert_vector(j, 0);
        break;
    case 12: case 13:
        if (size == 3)
            return false;
        vector_op(j, (bit(insn, 11) ? min : max)[u][size], n, m);
        break;
    case 16:
        if (size == 3 && !q)
            return false;
        vector_op(j, u ? sub[size] : add[size], n, m);
        break;
    case 17:                                            /* CMEQ, CMTST */
        if (size == 3 && !q)
            return false;
        if (u) {
            vector_op(j, eq[size], n, m);
        } else {
            vector_op(j, 0xdb, n, m);
            zero_vector(j, 1);
            vector_rr(j, 1, eq[size], 0, 0, 1);
            invert_vector(j, 0);
        }
        break;
    case 18: case 19:                                   /* MLA, MLS, MUL */
        if (size == 0 || size == 3 || (u && bit(insn, 11)))
            return false;
        vector_op(j, mul[size], n, m);
        if (!bit(insn, 11)) {
            get_vector(j, 1, rd);
            vector_rr(j, 1, (u ? sub : add)[size], 0, 1, 0);
        }
        break;
    default:
        return false;
    }
    finish_vector(j, q, rd);
    return true;
}

/* DUP, INS, UMOV and SMOV. */
static bool copy(struct jit *j, uint32_t insn)
{
    unsigned imm5 = bits(insn, 20, 16), size, index, n = bits(insn, 9, 5), rd = bits(insn, 4, 0);
    bool q = bit(insn, 30);
    static const int broadcast[] = { 0x78, 0x79, 0x58, 0x59 };
    static const int insert[] = { MAP3 | 0x20, 0xc4, MAP3 | 0x22, MAP3 | WIDE | 0x22 };     /* VPINSR */
    int at, h;

    if (!(imm5 & 15))
        return false;
    size = (unsigned)__builtin_ctz(imm5);
    index = imm5 >> (size + 1);
    at = vector_disp(n) + (int)(index << size);
    if (bit(insn, 29)) {                                /* INS from an element */
        if (!q)
            return false;
        load_from(j, RDX, size, false, true, vector_disp(n) + (int)(bits(insn, 14, 11) >> size << size));
        get_vector(j, 0, rd);
        vector_rr(j, 1, insert[size], 0, 0, RDX);
        byte(j, index);
        set_vector(j, 0, rd);
        return true;
    }
    switch (bits(insn, 14, 11)) {
    case 0: case 1:                                     /* DUP */
        if (size == 3 && !q)
            return false;
        if (bit(insn, 11)) {
            h = use(j, (int)n);
            vex_rr(j, size == 3, 1, 1, 0x6e, 0, 0, h);  /* VMOVD, VMOVQ */
            vex_rr(j, false, 1, 2, broadcast[size], 0, 0, 0);
        } else {
            vex_rm(j, 1, 2, broadcast[size], 0, 0, RBX, -1, at);
        }
        finish_vector(j, q, rd);
        return true;
    case 3:                                             /* INS from a general register */
        if (!q)
            return false;
        h = use(j, (int)n);
        get_vector(j, 0, rd);
        vector_rr(j, 1, insert[size], 0, 0, h);
        byte(j, index);
        set_vector(j, 0, rd);
        return true;
    case 7:                                             /* UMOV */
        if (q != (size == 3))
            return false;
        load_from(j, def(j, dest(rd)), size, false, true, at);
        return true;
    case 5:                                             /* SMOV */
        if (size == 3 || (size == 2 && !q))
            return false;
        load_from(j, def(j, dest(rd)), size, true, q, at);
        return true;
    }
    return false;
}

static bool shift_by_constant(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned immh = bits(insn, 22, 19), amount = bits(insn, 22, 16), size, width;
    unsigned kind = bits(insn, 15, 11), n = bits(insn, 9, 5), rd = bits(insn, 4, 0);
    bool u = bit(insn, 29), q = bit(insn, 30);
    static const int ops[] = { 0x71, 0x71, 0x72, 0x73 }, add[] = { 0xfc, 0xfd, 0xfe, 0xd4 };

    if (!immh)
        return false;
    size = 31 - (unsigned)__builtin_clz(immh);
    width = 8u << size;
    switch (kind) {
    case 0: case 2:                                     /* USHR, SSHR, USRA, SSRA */
        if ((size == 3 && (!q || !u)) || (size == 0 && !u))
            return false;
        amount = 2 * width - amount;
        get_vector(j, 0, n);
        shift_vector(j, ops[size], u ? 2 : 4, 0, 0, amount);
        if (size == 0) {
            mov_imm(j, RAX, 0xffu >> amount);
            vex_rr(j, false, 1, 1, 0x6e, 1, 0, RAX);
            vector_rr(j, 1, MAP2 | 0x78, 1, 0, 1);      /* VPBROADCASTB */
            vector_rr(j, 1, 0xdb, 0, 0, 1);
        }
        if (kind == 2)
            vector_rm(j, 1, add[size], 0, 0, rd);
        break;
    case 10:                                            /* SHL */
        if (u || (size == 3 && !q))
            return false;
        amount -= width;
        get_vector(j, 0, n);
        shift_vector(j, ops[size], 6, 0, 0, amount);
        if (size == 0) {
            mov_imm(j, RAX, 0xffu << amount & 0xff);
            vex_rr(j, false, 1, 1, 0x6e, 1, 0, RAX);
            vector_rr(j, 1, MAP2 | 0x78, 1, 0, 1);
            vector_rr(j, 1, 0xdb, 0, 0, 1);
        }
        break;
    case 16:                                            /* SHRN */
        if (u || size == 3)
            return false;
        get_vector(j, 0, n);
        shift_vector(j, ops[size + 1], 2, 0, 0, 2 * width - amount);
        narrow(j, size, q, rd);
        return true;
    case 20:                                            /* SSHLL, USHLL */
        if (size == 3)
            return false;
        widen(j, 0, n, size, u, q);
        if (amount - width)
            shift_vector(j, ops[size + 1], 6, 0, 0, amount - width);
        set_vector(j, 0, rd);
        return true;
    case 28: case 31: {                                 /* SCVTF, FCVTZS with fixed point, single precision */
        unsigned scale = 2 * width - amount;
        struct detour *d;

        if (size != 2 || u)
            return false;
        d = fp_detour(j, op);
        get_part(j, 0, n, q);
        if (kind == 28)
            vector_rr(j, 0, 0x5b, 0, 0, 0);             /* VCVTDQ2PS */
        mov_imm(j, RAX, (kind == 28 ? 127 - scale : 127 + scale) << 23);
        vex_rr(j, false, 1, 1, 0x6e, 1, 0, RAX);
        vector_rr(j, 1, MAP2 | 0x18, 1, 0, 1);          /* VBROADCASTSS */
        vector_rr(j, 0, FP_MUL, 0, 0, 1);
        if (kind == 31) {
            vector_rr(j, 2, 0x5b, 0, 0, 0);             /* VCVTTPS2DQ */
            vector_const(j, 1, 0x76, 1, 0, SIGN_S);
            vector_rr(j, 0, 0x50, RAX, 0, 1);
            rr(j, false, TEST, RAX, RAX);
            detour_if(j, d, CC_NE);
        }
        finish_vector(j, q, rd);
        detour_returns(j, d);
        return true;
    }
    default:
        return false;
    }
    finish_vector(j, q, rd);
    return true;
}

static bool vector(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned rd = bits(insn, 4, 0), n = bits(insn, 9, 5);
    bool q = bit(insn, 30);
    uint64_t constant;

    if ((insn & 0xbf208c00) == 0x0e000000)
        return table(j, insn);
    if ((insn & 0xbf208c00) == 0x0e000800)
        return permute(j, insn);
    if ((insn & 0xbf208400) == 0x2e000000) {            /* EXT */
        unsigned from = bits(insn, 14, 11), m = bits(insn, 20, 16);

        if (bits(insn, 23, 22) || (!q && from > 7))
            return false;
        if (q) {
            get_vector(j, 0, m);
            vector_rm(j, 1, MAP3 | 0x0f, 0, 0, n);      /* VPALIGNR */
            byte(j, from);
        } else {
            get_low(j, 0, n);
            get_low(j, 1, m);
            vector_rr(j, 1, 0x6c, 0, 0, 1);             /* VPUNPCKLQDQ */
            shift_vector(j, 0x73, 3, 0, 0, from);       /* VPSRLDQ */
        }
        finish_vector(j, q, rd);
        return true;
    }
    if ((insn & 0x9f3e0c00) == 0x0e200800)
        return two_misc(j, insn, op);
    if ((insn & 0x9f200c00) == 0x0e200000)
        return three_different(j, insn);
    if ((insn & 0x9f20c400) == 0x0e20c400)
        return fp_three_same(j, insn, op);
    if ((insn & 0x9f000400) == 0x0f000000)
        return fp_by_element(j, insn, op);
    if ((insn & 0xff000000) == 0x1e000000 || (insn & 0xff000000) == 0x9e000000 || (insn & 0xff000000) == 0x1f000000) {
        if (fp_scalar(j, insn, op))
            return true;
    }

    if ((insn & 0x9f200400) == 0x0e200400)
        return three_same(j, insn);
    if ((insn & 0x9fe08400) == 0x0e000400)
        return copy(j, insn);
    if ((insn & 0x9ff80400) == 0x0f000400) {
        if (!simd_constant(insn, &constant))
            return false;
        mov_imm(j, RAX, constant);
        vex_rr(j, true, 1, 1, 0x6e, 0, 0, RAX);         /* VMOVQ */
        if (bit(insn, 30))
            vex_rr(j, false, 1, 1, 0x6c, 0, 0, 0);      /* VPUNPCKLQDQ */
        set_vector(j, 0, rd);
        return true;
    }
    if ((insn & 0x9f800400) == 0x0f000400)
        return shift_by_constant(j, insn, op);
    switch (insn >> 10) {
    case 0x9e660000 >> 10: case 0x1e260000 >> 10:       /* FMOV to general registers */
        load_from(j, def(j, dest(rd)), insn >> 31 ? 3 : 2, false, true, vector_disp(n));
        return true;
    case 0x9e670000 >> 10: case 0x1e270000 >> 10:       /* and from them */
        vex_rr(j, insn >> 31, 1, 1, 0x6e, 0, 0, use(j, (int)n));
        set_vector(j, 0, rd);
        return true;
    case 0x1e604000 >> 10:                              /* FMOV D */
        vex_rm(j, 2, 1, 0x7e, 0, 0, RBX, -1, vector_disp(n));
        set_vector(j, 0, rd);
        return true;
    case 0x1e204000 >> 10:                              /* FMOV S */
        vex_rm(j, 1, 1, 0x6e, 0, 0, RBX, -1, vector_disp(n));
        set_vector(j, 0, rd);
        return true;
    }
    return false;
}

/* ---- Blocks ---- */

/* Call the interpreter's handler for an instruction in the middle of a block. */
static void call_interpreter(struct jit *j, uint32_t insn, uint32_t op)
{
    unsigned group = bits(insn, 28, 25);
    struct detour *d;

    if (group == 7 || group == 15 || (insn & 0xfff00000) == 0xd5300000) {       /* MRS */
        /* Of the general registers these only read Rn or Rm, and only write Rd. */
        int rd = j->where[bits(insn, 4, 0)];

        flush(j, 0xffff & ~PRESERVED, true);
        flush(j, PRESERVED, false);
        if (rd >= 0)
            forget(j, rd);
        call_handler(j, op);
        d = new_detour(j, op);
    } else {
        flush(j, 0xffff, true);
        set_pc(j, (int)here(j), RAX);
        call_handler(j, op);
        d = new_detour(j, op);
    }
    d->only_fail = true;
    detour_if(j, d, CC_NE);
    if ((insn & ~31u) == 0xd51b4220 || (insn & 0xfffff0ff) == 0xd50340ff) {     /* MSR DAIF, DAIFClr */
        d = new_detour(j, op);
        d->leave = true;
        alu_mem_imm(j, false, CMP, RBX, CPU(jit_lines), -1);
        detour_if(j, d, CC_E);
    }
    j->sp_aligned &= j->where[R_SP] >= 0;
}

/* System instructions that change nothing but registers or memory. */
static bool harmless(uint32_t insn)
{
    if ((insn & 0xfff00000) == 0xd5300000)              /* MRS, but not of the performance monitors */
        return bits(insn, 15, 12) != 9;
    switch (insn & ~31u) {
    case 0xd51bd040: case 0xd51bd060:                   /* MSR TPIDR_EL0, TPIDRRO_EL0 */
    case 0xd51b4200: case 0xd51b4400: case 0xd51b4420:  /* NZCV, FPCR, FPSR */
    case 0xd5184100:                                    /* SP_EL0 */
    case 0xd50b7420: case 0xd50b7460: case 0xd50b7480:  /* DC ZVA, GVA, GZVA */
    case 0xd50b7a20: case 0xd50b7b20: case 0xd50b7e20:  /* DC CVAC, CVAU, CIVAC */
    case 0xd51b4220:                                    /* DAIF, but see cpu_check_lines() */
        return true;
    }
    switch (insn) {
    case 0xd503201f:                                    /* NOP */
    case 0xd503233f: case 0xd503237f: case 0xd50323bf: case 0xd50323ff:     /* PACIASP, PACIBSP, AUTIASP, AUTIBSP */
    case 0xd503241f: case 0xd503245f: case 0xd503249f: case 0xd50324df:     /* BTI */
    case 0xd50320bf: case 0xd50320ff:                   /* SEVL, XPACLRI */
        return true;
    }
    switch (insn & 0xfffff0ff) {
    case 0xd50330bf: case 0xd50330df:                   /* DMB, ISB */
    case 0xd50340df: case 0xd50340ff: case 0xd503409f:  /* MSR DAIFSet, DAIFClr, TCO */
        return true;
    }
    return false;
}

/* What an instruction means for its block. */
enum effect { PLAIN, BRANCH, INTERPRET };

static enum effect classify(uint32_t insn)
{
    switch (bits(insn, 28, 25)) {
    case 0xa: case 0xb:
        if ((insn & 0x7c000000) == 0x14000000 || (insn & 0xff000000) == 0x54000000 ||
            (insn & 0x7e000000) == 0x34000000 || (insn & 0x7e000000) == 0x36000000 ||
            ((insn & 0xfe000000) == 0xd6000000 && bits(insn, 24, 21) != 4 && bits(insn, 24, 21) != 5))
            return BRANCH;
        return harmless(insn) ? PLAIN : INTERPRET;
    case 0xc:
        /* A memory copy or set comes back to the same instruction after each page. */
        return (insn & 0x3b200c00) == 0x19000400 ? INTERPRET : PLAIN;
    case 0xe:
        return (insn & 0x3b200c00) == 0x19000400 ? INTERPRET : PLAIN;
    }
    return PLAIN;
}

static void branch(struct jit *j, uint32_t insn, uint32_t op)
{
    int target = (int)here(j), next = target + 4, cc;

    if ((insn & 0x7c000000) == 0x14000000) {            /* B, BL */
        target += (int)sext(bits(insn, 25, 0), 26) * 4;
        if (bit(insn, 31)) {
            int link = def(j, 30);

            rm(j, true, LOAD, link, RBX, CPU(fetch_va));
            rm(j, true, LEA, link, link, next);
        }
        flush(j, 0xffff, false);
        go_to(j, ALWAYS, target);
        return;
    }
    if ((insn & 0xff000000) == 0x54000000) {            /* B.cond */
        flush(j, 0xffff, false);
        cc = condition(j, bits(insn, 3, 0));
        target += (int)sext(bits(insn, 23, 5), 19) * 4;
    } else if ((insn & 0x7e000000) == 0x34000000) {     /* CBZ, CBNZ */
        int h = use(j, (int)bits(insn, 4, 0));

        flush(j, 0xffff, false);
        rr(j, bit(insn, 31), TEST, h, h);
        cc = bit(insn, 24) ? CC_NE : CC_E;
        target += (int)sext(bits(insn, 23, 5), 19) * 4;
    } else if ((insn & 0x7e000000) == 0x36000000) {     /* TBZ, TBNZ */
        unsigned n = bit(insn, 31) << 5 | bits(insn, 23, 19);
        int h = use(j, (int)bits(insn, 4, 0));

        flush(j, 0xffff, false);
        if (n < 31) {
            opcode(j, false, 0xf7, 0, 0, h, true);      /* TEST with a constant */
            byte(j, 0xc0 | (h & 7));
            word(j, 1u << n);
            cc = bit(insn, 24) ? CC_NE : CC_E;
        } else {
            opcode(j, true, OF | 0xba, 0, 0, h, true);  /* BT */
            byte(j, 0xc0 | 4 << 3 | (h & 7));
            byte(j, n);
            cc = bit(insn, 24) ? CC_B : CC_AE;
        }
        target += (int)sext(bits(insn, 18, 5), 14) * 4;
    } else if ((insn & 0xff9ffc1f) == 0xd61f0000 && bits(insn, 22, 21) != 3) {     /* BR, BLR, RET */
        unsigned kind = bits(insn, 22, 21), rn = bits(insn, 9, 5);
        int h = use(j, (int)rn);
        struct detour *d;

        flush(j, 0xffff, false);
        rr(j, true, MOV, h, RAX);
        rr(j, true, MOV, h, RCX);
        shift_imm(j, true, SAR, RCX, 55);               /* 0 or -1, unless there is a tag */
        alu_imm(j, true, ADD, RCX, 1);
        alu_imm(j, true, CMP, RCX, 1);
        d = new_detour(j, op);
        detour_if(j, d, CC_A);
        if (kind == 1) {
            rm(j, true, LOAD, RCX, RBX, CPU(fetch_va));
            rm(j, true, LEA, RCX, RCX, next);
            rm(j, true, MOV, RCX, RBX, reg_disp(30));
        }
        /* PSTATE.BTYPE, as in branch_register() */
        if (kind == 1 || (kind == 0 && (rn == 16 || rn == 17))) {
            mov_imm(j, RDX, kind == 1 ? 2 : 1);
        } else if (kind == 0) {
            rm(j, false, MOVZXB, RDX, RBX, CPU(fetch_flags) + 6);
            alu_imm(j, false, AND, RDX, 1);
            rx(j, false, LEA, RDX, RDX, RDX, 0, 1);
        }
        jump_to(j, kind == 2 ? j->lookup : j->lookup_indirect);
        /* Rarely: the handler sets the PC. */
        d->resume = j->p;
        memset(d->after, -1, sizeof(d->after));
        jump_to(j, j->miss);
        return;
    } else if ((insn & 0xfffffbff) == 0xd65f0bff) {     /* RETAA, RETAB */
        struct detour *d = return_address(j, op, true, bit(insn, 10));

        flush(j, 0xffff, false);
        rr(j, true, MOV, RAX, RCX);
        shift_imm(j, true, SAR, RCX, 55);
        alu_imm(j, true, ADD, RCX, 1);
        alu_imm(j, true, CMP, RCX, 1);
        detour_if(j, d, CC_A);
        jump_to(j, j->lookup);
        d->resume = j->p;                               /* the handler sets the PC */
        memset(d->after, -1, sizeof(d->after));
        jump_to(j, j->miss);
        return;
    } else {                                            /* other indirect branches */
        struct detour *d;

        flush(j, 0xffff, true);
        set_pc(j, (int)here(j), RAX);
        call_handler(j, op);
        d = new_detour(j, op);
        d->only_fail = true;
        detour_if(j, d, CC_NE);
        jump_to(j, j->miss);
        return;
    }
    if (cc == ALWAYS || cc == NEVER) {
        go_to(j, ALWAYS, cc == ALWAYS ? target : next);
        return;
    }
    go_to(j, cc, target);
    go_to(j, ALWAYS, next);
}

/* An early exit of the block, before it has done anything. */
static void emit_exit(struct jit *j, uint8_t *from, unsigned reason, unsigned n)
{
    land(j, from);
    mov_imm(j, RAX, reason);
    mov_imm(j, RCX, n);
    mov_imm(j, RDX, j->offset);
    jump_to(j, j->undo);
}

/* Go to stale if memory does not have the instructions any more. */
static unsigned compare_code(struct jit *j, const uint32_t *insns, unsigned n, uint8_t *stale[3])
{
    unsigned i = 0, jumps = 0;

    if (n >= 4) {
        for (; i + 4 <= n; i += 4) {
            memcpy(j->data, insns + i, 16);
            vex_rm(j, 2, 1, 0x6f, 0, 0, R13, -1, (int)(j->offset + 4 * i));     /* VMOVDQU */
            vex_abs(j, 1, 1, 0xef, i ? 0 : 1, 0, address(j->data));             /* VPXOR */
            if (i)
                vex_rr(j, false, 1, 1, 0xeb, 1, 1, 0);                          /* VPOR */
            j->data += 16;
        }
        vex_rr(j, false, 1, 2, 0x17, 1, 0, 1);                                  /* VPTEST */
        stale[jumps++] = jump(j, CC_NE);
    }
    if (i + 2 <= n) {
        uint64_t both;

        memcpy(&both, insns + i, 8);
        mov_imm(j, RAX, both);
        rm(j, true, CMP, RAX, R13, (int)(j->offset + 4 * i));
        stale[jumps++] = jump(j, CC_NE);
        i += 2;
    }
    if (i < n) {
        opcode(j, false, 0x81, 0, 0, R13, false);
        memory_operand(j, 7, R13, -1, 0, (int)(j->offset + 4 * i));
        word(j, insns[i]);
        stale[jumps++] = jump(j, CC_NE);
    }
    return jumps;
}

static uint32_t translate(struct jit *j, struct cpu *cpu, unsigned offset)
{
    uint32_t insns[MAX_INSNS];
    unsigned n = 0, count, stales;
    enum effect last = PLAIN;
    bool vectors = false;
    uint8_t *entry, *end, *stale[3], *lines, *budget, *no_vectors = NULL;

    j->cpu = cpu;
    j->page = cpu->fetch_code;
    j->offset = offset;
    j->index = 0;
    j->ndetours = j->nmissing = 0;
    j->dirty = j->pinned = 0;
    j->flags = NONE;
    j->sp_aligned = false;
    memset(j->guest, -1, sizeof(j->guest));
    memset(j->where, -1, sizeof(j->where));

    while (n < MAX_INSNS && offset + 4 * n < 4096 && last == PLAIN) {
        uint32_t insn = __atomic_load_n((const uint32_t *)(const void *)(cpu->fetch_host + offset + 4 * n),
                                        __ATOMIC_RELAXED);
        unsigned group = bits(insn, 28, 25);

        last = classify(insn);
        vectors |= group == 6 || group == 7 || group == 14 || group == 15;
        insns[n++] = insn;
    }
    count = last == INTERPRET ? n - 1 : n;              /* those that the block runs itself */

    j->p = (uint8_t *)(((uintptr_t)j->p + 15) & ~15ull);
    j->data = (uint8_t *)(((uintptr_t)j->data + 15) & ~15ull);
    entry = j->p;
    j->entry = address(entry);
    rm(j, false, LOAD, RAX, RBX, CPU(lines));
    rm(j, false, 0x3b, RAX, RBX, CPU(jit_lines));
    lines = jump(j, CC_NE);
    alu_mem_imm(j, false, SUB, RBX, CPU(jit_left), (int32_t)count);
    budget = jump(j, CC_S);
    stales = compare_code(j, insns, n, stale);
    if (vectors) {
        cmp_byte(j, CPU(jit_vectors), 0);
        no_vectors = jump(j, CC_E);
    }

    for (; j->index < n; j->index++) {
        uint32_t insn = insns[j->index];
        unsigned group = bits(insn, 28, 25);
        struct fast_op *op;
        bool done = false;

        j->pinned = 0;
        if (j->index == count) {
            flush(j, 0xffff, true);
            set_pc(j, (int)here(j), RAX);
            jump_to(j, j->leave_step);
            break;
        }
        if (insn == 0xd503201f || (insn & 0xffffff3f) == 0xd503241f || (insn & 0xffc00000) == 0xf9800000)
            continue;                                   /* NOP, BTI, PRFM */
        if ((insn & 0xfffff0ff) == 0xd50330df)
            continue;                                   /* ISB: each block looks for changes anyway */
        op = (struct fast_op *)(void *)j->data;
        fast_decode(op, insn);
        if (last == BRANCH && j->index == n - 1) {
            j->data += sizeof(*op);
            branch(j, insn, address(op));
            break;
        }
        switch (group) {
        case 8: case 9: done = dp_imm(j, insn, op); break;
        case 5: case 13: done = dp_reg(j, insn); break;
        case 4: case 6: case 12: case 14: done = load_store(j, insn, address(op)); break;
        case 7: case 15: done = vector(j, insn, address(op)); break;
        case 10: case 11: done = system_instruction(j, insn, address(op)); break;
        }
        if (!done)
            call_interpreter(j, insn, address(op));
        j->data += sizeof(*op);
    }
    if (last == PLAIN) {
        flush(j, 0xffff, true);
        go_to(j, ALWAYS, (int)(offset + 4 * n));
    }

    end = j->p;
    j->p = j->cold;
    for (unsigned i = 0; i < j->nmissing; i++)
        emit_missing(j, &j->missing[i]);
    for (unsigned i = 0; i < j->ndetours; i++)
        emit_detour(j, &j->detours[i], count);
    emit_exit(j, lines, JIT_AGAIN, 0);
    emit_exit(j, budget, JIT_BUDGET, count);
    if (no_vectors)
        emit_exit(j, no_vectors, JIT_STEP, count);
    for (unsigned i = 0; i < stales; i++)
        land(j, stale[i]);
    mov_imm(j, RCX, count);
    mov_imm(j, RSI, address(entry));
    set_pc(j, (int)offset, RAX);
    jump_to(j, j->stale);
    j->cold = j->p;
    j->p = end;
    __atomic_store_n(&j->page->block[offset / 4], address(entry), __ATOMIC_RELEASE);
    return address(entry);
}

/* ---- Finding blocks; called by translated code ---- */

static bool has_room(const struct jit *j)
{
    return j->p + BLOCK_ROOM <= j->base + CODE_SIZE && j->cold + BLOCK_ROOM <= j->base + CODE_SIZE + COLD_SIZE &&
           j->data + BLOCK_ROOM <= j->base + CODE_SIZE + COLD_SIZE + DATA_SIZE;
}

/* Throw everything away. Cores notice by the generation; this one is not running translations. */
static void make_room(struct jit *j)
{
    if (__atomic_exchange_n(&j->closing, true, __ATOMIC_SEQ_CST))
        return;                                         /* another one is doing it */
    /* They come out soon, as they only run a limited number of instructions at a time. */
    for (unsigned i = 0; i < j->ncpus; i++)
        while (__atomic_load_n(&j->cpus[i]->in_jit, __ATOMIC_SEQ_CST))
            sched_yield();
    pthread_mutex_lock(&j->lock);
    if (j->full) {
        j->p = j->start;
        j->cold = j->base + CODE_SIZE;
        j->data = j->cold + COLD_SIZE;
        j->npages = 0;
        memset(j->hash, 0, sizeof(j->hash));
        __atomic_store_n(&j->generation, j->generation + 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&j->full, false, __ATOMIC_SEQ_CST);
    }
    pthread_mutex_unlock(&j->lock);
    __atomic_store_n(&j->closing, false, __ATOMIC_SEQ_CST);
}

static struct jit_page *find_page(struct jit_page *const *bucket, const uint8_t *host)
{
    struct jit_page *p = __atomic_load_n(bucket, __ATOMIC_ACQUIRE);

    while (p && p->host != host)
        p = p->next;
    return p;
}

struct jit_page *jit_page(struct jit *j, const uint8_t *host)
{
    uintptr_t n = (uintptr_t)host >> 12;
    struct jit_page **bucket = &j->hash[(n ^ n >> 12) % HASH_SIZE], *p = find_page(bucket, host);

    if (p)
        return p;
    pthread_mutex_lock(&j->lock);
    p = find_page(bucket, host);
    if (!p && j->npages == MAX_PAGES) {
        __atomic_store_n(&j->full, true, __ATOMIC_SEQ_CST);
    } else if (!p) {
        p = &j->pages[j->npages++];
        memset(p->block, 0, sizeof(p->block));
        p->host = host;
        p->next = *bucket;
        __atomic_store_n(bucket, p, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&j->lock);
    return p;
}

/* The translation for the PC. If there cannot be one, the way out. */
static uint32_t find_block(struct cpu *cpu)
{
    struct jit *j = cpu->jit;
    unsigned offset = cpu->pc & 0xffc;
    uint32_t block;

    /* The interpreter takes the exceptions. */
    if ((cpu->pc & ~0xffcull) != cpu->fetch_va && !cpu_fetch_page(cpu))
        return address(j->leave_step);
    if (!cpu->fetch_code)
        return address(j->leave_step);
    if (cpu->btype) {
        uint32_t insn;

        memcpy(&insn, cpu->fetch_host + offset, 4);
        if (fetch_guarded(cpu) && !cpu_valid_landing(cpu, insn, cpu->btype))
            return address(j->leave_step);
        cpu->landing_btype = cpu->btype;
        cpu->landing_left = cpu->jit_left;
        cpu->btype = 0;
    }
    block = get_block(cpu->fetch_code, offset);
    if (block)
        return block;
    pthread_mutex_lock(&j->lock);
    block = get_block(cpu->fetch_code, offset);
    if (!block && has_room(j)) {
        block = translate(j, cpu, offset);
    } else if (!block) {
        __atomic_store_n(&j->full, true, __ATOMIC_SEQ_CST);
        block = address(j->leave_step);
    }
    pthread_mutex_unlock(&j->lock);
    return block;
}

/* The same for a jump in translated code, which will go there directly from now on. */
static uint32_t link_block(struct cpu *cpu, uint8_t *site)
{
    uint32_t block = find_block(cpu);

    if (block != address(cpu->jit->leave_step))
        __atomic_store_n((uint32_t *)(void *)site, block - address(site + 4), __ATOMIC_RELEASE);
    return block;
}

/* The code has changed. Jumps to the old translation have to end up at the new one. */
static uint32_t replace_block(struct cpu *cpu, uint8_t *old)
{
    struct jit *j = cpu->jit;
    uint32_t *block = &cpu->fetch_code->block[cpu->pc / 4 % 1024], expected = address(old), new;

    __atomic_compare_exchange_n(block, &expected, 0, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    new = find_block(cpu);
    if (new != address(j->leave_step) && new != address(old)) {
        uint64_t start;

        /* Its first instruction is longer than this jump, so nobody is in between. */
        memcpy(&start, old, 8);
        start = (start & ~0xffffffffffull) | (uint64_t)(new - address(old + 5)) << 8 | 0xe9;
        __atomic_store_n((uint64_t *)(void *)old, start, __ATOMIC_RELEASE);
    }
    return new;
}

/* ---- Setting up ---- */

/* Go to the address in RAX; after an indirect branch, with its BTYPE in EDX. */
static void emit_lookup(struct jit *j, bool indirect)
{
    uint8_t *same, *miss[8], *fine[4], *type3;
    unsigned nmiss = 0, nfine = 0;

    rm(j, true, MOV, RAX, RBX, CPU(pc));
    if (indirect)
        rm(j, false, MOV, RDX, RBX, CPU(btype));
    rr(j, true, MOV, RAX, RCX);
    alu_imm(j, true, AND, RCX, ~0xffc);                 /* a misaligned one will not match */
    rm(j, true, LOAD, RSI, RBX, CPU(fetch_code));
    rm(j, true, CMP, RCX, RBX, CPU(fetch_va));
    same = jump(j, CC_E);
    rr(j, false, MOV, RAX, RDX);
    shift_imm(j, false, SHR, RDX, 6);
    alu_imm(j, false, AND, RDX, (TLB_SIZE - 1) << 6);
    rx(j, true, CMP, RCX, R12, RDX, 0, TLB(tag_x));
    miss[nmiss++] = jump(j, CC_NE);
    rx(j, true, LOAD, RSI, R12, RDX, 0, TLB(code));
    rr(j, true, TEST, RSI, RSI);
    miss[nmiss++] = jump(j, CC_E);
    /* As cpu_fetch_page() does. */
    rm(j, true, MOV, RCX, RBX, CPU(fetch_va));
    rm(j, true, MOV, RSI, RBX, CPU(fetch_code));
    rx(j, true, LOAD, R13, R12, RDX, 0, TLB(host));
    rm(j, true, MOV, R13, RBX, CPU(fetch_host));
    rx(j, true, LOAD, RDX, R12, RDX, 0, TLB(page) + 8);
    rm(j, true, MOV, RDX, RBX, CPU(fetch_flags));
    land(j, same);
    alu_imm(j, false, AND, RAX, 0xffc);
    if (indirect) {
        rm(j, false, LOAD, RDX, RBX, CPU(btype));
        rm(j, false, MOVZXB, RCX, RBX, CPU(fetch_flags) + 6);
        alu_imm(j, false, AND, RCX, 1);
        fine[nfine++] = jump(j, CC_E);
        /* The most frequent of cpu_valid_landing(). */
        rx(j, false, LOAD, RCX, R13, RAX, 0, 0);
        alu_imm(j, false, CMP, RDX, 3);
        type3 = jump(j, CC_E);
        alu_imm(j, false, CMP, RCX, (int32_t)0xd503245f);
        fine[nfine++] = jump(j, CC_E);
        alu_imm(j, false, CMP, RCX, (int32_t)0xd503233f);
        fine[nfine++] = jump(j, CC_E);
        miss[nmiss++] = jump(j, ALWAYS);
        land(j, type3);
        alu_imm(j, false, CMP, RCX, (int32_t)0xd503249f);
        miss[nmiss++] = jump(j, CC_NE);
        while (nfine)
            land(j, fine[--nfine]);
    }
    rx(j, false, LOAD, RAX, RSI, RAX, 0, 0);
    rr(j, false, TEST, RAX, RAX);
    miss[nmiss++] = jump(j, CC_E);
    if (indirect) {
        rm(j, false, MOV, RDX, RBX, CPU(landing_btype));
        rm(j, false, LOAD, RDX, RBX, CPU(jit_left));
        rm(j, false, MOV, RDX, RBX, CPU(landing_left));
        mov_imm(j, RDX, 0);
        rm(j, false, MOV, RDX, RBX, CPU(btype));
    }
    byte(j, 0xff);
    byte(j, 0xe0);                                      /* JMP RAX */
    while (nmiss)
        land(j, miss[--nmiss]);
    jump_to(j, j->miss);
}

/*
 * What mem_checked() does, after find_memory() did not find a match: RAX has the address,
 * RCX the place in the TLB, RDX what was compared. If it may go ahead, set the zero flag, and
 * RCX as find_memory() does. An access of 32 bytes can touch three granules.
 */
static void emit_check_tags(struct jit *j, bool write, unsigned granules)
{
    static const int last[] = { 0, 15, 31 };
    uint8_t *fail[3], *out[3];

    rx(j, true, XOR | 2, RDX, R12, RCX, 0, write ? TLB(tag_w) : TLB(tag_r));
    shift_imm(j, true, SHL, RDX, 8);
    alu_imm(j, true, CMP, RDX, TLB_CHECKED << 8);
    out[0] = jump(j, CC_NE);
    rx(j, true, LOAD, RCX, R12, RCX, 0, TLB(host));
    rr(j, false, MOV, RAX, RDX);
    alu_imm(j, false, AND, RDX, 0xfff);
    rr(j, true, ADD, RDX, RCX);
    shift_imm(j, true, ROL, RAX, 8);
    for (unsigned i = 0; i <= granules; i++) {
        rm(j, true, LEA, RDX, RCX, i == 2 ? 16 : i ? last[granules] : 0);
        shift_imm(j, true, SHR, RDX, 4);
        rm(j, true, ADD | 2, RDX, RBX, CPU(tag_bias));
        rm(j, false, MOVZXB, RDX, RDX, 0);
        rr(j, false, XOR, RAX, RDX);
        alu_imm(j, false, AND, RDX, 15);
        fail[i] = jump(j, CC_NE);
    }
    shift_imm(j, true, ROR, RAX, 8);
    rr(j, true, SUB, RAX, RCX);
    rr(j, false, CMP, RAX, RAX);
    byte(j, 0xc3);
    for (unsigned i = 0; i <= granules; i++)
        land(j, fail[i]);
    shift_imm(j, true, ROR, RAX, 8);
    rr(j, true, MOV, RAX, RDX);
    shift_imm(j, true, SHR, RDX, 55);
    alu_imm(j, false, AND, RDX, 31);
    alu_imm(j, false, CMP, RDX, 31);
    out[1] = jump(j, CC_NE);
    rm(j, true, LOAD, RDX, RBX, CPU(tcr[1]));
    shift_imm(j, true, SHR, RDX, 58);
    alu_imm(j, false, AND, RDX, 1);
    alu_imm(j, false, CMP, RDX, 1);
    out[2] = jump(j, CC_NE);
    rr(j, true, SUB, RAX, RCX);
    rr(j, false, CMP, RAX, RAX);
    for (unsigned i = 0; i < 3; i++)
        land(j, out[i]);
    byte(j, 0xc3);
}

/* The parts that all blocks share. */
static void emit_shared(struct jit *j)
{
    static const int saved[] = { RBX, RBP, R12, R13, R14, R15 };
    uint8_t *miss;

    /* enter(cpu, tlb, block) */
    j->enter = j->p;
    for (int i = 0; i < 6; i++) {
        if (saved[i] >= 8)
            byte(j, 0x41);
        byte(j, 0x50 | (saved[i] & 7));
    }
    alu_imm(j, true, SUB, RSP, 8);
    rr(j, true, MOV, RDI, RBX);
    rr(j, true, MOV, RSI, R12);
    rm(j, true, LOAD, R13, RBX, CPU(fetch_host));
    byte(j, 0xff);
    byte(j, 0xe2);                                      /* JMP RDX */

    j->leave_step = j->p;
    mov_imm(j, RAX, JIT_STEP);
    j->leave = j->p;
    alu_imm(j, true, ADD, RSP, 8);
    for (int i = 5; i >= 0; i--) {
        if (saved[i] >= 8)
            byte(j, 0x41);
        byte(j, 0x58 | (saved[i] & 7));
    }
    byte(j, 0xc3);

    /* An instruction failed with EAX; ECX behind it did not run. */
    j->fault = j->p;
    rm(j, false, ADD, RCX, RBX, CPU(jit_left));
    jump_to(j, j->leave);

    /* The block at offset EDX did not start: leave with EAX. */
    j->undo = j->p;
    rm(j, false, ADD, RCX, RBX, CPU(jit_left));
    rm(j, true, ADD | 2, RDX, RBX, CPU(fetch_va));
    rm(j, true, MOV, RDX, RBX, CPU(pc));
    jump_to(j, j->leave);

    /* Go to the block for the PC, wherever it is. */
    j->miss = j->p;
    rr(j, true, MOV, RBX, RDI);
    call(j, (uintptr_t)find_block);
    miss = j->p;
    rr(j, false, MOV, RAX, RAX);                        /* clear the upper half */
    rm(j, true, LOAD, R13, RBX, CPU(fetch_host));
    byte(j, 0xff);
    byte(j, 0xe0);                                      /* JMP RAX */

    j->link = j->p;
    rr(j, true, MOV, RBX, RDI);
    call(j, (uintptr_t)link_block);
    jump_to(j, miss);

    j->stale = j->p;
    rm(j, false, ADD, RCX, RBX, CPU(jit_left));
    rr(j, true, MOV, RBX, RDI);
    call(j, (uintptr_t)replace_block);
    jump_to(j, miss);

    j->lookup = j->p;
    emit_lookup(j, false);
    j->lookup_indirect = j->p;
    emit_lookup(j, true);

    for (unsigned write = 0; write < 2; write++)
        for (unsigned granules = 0; granules < 3; granules++) {
            j->check_tags[write][granules] = j->p;
            emit_check_tags(j, write, granules);
        }
}

struct jit *jit_new(void)
{
    struct jit *j;

    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("bmi2") || !__builtin_cpu_supports("lzcnt"))
        return NULL;
    j = calloc(1, sizeof(*j));
    if (!j)
        return NULL;
    /* Low addresses, so that they fit into the constants of instructions. */
    j->base = mmap(NULL, CODE_SIZE + COLD_SIZE + DATA_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT | MAP_NORESERVE, -1, 0);
    j->pages = mmap(NULL, MAX_PAGES * sizeof(*j->pages), PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (j->base == MAP_FAILED || j->pages == MAP_FAILED) {
        jit_free(j);
        return NULL;
    }
    madvise(j->base, CODE_SIZE, MADV_HUGEPAGE);
    pthread_mutex_init(&j->lock, NULL);
    j->generation = 1;
    memcpy(j->base, constants, sizeof(constants));
    j->p = j->base + sizeof(constants);
    j->cold = j->base + CODE_SIZE;
    j->data = j->cold + COLD_SIZE;
    emit_shared(j);
    j->start = j->p = (uint8_t *)(((uintptr_t)j->p + 63) & ~63ull);
    return j;
}

void jit_free(struct jit *j)
{
    if (!j)
        return;
    if (j->base != MAP_FAILED)
        munmap(j->base, CODE_SIZE + COLD_SIZE + DATA_SIZE);
    if (j->pages != MAP_FAILED)
        munmap(j->pages, MAX_PAGES * sizeof(*j->pages));
    free(j);
}

void jit_add(struct jit *j, struct cpu *cpu)
{
    j->cpus[j->ncpus++] = cpu;
    cpu->jit = j;
    cpu->fetch_va = TLB_INVALID;            /* there is no fetch_code yet */
}

unsigned jit_run(struct cpu *cpu)
{
    struct jit *j = cpu->jit;
    unsigned (*enter)(struct cpu *, struct tlb_entry *, uintptr_t);
    unsigned reason = JIT_STEP, leaf = 0, leaf2 = 0;
    uint32_t block;

    /* Either this sees that it has to keep out, or make_room() sees that it is in. */
    for (;;) {
        __atomic_store_n(&cpu->in_jit, true, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&j->closing, __ATOMIC_SEQ_CST) && !__atomic_load_n(&j->full, __ATOMIC_SEQ_CST))
            break;
        __atomic_store_n(&cpu->in_jit, false, __ATOMIC_SEQ_CST);
        make_room(j);
        sched_yield();
    }
    if (cpu->jit_generation != j->generation) {
        for (unsigned i = 0; i < NUM_IDX; i++)
            for (unsigned k = 0; k < TLB_SIZE; k++)
                cpu->tlb[i][k].code = NULL;
        cpu->fetch_va = TLB_INVALID;
        cpu->jit_generation = j->generation;
        __asm__ volatile("cpuid" : "+a"(leaf), "+c"(leaf2) : : "ebx", "edx", "memory");    /* forget fetched code */
    }
    memcpy(&enter, &j->enter, sizeof(enter));
    cpu->jit_fp = cpu->fp.rm == RM_NEAREST && !cpu->fp.fz && (cpu->fp.flags & FPSR_IXC);
    cpu->jit_vectors = vectors_ready(cpu) && !(cpu->sctlr[cpu->el ? cpu->el : 1] >> 1 & 1);
    block = find_block(cpu);
    if (block != address(j->leave_step))
        reason = enter(cpu, cpu->tlb[cpu->idx], block);
    /* Translated code does not keep this up to date. */
    if (cpu->fetch_va != TLB_INVALID)
        cpu->fetch_ops = fast_page(cpu->fetch_host);
    __atomic_store_n(&cpu->in_jit, false, __ATOMIC_RELEASE);
    return reason;
}

#endif
