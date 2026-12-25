# Tensor G6 emulator

An AArch64 emulator written from scratch in C, working towards Google's
Tensor G6 (Pixel 11). See [plan.md](plan.md) for the milestones.

**Status: M1.** One core runs bare-metal programs that use the base integer,
branch and load/store instructions, with output through a PL011 UART. There is
no FP/SIMD, no atomics, no exceptions or MMU, and it does not boot Linux or
Android. Anything unimplemented stops with the PC and encoding.

The memory map is a placeholder that matches QEMU's `virt` board, not the real
chip. Core counts and clocks come from press coverage and leaks.

## Build and test

Needs gcc, cmake and ninja. The tests also need `aarch64-linux-gnu-gcc`,
`qemu-system-aarch64` and Python 3.

    cmake -B build -G Ninja && cmake --build build
    ctest --test-dir build
    build/g6emu build/tests/hello.elf

The `random*` tests run generated programs on both g6emu and QEMU and require
identical output.

## License

MIT, see [LICENSE](LICENSE).
