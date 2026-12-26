#!/usr/bin/env python3
"""
Prepare GrapheneOS, or Google's system, for a Pixel 11 as the phone would start it.

  tools/grapheneos.py DIRECTORY OUTPUT

DIRECTORY has the files of a factory image, unpacked. OUTPUT becomes a directory with
what the bootloader takes from them: the kernel, the ramdisk, the device tree and the
command line; and "disk.img", the phone's storage with all its partitions, as after
flashing. No file of the system is changed. The disk is large, but takes only as much
space as what is in it. Then:

  g6emu -j -e 2 -m 12288 -k OUTPUT/Image -i OUTPUT/ramdisk.img -d OUTPUT/phone.dtb \\
        -c "$(cat OUTPUT/cmdline)" -u OUTPUT/disk.img

Needs fdtoverlay (dtc), lz4 and simg2img.
"""
import argparse
import glob
import os
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from android import MIB, boot_image, bootconfig, vendor_boot_image      # noqa: E402

BLOCK = 4096

# The board of the Pixel 11 that is sold, as the overlays are marked: identity and revision.
BOARD = (0x80606, 0x10000)

# What the bootloader tells Android. An unlocked phone, whose system is checked all the same.
SETTINGS = """androidboot.boot_devices=3c2d0000.ufs
androidboot.hardware=cubs
androidboot.hardware.platform=malibu
androidboot.hardware.sku=cubs
androidboot.revision=MP1.0
androidboot.hw.soc.rev=2
androidboot.hw.soc.variant=0
androidboot.hw.soc.id=0c35b8d456e27a190000000000000000
androidboot.hardware.cpu.pagesize=4096
androidboot.hardware.ddr=6GiB,Emulated,LPDDR5X,0000
androidboot.hardware.ufs=64GB,Emulated
androidboot.fuse_state=PROD
androidboot.serialno=TENSORG6EMULATOR
androidboot.slot_suffix=_a
androidboot.force_normal_boot=1
androidboot.verifiedbootstate=orange
androidboot.vbmeta.device_state=unlocked
androidboot.veritymode=enforcing
"""


def read(path):
    with open(path, "rb") as f:
        return f.read()


def text(data):
    return data.split(b"\0")[0].decode()


# ---- The bootloader's package ----

def package(path):
    """The files in it: (name, product) -> contents."""
    data = read(path)
    magic, version, header, entry = struct.unpack_from("<4s3I", data)
    if magic != b"FBPK" or version != 2:
        raise SystemExit(f"{path}: not a package of this kind")
    files = {}
    for i in range(struct.unpack_from("<I", data, 0x68)[0]):
        _, name, product, offset, size = struct.unpack_from("<I36s40s2Q", data, header + i * entry)
        files[text(name), text(product)] = data[offset:offset + size]
    return files


def table(data):
    """A partition table in the package: (name, type, identity, size)"""
    for i in range(struct.unpack_from("<I", data, 16)[0]):
        entry = data[64 + 136 * i:][:136]
        yield (text(entry[12:48]), uuid.UUID(text(entry[48:85])), uuid.UUID(text(entry[85:122])),
               struct.unpack_from("<Q", entry)[0])


# ---- The disk ----

def write_disk(path, partitions):
    """partitions: (name, type, identity, size, contents: a path, bytes or None)"""
    entries, places, at = b"", [], MIB
    for name, kind, identity, size, contents in partitions:
        size = (size + BLOCK - 1) // BLOCK * BLOCK
        entries += struct.pack("<16s16s3Q72s", kind.bytes_le, identity.bytes_le, at // BLOCK,
                               (at + size) // BLOCK - 1, 0, name.encode("utf-16le"))
        places.append((name, at, size, contents))
        at = (at + size + MIB - 1) // MIB * MIB
    entries = entries.ljust(128 * 128, b"\0")
    length = len(entries) // BLOCK
    total = at // BLOCK + 256

    def header(own, other, where):
        h = struct.pack("<8s4I4Q16sQ3I", b"EFI PART", 0x10000, 92, 0, 0, own, other, 2 + length,
                        total - 2 - length, uuid.uuid5(uuid.NAMESPACE_DNS, "phone").bytes_le, where, 128, 128,
                        zlib.crc32(entries))
        return (h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]).ljust(BLOCK, b"\0")

    with open(path, "wb") as f:
        f.truncate(total * BLOCK)
        f.write(struct.pack("<446x4B4BII48xH", 0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff, 1,
                            min(total - 1, 0xffffffff), 0xaa55).ljust(BLOCK, b"\0"))
        f.write(header(1, total - 1, 2) + entries)
        f.seek((total - 1 - length) * BLOCK)
        f.write(entries + header(total - 1, 1, total - 1 - length))
        for name, offset, size, contents in places:
            if contents is None:
                continue
            if isinstance(contents, bytes):
                if len(contents) > size:
                    raise SystemExit(f"{name}: does not fit")
                f.seek(offset)
                f.write(contents)
                continue
            if os.path.getsize(contents) > size:
                raise SystemExit(f"{contents}: does not fit")
            with open(contents, "rb") as g:
                while block := g.read(MIB):
                    if block.count(0) != len(block):            # keep the file sparse
                        f.seek(offset)
                        f.write(block)
                    offset += len(block)


# ---- What the bootloader starts ----

def device_tree(vendor_kernel_boot, dtbo, scratch):
    """The tree of the chip with the board's changes."""
    data = read(vendor_kernel_boot)
    page, ramdisk = struct.unpack_from("<I", data, 12)[0], struct.unpack_from("<I", data, 24)[0]
    header = struct.unpack_from("<I", data, 28 + 2048 + 20)[0]

    def pages(n):
        return (n + page - 1) // page * page
    at = pages(header) + pages(ramdisk)
    end = at + struct.unpack_from("<I", data, 28 + 2048 + 24)[0]
    while at < end:                     # the last is for the newest revision of the chip
        chip = data[at:at + struct.unpack_from(">I", data, at + 4)[0]]
        at += len(chip)
    data = read(dtbo)
    size, count, start = struct.unpack_from(">3I", data, 12)
    for i in range(count):
        length, at, identity, revision = struct.unpack_from(">4I", data, start + i * size)
        if (identity, revision) == BOARD:
            break
    else:
        raise SystemExit(f"{dtbo}: nothing for this board")
    base, overlay, both = (os.path.join(scratch, n) for n in ("chip.dtb", "board.dtbo", "phone.dtb"))
    for path, contents in ((base, chip), (overlay, data[at:at + length])):
        with open(path, "wb") as f:
            f.write(contents)
    subprocess.run(["fdtoverlay", "-i", base, "-o", both, overlay], check=True)
    return read(both)


def raw_super(directory, scratch):
    """The super partition in one piece."""
    whole = os.path.join(directory, "super.raw")
    if os.path.exists(whole):
        return whole
    parts = sorted(glob.glob(os.path.join(directory, "super_*.img")),
                   key=lambda p: int(os.path.basename(p)[6:-4]))
    if not parts:
        raise SystemExit(f"{directory}: no super_1.img and so on")
    whole = os.path.join(scratch, "super.raw")
    subprocess.run(["simg2img", *parts, whole], check=True)
    return whole


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("directory")
    parser.add_argument("output")
    parser.add_argument("--data", type=int, default=16, metavar="GB", help="size of the user's data (16)")
    parser.add_argument("--setting", action="append", default=[], metavar="NAME=VALUE",
                        help="tell Android this too (androidboot...)")
    parser.add_argument("--keep", action="store_true", help="leave the storage as it is; write only the rest")
    args = parser.parse_args()
    os.makedirs(args.output, exist_ok=True)

    def image(name):
        return os.path.join(args.directory, name + ".img")

    def save(name, data):
        with open(os.path.join(args.output, name), "wb") as f:
            f.write(data)

    loaders = glob.glob(image("bootloader-*"))
    if len(loaders) != 1:
        raise SystemExit(f"{args.directory}: no bootloader-*.img, or several")
    loader = package(loaders[0])

    kernel, _ = boot_image(image("boot"))
    if kernel[:4] == b"\x02\x21\x4c\x18":
        kernel = subprocess.run(["lz4", "-d", "-c"], input=kernel, check=True, stdout=subprocess.PIPE).stdout
    save("Image", kernel)

    ramdisk, settings, cmdline = b"", [], ""
    for name in ("vendor_boot", "vendor_kernel_boot"):
        r, s, c = vendor_boot_image(image(name))
        ramdisk, settings, cmdline = ramdisk + r, settings + s.rstrip("\0").splitlines(), f"{cmdline} {c}"
    ramdisk += boot_image(image("init_boot"))[1]
    # The kernel ignores all of them if one is there twice.
    settings = dict(s.split("=", 1) for s in settings + SETTINGS.splitlines() + args.setting if s.strip())
    config = bootconfig("".join(f"{name}={value}\n" for name, value in settings.items()))
    save("ramdisk.img", ramdisk + b"\0" * (-len(ramdisk) % 4) + config)

    with tempfile.TemporaryDirectory(dir=args.output) as scratch:
        tree = device_tree(image("vendor_kernel_boot"), image("dtbo"), scratch)
        save("phone.dtb", tree)
        # The tree's own command line comes first; its place is "bootargs" in "chosen".
        own = subprocess.run(["fdtget", os.path.join(args.output, "phone.dtb"), "/chosen", "bootargs"],
                             check=True, stdout=subprocess.PIPE, text=True).stdout.strip()
        save("cmdline", f"{own} {' '.join(cmdline.split())}\n".encode())

        if args.keep:
            return
        contents = {f"{n}_a": image(n) for n in
                    ("boot", "init_boot", "vendor_boot", "vendor_kernel_boot", "dtbo", "pvmfw", "vbmeta")}
        contents.update({f"{name}_a": data for (name, _), data in loader.items()})
        contents["super"] = raw_super(args.directory, scratch)
        partitions = []
        # The phone has these on four units. Android looks for them by name only.
        for i, product in enumerate(("default", "default", "default", "")):
            for name, kind, identity, size in table(loader[f"partition:{i}", product]):
                if name == "userdata":
                    size = args.data << 30
                partitions.append((name, kind, identity, size, contents.get(name)))
        partitions.sort(key=lambda p: p[0] == "userdata")       # the last, as it can grow
        write_disk(os.path.join(args.output, "disk.img"), partitions)
        # What the emulator keeps of the phone's other memories belongs to the old one.
        for name in ("disk.img.rpmb", "disk.img.titan"):
            if os.path.exists(os.path.join(args.output, name)):
                os.remove(os.path.join(args.output, name))


if __name__ == "__main__":
    main()
