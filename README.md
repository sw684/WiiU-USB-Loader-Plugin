# WiiU USB Loader plugin

> [!WARNING]
> **Proof of concept.** This is an experimental project, provided **as-is, without warranty of any kind**, express or
> implied (see the [LICENSE](LICENSE)). It patches the console's system software while it runs. Use it at your own
> risk, and keep backups of your saves.
>
> **AI disclosure:** the code in this repository was written by an AI (Anthropic's Claude), under the direction of
> and tested by [@sw684](https://github.com/sw684). The exception is `libfat/`, an existing library by its authors with
> AI-written patches (see [libfat/README.md](libfat/README.md)).

The Aroma plugin of [WiiU USB Loader](https://github.com/sw684/WiiU-USB-Loader), which runs Wii U games (with their
updates and DLC) from a FAT32 USB drive. It gives the running game its files from the drive. On its own it does
nothing: it needs the [WiiU USB Loader app](https://github.com/sw684/WiiU-USB-Loader) and the
[Mocha fork](https://github.com/sw684/MochaPayload).

## Installation

1. Download `WiiUUSBLoader-Plugin-<version>.zip` from the [releases](https://github.com/sw684/WiiU-USB-Loader-Plugin/releases).
2. Unzip it to the root of the SD card. This puts `WiiUUSBLoader.wps` in `sd:/wiiu/environments/aroma/plugins/`.
3. Power the console fully off and on (plugins load at boot).

See the [app's README](https://github.com/sw684/WiiU-USB-Loader#installation) for the full setup and the USB
drive layout.

## What it does

It only acts when Daily Log starts and the app has left `sd:/wiiu/usbloader/pending.txt`; every other title is left
alone. Then, for the game named there:

- mounts the USB drive with libfat through libmocha's raw USB interface (as `usbldr:`);
- through [ContentRedirectionModule](https://github.com/wiiu-env/ContentRedirectionModule):
  - `/vol/content` → `usb:/wiiu/games/<game>/content`, with `update/content` layered on top when there's an update;
  - `/vol/aoc<dlc title id>` → `usb:/wiiu/games/<game>/dlc/content`;
  - `/vol/save` → `sd:/wiiu/usbloader/saves/<title id>`;
- hooks the `AOC_*` functions of nn_aoc so the game sees the DLC as installed and owned (`src/aoc_hooks.cpp`);
- reads the USB drive in its own sector size, 512 or 4096 bytes (`src/usb_disc.c`, `src/usb_partition.c`), so
  drives with 4K sectors work, including FAT32 drives over 2 TB;
- fixes save calls that redirected saves get wrong: free space, write-with-position (`src/freespace_hook.cpp`);
- once the game has exited (its `__PPCExit`, before Aroma stops ContentRedirectionModule), completes late file calls
  on redirected files as "cancelled" instead of letting them reach the real FS, where the unknown handle is always
  fatal (error 150-3039). Games like Mario Kart 8 are still streaming a movie at that point (`src/exit_guard.cpp`).

`debug/` has diagnostic sources not built by default (file-access trace, USB hang watchdog). Rename one to `.cpp`
in `src/` to use it.

## Building

With [devkitPro](https://devkitpro.org/wiki/Getting_Started) (wut), [WiiUPluginSystem](https://github.com/wiiu-env/WiiUPluginSystem),
[libmocha](https://github.com/wiiu-env/libmocha) and [libcontentredirection](https://github.com/wiiu-env/libcontentredirection)
installed: `make`. Or with Docker:

```
docker build . -t wiiuusbloader-plugin-builder
docker run --rm -v ${PWD}:/project wiiuusbloader-plugin-builder make
```

`libfat/` is a patched copy of wiiu-env/libfat, built by the Makefile; see [libfat/README.md](libfat/README.md).
Releases are built by GitHub Actions when a tag like `v1.2.3` is pushed.

## License

GPL-3.0, see [LICENSE](LICENSE). `libfat/` keeps its own BSD-style license.
