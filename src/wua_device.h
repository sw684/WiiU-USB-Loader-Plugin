#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/iosupport.h>

#define WUA_DEV "wualdr"

// Opens the WUA at fatPath (a file, or a folder of chunks 00, 01, ...) through libfat's devoptab `fat`, and prepares
// the read-only device WUA_DEV for it. Main thread only.
bool wuaDeviceOpen(const devoptab_t *fat, const char *fatPath, char *err, size_t errSize);
const devoptab_t *wuaDeviceTab(); // for ContentRedirection_AddDevice
bool wuaDeviceIsDir(const char *path); // path inside the archive
// Listings of folders under base leave out what the same folder under update also has (paths inside the archive), so
// that merging the two never lists a name twice: see the note at setUp's update layer in main.cpp.
void wuaDeviceSetMerge(const char *base, const char *update);
void wuaDeviceStats(uint64_t *blocks, uint64_t *reads, uint64_t *rawBytes);
int wuaDeviceMappedChunks(int *total); // chunks with fast seeks (sector map)
void wuaDeviceReadAheadStats(bool *on, uint64_t *fromBuffer, uint64_t *direct, uint64_t *readAhead);
void wuaDeviceClose(); // after the device is removed from ContentRedirection
