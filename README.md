# Boot menu for the Galaxy Watch 4

A menu at power-on that starts One UI or a system in a DSU slot, such as Wear OS from the Pixel Watch or
AsteroidOS, on a Samsung Galaxy Watch 4 (SM-R870).

![The menu: One UI, Pixel (Wear OS), AsteroidOS](docs/menu.png)

- lower button: next entry, upper button: start it
- upper button held for a second: make the entry the default (the dot)
- no button for 5 seconds starts the default, at first One UI
- anything that goes wrong starts One UI, and so does the timeout after a failed start of the default; the bottom
  line says why
- a system other than One UI starts once, the next restart is back in the menu

## Requirements

- A Samsung Galaxy Watch 4 (SM-R870) with Magisk on One UI 6 and a kernel from
  [gw4-kernel-4.19](https://github.com/NoszonyLab/gw4-kernel-4.19), as set up by
  [gw4-oneui6-downgrade](https://github.com/NoszonyLab/gw4-oneui6-downgrade). AsteroidOS needs the kernel of the
  branch `r870-asteroid-bl2`, which also runs One UI.
- The systems to start in DSU slots; slots without a system are not in the menu.
- A way back: [galaxy-watch-wifi-recovery](https://github.com/NoszonyLab/galaxy-watch-wifi-recovery) on the
  recovery partition, and the current boot image on the computer.

## Install

```sh
./build.sh program
./build.sh insert boot.img boot-menu.img
adb push boot-menu.img /data/local/tmp/
adb shell "su -c 'dd if=/data/local/tmp/boot-menu.img of=/dev/block/by-name/boot bs=1M conv=fsync'"
```

To update Magisk in the boot image, remove the menu first (`./build.sh remove boot-menu.img boot.img`) and
insert it again afterwards.

## How it works

The menu is the first program in the boot ramdisk. It puts the real `/init`, which it has kept, back before it
does anything else, and starts it afterwards: whatever the menu does or fails to do, the watch boots as it
always did. The menu itself runs in a child process that is killed if it hangs.

A chosen slot is armed through the files that `gsi_tool` uses in `/metadata`. The one that decides is written
last, so a power loss in between ends in One UI. Nothing else in `/metadata` is touched.

The default is in the file `bootmenu` on the cache partition; if it is damaged or unreadable, that means One UI.
Before a timeout starts another system than One UI, the menu notes the time there. The next menu takes the start
as failed if less than 3 minutes went by, or less than 30 after a crash (the bootloader says why the watch
started), or if the clock cannot tell. The started system does not have to report anything.

In recovery and charging mode, and when a one-shot boot is armed already, there is no menu.

## Build

Needs podman (or `CC=aarch64-linux-gnu-gcc`), `cpio`, `gzip`, Python 3 and the x86_64 `magiskboot` from a
Magisk APK, in `tools/` or as `MAGISKBOOT`. `./build.sh test` runs the tests on the computer; those in qemu
need a kernel from `tests/kernel.sh <linux-4.19.y source>`.

## License

GPL-2.0-or-later, see [`LICENSE.md`](LICENSE.md).
