#include "usb/modeswitch.h"

#include "usb/devenum.h"
#include "usb/winusb_device.h"

#include <cfgmgr32.h>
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

// One Bulk-Only Transport command: CBW, optional data-in phase, CSW.
// Returns 0 when the CSW reports success.
static DWORD SendScsi(WinUsbDevice& dev, uint8_t epOut, uint8_t epIn, uint32_t tag, const uint8_t (&cdb)[6],
                      uint32_t dataIn = 0) {
  CommandBlockWrapper cbw;
  cbw.tag = tag;
  cbw.dataTransferLength = dataIn;
  cbw.flags = dataIn ? 0x80 : 0x00;
  std::memcpy(cbw.cb, cdb, sizeof(cdb));
  if (DWORD e = dev.Write(epOut, &cbw, sizeof(cbw), 1000)) return e;
  uint8_t buf[512];
  uint32_t got = 0;
  if (dataIn) {
    if (DWORD e = dev.Read(epIn, buf, sizeof(buf), &got, 1000)) return e;
    if (got == 13 && buf[0] == 'U' && buf[1] == 'S' && buf[2] == 'B' && buf[3] == 'S') return buf[12] ? ERROR_IO_DEVICE : 0;
  }
  // Status (CSW). The device may drop off the bus right after the eject, so a
  // missing CSW after START STOP UNIT is expected.
  if (DWORD e = dev.Read(epIn, buf, sizeof(buf), &got, 1000)) return e;
  if (got != 13 || buf[0] != 'U' || buf[3] != 'S') return ERROR_INVALID_DATA;
  return buf[12] ? ERROR_IO_DEVICE : 0;
}

DWORD EjectViaBulkOnly(WinUsbDevice& dev) {
  uint8_t out = dev.FindPipe(false, UsbdPipeTypeBulk), in = dev.FindPipe(true, UsbdPipeTypeBulk);
  if (!out || !in) return ERROR_NOT_SUPPORTED;
  // BOT reset recovery (spec §5.3.4): Bulk-Only Mass Storage Reset, then
  // clear any halt on both endpoints. Gets the device out of a half-done
  // command left by an earlier attempt.
  const uint16_t iface = dev.interfaceDescriptor().bInterfaceNumber;
  WINUSB_SETUP_PACKET reset{0x21, 0xFF, 0, iface, 0};
  ULONG done = 0;
  WinUsb_ControlTransfer(dev.handle(), reset, nullptr, 0, &done, nullptr);
  WinUsb_ResetPipe(dev.handle(), in);
  WinUsb_ResetPipe(dev.handle(), out);
  // GET MAX LUN: hosts always send it first, and this firmware NAKs every
  // bulk OUT transfer until it has seen it.
  WINUSB_SETUP_PACKET gml{0xA1, 0xFE, 0, iface, 1};
  uint8_t maxLun = 0;
  WinUsb_ControlTransfer(dev.handle(), gml, &maxLun, 1, &done, nullptr);
  // Like the Windows storage stack does before anything else: the dongle
  // ignores the eject if the SCSI target was never brought up.
  static constexpr uint8_t kInquiry[6] = {0x12, 0, 0, 0, 36, 0};
  static constexpr uint8_t kTestUnitReady[6] = {0x00, 0, 0, 0, 0, 0};
  static constexpr uint8_t kAllowRemoval[6] = {0x1E, 0, 0, 0, 0x00, 0};  // PREVENT ALLOW MEDIUM REMOVAL (allow)
  static constexpr uint8_t kEject[6] = {0x1B, 0, 0, 0, 0x02, 0};         // START STOP UNIT LoEj=1 Start=0
  SendScsi(dev, out, in, 1, kInquiry, 36);
  SendScsi(dev, out, in, 2, kTestUnitReady);
  SendScsi(dev, out, in, 3, kAllowRemoval);
  DWORD e = SendScsi(dev, out, in, 4, kEject);
  // Write succeeded => command delivered; ignore CSW errors caused by detach.
  return (e == 0 || e == ERROR_TIMEOUT || e == ERROR_GEN_FAILURE || e == ERROR_BAD_COMMAND || e == ERROR_IO_DEVICE ||
          e == ERROR_INVALID_DATA)
             ? 0
             : e;
}

DWORD EjectViaPnp(const std::wstring& usbInstanceId) {
  DEVINST inst;
  if (CM_Locate_DevNodeW(&inst, const_cast<wchar_t*>(usbInstanceId.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
    return ERROR_FILE_NOT_FOUND;
  PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
  wchar_t vetoName[MAX_PATH] = {};
  CONFIGRET cr = CM_Request_Device_EjectW(inst, &veto, vetoName, MAX_PATH, 0);
  if (cr != CR_SUCCESS) return CM_MapCrToWin32Err(cr, ERROR_GEN_FAILURE);
  return veto == PNP_VetoTypeUnknown ? 0 : ERROR_DEVICE_IN_USE;
}

DWORD EjectViaStorageStack(const std::wstring& usbInstanceId) {
  auto path = GetChildDiskPath(usbInstanceId);
  if (!path) return ERROR_FILE_NOT_FOUND;
  HANDLE h = CreateFileW(path->c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    // Raw disk access needs admin. A standard user may still "safely remove"
    // the device (what Explorer's Eject does), and the dongle treats that as
    // an eject too.
    DWORD e = GetLastError();
    return e == ERROR_ACCESS_DENIED ? EjectViaPnp(usbInstanceId) : e;
  }
  DWORD ret = 0;
  PREVENT_MEDIA_REMOVAL pmr{FALSE};
  DeviceIoControl(h, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &ret, nullptr);
  DWORD err = DeviceIoControl(h, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &ret, nullptr) ? 0 : GetLastError();
  CloseHandle(h);
  return err;
}

}  // namespace usb
