#pragma once
// Shared by the shell's source files: layout, timings, drawing helpers.
#include "app/controller.h"

#include "aic/aic_usb.h"
#include "drc/input.h"
#include "net/crypto.h"
#include "usb/devenum.h"
#include "usb/driver_setup.h"
#include "video/convert.h"
#include "video/h264_encoder.h"
#include "win/virtual_display.h"
#include <lmcons.h>
#include <lm.h>
#define SECURITY_WIN32
#include <security.h>
#include <sddl.h>
#include <usbiodef.h>
#include <powrprof.h>
#pragma comment(lib, "PowrProf.lib")
#include <chrono>
#include <format>

namespace app {

namespace detail {

constexpr UINT kMsgOpened = WM_APP + 1;      // w: ok
constexpr UINT kMsgPadUp = WM_APP + 2;
constexpr UINT kMsgPadDown = WM_APP + 3;
constexpr UINT kMsgPairing = WM_APP + 4;     // w: ok
constexpr UINT kMsgInput = WM_APP + 5;
constexpr UINT kMsgDevChange = WM_APP + 6;
constexpr UINT kMsgClosed = WM_APP + 7;      // w: next DongleState
constexpr UINT kMsgCaptured = WM_APP + 8;    // w: combo
constexpr UINT kMsgVpad = WM_APP + 9;        // virtual controller state changed
constexpr UINT kMsgUsbIp = WM_APP + 10;      // usbip-win2 install finished / progress
constexpr UINT kMsgBattery = WM_APP + 11;    // charger plugged/unplugged or level changed
constexpr UINT kMsgAnimFrame = WM_APP + 12;  // display clock tick (GamePad UI animation)
constexpr UINT kMsgVolume = WM_APP + 13;     // GamePad volume slider moved
constexpr UINT kMsgStick = WM_APP + 15;      // left stick moved (battery graph scrolling)
constexpr UINT kMsgPrivacy = WM_APP + 14;    // an app started / stopped using the pad's camera or mic
constexpr UINT kMsgSpace = WM_APP + 16;       // Second espace: its apps changed
constexpr UINT kMsgSpaceIcons = WM_APP + 17;  // Second espace: icons loaded
constexpr UINT kMsgSpaceCatalog = WM_APP + 18;  // Second espace: the Start menu's programs listed
constexpr UINT kMsgDongleLost = WM_APP + 19;    // w: the generation of the dongle that stopped answering
constexpr UINT kMsgVdd = WM_APP + 30;           // the virtual display driver installed / removed
constexpr int kPadVolumeMuted = 4;           // slider at (or near) its minimum
constexpr UINT_PTR kTimerShell = 1, kTimerStatus = 2, kTimerHotplug = 3, kTimerAnim = 4, kTimerWake = 5,
                   kTimerDiagShell = 7, kTimerPrivacy = 8, kTimerVideoBar = 9;
constexpr ULONGLONG kFreshAfterMs = 5 * 60 * 1000;
constexpr uint32_t kHomeRequest = 0x80000000u;
constexpr uint32_t kPowerMenuRequest = 0x40000000u;  // POWER held 1 s
constexpr uint32_t kPowerOffRequest = 0x20000000u;   // POWER held 3 s
constexpr uint32_t kPowerShortRequest = 0x10000000u; // POWER clicked: sleep / wake
constexpr uint32_t kActivityRequest = 0x08000000u;   // significant motion
constexpr uint32_t kInUseRequest = 0x04000000u;      // any motion / held input: not idle (no wake)
constexpr uint32_t kKeyboardRequest = 0x02000000u;   // the keyboard combination: on-screen keyboard
constexpr uint32_t kMotionInUseRequest = 0x01000000u;  // gentle motion (pad in hand): not idle (no wake)
// The on-screen keyboard's combination (duplication, Second espace): L + Down + Plus.
constexpr uint32_t kKeyboardCombo = drc::BTN_L | drc::BTN_DOWN | drc::BTN_PLUS;

inline std::wstring Widen(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

inline std::wstring ComputerName() {
  wchar_t b[MAX_COMPUTERNAME_LENGTH + 1];
  DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
  return GetComputerNameW(b, &n) ? b : L"PC";
}

// Full name of the Windows account (e.g. the Microsoft account name), falling
// back to the login name.
inline std::wstring UserName() {
  wchar_t login[UNLEN + 1];
  DWORD n = UNLEN + 1;
  if (!GetUserNameW(login, &n)) return L"";
  USER_INFO_10* ui = nullptr;
  std::wstring full;
  if (NetUserGetInfo(nullptr, login, 10, (LPBYTE*)&ui) == NERR_Success && ui) {
    if (ui->usri10_full_name && *ui->usri10_full_name) full = ui->usri10_full_name;
    NetApiBufferFree(ui);
  }
  if (full.empty()) {
    wchar_t disp[256];
    ULONG dn = 256;
    if (GetUserNameExW(NameDisplay, disp, &dn) && *disp) full = disp;
  }
  return full.empty() ? login : full;
}

// Windows account picture (largest available), from the per-user registry
// entry Windows keeps for the lock screen / Start menu.
inline std::wstring UserPicture() {
  HANDLE tok;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return {};
  BYTE buf[256];
  DWORD n = 0;
  std::wstring sid;
  if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n)) {
    LPWSTR s = nullptr;
    if (ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &s)) {
      sid = s;
      LocalFree(s);
    }
  }
  CloseHandle(tok);
  if (sid.empty()) return {};
  std::wstring key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users\\" + sid;
  for (const wchar_t* v : {L"Image192", L"Image240", L"Image448", L"Image96", L"Image208"}) {
    wchar_t path[MAX_PATH];
    DWORD sz = sizeof(path);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), v, RRF_RT_REG_SZ, nullptr, path, &sz) == ERROR_SUCCESS &&
        GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
      return path;
  }
  return {};
}


}  // namespace detail

void DrawPrivacyDot(std::vector<uint8_t>& f);  // camera / mic dot on a captured picture (controller.cpp)
using namespace detail;

}  // namespace app
