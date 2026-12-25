# Sodium Bicarbonate

An AArch64 emulator written from scratch in C, working towards Google's
Tensor G6 (Pixel 11). See [plan.md](plan.md) for the milestones.

**Status: M7 done, M8 open.** It boots the Pixel 11's own kernel
(Android 17, Linux 6.18), with Google's device tree for the chip, to a shell on
all seven cores. That is the kernel only, not Android: no UFS storage, display, GPU,
TPU or any other Pixel hardware beyond the cores, interrupt controller, timers
and serial port is modelled. There can be a virtio disk, which the phone does not
have, but for which Google publishes drivers.

All A64 integer, atomic, floating-point and Advanced SIMD instructions up to the
Armv8.8/9.3 baseline are implemented, plus pointer authentication (QARMA3), BTI,
memory tagging (MTE), the cryptographic extensions, SVE2 with vectors of 128
bits, and SME2 with streaming vectors of up to 512 bits. Exception levels EL0 to
EL3, both stages of the MMU, the GICv3 with its virtual interface (without
LPIs), timers, performance monitors, PSCI and multicore operation are tested
against QEMU. PSCI, and random numbers, are what the emulator offers in place of
the phone's firmware. With `-e 2`
the Pixel kernel starts like on the phone, sets up Android's protected
hypervisor (pKVM), and can run virtual machines.

There are two boards. `pixel` has the real addresses and core layout, from
Google's GPL device tree sources. `virt` has the addresses of QEMU's board of
that name, for running the same tests on both. Clock speeds come from press
coverage and only describe the cores: this is not a timing simulator, and every
instruction counts as one cycle.

Known to be missing: VHE, hardware breakpoints and watchpoints, LPIs, the
SME2.1 and FP8 instructions of the real cores, and the real cache sizes. Some ID
register values are guesses, as Arm's manuals for the cores could not be read.

## Build and test

Needs gcc, cmake and ninja. The tests also need `aarch64-linux-gnu-gcc`,
`qemu-system-aarch64` and Python 3, and those that boot Linux e2fsprogs.

    cmake -B build -G Ninja && cmake --build build
    ctest --test-dir build
    build/g6emu build/tests/hello.elf

To boot Linux, build a kernel and a small Alpine root file system first (this
downloads both and checks their checksums; it also needs flex, bison and
OpenSSL headers):

    tools/build-linux.sh build/linux
    build/g6emu -k build/linux/Image -i build/linux/initramfs.gz -c console=ttyAMA0

For the Pixel 11's kernel, which needs that root file system too (and `lz4`):

    tools/get-pixel-kernel.sh images/pixel
    build/g6emu -k images/pixel/Image -d images/pixel/malibu-b0.dtb -i build/linux/initramfs.gz

This changes the serial console in the device tree to use a generic driver,
because nothing models the firmware that controls clocks, power and pins. `-v`
lists accesses to unknown hardware, which otherwise reads as zero.

With `-j`, each core has a host thread of its own, which is several times faster if
the guest keeps more than one busy. Without it, cores take turns in a fixed order.

`-b FILE` adds a disk, `/dev/vda`. The Pixel's kernel needs `virtio_*.ko` from
`images/pixel` for it; `tests/linux.sh` shows how to add files to the ramdisk and
load them. The guest writes to the file itself.

Ctrl-A x quits. Run `cmake -B build` again afterwards to add the boot tests.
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
