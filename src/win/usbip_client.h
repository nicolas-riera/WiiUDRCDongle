#pragma once
// usbip-win2 (https://github.com/vadimgrn/usbip-win2, BSD-2, WHLK-signed
// drivers): detection, installation, and running its usbip.exe.
#include <functional>
#include <string>

namespace win {

struct UsbIpClient {
  bool installed = false;      // usbip.exe + drivers present
  bool driverLoaded = false;   // UDE host controller device present
  std::wstring version;        // "0.9.7.7"
  std::wstring exe;            // path to usbip.exe
};

UsbIpClient DetectUsbIpClient();

// Runs usbip.exe with `args` (hidden), waits, captures its output.
bool RunUsbIp(const UsbIpClient& c, const std::wstring& args, std::wstring* output);

// Downloads the latest usbip-win2 installer from GitHub and runs it
// (UAC prompt, silent install). Blocking: call from a worker thread.
bool InstallUsbIpClient(const std::function<void(const std::wstring&)>& progress);

}  // namespace win
