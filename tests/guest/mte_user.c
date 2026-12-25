/*
 * A Linux program that uses memory tagging the way an allocator does: tagged
 * memory survives fork and copy-on-write, a stale pointer gets SIGSEGV at once
 * or later as asked for, and system calls refuse one.
 */
#include <stddef.h>
#include <stdint.h>

__asm__(".arch armv8.5-a+memtag+sve");
__asm__(".global _start\n_start: mov x0, sp\n    bl main\n    mov x8, #94\n    svc #0\n"
        "restorer: mov x8, #139\n    svc #0\n");
void restorer(void);

static long sys(long n, long a, long b, long c, long d, long e, long f)
{
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;

    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}

static void print(const char *s)
{
    size_t n = 0;

    while (s[n])
        n++;
    sys(64, 1, (long)s, (long)n, 0, 0, 0);
}

static int failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        print("memory tagging: wrong ");
        print(what);
        print("\n");
        failures++;
    }
}

struct sigaction {
    void (*handler)(int, int *, void *);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};

static volatile int code;
static volatile uint64_t address;

/* The interrupted context's pstate is at a fixed place: set TCO to go on. */
static void handler(int sig, int *info, void *context)
{
    (void)sig;
    code = info[2];
    address = *(uint64_t *)(info + 4);
    *(uint64_t *)((char *)context + 176 + 8 + 31 * 8 + 16) |= 1ull << 25;
}

static void mode(unsigned long tcf)
{
    /* PR_SET_TAGGED_ADDR_CTRL: all tags but 0 may be generated */
    check(sys(167, 55, (long)(1 | tcf << 1 | 0xfffeul << 3), 0, 0, 0, 0) == 0, "prctl");
}

static int fault_code(volatile char *p)
{
    code = 0;
    *p = 1;
    sys(172, 0, 0, 0, 0, 0, 0);             /* where an asynchronous one is noticed */
    __asm__ volatile("msr tco, #0");
    return code;
}

/* Only the elements that an SVE load is to read have their tags checked. */
static int sve_fault_code(char *p, unsigned long first, unsigned long end)
{
    code = 0;
    __asm__ volatile("whilelo p0.b, xzr, %1; whilelo p1.b, xzr, %2\n"
                     "ptrue p2.b; bic p0.b, p2/z, p1.b, p0.b\n"
                     "ld1b {z0.b}, p0/z, [%0]; msr tco, #0"
                     : : "r"(p), "r"(first), "r"(end) : "memory", "v0", "x0");
    return code;
}

int main(void)
{
    struct sigaction act = { handler, 0x44000004, restorer, 0 };    /* SA_SIGINFO, NODEFER */
    char *mem, *p, *other, *q;
    int status = -1;
    long child;

    sys(134, 11, (long)&act, 0, 8, 0, 0);
    mem = (char *)sys(222, 0, 1 << 20, 0x23, 0x22, -1, 0);          /* PROT_MTE */
    if ((long)mem < 0 && (long)mem > -4096) {
        print("memory tagging: not supported\n");
        return 1;
    }
    mode(1);
    __asm__ volatile("irg %0, %1" : "=r"(p) : "r"(mem));
    check((uint64_t)p >> 56, "random tag");
    for (unsigned i = 0; i < 1 << 20; i += 16)
        __asm__ volatile("stg %0, [%0]" : : "r"(p + i) : "memory");
    for (unsigned i = 0; i < 1 << 20; i += 512)
        p[i] = (char)(i >> 9);
    __asm__ volatile("addg %0, %1, #0, #1" : "=r"(other) : "r"(p));
    check(fault_code(p) == 0, "access through a good pointer");
    check(fault_code(other + 4096) == 9, "synchronous fault");
    check((address & ((1ull << 56) - 1)) == (uint64_t)mem + 4096, "fault address");
    __asm__ volatile("stg %0, [%0]" : : "r"(other + 16) : "memory");
    check(sve_fault_code(p + 8, 0, 8) == 0, "SVE load before a bad granule");
    check(sve_fault_code(p + 8, 0, 9) == 9, "SVE load into a bad granule");
    check(sve_fault_code(other + 8, 8, 16) == 0, "SVE load that starts late");
    check(sve_fault_code(other + 8, 7, 16) == 9, "SVE load that starts too early");
    __asm__ volatile("stg %0, [%0]" : : "r"(p + 16) : "memory");
    mode(2);
    check(fault_code(other) == 8, "asynchronous fault");
    mode(1);
    check(sys(79, -100, (long)"/", (long)p, 0, 0, 0) == 0, "system call");
    check(sys(79, -100, (long)"/", (long)other, 0, 0, 0) == -14, "system call with a bad tag");

    child = sys(220, 17, 0, 0, 0, 0, 0);
    for (unsigned i = 0; i < 1 << 20; i += 4096) {
        p[i] = (char)child;                 /* copies the page, with its tags */
        __asm__ volatile("ldg %0, [%0]" : "=r"(q) : "0"(mem + i + 512));
        if (q != p + i + 512 || p[i + 512] != (char)((i + 512) >> 9)) {
            check(0, "tags after fork");
            break;
        }
    }
    if (!child)
        return failures;
    sys(260, child, (long)&status, 0, 0, 0, 0);
    check(status == 0, "result in the child");
    if (!failures)
        print("memory tagging works\n");
    return failures;
}
