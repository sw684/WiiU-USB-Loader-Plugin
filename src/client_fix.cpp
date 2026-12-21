// Some games use FS clients that were never set up. Shantae: Half-Genie Hero passes its file thread's client and
// the client it gives ErrEula to FS calls without ever calling FSAddClient on them (both are still all zero when the
// game starts, and the game never adds them). Its /vol/content files still work, because ContentRedirection serves
// them without the real client, but the first file the real FS has to open (ErrEula's erreula.pack) jumps through
// the client's empty command queue handler: "Invalid instruction fetch from 0x00000000" in ContentRedirection's IO
// thread. Why the game skips FSAddClient when run this way is not known.
//
// A client whose command queue has no handler can never work, so the first FS call on one adds it first. The game also
// deletes these clients when it exits, including ones it never used; the real FSDelClient then reports "double
// deletion of the client", marks the client fatal and the exit hangs before the Wii U Menu comes back. So deleting a
// client that was never set up just succeeds. Only in the game process, only while a USB game is set up, and only for
// clients with no handler: other calls are unchanged.
#include <coreinit/filesystem.h>
#include <coreinit/mutex.h>
#include <wups.h>

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp: true while a USB game is set up

static OSMutex sClientMutex;

void usbldrClientFixInit() { OSInitMutex(&sClientMutex); }

// FSClientBody: the FSClient rounded up to 0x40; the command queue is at 0x1480 and its handler at 0x34 inside it.
static inline volatile uint32_t *queueHandler(FSClient *client) {
    return (volatile uint32_t *) (((((uint32_t) client) + 0x3F) & ~0x3Fu) + 0x1480 + 0x34);
}

// No logging here: this runs on game threads (see the rules in CLAUDE.md).
static void ensureClient(FSClient *client) {
    if (!gUsbldrSaveRedirectActive || !client || *queueHandler(client) != 0) {
        return;
    }
    OSLockMutex(&sClientMutex);
    if (*queueHandler(client) == 0) {
        FSAddClient(client, FS_ERROR_FLAG_NONE);
    }
    OSUnlockMutex(&sClientMutex);
}

DECL_FUNCTION(FSStatus, FSOpenFileExAsync, FSClient *client, FSCmdBlock *block, const char *path, const char *mode,
              FSMode createMode, FSOpenFileFlags openFlag, uint32_t preallocSize, FSFileHandle *handle,
              FSErrorFlag errorMask, FSAsyncData *asyncData) {
    ensureClient(client);
    return real_FSOpenFileExAsync(client, block, path, mode, createMode, openFlag, preallocSize, handle, errorMask, asyncData);
}

DECL_FUNCTION(FSStatus, FSOpenDirAsync, FSClient *client, FSCmdBlock *block, const char *path, FSDirectoryHandle *handle,
              FSErrorFlag errorMask, FSAsyncData *asyncData) {
    ensureClient(client);
    return real_FSOpenDirAsync(client, block, path, handle, errorMask, asyncData);
}

DECL_FUNCTION(FSStatus, FSGetStatAsync, FSClient *client, FSCmdBlock *block, const char *path, FSStat *stat,
              FSErrorFlag errorMask, FSAsyncData *asyncData) {
    ensureClient(client);
    return real_FSGetStatAsync(client, block, path, stat, errorMask, asyncData);
}

DECL_FUNCTION(FSStatus, FSChangeDirAsync, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask,
              FSAsyncData *asyncData) {
    ensureClient(client);
    return real_FSChangeDirAsync(client, block, path, errorMask, asyncData);
}

DECL_FUNCTION(FSStatus, FSMakeDirAsync, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask,
              FSAsyncData *asyncData) {
    ensureClient(client);
    return real_FSMakeDirAsync(client, block, path, errorMask, asyncData);
}

DECL_FUNCTION(FSStatus, FSDelClient, FSClient *client, FSErrorFlag errorMask) {
    if (gUsbldrSaveRedirectActive && client && *queueHandler(client) == 0) {
        return FS_STATUS_OK;
    }
    return real_FSDelClient(client, errorMask);
}

WUPS_MUST_REPLACE_FOR_PROCESS(FSOpenFileExAsync, WUPS_LOADER_LIBRARY_COREINIT, FSOpenFileExAsync, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSOpenDirAsync, WUPS_LOADER_LIBRARY_COREINIT, FSOpenDirAsync, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSGetStatAsync, WUPS_LOADER_LIBRARY_COREINIT, FSGetStatAsync, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSChangeDirAsync, WUPS_LOADER_LIBRARY_COREINIT, FSChangeDirAsync, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSMakeDirAsync, WUPS_LOADER_LIBRARY_COREINIT, FSMakeDirAsync, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSDelClient, WUPS_LOADER_LIBRARY_COREINIT, FSDelClient, WUPS_FP_TARGET_PROCESS_GAME);
