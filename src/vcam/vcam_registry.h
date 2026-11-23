#pragma once
// COM registration of the camera's in-proc server (used by the DLL's
// DllRegisterServer/DllInstall and by the app's per-user registration).
#include <windows.h>

#include <string>

#include "vcam/vcam_shared.h"

namespace vcam {

inline bool SetRegString(HKEY key, const wchar_t* name, const std::wstring& value) {
  return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                        DWORD((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// root: HKEY_CURRENT_USER or HKEY_LOCAL_MACHINE.
inline bool RegisterClsid(HKEY root, const std::wstring& dllPath) {
  std::wstring base = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidString;
  HKEY k = nullptr;
  if (RegCreateKeyExW(root, base.c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k,
                      nullptr) != ERROR_SUCCESS)
    return false;
  bool ok = SetRegString(k, nullptr, L"Wii U GamePad Camera");
  RegCloseKey(k);
  HKEY ik = nullptr;
  if (RegCreateKeyExW(root, (base + L"\\InprocServer32").c_str(), 0, nullptr, 0,
                      KEY_WRITE | KEY_WOW64_64KEY, nullptr, &ik, nullptr) != ERROR_SUCCESS)
    return false;
  ok = SetRegString(ik, nullptr, dllPath) && ok;
  ok = SetRegString(ik, L"ThreadingModel", L"Both") && ok;
  RegCloseKey(ik);
  return ok;
}

inline void UnregisterClsid(HKEY root) {
  HKEY k = nullptr;
  if (RegOpenKeyExW(root, L"Software\\Classes\\CLSID", 0, KEY_WRITE | KEY_WOW64_64KEY, &k) ==
      ERROR_SUCCESS) {
    RegDeleteTreeW(k, kClsidString);
    RegCloseKey(k);
  }
}

}  // namespace vcam
