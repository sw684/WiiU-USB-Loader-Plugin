// Wii U only: read-ahead for a WuaReadFn. While the caller decompresses one batch, a background thread reads the
// next 1 MiB of the archive, so USB time and decompression time overlap instead of adding up (sequential reads were
// ~20 MB/s against ~30 MB/s for plain files, with 17% of the time spent decompressing).
//
// It follows one sequential stream: once 512 KiB have been read back to back, read-ahead starts after them; reads
// that continue it are served from two 1 MiB buffers (the one being read, and the next one being filled). Any other
// read waits for the read in flight, if any, and goes to the source directly, leaving the stream's buffers in place,
// so an interleaved small read doesn't stop a stream.
//
// The source is never called by two threads at once (the caller's direct reads wait for the background read), so a
// source that isn't thread-safe (libfat with one reent, fat_direct's bounce buffer) is fine. wuaReadAheadRead itself
// must not be called by two threads at once: callers lock (the plugin's sLock).
#pragma once

#include "wua.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WuaReadAhead WuaReadAhead;

// Starts the background thread (main thread). total: size of the source. NULL if out of memory.
WuaReadAhead *wuaReadAheadCreate(WuaReadFn source, void *sourceUser, uint64_t total);
// Stops the thread (waits for its read) and frees everything.
void wuaReadAheadDestroy(WuaReadAhead *ra);
// A WuaReadFn: pass it to wuaOpen with the WuaReadAhead as user.
int wuaReadAheadRead(void *ra, uint64_t offset, void *buf, uint32_t size);
// A WuaLimitFn: pass it to wuaSetLimitFn, so read-ahead stops at the end of the file being read (reading past it was
// mostly wasted in BotW: about half of all read-ahead went unused).
void wuaReadAheadLimit(void *ra, uint64_t fileEnd);
// Bytes served from read-ahead buffers, bytes read directly, bytes read ahead (some of which may go unused).
void wuaReadAheadStats(const WuaReadAhead *ra, uint64_t *fromBuffer, uint64_t *direct, uint64_t *readAhead);

#ifdef __cplusplus
}
#endif
