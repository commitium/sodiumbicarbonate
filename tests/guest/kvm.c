/*
 * A Linux program that runs a small virtual machine with KVM: the guest prints
 * through MMIO, sends itself an interrupt, waits for its virtual timer and
 * powers off. It uses no C library; the constants are from linux/kvm.h.
 */
#include <stddef.h>
#include <stdint.h>

enum {
    SYS_ioctl = 29, SYS_openat = 56, SYS_write = 64, SYS_exit = 93, SYS_mmap = 222,
};
#define KVM_CREATE_VM 0xae01
#define KVM_GET_VCPU_MMAP_SIZE 0xae04
#define KVM_CREATE_VCPU 0xae41
#define KVM_RUN 0xae80
#define KVM_SET_USER_MEMORY_REGION 0x4020ae46
#define KVM_ARM_VCPU_INIT 0x4020aeae
#define KVM_ARM_PREFERRED_TARGET 0x8020aeaf
#define KVM_SET_ONE_REG 0x4010aeac
#define KVM_CREATE_DEVICE 0xc00caee0
#define KVM_SET_DEVICE_ATTR 0x4018aee1
#define REG_PC 0x6030000000100040ull
enum { EXIT_MMIO = 6, EXIT_SYSTEM_EVENT = 24 };

#define RAM 0x40000000ull
#define RAM_SIZE 0x200000ull

static long syscall(long n, long a, long b, long c, long d, long e, long f)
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
    syscall(SYS_write, 1, (long)s, (long)n, 0, 0, 0);
}

static void quit(int code)
{
    syscall(SYS_exit, code, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void print_number(long v)
{
    char text[24], *p = text + 23;
    unsigned long u = v < 0 ? 0ul - (unsigned long)v : (unsigned long)v;

    *p = 0;
    do
        *--p = (char)('0' + u % 10);
    while (u /= 10);
    if (v < 0)
        *--p = '-';
    print(p);
}

static long check(const char *what, long result)
{
    if (result >= 0)
        return result;
    print("kvm: ");
    print(what);
    print(" failed: ");
    print_number(result);
    print("\n");
    quit(1);
    return 0;
}

static long ioctl(const char *what, long fd, unsigned long request, const void *arg)
{
    return check(what, syscall(SYS_ioctl, fd, (long)request, (long)arg, 0, 0, 0));
}

/* The guest: runs at 0x40000000 with the MMU off. */
extern const uint8_t guest_start[], guest_end[];
__asm__(
    ".section .rodata\n .balign 2048\n"
    "guest_start:\n"
    " b 1f\n .org guest_start + 0x280\n"                     /* IRQ, current level */
    " mrs x0, s3_0_c12_c12_0\n"                     /* IAR1 */
    " cmp x0, #1\n mov w1, #'S'\n mov w2, #'T'\n csel w1, w1, w2, eq\n str w1, [x20]\n"
    " b.eq 2f\n msr cntv_ctl_el0, xzr\n isb\n"
    "2: msr s3_0_c12_c12_1, x0\n"                   /* EOIR1 */
    " add x21, x21, #1\n eret\n .balign 2048\n"
    "1: ldr x20, =0x10000000\n mov x21, #0\n adr x0, guest_start\n msr vbar_el1, x0\n"
    " mov w0, #'<'\n str w0, [x20]\n"
    " mov w0, #7\n msr s3_0_c12_c12_5, x0\n isb\n"  /* SRE */
    " ldr x1, =0x08000000\n mov w0, #0x12\n str w0, [x1]\n"
    " ldr x2, =0x080a0000\n ldr w0, [x2, #0x14]\n bic w0, w0, #2\n str w0, [x2, #0x14]\n"
    "3: ldr w0, [x2, #0x14]\n tbnz w0, #2, 3b\n"
    " add x2, x2, #0x10000\n mov w0, #-1\n str w0, [x2, #0x80]\n"
    " ldr w0, =0x08000002\n str w0, [x2, #0x100]\n" /* SGI 1 and PPI 27 */
    " mov w0, #0xf0\n msr s3_0_c4_c6_0, x0\n mov w0, #1\n msr s3_0_c12_c12_7, x0\n isb\n"
    " msr daifclr, #2\n"
    " ldr x0, =0x01000001\n msr s3_0_c12_c11_5, x0\n isb\n"     /* SGI 1 to core 0 */
    "4: cbz x21, 4b\n"
    " mov w0, #'w'\n str w0, [x20]\n"
    " mrs x0, cntfrq_el0\n lsr x0, x0, #6\n msr cntv_tval_el0, x0\n mov w0, #1\n"
    " msr cntv_ctl_el0, x0\n isb\n"
    "5: wfi\n cmp x21, #2\n b.ne 5b\n"
    " mrs x0, mpidr_el1\n and w0, w0, #0xff\n add w0, w0, #'0'\n str w0, [x20]\n"
    " mov w0, #'>'\n str w0, [x20]\n"
    " mov w0, #8\n movk w0, #0x8400, lsl #16\n hvc #0\n b .\n .ltorg\n"
    "guest_end:\n .text\n");

struct region { uint32_t slot, flags; uint64_t guest, size, host; };
struct device { uint32_t type, fd, flags; };
struct attribute { uint32_t flags, group; uint64_t attr, addr; };
struct reg { uint64_t id, addr; };

void _start(void)
{
    static uint32_t init[8];
    static char text[32];
    long kvm, vm, vcpu, size;
    uint8_t *ram, *run;
    struct device gic = { 7, 0, 0 };            /* VGIC v3 */
    uint64_t dist = 0x08000000, redist = 0x080a0000, pc = RAM;
    unsigned n = 0;

    kvm = check("/dev/kvm", syscall(SYS_openat, -100, (long)"/dev/kvm", 2, 0, 0, 0));
    vm = ioctl("creating a VM", kvm, KVM_CREATE_VM, 0);
    ram = (uint8_t *)check("mmap", syscall(SYS_mmap, 0, RAM_SIZE, 3, 0x21, -1, 0));
    for (size_t i = 0; i < (size_t)(guest_end - guest_start); i++)
        ram[i] = guest_start[i];
    ioctl("adding memory", vm, KVM_SET_USER_MEMORY_REGION,
          &(struct region){ 0, 0, RAM, RAM_SIZE, (uint64_t)ram });
    vcpu = ioctl("creating a CPU", vm, KVM_CREATE_VCPU, 0);
    ioctl("creating a GIC", vm, KVM_CREATE_DEVICE, &gic);
    ioctl("placing the distributor", gic.fd, KVM_SET_DEVICE_ATTR,
          &(struct attribute){ 0, 0, 2, (uint64_t)&dist });
    ioctl("placing the redistributor", gic.fd, KVM_SET_DEVICE_ATTR,
          &(struct attribute){ 0, 0, 3, (uint64_t)&redist });
    ioctl("finding a CPU type", vm, KVM_ARM_PREFERRED_TARGET, init);
    init[1] |= 1 << 2;                          /* PSCI */
    ioctl("starting a CPU", vcpu, KVM_ARM_VCPU_INIT, init);
    ioctl("starting the GIC", gic.fd, KVM_SET_DEVICE_ATTR, &(struct attribute){ 0, 4, 0, 0 });
    ioctl("setting PC", vcpu, KVM_SET_ONE_REG, &(struct reg){ REG_PC, (uint64_t)&pc });
    size = ioctl("sizing", kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
    run = (uint8_t *)check("mapping", syscall(SYS_mmap, 0, size, 3, 1, vcpu, 0));
    for (;;) {
        uint32_t reason;

        ioctl("running", vcpu, KVM_RUN, 0);
        reason = *(volatile uint32_t *)(run + 8);
        if (reason == EXIT_MMIO && run[52] && n < sizeof(text) - 1) {
            text[n++] = (char)run[40];
        } else if (reason == EXIT_SYSTEM_EVENT) {
            break;
        } else {
            print("kvm: unexpected exit ");
            print_number(reason);
            print("\n");
            quit(1);
        }
    }
    print("virtual machine: ");
    print(text);
    print("\n");
    quit(0);
}
