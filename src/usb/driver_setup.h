#pragma once
// Dongle driver setup: binds Windows' inbox WinUSB to every mode of the
// supported dongles (storage, ROM bootloader, firmware running). Shared by the
// app (settings window) and drcctl. Install/uninstall need administrator
// rights; RunElevated() relaunches the current executable through UAC.
#include <functional>
#include <string>
#include <vector>

namespace usb {

struct Chipset {
  std::wstring chip;     // e.g. "AICSemi AIC8800D80"
  std::wstring products; // known retail products
};
const std::vector<Chipset>& SupportedChipsets();

enum class DriverState {
  NoDevice,      // Windows has never seen a supported dongle
  NotInstalled,  // seen, but none of its modes is bound to WinUSB
  Partial,       // some modes bound, others not (e.g. never plugged since)
  Installed,     // every known mode is bound to WinUSB
};
DriverState QueryDriverState();
bool DonglePresent();  // a supported dongle is plugged in (any mode)
bool DongleRunning();  // a supported dongle is running its firmware (Wi-Fi mode)

using SetupLog = std::function<void(const std::string&)>;
bool InstallDongleDriver(const SetupLog& log);    // needs admin
bool UninstallDongleDriver(const SetupLog& log);  // needs admin

// Runs `exe params` elevated (UAC prompt) and waits. Returns the exit code, or
// -1 if the user declined / elevation failed.
int RunElevated(const std::wstring& params);

}  // namespace usb
