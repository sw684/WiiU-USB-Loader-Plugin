// Finds the FAT partition on a USB drive (MBR or GPT) and the drive's sector size. Started from usbtest (phase 1).
// No WHBLogConsoleDraw() here: neither the plugin nor the launcher has an OSScreen console (calling it crashed both).
// Same file in the plugin and the launcher.
#include "usb_partition.h"
#include "usb_disc.h"
#include <fat.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <whb/log.h>

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// "Microsoft basic data" partition type GUID EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, as stored on disk
// (first three fields little-endian). Windows uses it for FAT32, exFAT and NTFS partitions on GPT disks.
static const uint8_t GPT_BASIC_DATA[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                           0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};

#define BUF_SIZE 4096 // largest sector size libfat supports
static uint32_t sMbrLen; // partition length from the MBR, in sectors (diagnostics)

// Reads the partition table in the current sector size. Returns the partition's first sector (0 = whole disk is one
// filesystem) and *bps = the bytes/sector of the FAT boot sector found there (0 if there's none).
static uint32_t scan(const DISC_INTERFACE *usb, uint8_t *buf, uint32_t *bps) {
    const uint32_t ss = usbDiscSectorSize();
    char t[160];
    uint32_t start = 0;
    *bps = 0;
    memset(buf, 0, BUF_SIZE);
    if (!usb->readSectors(0, 1, buf)) { snprintf(t, sizeof t, "diag: [%lu] raw read of sector 0 FAILED", (unsigned long)ss); WHBLogPrint(t); return 0; }
    snprintf(t, sizeof t, "diag: [%lu] sector0 sig=%02X%02X part1 type=0x%02X", (unsigned long)ss, buf[510], buf[511], buf[0x1C2]);
    WHBLogPrint(t);

    if (buf[0x1C2] == 0xEE) {
        // Protective MBR: the real table is GPT. Header at LBA 1.
        memset(buf, 0, BUF_SIZE);
        if (!usb->readSectors(1, 1, buf) || memcmp(buf, "EFI PART", 8) != 0) {
            WHBLogPrint("diag: GPT header not found at LBA 1");
            return 0;
        }
        uint32_t entriesLba = le32(buf + 72), count = le32(buf + 80), entrySize = le32(buf + 84);
        snprintf(t, sizeof t, "diag: GPT, %lu entries of %lu bytes at LBA %lu",
                 (unsigned long)count, (unsigned long)entrySize, (unsigned long)entriesLba);
        WHBLogPrint(t);
        if (entrySize < 128 || entrySize > 512 || count > 128) return 0;
        // Scan up to 32 entries (enough for any USB drive), one sector at a time.
        uint32_t perSector = ss / entrySize, sector = (uint32_t)-1;
        for (uint32_t i = 0; i < count && i < 32 && !start; i++) {
            if (entriesLba + i / perSector != sector) {
                sector = entriesLba + i / perSector;
                if (!usb->readSectors(sector, 1, buf)) { WHBLogPrint("diag: GPT entry read FAILED"); break; }
            }
            const uint8_t *e = buf + (i % perSector) * entrySize;
            if (memcmp(e, GPT_BASIC_DATA, 16) == 0) {
                start = le32(e + 32); // first LBA (low 32 bits: up to 2 TB with 512-byte sectors, 16 TB with 4K)
                snprintf(t, sizeof t, "diag: GPT entry %lu is a basic data partition at LBA %lu",
                         (unsigned long)i, (unsigned long)start);
                WHBLogPrint(t);
            }
        }
        if (!start) { WHBLogPrint("diag: no basic data partition in the GPT"); return 0; }
    } else if (buf[0x1C2] != 0) {
        start   = le32(buf + 0x1C6);
        sMbrLen = le32(buf + 0x1CA);
    }

    // The FAT boot sector (at the partition start, or sector 0 for a disk without a partition table).
    memset(buf, 0, BUF_SIZE);
    if (!usb->readSectors(start, 1, buf)) { WHBLogPrint("diag: raw read of partition start FAILED"); return start; }
    uint32_t b = buf[11] | buf[12] << 8;
    snprintf(t, sizeof t, "diag: partition at %lu oem='%.8s' fat32tag='%.8s' bytes/sector=%lu",
             (unsigned long)start, buf + 3, buf + 0x52, (unsigned long)b);
    WHBLogPrint(t);
    // Which file system is this: hidden sectors (= partition start in the formatter's units), size, serial, label
    snprintf(t, sizeof t, "diag:   spc=%u hidden=%lu total=%lu serial=%08lX label='%.11s' mbrLen=%lu",
             buf[13], (unsigned long)le32(buf + 0x1C), (unsigned long)le32(buf + 0x20), (unsigned long)le32(buf + 0x43),
             buf + 0x47, (unsigned long)sMbrLen);
    WHBLogPrint(t);
    if (memcmp(buf + 3, "EXFAT   ", 8) == 0) WHBLogPrint("diag: partition is exFAT, not FAT32");
    if (memcmp(buf + 3, "NTFS    ", 8) == 0) WHBLogPrint("diag: partition is NTFS, not FAT32");
    if (buf[510] == 0x55 && buf[511] == 0xAA) *bps = b;
    return start;
}

// Tries the sector size IOSU reports, then 512, then 4096: the right one is where the partition table leads to a
// FAT boot sector that says the same bytes/sector. Leaves the USB disc interface reading in that size.
uint32_t findPartitionStart(const DISC_INTERFACE *usb) {
    uint8_t *buf = memalign(0x40, BUF_SIZE); // FSA wants 64-byte aligned buffers
    char t[96];
    if (!buf) return 0;
    uint32_t hint = usbDiscQuerySectorSize();
    snprintf(t, sizeof t, "diag: %s reports %lu-byte sectors", usbDiscDevicePath(), (unsigned long)hint);
    WHBLogPrint(t);
    uint32_t sizes[3] = {hint, 512, 4096}, firstStart = 0, firstSize = 0, found = 0, foundStart = 0;
    for (int i = 0; i < 3; i++) {
        uint32_t ss = sizes[i], bps;
        if (ss != 512 && ss != 4096) continue; // also skips an unknown (0) or odd hint
        if (i > 0 && ss == hint) continue;    // already tried
        usbDiscSetSectorSize(ss);
        uint32_t start = scan(usb, buf, &bps);
        if (bps == ss) { found = ss; foundStart = start; break; }
        if (!firstSize) { firstSize = ss; firstStart = start; }
    }
    if (found) {
        usbDiscSetSectorSize(found);
        snprintf(t, sizeof t, "diag: using %lu-byte sectors, partition at %lu", (unsigned long)found, (unsigned long)foundStart);
        WHBLogPrint(t);
        free(buf);
        return foundStart;
    }
    // Nothing matched (not FAT, or unreadable): go on as the first try did, so libfat reports the failure.
    usbDiscSetSectorSize(firstSize ? firstSize : 512);
    WHBLogPrint("diag: no FAT boot sector matched a sector size");
    free(buf);
    return firstStart;
}

// Finds the partition and sector size, then mounts it with libfat. Cache: cachePages pages of 32 KB whatever the sector
// size (64 sectors of 512 bytes, 8 of 4096).
bool usbMountFat(const char *name, const DISC_INTERFACE *usb, uint32_t cachePages) {
    uint32_t start = findPartitionStart(usb); // sets the sector size first
    return fatMount(name, usb, start, cachePages, 32768 / usbDiscSectorSize());
}
