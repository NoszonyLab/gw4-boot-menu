#!/usr/bin/env bash
# Tests of the parts that run on the PC, with the address and undefined
# behaviour sanitizers of the build container. Screenshots go to out/.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
img=${BUILD_IMAGE:-localhost/gw4-bootmenu-build}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
mkdir -p "$root/out"
podman image exists "$img" || podman build -t "$img" "$root/tests"
podman run --rm -v "$root:/w:ro,z" -v "$tmp:/t:z" "$img" bash -euc '
    for t in state menu supervise; do
        gcc -g -O1 -Wall -Wextra -std=gnu11 -fsanitize=address,undefined \
            -fno-sanitize-recover=all -DTESTING -o /tmp/test_$t /w/tests/test_$t.c /w/src/$t.c
    done
    /tmp/test_state /tmp
    /tmp/test_menu /t
    /tmp/test_supervise'
for s in menu menu-selected; do
    python3 -I "$root/tests/topng.py" "$tmp/$s.raw" 450 450 "$root/out/$s.png" round
done
echo "screenshots: $root/out/menu.png $root/out/menu-selected.png"
