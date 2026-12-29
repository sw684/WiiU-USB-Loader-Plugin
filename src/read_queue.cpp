// A waiting line for a game's background reads.
//
// ContentRedirectionModule queues at most 64 requests per core and stops the game with OSFatal on one more. It also
// doesn't know FSCancelCommand, so reads the game has given up on are still done. Donkey Kong Country Tropical Freeze
// loads levels in the background as you walk the map, up to 18 MB per read, and got there.
//
// So only a few reads of each core are handed to the module at a time. The others wait here, in order, where they can
// be cancelled. A read's completion starts the next one. Reads that a thread waits for aren't held: there is
// at most one per thread.
#include "read_queue.h"

#include <coreinit/core.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <cstring>

#define MAX_READS  8                 // handed over per core at a time
#define MAX_BYTES  (2 * 1024 * 1024) // and no more once they add up to this
#define MAX_FLUSH  40                // see readQueueBefore
#define FLUSH_MS   1000
#define RECORDS    1024

struct Read {
    Read *next;
    FSClient *client;
    FSCmdBlock *block;
    uint8_t *buffer;
    uint32_t size, count, pos;
    FSFileHandle handle;
    FSAReadFlag flag;
    FSErrorFlag errorMask;
    FSAsyncData async; // the game's
    uint32_t core;
};

struct Line {
    Read *first, *last;
    uint32_t waiting, active, bytes; // active, bytes: handed over and not completed
};

static Read sRecord[RECORDS];
static Read *sFree;
static Line sLine[3];
static OSMutex sLock;
static ReadGenericFn sRead;
static bool sStopped;
static uint32_t sReads, sLongest, sCancelCalls, sCancelled;

static uint32_t bytesOf(const Read *r) { return r->size * r->count; }

void readQueueInit(ReadGenericFn read) {
    OSInitMutex(&sLock);
    memset(sLine, 0, sizeof sLine);
    sFree = nullptr;
    for (auto &r : sRecord) { r.next = sFree; sFree = &r; }
    sRead    = read;
    sStopped = false;
    sReads = sLongest = sCancelCalls = sCancelled = 0;
}

void readQueueStop() { sStopped = true; }

static void release(Read *r) { r->next = sFree; sFree = r; } // under sLock

// Under sLock: takes the next read out of the line if it may be handed over now
static Read *takeNext(Line *l) {
    Read *r = l->first;
    if (!r || sStopped || l->active >= MAX_READS || (l->active && (uint64_t) l->bytes + bytesOf(r) > MAX_BYTES)) return nullptr;
    l->first = r->next;
    if (!l->first) l->last = nullptr;
    l->waiting--;
    l->active++;
    l->bytes += bytesOf(r);
    return r;
}

static void onDone(FSClient *client, FSCmdBlock *block, FSStatus status, uint32_t param);

static FSStatus handOver(Read *r) {
    FSAsyncData mine = {onDone, (uint32_t) (uintptr_t) (r - sRecord), nullptr};
    return sRead(r->client, r->block, r->buffer, r->size, r->count, r->pos, r->handle, r->flag, r->errorMask, &mine);
}

static void deliver(FSClient *client, FSCmdBlock *block, FSAsyncData *async, FSStatus status) {
    if (async->callback) async->callback(client, block, status, async->param);
    else usbldrCompleteRequest(client, block, async, status);
}

// Under sLock, which it leaves. Handed over under the lock: two threads must not swap the order of two reads.
static void handOverAndUnlock(Read *r) {
    FSStatus status = handOver(r);
    if (status == FS_STATUS_OK) { OSUnlockMutex(&sLock); return; }
    // refused: nothing will complete it
    sLine[r->core].active--;
    sLine[r->core].bytes -= bytesOf(r);
    Read copy = *r;
    release(r);
    OSUnlockMutex(&sLock);
    usbldrCompleteRequest(copy.client, copy.block, &copy.async, status);
}

static void startWaiting(Line *l) {
    for (;;) {
        OSLockMutex(&sLock);
        Read *r = takeNext(l);
        if (!r) { OSUnlockMutex(&sLock); return; }
        handOverAndUnlock(r);
    }
}

// On the OS's callback thread, where the game's own callbacks run too
static void onDone(FSClient *client, FSCmdBlock *block, FSStatus status, uint32_t param) {
    Read *r = &sRecord[param];
    OSLockMutex(&sLock);
    Line *l           = &sLine[r->core];
    FSAsyncData async = r->async;
    l->active--;
    l->bytes -= bytesOf(r);
    release(r);
    OSUnlockMutex(&sLock);
    startWaiting(l);
    deliver(client, block, &async, status);
}

FSStatus readQueueRead(FSClient *client, FSCmdBlock *block, uint8_t *buffer, uint32_t size, uint32_t count, uint32_t pos, FSFileHandle handle,
                       FSAReadFlag flag, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    // A waiting thread's read is completed on a queue inside its own command block. Such reads are not held.
    const uintptr_t q = asyncData ? (uintptr_t) asyncData->ioMsgQueue : 0, b = (uintptr_t) block;
    const bool background = asyncData && ((asyncData->callback && !q) || (!asyncData->callback && q && (q < b || q >= b + sizeof(FSCmdBlock))));
    Read *r = nullptr;
    Line *l = &sLine[OSGetCoreId()];
    if (background && !sStopped) {
        OSLockMutex(&sLock);
        r = sFree;
        if (r) {
            sFree  = r->next;
            *r     = {nullptr, client, block, buffer, size, count, pos, handle, flag, errorMask, *asyncData, (uint32_t) (l - sLine)};
            if (l->last) l->last->next = r;
            else l->first = r;
            l->last = r;
            l->waiting++;
            sReads++;
            if (l->waiting + l->active > sLongest) sLongest = l->waiting + l->active;
        }
        OSUnlockMutex(&sLock);
    } else if (!background) readQueueBefore(handle);
    if (!r) return sRead(client, block, buffer, size, count, pos, handle, flag, errorMask, asyncData);
    startWaiting(l); // r may be gone already
    return FS_STATUS_OK;
}

static Read *find(FSFileHandle handle) { // under sLock
    for (auto &l : sLine)
        for (Read *r = l.first; r; r = r->next) if (r->handle == handle) return r;
    return nullptr;
}

// Under sLock: takes the first read that matches out of any line
template<typename F>
static Read *takeOut(F match) {
    for (auto &l : sLine) {
        Read *prev = nullptr;
        for (Read *r = l.first; r; prev = r, r = r->next) {
            if (!match(r)) continue;
            if (prev) prev->next = r->next;
            else l.first = r->next;
            if (l.last == r) l.last = prev;
            l.waiting--;
            return r;
        }
    }
    return nullptr;
}

// Closing a file or moving its position must come after the reads asked for earlier, so those are handed over now.
// With MAX_FLUSH already there, this waits for room; not forever, as it may be the callback thread that's calling. Rare.
void readQueueBefore(FSFileHandle handle) {
    const uint32_t core = OSGetCoreId(); // whose queue in the module they go to
    int waited          = 0;
    for (;;) {
        OSLockMutex(&sLock);
        const bool full = sLine[core].active >= MAX_FLUSH && waited < FLUSH_MS;
        Read *r         = nullptr;
        if (!sStopped) r = full ? find(handle) : takeOut([&](const Read *x) { return x->handle == handle; });
        if (!r) { OSUnlockMutex(&sLock); return; }
        if (full) {
            OSUnlockMutex(&sLock);
            OSSleepTicks(OSMillisecondsToTicks(1));
            waited++;
            continue;
        }
        r->core = core;
        sLine[core].active++;
        sLine[core].bytes += bytesOf(r);
        handOverAndUnlock(r);
    }
}

void readQueueCancel(FSClient *client, FSCmdBlock *block) {
    sCancelCalls++;
    for (;;) {
        OSLockMutex(&sLock);
        Read *r = sStopped ? nullptr : takeOut([&](const Read *x) { return x->client == client && (!block || x->block == block); });
        Read copy;
        if (r) {
            copy = *r;
            release(r);
            sCancelled++;
        }
        OSUnlockMutex(&sLock);
        if (!r) return;
        usbldrCompleteRequest(copy.client, copy.block, &copy.async, FS_STATUS_CANCELLED);
    }
}

void readQueueStats(uint32_t *reads, uint32_t *longest, uint32_t *cancelCalls, uint32_t *cancelled) {
    *reads       = sReads;
    *longest     = sLongest;
    *cancelCalls = sCancelCalls;
    *cancelled   = sCancelled;
}
