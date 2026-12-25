#!/bin/sh
# Download Android for AOSP's virtual phone (Cuttlefish) from Android's public build
# server, and make a bootable disk of it. Needs curl, unzip and what tools/android.py needs.
# Usage: tools/get-android.sh OUTPUT_DIR   (writes Image, ramdisk.img, disk.img and cmdline)
# With SYSTEM=DIR, the unpacked partition images of a phone, that phone's system is used instead.
# Keep the files out of this repository; images/ is ignored by git.
set -eu
BUILD=${BUILD:-17174557}        # Android 17, with Linux 6.18
target=aosp_cf_arm64_only_phone
base=https://ci.android.com/builds/submitted/$BUILD/$target-userdebug/latest/raw
here=$(cd "$(dirname "$0")" && pwd)
system=${SYSTEM:+$(realpath "$SYSTEM")}
mkdir -p "$1/unpacked"
cd "$1"
[ -f "$BUILD.zip" ] || {
    curl -fL "$base/$target-img-$BUILD.zip" -o "$BUILD.zip.part"
    mv "$BUILD.zip.part" "$BUILD.zip"
}
unzip -oq "$BUILD.zip" -d unpacked
python3 -I "$here/android.py" unpacked . ${system:+--system "$system"} > cmdline
rm -r unpacked
ls -las Image ramdisk.img disk.img cmdline
