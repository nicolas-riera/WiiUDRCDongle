#include "usb/devenum.h"

#include <cfgmgr32.h>
#include <setupapi.h>
#include <winioctl.h>
#include <initguid.h>  // must precede the headers whose GUIDs we instantiate
#include <ntddstor.h>
#include <usbiodef.h>

#include <algorithm>
#include <cwctype>

namespace usb {

std::wstring ToUpper(std::wstring s) {
  std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)std::towupper(c); });
  return s;
}

std::string Narrow(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

static std::wstring GetStringProp(HDEVINFO set, SP_DEVINFO_DATA* dev, DWORD prop) {
  wchar_t buf[512];
  DWORD type = 0;
  if (!SetupDiGetDeviceRegistryPropertyW(set, dev, prop, &type, (BYTE*)buf, sizeof(buf) - sizeof(wchar_t), nullptr))
    return {};
  buf[_countof(buf) - 1] = 0;
  return buf;
}

static std::wstring InstanceIdOf(HDEVINFO set, SP_DEVINFO_DATA* dev) {
  wchar_t id[MAX_DEVICE_ID_LEN];
  if (!SetupDiGetDeviceInstanceIdW(set, dev, id, MAX_DEVICE_ID_LEN, nullptr)) return {};
  return id;
}

// Parses "USB\VID_xxxx&PID_yyyy\..." (rejects composite interfaces "&MI_").
static bool ParseUsbId(const std::wstring& idUpper, uint16_t& vid, uint16_t& pid) {
  if (idUpper.rfind(L"USB\\VID_", 0) != 0) return false;
  size_t p = idUpper.find(L"&PID_");
  if (p == std::wstring::npos || p != 12) return false;
  size_t end = idUpper.find(L'\\', p);
  if (end == std::wstring::npos) return false;
  if (idUpper.substr(p, end - p).find(L"&MI_") != std::wstring::npos) return false;
  vid = (uint16_t)wcstoul(idUpper.substr(8, 4).c_str(), nullptr, 16);
  pid = (uint16_t)wcstoul(idUpper.substr(p + 5, 4).c_str(), nullptr, 16);
  return true;
}

std::vector<DevNode> FindUsbDevices(uint16_t vid, std::optional<uint16_t> pid, bool includeNonPresent) {
  std::vector<DevNode> out;
  DWORD flags = DIGCF_ALLCLASSES | (includeNonPresent ? 0 : DIGCF_PRESENT);
  HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, flags);
  if (set == INVALID_HANDLE_VALUE) return out;
  SP_DEVINFO_DATA dev{sizeof(dev)};
  for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
    DevNode n;
    n.instanceId = InstanceIdOf(set, &dev);
    if (!ParseUsbId(ToUpper(n.instanceId), n.vid, n.pid)) continue;
    if (n.vid != vid || (pid && n.pid != *pid)) continue;
    n.service = ToUpper(GetStringProp(set, &dev, SPDRP_SERVICE));
    n.description = GetStringProp(set, &dev, SPDRP_FRIENDLYNAME);
    if (n.description.empty()) n.description = GetStringProp(set, &dev, SPDRP_DEVICEDESC);
    ULONG status = 0, problem = 0;
    n.present = CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS;
    n.problem = (n.present && (status & DN_HAS_PROBLEM)) ? problem : 0;
    out.push_back(std::move(n));
  }
  SetupDiDestroyDeviceInfoList(set);
  return out;
}

// Finds a present device interface of class `guid` whose device (or, if
// matchParent, whose parent device) has the given instance ID.
static std::optional<std::wstring> FindInterfacePath(const GUID& guid, const std::wstring& instanceId,
                                                     bool matchParent) {
  std::optional<std::wstring> result;
  HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (set == INVALID_HANDLE_VALUE) return result;
  const std::wstring want = ToUpper(instanceId);
  SP_DEVICE_INTERFACE_DATA ifd{sizeof(ifd)};
  for (DWORD i = 0; !result && SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &ifd); ++i) {
    SP_DEVINFO_DATA dev{sizeof(dev)};
    DWORD need = 0;
    SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
    if (!need) continue;
    std::vector<BYTE> buf(need);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, need, nullptr, &dev)) continue;
    DEVINST target = dev.DevInst;
    if (matchParent && CM_Get_Parent(&target, dev.DevInst, 0) != CR_SUCCESS) continue;
    wchar_t id[MAX_DEVICE_ID_LEN];
    if (CM_Get_Device_IDW(target, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) continue;
    if (ToUpper(id) == want) result = detail->DevicePath;
  }
  SetupDiDestroyDeviceInfoList(set);
  return result;
}

std::optional<std::wstring> GetWinUsbPath(const std::wstring& instanceId) {
  if (auto p = FindInterfacePath(kDongleInterfaceGuid, instanceId, false)) return p;
  return FindInterfacePath(GUID_DEVINTERFACE_USB_DEVICE, instanceId, false);
}

std::optional<std::wstring> GetChildDiskPath(const std::wstring& usbInstanceId) {
  return FindInterfacePath(GUID_DEVINTERFACE_DISK, usbInstanceId, true);
}

}  // namespace usb
