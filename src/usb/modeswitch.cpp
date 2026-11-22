#include "usb/modeswitch.h"

#include "usb/devenum.h"
#include "usb/winusb_device.h"

#include <winioctl.h>

#include <cstring>

namespace usb {

#pragma pack(push, 1)
struct CommandBlockWrapper {
  uint32_t signature = 0x43425355;  // "USBC"
  uint32_t tag;
  uint32_t dataTransferLength = 0;
  uint8_t flags = 0;
  uint8_t lun = 0;
  uint8_t cbLength = 6;
  uint8_t cb[16]{};
};
#pragma pack(pop)
static_assert(sizeof(CommandBlockWrapper) == 31);

static DWORD SendScsi(WinUsbDevice& dev, uint8_t epOut, uint8_t epIn, uint32_t tag, const uint8_t (&cdb)[6]) {
  CommandBlockWrapper cbw;
  cbw.tag = tag;
  std::memcpy(cbw.cb, cdb, sizeof(cdb));
  if (DWORD e = dev.Write(epOut, &cbw, sizeof(cbw), 1000)) return e;
  // Status (CSW). The device may drop off the bus right after the eject, so a
  // missing CSW after START STOP UNIT is expected.
  uint8_t csw[512];
  uint32_t got = 0;
  return dev.Read(epIn, csw, sizeof(csw), &got, 1000);
}

DWORD EjectViaBulkOnly(WinUsbDevice& dev) {
  uint8_t out = dev.FindPipe(false, UsbdPipeTypeBulk), in = dev.FindPipe(true, UsbdPipeTypeBulk);
  if (!out || !in) return ERROR_NOT_SUPPORTED;
  static constexpr uint8_t kAllowRemoval[6] = {0x1E, 0, 0, 0, 0x00, 0};  // PREVENT ALLOW MEDIUM REMOVAL (allow)
  static constexpr uint8_t kEject[6] = {0x1B, 0, 0, 0, 0x02, 0};         // START STOP UNIT LoEj=1 Start=0
  SendScsi(dev, out, in, 1, kAllowRemoval);
  DWORD e = SendScsi(dev, out, in, 2, kEject);
  // Write succeeded => command delivered; ignore CSW errors caused by detach.
  return (e == 0 || e == ERROR_TIMEOUT || e == ERROR_GEN_FAILURE || e == ERROR_BAD_COMMAND) ? 0 : e;
}

DWORD EjectViaStorageStack(const std::wstring& usbInstanceId) {
  auto path = GetChildDiskPath(usbInstanceId);
  if (!path) return ERROR_FILE_NOT_FOUND;
  HANDLE h = CreateFileW(path->c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return GetLastError();
  DWORD ret = 0;
  PREVENT_MEDIA_REMOVAL pmr{FALSE};
  DeviceIoControl(h, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &ret, nullptr);
  DWORD err = DeviceIoControl(h, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &ret, nullptr) ? 0 : GetLastError();
  CloseHandle(h);
  return err;
}

}  // namespace usb
