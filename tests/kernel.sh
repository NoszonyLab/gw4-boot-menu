#!/usr/bin/env bash
# Builds the kernel of the qemu tests from a Linux 4.19 source tree.
#   tests/kernel.sh <linux-4.19.y>    -> out/Image
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
src=$(realpath "${1:?Linux source directory}")
img=${BUILD_IMAGE:-localhost/gw4-bootmenu-build}
podman image exists "$img" || podman build -t "$img" "$root/tests"
mkdir -p "$root/out/kbuild"
podman run --rm -v "$src:/src:z" -v "$root:/w:z" "$img" bash -euc '
    cd /src
    export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- KBUILD_OUTPUT=/w/out/kbuild
    make -s allnoconfig
    cat /w/tests/kernel.config >> $KBUILD_OUTPUT/.config
    make -s olddefconfig
    make -s -j$(nproc) Image
    cp $KBUILD_OUTPUT/arch/arm64/boot/Image /w/out/Image'
