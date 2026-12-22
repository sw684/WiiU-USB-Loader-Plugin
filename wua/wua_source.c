#include "wua_source.h"

#include <string.h>
#include <sys/stat.h>

#ifdef __WIIU__
#include <sys/iosupport.h>
int gWuaDirectReads = 1;
extern int _FAT_open_r(struct _reent *r, void *fileStruct, const char *path, int flags, int mode); // libfat
#endif

#ifdef _WIN32
#define STAT_T struct _stat64
#define STATFN _stat64
#define SEEK64(f, o) _fseeki64(f, (long long) (o), SEEK_SET)
#define SEEKEND(f)   _fseeki64(f, 0, SEEK_END)
#define TELL64(f)    ((uint64_t) _ftelli64(f))
#else
#define STAT_T struct stat
#define STATFN stat
#define SEEK64(f, o) fseeko(f, (off_t) (o), SEEK_SET)
#define SEEKEND(f)   fseeko(f, 0, SEEK_END)
#define TELL64(f)    ((uint64_t) ftello(f))
#endif

static int addFile(WuaSource *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    setvbuf(f, NULL, _IONBF, 0); // reads are big and go straight to the caller's buffer
    if (SEEKEND(f) != 0) { fclose(f); return -1; }
    uint64_t size = TELL64(f);
#ifdef __WIIU__
    // A file on libfat: map its runs of sectors, so seeks don't walk the FAT cluster chain (fat_direct.c).
    __handle *h = gWuaDirectReads ? __get_handle(fileno(f)) : NULL;
    if (h && devoptab_list[h->device]->open_r == _FAT_open_r && fatMapInit(&s->map[s->count], h->fileStruct, size) == 0) s->mapped++;
#endif
    s->f[s->count]     = f;
    s->start[s->count] = s->total;
    s->count++;
    s->total += size;
    s->start[s->count] = s->total;
    return 0;
}

int wuaSourceOpen(WuaSource *s, const char *path, char *err, size_t errSize) {
    memset(s, 0, sizeof *s);
    STAT_T st;
    if (STATFN(path, &st) != 0) { snprintf(err, errSize, "not found"); return -1; }
    if (!S_ISDIR(st.st_mode)) {
        if (addFile(s, path) != 0) { snprintf(err, errSize, "can't open the file"); return -1; }
        return 0;
    }
    char p[768];
    for (int i = 0; i < WUA_MAX_CHUNKS; i++) {
        snprintf(p, sizeof p, "%s/%02d", path, i);
        if (STATFN(p, &st) != 0) break;
        if (addFile(s, p) != 0) {
            snprintf(err, errSize, "can't open chunk %02d", i);
            wuaSourceClose(s);
            return -1;
        }
    }
    if (s->count == 0) { snprintf(err, errSize, "folder has no chunk 00"); return -1; }
    return 0;
}

void wuaSourceClose(WuaSource *s) {
#ifdef __WIIU__
    for (int i = 0; i < s->count; i++) fatMapFree(&s->map[i]);
#endif
    for (int i = 0; i < s->count; i++)
        if (s->f[i]) fclose(s->f[i]);
    memset(s, 0, sizeof *s);
}

int wuaSourceRead(void *user, uint64_t offset, void *buf, uint32_t size) {
    WuaSource *s = user;
    uint8_t *out = buf;
    if (offset + size > s->total) return -1;
    int c = 0;
    while (c + 1 < s->count && offset >= s->start[c + 1]) c++;
    while (size) {
        uint64_t in = offset - s->start[c];
        uint64_t avail = s->start[c + 1] - offset;
        uint32_t n = size < avail ? size : (uint32_t) avail;
        int seeked = 0;
#ifdef __WIIU__
        FatMap *m = &s->map[c];
        if (m->count) {
            // A jump: one direct sector read. Continuing the previous read: libfat, positioned from the map (fat_direct.h).
            int jump = in != m->lastEnd;
            m->lastEnd = in + n;
            if (jump) {
                if (fatMapRead(m, in, out, n) != 0) return -1;
                out += n;
                offset += n;
                size -= n;
                c++;
                continue;
            }
            seeked = fatMapSeek(m, in) == 0;
        }
#endif
        if ((!seeked && SEEK64(s->f[c], in) != 0) || fread(out, 1, n, s->f[c]) != n) return -1;
        out += n;
        offset += n;
        size -= n;
        c++;
    }
    return 0;
}
