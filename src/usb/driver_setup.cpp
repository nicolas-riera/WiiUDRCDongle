#include "usb/driver_setup.h"

#include "aic/aic_usb.h"
#include "usb/devenum.h"
#include "usb/driver_install.h"
#include "usb/modeswitch.h"
#include "usb/winusb_device.h"

#include <shellapi.h>

#include <format>
#include <optional>
#include <thread>

namespace usb {

namespace {
bool IsStoragePid(uint16_t pid) { return pid == aic::kPidStorage || pid == aic::kPidStorageAlt; }

std::vector<DevNode> AicDevices(bool includeNonPresent) {
  auto v = FindUsbDevices(aic::kVid, std::nullopt, includeNonPresent);
  auto r = FindUsbDevices(aic::kVidRuntime, std::nullopt, includeNonPresent);
  v.insert(v.end(), r.begin(), r.end());
  return v;
}

std::optional<DevNode> FindPresent(bool storage) {
  for (auto& d : AicDevices(false))
    if (IsStoragePid(d.pid) == storage) return d;
  return std::nullopt;
}

bool WaitForWifiMode(int timeoutMs) {
  for (int t = 0; t <= timeoutMs; t += 250) {
    if (FindPresent(false)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  return false;
}

bool InstallOne(const DevNode& d, const SetupLog& log) {
  if (d.service == L"WINUSB") {
    log(std::format("déjà sous WinUSB : {:04x}:{:04x}", d.vid, d.pid));
    return true;
  }
  auto r = InstallWinUsb(d.instanceId);
  log(Narrow(r.message));
  if (r.rebootRequired) log("(Windows demande un redémarrage)");
  return r.ok;
}
}  // namespace

const std::vector<Chipset>& SupportedChipsets() {
  static const std::vector<Chipset> k = {
      {L"AICSemi AIC8800D80", L"UGREEN AX900 (CM762), clés USB Wi-Fi 6 AIC8800D80"},
  };
  return k;
}

DriverState QueryDriverState() {
  auto devs = AicDevices(true);
  if (devs.empty()) return DriverState::NoDevice;
  size_t bound = 0;
  for (auto& d : devs)
    if (d.service == L"WINUSB") ++bound;
  if (bound == 0) return DriverState::NotInstalled;
  return bound == devs.size() ? DriverState::Installed : DriverState::Partial;
}

bool DonglePresent() { return !AicDevices(false).empty(); }

bool DongleRunning() {
  for (auto& d : AicDevices(false))
    if (d.vid == aic::kVidRuntime && d.pid == aic::kPidRuntimeD80) return true;
  return false;
}

bool InstallDongleDriver(const SetupLog& log) {
  bool any = false, ok = true;
  // 1. Storage mode present: bind WinUSB, then switch it ourselves.
  if (auto st = FindPresent(true)) {
    any = true;
    ok &= InstallOne(*st, log);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (auto path = GetWinUsbPath(st->instanceId)) {
      std::wstring err;
      if (auto dev = WinUsbDevice::Open(*path, &err)) {
        DWORD e = EjectViaBulkOnly(*dev);
        log(std::format("commande d'éjection envoyée (résultat {})", e));
      } else {
        log("ouverture WinUSB du mode stockage impossible : " + Narrow(err));
      }
    }
    if (!WaitForWifiMode(8000)) log("la clé n'est pas passée en mode Wi-Fi");
  }
  // 2. Every present Wi-Fi-mode node.
  for (auto& d : AicDevices(false)) {
    if (IsStoragePid(d.pid)) continue;
    any = true;
    ok &= InstallOne(d, log);
  }
  // 3. Known-but-unplugged nodes: try too (Windows may refuse for phantoms).
  for (auto& d : AicDevices(true)) {
    if (d.present || d.service == L"WINUSB") continue;
    any = true;
    auto r = InstallWinUsb(d.instanceId);
    log(std::format("(non branché) {:04x}:{:04x} : {}", d.vid, d.pid, Narrow(r.message)));
  }
  if (!any) {
    log("Aucune clé compatible trouvée. Branche-la puis réessaie.");
    return false;
  }
  return ok;
}

bool UninstallDongleDriver(const SetupLog& log) {
  bool ok = true, any = false;
  for (auto& d : AicDevices(true)) {
    if (d.service != L"WINUSB") continue;
    any = true;
    auto r = UninstallDevice(d.instanceId);
    log(Narrow(r.message));
    ok &= r.ok;
  }
  if (!any) log("Aucune clé sous WinUSB : rien à faire.");
  return ok;
}

int RunElevated(const std::wstring& params) {
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  SHELLEXECUTEINFOW sei{sizeof(sei)};
  sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
  sei.lpVerb = L"runas";
  sei.lpFile = exe;
  sei.lpParameters = params.c_str();
  sei.nShow = SW_HIDE;
  if (!ShellExecuteExW(&sei) || !sei.hProcess) return -1;
  WaitForSingleObject(sei.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(sei.hProcess, &code);
  CloseHandle(sei.hProcess);
  return (int)code;
}

}  // namespace usb
