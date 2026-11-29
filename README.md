# Boot menu for the Galaxy Watch 4

A menu at power-on that chooses between One UI and the systems installed in DSU
slots (Pixel Wear OS in `dsu`, AsteroidOS in `asteroid`) on a Samsung Galaxy
Watch 4 (SM-R870). It is a small static program that runs as `/init` of the boot
ramdisk, before Magisk and Android.

- Lower key: next entry. Upper key: start the highlighted entry.
- Without a key for 5 seconds, and 20 seconds after the menu appeared at the
  latest, One UI starts.
- A system other than One UI is started once, like `gsi_tool enable -s -d <slot>`
  does it. The next restart shows the menu again and goes to One UI by default.
- Only slots with `/metadata/gsi/dsu/<slot>/lp_metadata` are in the menu. With no
  such slot, in recovery, in charger mode, and when a DSU boot is armed
  already (`svc power reboot dsu`), there is no menu.
- Anything that goes wrong ends in a normal boot of One UI.

## How it works

The previous `/init` (`magiskinit`) is kept in `/.bootmenu/init`. The program puts
it back first. At the end it removes `/.bootmenu`, leaves nothing mounted, and executes /init with
the same arguments and environment.

The menu runs in a child process. PID 1 waits for it, kills it after a deadline,
and arms the chosen slot only if it ended with a valid answer. `/metadata` is
mounted read-only to find the slots and read-write only to arm one; the only files
written are `install_status`, `active` and `one_shot_boot` in
`/metadata/gsi/dsu`, `install_status` last. A file system with recorded errors is
not touched. Messages go to the kernel log (`dmesg | grep bootmenu`).

The kernel turns the panel off whenever an open framebuffer file goes away. After a
menu a process named `bootmenu-hold` therefore stays until shutdown and holds it, so
"Starting ..." is on the screen until the boot animation. If it is killed, the screen
goes off once and comes back with the next wake.

## Build

Needs podman (or `CC=aarch64-linux-gnu-gcc`), `cpio`, `gzip`, Python 3 and
`magiskboot` (x86_64, in `tools/` or `MAGISKBOOT`).

```sh
./build.sh program
./build.sh insert boot.img boot-menu.img
./build.sh remove boot-menu.img boot.img
```

`insert` replaces `/init` and moves the old one; kernel, DTB, header and the rest of
the ramdisk stay. Remove the menu before updating Magisk in the image, and insert it
again afterwards.

`./build.sh test` runs the tests on the PC; for the end-to-end ones in qemu, build
a kernel with `tests/kernel.sh <linux-4.19.y source>` first.

## License

GPL-2.0-or-later, see `LICENSE.md`.
