// Call of Duty: Ghosts walks through its folders by changing into each one by name: /vol/content, then "english", and
// lists "./" there. ContentRedirectionModule (v0.2.9, setWorkingDir) takes the new current folder as it is given, so it
// becomes "english/" instead of "/vol/content/english/". The game's next request then isn't recognised as one for
// /vol/content, goes to the real file system, which doesn't have the folder, and the game stops at start.
//
// So while a USB game is set up, the current folder of each of its FS clients is followed here, and the module and the
// system are always given the full path.
//
// Just Dance 4 opens its DLC as "/vol/content/../..//vol/aoc0005000c1010ae00/...". The module only looks at how a path
// begins, so it searched the game's content for the DLC, found nothing, and the game crashed. Paths with a ".." part are
// therefore cleaned up in every call that takes a path. So are paths that begin with a doubled slash: the game lists its own
// folder as "//vol/content/" to find its song files, and crashed at the first song when it hadn't found them there.
// All other paths are passed on untouched.
#include "cwd_path.h"

#include <coreinit/debug.h>
#include <coreinit/filesystem.h>
#include <coreinit/mutex.h>
#include <wups.h>

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp: true while a USB game is set up

struct Cwd {
    FSClient *client; // nullptr: free
    char path[FS_MAX_PATH + 1];
};
static Cwd sCwd[32];
static OSMutex sMutex;

// Cleaned paths (two for a rename), held only until the call returns: the module and the system copy the path into the
// request before that. Not on the stack: game threads can have small ones.
static OSMutex sCleanMutex;
static char sClean[2][FS_MAX_PATH + 1];

// Called at app start (main.cpp), before the game's code runs.
void usbldrCwdFixInit() {
    OSInitMutex(&sMutex);
    OSInitMutex(&sCleanMutex);
    for (Cwd &c : sCwd) c.client = nullptr;
}

// A client was added or deleted (client_fix.cpp): one at the same address starts afresh.
void usbldrCwdForget(FSClient *client) {
    if (!gUsbldrSaveRedirectActive) return;
    OSLockMutex(&sMutex);
    for (Cwd &c : sCwd) if (c.client == client) c.client = nullptr;
    OSUnlockMutex(&sMutex);
}

// The full path of a change of folder, or path itself where that isn't known. No stack buffer: game threads can have
// small stacks. The result stays valid until the client's next change of folder.
static const char *fullPath(FSClient *client, const char *path) {
    const bool rewrite = (path[0] != '/' && path[0] != '\\') || isOddPath(path);
    const char *res     = path;
    OSLockMutex(&sMutex);
    Cwd *mine = nullptr, *free = nullptr;
    for (Cwd &c : sCwd) {
        if (c.client == client) mine = &c;
        else if (!c.client) free = &c;
    }
    if (!mine && free) {
        mine          = free;
        mine->client  = client;
        mine->path[0] = '/'; // what ContentRedirectionModule assumes too
        mine->path[1] = 0;
    }
    if (mine) {
        if (!cwdMove(mine->path, sizeof mine->path, path)) mine->client = nullptr;
        else if (rewrite) res = mine->path;
    }
    OSUnlockMutex(&sMutex);
    return res;
}

// FSChangeDir goes through this one too.
DECL_FUNCTION(FSStatus, FSChangeDirAsync, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    if (gUsbldrSaveRedirectActive && client && path) path = fullPath(client, path);
    return real_FSChangeDirAsync(client, block, path, errorMask, asyncData);
}
WUPS_MUST_REPLACE_FOR_PROCESS(FSChangeDirAsync, WUPS_LOADER_LIBRARY_COREINIT, FSChangeDirAsync, WUPS_FP_TARGET_PROCESS_GAME);

// ---- paths with ".." or a doubled slash at the start

static bool needsCleaning(const char *path) { return gUsbldrSaveRedirectActive && path && isOddPath(path); }

static const char *cleaned(FSClient *client, const char *path, int slot) { // with sCleanMutex held
    if (!needsCleaning(path)) return path;
    OSLockMutex(&sMutex);
    const char *cwd = "/";
    for (Cwd &c : sCwd) if (c.client == client) cwd = c.path;
    const bool ok = cleanPath(sClean[slot], sizeof sClean[slot], cwd, path);
    OSUnlockMutex(&sMutex);
    return ok ? sClean[slot] : path;
}

// Makes the call with the cleaned path.
template<typename Call>
static FSStatus withClean(FSClient *client, const char *path, Call call) {
    if (!needsCleaning(path)) return call(path);
    OSLockMutex(&sCleanMutex);
    const FSStatus res = call(cleaned(client, path, 0));
    OSUnlockMutex(&sCleanMutex);
    return res;
}

// The versions without Async and without Ex go through these.
DECL_FUNCTION(FSStatus, FSOpenFileExAsync, FSClient *client, FSCmdBlock *block, const char *path, const char *mode, FSMode createMode,
              FSOpenFileFlags openFlag, uint32_t preallocSize, FSFileHandle *handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    return withClean(client, path, [&](const char *p) {
        return real_FSOpenFileExAsync(client, block, p, mode, createMode, openFlag, preallocSize, handle, errorMask, asyncData);
    });
}
DECL_FUNCTION(FSStatus, FSGetStatAsync, FSClient *client, FSCmdBlock *block, const char *path, FSStat *stat, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    return withClean(client, path, [&](const char *p) { return real_FSGetStatAsync(client, block, p, stat, errorMask, asyncData); });
}
DECL_FUNCTION(FSStatus, FSOpenDirAsync, FSClient *client, FSCmdBlock *block, const char *path, FSDirectoryHandle *handle, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    return withClean(client, path, [&](const char *p) { return real_FSOpenDirAsync(client, block, p, handle, errorMask, asyncData); });
}
DECL_FUNCTION(FSStatus, FSMakeDirAsync, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    return withClean(client, path, [&](const char *p) { return real_FSMakeDirAsync(client, block, p, errorMask, asyncData); });
}
DECL_FUNCTION(FSStatus, FSRemoveAsync, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    return withClean(client, path, [&](const char *p) { return real_FSRemoveAsync(client, block, p, errorMask, asyncData); });
}
DECL_FUNCTION(FSStatus, FSChangeModeAsync, FSClient *client, FSCmdBlock *block, const char *path, FSMode mode, FSMode modeMask, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    return withClean(client, path, [&](const char *p) { return real_FSChangeModeAsync(client, block, p, mode, modeMask, errorMask, asyncData); });
}
DECL_FUNCTION(FSStatus, FSRenameAsync, FSClient *client, FSCmdBlock *block, const char *oldPath, const char *newPath, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    if (!needsCleaning(oldPath) && !needsCleaning(newPath)) return real_FSRenameAsync(client, block, oldPath, newPath, errorMask, asyncData);
    OSLockMutex(&sCleanMutex);
    const FSStatus res = real_FSRenameAsync(client, block, cleaned(client, oldPath, 0), cleaned(client, newPath, 1), errorMask, asyncData);
    OSUnlockMutex(&sCleanMutex);
    return res;
}

#define CLEAN(name) WUPS_MUST_REPLACE_FOR_PROCESS(name, WUPS_LOADER_LIBRARY_COREINIT, name, WUPS_FP_TARGET_PROCESS_GAME)
CLEAN(FSOpenFileExAsync);
CLEAN(FSGetStatAsync);
CLEAN(FSOpenDirAsync);
CLEAN(FSMakeDirAsync);
CLEAN(FSRemoveAsync);
CLEAN(FSChangeModeAsync);
CLEAN(FSRenameAsync);
