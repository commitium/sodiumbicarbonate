# Sodium Bicarbonate

An AArch64 emulator written from scratch in C, working towards Google's
Tensor G6 (Pixel 11). See [plan.md](plan.md) for the milestones.

**Status: M7 done, M8 open.** It boots the Pixel 11's own kernel
(Android 17, Linux 6.18), with Google's device tree for the chip, to a shell on
all seven cores. It also boots all of Android 17: that of AOSP's virtual phone
(Cuttlefish), with Android's generic kernel, on either board, and that of the Pixel
11's factory image, with the generic kernel and the virtual phone's drivers.

No UFS storage, display controller, GPU, TPU or any other Pixel hardware beyond the
cores, interrupt controller, timers and serial port is modelled. Instead there are
virtio devices, which the phone does not have: a disk, a display without
acceleration, a touchscreen, a keyboard, and serial ports.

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

On x86-64 computers with AVX2, guest code is translated to the computer's own instructions
([`src/cpu/jit.c`](src/cpu/jit.c)), which makes it about five times as fast. `-I` interprets everything
instead. Both give the same results.

With `-j`, each core has a host thread of its own, which is several times faster if
the guest keeps more than one busy. Without it, cores take turns in a fixed order.

On an x86-64 host with AVX2, common vector and floating-point instructions run on the
host's vector unit, whenever its result is sure to be the same as an Arm core's.

`-b FILE` adds a disk, `/dev/vda`. The Pixel's kernel needs `virtio_*.ko` from
`images/pixel` for it; `tests/linux.sh` shows how to add files to the ramdisk and
load them. The guest writes to the file itself.

`-g 720x1280` adds a display, a touchscreen and a keyboard. `-w 5900` shows them to a
VNC viewer on the same computer, at `127.0.0.1:5900`: the left mouse button touches,
Escape is Back, Home is Home, and End is the power button. `-p FILE` keeps a copy of
the screen in a file.

`-N` adds a network card. It needs [passt](https://passt.top) installed, which makes the
guest's connections as an ordinary program. The guest reaches whatever this computer
does, the local network included, but not services that only listen on `localhost`, and
nothing can connect to the guest.

### Android

This downloads 1.3 GB from Android's public build server, and needs `android-tools`,
`lz4` and `unzip`:

    tools/get-android.sh images/android
    cd images/android
    ../../build/g6emu -j -m 4096 -k Image -i ramdisk.img -b disk.img -N -g 720x1280 -w 5900 \
        -l log.txt -c "console=ttyAMA0 $(cat cmdline)"

The first start took about 12 minutes on a 12-thread PC. Android's own log goes to
`log.txt`. There is no sound, telephone or GPU; the cores do all the drawing.

For the same on the Pixel 11's board, with its device tree and the protected
hypervisor below Android, get `images/pixel` as above, and use these options instead
of `-c`:

        -e 2 -d ../pixel/malibu-b0.dtb -c "$(cat cmdline) $(cat pixel-cmdline)"

The kernel is Android's generic one, which the phone is based on. GrapheneOS's
kernel, used above, only takes its own drivers and has none for the display.

#### The Pixel 11's own system

This takes `system`, `system_ext` and `product` from the phone's factory image, so
its launcher, settings and Google's apps, and the kernel and the `vendor` partition,
which has the drivers, from the virtual phone. Get the image of Android 17 for the
Pixel 11 ("cubs") from <https://developers.google.com/android/images>, under Google's
terms, and unpack it and the `image-cubs-*.zip` in it into a directory of its own:

    SYSTEM=images/pixel11/unpacked tools/get-android.sh images/pixel11/disk
    cd images/pixel11/disk
    ../../../build/g6emu -j -m 6144 -k Image -i ramdisk.img -b disk.img -N -g 720x1280 -w 5900 \
        -l log.txt -c "console=ttyAMA0 $(cat cmdline)"

The first start took about an hour with other work going on, most of it for Android
to prepare 250 apps; the next one took 6 minutes to the first picture. Tested with CP4A.261205.008.B2.
`tools/android.py` hides one app, PixelDisplayService, which fails without the phone's
display driver until Android gives up and restarts. Google's app "scone" also keeps
failing, without consequences so far.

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
