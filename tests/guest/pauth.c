/*
 * Pointer authentication where it succeeds, under many TCR_EL1 settings, and
 * the landing rules of BTI. The MMU stays off except for the BTI part.
 */
#include "guest.h"

__asm__(".arch armv8.5-a+pauth");

static uint64_t rnd64(void)
{
    uint64_t hi = rnd(1u << 31), mid = rnd(1u << 31);

    return hi << 40 ^ mid << 16 ^ rnd(1u << 31);
}

static volatile uint64_t caught_esr;

void irq_handler(bool fiq) { (void)fiq; }

/* Exceptions skip the instruction, or return to x30 after a bad landing. */
__asm__(
    "    .balign 2048\n"
    "test_vectors:\n"
    "    .org test_vectors + 0x200\n"
    "    stp x0, x1, [sp, #-16]!\n"
    "    mrs x0, esr_el1\n"
    "    ldr x1, =caught_esr\n"
    "    str x0, [x1]\n"
    "    lsr x0, x0, #26\n"
    "    cmp x0, #0x0d\n"
    "    b.eq 1f\n"
    "    cmp x0, #0x3c\n"
    "    b.eq 1f\n"
    "    cmp x0, #0x15\n"
    "    b.eq 1f\n"
    "    mrs x0, elr_el1\n"
    "    add x0, x0, #4\n"
    "    b 2f\n"
    "1:  mov x0, x30\n"
    "2:  msr elr_el1, x0\n"
    "    mrs x0, spsr_el1\n"
    "    ldr x1, =caught_spsr\n"
    "    str x0, [x1]\n"
    "    bic x0, x0, #0xc00\n"
    "    msr spsr_el1, x0\n"
    "    ldp x0, x1, [sp], #16\n"
    "    eret\n"
    "    .org test_vectors + 0x800\n"
    "    .ltorg\n");
extern char test_vectors[];
volatile uint64_t caught_spsr;

static void show(uint64_t v)
{
    putch(' ');
    print_hex(v);
}

#define PAIR(sign, auth)                                                        \
    do {                                                                        \
        uint64_t s = p, a;                                                      \
        __asm__ volatile(sign " %0, %1" : "+r"(s) : "r"(m));                    \
        a = s;                                                                  \
        caught_esr = 0;                                                         \
        __asm__ volatile(auth " %0, %1" : "+r"(a) : "r"(m) : "memory");         \
        show(s); show(a); show(caught_esr);                                     \
        a = s ^ 1ull << rnd(64);                                                \
        caught_esr = 0;                                                         \
        __asm__ volatile(auth " %0, %1" : "+r"(a) : "r"(m) : "memory");         \
        show(a); show(caught_esr);                                              \
    } while (0)

static void sign_and_check(void)
{
    static const uint8_t tsz[] = { 16, 25, 32, 39, 28 };

    write_sysreg(s3_0_c2_c1_0, 0x1122334455667788);
    write_sysreg(s3_0_c2_c1_1, 0x99aabbccddeeff00);
    write_sysreg(s3_0_c2_c1_2, 0xdeadbeefcafef00d);
    write_sysreg(s3_0_c2_c1_3, 0x0123456789abcdef);
    write_sysreg(s3_0_c2_c2_0, 0xfedcba9876543210);
    write_sysreg(s3_0_c2_c2_1, 0xffffffffffffffff);
    write_sysreg(s3_0_c2_c2_2, 0x8000000000000001);
    write_sysreg(s3_0_c2_c2_3, 0x5555aaaa5555aaaa);
    for (unsigned n = 0; n < 200; n++) {
        uint64_t tcr = tsz[rnd(5)] | (uint64_t)tsz[rnd(5)] << 16 | 2ull << 30;
        uint64_t p = rnd64(), m = rnd64(), low = p & ((1ull << (64 - (tcr & 63))) - 1), x;

        tcr |= (uint64_t)rnd(4) << 37 | (uint64_t)rnd(4) << 51;     /* TBI, TBID */
        write_sysreg(tcr_el1, tcr);
        switch (rnd(4)) {
        case 0: p = low; break;                                     /* a valid pointer */
        case 1: p = low | ~0ull << (64 - (tcr & 63)); break;
        case 2: p = low | (uint64_t)rnd(256) << 56; break;          /* with a tag */
        }
        show(tcr); show(p); show(m);
        PAIR("pacia", "autia");
        PAIR("pacib", "autib");
        PAIR("pacda", "autda");
        PAIR("pacdb", "autdb");
        x = p; __asm__ volatile("xpaci %0" : "+r"(x)); show(x);
        x = p; __asm__ volatile("xpacd %0" : "+r"(x)); show(x);
        putch('\n');
    }
}

/* ---- BTI ---- */

static uint64_t level1[512] __attribute__((aligned(4096)));
static uint64_t level2[512] __attribute__((aligned(4096)));

/* Landing instructions, each followed by a return. */
__asm__(
    "    .balign 4096\n"
    "landings:\n"
    "    nop; ret\n"
    "    hint #32; ret\n"           /* BTI */
    "    hint #34; ret\n"           /* BTI c */
    "    hint #36; ret\n"           /* BTI j */
    "    hint #38; ret\n"           /* BTI jc */
    "    paciasp; retaa\n"
    "    pacibsp; retab\n"
    "    brk #5; ret\n"
    "    paciaz; autiaz\n"        /* and on into the next */
    "    svc #0; ret\n"
    "    .balign 4096\n");
extern char landings[];

/* Branch to x0 through a given instruction. Lives in a guarded page or not. */
#define JUMPER(name, insns)                                     \
    __asm__(name ":\n    hint #38\n    stp x29, x30, [sp, #-16]!\n" \
            "    adr x30, 1f\n    mov x16, x0\n    mov x9, x0\n    mov x10, #0\n    pacia x9, x10\n" \
            insns "\n1:  hint #38\n    ldp x29, x30, [sp], #16\n    ret\n")
JUMPER("jump_br", "br x0");
JUMPER("jump_br16", "br x16");
JUMPER("jump_blr", "blr x0");
JUMPER("jump_ret", "ret x0");
JUMPER("jump_braaz", "braaz x9");
JUMPER("jump_blraa", "blraa x9, x10");
void jump_br(char *), jump_br16(char *), jump_blr(char *), jump_ret(char *);
void jump_braaz(char *), jump_blraa(char *);

static void bti(void)
{
    static void (*const jumps[])(char *) = {
        jump_br, jump_br16, jump_blr, jump_ret, jump_braaz, jump_blraa,
    };
    uint64_t base = (uintptr_t)landings & ~0x1fffffull;

    write_sysreg(mair_el1, 0xff00);
    write_sysreg(tcr_el1, 0x200003519);
    write_sysreg(ttbr0_el1, (uintptr_t)level1);
    level1[0] = 0x0060000000000401;                         /* devices */
    level1[1] = (uintptr_t)level2 | 3;
    for (unsigned guarded = 0; guarded < 2; guarded++) {
        for (unsigned i = 0; i < 512; i++)
            level2[i] = (0x40000000 + ((uint64_t)i << 21)) | 0x705;
        level2[(base - 0x40000000) >> 21] |= (uint64_t)guarded << 50;
        __asm__ volatile("dsb sy; tlbi vmalle1; dsb sy; isb");
        for (unsigned strict = 0; strict < 2; strict++) {
            uint64_t sctlr = read_sysreg(sctlr_el1) & ~(3ull << 35);

            write_sysreg(sctlr_el1, sctlr | 1 | 1 << 2 | 1 << 12 | (uint64_t)strict << 36);
            for (unsigned j = 0; j < 6; j++) {
                print(guarded ? "guarded" : "plain");
                show(strict);
                show(j);
                for (unsigned i = 0; i < 10; i++) {
                    caught_esr = caught_spsr = 0;
                    jumps[j](landings + 8 * i);
                    show(caught_esr);
                    show(caught_spsr & 0xc00);
                }
                putch('\n');
            }
        }
    }
}

int main(void)
{
    write_sysreg(vbar_el1, (uintptr_t)test_vectors);
    write_sysreg(sctlr_el1, 0x30d00800ull | 1u << 31 | 1 << 30 | 1 << 27 | 1 << 13);
    sign_and_check();
    bti();
    print("done\n");
    return 0;
}
