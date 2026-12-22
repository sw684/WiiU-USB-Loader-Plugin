// A WUA as one file ("Game.wua") or split into chunks for FAT32 ("Game.wua/00", "Game.wua/01", ...), read with stdio.
// Chunks are joined in name order; each may have any size (the split tool makes all but the last 4 GiB - 64 KiB).
#pragma once

#include <stdint.h>
#include <stdio.h>
#ifdef __WIIU__
#include "fat_direct.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define WUA_MAX_CHUNKS 100

typedef struct {
    FILE *f[WUA_MAX_CHUNKS];
    uint64_t start[WUA_MAX_CHUNKS + 1]; // start[i]: offset of chunk i in the joined archive; start[count] = total
    int count;
    uint64_t total;
#ifdef __WIIU__
    FatMap map[WUA_MAX_CHUNKS]; // fast seeks in the chunks (count 0: libfat's own seek)
    int mapped;                 // how many chunks have a map
#endif
} WuaSource;

#ifdef __WIIU__
extern int gWuaDirectReads; // 1 (default): map chunks on open for fast seeks; 0: libfat's own seeks
#endif

// path: a .wua file or a folder of chunks. Returns 0 on success; on failure writes the reason to err.
int wuaSourceOpen(WuaSource *s, const char *path, char *err, size_t errSize);
void wuaSourceClose(WuaSource *s);
int wuaSourceRead(void *user, uint64_t offset, void *buf, uint32_t size); // a WuaReadFn

#ifdef __cplusplus
}
#endif
