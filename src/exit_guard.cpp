// Exit guard. When a game exits, ContentRedirectionModule clears its layers and stops its IO threads
// (WUMS_APPLICATION_ENDS) while game threads may still be using redirected files. Their next call with a
// ContentRedirection handle (0x3xxxxxxx) then goes to the real FS, which returns INVALID_FILE_HANDLE; that error isn't
// in the game's error mask, so the FS client goes fatal (error 150-3039). MK8 crashed that way when closed after a
// race: its video player was still streaming a movie (READ_FILE hnd 0x30786000), then H264DECEnd crashed.
// From the exit request on, calls on redirected handles get every error added to their mask, so a late call returns
// an ordinary error instead. Nothing changes while the game runs. No logging (game threads).
#include <coreinit/filesystem.h>
#include <wups.h>

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp: true while a USB game is set up

static bool sExiting = false;

static inline FSErrorFlag guard(uint32_t handle, FSErrorFlag mask) {
    return (sExiting && (handle & 0xF0000000) == 0x30000000) ? FS_ERROR_FLAG_ALL : mask;
}

void usbldrExitGuardStart() { sExiting = false; }
void usbldrExitGuardRequestsExit() { sExiting = gUsbldrSaveRedirectActive; }

DECL_FUNCTION(FSStatus, FSReadFile, FSClient *c, FSCmdBlock *b, uint8_t *buf, uint32_t size, uint32_t count, FSFileHandle h, uint32_t unk, FSErrorFlag m) {
    return real_FSReadFile(c, b, buf, size, count, h, unk, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSReadFileAsync, FSClient *c, FSCmdBlock *b, uint8_t *buf, uint32_t size, uint32_t count, FSFileHandle h, uint32_t unk, FSErrorFlag m, FSAsyncData *a) {
    return real_FSReadFileAsync(c, b, buf, size, count, h, unk, guard(h, m), a);
}
DECL_FUNCTION(FSStatus, FSReadFileWithPos, FSClient *c, FSCmdBlock *b, uint8_t *buf, uint32_t size, uint32_t count, uint32_t pos, FSFileHandle h, uint32_t unk, FSErrorFlag m) {
    return real_FSReadFileWithPos(c, b, buf, size, count, pos, h, unk, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSReadFileWithPosAsync, FSClient *c, FSCmdBlock *b, uint8_t *buf, uint32_t size, uint32_t count, uint32_t pos, FSFileHandle h, uint32_t unk, FSErrorFlag m, FSAsyncData *a) {
    return real_FSReadFileWithPosAsync(c, b, buf, size, count, pos, h, unk, guard(h, m), a);
}
DECL_FUNCTION(FSStatus, FSCloseFile, FSClient *c, FSCmdBlock *b, FSFileHandle h, FSErrorFlag m) {
    return real_FSCloseFile(c, b, h, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSCloseFileAsync, FSClient *c, FSCmdBlock *b, FSFileHandle h, FSErrorFlag m, FSAsyncData *a) {
    return real_FSCloseFileAsync(c, b, h, guard(h, m), a);
}
DECL_FUNCTION(FSStatus, FSSetPosFile, FSClient *c, FSCmdBlock *b, FSFileHandle h, uint32_t pos, FSErrorFlag m) {
    return real_FSSetPosFile(c, b, h, pos, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSSetPosFileAsync, FSClient *c, FSCmdBlock *b, FSFileHandle h, uint32_t pos, FSErrorFlag m, FSAsyncData *a) {
    return real_FSSetPosFileAsync(c, b, h, pos, guard(h, m), a);
}
DECL_FUNCTION(FSStatus, FSGetPosFile, FSClient *c, FSCmdBlock *b, FSFileHandle h, uint32_t *pos, FSErrorFlag m) {
    return real_FSGetPosFile(c, b, h, pos, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSGetPosFileAsync, FSClient *c, FSCmdBlock *b, FSFileHandle h, uint32_t *pos, FSErrorFlag m, FSAsyncData *a) {
    return real_FSGetPosFileAsync(c, b, h, pos, guard(h, m), a);
}
DECL_FUNCTION(FSStatus, FSGetStatFile, FSClient *c, FSCmdBlock *b, FSFileHandle h, FSStat *st, FSErrorFlag m) {
    return real_FSGetStatFile(c, b, h, st, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSGetStatFileAsync, FSClient *c, FSCmdBlock *b, FSFileHandle h, FSStat *st, FSErrorFlag m, FSAsyncData *a) {
    return real_FSGetStatFileAsync(c, b, h, st, guard(h, m), a);
}
DECL_FUNCTION(FSStatus, FSReadDir, FSClient *c, FSCmdBlock *b, FSDirectoryHandle h, FSDirectoryEntry *e, FSErrorFlag m) {
    return real_FSReadDir(c, b, h, e, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSReadDirAsync, FSClient *c, FSCmdBlock *b, FSDirectoryHandle h, FSDirectoryEntry *e, FSErrorFlag m, FSAsyncData *a) {
    return real_FSReadDirAsync(c, b, h, e, guard(h, m), a);
}
DECL_FUNCTION(FSStatus, FSCloseDir, FSClient *c, FSCmdBlock *b, FSDirectoryHandle h, FSErrorFlag m) {
    return real_FSCloseDir(c, b, h, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSCloseDirAsync, FSClient *c, FSCmdBlock *b, FSDirectoryHandle h, FSErrorFlag m, FSAsyncData *a) {
    return real_FSCloseDirAsync(c, b, h, guard(h, m), a);
}

#define GUARD(name) WUPS_MUST_REPLACE_FOR_PROCESS(name, WUPS_LOADER_LIBRARY_COREINIT, name, WUPS_FP_TARGET_PROCESS_GAME)
GUARD(FSReadFile);
GUARD(FSReadFileAsync);
GUARD(FSReadFileWithPos);
GUARD(FSReadFileWithPosAsync);
GUARD(FSCloseFile);
GUARD(FSCloseFileAsync);
GUARD(FSSetPosFile);
GUARD(FSSetPosFileAsync);
GUARD(FSGetPosFile);
GUARD(FSGetPosFileAsync);
GUARD(FSGetStatFile);
GUARD(FSGetStatFileAsync);
GUARD(FSReadDir);
GUARD(FSReadDirAsync);
GUARD(FSCloseDir);
GUARD(FSCloseDirAsync);

DECL_FUNCTION(FSStatus, FSWriteFile, FSClient *c, FSCmdBlock *b, uint8_t *buf, uint32_t size, uint32_t count, FSFileHandle h, uint32_t unk, FSErrorFlag m) {
    return real_FSWriteFile(c, b, buf, size, count, h, unk, guard(h, m));
}
DECL_FUNCTION(FSStatus, FSWriteFileAsync, FSClient *c, FSCmdBlock *b, uint8_t *buf, uint32_t size, uint32_t count, FSFileHandle h, uint32_t unk, FSErrorFlag m, FSAsyncData *a) {
    return real_FSWriteFileAsync(c, b, buf, size, count, h, unk, guard(h, m), a);
}
GUARD(FSWriteFile);
GUARD(FSWriteFileAsync);
