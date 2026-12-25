#!/bin/sh
# Download the Pixel 11 kernel (GPL-2.0) and Tensor G6 device tree that GrapheneOS
# publishes, built from Google's sources. Needs lz4.
# Usage: tools/get-pixel-kernel.sh OUTPUT_DIR   (writes Image, malibu-b0.dtb and *.ko)
# Keep the files out of this repository; images/ is ignored by git.
set -eu
REF=${REF:-17-qpr2}
base=https://raw.githubusercontent.com/GrapheneOS/device_google_spacecraft-kernels_6.18/$REF/grapheneos/spacecraft
mkdir -p "$1"
cd "$1"
curl -fsSLO "$base/malibu-b0.dtb"
curl -fsSLO "$base/Image.lz4"
lz4 -dqf Image.lz4 Image
# Drivers for the emulated disk, in the order to load them in.
for module in virtio_pci_legacy_dev virtio_pci_modern_dev virtio_pci virtio_blk; do
    curl -fsSLO "$base/$module.ko"
done
ls -la Image malibu-b0.dtb ./*.ko
