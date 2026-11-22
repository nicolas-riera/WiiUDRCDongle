#pragma once
// Binds / unbinds Windows' inbox WinUSB driver to a USB device node.
//
// No custom INF, no self-signed certificate: we select the Microsoft-signed
// %WINDIR%\INF\winusb.inf for the specific device instance, exactly like
// Device Manager's "Let me pick > Universal Serial Bus devices > WinUsb Device".
// The binding is stored on the device node; since the dongle reports a USB
// serial number, Windows keeps the same node on every USB port.
//
// Both operations need administrator rights.
#include <string>

namespace usb {

struct OpResult {
  bool ok = false;
  bool rebootRequired = false;
  std::wstring message;
};

bool IsElevated();

OpResult InstallWinUsb(const std::wstring& instanceId);

// Uninstalls the device node (present or not) and rescans, so the device comes
// back with whatever Windows would pick by itself (USBSTOR, or no driver).
OpResult UninstallDevice(const std::wstring& instanceId);

// Asks PnP to rescan the whole tree (e.g. after uninstall).
void RescanDevices();

}  // namespace usb
