#!/usr/bin/env bash
# Boot menu for the Galaxy Watch 4 (SM-R870). See README.md.
#
#   ./build.sh program                    src -> out/bootmenu (static aarch64)
#   ./build.sh insert <boot.img> <out>    boot image with the menu
#   ./build.sh remove <boot.img> <out>    boot image without it
#   ./build.sh test                       host and qemu tests
#
# CC or a podman image with aarch64-linux-gnu-gcc (BUILD_IMAGE, built from
# tests/Containerfile if it does not exist) compiles. MAGISKBOOT points at an
# x86_64 magiskboot (default: tools/magiskboot).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
MAGISKBOOT=${MAGISKBOOT:-$here/tools/magiskboot}
BUILD_IMAGE=${BUILD_IMAGE:-localhost/gw4-bootmenu-build}
SIZE_BOOT=37748736   # boot partition of the SM-R870
DIR=.bootmenu        # in the ramdisk, see src/init.c

die() { echo "error: $*" >&2; exit 1; }

# make in the container, or with the local compiler if CC is set
run_make() {
    if [[ -n ${CC:-} ]]; then
        (cd "$here/src" && make CC="$CC" "$@")
    else
        podman image exists "$BUILD_IMAGE" || podman build -t "$BUILD_IMAGE" "$here/tests"
        podman run --rm -v "$here:/w:z" -w /w/src "$BUILD_IMAGE" make "$@"
    fi
}

cmd_program() { run_make; }

# unpack <image> <dir>: kernel, dtb and ramdisk.raw
unpack() {
    mkdir -p "$2"
    (cd "$2" && "$MAGISKBOOT" unpack -n -h "$1" >/dev/null 2>&1) || die "cannot unpack $1"
    gzip -t "$2/ramdisk.cpio" 2>/dev/null || die "$1: expected a gzip ramdisk"
    gzip -dc "$2/ramdisk.cpio" > "$2/ramdisk.raw"
}

edit() { (cd "$1" && "$MAGISKBOOT" cpio ramdisk.raw "${@:2}" >/dev/null 2>&1) || die "cpio failed"; }
has() { (cd "$1" && "$MAGISKBOOT" cpio ramdisk.raw "exists $2" >/dev/null 2>&1); }
get() { edit "$1" "extract $2 $3"; }

# repack <source image> <dir with the new ramdisk.raw> <output>, with checks
repack() {
    local src=$1 dir=$2 dst=$3 f
    gzip -9 -n -c "$dir/ramdisk.raw" > "$dir/ramdisk.cpio"
    (cd "$dir" && "$MAGISKBOOT" repack -n "$src" "$dst.tmp" >/dev/null 2>&1) || die "repack failed"
    [[ $(stat -c %s "$dst.tmp") -le $SIZE_BOOT ]] || { rm "$dst.tmp"; die "larger than the boot partition"; }
    truncate -s "$SIZE_BOOT" "$dst.tmp"
    unpack "$dst.tmp" "$dir/check"
    for f in kernel dtb header ramdisk.raw; do
        cmp -s "$dir/$f" "$dir/check/$f" || { rm "$dst.tmp"; die "$f differs after the repack"; }
    done
    # boot header: only the ramdisk size and the image id may differ
    python3 -I - "$src" "$dst.tmp" <<'PY' || { rm "$dst.tmp"; die "boot header changed"; }
import sys
def head(p):
    b = bytearray(open(p, 'rb').read(1660))
    b[16:20] = bytes(4)      # ramdisk_size
    b[576:608] = bytes(32)   # id
    return b
sys.exit(head(sys.argv[1]) != head(sys.argv[2]))
PY
    mv "$dst.tmp" "$dst"
    echo "$dst: kernel, DTB and header of the base image, $(stat -c %s "$dir/ramdisk.cpio") bytes of ramdisk"
}

list() { cpio -itv < "$1" 2>/dev/null | awk '{ $2 = ""; print }' | sort -k8; }

cmd_insert() {
    local src dst prog=$here/out/bootmenu
    src=$(realpath "${1:?boot.img}") dst=$(realpath -m "${2:?output}")
    [[ $src != "$dst" ]] || die "the output would overwrite the input"
    [[ -f $prog ]] || cmd_program
    tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
    unpack "$src" "$tmp"
    ! has "$tmp" "$DIR/init" || die "$src has the menu already"
    cp "$tmp/ramdisk.raw" "$tmp/before"
    get "$tmp" init init.before
    edit "$tmp" "mkdir 700 $DIR" "mv init $DIR/init" "add 750 init $prog"
    get "$tmp" "$DIR/init" init.after
    get "$tmp" init init.menu
    cmp "$tmp/init.before" "$tmp/init.after" || die "the previous init changed"
    cmp "$prog" "$tmp/init.menu" || die "the program changed"
    repack "$src" "$tmp" "$dst"
    echo "ramdisk:"
    diff <(list "$tmp/before") <(list "$tmp/ramdisk.raw") || true
}

cmd_remove() {
    local src dst
    src=$(realpath "${1:?boot.img}") dst=$(realpath -m "${2:?output}")
    [[ $src != "$dst" ]] || die "the output would overwrite the input"
    tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
    unpack "$src" "$tmp"
    has "$tmp" "$DIR/init" || die "$src does not have the menu"
    edit "$tmp" "rm init" "mv $DIR/init init" "rm -r $DIR"
    repack "$src" "$tmp" "$dst"
}

cmd_test() { "$here/tests/host.sh" && "$here/tests/qemu.sh"; }

case ${1:-} in
    program) cmd_program ;;
    insert|remove)
        [[ -x $MAGISKBOOT ]] || die "magiskboot not found at $MAGISKBOOT"
        "cmd_$1" "${@:2}" ;;
    test) cmd_test ;;
    *) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
