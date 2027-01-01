# CLAUDE.md: WiiU USB Loader (plugin)

Notes for Claude Code (and humans) working on this repo. The README covers users and building; this file covers how the plugin works and what has already been learned the hard way.

## The project is three repos

| Part | Repo | Output | Installed at |
|---|---|---|---|
| App | sw684/WiiU-USB-Loader | `WiiUUSBLoader.wuhb` | `sd:/wiiu/apps/` |
| Plugin (this repo) | sw684/WiiU-USB-Loader-Plugin | `WiiUUSBLoader.wps` | `sd:/wiiu/environments/aroma/plugins/` |
| Stroopwafel plugin | sw684/WiiU-USB-Loader-Stroopwafel | `5usbldr.ipx`, with the other two inside | `sd:/wiiu/ios_plugins/` |

`main` of the app and the Aroma plugin is the version for Aroma only (v0.11.0) and stays as it is. The one-file version is on their `stroopwafel` branches. To release it: tag both `stroopwafel-v1.2.3` (a `v*` tag would publish a release there), then tag the Stroopwafel repo `v1.2.3`, whose workflow builds all three and publishes `5usbldr.ipx`.

The app adds a small piece of code to IOSU through stock Mocha (up to v0.9.2 this was a fork of Mocha, sw684/MochaPayload), tells it where the game's code is, leaves a note in the Stroopwafel plugin's memory, or without that plugin in `sd:/wiiu/usbloader/pending.txt` (line 1: game folder name, line 2: title id) and launches Daily Log. The IOSU code makes Daily Log run the game's code. This plugin does the rest at app start. See the app repo's CLAUDE.md for the full launch sequence.

Keep the version the same in all: `WUPS_PLUGIN_VERSION` in `src/main.cpp`, `APP_VERSION` in the app, `USBLDR_RELEASE` in the Stroopwafel plugin, and the release tags.

## What the plugin does

- `src/main.cpp`: at app start, takes the launch note (`takeNote`: from `/dev/usbldr`, or else `pending.txt`) (so an ordinary Daily Log start is never touched), mounts the USB partition the app chose (`drive=` on line 3; without it, the automatic choice) with libfat, or `ntfs_dev.c` for NTFS, as device `usbldr`, and adds ContentRedirection layers:
  - `/vol/content` -> `usb:/wiiu/games/<game>/content`, with `update/content` on top if present
  - DLC (`/vol/aoc<title id>`) -> `dlc/content`
  - `/vol/save` -> `sd:/wiiu/usbloader/saves/<id>`
  It also wraps libfat's devoptab with fixes ContentRedirection needs (open returns 0, errno at end of directory, no `.`/`..` entries).
- `src/wua_device.cpp`, `wua/`: a game from a `.wua` (line 3 of the note has `wua=`), in `usb:/wiiu/games/` or else the old `usb:/wiiu/wua/`. The archive is opened through libfat's devoptab and given to ContentRedirection as the read-only device `wualdr`; the layers point at `wualdr:/<title folder>/content`. Reads are serialised with an OSMutex and never allocate, so they are safe on game threads. `wua/` is identical to the app's: change both.
- `src/decode_workers.cpp`: reads of 3 or more whole WUA blocks are decompressed by three threads of priority 30 on any core. On ContentRedirection's IO thread (priority 0, pinned to the caller's core) it starved the game: DK Tropical Freeze's map, which loads whole levels in the background, went from 60 to 13-20 fps. If a batch stalls for 20 ms the threads are raised to priority 1 until it's done. Smaller reads stay on the IO thread (BotW's many small files).
- `src/read_queue.cpp`: ContentRedirectionModule has room for 64 requests per core and calls OSFatal on one more ("Message Queue for ContentRedirection IO Thread is full"); it also ignores `FSCancelCommand`. DK's map got there. Async reads wait in our own line, at most 8 or 2 MB per core are handed over, and cancelled ones are dropped. Hooked in `exit_guard.cpp`.
- `src/aoc_hooks.cpp`: the DLC isn't installed, so `nn_aoc` is hooked to list, open and report it as purchased.
- `src/freespace_hook.cpp`: free-space checks on `/vol/save` would hit Daily Log's real save area (Captain Toad: error 199-9998); they are answered for the SD card instead.
- `src/exit_guard.cpp`: when a game exits, threads still running (MK8's movie player) can call FS on ContentRedirection handles after the module has stopped. The real FS treats those handles as invalid, which is always fatal (error 150-3039 style crash). The plugin hooks `__PPCExit` (it runs before Aroma's) and completes those calls as `FS_STATUS_CANCELLED`. Before that it pauses the calling game thread for up to 3 seconds (the OS normally stops all threads within about 0.1 s), because a game may use the buffer of a cancelled read: MK8's `BackgroundLoad` thread crashed 6 ms after the guard came on. That cause is likely but not proven. The pause has been seen working since (`"BackgroundLoad": paused` in the system log, then a clean exit).
  It also suspends the threads that Nintendo's web framework leaves running (`PlatformInputAppStateListenerThread` in about 120
  eShop games, and four like it): they used freed data and crashed BLOK DROP U and Tipping Stars on exit.
  Not with `OSSuspendThread`: it waits until the thread has woken up, one after the other, while the next one crashes.
  Also in there, as ContentRedirectionModule lacks it or does it differently:
  - The callback of a close is held back until the call has returned. The module answers sooner than the real FS ever
    does, and Mario & Sonic Sochi 2014 then waited forever.
  - `FSAppendFile` on our files answers OK (it only reserves space). It went to the real FS: error 150-3039 in GAME & WARIO.
  - `FSRollbackQuota` on `/vol/save` answers OK. Not seen used by a game yet.
- `src/cwd_fix.cpp`, `cwd_path.h`: follows each FS client's current folder, and gives the module full, clean paths. It
  only compares how a path begins, so moves into a subfolder (Call of Duty: Ghosts), `..` and a leading `//` (Just Dance 4)
  missed the USB drive.
- `src/relaunch.cpp`, `relaunch_args.h`: games that start themselves again (`SYSRelaunchTitle`; Black Ops II and Ghosts for
  multiplayer, SteamWorld Collection for the picked game). The Stroopwafel plugin is told first (`IPC_USBLDR_RELAUNCH`), and
  serves the same game to that start, with the new arguments. A game may ask twice (SteamWorld): the last one counts.
- `src/client_fix.cpp`: WayForward's engine (both Shantae games) sets up its file system only if `FSGetClientNum()` is 0; in an Aroma game process plugins and modules already have FS clients, so the game skipped adding its own clients and command blocks and later crashed (Half-Genie Hero: jump to address 0 in ContentRedirection's IO thread, hang on exit; Risky's Revenge: error 150-3030). While a USB game is set up, `FSGetClientNum` counts only clients in the game's own memory.
- `src/usb_disc.*`, `usb_partition.*` and `libfat/`: identical copies of the app's. Change both repos.
- `debug/*.disabled`: tracing hooks used during development; rename to `.cpp` under `src/` to use them.

## Rules for code in this plugin

- **No logging, printf or other newlib calls on game threads** (devoptab wrappers, FS hooks, exit guard). They crashed games (newlib reent). `OSReport` is safe; `LOG()` only runs at app start and end.
- **ContentRedirectionModule's merge layer can list a name twice** (v0.2.9, `FSWrapperMergeDirsWithParent`: the
  `isMarkedAsDeleted` flag is in malloc'd memory that is never set). DK Tropical Freeze then registered all 64 levels
  twice and crashed about 18 s after launch, on some launches only. So with an update, the base content's listings leave
  out names the update's folder has: `usbDirNext` in `main.cpp`, `devDirNext` in `wua_device.cpp`.
- Don't patch `nn_save` functions: that crashed the Wii U Menu. Patch coreinit's FS functions, only in the game process, only while a game is set up.
- Everything must be undone when the game ends (layers removed, devoptab removed, USB shut down), or the next app or the Wii U Menu can crash.

## Build

```
make            # devkitPro with wiiu-dev, WiiUModuleSystem, WiiUPluginSystem, libmocha and libcontentredirection installed
```
On Windows run it from devkitPro's MSYS2 shell. `make` also builds `libfat/`. Docker: see README.
The four libraries are built from source (`make && make install` in each): github.com/wiiu-env/WiiUModuleSystem, WiiUPluginSystem, libmocha and libcontentredirection.

## PC tools

The app repo (sw684/WiiU-USB-Loader) has them in `tools/`, and its CLAUDE.md explains them:
- devkitPro's `wiiload` (comes with `wiiu-dev`) to send builds.
- `tools/udplog.py` and `tools/tcplog.py` (Python 3, standard library only) to receive the UDP and TCP logs.
- An FTP client for ftpiiu on the console.

## Testing on a console

Real hardware running Aroma only.

- **Install:** copy `WiiUUSBLoader.wps` over FTP (ftpiiu, port 21, SD card at `/fs/vol/external01/`) from the Wii U Menu (FTP is busy while a game runs), then power the console fully off and on. Sending the `.wps` with wiiload also loads it, until the next power cycle.
- **Logs:** `LOG()` goes to UDP 4405 (`udplog.py`) and to the console's OSReport log on TCP 7965 (`tcplog.py`), as `[usbloadiine plugin]` lines. Crash reports show up only in the TCP log.
- **Good regression games:** MK8 (update + DLC, quit during the intro movie to test the exit guard), Captain Toad (save free-space check), DK Tropical Freeze (memory), a DLC game such as Taiko no Tatsujin, Breath of the Wild (thousands of files per folder: loading speed), and a Shantae game (FS client count; quit to the menu too).
- After a game, check the Wii U Menu and a second game still work: most past bugs showed up on exit or on the next launch.

## Rules

- Warning text: proof of concept, no warranty, no support, can crash games or the console or cause data loss. Keep it in the README; release notes don't repeat it.
- No ROMs, title keys or links to them, in code, docs or issues.
