#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>

#include "cpu/cpu.h"
#include "loader.h"
#include "soc/tensor_g6.h"

/* Exit statuses for emulator-side stops, distinct from small guest codes. */
enum { EXIT_USAGE = 2, EXIT_UNDEF = 120, EXIT_FAULT = 121, EXIT_LIMIT = 122 };

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-n max-instructions] [-a raw-load-address] [-r] image\n"
            "  -r  dump registers on exit\n", argv0);
}

static void dump_regs(const struct cpu *cpu)
{
    for (int i = 0; i < 31; i++)
        fprintf(stderr, "x%-2d %016llx%c", i, (unsigned long long)cpu->x[i],
                i % 4 == 3 ? '\n' : ' ');
    fprintf(stderr, "\nsp  %016llx pc  %016llx nzcv %d%d%d%d\n",
            (unsigned long long)cpu->sp, (unsigned long long)cpu->pc,
            cpu->n, cpu->z, cpu->c, cpu->v);
}

int main(int argc, char **argv)
{
    uint64_t limit = 0, raw_addr = G6_RAM_BASE + 0x200000, entry, count = 0;
    bool regs = false;
    struct bus bus;
    struct cpu cpu;
    enum step_result res = STEP_OK;
    int opt, status;

    while ((opt = getopt(argc, argv, "n:a:r")) != -1) {
        switch (opt) {
        case 'n': limit = strtoull(optarg, NULL, 0); break;
        case 'a': raw_addr = strtoull(optarg, NULL, 0); break;
        case 'r': regs = true; break;
        default: usage(argv[0]); return EXIT_USAGE;
        }
    }
    if (optind + 1 != argc) {
        usage(argv[0]);
        return EXIT_USAGE;
    }
    if (!g6_soc_init(&bus, G6_RAM_DEFAULT_SIZE)) {
        fprintf(stderr, "cannot set up the machine\n");
        return 1;
    }
    if (!load_image(&bus, argv[optind], raw_addr, &entry)) {
        bus_free(&bus);
        return 1;
    }

    /* Only the boot core runs until milestone M4. */
    cpu_reset(&cpu, &bus, entry);
    while (res == STEP_OK && (!limit || count < limit)) {
        res = cpu_step(&cpu);
        count++;
    }

    switch (res) {
    case STEP_EXIT:
        status = cpu.exit_code;
        break;
    case STEP_UNDEF: {
        uint64_t insn = 0;

        bus_read(&bus, cpu.pc, 4, &insn);
        fprintf(stderr, "g6emu: unimplemented instruction %08llx at pc 0x%llx\n",
                (unsigned long long)insn, (unsigned long long)cpu.pc);
        status = EXIT_UNDEF;
        break;
    }
    case STEP_FAULT:
        fprintf(stderr, "g6emu: %s at 0x%llx, pc 0x%llx\n", cpu.fault_reason,
                (unsigned long long)cpu.fault_addr, (unsigned long long)cpu.pc);
        status = EXIT_FAULT;
        break;
    default:
        fprintf(stderr, "g6emu: instruction limit reached at pc 0x%llx\n",
                (unsigned long long)cpu.pc);
        status = EXIT_LIMIT;
    }
    if (regs || res == STEP_UNDEF || res == STEP_FAULT)
        dump_regs(&cpu);
    bus_free(&bus);
    return status;
}
