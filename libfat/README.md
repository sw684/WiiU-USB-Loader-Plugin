# libfat (patched copy)

From [wiiu-env/libfat](https://github.com/wiiu-env/libfat) (commit `6517ae0`, "Add initial Wii U support"),
built automatically by the top-level Makefile. Changes for WiiU USB Loader:

- `source/cache.c`, `source/cache.h`: reads of whole sectors skip the 32 KiB cache pages and go to the drive in
  one request (USB requests cost ~3 ms each, so this is 3-4x faster for game data). Reads into a buffer that isn't
  64-byte aligned go through a 1 MiB aligned bounce buffer instead of libmocha's per-read allocation.
- `source/mem_allocate.h`: `_FAT_mem_align` returns 64-byte aligned memory on Wii U (IOS needs it for USB reads).
- `include/iosuhax_disc_interface.h`: maps the libiosuhax disc interface names to libmocha's.

libfat is by Michael "Chishm" Chisholm and contributors, under the BSD-style license in each source file's header.
