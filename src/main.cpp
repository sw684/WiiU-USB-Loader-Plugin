// WiiU USB Loader plugin.
// When the launcher has started a WiiU USB Loader game (Daily Log as host, code served by the Mocha fork), this plugin
// runs at that app's start and redirects:
//   /vol/content -> usb:/wiiu/games/<game>/content   (FAT32 USB read with libfat over Mocha's raw USB access)
//   /vol/save    -> sd:/wiiu/usbloader/saves/<id>
// The launcher leaves sd:/wiiu/usbloader/pending.txt (line 1: game folder name, line 2: id). The plugin deletes it
// once used, so an ordinary Daily Log start is never touched.
// Rule: nothing here that can run on a game thread may log or use printf (newlib reent crash, phase 4 run 11).
#include "usb_disc.h"
#include "usb_partition.h"

#include <content_redirection/redirection.h>
#include <coreinit/debug.h>
#include <coreinit/title.h>
#include <fat.h>
#include <mocha/mocha.h>
#include <nn/act.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>
#include <wups.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/iosupport.h>
#include <sys/stat.h>

WUPS_PLUGIN_NAME("WiiU USB Loader");
WUPS_PLUGIN_DESCRIPTION("Runs games, updates and DLC from a FAT32 USB drive (usb:/wiiu/games) with the WiiU USB Loader app");
WUPS_PLUGIN_VERSION("v0.7.2"); // keep in step with the app and the release tag
WUPS_PLUGIN_AUTHOR("sw684");
WUPS_PLUGIN_LICENSE("GPL");

WUPS_USE_WUT_DEVOPTAB(); // gives the plugin fs:/vol/external01 (SD card)

#define PENDING_FILE "fs:/vol/external01/wiiu/usbloader/pending.txt"
#define SAVE_ROOT    "fs:/vol/external01/wiiu/usbloader/saves"
#define USB_DEV      "usbldr"

static bool sLogInit          = false;
static bool sMochaInit        = false;
static bool sFatMounted       = false;
static bool sDeviceAdded      = false;
static CRLayerHandle sContent = 0;
static CRLayerHandle sUpdate  = 0;
static CRLayerHandle sDlc     = 0;
static CRLayerHandle sSave    = 0;

#define LOG(FMT, ...) WHBLogPrintf("[usbloadiine plugin] " FMT, ##__VA_ARGS__)

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp
void usbldrInitSaveFixes();            // freespace_hook.cpp

// exit_guard.cpp: late calls on redirected handles while the game exits
void usbldrExitGuardStart();
void usbldrExitGuardEnds();
void usbldrClientFixInit(); // client_fix.cpp: FS clients a game never set up

// aoc_hooks.cpp: the DLC in usb:/wiiu/games/<game>/dlc, answered to the game's nn_aoc calls
struct UsbldrDlc {
    bool active;
    uint64_t titleId;
    uint16_t version;
    uint32_t groupId;
    char path[64]; // "/vol/aoc<title id>": what AOC_OpenTitle returns, redirected to dlc/content
};
extern UsbldrDlc gUsbldrDlc;


static bool isDailyLog(uint64_t tid) {
    return tid == 0x000500101004C000ULL || tid == 0x000500101004C100ULL || tid == 0x000500101004C200ULL;
}

static void mkdirs(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + strlen("fs:/vol/external01/"); *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

static void cleanup() {
    gUsbldrSaveRedirectActive = false;
    if (sSave) { ContentRedirection_RemoveFSLayer(sSave); sSave = 0; }
    gUsbldrDlc.active = false;
    if (sDlc) { ContentRedirection_RemoveFSLayer(sDlc); sDlc = 0; }
    if (sUpdate) { ContentRedirection_RemoveFSLayer(sUpdate); sUpdate = 0; }
    if (sContent) { ContentRedirection_RemoveFSLayer(sContent); sContent = 0; }
    if (sDeviceAdded) {
        int res = -1;
        ContentRedirection_RemoveDevice(USB_DEV ":", &res);
        sDeviceAdded = false;
    }
    if (sFatMounted) {
        fatUnmount(USB_DEV);
        // libfat's unmount doesn't call the disc interface's shutdown(), so libmocha kept this process's USB
        // handles in its globals; the next game then reused dead handles and every raw read failed (run 14).
        UsbLdr_usb_disc_interface.shutdown();
        sFatMounted = false;
    }
    if (sMochaInit) { Mocha_DeInitLibrary(); sMochaInit = false; }
}

// libfat's devoptab as ContentRedirection gets it, with two fixes. These run on game threads: no logging.
static devoptab_t sUsbDev;
static const devoptab_t *sFatDev = nullptr;

// libfat's open_r returns the file struct pointer cast to int. Plugin memory is at 0x80xxxxxx, so that value is
// negative, and ContentRedirection reads any negative result as -errno: every successful open looked like a failure
// (FS_ERROR_MEDIA_ERROR). Return 0 on success instead (the file struct is what libfat's other calls use).
static int usbOpen(struct _reent *r, void *fs, const char *path, int flags, int mode) {
    return sFatDev->open_r(r, fs, path, flags, mode) == -1 ? -1 : 0;
}

// At the end of a directory libfat returns -1 without setting errno; ContentRedirection turns errno 0 into EIO, so
// every finished directory listing became an I/O error. Report the end as ENOENT, like romfs does.
// libfat also lists FAT's "." and ".." entries, which the Wii U file system never returns and ContentRedirection
// passes on as directories: a game that walks its content tree (Donkey Kong Country: Tropical Freeze) recursed into
// "./././..." until its allocator failed. Skip them.
static int usbDirNext(struct _reent *r, DIR_ITER *ds, char *filename, struct stat *st) {
    int res;
    do {
        r->_errno = 0;
        res       = sFatDev->dirnext_r(r, ds, filename, st);
    } while (res == 0 && filename[0] == '.' && (filename[1] == 0 || (filename[1] == '.' && filename[2] == 0)));
    if (res == -1 && r->_errno == 0) r->_errno = ENOENT;
    return res;
}

static void setUp() {
    // Only for a pending WiiU USB Loader launch.
    FILE *f = fopen(PENDING_FILE, "r");
    if (!f) return;
    char game[256] = "", id[64] = "", opts[64] = "";
    if (!fgets(game, sizeof game, f) || !fgets(id, sizeof id, f)) {
        fclose(f);
        LOG("pending.txt malformed");
        remove(PENDING_FILE);
        return;
    }
    // Line 3 (optional), space-separated: "update" when the launcher used update/code, and
    // "dlc=<title id>,<version>,<group id>" when the game folder has a matching dlc/.
    if (!fgets(opts, sizeof opts, f)) opts[0] = 0;
    fclose(f);
    remove(PENDING_FILE); // one launch only
    game[strcspn(game, "\r\n")] = 0;
    id[strcspn(id, "\r\n")]     = 0;
    opts[strcspn(opts, "\r\n")] = 0;
    bool useUpdate = false, useDlc = false;
    unsigned long long dlcTid = 0;
    unsigned dlcVer = 0, dlcGroup = 0;
    for (char *save = nullptr, *tok = strtok_r(opts, " ", &save); tok; tok = strtok_r(nullptr, " ", &save)) {
        if (strcmp(tok, "update") == 0) useUpdate = true;
        else if (sscanf(tok, "dlc=%llx,%u,%x", &dlcTid, &dlcVer, &dlcGroup) == 3) useDlc = true;
    }
    LOG("Pending game: %s (%s)%s%s", game, id, useUpdate ? " with update" : "", useDlc ? " with DLC" : "");

    if (Mocha_InitLibrary() != MOCHA_RESULT_SUCCESS) { LOG("Mocha_InitLibrary failed"); return; }
    sMochaInit = true;

    const DISC_INTERFACE *usb = &UsbLdr_usb_disc_interface;
    if (!usb->startup() || !usb->isInserted()) { LOG("No USB drive"); cleanup(); return; }
    if (!usbMountFat(USB_DEV, usb, 32)) { // 1 MB cache for the FAT and small reads (directory lookups use libfat's name index)
        LOG("libfat mount failed");
        usb->shutdown();
        cleanup();
        return;
    }
    sFatMounted = true;

    const devoptab_t *dev = GetDeviceOpTab(USB_DEV ":/");
    if (!dev || strcmp(dev->name, USB_DEV) != 0) { LOG("devoptab for " USB_DEV " not found"); cleanup(); return; }
    // Same name and deviceData as libfat's own entry, so libfat still finds its partition.
    sFatDev           = dev;
    sUsbDev           = *dev;
    sUsbDev.open_r    = usbOpen;
    sUsbDev.dirnext_r = usbDirNext;
    int res           = -1;
    if (ContentRedirection_AddDevice(&sUsbDev, &res) != CONTENT_REDIRECTION_RESULT_SUCCESS || res < 0) {
        LOG("ContentRedirection_AddDevice failed (%d)", res);
        cleanup();
        return;
    }
    sDeviceAdded = true;

    char content[512];
    snprintf(content, sizeof content, USB_DEV ":/wiiu/games/%s/content", game);
    struct stat st;
    if (stat(content, &st) != 0) { LOG("%s not found", content); cleanup(); return; }
    ContentRedirectionStatus cr = ContentRedirection_AddFSLayer(&sContent, "WiiU USB Loader content", content, FS_LAYER_TYPE_CONTENT_REPLACE);
    if (cr != CONTENT_REDIRECTION_RESULT_SUCCESS) { LOG("content layer failed: %s", ContentRedirection_GetStatusStr(cr)); cleanup(); return; }
    LOG("/vol/content -> %s", content);

    // An update holds only changed and new files: merge it over the base content. ContentRedirection checks the
    // newest layer first and a merge layer falls through to the layers below for files it doesn't have.
    if (useUpdate) {
        char upd[512];
        snprintf(upd, sizeof upd, USB_DEV ":/wiiu/games/%s/update/content", game);
        if (stat(upd, &st) != 0) {
            LOG("%s not found, base content only", upd);
        } else if ((cr = ContentRedirection_AddFSLayer(&sUpdate, "WiiU USB Loader update", upd, FS_LAYER_TYPE_CONTENT_MERGE)) != CONTENT_REDIRECTION_RESULT_SUCCESS) {
            LOG("update layer failed: %s", ContentRedirection_GetStatusStr(cr));
            cleanup(); // the code is the update's: running it on base content would be worse than not starting
            return;
        } else {
            LOG("/vol/content + %s (merge)", upd);
        }
    }

    // DLC: aoc_hooks.cpp lists it to the game and gives AOC_OpenTitle this path; the layer serves it from dlc/content.
    // (FS_LAYER_TYPE_AOC_* can't be used: it asks the real nn_aoc for the path, which fails for DLC that isn't installed.)
    if (useDlc) {
        char dlc[512], target[64];
        snprintf(dlc, sizeof dlc, USB_DEV ":/wiiu/games/%s/dlc/content", game);
        snprintf(target, sizeof target, "/vol/aoc%016llx", dlcTid);
        if (stat(dlc, &st) != 0) {
            LOG("%s not found, no DLC", dlc);
        } else if ((cr = ContentRedirection_AddFSLayerEx(&sDlc, "WiiU USB Loader DLC", target, dlc, FS_LAYER_TYPE_EX_REPLACE_DIRECTORY)) !=
                   CONTENT_REDIRECTION_RESULT_SUCCESS) {
            LOG("DLC layer failed: %s", ContentRedirection_GetStatusStr(cr));
        } else {
            gUsbldrDlc.titleId = dlcTid;
            gUsbldrDlc.version = (uint16_t) dlcVer;
            gUsbldrDlc.groupId = dlcGroup;
            snprintf(gUsbldrDlc.path, sizeof gUsbldrDlc.path, "%s", target);
            gUsbldrDlc.active = true;
            LOG("DLC %016llX v%u group %08X: %s -> %s", dlcTid, dlcVer, dlcGroup, target, dlc);
        }
    }

    // Save layout like RPXLoadingModule: <base>/common and <base>/8000000X (current user's persistent id).
    nn::act::Initialize();
    nn::act::PersistentId pid = nn::act::GetPersistentId();
    nn::act::Finalize();
    char base[256], sub[320];
    snprintf(base, sizeof base, SAVE_ROOT "/%s", id);
    snprintf(sub, sizeof sub, "%s/common", base);
    mkdirs(sub);
    snprintf(sub, sizeof sub, "%s/%08X", base, (unsigned) (0x80000000 | pid));
    mkdirs(sub);
    cr = ContentRedirection_AddFSLayer(&sSave, "WiiU USB Loader save", base, FS_LAYER_TYPE_SAVE_REPLACE);
    if (cr != CONTENT_REDIRECTION_RESULT_SUCCESS) { LOG("save layer failed: %s", ContentRedirection_GetStatusStr(cr)); return; }
    LOG("/vol/save -> %s", base);
    // Daily Log has no save folders of its own, so free-space and quota-flush calls on /vol/save fail unless they go
    // to the SD card too (freespace_hook.cpp; errors 199-9998 and 150-3032 in phase 4).
    gUsbldrSaveRedirectActive = true;
}

INITIALIZE_PLUGIN() {
    usbldrInitSaveFixes();
    if (ContentRedirection_InitLibrary() != CONTENT_REDIRECTION_RESULT_SUCCESS) {
        OSReport("[usbloadiine plugin] ContentRedirection_InitLibrary failed\n");
    }
}

ON_APPLICATION_START() {
    usbldrExitGuardStart();
    if (!isDailyLog(OSGetTitleID())) return; // everything else is left alone
    sLogInit = WHBLogUdpInit();
    WHBLogCafeInit();
    usbldrClientFixInit();
    setUp();
}


ON_APPLICATION_ENDS() {
    usbldrExitGuardEnds(); // before the layers go (exit_guard.cpp)
    cleanup();
    if (sLogInit) {
        WHBLogCafeDeinit();
        WHBLogUdpDeinit();
        sLogInit = false;
    }
}
