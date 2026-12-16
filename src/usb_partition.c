// Finds the FAT partition on a USB drive (MBR or GPT). Copied from usbtest (phase 1).
// Plugin copy: no WHBLogConsoleDraw() here, a plugin has no OSScreen console (calling it crashed the game, phase 4).
#include "usb_partition.h"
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

// Read-only: finds the sector where the FAT partition starts (MBR or GPT disk) and logs what's there.
// Returns 0 when the whole disk is one filesystem with no partition table (libfat handles that and MBR itself).
uint32_t findPartitionStart(const DISC_INTERFACE *usb) {
    uint8_t *buf = memalign(0x40, 4096); // FSA wants 64-byte aligned buffers; 4096 covers 4K-sector drives
    char t[160];
    uint32_t start = 0;
    if (!buf) return 0;
    memset(buf, 0, 4096);
    if (!usb->readSectors(0, 1, buf)) { WHBLogPrint("diag: raw read of sector 0 FAILED"); free(buf); return 0; }
    snprintf(t, sizeof t, "diag: sector0 sig=%02X%02X part1 type=0x%02X", buf[510], buf[511], buf[0x1C2]);
    WHBLogPrint(t);

    if (buf[0x1C2] == 0xEE) {
        // Protective MBR: the real table is GPT. Header at LBA 1.
        memset(buf, 0, 4096);
        if (!usb->readSectors(1, 1, buf) || memcmp(buf, "EFI PART", 8) != 0) {
            WHBLogPrint("diag: GPT header not found at LBA 1 (4K-sector drive?)");
            free(buf); return 0;
        }
        uint32_t entriesLba = le32(buf + 72), count = le32(buf + 80), entrySize = le32(buf + 84);
        snprintf(t, sizeof t, "diag: GPT, %lu entries of %lu bytes at LBA %lu",
                 (unsigned long)count, (unsigned long)entrySize, (unsigned long)entriesLba);
        WHBLogPrint(t);
        if (entrySize < 128 || entrySize > 512 || count > 128) { free(buf); return 0; }
        // Scan up to 32 entries (enough for any USB drive), one sector at a time.
        uint32_t perSector = 512 / entrySize, sector = (uint32_t)-1;
        for (uint32_t i = 0; i < count && i < 32 && !start; i++) {
            if (entriesLba + i / perSector != sector) {
                sector = entriesLba + i / perSector;
                if (!usb->readSectors(sector, 1, buf)) { WHBLogPrint("diag: GPT entry read FAILED"); break; }
            }
            const uint8_t *e = buf + (i % perSector) * entrySize;
            if (memcmp(e, GPT_BASIC_DATA, 16) == 0) {
                start = le32(e + 32); // first LBA (low 32 bits; fine for drives under 2 TB)
                snprintf(t, sizeof t, "diag: GPT entry %lu is a basic data partition at LBA %lu",
                         (unsigned long)i, (unsigned long)start);
                WHBLogPrint(t);
            }
        }
        if (!start) WHBLogPrint("diag: no basic data partition in the GPT");
    } else if (buf[0x1C2] != 0) {
        start = le32(buf + 0x1C6);
    }

    if (start) {
        memset(buf, 0, 4096);
        if (usb->readSectors(start, 1, buf)) {
            snprintf(t, sizeof t, "diag: partition oem='%.8s' fat32tag='%.8s' bytes/sector=%u",
                     buf + 3, buf + 0x52, buf[11] | buf[12] << 8);
            WHBLogPrint(t);
            if (memcmp(buf + 3, "EXFAT   ", 8) == 0) WHBLogPrint("diag: partition is exFAT, not FAT32");
            if (memcmp(buf + 3, "NTFS    ", 8) == 0) WHBLogPrint("diag: partition is NTFS, not FAT32");
        } else {
            WHBLogPrint("diag: raw read of partition start FAILED");
        }
    }
    free(buf);
    return start;
}
