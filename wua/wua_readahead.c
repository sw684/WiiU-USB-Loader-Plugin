#ifdef __WIIU__
#include "wua_readahead.h"

#include <coreinit/condition.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#define RA_SIZE    (1024 * 1024) // one read ahead = one USB request (fat_direct.c's largest)
#define STACK_SIZE (64 * 1024)
// A stream starts after this many bytes read back to back. One small file can take 2-3 consecutive reads (partial
// first block, full blocks, partial last block); read-ahead after those would only delay the next random read.
#define MIN_RUN    (512 * 1024)

enum { EMPTY, REQUESTED, RUNNING, READY, FAILED };

typedef struct {
    uint8_t *data; // RA_SIZE, 64-byte aligned (IOS)
    uint64_t off;
    uint32_t len;
} Buf;

struct WuaReadAhead {
    WuaReadFn source;
    void *user;
    uint64_t total;
    Buf b[2];
    int cur;      // b[cur]: data being served (len 0: none); b[cur ^ 1]: the next region, see state
    int state;    // of b[cur ^ 1]
    uint64_t lastEnd;
    uint64_t run; // bytes read back to back, ending at lastEnd
    uint64_t hint;        // file end given for the next read (wuaReadAheadLimit), UINT64_MAX: none
    uint64_t streamLimit; // read ahead no further than this: the end of the file the stream reads
    int quit;
    int busy;     // the caller is reading directly: the worker holds off
    OSMutex lock;
    OSCondition changed; // state or quit changed
    OSThread *thread;
    uint8_t *stack;
    uint64_t fromBuffer, direct, readAhead;
};

static int worker(int argc, void *argv) {
    WuaReadAhead *ra = (WuaReadAhead *) argv;
    (void) argc;
    OSLockMutex(&ra->lock);
    for (;;) {
        while (!ra->quit && (ra->state != REQUESTED || ra->busy)) OSWaitCond(&ra->changed, &ra->lock);
        if (ra->quit) break;
        Buf *n    = &ra->b[ra->cur ^ 1];
        ra->state = RUNNING;
        OSUnlockMutex(&ra->lock);
        int r = ra->source(ra->user, n->off, n->data, n->len);
        OSLockMutex(&ra->lock);
        ra->state = r == 0 ? READY : FAILED;
        if (r == 0) ra->readAhead += n->len;
        OSSignalCond(&ra->changed);
    }
    OSUnlockMutex(&ra->lock);
    return 0;
}

WuaReadAhead *wuaReadAheadCreate(WuaReadFn source, void *sourceUser, uint64_t total) {
    WuaReadAhead *ra = calloc(1, sizeof *ra);
    if (!ra) return NULL;
    ra->source  = source;
    ra->user    = sourceUser;
    ra->total   = total;
    ra->lastEnd = UINT64_MAX;
    ra->hint = ra->streamLimit = UINT64_MAX;
    ra->b[0].data = memalign(0x40, RA_SIZE);
    ra->b[1].data = memalign(0x40, RA_SIZE);
    ra->thread    = memalign(16, sizeof(OSThread));
    ra->stack     = memalign(16, STACK_SIZE);
    if (!ra->b[0].data || !ra->b[1].data || !ra->thread || !ra->stack) goto fail;
    OSInitMutex(&ra->lock);
    OSInitCond(&ra->changed);
    memset(ra->thread, 0, sizeof(OSThread));
    // Priority a little above the default 16, so the next USB request goes out as soon as the previous one is done.
    if (!OSCreateThread(ra->thread, (OSThreadEntryPointFn) worker, 0, (void *) ra, ra->stack + STACK_SIZE, STACK_SIZE, 15,
                        OS_THREAD_ATTRIB_AFFINITY_ANY))
        goto fail;
    OSSetThreadName(ra->thread, "WUA read-ahead");
    OSResumeThread(ra->thread);
    return ra;
fail:
    free(ra->b[0].data);
    free(ra->b[1].data);
    free(ra->thread);
    free(ra->stack);
    free(ra);
    return NULL;
}

void wuaReadAheadDestroy(WuaReadAhead *ra) {
    if (!ra) return;
    OSLockMutex(&ra->lock);
    ra->quit = 1;
    OSSignalCond(&ra->changed);
    OSUnlockMutex(&ra->lock);
    int result;
    OSJoinThread(ra->thread, &result);
    free(ra->b[0].data);
    free(ra->b[1].data);
    free(ra->thread);
    free(ra->stack);
    free(ra);
}

void wuaReadAheadLimit(void *user, uint64_t fileEnd) {
    WuaReadAhead *ra = user;
    OSLockMutex(&ra->lock);
    ra->hint = fileEnd;
    OSUnlockMutex(&ra->lock);
}

void wuaReadAheadStats(const WuaReadAhead *ra, uint64_t *fromBuffer, uint64_t *direct, uint64_t *readAhead) {
    *fromBuffer = ra ? ra->fromBuffer : 0;
    *direct     = ra ? ra->direct : 0;
    *readAhead  = ra ? ra->readAhead : 0;
}

// Under lock: request the region after b[cur] (or starting at off if b[cur] is empty) into the other buffer.
static void requestNext(WuaReadAhead *ra, uint64_t off) {
    uint64_t stop = ra->streamLimit < ra->total ? ra->streamLimit : ra->total;
    if (off >= stop) { ra->state = EMPTY; return; }
    Buf *n    = &ra->b[ra->cur ^ 1];
    n->off    = off;
    n->len    = stop - off < RA_SIZE ? (uint32_t) (stop - off) : RA_SIZE;
    ra->state = REQUESTED;
    OSSignalCond(&ra->changed);
}

// Under lock: wait until no background read is running and keep the worker off the source. A requested read that
// hasn't started stays requested (an interleaved small read doesn't cost the stream its read-ahead).
static void settle(WuaReadAhead *ra) {
    while (ra->state == RUNNING) OSWaitCond(&ra->changed, &ra->lock);
    ra->busy = 1;
}

int wuaReadAheadRead(void *user, uint64_t offset, void *buf, uint32_t size) {
    WuaReadAhead *ra = user;
    uint8_t *out     = buf;
    uint64_t start = offset, end = offset + size;
    int ret = 0;
    OSLockMutex(&ra->lock);
    ra->run = start == ra->lastEnd ? ra->run + size : size;
    uint64_t limit = ra->hint;
    ra->hint       = UINT64_MAX;
    {
        // a read that continues the stream sets its limit (an interleaved read of another file must not)
        const Buf *c = &ra->b[ra->cur], *n = &ra->b[ra->cur ^ 1];
        if ((c->len && offset >= c->off && offset < c->off + c->len) ||
            (ra->state != EMPTY && offset >= n->off && offset < n->off + n->len))
            ra->streamLimit = limit;
    }
    while (size) {
        Buf *c = &ra->b[ra->cur], *n = &ra->b[ra->cur ^ 1];
        if (c->len && offset >= c->off && offset < c->off + c->len) {
            uint32_t k = (uint32_t) (c->off + c->len - offset);
            if (k > size) k = size;
            memcpy(out, c->data + (offset - c->off), k);
            out += k;
            offset += k;
            size -= k;
            ra->fromBuffer += k;
            continue;
        }
        if (ra->state != EMPTY && offset >= n->off && offset < n->off + n->len) {
            while (ra->state == REQUESTED || ra->state == RUNNING) OSWaitCond(&ra->changed, &ra->lock);
            if (ra->state == READY) {
                // the next region becomes the current one; read ahead after it
                ra->cur ^= 1;
                requestNext(ra, n->off + n->len);
                continue;
            }
            ra->state = EMPTY; // failed: read directly below
            c->len    = 0;
        }
        // not buffered: read directly, once nothing else is reading
        settle(ra);
        OSUnlockMutex(&ra->lock);
        ret = ra->source(ra->user, offset, out, size);
        OSLockMutex(&ra->lock);
        ra->busy = 0;
        OSSignalCond(&ra->changed);
        if (ret == 0) ra->direct += size;
        // enough reads back to back: start a stream after this one
        if (ret == 0 && ra->run >= MIN_RUN) {
            // Start on a 64 KiB boundary (a little before end): every read ahead is then whole sectors at a sector
            // boundary, read straight into the buffer. Batches of compressed blocks start anywhere, and a read with a
            // partial last sector costs libfat a whole extra cache page.
            ra->b[ra->cur].len = 0;
            ra->streamLimit    = limit;
            requestNext(ra, end & ~(uint64_t) 0xFFFF);
        }
        break;
    }
    ra->lastEnd = end;
    OSUnlockMutex(&ra->lock);
    return ret;
}
#endif
