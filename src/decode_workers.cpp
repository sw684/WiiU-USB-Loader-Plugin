// Decompresses big reads of a WUA in the processor's spare time.
//
// ContentRedirection serves a game's file calls on a thread of the highest priority, pinned to the caller's core.
// Decompressing there held up everything the game does on that core: Donkey Kong Country Tropical Freeze loads whole
// levels in the background while you walk the map, and its frames went from 16 ms to 45-80 ms. So the blocks of a big
// read go to these threads instead. They have nearly the lowest priority and run on whichever core the game leaves idle.
//
// A game that keeps all cores busy would never let them finish, and it may be waiting for this very read. So when
// a batch gets nowhere for STALL_MS or takes longer than LONG_MS, the threads get a high priority until it's done.
#include "decode_workers.h"

#include <coreinit/cache.h>
#include <coreinit/condition.h>
#include <coreinit/event.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <cstdlib>
#include <cstring>
#include <malloc.h>

#define WORKERS    3
#define STACK_SIZE (64 * 1024)
#define PRIO_LOW   30 // games use 16 or so; 31 is the lowest
#define PRIO_HIGH  1
#define STALL_MS   20 // OSWaitEventWithTimeout takes nanoseconds
#define LONG_MS    80

struct Worker {
    OSThread *thread;
    uint8_t *stack;
    void *mem, *decoder;
    bool started;
};
static Worker sWorker[WORKERS];
static OSMutex sLock;
static OSCondition sWork;   // jobs to do, or sQuit
static OSEvent sFinished;   // the batch is done
static const WuaJob *sJobs; // the batch, under sLock
static int sCount, sNext, sDone;
static bool sFailed, sQuit;
static uint32_t sBatches, sBoosts, sLongest;

static int work(int, void *argv) {
    Worker *me = (Worker *) argv;
    OSLockMutex(&sLock);
    for (;;) {
        while (!sQuit && sNext >= sCount) OSWaitCond(&sWork, &sLock);
        if (sQuit) break;
        WuaJob j = sJobs[sNext++];
        OSUnlockMutex(&sLock);
        int r = wuaDecode(me->decoder, &j);
        DCFlushRange(j.dst, WUA_BLOCK_SIZE); // see devRead in wua_device.cpp
        OSLockMutex(&sLock);
        if (r != 0) sFailed = true;
        if (++sDone == sCount) OSSignalEvent(&sFinished);
    }
    OSUnlockMutex(&sLock);
    return 0;
}

static void setPriority(int priority) {
    for (auto &w : sWorker) if (w.started) OSSetThreadPriority(w.thread, priority);
}

int decodeWorkersRun(void *, const WuaJob *jobs, int count) {
    OSTime t0 = OSGetSystemTime();
    OSLockMutex(&sLock);
    sJobs   = jobs;
    sNext   = 0;
    sDone   = 0;
    sFailed = false;
    sCount  = count;
    OSResetEvent(&sFinished);
    OSSignalCond(&sWork); // wakes all of them
    OSUnlockMutex(&sLock);
    bool boosted = false;
    int last     = 0;
    while (!OSWaitEventWithTimeout(&sFinished, STALL_MS * 1000000ll)) {
        OSLockMutex(&sLock);
        int done = sDone;
        OSUnlockMutex(&sLock);
        if (!boosted && (done == last || OSGetSystemTime() - t0 > (OSTime) OSMillisecondsToTicks(LONG_MS))) {
            boosted = true;
            sBoosts++;
            setPriority(PRIO_HIGH);
        }
        last = done;
    }
    if (boosted) setPriority(PRIO_LOW);
    OSLockMutex(&sLock); // also: the last worker is out of OSSignalEvent
    sCount = sNext = 0;
    sJobs    = nullptr;
    bool bad = sFailed;
    OSUnlockMutex(&sLock);
    uint32_t ms = (uint32_t) OSTicksToMilliseconds(OSGetSystemTime() - t0);
    if (ms > sLongest) sLongest = ms;
    sBatches++;
    return bad ? -1 : 0;
}

bool decodeWorkersStart() {
    memset(sWorker, 0, sizeof sWorker);
    sJobs  = nullptr;
    sCount = sNext = sDone = 0;
    sQuit = sFailed = false;
    sBatches = sBoosts = sLongest = 0;
    OSInitMutex(&sLock);
    OSInitCond(&sWork);
    OSInitEvent(&sFinished, FALSE, OS_EVENT_MODE_MANUAL);
    for (auto &w : sWorker) {
        w.thread  = (OSThread *) memalign(16, sizeof(OSThread));
        w.stack   = (uint8_t *) memalign(16, STACK_SIZE);
        w.mem     = malloc(wuaDecoderSize());
        w.decoder = w.mem ? wuaDecoderInit(w.mem) : nullptr;
        if (w.thread) memset(w.thread, 0, sizeof(OSThread));
        if (!w.thread || !w.stack || !w.decoder ||
            !OSCreateThread(w.thread, (OSThreadEntryPointFn) work, 0, (char *) &w, w.stack + STACK_SIZE, STACK_SIZE, PRIO_LOW, OS_THREAD_ATTRIB_AFFINITY_ANY)) {
            decodeWorkersStop();
            return false;
        }
        OSSetThreadName(w.thread, "WUA decompression");
        w.started = true;
        OSResumeThread(w.thread);
    }
    return true;
}

void decodeWorkersStop() {
    OSLockMutex(&sLock);
    sQuit = true;
    OSSignalCond(&sWork);
    OSUnlockMutex(&sLock);
    setPriority(PRIO_HIGH); // a busy thread of the game must not hold up the exit
    for (auto &w : sWorker) {
        int result;
        if (w.started) OSJoinThread(w.thread, &result);
        free(w.thread);
        free(w.stack);
        free(w.mem);
        w = {};
    }
}

void decodeWorkersStats(uint32_t *batches, uint32_t *boosts, uint32_t *longestMs) {
    *batches   = sBatches;
    *boosts    = sBoosts;
    *longestMs = sLongest;
}
