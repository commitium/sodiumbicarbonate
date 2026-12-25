/*
 * A Linux program for SME: processes that hold the matrix and streaming-mode
 * registers while others run keep them, also across system calls and signals,
 * and outer products multiply matrices.
 */
#include <stddef.h>
#include <stdint.h>

__asm__(".arch armv9.2-a+sve2+sme2");
__asm__(".global _start\n_start: mov x0, sp\n    bl main\n    mov x8, #94\n    svc #0\n"
        "restorer: mov x8, #139\n    svc #0\n");
void restorer(void);

static long sys(long n, long a, long b, long c, long d, long e)
{
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e;

    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
    return x0;
}

static void print(const char *s)
{
    size_t n = 0;

    while (s[n])
        n++;
    sys(64, 1, (long)s, (long)n, 0, 0);
}

#define VECTORS \
    "z0", "z1", "z2", "z3", "z4", "z5", "z6", "z7", "z8", "z9", "z10", "z11", "z12", "z13", "z14", \
    "z15", "z16", "z17", "z18", "z19", "z20", "z21", "z22", "z23", "z24", "z25", "z26", "z27", \
    "z28", "z29", "z30", "z31", "p0", "p1", "p2", "p3", "p4", "p5", "p6", "p7", "p8", "p9", "p10", \
    "p11", "p12", "p13", "p14", "p15"

enum { MAX = 64 };                              /* bytes in the longest vector */
struct state { uint8_t za[MAX][MAX], zt[64], z[32][MAX]; };
static struct state before, after;
static unsigned long vl;
static int signals;

static int failed(const char *what)
{
    print("matrix extension: wrong ");
    print(what);
    print("\n");
    return 1;
}

static int same(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;

    while (n && *p == *q)
        n--, p++, q++;
    return !n;
}

static void load_matrix(const struct state *s)
{
    register unsigned long row __asm__("x12") = 0;
    const void *p = s->za;

    __asm__ volatile("smstart za\n"
                     "1: ldr za[w12, 0], [%1]\n add %1, %1, %3\n add x12, x12, #1\n cmp x12, %2\n b.ne 1b\n"
                     "ldr zt0, [%4]"
                     : "+r"(row), "+r"(p) : "r"(vl), "r"((long)MAX), "r"(s->zt) : "memory", "cc");
}

static void store_matrix(struct state *s)
{
    register unsigned long row __asm__("x12") = 0;
    void *p = s->za;

    __asm__ volatile("1: str za[w12, 0], [%1]\n add %1, %1, %3\n add x12, x12, #1\n cmp x12, %2\n b.ne 1b\n"
                     "str zt0, [%4]\n smstop za"
                     : "+r"(row), "+r"(p) : "r"(vl), "r"((long)MAX), "r"(s->zt) : "memory", "cc");
}

/* Hold a pattern in the streaming vectors for a while. */
static void hold_vectors(unsigned long spin)
{
    const void *from = before.z;
    void *to = after.z;

    __asm__ volatile("smstart sm\n"
                     ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,"
                     " 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31\n"
                     "ldr z\\n, [%0]\n add %0, %0, %3\n .endr\n"
                     "1: subs %2, %2, #1\n b.ne 1b\n"
                     ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,"
                     " 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31\n"
                     "str z\\n, [%1]\n add %1, %1, %3\n .endr\n"
                     "smstop sm"
                     : "+r"(from), "+r"(to), "+r"(spin) : "r"((long)MAX) : "memory", "cc", VECTORS);
}

/* The matrix is off in a handler, which may use it for itself. */
static void handler(int sig)
{
    uint64_t svcr;

    __asm__ volatile("mrs %0, svcr" : "=r"(svcr));
    if (sig == 10 && !svcr)
        signals++;
    __asm__ volatile("smstart za\n zero {za}\n smstop za");
}

struct sigaction {
    void (*handler)(int);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};

static int worker(void)
{
    struct sigaction act = { handler, 0x04000000, restorer, 0 };
    long pid = sys(172, 0, 0, 0, 0, 0);
    uint8_t *b = (uint8_t *)&before;
    uint32_t x = (uint32_t)pid * 2654435761u;

    sys(134, 10, (long)&act, 0, 8, 0);
    for (int round = 0; round < 3; round++) {
        for (size_t i = 0; i < sizeof(before); i++, x = x * 1664525 + 1013904223)
            b[i] = (uint8_t)(x >> 24);
        load_matrix(&before);
        hold_vectors(0x100000);
        sys(129, pid, 10, 0, 0, 0);
        store_matrix(&after);
        for (size_t i = 0; i < vl; i++)
            if (!same(before.za[i], after.za[i], vl))
                return failed("matrix");
        if (!same(before.zt, after.zt, 64))
            return failed("table");
        for (int i = 0; i < 32; i++)
            if (!same(before.z[i], after.z[i], vl))
                return failed("vectors");
    }
    return signals == 3 ? 0 : failed("signal handling");
}

/* c = a * b by outer products of the columns of a and the rows of b. */
static int multiply(void)
{
    static float a[16][16], b[16][16], c[16][16];
    unsigned long n = vl / 4;

    for (unsigned long i = 0; i < n; i++)
        for (unsigned long j = 0; j < n; j++) {
            a[j][i] = (float)(int)(i * 3 - j);
            b[i][j] = (float)(int)(i ^ j) / 4;
        }
    register unsigned long i __asm__("x12") = 0;
    const float *pa = a[0], *pb = b[0];
    float *pc = c[0];

    __asm__ volatile("smstart\n ptrue p0.s\n zero {za0.s}\n"
                     "1: ld1w {z0.s}, p0/z, [%1]\n ld1w {z1.s}, p0/z, [%2]\n"
                     "fmopa za0.s, p0/m, p0/m, z0.s, z1.s\n"
                     "add %1, %1, #64\n add %2, %2, #64\n add x12, x12, #1\n cmp x12, %4\n b.ne 1b\n"
                     "mov x12, #0\n"
                     "2: st1w {za0h.s[w12, 0]}, p0, [%3]\n add %3, %3, #64\n add x12, x12, #1\n"
                     "cmp x12, %4\n b.ne 2b\n smstop"
                     : "+r"(i), "+r"(pa), "+r"(pb), "+r"(pc) : "r"(n) : "memory", "cc", VECTORS);
    for (unsigned long r = 0; r < n; r++)
        for (unsigned long s = 0; s < n; s++) {
            float sum = 0;

            for (unsigned long k = 0; k < n; k++)
                sum += a[k][r] * b[k][s];
            if (sum != c[r][s])
                return failed("product");
        }
    return 0;
}

__attribute__((used)) int main(void)
{
    int status, bad = 0;

    if (sys(167, 63, 64, 0, 0, 0) < 0) {        /* PR_SME_SET_VL */
        print("no matrix extension\n");
        return 1;
    }
    __asm__ volatile("rdsvl %0, #1" : "=r"(vl));
    if (vl > MAX)
        return failed("vector length");
    for (int i = 0; i < 14; i++)
        if (!sys(220, 17, 0, 0, 0, 0))
            return worker();
    while (sys(260, -1, (long)&status, 0, 0, 0) >= 0)
        bad |= status;
    if (bad || multiply())
        return 1;
    print(vl == 64 ? "matrix extension works\n" : "matrix extension works, but short\n");
    return 0;
}
