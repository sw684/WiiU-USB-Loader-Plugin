#pragma once
#include <mocha/disc_interface.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Returns the first sector of the FAT partition (0 = no partition table). Logs what it finds.
uint32_t findPartitionStart(const DISC_INTERFACE *usb);
#ifdef __cplusplus
}
#endif
