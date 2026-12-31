// WayForward's engine (Shantae: Half-Genie Hero, Shantae: Risky's Revenge) sets up its file system only if no FS
// client exists yet: wfFileReader::Init() starts with "if (FSGetClientNum() > 0) return;" and only then calls FSInit,
// adds its six FS clients, initialises its three command blocks and sets their state-change callbacks. In an Aroma
// game process, plugins and modules have already added FS clients of their own, so the game skips all of that and
// later uses clients and command blocks that are still zero:
//  - Half-Genie Hero: the first file the real FS has to open (ErrEula's erreula.pack) jumps through the client's empty
//    command-queue handler (crash at address 0 in ContentRedirection's IO thread); at exit, deleting a client that was
//    never added marks it fatal and the exit hangs.
//  - Risky's Revenge: "FS: invalid command block was used" and error 150-3030 when it reaches its save.
//
// So while a USB game is set up, FSGetClientNum counts only the clients in the game's own memory, as it would on a
// console without Aroma. Clients added by plugins and modules live in Aroma's memory above 0x80000000.
#include <coreinit/filesystem.h>
#include <wups.h>

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp: true while a USB game is set up
void usbldrCwdForget(FSClient *client); // cwd_fix.cpp

static int32_t sGameClients = 0; // FS clients in game memory added since this app started

static bool inGameMemory(FSClient *client) {
    uint32_t a = (uint32_t) client;
    return a >= 0x10000000 && a < 0x80000000;
}

// Called at app start (main.cpp), before the game's code runs.
void usbldrClientFixInit() { __atomic_store_n(&sGameClients, 0, __ATOMIC_SEQ_CST); }

// No logging in these hooks: they run on game threads (see the rules in CLAUDE.md).
// FSAddClient goes through FSAddClientEx, so only that one is counted.
DECL_FUNCTION(FSStatus, FSAddClientEx, FSClient *client, uint32_t attachFlags, FSErrorFlag errorMask) {
    FSStatus res = real_FSAddClientEx(client, attachFlags, errorMask);
    if (res == FS_STATUS_OK) usbldrCwdForget(client);
    if (res == FS_STATUS_OK && inGameMemory(client)) {
        __atomic_fetch_add(&sGameClients, 1, __ATOMIC_SEQ_CST);
    }
    return res;
}

DECL_FUNCTION(FSStatus, FSDelClient, FSClient *client, FSErrorFlag errorMask) {
    FSStatus res = real_FSDelClient(client, errorMask);
    if (res == FS_STATUS_OK) usbldrCwdForget(client);
    if (res == FS_STATUS_OK && inGameMemory(client) && __atomic_load_n(&sGameClients, __ATOMIC_SEQ_CST) > 0) {
        __atomic_fetch_sub(&sGameClients, 1, __ATOMIC_SEQ_CST);
    }
    return res;
}

DECL_FUNCTION(uint32_t, FSGetClientNum) {
    if (gUsbldrSaveRedirectActive) {
        return (uint32_t) __atomic_load_n(&sGameClients, __ATOMIC_SEQ_CST);
    }
    return real_FSGetClientNum();
}

WUPS_MUST_REPLACE_FOR_PROCESS(FSAddClientEx, WUPS_LOADER_LIBRARY_COREINIT, FSAddClientEx, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSDelClient, WUPS_LOADER_LIBRARY_COREINIT, FSDelClient, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(FSGetClientNum, WUPS_LOADER_LIBRARY_COREINIT, FSGetClientNum, WUPS_FP_TARGET_PROCESS_GAME);
