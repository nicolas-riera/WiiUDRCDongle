#include "usb/driver_install.h"

#include "usb/devenum.h"

#include <windows.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <objbase.h>
#include <setupapi.h>

#include <format>

namespace usb {

// Device setup class "USBDevice" (the class winusb.inf installs into).
static constexpr GUID kUsbDeviceClassGuid = {
    0x88bae032, 0x5a81, 0x49f0, {0xbc, 0x3d, 0xa4, 0xff, 0x13, 0x82, 0x16, 0xd6}};

static std::wstring LastErr(const wchar_t* what, DWORD err = GetLastError()) {
  wchar_t* msg = nullptr;
  FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                 nullptr, err, 0, (LPWSTR)&msg, 0, nullptr);
  std::wstring s = std::format(L"{} a échoué (0x{:08X}) {}", what, err, msg ? msg : L"");
  if (msg) LocalFree(msg);
  while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
  return s;
}

static std::wstring GuidString(const GUID& g) {
  wchar_t buf[64];
  StringFromGUID2(g, buf, 64);
  return buf;
}

bool IsElevated() {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
  TOKEN_ELEVATION e{};
  DWORD len = 0;
  bool r = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &len) && e.TokenIsElevated;
  CloseHandle(tok);
  return r;
}

namespace {
struct DevInfoSet {
  HDEVINFO h = SetupDiCreateDeviceInfoList(nullptr, nullptr);
  ~DevInfoSet() {
    if (h != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(h);
  }
};
}  // namespace

OpResult InstallWinUsb(const std::wstring& instanceId) {
  OpResult r;
  DevInfoSet set;
  SP_DEVINFO_DATA dev{sizeof(dev)};
  if (!SetupDiOpenDeviceInfoW(set.h, instanceId.c_str(), nullptr, 0, &dev)) {
    r.message = LastErr(L"SetupDiOpenDeviceInfo");
    return r;
  }

  // Class drivers are listed for the device's current setup class, so move the
  // node into USBDevice first (it is either classless or "USB" for USBSTOR).
  if (!IsEqualGUID(dev.ClassGuid, kUsbDeviceClassGuid)) {
    std::wstring g = GuidString(kUsbDeviceClassGuid);
    if (!SetupDiSetDeviceRegistryPropertyW(set.h, &dev, SPDRP_CLASSGUID, (const BYTE*)g.c_str(),
                                           (DWORD)((g.size() + 1) * sizeof(wchar_t)))) {
      r.message = LastErr(L"SetupDiSetDeviceRegistryProperty(CLASSGUID)");
      return r;
    }
  }

  // Restrict the driver search to the inbox winusb.inf and allow drivers whose
  // hardware IDs don't match this device.
  SP_DEVINSTALL_PARAMS_W ip{sizeof(ip)};
  if (!SetupDiGetDeviceInstallParamsW(set.h, &dev, &ip)) {
    r.message = LastErr(L"SetupDiGetDeviceInstallParams");
    return r;
  }
  wchar_t winDir[MAX_PATH];
  GetWindowsDirectoryW(winDir, MAX_PATH);
  swprintf_s(ip.DriverPath, L"%s\\INF\\winusb.inf", winDir);
  ip.Flags |= DI_ENUMSINGLEINF;
  ip.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
  if (!SetupDiSetDeviceInstallParamsW(set.h, &dev, &ip)) {
    r.message = LastErr(L"SetupDiSetDeviceInstallParams");
    return r;
  }
  if (!SetupDiBuildDriverInfoList(set.h, &dev, SPDIT_CLASSDRIVER)) {
    r.message = LastErr(L"SetupDiBuildDriverInfoList");
    return r;
  }
  SP_DRVINFO_DATA_W drv{sizeof(drv)};
  if (!SetupDiEnumDriverInfoW(set.h, &dev, SPDIT_CLASSDRIVER, 0, &drv)) {
    r.message = LastErr(L"SetupDiEnumDriverInfo (winusb.inf introuvable ?)");
    return r;
  }
  if (!SetupDiSetSelectedDriverW(set.h, &dev, &drv)) {
    r.message = LastErr(L"SetupDiSetSelectedDriver");
    return r;
  }

  // Our interface GUID, read by WinUSB when the device starts.
  if (HKEY k = SetupDiCreateDevRegKeyW(set.h, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DEV, nullptr, nullptr);
      k != INVALID_HANDLE_VALUE) {
    std::wstring v = GuidString(kDongleInterfaceGuid);
    v.push_back(L'\0');  // REG_MULTI_SZ: string + final empty string
    RegSetValueExW(k, L"DeviceInterfaceGUIDs", 0, REG_MULTI_SZ, (const BYTE*)v.c_str(),
                   (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
  }

  BOOL reboot = FALSE;
  if (!DiInstallDevice(nullptr, set.h, &dev, &drv, 0, &reboot)) {
    r.message = LastErr(L"DiInstallDevice");
    return r;
  }
  r.ok = true;
  r.rebootRequired = reboot != FALSE;
  r.message = std::format(L"WinUSB ({}) installé sur {}", drv.Description, instanceId);
  return r;
}

OpResult UninstallDevice(const std::wstring& instanceId) {
  OpResult r;
  DevInfoSet set;
  SP_DEVINFO_DATA dev{sizeof(dev)};
  if (!SetupDiOpenDeviceInfoW(set.h, instanceId.c_str(), nullptr, 0, &dev)) {
    r.message = LastErr(L"SetupDiOpenDeviceInfo");
    return r;
  }
  BOOL reboot = FALSE;
  if (!DiUninstallDevice(nullptr, set.h, &dev, 0, &reboot)) {
    DWORD err = GetLastError();
    // Fallback for nodes DiUninstallDevice refuses (e.g. some phantoms).
    if (!SetupDiCallClassInstaller(DIF_REMOVE, set.h, &dev)) {
      r.message = LastErr(L"DiUninstallDevice", err);
      return r;
    }
  }
  RescanDevices();
  r.ok = true;
  r.rebootRequired = reboot != FALSE;
  r.message = std::format(L"Pilote retiré de {}", instanceId);
  return r;
}

void RescanDevices() {
  DEVINST root = 0;
  if (CM_Locate_DevNodeW(&root, nullptr, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
    CM_Reenumerate_DevNode(root, CM_REENUMERATE_SYNCHRONOUS);
}

}  // namespace usb
