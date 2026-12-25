# Tensor G6 emulator

An AArch64 emulator written from scratch in C, working towards Google's
Tensor G6 (Pixel 11). See [plan.md](plan.md) for the milestones.

**Status: M5.** All A64 integer, atomic,
floating-point and Advanced SIMD instructions up to the Armv8.8/9.3 baseline
are implemented, plus pointer authentication (QARMA3) and BTI. Memory tagging,
SVE, SME, SM3 and SM4 are missing. Exception levels EL0 to EL3 and both stages of the MMU are
tested against QEMU too, as are the GICv3 (without LPIs), timers, PSCI and
seven cores running together. It boots Linux to a shell on all seven cores.

The memory map is a placeholder that matches QEMU's `virt` board, not the real
chip. Core counts and clocks come from press coverage and leaks.

## Build and test

Needs gcc, cmake and ninja. The tests also need `aarch64-linux-gnu-gcc`,
`qemu-system-aarch64` and Python 3.

    cmake -B build -G Ninja && cmake --build build
    ctest --test-dir build
    build/g6emu build/tests/hello.elf

To boot Linux, build a kernel and a small Alpine root file system first (this
downloads both and checks their checksums; it also needs flex, bison and
OpenSSL headers):

    tools/build-linux.sh build/linux
    build/g6emu -k build/linux/Image -i build/linux/initramfs.gz -c console=ttyAMA0

Ctrl-A x quits. Run `cmake -B build` again afterwards to add the boot test.
`build/g6emu` without arguments lists the options.

The `*_vs_qemu` tests run the same program on g6emu and QEMU and require
identical output. `tests/diff/isa.sh build/g6emu --count 100 --seed 7` runs
random instances of every supported encoding and compares registers, flags,
memory and exception syndromes; `--match REGEX` narrows it down.

`src/cpu/a64_table.inc` is generated from Arm's machine-readable architecture
specification by `tools/gen_decoder.py`, and keeps that package's BSD license
(`LICENSES/AARCHMRS.txt`).

## License

MIT, see [LICENSE](LICENSE).
