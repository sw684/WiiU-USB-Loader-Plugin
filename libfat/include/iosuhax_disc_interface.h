// Shim for WiiU USB Loader: libfat was written against libiosuhax; libmocha provides the same disc interface.
#pragma once
#include <mocha/disc_interface.h>
#define IOSUHAX_sdio_disc_interface Mocha_sdio_disc_interface
#define IOSUHAX_usb_disc_interface  Mocha_usb_disc_interface
