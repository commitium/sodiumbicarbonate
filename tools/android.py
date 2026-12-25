#!/usr/bin/env python3
"""Make a bootable disk out of the images of AOSP's virtual phone, Cuttlefish.

Usage: tools/android.py IMAGES OUTPUT_DIR [--bootconfig KEY=VALUE]...

IMAGES is the unpacked aosp_cf_arm64_only_phone-img-*.zip; tools/get-android.sh gets
it. Writes Image, ramdisk.img and disk.img, and prints the kernel command line. What
the Pixel 11's board needs in addition goes to pixel-cmdline.
Needs avbtool, lz4, simg2img and lpmake (Fedora: android-tools, lz4).

This does the work of Cuttlefish's launcher and boot loader: a partition table, and
the settings that Android expects from a boot loader.
"""
import argparse
import mmap
import os
import shutil
import struct
import subprocess
import sys
import uuid
import zlib

SECTOR = 512
MIB = 1 << 20
SLOTTED = ["boot", "init_boot", "vendor_boot", "vbmeta", "vbmeta_system",
           "vbmeta_system_dlkm", "vbmeta_vendor_dlkm"]
# Empty ones; Android formats the last two itself.
EMPTY = [("misc", MIB), ("frp", MIB), ("metadata", 64 * MIB), ("userdata", 8192 * MIB)]

BOOTCONFIG = {
    "androidboot.hardware": "cutf_cvm",
    # Where the disk is: QEMU, and this emulator's virt and pixel boards.
    "androidboot.boot_devices": "4010000000.pcie,10000000.pcie,70000000.pcie",
    "androidboot.slot_suffix": "_a",
    "androidboot.force_normal_boot": "1",       # not recovery
    "androidboot.serialno": "TENSORG6EMULATOR",
    "androidboot.serialconsole": "1",
    "androidboot.fstab_suffix": "cf.ext4.cts",
    "androidboot.verifiedbootstate": "orange",
    "androidboot.vbmeta.device_state": "unlocked",
    "androidboot.vbmeta.avb_version": "1.3",
    "androidboot.vbmeta.hash_alg": "sha256",
    "androidboot.veritymode": "enforcing",
    "androidboot.hypervisor.vm.supported": "0",
    "androidboot.hypervisor.protected_vm.supported": "0",
    "androidboot.setupwizard_mode": "DISABLED",
    "androidboot.enable_bootanimation": "0",
    "androidboot.enable_confirmationui": "0",
    "androidboot.lcd_density": "160",
    "androidboot.ddr_size": "4096MB",
    "androidboot.hw_timeout_multiplier": "50",
    "androidboot.wifi_mac_prefix": "5554",
    "androidboot.wifi_impl": "virt_wifi",
    "androidboot.cuttlefish_service_bluetooth_checker": "false",
    "androidboot.audio.tinyalsa.ignore_output": "true",
    "androidboot.audio.tinyalsa.simulate_input": "true",
    # Drawing is done by the cores.
    "androidboot.cpuvulkan.version": "4202496",
    "androidboot.hardware.gralloc": "minigbm",
    "androidboot.hardware.hwcomposer": "ranchu",
    "androidboot.hardware.hwcomposer.mode": "client",
    "androidboot.hardware.hwcomposer.display_finder_mode": "drm",
    "androidboot.hardware.hwcomposer.display_framebuffer_format": "rgba",
    "androidboot.hardware.egl": "angle",
    "androidboot.hardware.vulkan": "pastel",
    "androidboot.opengles.version": "196609",
    # These services stop without a port to listen on, or an identity.
    "androidboot.vsock_lights_port": "6900",
    "androidboot.vsock_lights_cid": "3",
    "androidboot.openthread_node_id": "1",
    # Variants of services that need nothing from the host.
    "androidboot.vendor.apex.com.android.hardware.keymint": "com.android.hardware.keymint.rust_nonsecure",
    "androidboot.vendor.apex.com.android.hardware.gatekeeper": "com.android.hardware.gatekeeper.nonsecure",
    "androidboot.vendor.apex.com.android.hardware.secure_element": "none",
    "androidboot.vendor.apex.com.android.hardware.strongbox": "none",
    "androidboot.vendor.apex.com.android.hardware.weaver": "none",
    "androidboot.vendor.apex.com.google.cf.rild": "none",
    "androidboot.vendor.apex.com.android.hardware.graphics.composer":
        "com.android.hardware.graphics.composer.ranchu",
    "androidboot.vendor.apex.com.google.emulated.camera.provider.hal":
        "com.google.emulated.camera.provider.hal",
}

# Android's init reads these from the ramdisk if the phone is unlocked and the other file is there.
# Compiling all shaders that might be needed before the first picture takes many minutes here.
PROPERTIES = {
    "force_debuggable": b"",
    "adb_debug.prop": b"service.sf.prime_shader_cache=0\n"
                      b"ro.vendor.disable_rename_eth0=1\n",      # Android uses the network card as Ethernet
}

# What to add for the Pixel 11's device tree. This kernel uses a device after freeing it
# when it finds the circular dependencies there, unless told not to enforce them. The
# driver has to be there before the hypervisor (pKVM) closes itself off.
PIXEL = ("earlycon=uart8250,mmio32,0x3bdd6000 console=ttyS0,12500000n8 fw_devlink=permissive "
         "kvm-arm.protected_modules=pkvm_iommu_temp")


def boot_image(path):
    """The kernel and the ramdisk in a boot image."""
    with open(path, "rb") as f:
        data = f.read()
    magic, kernel, ramdisk, _, _, version = struct.unpack_from("<8s4I16xI", data)
    if magic != b"ANDROID!" or version != 4:
        raise SystemExit(f"{path}: not a version 4 boot image")
    second = 4096 + (kernel + 4095 & ~4095)
    return data[4096:4096 + kernel], data[second:second + ramdisk]


def vendor_boot_image(path):
    """The ramdisk and the settings in a vendor boot image, and its command line."""
    with open(path, "rb") as f:
        data = f.read()
    magic, version, page, _, _, ramdisk = struct.unpack_from("<8s5I", data)
    if magic != b"VNDRBOOT" or version != 4:
        raise SystemExit(f"{path}: not a version 4 vendor boot image")
    cmdline = data[28:28 + 2048].split(b"\0")[0].decode()
    header, dtb = struct.unpack_from("<2I", data, 28 + 2048 + 4 + 16)
    table, _, _, config = struct.unpack_from("<4I", data, 28 + 2048 + 4 + 16 + 16)

    def pages(n):
        return (n + page - 1) // page * page
    start = pages(header)
    at = start + pages(ramdisk) + pages(dtb) + pages(table)
    return data[start:start + ramdisk], data[at:at + config].decode(), cmdline


def bootconfig(text):
    """The settings in the form in which they follow the ramdisk."""
    data = text.encode() + b"\0"
    data += b"\0" * (-len(data) % 4)
    return data + struct.pack("<2I", len(data), sum(data) & 0xffffffff) + b"#BOOTCONFIG\n"


def archive(files):
    """A ramdisk (cpio) with these files. The kernel accepts several in a row."""
    data = b""
    for i, (name, content) in enumerate([*files.items(), ("TRAILER!!!", b"")]):
        fields = [i + 1, 0o100644, 0, 0, 1, 0, len(content), 0, 0, 0, 0, len(name) + 1, 0]
        data += b"070701" + b"".join(b"%08x" % n for n in fields) + name.encode() + b"\0"
        data += b"\0" * (-len(data) % 4) + content
        data += b"\0" * (-len(data) % 4)
    return data


def write_disk(path, partitions):
    """A disk with a GUID partition table. partitions: (name, file or None, size)"""
    entries, extents, at = b"", [], 2048
    for name, source, size in partitions:
        sectors = (size + MIB - 1) // MIB * 2048
        entries += struct.pack("<16s16sQQQ72s", uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4").bytes_le,
                               uuid.uuid5(uuid.NAMESPACE_DNS, name).bytes_le, at, at + sectors - 1, 0,
                               name.encode("utf-16le"))
        extents.append((source, at * SECTOR))
        at += sectors
    entries = entries.ljust(128 * 128, b"\0")
    total = at + 2048

    def header(own, other, table):
        h = struct.pack("<8s4I4Q16sQ3I", b"EFI PART", 0x10000, 92, 0, 0, own, other, 34, total - 34,
                        uuid.uuid5(uuid.NAMESPACE_DNS, "disk").bytes_le, table, 128, 128, zlib.crc32(entries))
        return (h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]).ljust(SECTOR, b"\0")

    with open(path, "wb") as f:
        f.truncate(total * SECTOR)
        f.write(struct.pack("<446x4B4BII48xH", 0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff, 1,
                            min(total - 1, 0xffffffff), 0xaa55))
        f.write(header(1, total - 1, 2) + entries)
        f.seek((total - 33) * SECTOR)
        f.write(entries + header(total - 1, 1, total - 33))
        for source, offset in extents:
            if source:
                with open(source, "rb") as g:
                    while block := g.read(MIB):
                        if block.count(0) != len(block):        # keep the file sparse
                            f.seek(offset)
                            f.write(block)
                        offset += len(block)


# These need a driver of the phone, and Android restarts when an app keeps failing.
UNUSABLE = ["PixelDisplayService"]


def hide_apps(path, names):
    """Android ignores an app whose .apk has another name. Works on any file with the partitions in it."""
    with open(path, "r+b") as f, mmap.mmap(f.fileno(), 0) as image:
        for name in names:
            old, at, n = name.encode() + b".apk", 0, 0
            while (at := image.find(old, at)) >= 0:
                image[at:at + len(old)] = name.encode() + b".off"
                n += 1
            print(f"{name}: hidden in {n} place(s)", file=sys.stderr)


def other_system(raw, directory, scratch):
    """A super partition with the vendor's part of this one and the system of another phone."""
    ours = ["vendor", "vendor_dlkm", "odm", "odm_dlkm", "system_dlkm"]
    theirs = ["system", "system_ext", "product"]
    subprocess.run(["lpunpack", *(f"--partition={n}_a" for n in ours), raw, scratch], check=True,
                   stdout=subprocess.DEVNULL)     # ours is the kernel command line
    os.remove(raw)
    files = {n: os.path.join(scratch, n + "_a.img") for n in ours}
    files.update({n: os.path.join(directory, n + ".img") for n in theirs})
    sizes = {n: os.path.getsize(f) for n, f in files.items()}
    total = (sum(sizes.values()) + 64 * MIB + MIB - 1) // MIB * MIB
    command = ["lpmake", "--metadata-size=65536", "--metadata-slots=3", "--super-name=super", "--virtual-ab",
               f"--device=super:{total}", f"--group=phone_a:{total - 16 * MIB}", "--output=" + raw]
    for n, f in files.items():
        command += [f"--partition={n}_a:readonly:{sizes[n]}:phone_a", f"--image={n}_a={f}"]
        command.append(f"--partition={n}_b:readonly:0:phone_a")
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL)
    hide_apps(raw, UNUSABLE)
    return raw


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("images")
    p.add_argument("output")
    p.add_argument("--bootconfig", action="append", default=[], metavar="KEY=VALUE")
    p.add_argument("--system", metavar="DIR", help="take system, system_ext and product from a phone's factory image")
    p.add_argument("--verity", action="store_true", help="have the kernel check every block it reads")
    p.add_argument("--keep-disk", action="store_true", help="only replace the kernel and the ramdisk")
    args = p.parse_args()

    def image(name):
        return os.path.join(args.images, name + ".img")
    os.makedirs(args.output, exist_ok=True)
    scratch = os.path.join(args.output, "scratch")
    shutil.rmtree(scratch, ignore_errors=True)
    os.mkdir(scratch)

    kernel, _ = boot_image(image("boot"))
    _, generic = boot_image(image("init_boot"))
    vendor, settings, cmdline = vendor_boot_image(image("vendor_boot"))
    with open(os.path.join(args.output, "Image"), "wb") as f:
        f.write(kernel)

    for name in [n for n in SLOTTED if n.startswith("vbmeta")]:
        shutil.copy(image(name), scratch)
    if not args.verity:                 # the flag for that, as "avbctl disable-verity" sets it
        with open(os.path.join(scratch, "vbmeta.img"), "r+b") as f:
            f.seek(120)
            f.write(struct.pack(">I", 1))
    for name in ("boot", "init_boot", "vendor_boot"):       # avbtool follows names
        os.symlink(os.path.abspath(image(name)), os.path.join(scratch, name + ".img"))

    config = dict(BOOTCONFIG)
    config["androidboot.vbmeta.digest"] = vbmeta_digest(scratch)
    config["androidboot.vbmeta.size"] = str(vbmeta_size(scratch))
    config.update(line.split("=", 1) for line in args.bootconfig)
    lines = [l for l in settings.replace("\0", "").splitlines() if l.split("=")[0] not in config]
    lines += [f"{k}={v}" for k, v in config.items()]
    with open(os.path.join(args.output, "ramdisk.img"), "wb") as f:
        f.write(archive(PROPERTIES))
        f.write(vendor + generic + b"\0" * (-(len(vendor) + len(generic)) % 4))
        f.write(bootconfig("\n".join(lines) + "\n"))

    if not args.keep_disk:
        raw = os.path.join(scratch, "super.raw")
        subprocess.run(["simg2img", image("super"), raw], check=True)
        if args.system:
            raw = other_system(raw, args.system, scratch)
        partitions = []
        for name in SLOTTED:
            file = os.path.join(scratch, name + ".img")
            partitions.append((name + "_a", file, os.path.getsize(file)))
            partitions.append((name + "_b", file, os.path.getsize(file)))
        partitions.append(("super", raw, os.path.getsize(raw)))
        custom = image("cuttlefish_example_custom")
        partitions.append(("custom", custom, os.path.getsize(custom)))
        partitions += [(name, None, size) for name, size in EMPTY]
        write_disk(os.path.join(args.output, "disk.img"), partitions)
    shutil.rmtree(scratch)
    with open(os.path.join(args.output, "pixel-cmdline"), "w") as f:
        print(PIXEL, file=f)
    # Without the kernel's checks of its own memory, which cost a lot of time.
    print(cmdline, "kasan=off")


def vbmeta_images(directory):
    """The top one and those it refers to, in the order in which a boot loader meets them."""
    yield open(os.path.join(directory, "vbmeta.img"), "rb").read()
    info = subprocess.run(["avbtool", "info_image", "--image", os.path.join(directory, "vbmeta.img")],
                          check=True, capture_output=True, text=True).stdout.splitlines()
    for i, line in enumerate(info):
        if "Chain Partition descriptor" in line:
            name = info[i + 1].split(":")[1].strip()
            data = open(os.path.join(directory, name + ".img"), "rb").read()
            if data[-64:-60] == b"AVBf":
                offset, size = struct.unpack_from(">QQ", data, len(data) - 64 + 20)
                data = data[offset:offset + size]
            yield data


def trim(vbmeta):
    if vbmeta[:4] != b"AVB0":
        raise SystemExit("a vbmeta image is damaged")
    authentication, auxiliary = struct.unpack_from(">QQ", vbmeta, 12)
    return vbmeta[:256 + authentication + auxiliary]


def vbmeta_digest(directory):
    import hashlib
    return hashlib.sha256(b"".join(trim(v) for v in vbmeta_images(directory))).hexdigest()


def vbmeta_size(directory):
    return sum(len(trim(v)) for v in vbmeta_images(directory))


if __name__ == "__main__":
    main()
