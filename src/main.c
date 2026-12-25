#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <termios.h>
#include <unistd.h>

#include "fdt.h"
#include "loader.h"
#include "soc/machine.h"

/* Exit statuses for emulator-side stops, distinct from small guest codes. */
enum { EXIT_USAGE = 2, EXIT_FATAL = 120, EXIT_LIMIT = 122 };

static struct termios saved_termios;

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options] program.elf\n"
            "       %s [options] -k Image [-i initramfs] [-c cmdline]\n"
            "  -k FILE  boot an arm64 Linux kernel Image\n"
            "  -i FILE  initial ramdisk\n"
            "  -c TEXT  kernel command line (default: console=ttyAMA0)\n"
            "  -s N     number of cores, 1 to %d\n"
            "  -m MB    memory size\n"
            "  -e EL    highest exception level, 1 to 3; execution starts there\n"
            "  -a ADDR  load address for raw binaries\n"
            "  -n N     stop after N ticks\n"
            "  -r       print registers on exit\n"
            "  -v       report undefined instructions and unmapped accesses\n"
            "In a terminal, Ctrl-A x quits.\n", argv0, argv0, G6_NCORES);
}

static void restore_terminal(void)
{
    tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
}

static void raw_terminal(void)
{
    struct termios t;

    if (tcgetattr(STDIN_FILENO, &saved_termios))
        return;
    atexit(restore_terminal);
    t = saved_termios;
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
    t.c_iflag &= ~(tcflag_t)(IXON | ICRNL);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
}

static void dump_regs(const struct cpu *cpu)
{
    fprintf(stderr, "core %u:\n", cpu->index);
    for (int i = 0; i < 31; i++)
        fprintf(stderr, "x%-2d %016llx%c", i, (unsigned long long)cpu->x[i],
                i % 4 == 3 ? '\n' : ' ');
    fprintf(stderr, "\nsp  %016llx pc  %016llx pstate %08x\n",
            (unsigned long long)cpu->sp, (unsigned long long)cpu->pc, cpu_pack_pstate(cpu));
}

static bool setup_linux(struct machine *m, const char *kernel, const char *initrd,
                        const char *cmdline, uint64_t *entry)
{
    uint64_t end, initrd_start = 0, initrd_end = 0, dtb = m->bus.ram_base;

    if (!load_linux(&m->bus, kernel, entry, &end))
        return false;
    if (initrd) {
        initrd_start = (end + 0x1fffff) & ~0x1fffffull;
        if (!load_blob(&m->bus, initrd, initrd_start, &initrd_end))
            return false;
    }
    if (!fdt_build(m, bus_ram_ptr(&m->bus, dtb, 0x10000), 0x10000, cmdline,
                   initrd_start, initrd_end)) {
        fprintf(stderr, "the device tree does not fit\n");
        return false;
    }
    m->cpus[0].x[0] = dtb;
    return true;
}

int main(int argc, char **argv)
{
    uint64_t limit = 0, raw_addr = G6_RAM_BASE + 0x200000, entry, ram = G6_RAM_DEFAULT_SIZE;
    const char *kernel = NULL, *initrd = NULL, *cmdline = "console=ttyAMA0";
    unsigned cores = G6_NCORES, start_el = 1;
    bool regs = false, verbose = false;
    static struct machine m;
    enum step_result res;
    int opt, status;

    while ((opt = getopt(argc, argv, "k:i:c:s:m:e:a:n:rv")) != -1) {
        switch (opt) {
        case 'k': kernel = optarg; break;
        case 'i': initrd = optarg; break;
        case 'c': cmdline = optarg; break;
        case 's': cores = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'm': ram = strtoull(optarg, NULL, 0) << 20; break;
        case 'e': start_el = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'a': raw_addr = strtoull(optarg, NULL, 0); break;
        case 'n': limit = strtoull(optarg, NULL, 0); break;
        case 'r': regs = true; break;
        case 'v': verbose = true; break;
        default: usage(argv[0]); return EXIT_USAGE;
        }
    }
    if (optind + (kernel ? 0 : 1) != argc || cores < 1 || cores > G6_NCORES ||
        start_el < 1 || start_el > 3 || ram < 16 << 20) {
        usage(argv[0]);
        return EXIT_USAGE;
    }
    if (!machine_init(&m, cores, ram, start_el)) {
        fprintf(stderr, "cannot set up the machine\n");
        return 1;
    }
    m.verbose = verbose;
    m.semihosting = !kernel;
    if (kernel ? !setup_linux(&m, kernel, initrd, cmdline, &entry)
               : !load_image(&m.bus, argv[optind], raw_addr, &entry)) {
        machine_free(&m);
        return 1;
    }
    if (isatty(STDIN_FILENO)) {
        m.interactive = true;
        raw_terminal();
    }

    m.cpus[0].pc = entry;
    m.cpus[0].online = true;
    res = machine_run(&m, limit);
    fflush(stdout);
    if (res == STEP_EXIT) {
        status = m.exit_code;
    } else if (res != STEP_OK) {
        status = EXIT_FATAL;
    } else if (m.stop) {
        status = 0;
    } else {
        fprintf(stderr, "g6emu: tick limit reached\n");
        status = EXIT_LIMIT;
    }
    if (regs || res == STEP_FATAL)
        for (unsigned i = 0; i < cores; i++)
            if (m.cpus[i].online)
                dump_regs(&m.cpus[i]);
    machine_free(&m);
    return status;
}
