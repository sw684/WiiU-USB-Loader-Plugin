// Wii U only: fast seeks in big files on the libfat USB drive. libfat's own seek walks the FAT cluster chain from the
// start of the file (or from the current position), which made every random read in a 4 GiB WUA chunk cost ~40 ms.
// A FatMap holds the file's runs of sectors (fatFileExtents, read once). A read that jumps goes straight to the
// sectors (fatMapRead); a read that continues the previous one goes through libfat, positioned with fatMapSeek.
// Read-only: the file must not change while mapped.
#pragma once

#include <fat.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    FAT_EXTENT *ext;
    int count;
    void *fileStruct; // libfat's struct of the open file
    uint32_t bps;     // bytes per sector
    const DISC_INTERFACE *disc;
    uint64_t size;
    uint64_t lastEnd; // where the previous read of this file ended (callers keep it; see fatMapRead)
} FatMap;

// Allocates (main thread). Returns 0, or -1 (then seek with libfat as usual).
int fatMapInit(FatMap *m, void *fileStruct, uint64_t size);
void fatMapFree(FatMap *m);
// Sets the file's read position. Returns 0, or -1 (then seek with libfat).
int fatMapSeek(FatMap *m, uint64_t offset);
// Reads straight from the sectors: one USB request for a small random read, where libfat reads the partial sectors
// at both ends through its 32 KiB cache pages (3 requests: 54 vs 88 small files/s). For a read that continues the
// previous one, libfat (after fatMapSeek) is faster (24.8 vs 21.6 MB/s), so callers use this only when
// offset != m->lastEnd. Not thread-safe (one bounce buffer): callers lock. Returns 0 on success.
int fatMapRead(FatMap *m, uint64_t offset, void *buf, uint32_t size);

#ifdef __cplusplus
}
#endif
