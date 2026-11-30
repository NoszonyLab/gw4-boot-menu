#!/usr/bin/env bash
# End-to-end tests in qemu. Needs out/Image (tests/kernel.sh), qemu-system-aarch64,
# e2fsprogs and sgdisk.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
img=${BUILD_IMAGE:-localhost/gw4-bootmenu-build}
[[ -f $root/out/Image ]] || { echo "no out/Image (run tests/kernel.sh <linux-4.19.y>)"; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
podman image exists "$img" || podman build -t "$img" "$root/tests"
# the keyboard of qemu has no KEY_APPSELECT
podman run --rm -v "$root:/w:z" -w /w/src "$img" bash -euc '
    d=-DMENU_KEY_NEXT=KEY_F1
    make -s CPPFLAGS="$d" OUT=../out/qemu/bootmenu
    make -s CPPFLAGS="$d -DFAULT_HANG" OUT=../out/qemu/bootmenu-hang
    make -s CPPFLAGS="$d -DFAULT_SEGV" OUT=../out/qemu/bootmenu-segv
    make -s CPPFLAGS="$d -DFAULT_PID1" OUT=../out/qemu/bootmenu-pid1
    make -s CPPFLAGS="$d -DFAULT_POWER" OUT=../out/qemu/bootmenu-power
    make -s CPPFLAGS="$d -DFAULT_CACHE=0" OUT=../out/qemu/bootmenu-cache
    make -s CPPFLAGS="$d -DFAULT_CACHE=1" OUT=../out/qemu/bootmenu-cache-write
    make -s CPPFLAGS="$d -DFAULT_SAVE" OUT=../out/qemu/bootmenu-save
    make -s CPPFLAGS="$d -DRTC=\\\"/none\\\"" OUT=../out/qemu/bootmenu-rtc
    arm-linux-gnueabi-gcc -O1 -Wall -Wextra -static -s -o ../out/qemu/stub ../tests/stub.c'
cp "$root/out/Image" "$root/out/qemu/Image"
python3 -I "$root/tests/qemu.py" "$root/out/qemu" "$tmp"
