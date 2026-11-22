#pragma once
// "ZeroCD" mode switch: on power-up the AIC dongle shows up as a USB mass
// storage device (a69c:5723) holding the Windows driver installer. A SCSI
// eject (START STOP UNIT, LoEj=1) makes it re-enumerate as the Wi-Fi device
// (a69c:8d80). Same thing Linux does with `eject` / usb_modeswitch -K.
#include <windows.h>

#include <string>

namespace usb {

class WinUsbDevice;

// Storage mode bound to WinUSB: we speak Bulk-Only Transport ourselves.
DWORD EjectViaBulkOnly(WinUsbDevice& dev);

// Storage mode bound to USBSTOR: IOCTL_STORAGE_EJECT_MEDIA on the child disk.
DWORD EjectViaStorageStack(const std::wstring& usbInstanceId);

}  // namespace usb
