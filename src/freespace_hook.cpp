// Games check free space in /vol/save before creating a save. ContentRedirection doesn't redirect that query, so it
// hits the host's (Daily Log's) real save area, which has no per-user or common folder: FS_STATUS_NOT_FOUND, and
// Captain Toad shows error 199-9998. Saves really go to the SD card, so ask about the SD card instead.
//
// Only coreinit's FSGetFreeSpaceSizeAsync is patched (the sync version and nn_save go through it), only in the game
// process, and only while a USB Loadiine game is set up. Patching nn_save functions crashed the Wii U Menu (run 8).
#include <coreinit/filesystem.h>
#include <coreinit/mutex.h>
#include <whb/log.h>
#include <wups.h>
#include <cstring>

bool gUsbldrSaveRedirectActive = false; // set by main.cpp once the save layer is in place

DECL_FUNCTION(FSStatus, FSGetFreeSpaceSizeAsync, FSClient *client, FSCmdBlock *block, const char *path,
              uint64_t *outSize, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    // No logging here: this runs on the game's threads, and formatting text with the plugin's C library there
    // crashed the game (null reent in _malloc_r) right after its first save file was created (run 11).
    if (gUsbldrSaveRedirectActive && path && strncmp(path, "/vol/save", 9) == 0) {
        return real_FSGetFreeSpaceSizeAsync(client, block, "/vol/external01", outSize, errorMask, asyncData);
    }
    return real_FSGetFreeSpaceSizeAsync(client, block, path, outSize, errorMask, asyncData);
}

// After writing a save the game flushes the save quota (/vol/save/8000000e/). Daily Log has no such folder, so the
// real flush fails with NOT_FOUND, the FS client goes fatal and the game shows error 150-3032 (run 12). The save
// lives on the SD card, so flush that instead. wut doesn't declare the FS (non-FSA) versions; coreinit exports them.
extern "C" FSStatus FSFlushQuota(FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask);
extern "C" FSStatus FSFlushQuotaAsync(FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask,
                                      FSAsyncData *asyncData);

static const char *saveToSd(const char *path) {
    return (gUsbldrSaveRedirectActive && path && strncmp(path, "/vol/save", 9) == 0) ? "/vol/external01" : path;
}

DECL_FUNCTION(FSStatus, FSFlushQuota, FSClient *client, FSCmdBlock *block, const char *path, FSErrorFlag errorMask) {
    return real_FSFlushQuota(client, block, saveToSd(path), errorMask);
}

DECL_FUNCTION(FSStatus, FSFlushQuotaAsync, FSClient *client, FSCmdBlock *block, const char *path,
              FSErrorFlag errorMask, FSAsyncData *asyncData) {
    return real_FSFlushQuotaAsync(client, block, saveToSd(path), errorMask, asyncData);
}

// ContentRedirection doesn't implement "write at position" (FSWriteFileWithPos): its layer default passes the call to
// the real FS, which doesn't know ContentRedirection's file handles (0x3xxxxxxx). Donkey Kong Country: Tropical Freeze
// saves that way, and got INVALID_FILE_HANDLE -> error 150-3039 (phase 5). For those handles, set the position and do a
// plain write instead; ContentRedirection supports both. One shared command block for the position call, guarded by a
// coreinit mutex (no malloc and no logging on game threads).
static OSMutex sPosMutex;
static FSCmdBlock sPosBlock __attribute__((aligned(0x40)));

void usbldrInitSaveFixes() {
    OSInitMutex(&sPosMutex);
}

static bool isRedirectedHandle(FSFileHandle handle) {
    return gUsbldrSaveRedirectActive && (handle & 0xF0000000) == 0x30000000;
}

static FSStatus setPos(FSClient *client, FSFileHandle handle, uint32_t pos) {
    OSLockMutex(&sPosMutex);
    FSInitCmdBlock(&sPosBlock);
    FSStatus st = FSSetPosFile(client, &sPosBlock, handle, pos, FS_ERROR_FLAG_ALL);
    OSUnlockMutex(&sPosMutex);
    return st;
}

DECL_FUNCTION(FSStatus, FSWriteFileWithPosAsync, FSClient *client, FSCmdBlock *block, uint8_t *buffer, uint32_t size,
              uint32_t count, uint32_t pos, FSFileHandle handle, uint32_t flag, FSErrorFlag errorMask, FSAsyncData *asyncData) {
    if (isRedirectedHandle(handle) && setPos(client, handle, pos) == FS_STATUS_OK) {
        return FSWriteFileAsync(client, block, buffer, size, count, handle, flag, errorMask, asyncData);
    }
    return real_FSWriteFileWithPosAsync(client, block, buffer, size, count, pos, handle, flag, errorMask, asyncData);
}

DECL_FUNCTION(FSStatus, FSWriteFileWithPos, FSClient *client, FSCmdBlock *block, uint8_t *buffer, uint32_t size,
              uint32_t count, uint32_t pos, FSFileHandle handle, uint32_t flag, FSErrorFlag errorMask) {
    if (isRedirectedHandle(handle) && setPos(client, handle, pos) == FS_STATUS_OK) {
        return FSWriteFile(client, block, buffer, size, count, handle, flag, errorMask);
    }
    return real_FSWriteFileWithPos(client, block, buffer, size, count, pos, handle, flag, errorMask);
}

WUPS_MUST_REPLACE_FOR_PROCESS(FSWriteFileWithPosAsync, WUPS_LOADER_LIBRARY_COREINIT, FSWriteFileWithPosAsync,
                              WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSWriteFileWithPos, WUPS_LOADER_LIBRARY_COREINIT, FSWriteFileWithPos,
                              WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSGetFreeSpaceSizeAsync, WUPS_LOADER_LIBRARY_COREINIT, FSGetFreeSpaceSizeAsync,
                              WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSFlushQuota, WUPS_LOADER_LIBRARY_COREINIT, FSFlushQuota, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSFlushQuotaAsync, WUPS_LOADER_LIBRARY_COREINIT, FSFlushQuotaAsync,
                              WUPS_FP_TARGET_PROCESS_GAME);
