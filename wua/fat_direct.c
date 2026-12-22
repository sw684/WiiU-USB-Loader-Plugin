#ifdef __WIIU__
#include "fat_direct.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#define MAX_EXTENTS 8192        // a freshly copied chunk has a handful; very fragmented files fall back to libfat's seek
#define SPAN        (1024 * 1024) // largest single USB request

static uint8_t *sBounce; // SPAN bytes, 64-byte aligned (IOS)

int fatMapInit(FatMap *m, void *fileStruct, uint64_t size) {
    memset(m, 0, sizeof *m);
    if (!sBounce && !(sBounce = memalign(0x40, SPAN))) return -1;
    FAT_EXTENT *tmp = malloc(MAX_EXTENTS * sizeof(FAT_EXTENT));
    if (!tmp) return -1;
    int n = fatFileExtents(fileStruct, tmp, MAX_EXTENTS, &m->bps, &m->disc);
    if (n <= 0 || !m->disc || m->bps < 512 || SPAN % m->bps) { free(tmp); return -1; }
    m->ext = realloc(tmp, n * sizeof(FAT_EXTENT));
    if (!m->ext) m->ext = tmp;
    m->count      = n;
    m->fileStruct = fileStruct;
    m->size       = size;
    m->lastEnd    = UINT64_MAX;
    return 0;
}

void fatMapFree(FatMap *m) {
    free(m->ext);
    memset(m, 0, sizeof *m);
}

int fatMapSeek(FatMap *m, uint64_t offset) {
    if (!m->count || offset > 0xFFFFFFFFull) return -1;
    return fatFileSetPosition(m->fileStruct, (uint32_t) offset, m->ext, m->count);
}

int fatMapRead(FatMap *m, uint64_t offset, void *buf, uint32_t size) {
    uint8_t *out = buf;
    if (!m->count || offset + size > m->size) return -1;
    while (size) {
        // run holding offset (binary search: runs are in file order)
        int lo = 0, hi = m->count - 1;
        while (lo < hi) {
            int mid = (lo + hi + 1) / 2;
            if (m->ext[mid].fileOffset <= offset) lo = mid;
            else hi = mid - 1;
        }
        const FAT_EXTENT *e = &m->ext[lo];
        uint64_t in = offset - e->fileOffset;
        if (in >= e->sectors * m->bps) return -1;
        uint64_t sec  = in / m->bps;
        uint32_t skip = (uint32_t) (in % m->bps);
        uint64_t secs = (skip + (uint64_t) size + m->bps - 1) / m->bps;
        if (secs > SPAN / m->bps) secs = SPAN / m->bps;
        if (secs > e->sectors - sec) secs = e->sectors - sec;
        uint32_t n = (uint32_t) (secs * m->bps - skip);
        if (n > size) n = size;
        if (skip == 0 && n % m->bps == 0 && ((uintptr_t) out & 0x3F) == 0) {
            if (!m->disc->readSectors(e->sector + sec, n / m->bps, out)) return -1;
        } else {
            if (!m->disc->readSectors(e->sector + sec, secs, sBounce)) return -1;
            memcpy(out, sBounce + skip, n);
        }
        out += n;
        offset += n;
        size -= n;
    }
    return 0;
}
#endif
