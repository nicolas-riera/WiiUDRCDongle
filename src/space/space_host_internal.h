#pragma once
// Shared by the shell's source files: layout, timings, drawing helpers.
#include "space/space_host.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <winternl.h>
#include <xinput.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <cstring>
#include <format>
#include <map>
#pragma comment(lib, "dwmapi.lib")

namespace space {

namespace detail {

namespace fs = std::filesystem;


inline std::string Narrow(const std::wstring& w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

inline std::wstring Lower(std::wstring s) {
  for (auto& c : s) c = (wchar_t)towlower(c);
  return s;
}

inline std::wstring ImagePath(HANDLE h) {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = MAX_PATH * 2;
  return QueryFullProcessImageNameW(h, 0, buf, &n) ? std::wstring(buf, n) : std::wstring();
}

// Command line of another process (PROCESS_QUERY_LIMITED_INFORMATION).
inline std::wstring CommandLine(HANDLE h) {
  using QueryFn = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
  static auto query = (QueryFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
  if (!query) return {};
  ULONG need = 0;
  query(h, 60 /*ProcessCommandLineInformation*/, nullptr, 0, &need);
  if (!need) return {};
  std::vector<uint8_t> buf(need);
  if (query(h, 60, buf.data(), need, &need) < 0) return {};
  auto* us = (UNICODE_STRING*)buf.data();
  return std::wstring(us->Buffer, us->Length / 2);
}

// How long the module may take to load and attach in a program: the
// antivirus may hold its first load for 10 s (see WarmModule).
constexpr DWORD kInjectMs = 30000;
constexpr DWORD kAttachAccess =PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE | PROCESS_TERMINATE;

// Running processes of a program (by image path), its helpers left out.
inline std::vector<DWORD> RunningInstances(const std::wstring& exe) {
  std::vector<DWORD> out;
  std::wstring want = Lower(exe);
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return out;
  PROCESSENTRY32W pe{sizeof pe};
  std::wstring base = Lower(fs::path(exe).filename().wstring());
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
    if (Lower(pe.szExeFile) != base) continue;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
    if (!h) continue;
    if (Lower(ImagePath(h)) == want && Lower(CommandLine(h)).find(L"--type=") == std::wstring::npos)
      out.push_back(pe.th32ProcessID);
    CloseHandle(h);
  }
  CloseHandle(snap);
  return out;
}

inline DWORD FindProcess(const wchar_t* name) {
  DWORD pid = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    if (!_wcsicmp(pe.szExeFile, name)) {
      pid = pe.th32ProcessID;
      break;
    }
  CloseHandle(snap);
  return pid;
}

// Steam's UI process (steamwebhelper with the SDL windows: library, Big Picture).
inline DWORD SteamUiProcess(HWND* bigPictureOnPc) {
  struct Ctx {
    DWORD pid = 0;
    HWND bp = nullptr;
  } c;
  EnumWindows(
      [](HWND h, LPARAM p) -> BOOL {
        auto& c = *(Ctx*)p;
        wchar_t cls[32] = {};
        GetClassNameW(h, cls, 32);
        if (wcscmp(cls, L"SDL_app") || GetWindow(h, GW_OWNER)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        bool steam = ph && Lower(fs::path(ImagePath(ph)).filename().wstring()) == L"steamwebhelper.exe";
        if (ph) CloseHandle(ph);
        if (!steam) return TRUE;
        c.pid = pid;
        wchar_t title[128] = {};
        GetWindowTextW(h, title, 128);
        std::wstring t = title;
        for (auto& ch : t) ch = ch == 0xA0 || ch == 0x202F ? L' ' : (wchar_t)towlower(ch);
        DWORD cloaked = 0;
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
        if (t.find(L"big picture") != std::wstring::npos && IsWindowVisible(h) && !cloaked) c.bp = h;
        return TRUE;
      },
      (LPARAM)&c);
  if (bigPictureOnPc) *bigPictureOnPc = c.bp;
  return c.pid;
}

inline std::wstring SteamExe() {
  wchar_t buf[MAX_PATH] = {};
  DWORD n = sizeof buf;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe", RRF_RT_REG_SZ, nullptr, buf, &n) ==
      ERROR_SUCCESS) {
    std::wstring p = buf;  // (stored with forward slashes: the shell found no icon for it)
    for (auto& ch : p)
      if (ch == L'/') ch = L'\\';
    return p;
  }
  return L"C:\\Program Files (x86)\\Steam\\steam.exe";
}

inline int16_t Axis(float v) { return (int16_t)std::clamp(v * 32767.f, -32767.f, 32767.f); }


// The session's own environment, as the shell gives a program started from
// the Start menu: not this app's (which may come from wherever it was started:
// a terminal's ELECTRON_RUN_AS_NODE made every Electron app quit at once).
struct UserEnvironment {
  void* block = nullptr;
  UserEnvironment() {
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &tok)) {
      if (!CreateEnvironmentBlock(&block, tok, FALSE)) block = nullptr;
      CloseHandle(tok);
    }
  }
  ~UserEnvironment() {
    if (block) DestroyEnvironmentBlock(block);
  }
  DWORD flags() const { return block ? CREATE_UNICODE_ENVIRONMENT : 0; }
};

}  // namespace detail
using namespace detail;

}  // namespace space
