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

#define DTB_SPACE 0x200000     /* below the kernel */

static struct termios saved_termios;

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options] program.elf\n"
            "       %s [options] -k Image [-i initramfs] [-d dtb] [-c cmdline]\n"
            "  -k FILE  boot an arm64 Linux kernel Image\n"
            "  -i FILE  initial ramdisk\n"
            "  -b FILE  disk image; the guest can write to it\n"
            "  -g WxH   display of that size, touchscreen and keyboard\n"
            "  -w PORT  show the display to a VNC viewer at 127.0.0.1:PORT\n"
            "  -p FILE  keep a copy of the screen in a file, as PPM\n"
            "  -N       network card, connected through passt, which must be installed\n"
            "  -l FILE  serial ports for Android's virtual phone; its log goes to the file\n"
            "           (with -u: only the log)\n"
            "  -d FILE  be a Pixel 11, with this Tensor G6 device tree (malibu-b0.dtb)\n"
            "  -u FILE  with -d: have the phone's own hardware, with this image of its storage\n"
            "  -c TEXT  kernel command line \n"
            "  -s N     number of cores, 1 to %d\n"
            "  -m MB    memory size\n"
            "  -e EL    highest exception level, 1 to 3; execution starts there\n"
            "  -a ADDR  load address for raw binaries\n"
            "  -n N     stop after N ticks\n"
            "  -V BITS  longest SVE vectors, 128 to 512 (these cores have 128)\n"
            "  -j       a host thread for each core: faster, but no two runs are the same\n"
            "  -I       interpret all code instead of translating it\n"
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
                        const char *dtb_file, const char *cmdline, uint64_t *entry)
{
    uint8_t *dtb_ram;
    size_t len;
    uint64_t end, initrd_start = 0, initrd_end = 0, dtb = m->bus.ram_base;

    if (!load_linux(&m->bus, kernel, entry, &end))
        return false;
    if (initrd) {
        initrd_start = (end + 0x1fffff) & ~0x1fffffull;
        if (!load_blob(&m->bus, initrd, initrd_start, &initrd_end))
            return false;
    }
    dtb_ram = bus_ram_ptr(&m->bus, dtb, DTB_SPACE);
    if (dtb_file) {
        unsigned char *file = read_file(dtb_file, &len);

        if (!file)
            return false;
        len = fdt_patch(m, file, len, dtb_ram, DTB_SPACE, cmdline, initrd_start, initrd_end);
        free(file);
        if (len && m->extras.storage && !phone_init(&m->phone, m, dtb_ram, len))
            return false;
    } else {
        len = fdt_build(m, dtb_ram, DTB_SPACE, cmdline ? cmdline : "console=ttyAMA0",
                        initrd_start, initrd_end);
    }
    if (!len) {
        fprintf(stderr, "the device tree is damaged or does not fit\n");
        return false;
    }
    m->cpus[0].x[0] = dtb;
    return true;
}

int main(int argc, char **argv)
{
    uint64_t limit = 0, raw_addr = 0, entry, ram = 0;
    const char *kernel = NULL, *initrd = NULL, *cmdline = NULL, *dtb = NULL;
    struct extras extras = { 0 };
    const struct board *board = &board_virt;
    unsigned cores = G6_NCORES, start_el = 1, max_vl = 16;
    bool regs = false, verbose = false, threads = false, interpret = false;
    static struct machine m;
    enum step_result res;
    int opt, status;

    while ((opt = getopt(argc, argv, "k:i:b:d:c:s:m:e:a:n:V:l:g:w:p:u:NIjrv")) != -1) {
        switch (opt) {
        case 'k': kernel = optarg; break;
        case 'i': initrd = optarg; break;
        case 'b': extras.disk = optarg; break;
        case 'l': extras.log = optarg; break;
        case 'p': extras.picture = optarg; break;
        case 'w': extras.vnc_port = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'u': extras.storage = optarg; break;
        case 'I': interpret = true; break;
        case 'N': extras.net = true; break;
        case 'g':
            if (sscanf(optarg, "%ux%u", &extras.width, &extras.height) != 2 || !extras.width || !extras.height ||
                extras.width > DISPLAY_MAX || extras.height > DISPLAY_MAX) {
                usage(argv[0]);
                return EXIT_USAGE;
            }
            break;
        case 'd': dtb = optarg; board = &board_pixel; break;
        case 'c': cmdline = optarg; break;
        case 's': cores = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'm': ram = strtoull(optarg, NULL, 0) << 20; break;
        case 'e': start_el = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'a': raw_addr = strtoull(optarg, NULL, 0); break;
        case 'n': limit = strtoull(optarg, NULL, 0); break;
        case 'V': max_vl = (unsigned)strtoul(optarg, NULL, 0) / 8; break;
        case 'j': threads = true; break;
        case 'r': regs = true; break;
        case 'v': verbose = true; break;
        default: usage(argv[0]); return EXIT_USAGE;
        }
    }
    if (!ram)
        ram = board->ram_size;
    if (!raw_addr)
        raw_addr = board->ram_base + 0x200000;
    if (optind + (kernel ? 0 : 1) != argc || (dtb && !kernel) || (extras.storage && !dtb) || cores < 1 || cores > G6_NCORES ||
        start_el < 1 || start_el > 3 || ((extras.vnc_port || extras.picture) && !extras.width) ||
        extras.vnc_port > 65535 || ram < 16 << 20 ||
        max_vl < 16 || max_vl > MAX_VL) {
        usage(argv[0]);
        return EXIT_USAGE;
    }
    if (!machine_init(&m, board, cores, ram, start_el, &extras)) {
        fprintf(stderr, "cannot set up the machine\n");
        return 1;
    }
    m.verbose = verbose;
    m.max_vl = max_vl;
    m.interpret = interpret;
    m.threaded = threads;
    m.semihosting = !kernel;
    if (kernel ? !setup_linux(&m, kernel, initrd, dtb, cmdline, &entry)
               : !load_image(&m.bus, argv[optind], raw_addr, &entry)) {
        machine_free(&m);
        return 1;
    }
    if (isatty(STDIN_FILENO)) {
        m.interactive = true;
        raw_terminal();
    }

    m.cpus[0].pc = entry;
    trusty_power_up(&m.cpus[0]);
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
