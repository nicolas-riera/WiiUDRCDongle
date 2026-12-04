// Second écran's virtual display, from the command line: what Windows reports
// about its paths, and turning it on or off (as the mode does).
// usage: vddtest [on|off]
#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <vector>

#include "win/virtual_display.h"

int wmain(int argc, wchar_t** argv) {
  printf("installed %d\n", (int)win::vdd::Installed());
  UINT32 np = 0, nm = 0;
  GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &np, &nm);
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
  QueryDisplayConfig(QDC_ALL_PATHS, &np, paths.data(), &nm, modes.data(), nullptr);
  paths.resize(np);
  for (const auto& p : paths) {
    DISPLAYCONFIG_ADAPTER_NAME a{};
    a.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof a, p.targetInfo.adapterId, 0};
    DisplayConfigGetDeviceInfo(&a.header);
    DISPLAYCONFIG_TARGET_DEVICE_NAME t{};
    t.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof t, p.targetInfo.adapterId, p.targetInfo.id};
    DisplayConfigGetDeviceInfo(&t.header);
    if (!(p.flags & DISPLAYCONFIG_PATH_ACTIVE) && !p.targetInfo.targetAvailable) continue;
    printf("%s src %u tgt %u avail %d  %ls  [%ls]\n", (p.flags & DISPLAYCONFIG_PATH_ACTIVE) ? "ACTIVE" : "      ",
           p.sourceInfo.id, p.targetInfo.id, (int)p.targetInfo.targetAvailable, t.monitorFriendlyDeviceName,
           a.adapterDevicePath);
  }
  std::wstring gdi;
  printf("active %d %ls\n", (int)win::vdd::Active(&gdi), gdi.c_str());
  if (argc > 1) {
    const bool on = !wcscmp(argv[1], L"on");
    const std::wstring e = win::vdd::SetActive(on, &gdi);
    printf("%s: %ls %ls\n", on ? "on" : "off", e.empty() ? L"ok" : e.c_str(), gdi.c_str());
  }
  return 0;
}
