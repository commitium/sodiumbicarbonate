/*
 * SVE loads and stores around the edges of pages that are read-only, missing or
 * Device memory: which fault is reported, what a first-fault or non-fault load
 * leaves in FFR, and what the registers and memory hold afterwards.
 *
 * Left out because QEMU does something else: non-fault loads whose first active
 * element is in the upper half of the vector (it returns only zeros), and unaligned
 * accesses to Device memory (it allows them). Loads that suppress faults
 * read Device memory there; known.S has these.
 */
#include "guest.h"

__asm__(".arch armv8.5-a+sve2");

#define PAGES 8
#ifdef TRACE
#define TRACE_MEMORY 1
#else
#define TRACE_MEMORY 16
#endif
#define WINDOW 0x7e000000ull            /* where data is mapped */

static uint64_t level1[512] __attribute__((aligned(4096)));
static uint64_t level2[512] __attribute__((aligned(4096)));
static uint64_t level3[512] __attribute__((aligned(4096)));
static uint8_t data[PAGES * 4096] __attribute__((aligned(4096)));
static uint8_t before[PAGES * 4096] __attribute__((aligned(8)));

static struct {
    uint64_t z[6][2];                   /* 0-3 data, 4 and 5 addresses */
    uint16_t p[2], ffr;
} state __attribute__((aligned(16)));

volatile uint64_t caught_esr, caught_far;

void irq_handler(bool fiq) { (void)fiq; }

__asm__(
    "    .balign 2048\n"
    "test_vectors:\n"
    "    .org test_vectors + 0x200\n"
    "    stp x0, x1, [sp, #-16]!\n"
    "    mrs x0, esr_el1\n"
    "    ldr x1, =caught_esr\n"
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

static void copy_data(void *to, const void *from)
{
    for (unsigned i = 0; i < sizeof(data) / 8; i++)
        ((uint64_t *)to)[i] = ((const uint64_t *)from)[i];
}

static void map(void)
{
    enum { NORMAL = 0x747, DEVICE = 0x643, READ_ONLY = 0x7c7 };
    static const uint16_t kinds[PAGES] = {
        NORMAL, NORMAL, 0, NORMAL, READ_ONLY, NORMAL, DEVICE, 0,
    };

    write_sysreg(mair_el1, 0xff00);
    write_sysreg(ttbr0_el1, (uintptr_t)level1);
    level1[0] = 0x0060000000000401;                     /* devices */
    level1[1] = (uintptr_t)level2 | 3;
    for (unsigned i = 0; i < 512; i++)
        level2[i] = (0x40000000 + ((uint64_t)i << 21)) | 0x705;
    level2[(WINDOW - 0x40000000) >> 21] = (uintptr_t)level3 | 3;
    for (unsigned i = 0; i < PAGES; i++)
        if (kinds[i])
            level3[i] = (uintptr_t)(data + 4096 * i) | kinds[i];
    write_sysreg(tcr_el1, 0x100803519ull);
    __asm__ volatile("dsb sy; tlbi vmalle1; dsb sy; isb");
    write_sysreg(sctlr_el1, 0x30d00800ull | 1 | 1 << 2 | 1 << 12);
}

/* The instructions; x0 is the base, x1 an offset, z4 and z5 hold addresses. */
#define CONTIGUOUS(X)                                                                   \
    X("ld1b {z0.b}, p0/z, [x0, x1]") X("ld1h {z0.d}, p0/z, [x0, x1, lsl #1]")           \
    X("ld1w {z0.s}, p0/z, [x0, #1, mul vl]") X("ld1d {z0.d}, p0/z, [x0]")               \
    X("ld1rd {z0.d}, p0/z, [x0, #8]") X("ld1rqb {z0.b}, p0/z, [x0, #16]")               \
    X("ld2b {z0.b, z1.b}, p0/z, [x0]") X("ld2d {z0.d, z1.d}, p0/z, [x0]")               \
    X("ld3h {z0.h - z2.h}, p0/z, [x0]") X("ld4w {z0.s - z3.s}, p0/z, [x0]")             \
    X("ldnt1b {z0.b}, p0/z, [x0]") X("ldr z0, [x0, #1, mul vl]") X("ldr p1, [x0]")      \
    X("st1b {z0.b}, p0, [x0, x1]") X("st1b {z0.d}, p0, [x0]") X("st1w {z0.s}, p0, [x0]") \
    X("st1d {z0.d}, p0, [x0, #-1, mul vl]") X("st2h {z0.h, z1.h}, p0, [x0]")            \
    X("st3b {z0.b - z2.b}, p0, [x0]") X("st4d {z0.d - z3.d}, p0, [x0]")                 \
    X("stnt1w {z0.s}, p0, [x0]") X("str z0, [x0]") X("str p1, [x0]")
#define SUPPRESSED(X)                                                                   \
    X("ldff1b {z0.b}, p0/z, [x0, x1]") X("ldff1h {z0.s}, p0/z, [x0, x1, lsl #1]")       \
    X("ldff1sw {z0.d}, p0/z, [x0, x1, lsl #2]") X("ldff1d {z0.d}, p0/z, [x0]")          \
    X("ldnf1b {z0.b}, p0/z, [x0]") X("ldnf1sh {z0.s}, p0/z, [x0]")                      \
    X("ldnf1w {z0.s}, p0/z, [x0]") X("ldnf1d {z0.d}, p0/z, [x0, #1, mul vl]")
#define VECTORS(X)                                                                      \
    X("ld1b {z0.d}, p0/z, [z4.d]") X("ld1w {z0.s}, p0/z, [z5.s, #4]")                   \
    X("ld1d {z0.d}, p0/z, [z4.d, #8]") X("ldnt1h {z0.d}, p0/z, [z4.d, x1]")             \
    X("ldff1b {z0.d}, p0/z, [z4.d]") X("ldff1w {z0.s}, p0/z, [z5.s, #4]")               \
    X("ldff1d {z0.d}, p0/z, [z4.d]") X("ldff1sh {z0.d}, p0/z, [x1, z4.d]")              \
    X("ldff1b {z0.s}, p0/z, [x1, z5.s, uxtw]")                                          \
    X("st1b {z0.d}, p0, [z4.d]") X("st1w {z0.s}, p0, [z5.s, #4]")                       \
    X("st1d {z0.d}, p0, [z4.d, #8]") X("st1h {z0.s}, p0, [x1, z5.s, uxtw]")             \
    X("stnt1d {z0.d}, p0, [z4.d, x1]")

#define RUN(insn)                                                                       \
    if (!op--)                                                                          \
        __asm__ volatile(                                                               \
            "ldr p1, [%2, #2, mul vl]; wrffr p1.b\n"                                    \
            "ldr p0, [%2]; ldr p1, [%2, #1, mul vl]\n"                                  \
            "mov x0, %0; mov x1, %1\n"                                                  \
            "ldp q0, q1, [%3]; ldp q2, q3, [%3, #32]; ldp q4, q5, [%3, #64]\n"          \
            insn "\n"                                                                   \
            "stp q0, q1, [%3]; stp q2, q3, [%3, #32]\n"                                 \
            "str p1, [%2, #1, mul vl]; rdffr p1.b; str p1, [%2, #2, mul vl]\n"          \
            : : "r"(base), "r"(offset), "r"(state.p), "r"(state.z)                      \
            : "x0", "x1", "memory", "v0", "v1", "v2", "v3", "v4", "v5");
#define COUNT(insn) + 1
enum { SUPPRESSED_OPS = 0 SUPPRESSED(COUNT), VECTOR_OPS = 0 VECTORS(COUNT),
       OPS = SUPPRESSED_OPS + VECTOR_OPS CONTIGUOUS(COUNT) };

static void run(unsigned op, uint64_t base, uint64_t offset)
{
    SUPPRESSED(RUN)
    VECTORS(RUN)
    CONTIGUOUS(RUN)
}

/* Mostly close to the edge of a page; the last two are DEVICE and missing. */
static uint64_t address(bool device)
{
    uint64_t a = WINDOW + 4096 * rnd(device ? PAGES : PAGES - 2);

    a += rnd(4) ? rnd(128) - 64ull : rnd(4096);
    if (!device && a >= WINDOW + 6 * 4096 - 160)        /* an offset is added later */
        a -= 2048;
    if (rnd(3))
        a &= ~7ull;
    if (a >= WINDOW + 5 * 4096)
        a &= ~15ull;
    return a;
}

int main(void)
{
    map();
    write_sysreg(cpacr_el1, 3 << 20 | 3 << 16);
    write_sysreg(s3_0_c1_c2_0, 0);
    write_sysreg(vbar_el1, (uintptr_t)test_vectors);
    random_state += SEED;
    for (unsigned i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)rnd(256);
    for (unsigned i = 0; i < 6000; i++) {
        unsigned op = rnd(OPS);
        bool device = op >= SUPPRESSED_OPS + VECTOR_OPS;
        uint64_t base = address(device), offset = rnd(64), sum = 0;

        for (unsigned k = 0; k < 8; k++)
            state.z[k / 2][k & 1] = (uint64_t)rnd(1u << 31) << 33 | rnd(1u << 31);
        state.z[4][0] = address(device);
        state.z[4][1] = rnd(2) ? state.z[4][0] + rnd(32) : address(device);
        state.z[5][0] = address(device) | address(device) << 32;
        state.z[5][1] = address(device) | address(device) << 32;
        state.p[0] = (uint16_t)(rnd(3) ? 0xffff : rnd(0x10000));
        state.p[1] = (uint16_t)rnd(0x10000);
        state.ffr = (uint16_t)(rnd(4) ? 0xffff : 0xffff >> rnd(17));
        if (op < SUPPRESSED_OPS) {
            /*
             * QEMU stops these at the end of a page, so use one before a missing page. It
             * reports a fault if the first element of LDNF crosses into that.
             */
            base = WINDOW + 4096 * 2 - 64 + rnd(80);
            if (op >= 4)
                base &= ~7ull;
            state.p[0] |= 1;
        }
        caught_esr = caught_far = 0;
        copy_data(before, data);
        run(op, base, offset);
        if (caught_esr)                 /* how much of a store was done is not defined */
            copy_data(data, before);
        print_hex(op);
        show(base);
        show(caught_esr);
        show(caught_far);
        for (unsigned k = 0; k < 8; k++)
            sum = (sum ^ state.z[k / 2][k & 1]) * 0x100000001b3ull;
        show(sum);
        show(state.p[1]);
        show(state.ffr);
#ifdef TRACE                            /* to find what went wrong */
        for (unsigned k = 0; k < 12; k++)
            show(state.z[k / 2][k & 1]);
        show(state.p[0]);
        show(offset);
#endif
        if (i % TRACE_MEMORY == TRACE_MEMORY - 1) {
            for (unsigned k = 0; k < sizeof(data); k += 8)
                sum = (sum ^ *(uint64_t *)(data + k)) * 0x100000001b3ull;
            show(sum);
        }
        putch('\n');
    }
    return 0;
}
