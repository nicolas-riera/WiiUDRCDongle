#pragma once
// "Second espace": putting space_hook.dll into a process (one started
// suspended for the pad, or one already running such as Steam). Used by the
// app and by the module itself (programs a pad program starts go to the pad
// too). Header-only: both sides build it.
#include <windows.h>
#include <psapi.h>

#include <cwchar>
#include <string>

#include "space/space_shared.h"

namespace space {

struct SharedView {
  HANDLE map = nullptr;
  Shared* sh = nullptr;
  HANDLE inEvent = nullptr;  // signalled after input is queued
  void Close() {
    if (sh) UnmapViewOfFile(sh);
    if (map) CloseHandle(map);
    if (inEvent) CloseHandle(inEvent);
    *this = {};
  }
  void Send(const InputEvent& e) {
    if (!sh) return;
    LONG head = sh->inHead;
    if (head - sh->inTail >= kInputRing) return;  // (full: the program is not reading)
    sh->in[head % kInputRing] = e;
    InterlockedIncrement(&sh->inHead);
    SetEvent(inEvent);
  }
};

inline void SharedNames(DWORD pid, wchar_t (&map)[64], wchar_t (&ev)[64]) {
  swprintf(map, 64, L"%ls%lu", kSharedName, pid);
  swprintf(ev, 64, L"%ls%lu", kInputEventName, pid);
}

// Creates (or reopens) the shared block of process `pid`. `init`: copied in
// when given (the host / parent's settings), else left as found.
inline bool CreateShared(DWORD pid, const Shared* init, SharedView* out) {
  wchar_t mn[64], en[64];
  SharedNames(pid, mn, en);
  out->map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), mn);
  if (!out->map) return false;
  out->sh = (Shared*)MapViewOfFile(out->map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
  out->inEvent = CreateEventW(nullptr, FALSE, FALSE, en);
  if (!out->sh || !out->inEvent) {
    out->Close();
    return false;
  }
  if (init) {
    *out->sh = *init;
    out->sh->version = kSharedVersion;
    out->sh->hookReady = 0;
    out->sh->inHead = out->sh->inTail = 0;
    out->sh->windowsSeq = 0;
    out->sh->mainHwnd = 0;
    out->sh->windowCount = 0;
    out->sh->closed = 0;
    out->sh->childCount = 0;
    out->sh->logSeq = 0;
    out->sh->log[0] = 0;
  }
  return true;
}

inline bool OpenShared(DWORD pid, SharedView* out) {
  wchar_t mn[64], en[64];
  SharedNames(pid, mn, en);
  out->map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mn);
  if (!out->map) return false;
  out->sh = (Shared*)MapViewOfFile(out->map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
  out->inEvent = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, en);
  if (!out->sh || out->sh->version != kSharedVersion) {
    out->Close();
    return false;
  }
  return true;
}

// Base address of module `name` (file name, any case) in another process.
inline HMODULE RemoteModule(HANDLE process, const wchar_t* name) {
  HMODULE mods[1024];
  DWORD need = 0;
  if (!K32EnumProcessModulesEx(process, mods, sizeof mods, &need, LIST_MODULES_64BIT)) return nullptr;
  for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; ++i) {
    wchar_t n[MAX_PATH];
    if (K32GetModuleBaseNameW(process, mods[i], n, MAX_PATH) && !_wcsicmp(n, name)) return mods[i];
  }
  return nullptr;
}

// The module of another build already in `process` (it stays until the
// program quits). One that speaks this shared block's version is used again
// (`reuse`: its file; two modules in one program would both answer the same
// block); one of an earlier version cannot be: false (restart the program).
inline bool UsableModule(HANDLE process, const std::wstring& dll, std::wstring* reuse) {
  reuse->clear();
  const size_t slash = dll.find_last_of(L"\\/");
  const std::wstring base = slash == std::wstring::npos ? dll : dll.substr(slash + 1);
  wchar_t same[32], stable[32];  // (this version's: named after a build, or the one name)
  swprintf(same, 32, L"space_hook-v%u-", kSharedVersion);
  swprintf(stable, 32, L"space_hook-v%u.dll", kSharedVersion);
  HMODULE mods[1024];
  DWORD need = 0;
  if (!K32EnumProcessModulesEx(process, mods, sizeof mods, &need, LIST_MODULES_64BIT)) return true;
  for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; ++i) {
    wchar_t n[MAX_PATH];
    if (!K32GetModuleBaseNameW(process, mods[i], n, MAX_PATH) || _wcsnicmp(n, L"space_hook", 10) ||
        !_wcsicmp(n, base.c_str()))
      continue;
    if (_wcsnicmp(n, same, wcslen(same)) && _wcsicmp(n, stable)) return false;
    wchar_t path[MAX_PATH];
    if (!K32GetModuleFileNameExW(process, mods[i], path, MAX_PATH)) return false;
    *reuse = path;
  }
  return true;
}

inline bool RunRemote(HANDLE process, void* fn, void* arg, DWORD timeoutMs, DWORD* exitCode) {
  HANDLE th = CreateRemoteThread(process, nullptr, 0, (LPTHREAD_START_ROUTINE)fn, arg, 0, nullptr);
  if (!th) return false;
  bool done = WaitForSingleObject(th, timeoutMs) == WAIT_OBJECT_0;
  if (exitCode) GetExitCodeThread(th, exitCode);
  CloseHandle(th);
  return done;
}

// The module is put into programs that may outlive the app (Steam keeps it
// until it quits): it is loaded from a copy, so a new build is never locked.
// The copy has one name, space_hook-vN.dll, replaced by each new build; while
// a program still has an earlier build's copy loaded (it cannot be replaced),
// a copy named after the build. (Each distinct module path that sets an
// in-context hook takes an entry in the system's table of hook modules, 32
// for the session: a name per build filled it, 2026-12-04.)
inline std::wstring StageDll(const std::wstring& built) {
  WIN32_FILE_ATTRIBUTE_DATA fa{};
  if (!GetFileAttributesExW(built.c_str(), GetFileExInfoStandard, &fa)) return built;
  wchar_t dir[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
  if (!n || n >= MAX_PATH) return built;
  std::wstring d = std::wstring(dir) + L"\\WiiUDRCDongle";
  CreateDirectoryW(d.c_str(), nullptr);
  d += L"\\space";
  CreateDirectoryW(d.c_str(), nullptr);
  wchar_t name[96];
  swprintf(name, 96, L"\\space_hook-v%u.dll", kSharedVersion);
  const std::wstring stable = d + name;
  WIN32_FILE_ATTRIBUTE_DATA sa{};
  if (GetFileAttributesExW(stable.c_str(), GetFileExInfoStandard, &sa) &&
      !CompareFileTime(&sa.ftLastWriteTime, &fa.ftLastWriteTime) && sa.nFileSizeLow == fa.nFileSizeLow)
    return stable;  // (this build's already: CopyFile keeps the time)
  if (CopyFileW(built.c_str(), stable.c_str(), FALSE)) return stable;  // (fails while a program has it loaded)
  swprintf(name, 96, L"\\space_hook-v%u-%08lx%08lx-%lx.dll", kSharedVersion, fa.ftLastWriteTime.dwHighDateTime,
           fa.ftLastWriteTime.dwLowDateTime, fa.nFileSizeLow);
  std::wstring staged = d + name;
  if (GetFileAttributesW(staged.c_str()) == INVALID_FILE_ATTRIBUTES && !CopyFileW(built.c_str(), staged.c_str(), TRUE))
    return built;
  return staged;
}

// The antivirus examines a module the first time it is mapped as code
// (Defender: up to 10 s for a new build, or once its signatures change),
// holding up whoever loads it: injected into a program that already runs, the
// program's loading thread waits and the injection times out (Chrome joined
// after 10 s, its window never came, 2026-12-03). Mapped here first, the wait
// is ours, in the background. Returns how long it took (ms).
inline DWORD WarmModule(const std::wstring& dll) {
  const ULONGLONG t0 = GetTickCount64();
  HANDLE f = CreateFileW(dll.c_str(), GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return 0;
  if (HANDLE m = CreateFileMappingW(f, nullptr, PAGE_EXECUTE_READ | SEC_IMAGE, 0, 0, nullptr)) {
    if (void* v = MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0)) UnmapViewOfFile(v);
    CloseHandle(m);
  }
  CloseHandle(f);
  return (DWORD)(GetTickCount64() - t0);
}

// Loads `dll` (full path of space_hook.dll, see StageDll) into `process` and attaches it
// (SpaceAttach, run outside the loader lock): it reads its shared block
// (CreateShared first) and sets hookReady once its hooks are in place.
// The process may be suspended (CREATE_SUSPENDED): it stays so.
inline bool Inject(HANDLE process, const wchar_t* dll, Shared* sh, DWORD timeoutMs, std::wstring* err) {
  auto fail = [&](const wchar_t* what) {
    if (err) *err = std::wstring(what) + L" (" + std::to_wstring(GetLastError()) + L")";
    return false;
  };
  const wchar_t* base = wcsrchr(dll, L'\\');
  base = base ? base + 1 : dll;
  HMODULE remote = RemoteModule(process, base);
  if (!remote) {
    size_t bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) return fail(L"VirtualAllocEx");
    if (!WriteProcessMemory(process, mem, dll, bytes, nullptr)) return fail(L"WriteProcessMemory");
    auto loadLib = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    DWORD code = 0;
    bool ok = RunRemote(process, loadLib, mem, timeoutMs, &code);
    VirtualFreeEx(process, mem, 0, MEM_RELEASE);
    if (!ok) return fail(L"LoadLibrary thread");
    if (!code) return fail(L"LoadLibrary");
    remote = RemoteModule(process, base);
    if (!remote) return fail(L"module not found");
  }
  // SpaceAttach's address there: same offset as in our own copy.
  HMODULE local = GetModuleHandleW(base);
  if (!local) local = LoadLibraryExW(dll, nullptr, DONT_RESOLVE_DLL_REFERENCES);
  auto fn = local ? (uint8_t*)GetProcAddress(local, "SpaceAttach") : nullptr;
  if (!fn) return fail(L"SpaceAttach missing");
  void* remoteFn = (uint8_t*)remote + (fn - (uint8_t*)local);
  if (!RunRemote(process, remoteFn, nullptr, timeoutMs, nullptr)) return fail(L"SpaceAttach thread");
  for (DWORD t = 0; t < timeoutMs && !sh->hookReady; t += 10) Sleep(10);
  if (!sh->hookReady) return fail(L"hook not ready");
  return true;
}

}  // namespace space
