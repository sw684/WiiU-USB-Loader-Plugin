// WiiU USB Loader plugin.
// When the launcher has started a WiiU USB Loader game (Daily Log as host, code served by the app's IOSU part), this plugin
// runs at that app's start and redirects:
//   /vol/content -> usb:/wiiu/games/<game>/content   (FAT32 or NTFS USB drive, over Mocha's raw USB access)
//                   or <base title>/content in usb:/wiiu/games/<archive>, decompressed here (wua_device.cpp, wua/)
//   /vol/save    -> sd:/wiiu/usbloader/saves/<id>
// The launcher leaves a note, in memory or as sd:/wiiu/usbloader/pending.txt (line 1: game folder or
// archive name, line 2: id, line 3: options). The plugin deletes it
// once used, so an ordinary Daily Log start is never touched.
// Rule: nothing here that can run on a game thread may log or use printf (newlib reent crash, phase 4 run 11).
#include "ntfs_dev.h"
#include "usb_disc.h"
#include "usb_partition.h"
#include "wua_device.h"
#include "decode_workers.h"
#include "read_queue.h"

#include <content_redirection/redirection.h>
#include <coreinit/debug.h>
#include <coreinit/ios.h>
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
WUPS_PLUGIN_DESCRIPTION("Runs games, updates and DLC from a FAT32 or NTFS USB drive (folders and .wua files in usb:/wiiu/games) with the WiiU USB Loader app");
WUPS_PLUGIN_VERSION("v0.12.2"); // keep in step with the app, the Stroopwafel plugin and the release tag
WUPS_PLUGIN_AUTHOR("sw684");
WUPS_PLUGIN_LICENSE("GPL");

WUPS_USE_WUT_DEVOPTAB(); // gives the plugin fs:/vol/external01 (SD card)

#define PENDING_FILE "fs:/vol/external01/wiiu/usbloader/pending.txt"
#define SAVE_ROOT    "fs:/vol/external01/wiiu/usbloader/saves"
#define USB_DEV      "usbldr"

static bool sLogInit          = false;
static bool sMochaInit        = false;
static bool sFatMounted       = false;
static bool sWuaOpen          = false;
static const char *sDevice    = nullptr; // device given to ContentRedirection: USB_DEV ":" or WUA_DEV ":"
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
void usbldrReadQueueStart(); // exit_guard.cpp
void usbldrClientFixInit(); // client_fix.cpp: FS clients a game never set up
void usbldrCwdFixInit();    // cwd_fix.cpp: moves into a subfolder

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
    if (sDevice) {
        int res = -1;
        ContentRedirection_RemoveDevice(sDevice, &res);
        sDevice = nullptr;
    }
    if (sWuaOpen) {
        uint64_t blocks, reads, raw;
        wuaDeviceStats(&blocks, &reads, &raw);
        LOG("WUA: %llu blocks decompressed (%llu MB), %llu archive reads (%llu MB)", (unsigned long long) blocks,
            (unsigned long long) (blocks * 64 / 1024), (unsigned long long) reads, (unsigned long long) (raw >> 20));
        bool ra;
        uint64_t fromBuffer, direct, ahead;
        wuaDeviceReadAheadStats(&ra, &fromBuffer, &direct, &ahead);
        if (ra)
            LOG("read-ahead: %llu MB served from its buffers, %llu MB read directly, %llu MB read ahead",
                (unsigned long long) (fromBuffer >> 20), (unsigned long long) (direct >> 20), (unsigned long long) (ahead >> 20));
        else
            LOG("read-ahead: off (out of memory)");
        uint32_t batches, boosts, longest;
        decodeWorkersStats(&batches, &boosts, &longest);
        LOG("decompression: %u big reads on the workers, %u boosted, longest %u ms", (unsigned) batches, (unsigned) boosts, (unsigned) longest);
        wuaDeviceClose();
        sWuaOpen = false;
    }
    if (sFatMounted) {
        // Only the USB handles: they belong to this process (the next game reused dead ones, run 14). The mount stays
        // until setUp() drops it, as the game's last threads may still have files open here.
        UsbLdr_usb_disc_interface.shutdown();
        sFatMounted = false;
    }
    if (sMochaInit) { Mocha_DeInitLibrary(); sMochaInit = false; }
    uint32_t reads, longest, calls, cancelled;
    readQueueStats(&reads, &longest, &calls, &cancelled);
    if (reads) LOG("background reads: %u, at most %u at once; %u cancel calls, %u reads cancelled", (unsigned) reads, (unsigned) longest, (unsigned) calls, (unsigned) cancelled);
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
//
// With an update, a base content folder also leaves out what the update's folder of the same path has. The merge layer
// lists the update's entries first and should skip those names in the base folder, but ContentRedirectionModule
// (v0.2.9, FSWrapperMergeDirsWithParent) decides that with a flag in malloc'd memory it never sets: with leftover
// data there, a name was listed twice. Donkey Kong Country: Tropical Freeze then registered every level twice and
// crashed, depending on what was in memory.
#define DIR_EXTRA_ALIGN 8
struct DirExtra { size_t len; char path[512]; }; // the update's folder and a '/', len 0: nothing to leave out
static char sMergeBase[512], sMergeUpd[512];     // content folders with the device name; empty: no update

static size_t dirExtraOffset() { return (sFatDev->dirStateSize + DIR_EXTRA_ALIGN - 1) & ~(size_t) (DIR_EXTRA_ALIGN - 1); }
static DirExtra *dirExtra(DIR_ITER *ds) { return (DirExtra *) ((char *) ds->dirStruct + dirExtraOffset()); }

static DIR_ITER *usbDirOpen(struct _reent *r, DIR_ITER *ds, const char *path) {
    DirExtra *x = dirExtra(ds);
    x->len      = 0;
    const size_t b = strlen(sMergeBase), u = strlen(sMergeUpd);
    if (b && strncmp(path, sMergeBase, b) == 0 && (path[b] == 0 || path[b] == '/')) {
        const size_t rest = strlen(path + b);
        if (u + rest + 2 <= sizeof x->path) {
            memcpy(x->path, sMergeUpd, u);
            memcpy(x->path + u, path + b, rest + 1);
            struct stat st;
            if (sFatDev->stat_r(r, x->path, &st) == 0 && S_ISDIR(st.st_mode)) {
                x->len = u + rest;
                if (x->path[x->len - 1] != '/') x->path[x->len++] = '/';
            }
            r->_errno = 0;
        }
    }
    return sFatDev->diropen_r(r, ds, path);
}

static bool inUpdate(struct _reent *r, DirExtra *x, const char *name) {
    const size_t n = strlen(name);
    if (!x->len || x->len + n >= sizeof x->path) return false;
    memcpy(x->path + x->len, name, n + 1);
    struct stat st;
    return sFatDev->stat_r(r, x->path, &st) == 0;
}

static int usbDirNext(struct _reent *r, DIR_ITER *ds, char *filename, struct stat *st) {
    int res;
    do {
        r->_errno = 0;
        res       = sFatDev->dirnext_r(r, ds, filename, st);
    } while (res == 0 && ((filename[0] == '.' && (filename[1] == 0 || (filename[1] == '.' && filename[2] == 0))) ||
                          inUpdate(r, dirExtra(ds), filename)));
    if (res == -1 && r->_errno == 0) r->_errno = ENOENT;
    return res;
}

// A folder in the archive (path "wualdr:/...") or on the USB drive.
static bool dirExists(const char *path) {
    if (sWuaOpen) return wuaDeviceIsDir(path + strlen(WUA_DEV ":/"));
    struct stat st;
    return stat(path, &st) == 0;
}

// The app's note about the game it started. The Stroopwafel plugin (5usbldr.ipx) keeps it in memory; without that, it's in
// a file. Either way it's for one launch only. Returns false if there's none: Daily Log was started by itself.
#define LAUNCH_MAX 1024 // USBLDR_LAUNCH_MAX in the app's ios_patch.h
static bool takeNote(char *out) { // LAUNCH_MAX + 1 bytes
    static uint32_t in[16] __attribute__((aligned(0x40)));
    static char text[LAUNCH_MAX] __attribute__((aligned(0x40)));
    size_t n = 0;
    int fd   = IOS_Open("/dev/usbldr", (IOSOpenMode) 0);
    if (fd >= 0) {
        in[0]   = 0xE5; // IPC_USBLDR_TAKE_LAUNCH
        int res = IOS_Ioctl(fd, 100, in, 4, text, sizeof text);
        IOS_Close(fd);
        if (res > 0 && res <= LAUNCH_MAX) n = (size_t) res;
        else if (res != 0) LOG("launch note: error %d", res);
    }
    const bool memory = n != 0;
    if (memory) memcpy(out, text, n);
    else {
        FILE *f = fopen(PENDING_FILE, "r");
        if (!f) return false;
        n = fread(out, 1, LAUNCH_MAX, f);
        fclose(f);
        remove(PENDING_FILE);
    }
    out[n] = 0;
    LOG("launch note: %u bytes from %s (/dev/usbldr: %d)", (unsigned) n, memory ? "memory" : "pending.txt", fd);
    return true;
}

// Cuts off the next line. Never null: at the end it's empty
static char *nextLine(char **rest) {
    char *line = *rest, *end = line + strcspn(line, "\n");
    *rest = *end ? end + 1 : end;
    *end  = 0;
    line[strcspn(line, "\r")] = 0;
    return line;
}

static void setUp() {
    // Only for a pending WiiU USB Loader launch.
    static char note[LAUNCH_MAX + 1];
    if (!takeNote(note)) return;
    // Line 1: the game's folder or archive, line 2: its id.
    // Line 3 (optional), space-separated: "update" when the launcher used update/code, and
    // "dlc=<title id>,<version>,<group id>" when the game folder has a matching dlc/. For a WUA: "wua=<base title
    // folder>", "update=<title folder>", the same dlc=, and "dlcdir=<title folder>". Also "drive=<partition>": the USB
    // partition the app uses (usb_partition.h). Without it, the one automatic detection picks.
    char *rest = note;
    char game[256], id[64];
    const int gameLen = snprintf(game, sizeof game, "%s", nextLine(&rest));
    const int idLen   = snprintf(id, sizeof id, "%s", nextLine(&rest));
    char *opts = nextLine(&rest);
    if (gameLen <= 0 || gameLen >= (int) sizeof game || idLen <= 0 || idLen >= (int) sizeof id) { LOG("launch note malformed"); return; }
    bool useUpdate = false, useDlc = false;
    char wuaBase[64] = "", wuaUpd[64] = "", wuaDlc[64] = "", drive[USB_PARTITION_TEXT] = "";
    unsigned long long dlcTid = 0;
    unsigned dlcVer = 0, dlcGroup = 0;
    for (char *save = nullptr, *tok = strtok_r(opts, " ", &save); tok; tok = strtok_r(nullptr, " ", &save)) {
        if (strcmp(tok, "update") == 0) useUpdate = true;
        else if (strncmp(tok, "update=", 7) == 0) { useUpdate = true; snprintf(wuaUpd, sizeof wuaUpd, "%s", tok + 7); }
        else if (strncmp(tok, "wua=", 4) == 0) snprintf(wuaBase, sizeof wuaBase, "%s", tok + 4);
        else if (strncmp(tok, "drive=", 6) == 0) snprintf(drive, sizeof drive, "%s", tok + 6);
        else if (strncmp(tok, "dlcdir=", 7) == 0) snprintf(wuaDlc, sizeof wuaDlc, "%s", tok + 7);
        else if (sscanf(tok, "dlc=%llx,%u,%x", &dlcTid, &dlcVer, &dlcGroup) == 3) useDlc = true;
    }
    const bool isWua = wuaBase[0] != 0;
    if (isWua && ((useUpdate && !wuaUpd[0]) || (useDlc && !wuaDlc[0]))) { LOG("launch note malformed"); return; }
    LOG("Pending game: %s (%s)%s%s", game, id, useUpdate ? " with update" : "", useDlc ? " with DLC" : "");

    if (Mocha_InitLibrary() != MOCHA_RESULT_SUCCESS) { LOG("Mocha_InitLibrary failed"); return; }
    sMochaInit = true;

    // Folder games: 1 MB cache for the FAT and small reads (directory lookups use libfat's name index). A WUA has its
    // own directory in memory and its big reads bypass the cache: 256 KB.
    usbForget(USB_DEV); // the last game's mount: this one can be on another drive
    if (!usbMountText(USB_DEV, drive, isWua ? 8 : 32)) {
        LOG("can't mount the USB drive (%s)", drive[0] ? drive : "automatic");
        cleanup();
        return;
    }
    sFatMounted = true;
    LOG("USB drive: %s, %s, %u-byte sectors", usbDiscDevicePath(), ntfsIsDevice(GetDeviceOpTab(USB_DEV ":/")) ? "NTFS" : "FAT",
        (unsigned) usbDiscSectorSize());

    const devoptab_t *dev = GetDeviceOpTab(USB_DEV ":/");
    if (!dev || strcmp(dev->name, USB_DEV) != 0) { LOG("devoptab for " USB_DEV " not found"); cleanup(); return; }
    // What ContentRedirection gets: the archive as a read-only device, or libfat's device with fixes.
    const devoptab_t *crDev = &sUsbDev;
    if (isWua) {
        char path[512], err[160];
        struct stat st;
        snprintf(path, sizeof path, USB_DEV ":/wiiu/games/%s", game);
        if (stat(path, &st) != 0) snprintf(path, sizeof path, USB_DEV ":/wiiu/wua/%s", game); // where archives went up to v0.9.1
        if (!wuaDeviceOpen(dev, path, err, sizeof err)) { LOG("can't open %s: %s", path, err); cleanup(); return; }
        sWuaOpen   = true;
        int chunks = 0, mapped = wuaDeviceMappedChunks(&chunks);
        LOG("%s: %d chunk(s), %d with fast seeks (sector map)", game, chunks, mapped);
        crDev = wuaDeviceTab();
    }
    // Same name and deviceData as libfat's own entry, so libfat still finds its partition.
    sFatDev           = dev;
    sUsbDev           = *dev;
    sUsbDev.open_r    = usbOpen;
    sUsbDev.dirnext_r = usbDirNext;
    sUsbDev.diropen_r = usbDirOpen;
    sUsbDev.dirStateSize = dirExtraOffset() + sizeof(DirExtra);
    sMergeBase[0] = sMergeUpd[0] = 0;
    int res           = -1;
    if (ContentRedirection_AddDevice(crDev, &res) != CONTENT_REDIRECTION_RESULT_SUCCESS || res < 0) {
        LOG("ContentRedirection_AddDevice failed (%d)", res);
        cleanup();
        return;
    }
    sDevice = isWua ? WUA_DEV ":" : USB_DEV ":";

    char content[512];
    if (isWua) snprintf(content, sizeof content, WUA_DEV ":/%s/content", wuaBase);
    else snprintf(content, sizeof content, USB_DEV ":/wiiu/games/%s/content", game);
    if (!dirExists(content)) { LOG("%s not found", content); cleanup(); return; }
    ContentRedirectionStatus cr = ContentRedirection_AddFSLayer(&sContent, "WiiU USB Loader content", content, FS_LAYER_TYPE_CONTENT_REPLACE);
    if (cr != CONTENT_REDIRECTION_RESULT_SUCCESS) { LOG("content layer failed: %s", ContentRedirection_GetStatusStr(cr)); cleanup(); return; }
    LOG("/vol/content -> %s", content);

    // An update holds only changed and new files: merge it over the base content. ContentRedirection checks the
    // newest layer first and a merge layer falls through to the layers below for files it doesn't have.
    if (useUpdate) {
        char upd[512];
        if (isWua) snprintf(upd, sizeof upd, WUA_DEV ":/%s/content", wuaUpd);
        else snprintf(upd, sizeof upd, USB_DEV ":/wiiu/games/%s/update/content", game);
        if (!dirExists(upd)) {
            LOG("%s not found, base content only", upd);
        } else if ((cr = ContentRedirection_AddFSLayer(&sUpdate, "WiiU USB Loader update", upd, FS_LAYER_TYPE_CONTENT_MERGE)) != CONTENT_REDIRECTION_RESULT_SUCCESS) {
            LOG("update layer failed: %s", ContentRedirection_GetStatusStr(cr));
            cleanup(); // the code is the update's: running it on base content would be worse than not starting
            return;
        } else {
            LOG("/vol/content + %s (merge)", upd);
            if (isWua) {
                wuaDeviceSetMerge(content + strlen(WUA_DEV ":/"), upd + strlen(WUA_DEV ":/"));
            } else {
                snprintf(sMergeBase, sizeof sMergeBase, "%s", content);
                snprintf(sMergeUpd, sizeof sMergeUpd, "%s", upd);
            }
        }
    }

    // DLC: aoc_hooks.cpp lists it to the game and gives AOC_OpenTitle this path; the layer serves it from dlc/content.
    // (FS_LAYER_TYPE_AOC_* can't be used: it asks the real nn_aoc for the path, which fails for DLC that isn't installed.)
    if (useDlc) {
        char dlc[512], target[64];
        if (isWua) snprintf(dlc, sizeof dlc, WUA_DEV ":/%s/content", wuaDlc);
        else snprintf(dlc, sizeof dlc, USB_DEV ":/wiiu/games/%s/dlc/content", game);
        snprintf(target, sizeof target, "/vol/aoc%016llx", dlcTid);
        if (!dirExists(dlc)) {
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
    usbldrCwdFixInit();
    usbldrReadQueueStart();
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
