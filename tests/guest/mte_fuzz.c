/*
 * Memory tagging under every kind of control: synchronous, asynchronous and
 * asymmetric checks, privileged and unprivileged accesses, TBI, TCMA, TCO, and
 * pages that are untagged, read-only or missing. Prints what each access did.
 *
 * Left out because QEMU does something else: CAS (a failed check is reported as
 * a write), DC ZVA (is a read), LDAPUR and STLUR (not checked), atomics
 * on read-only pages (checked before the permissions), DC CVAC (does nothing).
 */
#include "guest.h"

__asm__(".arch armv8.5-a+memtag+lse");

#define PAGES 8
#define UPPER 0xffffff8000000000ull

static uint64_t level1[512] __attribute__((aligned(4096)));
static uint64_t level2[512] __attribute__((aligned(4096)));
static uint64_t level3[512] __attribute__((aligned(4096)));
static uint8_t data[PAGES * 4096] __attribute__((aligned(4096)));
#define WINDOW 0x7e000000ull            /* where data is mapped */

volatile uint64_t caught_esr, caught_far;

void irq_handler(bool fiq) { (void)fiq; }

__asm__(
    "    .balign 2048\n"
    "test_vectors:\n"
    "    .org test_vectors + 0x200\n"
    "    stp x0, x1, [sp, #-16]!\n"
    "    mrs x0, esr_el1\n"
    "    ldr x1, =caught_esr\n"
    "    mov w0, w0\n"                  /* QEMU sign-extends it */
    "    str x0, [x1]\n"
    "    mrs x0, far_el1\n"
    "    ldr x1, =caught_far\n"
    "    str x0, [x1]\n"
    "    mrs x0, elr_el1\n"
    "    add x0, x0, #4\n"
    "    msr elr_el1, x0\n"
    "    ldp x0, x1, [sp], #16\n"
    "    eret\n"
    "    .org test_vectors + 0x800\n"
    "    .ltorg\n");
extern char test_vectors[];

static void show(uint64_t v)
{
    putch(' ');
    print_hex(v);
}

static void map(void)
{
    /* Pages for user and kernel. Attribute 1 is Normal and tagged, 2 is Normal. */
    enum { TAGGED = 0x747, PLAIN = 0x74b, READ_ONLY = 0x7c7 };
    static const uint16_t kinds[PAGES] = {
        TAGGED, TAGGED, PLAIN, TAGGED, TAGGED, READ_ONLY, 0, 0,
    };

    write_sysreg(mair_el1, 0xfff000);
    write_sysreg(ttbr0_el1, (uintptr_t)level1);
    write_sysreg(ttbr1_el1, (uintptr_t)level1);
    level1[0] = 0x0060000000000401;                     /* devices */
    level1[1] = (uintptr_t)level2 | 3;
    for (unsigned i = 0; i < 512; i++)
        level2[i] = (0x40000000 + ((uint64_t)i << 21)) | 0x709;
    level2[(WINDOW - 0x40000000) >> 21] = (uintptr_t)level3 | 3;
    for (unsigned i = 0; i < PAGES; i++)
        if (kinds[i])
            level3[i] = (uintptr_t)(data + 4096 * i) | kinds[i];
}

static void controls(void)
{
    uint64_t sctlr = 0x30d00800ull | 1 | 1 << 2 | 1 << 12, tcr = 0x2b5193519ull;

    for (unsigned bit = 38; bit < 42; bit++)
        sctlr |= (uint64_t)rnd(2) << bit;               /* TCF0, TCF */
    sctlr |= (uint64_t)(rnd(8) != 0) << 42 | (uint64_t)(rnd(8) != 0) << 43;     /* ATA0, ATA */
    tcr |= (uint64_t)rnd(2) << 57 | (uint64_t)rnd(2) << 58;                     /* TCMA */
    tcr &= ~(3ull << 37);
    tcr |= (uint64_t)(rnd(8) != 0) << 37 | (uint64_t)(rnd(8) != 0) << 38;       /* TBI */
    write_sysreg(tcr_el1, tcr);
    write_sysreg(sctlr_el1, sctlr);
    write_sysreg(gcr_el1, rnd(3) ? rnd(0x10000) & rnd(0x10000) : rnd(2) * 0xffff);
    write_sysreg(rgsr_el1, (uint64_t)(1 + rnd(0xffff)) << 8 | rnd(16));
    write_sysreg(tco, (uint64_t)(rnd(8) == 0) << 25);
    __asm__ volatile("dsb sy; tlbi vmalle1; dsb sy; isb");
    print("--");
    show(sctlr);
    show(tcr);
    show(read_sysreg(tco));
}

#define LOAD(insn)  __asm__ volatile(insn : "+r"(a), "+r"(b), "+r"(p) : : "memory", "v0", "v1")

static void access(unsigned op, uint64_t p, uint64_t a, uint64_t b)
{
    switch (op) {
    case 0: LOAD("ldrb %w0, [%2]"); break;
    case 1: LOAD("ldrh %w0, [%2]"); break;
    case 2: LOAD("ldr %w0, [%2]"); break;
    case 3: LOAD("ldr %0, [%2]"); break;
    case 4: LOAD("ldp %0, %1, [%2]"); break;
    case 5: LOAD("strb %w0, [%2]"); break;
    case 6: LOAD("strh %w0, [%2]"); break;
    case 7: LOAD("str %w0, [%2]"); break;
    case 8: LOAD("str %0, [%2]"); break;
    case 9: LOAD("stp %0, %1, [%2]"); break;
    case 10: LOAD("ldtr %0, [%2]"); break;
    case 11: LOAD("sttr %0, [%2]"); break;
    case 12: LOAD("ldtrb %w0, [%2]"); break;
    case 13: LOAD("sttrb %w0, [%2]"); break;
    case 14: LOAD("ldr q0, [%2]; umov %0, v0.d[0]"); break;
    case 15: LOAD("dup v0.2d, %0; str q0, [%2]"); break;
    case 16: p &= ~7ull; LOAD("ldadd %0, %1, [%2]"); break;
    case 17: p &= ~3ull; LOAD("swpal %w0, %w1, [%2]"); break;
    case 18: p &= ~7ull; LOAD("ldxr %0, [%2]"); break;
    case 19: p &= ~7ull; LOAD("ldar %0, [%2]"); break;
    case 20: p &= ~7ull; LOAD("stlr %0, [%2]"); break;
    case 21: LOAD("ldg %0, [%2]"); break;
    case 22: LOAD("stg %0, [%2]"); break;
    case 23: LOAD("stzg %0, [%2]"); break;
    case 24: p &= ~15ull; LOAD("st2g %0, [%2]"); break;
    case 25: p &= ~15ull; LOAD("stz2g %0, [%2]"); break;
    case 26: p &= ~15ull; LOAD("stgp %0, %1, [%2]"); break;
    case 27: LOAD("irg %0, %2, %1"); break;
    case 28: LOAD("addg %0, %2, #48, #5"); break;
    case 29: LOAD("subg %0, %2, #1008, #15"); break;
    case 30: LOAD("gmi %0, %2, %1"); break;
    case 31: LOAD("prfm pldl1keep, [%2]"); break;
    }
    show(a);
    show(b);
}

/* Operations whose block size is up to the core, over 512 bytes. */
static void blocks(unsigned op, uint64_t p, uint64_t v)
{
    unsigned zva = 4u << (read_sysreg(dczid_el0) & 15);
    unsigned gm = 4u << (read_sysreg(gmid_el1) & 15);
    uint64_t sum = 0;

    p &= ~511ull;
    if (op == 0 && (read_sysreg(sctlr_el1) >> 40 & 3) == 3)
        op = 1;
    for (unsigned i = 0; i < 512 && !caught_esr; i += op < 4 ? zva : gm) {
        uint64_t q = p + i, r = 0;

        switch (op) {
        case 0: __asm__ volatile("dc zva, %0" : : "r"(q) : "memory"); break;
        case 1: __asm__ volatile("dc gva, %0" : : "r"(q) : "memory"); break;
        case 2: __asm__ volatile("dc gzva, %0" : : "r"(q) : "memory"); break;
        case 3: __asm__ volatile("stzgm %0, [%1]" : : "r"(v), "r"(q) : "memory"); break;
        case 4: __asm__ volatile("stgm %0, [%1]" : : "r"(v), "r"(q) : "memory"); break;
        case 5: __asm__ volatile("ldgm %0, [%1]" : "+r"(r) : "r"(q) : "memory"); break;
        }
        sum ^= i < 256 ? r : r << 1 | r >> 63;
    }
    show(sum);
}

static uint32_t checksum(void)
{
    uint32_t sum = 0;

    for (unsigned i = 0; i < sizeof(data); i += 8)
        sum = sum * 31 + (uint32_t)(*(uint64_t *)(data + i) * 0x9e3779b97f4a7c15ull >> 32);
    return sum;
}

/* All tags, read without checks or faults. */
static uint32_t tag_checksum(void)
{
    uint64_t sctlr = read_sysreg(sctlr_el1);
    uint32_t sum = 0;

    write_sysreg(sctlr_el1, sctlr | 1ull << 43);
    for (unsigned i = 0; i < 6 * 4096; i += 16) {
        uint64_t p = WINDOW + i;

        __asm__ volatile("ldg %0, [%0]" : "+r"(p));
        sum = sum * 31 + (uint32_t)(p >> 56);
    }
    write_sysreg(sctlr_el1, sctlr);
    return sum;
}

int main(void)
{
    static const uint8_t pages[] = { 0, 0, 0, 1, 1, 2, 3, 4, 5, 6 };

    write_sysreg(vbar_el1, (uintptr_t)test_vectors);
    map();
    random_state *= 2 * SEED + 1;
    for (unsigned round = 0; round < 150; round++) {
        controls();
        putch('\n');
        for (unsigned n = 0; n < 60; n++) {
            unsigned op = rnd(38), page = pages[rnd(10)];
            /* Few places and tags, so that they often match. */
            uint64_t p = WINDOW + page * 4096 + (rnd(3) ? rnd(64) : 4096 - rnd(32));
            uint64_t a = (uint64_t)rnd(4) << 56 | rnd(1u << 31), b = rnd(1u << 31);

            if (rnd(3) == 0)
                p |= UPPER;
            p ^= (uint64_t)(rnd(3) ? rnd(4) : rnd(256)) << 56;
            if ((op == 21 || op == 22 || op == 23) && rnd(8))
                p &= ~15ull;
            if ((op == 16 || op == 17) && (p >> 12 & 15) == 5)
                op -= 13;
            if (op == 9 && (p & 4095) > 4080)
                op = 8;                     /* STP may do one half and then fault */
            caught_esr = caught_far = 0;
            write_sysreg(tfsr_el1, 0);
            write_sysreg(tfsre0_el1, 0);
            show(op);
            show(p);
            putch(':');
            if (op < 32)
                access(op, p, a, b);
            else
                blocks(op - 32, p, (uint64_t)a << 32 | b);
            show(op == 32 ? caught_esr & ~64 : caught_esr);
            show(caught_far);
            show(read_sysreg(tfsr_el1));
            show(read_sysreg(tfsre0_el1));
            show(read_sysreg(rgsr_el1));
#ifdef TRACE                                /* to find which operation went wrong */
            show(checksum());
            show(tag_checksum());
#endif
            putch('\n');
        }
        show(checksum());
        show(tag_checksum());
        putch('\n');
    }
    return 0;
}
