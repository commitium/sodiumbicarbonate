/*
 * Encodings that Arm leaves unallocated, or allocates to features this
 * emulator does not claim, must be undefined rather than run as something
 * else. The opposite direction is covered by diff/isa.sh.
 */
#include <stdio.h>
#include <stdlib.h>

#include "soc/machine.h"

static uint64_t rng = 0x9e3779b97f4a7c15ull;

static uint64_t next_random(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static struct machine m;

/* True if the instruction is rejected, as it should be. */
static bool rejected(uint32_t insn)
{
    struct cpu *cpu = &m.cpus[0];

    for (int i = 0; i < 31; i++)
        cpu->x[i] = board_virt.ram_base + 0x100000;
    cpu->sp = board_virt.ram_base + 0x100000;
    cpu->pc = board_virt.ram_base;
    cpu->el = 1;
    cpu->cpacr = 3 << 20;
    cpu->spsel = true;
    return cpu_decode_exec(cpu, insn) == STEP_UNDEF;
}

int main(int argc, char **argv)
{
    unsigned long words = argc > 1 ? strtoul(argv[1], NULL, 0) : 300000;
    unsigned tested = 0, bad = 0;

    if (!machine_init(&m, &board_virt, 1, 16 << 20, 1, NULL))
        return 1;
    /* Random words, half of them near a known encoding. */
    for (unsigned long i = 0; i < words; i++) {
        uint32_t insn = (uint32_t)next_random();
        const struct a64_encoding *e;

        if (i & 1) {
            const struct a64_encoding *near = &a64_encodings[next_random() % a64_nencodings];

            insn = near->value | (insn & ~near->mask);
            if (i & 2)
                insn ^= 1u << (next_random() % 32);
        }
        e = a64_lookup(insn);
        if (e && a64_supported(e))
            continue;
        if ((insn & 0xfffff01f) == 0xd503201f)  /* unknown hints are NOPs */
            continue;
        tested++;
        if (!rejected(insn) && ++bad <= 40)
            printf("%08x (%s, %s) was not rejected\n", insn, e ? e->name : "unallocated",
                   e ? e->features : "-");
    }
    printf("%u unsupported encodings tried, %u accepted\n", tested, bad);
    return bad != 0;
}
