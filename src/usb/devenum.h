#pragma once
// Enumerates USB device nodes (present or not) and opens them for WinUSB.
#include <windows.h>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace usb {

// Our own WinUSB device interface GUID, written to DeviceInterfaceGUIDs at
// driver install time so the app can find "its" devices directly.
// {6E2B9C3A-5D1F-4B8E-9A47-2C1D0F3E8B51}
inline constexpr GUID kDongleInterfaceGuid = {
    0x6e2b9c3a, 0x5d1f, 0x4b8e, {0x9a, 0x47, 0x2c, 0x1d, 0x0f, 0x3e, 0x8b, 0x51}};

struct DevNode {
  std::wstring instanceId;  // e.g. USB\VID_A69C&PID_8D80\20220103
  uint16_t vid = 0, pid = 0;
  std::wstring service;     // bound function driver: "WINUSB", "USBSTOR", or empty
  std::wstring description;
  bool present = false;
  ULONG problem = 0;        // CM_PROB_* (28 = no driver installed)
};

// All USB device nodes (not interfaces of composite devices) matching vid[/pid].
std::vector<DevNode> FindUsbDevices(uint16_t vid, std::optional<uint16_t> pid,
                                    bool includeNonPresent);

// Device path usable with CreateFile + WinUsb_Initialize, for a present device
// bound to WinUSB. Tries our interface GUID, then GUID_DEVINTERFACE_USB_DEVICE.
std::optional<std::wstring> GetWinUsbPath(const std::wstring& instanceId);

// Device path of the disk exposed by a USB mass-storage device (USBSTOR child).
std::optional<std::wstring> GetChildDiskPath(const std::wstring& usbInstanceId);

std::wstring ToUpper(std::wstring s);
std::string Narrow(const std::wstring& w);

}  // namespace usb
