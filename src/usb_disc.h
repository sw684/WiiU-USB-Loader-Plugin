#pragma once
#include <mocha/disc_interface.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// USB drive for libfat, read in the drive's sector size (see usb_disc.c).
extern const DISC_INTERFACE UsbLdr_usb_disc_interface;
uint32_t usbDiscSectorSize(void);            // block size reads use now (default 512)
void usbDiscSetSectorSize(uint32_t size);    // 512..4096, power of two
uint32_t usbDiscQuerySectorSize(void);       // IOSU's answer, 0 if unknown
const char *usbDiscDevicePath(void);         // "/dev/usb01" or "/dev/usb02" once started
#ifdef __cplusplus
}
#endif
