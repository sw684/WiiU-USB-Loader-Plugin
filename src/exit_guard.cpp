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
#include <coreinit/cache.h>
#include <coreinit/debug.h>
#include <coreinit/filesystem.h>
#include <coreinit/filesystem_fsa.h>
#include <coreinit/messagequeue.h>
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

void usbldrExitGuardStart() {
    sExiting    = false;
    sCancelled  = 0;
    sExitThread = nullptr;
}

static void arm(const char *where) {
    if (!sExiting && gUsbldrSaveRedirectActive) {
        sExitThread = OSGetCurrentThread();
        OSMemoryBarrier();
        sExiting = true;
        readQueueStop();
        OSReport("[usbldr exit] guard on (%s)\n", where);
    }
}

// Called from the plugin's application-ends hook, before it removes its layers.
void usbldrExitGuardEnds() {
    arm("application ends");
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
DECL_FUNCTION(FSStatus, FSCloseFileAsync, FSClient *client, FSCmdBlock *block, FSFileHandle handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    CANCEL_IF_GUARDED(handle);
    if (queued(handle)) readQueueBefore(handle);
    return real_FSCloseFileAsync(client, block, handle, errorMask, asyncData);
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
GUARD(FSGetStatFileAsync);
GUARD(FSSetPosFileAsync);
GUARD(FSGetPosFileAsync);
GUARD(FSIsEofAsync);
GUARD(FSTruncateFileAsync);
GUARD(FSFlushFileAsync);
GUARD(FSReadDirAsync);
GUARD(FSRewindDirAsync);
GUARD(FSCloseDirAsync);
