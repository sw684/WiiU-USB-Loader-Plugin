#pragma once
#include <mocha/disc_interface.h>
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Returns the first sector of the FAT partition (0 = no partition table) and sets the USB disc interface
// (usb_disc.h) to the drive's sector size. Logs what it finds.
uint32_t findPartitionStart(const DISC_INTERFACE *usb);
// findPartitionStart, then fatMount in the right sector size.
bool usbMountFat(const char *name, const DISC_INTERFACE *usb, uint32_t cachePages);
#ifdef __cplusplus
}
#endif
