#!/bin/sh
# Build the guest used by milestone M5: an arm64 kernel and a BusyBox initramfs.
# Usage: tools/build-linux.sh OUTPUT_DIR   (writes OUTPUT_DIR/Image and initramfs.gz)
set -eu
KVER=${KVER:-6.12.81}
ALPINE=${ALPINE:-latest-stable}
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"
out=$(cd "$1" && pwd)
cd "$out"

mirror=https://cdn.kernel.org/pub/linux/kernel/v${KVER%%.*}.x
[ -f "linux-$KVER.tar.xz" ] || curl -fsSLO "$mirror/linux-$KVER.tar.xz"
curl -fsSL "$mirror/sha256sums.asc" | grep " linux-$KVER.tar.xz\$" | sha256sum -c -
[ -d "linux-$KVER" ] || tar xf "linux-$KVER.tar.xz"
cd "linux-$KVER"
# Room for all serial ports of Android's virtual phone; its own kernel has that too.
sed -i -E 's/^(#define (MAX_NR_HVC_CONSOLES|HVC_ALLOC_TTY_ADAPTERS)).*/\1 32/' drivers/tty/hvc/hvc_console.h
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
make -s allnoconfig
scripts/kconfig/merge_config.sh -m .config "$here/linux.config" >/dev/null
make -s olddefconfig
make -s -j"$(nproc)" Image
cp arch/arm64/boot/Image vmlinux System.map "$out/"
cd "$out"

url=https://dl-cdn.alpinelinux.org/alpine/$ALPINE/releases/aarch64
curl -fsSL "$url/latest-releases.yaml" -o releases.yaml
tarball=$(sed -n 's/^ *file: \(alpine-minirootfs-.*\.tar\.gz\)$/\1/p' releases.yaml | head -1)
[ -f "$tarball" ] || curl -fsSLO "$url/$tarball"
curl -fsSL "$url/$tarball.sha256" | sha256sum -c -
rm -rf root && mkdir root
tar xf "$tarball" -C root
cat > root/init <<'INIT'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs dev /dev 2>/dev/null || {     # Android kernels have none
    mount -t tmpfs dev /dev
    mknod /dev/console c 5 1
    exec </dev/console >/dev/console 2>&1
    mdev -s
}
tty=$(awk '{ print $NF }' /sys/class/tty/console/active)
echo "Tensor G6 emulator: $(uname -srm), $(grep -c ^processor /proc/cpuinfo) cores"
[ -x /autorun ] && /autorun
exec setsid sh -c "exec sh </dev/$tty >/dev/$tty 2>&1"
INIT
chmod +x root/init
(cd root && find . | cpio -o -H newc -R 0:0 --quiet | gzip -9) > initramfs.gz
ls -la Image initramfs.gz
