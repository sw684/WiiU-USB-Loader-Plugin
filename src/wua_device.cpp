// The game's WUA as a read-only devoptab device ("wualdr:/<title folder>/content/..."), which ContentRedirection
// layers point at. The archive is read from the USB drive through libfat's (or ntfs_dev.c's) devoptab directly (not through
// newlib's open/read): these functions run on game threads, where the plugin must not use newlib (see CLAUDE.md).
// Everything that allocates happens in wuaDeviceOpen, on the main thread at app start.
#include "wua_device.h"
#include "decode_workers.h"
#include "ntfs_dev.h"
#include "wua.h"
#include "fat_direct.h"
#include "wua_readahead.h"

#include <coreinit/cache.h>
#include <coreinit/mutex.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#define MAX_CHUNKS 100

static const devoptab_t *sFat = nullptr; // libfat's devoptab of the USB drive
static void *sChunk[MAX_CHUNKS];         // libfat file structs, one per chunk
static uint64_t sStart[MAX_CHUNKS + 1];  // offset of each chunk in the joined archive
static int sChunks = 0;
static FatMap sMap[MAX_CHUNKS];         // fast seeks in each chunk (count 0: libfat's own seek)
static int sMapped = 0;
static struct _reent sFatReent;           // libfat only sets _errno in it; used under sLock
static Wua *sWua = nullptr;
static bool sWorkers = false;          // big reads are decompressed by decode_workers.cpp
static WuaReadAhead *sRA = nullptr;    // background reads for sequential streams (null: none, out of memory)
static OSMutex sLock;
static devoptab_t sDev;

// ---------------------------------------------------------------- archive access (WuaReadFn)
// Called under sLock, or by the read-ahead thread, which never runs it while anyone else does (wua_readahead.h).

static int readChunks(void *, uint64_t offset, void *buf, uint32_t size) {
    if (offset + size > sStart[sChunks]) return -1;
    uint8_t *out = (uint8_t *) buf;
    int c = 0;
    while (c + 1 < sChunks && offset >= sStart[c + 1]) c++;
    while (size) {
        uint64_t in = offset - sStart[c], avail = sStart[c + 1] - offset;
        uint32_t n = size < avail ? size : (uint32_t) avail;
        bool seeked = false;
        if (sMap[c].count) {
            // A jump: one direct sector read. Continuing the previous read: libfat, positioned from the chunk's
            // sector map instead of walking the FAT cluster chain (wua/fat_direct.h).
            bool jump        = in != sMap[c].lastEnd;
            sMap[c].lastEnd = in + n;
            if (jump) {
                if (fatMapRead(&sMap[c], in, out, n) != 0) return -1;
                out += n;
                offset += n;
                size -= n;
                c++;
                continue;
            }
            seeked = fatMapSeek(&sMap[c], in) == 0;
        }
        if (!seeked && sFat->seek_r(&sFatReent, sChunk[c], (off_t) in, SEEK_SET) != (off_t) in) return -1;
        for (uint32_t got = 0; got < n;) {
            ssize_t r = sFat->read_r(&sFatReent, sChunk[c], (char *) out + got, n - got);
            if (r <= 0) return -1;
            got += (uint32_t) r;
        }
        out += n;
        offset += n;
        size -= n;
        c++;
    }
    return 0;
}

static bool openChunk(const char *path) {
    void *fs = calloc(1, sFat->structSize);
    if (!fs) return false;
    if (sFat->open_r(&sFatReent, fs, path, O_RDONLY, 0) == -1) { free(fs); return false; }
    struct stat st;
    if (sFat->fstat_r(&sFatReent, fs, &st) != 0) { sFat->close_r(&sFatReent, fs); free(fs); return false; }
    // libfat's seek walks the FAT cluster chain (~40 ms per random read in a 4 GiB chunk): map the chunk's runs of
    // sectors once (wua/fat_direct.c). Without a map, libfat's own seek and read are used.
    // NTFS files (ntfs_dev.c) already have their runs at hand.
    if (!ntfsIsDevice(sFat) && fatMapInit(&sMap[sChunks], fs, (uint64_t) st.st_size) == 0) sMapped++;
    sChunk[sChunks]   = fs;
    sStart[sChunks + 1] = sStart[sChunks] + (uint64_t) st.st_size;
    sChunks++;
    return true;
}

// ---------------------------------------------------------------- devoptab (game threads: no logging, no newlib)

struct WFile { int32_t node; uint64_t pos; };
struct WDir { int32_t node; uint32_t index; int32_t upd; }; // upd: the update's folder of the same path, or -1

static char sMergeBase[96], sMergeUpd[96]; // wuaDeviceSetMerge; empty: no update

static const char *rel(const char *path) { // strip "wualdr:"
    const char *c = strchr(path, ':');
    return c ? c + 1 : path;
}

static void fillStat(int32_t n, struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_ino   = (ino_t) n;
    st->st_nlink = 1;
    if (wuaIsDir(sWua, n)) {
        st->st_mode = S_IFDIR | 0555;
    } else {
        st->st_mode    = S_IFREG | 0444;
        st->st_size    = (off_t) wuaFileSize(sWua, n);
        st->st_blksize = WUA_BLOCK_SIZE;
        st->st_blocks  = (st->st_size + 511) / 512;
    }
}

// ContentRedirection reads any negative result as -errno, so success is 0 (see the USB Loader plugin's notes).
static int devOpen(struct _reent *r, void *fileStruct, const char *path, int flags, int) {
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) { r->_errno = EROFS; return -1; }
    int32_t n = wuaLookup(sWua, rel(path));
    if (n < 0) { r->_errno = ENOENT; return -1; }
    if (wuaIsDir(sWua, n)) { r->_errno = EISDIR; return -1; }
    WFile *f = (WFile *) fileStruct;
    f->node  = n;
    f->pos   = 0;
    return 0;
}

static int devClose(struct _reent *, void *) { return 0; }

// The data was written by the CPU and may still be only in its cache. A real FS read leaves it in main memory
// (IOS writes it there), and games rely on that: the GPU, DSP and video decoder read it from there, and a game may
// invalidate the cache over the buffer, which would throw our data away. The workers do this for their blocks.
static void flush(void *p, uint32_t size) { DCFlushRange(p, size); }

static ssize_t devRead(struct _reent *r, void *fd, char *ptr, size_t len) {
    WFile *f = (WFile *) fd;
    OSLockMutex(&sLock);
    int64_t got = wuaRead(sWua, f->node, f->pos, ptr, len);
    OSUnlockMutex(&sLock);
    if (got < 0) { r->_errno = EIO; return -1; }
    f->pos += (uint64_t) got;
    return (ssize_t) got;
}

static off_t devSeek(struct _reent *r, void *fd, off_t pos, int dir) {
    WFile *f = (WFile *) fd;
    int64_t base = dir == SEEK_SET ? 0 : dir == SEEK_CUR ? (int64_t) f->pos : dir == SEEK_END ? (int64_t) wuaFileSize(sWua, f->node) : -1;
    if (base < 0 || base + pos < 0) { r->_errno = EINVAL; return -1; }
    f->pos = (uint64_t) (base + pos);
    return (off_t) f->pos;
}

static int devFstat(struct _reent *, void *fd, struct stat *st) {
    fillStat(((WFile *) fd)->node, st);
    return 0;
}

static int devStat(struct _reent *r, const char *path, struct stat *st) {
    int32_t n = wuaLookup(sWua, rel(path));
    if (n < 0) { r->_errno = ENOENT; return -1; }
    fillStat(n, st);
    return 0;
}

// The update's folder for a base content folder, or -1. Game threads: no snprintf.
static int32_t updateDir(const char *path) {
    const size_t b = strlen(sMergeBase), u = strlen(sMergeUpd);
    while (*path == '/') path++;
    if (!b || strncmp(path, sMergeBase, b) != 0 || (path[b] && path[b] != '/')) return -1;
    char p[512];
    const size_t rest = strlen(path + b);
    if (u + rest >= sizeof p) return -1;
    memcpy(p, sMergeUpd, u);
    memcpy(p + u, path + b, rest + 1);
    return wuaLookup(sWua, p);
}

static DIR_ITER *devDirOpen(struct _reent *r, DIR_ITER *state, const char *path) {
    int32_t n = wuaLookup(sWua, rel(path));
    if (n < 0) { r->_errno = ENOENT; return nullptr; }
    if (!wuaIsDir(sWua, n)) { r->_errno = ENOTDIR; return nullptr; }
    WDir *d  = (WDir *) state->dirStruct;
    d->node  = n;
    d->index = 0;
    d->upd   = updateDir(rel(path));
    return state;
}

static int devDirReset(struct _reent *, DIR_ITER *state) {
    ((WDir *) state->dirStruct)->index = 0;
    return 0;
}

// At the end: -1 with ENOENT (ContentRedirection turns errno 0 into EIO). No "." / ".." entries.
static int devDirNext(struct _reent *r, DIR_ITER *state, char *filename, struct stat *st) {
    WDir *d   = (WDir *) state->dirStruct;
    int32_t c;
    while (true) {
        c = wuaDirChild(sWua, d->node, d->index);
        if (c < 0) { r->_errno = ENOENT; return -1; }
        d->index++;
        wuaName(sWua, c, filename, NAME_MAX + 1);
        if (d->upd < 0 || wuaFindChild(sWua, d->upd, filename) < 0) break;
    }
    if (st) fillStat(c, st);
    return 0;
}

static int devDirClose(struct _reent *, DIR_ITER *) { return 0; }

static int devStatvfs(struct _reent *, const char *, struct statvfs *buf) {
    memset(buf, 0, sizeof *buf);
    buf->f_bsize  = WUA_BLOCK_SIZE;
    buf->f_frsize = WUA_BLOCK_SIZE;
    buf->f_flag   = ST_RDONLY;
    buf->f_namemax = NAME_MAX;
    return 0;
}

static ssize_t devWrite(struct _reent *r, void *, const char *, size_t) { r->_errno = EROFS; return -1; }
static int devRo1(struct _reent *r, const char *) { r->_errno = EROFS; return -1; }
static int devRo2(struct _reent *r, const char *, const char *) { r->_errno = EROFS; return -1; }
static int devMkdir(struct _reent *r, const char *, int) { r->_errno = EROFS; return -1; }
static int devChdir(struct _reent *r, const char *) { r->_errno = ENOSYS; return -1; }
static int devFtruncate(struct _reent *r, void *, off_t) { r->_errno = EROFS; return -1; }
static int devFsync(struct _reent *, void *) { return 0; }

// ---------------------------------------------------------------- set up / tear down (main thread)

bool wuaDeviceOpen(const devoptab_t *fat, const char *fatPath, char *err, size_t errSize) {
    OSInitMutex(&sLock);
    sFat    = fat;
    sChunks = 0;
    sStart[0] = 0;
    memset(&sFatReent, 0, sizeof sFatReent);
    struct stat st;
    if (fat->stat_r(&sFatReent, fatPath, &st) != 0) { snprintf(err, errSize, "%s not found", fatPath); return false; }
    char p[600];
    if (S_ISDIR(st.st_mode)) {
        for (int i = 0; i < MAX_CHUNKS; i++) {
            snprintf(p, sizeof p, "%s/%02d", fatPath, i);
            if (fat->stat_r(&sFatReent, p, &st) != 0) break;
            if (!openChunk(p)) { snprintf(err, errSize, "can't open chunk %s", p); wuaDeviceClose(); return false; }
        }
        if (!sChunks) { snprintf(err, errSize, "%s has no chunk 00", fatPath); return false; }
    } else if (!openChunk(fatPath)) {
        snprintf(err, errSize, "can't open %s", fatPath);
        return false;
    }
    // 16 x 64 KiB decompressed blocks for small reads; compressed data read in up to 1 MiB at a time
    // (one USB request per 1 MiB instead of one per block: libfat's cache was the bottleneck at 32 KiB requests).
    // Read-ahead: the next 1 MiB of a sequential stream is read in the background while the current batch is
    // decompressed (big files 20-25 -> 28 MB/s; plain Loadiine files 30). Without memory for it, reads stay direct.
    sRA  = wuaReadAheadCreate(readChunks, nullptr, sStart[sChunks]);
    sWua = sRA ? wuaOpen(wuaReadAheadRead, sRA, sStart[sChunks], 16, WUA_RAW_BATCH, err, errSize)
               : wuaOpen(readChunks, nullptr, sStart[sChunks], 16, WUA_RAW_BATCH, err, errSize);
    if (sWua && sRA) wuaSetLimitFn(sWua, wuaReadAheadLimit); // read ahead no further than the end of the file
    if (!sWua) { wuaDeviceClose(); return false; }
    sWorkers = decodeWorkersStart();
    wuaSetDecodeFn(sWua, sWorkers ? decodeWorkersRun : nullptr, nullptr, flush);

    memset(&sDev, 0, sizeof sDev);
    sDev.name         = WUA_DEV;
    sDev.structSize   = sizeof(WFile);
    sDev.open_r       = devOpen;
    sDev.close_r      = devClose;
    sDev.write_r      = devWrite;
    sDev.read_r       = devRead;
    sDev.seek_r       = devSeek;
    sDev.fstat_r      = devFstat;
    sDev.stat_r       = devStat;
    sDev.link_r       = devRo2;
    sDev.unlink_r     = devRo1;
    sDev.chdir_r      = devChdir;
    sDev.rename_r     = devRo2;
    sDev.mkdir_r      = devMkdir;
    sDev.dirStateSize = sizeof(WDir);
    sDev.diropen_r    = devDirOpen;
    sDev.dirreset_r   = devDirReset;
    sDev.dirnext_r    = devDirNext;
    sDev.dirclose_r   = devDirClose;
    sDev.statvfs_r    = devStatvfs;
    sDev.ftruncate_r  = devFtruncate;
    sDev.fsync_r      = devFsync;
    sDev.rmdir_r      = devRo1;
    sDev.lstat_r      = devStat;
    return true;
}

void wuaDeviceSetMerge(const char *base, const char *update) {
    snprintf(sMergeBase, sizeof sMergeBase, "%s", base);
    snprintf(sMergeUpd, sizeof sMergeUpd, "%s", update);
}

int wuaDeviceMappedChunks(int *total) {
    if (total) *total = sChunks;
    return sMapped;
}

const devoptab_t *wuaDeviceTab() { return sWua ? &sDev : nullptr; }

bool wuaDeviceIsDir(const char *path) {
    int32_t n = sWua ? wuaLookup(sWua, path) : -1;
    return n >= 0 && wuaIsDir(sWua, n);
}

void wuaDeviceStats(uint64_t *blocks, uint64_t *reads, uint64_t *rawBytes) {
    if (sWua) wuaStats(sWua, blocks, reads, rawBytes);
    else *blocks = *reads = *rawBytes = 0;
}

void wuaDeviceReadAheadStats(bool *on, uint64_t *fromBuffer, uint64_t *direct, uint64_t *readAhead) {
    *on = sRA != nullptr;
    wuaReadAheadStats(sRA, fromBuffer, direct, readAhead);
}

void wuaDeviceClose() {
    sMergeBase[0] = sMergeUpd[0] = 0;
    if (sWorkers) { decodeWorkersStop(); sWorkers = false; }
    if (sWua) { wuaClose(sWua); sWua = nullptr; }
    if (sRA) { wuaReadAheadDestroy(sRA); sRA = nullptr; } // joins its thread before the chunks close
    for (int i = 0; i < sChunks; i++) fatMapFree(&sMap[i]);
    sMapped = 0;
    for (int i = 0; i < sChunks; i++) {
        sFat->close_r(&sFatReent, sChunk[i]);
        free(sChunk[i]);
        sChunk[i] = nullptr;
    }
    sChunks = 0;
}
