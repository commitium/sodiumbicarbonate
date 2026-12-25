/* A Linux program that steps through another process one instruction at a time, like a debugger. */
#include <stddef.h>
#include <stdint.h>

__asm__(".global _start\n_start: mov x0, sp\n    bl main\n    mov x8, #94\n    svc #0\n");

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

static void print_number(uint64_t v)
{
    char text[24], *p = text + sizeof(text) - 1;

    *p = 0;
    do
        *--p = (char)('0' + v % 10);
    while (v /= 10);
    print(p);
}

enum { CLONE = 220, WAIT4 = 260, PTRACE = 117, KILL = 129, GETPID = 172, SIGSTOP = 19, SIGCHLD = 17 };
enum { TRACEME = 0, SINGLESTEP = 9, GETREGSET = 0x4204 };

/*
 * 3 instructions 1000 times. Linux itself reports a step at the end of a system
 * call, so there are two stops at the instruction after svc.
 */
extern const char loop[], loop_end[];
__asm__("run_loop: mov x9, #1000\n    mov x8, #172\n"
        "loop: svc #0\n    subs x9, x9, #1\n    b.ne loop\nloop_end: ret\n");
void run_loop(void);

int main(void)
{
    uint64_t regs[34];
    struct { void *base; uint64_t length; } vector = { regs, sizeof(regs) };
    uint64_t inside = 0, jumps = 0, repeats = 0, last = 0;
    int status = 0;
    long child = sys(CLONE, SIGCHLD, 0, 0, 0, 0, 0);

    if (!child) {
        sys(PTRACE, TRACEME, 0, 0, 0, 0, 0);
        sys(KILL, sys(GETPID, 0, 0, 0, 0, 0, 0), SIGSTOP, 0, 0, 0, 0);
        run_loop();
        return 7;
    }
    sys(WAIT4, child, (long)&status, 0, 0, 0, 0);
    while ((status & 0xff) == 0x7f) {
        sys(PTRACE, GETREGSET, child, 1, (long)&vector, 0, 0);
        if (regs[32] >= (uint64_t)loop && regs[32] < (uint64_t)loop_end) {
            inside++;
            if (regs[32] == last && last == (uint64_t)loop + 4)
                repeats++;
            else
                jumps += last && regs[32] != last + 4 && regs[32] != (uint64_t)loop;
            last = regs[32];
        }
        if (sys(PTRACE, SINGLESTEP, child, 0, 0, 0, 0) < 0)
            break;
        sys(WAIT4, child, (long)&status, 0, 0, 0, 0);
    }
    if (inside - repeats == 3000 && repeats == 1000 && !jumps && status == 7 << 8) {
        print("single-stepping works\n");
        return 0;
    }
    print("single-stepping: ");
    print_number(inside);
    print(" steps, ");
    print_number(jumps);
    print(" jumps, status ");
    print_number((uint64_t)status);
    print("\n");
    return 1;
}
