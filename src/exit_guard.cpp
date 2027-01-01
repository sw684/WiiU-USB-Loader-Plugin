// Exit guard. When a game exits, Aroma calls the "application ends" hooks from its __PPCExit hook (after the game's
// main() has returned), and ContentRedirectionModule then clears its layers and stops its IO threads. Game threads
// can still be running at that point: Mario Kart 8's movie player keeps streaming MovieMenu.mp4. Their next call on a
// ContentRedirection file handle (0x3xxxxxxx) goes to the real FS, which doesn't know the handle:
// FS_ERROR_INVALID_FILEHANDLE is always fatal (no error-mask flag covers it), the FS client is blocked, and the game
// crashes while tearing down (MK8: in H264DECEnd).
//
// The plugin also hooks __PPCExit. Plugin patches are applied after the modules', so this hook runs before Aroma's,
// i.e. before ContentRedirectionModule stops; the game's main() has returned, so its saves are already written. From
// then on, calls on redirected handles are completed right away as FS_STATUS_CANCELLED (the status of a cancelled
// request, which never goes fatal) without reaching the real FS. The hooked functions are the ones
// ContentRedirectionModule hooks; the sync variants go through them.
//
// Some games use the buffer of a cancelled read anyway (MK8's BackgroundLoad thread crashed 6 ms after the guard came
// on). So a game thread that makes such a call is first paused: the OS stops all remaining threads about 0.1 s later.
// Only if the process is still there after PAUSE_MS (the exit may be waiting for that thread) is the call cancelled.
// Not paused: the exiting thread itself, and calls with a callback (they may come from the thread that runs callbacks).
#include <coreinit/atomic.h>
#include <coreinit/cache.h>
#include <coreinit/debug.h>
#include <coreinit/filesystem.h>
#include <coreinit/filesystem_fsa.h>
#include <coreinit/interrupts.h>
#include <coreinit/memorymap.h>
#include <coreinit/messagequeue.h>
#include <coreinit/scheduler.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <cstring>
#include <wups.h>
#include "read_queue.h"

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp: true while a USB game is set up

static volatile bool sExiting      = false;
static volatile uint32_t sCancelled = 0;
static OSThread *volatile sExitThread = nullptr; // the thread that runs the exit

#define PAUSE_MS 3000

static OSThread *sStopped[5]; // the game's threads that were told to stop (stopLeftBehind)
static int sStoppedCount = 0;

static void resetCloses();

void usbldrExitGuardStart() {
    sExiting    = false;
    sCancelled  = 0;
    sExitThread = nullptr;
    sStoppedCount = 0;
    resetCloses();
}

// Nintendo's web framework (about 120 eShop games) ends with some of its threads still running, and says so itself:
// "Thread still registered: 'PlatformInputAppStateListenerThread'". That one wakes up regularly and locks a mutex of
// libshim, whose data is gone by then: BLOK DROP U crashed 48 ms after main() had returned. Normally the OS has stopped it
// before that, but leaving takes longer with Aroma. So it's suspended here, with the others of its kind, which depend on the
// extensions a game uses. No other threads: one that the rest of the exit waits for must go on.
static const char *const sLeftBehind[] = {
    "PlatformInputAppStateListenerThread", // 120 games
    "MiiverseAppStateListenerThread",      // 21
    "GameServerAppStateListenerThread",    // 8
    "MiiAppStateListenerThread",           // 7
    "ECDKAppStateListenerThread",          // 1
};

// Leaves each of them a request to suspend itself, which a thread looks for first thing when it locks a mutex, before it
// touches that mutex. This is what OSSuspendThread does, but that also waits until the thread has woken up and seen the
// request, up to 0.3 s: while it waited for the first thread, the second one crashed (Mario vs. Donkey Kong: Tipping Stars).
static void stopLeftBehind() {
    static OSThread *all[128]; // only used by the thread that runs the exit
    int count        = 0;
    OSThread *self   = OSGetCurrentThread();
    BOOL interrupts  = OSDisableInterrupts(); // no thread switch on this core while it holds the lock
    __OSLockScheduler(self);                  // the list doesn't change meanwhile
    for (int back = 0; back < 2; back++)
        for (OSThread *t = back ? self->activeLink.prev : self->activeLink.next; t && t != self && t->tag == OS_THREAD_TAG && count < 128;
             t = back ? t->activeLink.prev : t->activeLink.next)
            all[count++] = t;
    __OSUnlockScheduler(self);
    OSRestoreInterrupts(interrupts);

    sStoppedCount = 0;
    for (int i = 0; i < count; i++) {
        const char *its = all[i]->name;
        if (!its || !OSIsAddressValid((uint32_t) its)) continue;
        for (const char *name : sLeftBehind)
            if (strcmp(its, name) == 0 && sStoppedCount < 5) sStopped[sStoppedCount++] = all[i];
    }
    if (!sStoppedCount) return;

    interrupts = OSDisableInterrupts();
    __OSLockScheduler(self);
    for (int i = 0; i < sStoppedCount; i++) {
        OSThread *t = sStopped[i];
        if (t->tag != OS_THREAD_TAG || t->state == OS_THREAD_STATE_NONE || t->state == OS_THREAD_STATE_MORIBUND) continue; // ended just now
        if (t->requestFlag != OS_THREAD_REQUEST_NONE || t->suspendCounter > 0) continue; // already going
        t->needSuspend++;
        t->requestFlag = OS_THREAD_REQUEST_SUSPEND;
    }
    __OSUnlockScheduler(self);
    OSRestoreInterrupts(interrupts);
}

static void arm(const char *where) {
    if (!sExiting && gUsbldrSaveRedirectActive) {
        stopLeftBehind(); // first: it can be a matter of milliseconds
        sExitThread = OSGetCurrentThread();
        OSMemoryBarrier();
        sExiting = true;
        readQueueStop();
        OSReport("[usbldr exit] guard on (%s)\n", where);
        for (int i = 0; i < sStoppedCount; i++) OSReport("[usbldr exit] \"%s\" asked to stop\n", sStopped[i]->name);
    }
}

// Called from the plugin's application-ends hook, before it removes its layers.
void usbldrExitGuardEnds() {
    arm("application ends");
    for (int i = 0; i < sStoppedCount; i++)
        OSReport("[usbldr exit] \"%s\" %s\n", sStopped[i]->name, sStopped[i]->suspendCounter > 0 ? "has stopped" : "hasn't woken up since");
    if (sCancelled) OSReport("[usbldr exit] %u late calls on redirected files cancelled so far\n", (unsigned) sCancelled);
}

static inline bool guarded(uint32_t handle) {
    return sExiting && (handle & 0xF0000000) == 0x30000000;
}

// See the top of the file. OSReport is safe on game threads.
static void pauseThread(const char *call, const FSAsyncData *asyncData) {
    OSThread *self   = OSGetCurrentThread();
    const char *name = OSGetThreadName(self);
    if (!name) name = "?";
    if (self == sExitThread || (asyncData && asyncData->callback)) {
        OSReport("[usbldr exit] %s on \"%s\": cancelled, not paused\n", call, name);
        return;
    }
    OSReport("[usbldr exit] %s on \"%s\": paused\n", call, name);
    OSSleepTicks(OSMillisecondsToTicks(PAUSE_MS));
    OSReport("[usbldr exit] %s on \"%s\": still running after %d ms, cancelled\n", call, name, PAUSE_MS);
}

// Completes an async FS request with the given status, as coreinit does: the result goes to the request's message
// queue (the app IO queue when a callback is set). The sync variants wait on such a queue too.
FSStatus usbldrCompleteRequest(FSClient *client, FSCmdBlock *block, FSAsyncData *asyncData, FSStatus status) {
    if (!asyncData) return status;
    if (asyncData->callback && !asyncData->ioMsgQueue) asyncData->ioMsgQueue = OSGetDefaultAppIOQueue();
    if (asyncData->ioMsgQueue) {
        FSAsyncResult *result        = &FSGetCmdBlockBody(block)->asyncResult;
        result->asyncData.callback   = asyncData->callback;
        result->asyncData.param      = asyncData->param;
        result->asyncData.ioMsgQueue = asyncData->ioMsgQueue;
        memset(&result->ioMsg, 0, sizeof(result->ioMsg));
        result->ioMsg.data = result;
        result->ioMsg.type = OS_FUNCTION_TYPE_FS_CMD_ASYNC;
        result->client     = client;
        result->block      = block;
        result->status     = status;
        OSMemoryBarrier();
        while (!OSSendMessage(asyncData->ioMsgQueue, (OSMessage *) &result->ioMsg, OS_MESSAGE_FLAGS_NONE)) {}
    }
    return FS_STATUS_OK;
}

#define CANCEL_IF_GUARDED(h)                                                  \
    if (guarded(h)) {                                                         \
        pauseThread(__FUNCTION__, asyncData);                                 \
        sCancelled = sCancelled + 1;                                          \
        return usbldrCompleteRequest(client, block, asyncData, FS_STATUS_CANCELLED); \
    }

// Not declared by wut
extern "C" FSStatus FSIsEofAsync(FSClient *client, FSCmdBlock *block, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData);
extern "C" FSStatus FSRewindDirAsync(FSClient *client, FSCmdBlock *block, FSDirectoryHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData);
extern "C" void FSCancelCommand(FSClient *client, FSCmdBlock *block);
extern "C" void FSCancelAllCommands(FSClient *client);
extern "C" void __PPCExit(uint32_t code);

static inline bool queued(uint32_t handle) { return gUsbldrSaveRedirectActive && !sExiting && (handle & 0xF0000000) == 0x30000000; }

DECL_FUNCTION(void, __PPCExit, uint32_t code) {
    arm("__PPCExit");
    real___PPCExit(code);
}

DECL_FUNCTION(FSStatus, FSReadFileGeneric, FSClient *client, FSCmdBlock *block, uint8_t *buffer, uint32_t size, uint32_t count, uint32_t pos,
              FSFileHandle handle, FSAReadFlag readFlag, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (queued(handle)) return readQueueRead(client, block, buffer, size, count, pos, handle, readFlag, errorMask, asyncData);
    return real_FSReadFileGeneric(client, block, buffer, size, count, pos, handle, readFlag, errorMask, asyncData);
}

void usbldrReadQueueStart() { readQueueInit(real_FSReadFileGeneric); }

// These have nothing to do for reads that ContentRedirectionModule handles, but ours may still be waiting
DECL_FUNCTION(void, FSCancelCommand, FSClient *client, FSCmdBlock *block) {
    if (gUsbldrSaveRedirectActive && block) readQueueCancel(client, block);
    real_FSCancelCommand(client, block);
}
DECL_FUNCTION(void, FSCancelAllCommands, FSClient *client) {
    if (gUsbldrSaveRedirectActive) readQueueCancel(client, nullptr);
    real_FSCancelAllCommands(client);
}
DECL_FUNCTION(FSStatus, FSWriteFileGeneric, FSClient *client, FSCmdBlock *block, const uint8_t *buffer, uint32_t size, uint32_t count, uint32_t pos,
              FSFileHandle handle, FSAWriteFlag writeFlag, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (queued(handle)) readQueueBefore(handle);
    return real_FSWriteFileGeneric(client, block, buffer, size, count, pos, handle, writeFlag, errorMask, asyncData);
}
// ContentRedirectionModule does the work on a thread of the highest priority on the caller's core, so the callback of a
// close (which takes no time) runs before FSCloseFileAsync has returned. The real FS never answers that fast, and Mario &
// Sonic Sochi 2014 relies on it: it notes that it waits for the close only after the call has returned, and the callback
// clears that note. Too early, and the game waited forever on its first screen. So the callback is held back until the
// call has returned and the caller has had a moment to go on.
#define CLOSE_AFTER_US 100
#define CLOSE_MAX_MS   100
enum { CLOSE_FREE, CLOSE_CALLED, CLOSE_RETURNED };
struct LateClose {
    volatile uint32_t state;
    FSAsyncCallback callback;
    uint32_t param;
};
static LateClose sClose[64];

static void resetCloses() { for (auto &c : sClose) c.state = CLOSE_FREE; }

static LateClose *takeClose() { // nullptr if all are in use: then without the delay
    for (auto &c : sClose) if (OSCompareAndSwapAtomic(&c.state, CLOSE_FREE, CLOSE_CALLED)) return &c;
    return nullptr;
}

static void closeDone(FSClient *client, FSCmdBlock *block, FSStatus status, uint32_t param) { // on the callback thread
    auto *c             = (LateClose *) param;
    const auto callback = c->callback;
    const uint32_t arg  = c->param;
    for (int i = 0; c->state != CLOSE_RETURNED && i < CLOSE_MAX_MS * 1000 / CLOSE_AFTER_US; i++) OSSleepTicks(OSMicrosecondsToTicks(CLOSE_AFTER_US));
    OSSleepTicks(OSMicrosecondsToTicks(CLOSE_AFTER_US));
    if (c->state == CLOSE_RETURNED) c->state = CLOSE_FREE; // otherwise never used again: the caller will still write to it
    callback(client, block, status, arg);
}

DECL_FUNCTION(FSStatus, FSCloseFileAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (!queued(handle)) return real_FSCloseFileAsync(client, block, handle, errorMask, asyncData);
    readQueueBefore(handle);
    LateClose *c = asyncData && asyncData->callback ? takeClose() : nullptr;
    if (!c) return real_FSCloseFileAsync(client, block, handle, errorMask, asyncData);
    c->callback      = asyncData->callback;
    c->param         = asyncData->param;
    FSAsyncData mine = *asyncData;
    mine.callback    = closeDone;
    mine.param       = (uint32_t) c;
    FSStatus status  = real_FSCloseFileAsync(client, block, handle, errorMask, &mine);
    if (status != FS_STATUS_OK) c->state = CLOSE_FREE; // refused: there is no callback
    else {
        OSMemoryBarrier();
        c->state = CLOSE_RETURNED;
    }
    return status;
}
// Completes a request that needs no work, with its callback not before the call has returned, as for a close.
static FSStatus completeLater(FSClient *client, FSCmdBlock *block, FSAsyncData *asyncData, FSStatus result) {
    LateClose *c = asyncData && asyncData->callback ? takeClose() : nullptr;
    if (!c) return usbldrCompleteRequest(client, block, asyncData, result);
    c->callback      = asyncData->callback;
    c->param         = asyncData->param;
    FSAsyncData mine = *asyncData;
    mine.callback    = closeDone;
    mine.param       = (uint32_t) c;
    FSStatus status  = usbldrCompleteRequest(client, block, &mine, result);
    OSMemoryBarrier();
    c->state = CLOSE_RETURNED;
    return status;
}

// Reserves space at the end of a file. ContentRedirectionModule doesn't implement it, so it went to the real FS, which
// doesn't know the handle: GAME & WARIO does this for a new save, and got error 150-3039. It's only a reservation: the
// game writes the data itself, and the file on the SD card grows then. The answer is the count, as from the real FS.
extern "C" FSStatus FSAppendFile(FSClient *client, FSCmdBlock *block, uint32_t size, uint32_t count, FSFileHandle handle, FSErrorFlag errorMask);
extern "C" FSStatus FSAppendFileAsync(FSClient *client, FSCmdBlock *block, uint32_t size, uint32_t count, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData);

DECL_FUNCTION(FSStatus, FSAppendFile, FSClient *client, FSCmdBlock *block, uint32_t size, uint32_t count, FSFileHandle handle, FSErrorFlag errorMask) {
    if (!queued(handle)) return real_FSAppendFile(client, block, size, count, handle, errorMask);
    return (FSStatus) count;
}
DECL_FUNCTION(FSStatus, FSAppendFileAsync, FSClient *client, FSCmdBlock *block, uint32_t size, uint32_t count, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (!queued(handle)) return real_FSAppendFileAsync(client, block, size, count, handle, errorMask, asyncData);
    return completeLater(client, block, asyncData, (FSStatus) count);
}
// Undoes what was written to the save since the last flush. Daily Log has no such save folder, so the real FS would answer
// NOT_FOUND, which ends in an error screen, as it did for FSFlushQuota (150-3032). Files on the SD card are written
// for good, so there's nothing to undo. nn_save's SAVERollbackQuota ends up here too.
extern "C" FSStatus FSRollbackQuota(FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask);
extern "C" FSStatus FSRollbackQuotaAsync(FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask, FSAsyncData *asyncData);
static bool isSavePath(const char *path) { return gUsbldrSaveRedirectActive && path && strncmp(path, "/vol/save", 9) == 0; }

DECL_FUNCTION(FSStatus, FSRollbackQuota, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask) {
    if (!isSavePath(path)) return real_FSRollbackQuota(client, block, path, errorMask);
    OSReport("[usbldr save] rollback of %s: nothing to undo\n", path);
    return FS_STATUS_OK;
}
DECL_FUNCTION(FSStatus, FSRollbackQuotaAsync, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    if (!isSavePath(path)) return real_FSRollbackQuotaAsync(client, block, path, errorMask, asyncData);
    OSReport("[usbldr save] rollback of %s: nothing to undo\n", path);
    return completeLater(client, block, asyncData, FS_STATUS_OK);
}
DECL_FUNCTION(FSStatus, FSGetStatFileAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, FSStat *stat, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    return real_FSGetStatFileAsync(client, block, handle, stat, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSSetPosFileAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, uint32_t pos, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (queued(handle)) readQueueBefore(handle);
    return real_FSSetPosFileAsync(client, block, handle, pos, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSGetPosFileAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, uint32_t *pos, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (queued(handle)) readQueueBefore(handle);
    return real_FSGetPosFileAsync(client, block, handle, pos, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSIsEofAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (queued(handle)) readQueueBefore(handle);
    return real_FSIsEofAsync(client, block, handle, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSTruncateFileAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (queued(handle)) readQueueBefore(handle);
    return real_FSTruncateFileAsync(client, block, handle, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSFlushFileAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    return real_FSFlushFileAsync(client, block, handle, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSReadDirAsync, FSClient *client, FSCmdBlock *block, FSDirectoryHandle handle, FSDirectoryEntry *entry, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    return real_FSReadDirAsync(client, block, handle, entry, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSRewindDirAsync, FSClient *client, FSCmdBlock *block, FSDirectoryHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    return real_FSRewindDirAsync(client, block, handle, errorMask, asyncData);
}
DECL_FUNCTION(FSStatus, FSCloseDirAsync, FSClient *client, FSCmdBlock *block, FSDirectoryHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    return real_FSCloseDirAsync(client, block, handle, errorMask, asyncData);
}

#define GUARD(name) WUPS_MUST_REPLACE_FOR_PROCESS(name, WUPS_LOADER_LIBRARY_COREINIT, name, WUPS_FP_TARGET_PROCESS_GAME)
GUARD(__PPCExit);
// Internal coreinit functions behind every FSReadFile*/FSWriteFile* variant (same addresses as ContentRedirectionModule)
WUPS_MUST_REPLACE_PHYSICAL_FOR_PROCESS(FSReadFileGeneric, (0x3201C400 + 0x4ecc0), (0x101C400 + 0x4ecc0), WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_PHYSICAL_FOR_PROCESS(FSWriteFileGeneric, (0x3201C400 + 0x4eec0), (0x101C400 + 0x4eec0), WUPS_FP_TARGET_PROCESS_GAME);
GUARD(FSCancelCommand);
GUARD(FSCancelAllCommands);
GUARD(FSCloseFileAsync);
GUARD(FSAppendFile);
GUARD(FSAppendFileAsync);
GUARD(FSRollbackQuota);
GUARD(FSRollbackQuotaAsync);
GUARD(FSGetStatFileAsync);
GUARD(FSSetPosFileAsync);
GUARD(FSGetPosFileAsync);
GUARD(FSIsEofAsync);
GUARD(FSTruncateFileAsync);
GUARD(FSFlushFileAsync);
GUARD(FSReadDirAsync);
GUARD(FSRewindDirAsync);
GUARD(FSCloseDirAsync);
