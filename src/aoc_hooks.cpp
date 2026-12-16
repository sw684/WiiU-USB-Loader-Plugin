// DLC (add-on content, nn_aoc) for USB Loadiine games: the DLC in usb:/wiiu/games/<game>/dlc isn't installed, so the
// real nn_aoc lists nothing (MK8: ListTitle -> count 0). While gUsbldrDlc.active:
//   AOC_ListTitle       adds our DLC title to the real list
//   AOC_OpenTitle       returns gUsbldrDlc.path ("/vol/aoc<title id>"), which main.cpp redirects to dlc/content
//   AOC_CloseTitle      nothing to close
//   AOC_GetPurchaseInfo every content of our DLC is purchased
// Everything else, and other titles, go to the real functions. All calls are logged (OSReport: safe on game threads).
// Signatures and AOCTitle layout as used by ContentRedirectionModule (getAOCPath) and Cemu's nn_aoc.
#include <coreinit/debug.h>
#include <wups.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp: true while a USB Loadiine game runs

struct UsbldrDlc {
    bool active;
    uint64_t titleId;
    uint16_t version;
    uint32_t groupId;
    char path[64];
};
UsbldrDlc gUsbldrDlc = {};

struct AOCTitle {
    uint64_t titleId;      // 0x00
    uint32_t groupId;      // 0x08
    uint16_t titleVersion; // 0x0C
    char path[88];         // 0x0E
    uint8_t padding[2];    // 0x66
};
static_assert(sizeof(AOCTitle) == 0x68, "AOCTitle size");

static bool on() { return gUsbldrSaveRedirectActive; }
static bool ours(uint64_t tid) { return gUsbldrDlc.active && tid == gUsbldrDlc.titleId; }
#define ALOG(FMT, ...) OSReport("[usbldr aoc] " FMT "\n", ##__VA_ARGS__)

DECL_FUNCTION(int32_t, AOC_Initialize) {
    int32_t res = real_AOC_Initialize();
    if (on()) ALOG("Initialize -> %d", (int) res);
    return res;
}

DECL_FUNCTION(int32_t, AOC_Finalize) {
    int32_t res = real_AOC_Finalize();
    if (on()) ALOG("Finalize -> %d", (int) res);
    return res;
}

DECL_FUNCTION(uint32_t, AOC_CalculateWorkBufferSize, uint32_t count) {
    uint32_t res = real_AOC_CalculateWorkBufferSize(count);
    if (on()) ALOG("CalculateWorkBufferSize(%u) -> %u", (unsigned) count, (unsigned) res);
    return res;
}

DECL_FUNCTION(int32_t, AOC_ListTitle, uint32_t *countOut, AOCTitle *list, uint32_t maxCount, void *work, uint32_t workSize) {
    int32_t res = real_AOC_ListTitle(countOut, list, maxCount, work, workSize);
    if (!on()) return res;
    uint32_t real = (res >= 0 && countOut) ? *countOut : 0;
    if (gUsbldrDlc.active && countOut && list) {
        bool listed = false;
        for (uint32_t i = 0; i < real && i < maxCount; i++) listed |= list[i].titleId == gUsbldrDlc.titleId;
        if (!listed && real < maxCount) {
            AOCTitle *t = &list[real];
            memset(t, 0, sizeof *t);
            t->titleId      = gUsbldrDlc.titleId;
            t->groupId      = gUsbldrDlc.groupId;
            t->titleVersion = gUsbldrDlc.version;
            snprintf(t->path, sizeof t->path, "%s", gUsbldrDlc.path);
            *countOut = real + 1;
            res       = 0;
        }
    }
    uint32_t n = countOut ? *countOut : 0;
    ALOG("ListTitle(max %u, work %p/%u) -> %d, count %u (real %u)", (unsigned) maxCount, work, (unsigned) workSize, (int) res,
         (unsigned) n, (unsigned) real);
    for (uint32_t i = 0; list && i < n && i < maxCount && i < 8; i++)
        ALOG("  [%u] %016llX group %08X v%u path %.88s", (unsigned) i, (unsigned long long) list[i].titleId, (unsigned) list[i].groupId,
             (unsigned) list[i].titleVersion, list[i].path);
    return res;
}

DECL_FUNCTION(int32_t, AOC_OpenTitle, char *pathOut, AOCTitle *title, void *work, uint32_t workSize) {
    if (title && ours(title->titleId)) {
        if (pathOut) strcpy(pathOut, gUsbldrDlc.path);
        ALOG("OpenTitle(%016llX) -> 0, path %s (USB)", (unsigned long long) title->titleId, gUsbldrDlc.path);
        return 0;
    }
    int32_t res = real_AOC_OpenTitle(pathOut, title, work, workSize);
    if (on()) ALOG("OpenTitle(%016llX) -> %d, path %s", title ? (unsigned long long) title->titleId : 0ULL, (int) res,
                   (res >= 0 && pathOut) ? pathOut : "-");
    return res;
}

DECL_FUNCTION(int32_t, AOC_CloseTitle, AOCTitle *title) {
    if (title && ours(title->titleId)) {
        ALOG("CloseTitle(%016llX) -> 0 (USB)", (unsigned long long) title->titleId);
        return 0;
    }
    int32_t res = real_AOC_CloseTitle(title);
    if (on()) ALOG("CloseTitle(%016llX) -> %d", title ? (unsigned long long) title->titleId : 0ULL, (int) res);
    return res;
}

DECL_FUNCTION(int32_t, AOC_GetPurchaseInfo, uint32_t *purchased, uint64_t titleId, uint16_t *indices, uint32_t count,
              void *work, uint32_t workSize) {
    int32_t res;
    if (ours(titleId)) {
        for (uint32_t i = 0; purchased && i < count; i++) purchased[i] = 1;
        res = 0;
    } else {
        res = real_AOC_GetPurchaseInfo(purchased, titleId, indices, count, work, workSize);
    }
    if (on()) {
        ALOG("GetPurchaseInfo(%016llX, %u indices) -> %d%s", (unsigned long long) titleId, (unsigned) count, (int) res,
             ours(titleId) ? " (USB: all purchased)" : "");
        for (uint32_t i = 0; indices && i < count && i < 32; i++)
            ALOG("  index %u purchased %u", (unsigned) indices[i], purchased ? (unsigned) purchased[i] : 0u);
    }
    return res;
}

WUPS_MUST_REPLACE_FOR_PROCESS(AOC_Initialize, WUPS_LOADER_LIBRARY_NN_AOC, AOC_Initialize, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(AOC_Finalize, WUPS_LOADER_LIBRARY_NN_AOC, AOC_Finalize, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(AOC_CalculateWorkBufferSize, WUPS_LOADER_LIBRARY_NN_AOC, AOC_CalculateWorkBufferSize, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(AOC_ListTitle, WUPS_LOADER_LIBRARY_NN_AOC, AOC_ListTitle, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(AOC_OpenTitle, WUPS_LOADER_LIBRARY_NN_AOC, AOC_OpenTitle, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(AOC_CloseTitle, WUPS_LOADER_LIBRARY_NN_AOC, AOC_CloseTitle, WUPS_FP_TARGET_PROCESS_GAME);
WUPS_MUST_REPLACE_FOR_PROCESS(AOC_GetPurchaseInfo, WUPS_LOADER_LIBRARY_NN_AOC, AOC_GetPurchaseInfo, WUPS_FP_TARGET_PROCESS_GAME);
