/*
 * A Linux program that counts its own instructions and cycles with perf events,
 * and takes samples of where it is, which needs the counters' overflow interrupt.
 */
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

static int failures;

static void check(int ok, const char *what, uint64_t value)
{
    if (!ok) {
        print("performance counters: wrong ");
        print(what);
        print(": ");
        print_number(value);
        print("\n");
        failures++;
    }
}

struct attr {                       /* the first version of perf_event_attr */
    uint32_t type, size;
    uint64_t config, sample_period, sample_type, read_format, flags;
    uint32_t wakeup, bp_type;
    uint64_t bp_addr;
};

enum { CYCLES = 0, INSTRUCTIONS = 1 };
#define DISABLED 1ull
#define EXCLUDE_KERNEL (1ull << 5 | 1ull << 6)      /* and the hypervisor */
#define ENABLE 0x2400
#define DISABLE 0x2401

static long open_event(uint64_t config, uint64_t period)
{
    struct attr a = {
        .size = 64, .config = config, .sample_period = period, .sample_type = 1,    /* the PC */
        .flags = DISABLED | EXCLUDE_KERNEL,
    };

    return sys(241, (long)&a, 0, -1, -1, 0, 0);
}

void work(uint64_t n);
__asm__(".global work, work_end\nwork: subs x0, x0, #1\n    nop\n    nop\n    b.ne work\nwork_end: ret\n");
extern const char work_end[];

static uint64_t measure(uint64_t config, uint64_t loops)
{
    long fd = open_event(config, 0);
    uint64_t v = 0;

    check(fd >= 0, "event", (uint64_t)-fd);
    sys(29, fd, ENABLE, 0, 0, 0, 0);
    work(loops);
    sys(29, fd, DISABLE, 0, 0, 0, 0);
    check(sys(63, fd, (long)&v, 8, 0, 0, 0) == 8, "read", 0);
    sys(57, fd, 0, 0, 0, 0, 0);
    return v;
}

int main(void)
{
    uint64_t few, many, samples = 0, elsewhere = 0, tail = 0, head;
    char *ring;
    long fd;

    /* The difference leaves only the loop's four instructions. */
    few = measure(INSTRUCTIONS, 1000);
    many = measure(INSTRUCTIONS, 5001000);
    check(many - few == 20000000, "instructions", many - few);
    few = measure(CYCLES, 1000);
    many = measure(CYCLES, 1001000);
    check(many - few >= 1000000, "cycles", many - few);

    fd = open_event(INSTRUCTIONS, 100000);
    check(fd >= 0, "sampling event", (uint64_t)-fd);
    ring = (char *)sys(222, 0, 9 * 4096, 3, 1, fd, 0);
    if ((uint64_t)ring > -4096ull) {
        check(0, "ring", -(uint64_t)ring);
        return 1;
    }
    sys(29, fd, ENABLE, 0, 0, 0, 0);
    work(5000000);
    sys(29, fd, DISABLE, 0, 0, 0, 0);
    head = __atomic_load_n((uint64_t *)(ring + 1024), __ATOMIC_ACQUIRE);
    while (tail < head) {
        const char *record = ring + 4096 + tail % 32768;

        if (*(uint32_t *)record == 9) {                 /* PERF_RECORD_SAMPLE */
            uint64_t pc = *(uint64_t *)(record + 8);

            samples++;
            elsewhere += pc < (uint64_t)work || pc >= (uint64_t)work_end;
        }
        tail += *(uint16_t *)(record + 6);
    }
    check(samples >= 190 && samples <= 201, "number of samples", samples);
    check(elsewhere <= 2, "samples elsewhere", elsewhere);
    if (!failures)
        print("performance counters work\n");
    return failures != 0;
}
