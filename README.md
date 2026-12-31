# WiiU USB Loader plugin

> [!WARNING]
> **Proof of concept: use at your own risk.** Provided as-is, without warranty of any kind (see [LICENSE](LICENSE)),
> and **no support is provided**. It patches the console's system software while it runs, so it can crash games or
> the console, or cause data loss. Make backups.
>
> **AI disclosure:** the code was written by an AI (Anthropic's Claude). `libfat/` is an existing library with
> AI-written patches ([libfat/README.md](libfat/README.md)).

> [!NOTE]
> This is the `stroopwafel` branch: the plugin that's inside the [one-file version for Stroopwafel](https://github.com/sw684/WiiU-USB-Loader-Stroopwafel). The version for
> Aroma only is on the [`main` branch](https://github.com/sw684/WiiU-USB-Loader-Plugin/tree/main).

The Aroma plugin of [WiiU USB Loader](https://github.com/sw684/WiiU-USB-Loader): it gives the running game its files
from the USB drive (FAT32 or NTFS). It needs the [app](https://github.com/sw684/WiiU-USB-Loader); see the
[app's README](https://github.com/sw684/WiiU-USB-Loader#installation) for the full setup.

## Installation

You don't need this file if you use the loader's one-file version for Stroopwafel (`5usbldr.ipx`), which has it inside.

Unzip `WiiUUSBLoader-Plugin-<version>.zip` from the [releases](https://github.com/sw684/WiiU-USB-Loader-Plugin/releases)
to the root of the SD card (it goes to `wiiu/environments/aroma/plugins/`), then power the console fully off and on.

## What it does

Only when the app has started a game (it leaves a note, in memory or in `sd:/wiiu/usbloader/pending.txt`); other titles are left alone:

- mounts the USB drive chosen in the app, in its own sector size, 512 or 4096 bytes (`src/usb_disc.c`,
  `src/usb_partition.c`): FAT32 with libfat, NTFS with a read-only reader (`src/ntfs.c`, `src/ntfs_dev.c`);
- redirects through [ContentRedirectionModule](https://github.com/wiiu-env/ContentRedirectionModule):
  `/vol/content` to the game's `content/` (with `update/content` on top), the DLC to `dlc/content`, and
  `/vol/save` to `sd:/wiiu/usbloader/saves/<title id>`;
- for a game in a `.wua` file (also in `usb:/wiiu/games/`), reads those files straight from the archive (`src/wua_device.cpp`, `wua/`),
  and decompresses big reads in the processor's spare time (`src/decode_workers.cpp`);
- keeps the game's background reads in a waiting line, as ContentRedirectionModule only has room for 64 (`src/read_queue.cpp`);
- reports the DLC as installed and owned (`src/aoc_hooks.cpp`);
- fixes save calls that redirected saves get wrong (`src/freespace_hook.cpp`);
- fixes paths and calls that ContentRedirectionModule handles differently from the console (`src/cwd_fix.cpp`, `src/exit_guard.cpp`);
- lets a game start itself again, for example for multiplayer (`src/relaunch.cpp`; needs the Stroopwafel plugin);
- after the game exits, cancels its late file calls on USB files, which would otherwise crash with error 150-3039
  (`src/exit_guard.cpp`).

`debug/` holds diagnostic sources that aren't built by default.

## Building

You need [devkitPro](https://devkitpro.org/wiki/Getting_Started) and four Aroma libraries built from source.

1. **Install devkitPro.**
   - Windows: run the [devkitPro installer](https://github.com/devkitPro/installer/releases) and select Wii U
     development. Run the commands below in the **devkitPro MSYS2** shell it installs.
   - Linux / macOS: install [devkitPro pacman](https://devkitpro.org/wiki/devkitPro_pacman), use `sudo dkp-pacman`
     where it says `pacman` below, then open a new shell.
2. **Install the packages:**
   ```
   pacman -S --needed git wiiu-dev
   ```
3. **Build and install the Aroma libraries** (not in pacman):
   ```
   for r in WiiUModuleSystem WiiUPluginSystem libmocha libcontentredirection; do
     git clone --depth 1 https://github.com/wiiu-env/$r.git
     (cd $r && make && make install)
   done
   ```
   On Linux / macOS, use `sudo -E make install` if `/opt/devkitpro` isn't writable.
4. **Build the plugin:**
   ```
   git clone -b stroopwafel https://github.com/sw684/WiiU-USB-Loader-Plugin.git
   cd WiiU-USB-Loader-Plugin && make
   ```
   This produces `WiiUUSBLoader.wps`. `libfat/` is built by the Makefile.

With Docker instead: `docker build . -t wiiuusbloader-plugin-builder`, then
`docker run --rm -v ${PWD}:/project wiiuusbloader-plugin-builder make`.

## License

GPL-3.0, see [LICENSE](LICENSE). `libfat/` keeps its own BSD-style license; the zstd decoder in `wua/` is under
[zstd's BSD license](wua/zstd-LICENSE).
