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
#include <format>
#include <map>

#pragma comment(lib, "dwmapi.lib")

namespace space {

namespace fs = std::filesystem;

namespace {

std::string Narrow(const std::wstring& w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

std::wstring Lower(std::wstring s) {
  for (auto& c : s) c = (wchar_t)towlower(c);
  return s;
}

std::wstring ImagePath(HANDLE h) {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = MAX_PATH * 2;
  return QueryFullProcessImageNameW(h, 0, buf, &n) ? std::wstring(buf, n) : std::wstring();
}

// Command line of another process (PROCESS_QUERY_LIMITED_INFORMATION).
std::wstring CommandLine(HANDLE h) {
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

constexpr DWORD kAttachAccess = PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE | PROCESS_TERMINATE;

// Running processes of a program (by image path), its helpers left out.
std::vector<DWORD> RunningInstances(const std::wstring& exe) {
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

DWORD FindProcess(const wchar_t* name) {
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
DWORD SteamUiProcess(HWND* bigPictureOnPc) {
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

std::wstring SteamExe() {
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

int16_t Axis(float v) { return (int16_t)std::clamp(v * 32767.f, -32767.f, 32767.f); }

}  // namespace

Host::Host(Logger log) : log_(std::move(log)), cap_(log_) {
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring built = fs::path(self).parent_path().wstring() + L"\\space_hook.dll";
  dll_ = StageDll(built);
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  watch_ = std::thread(&Host::Watch, this);
}

Host::~Host() {
  CloseAll(true);
  for (auto& t : launches_)
    if (t.joinable()) t.join();
  stop_ = true;
  SetEvent(wake_);
  if (watch_.joinable()) watch_.join();
  cap_.Stop();
  std::lock_guard l(mu_);
  if (steam_ && steam_->v.sh) steam_->v.sh->focusHwnd = 0;  // (Steam's own foreground again)
  for (auto& a : apps_)
    for (auto& p : a->procs) {
      p->v.Close();
      if (p->h) CloseHandle(p->h);
    }
  apps_.clear();
  if (steam_) {
    if (steam_->v.sh) steam_->v.sh->adoptChildren = 0;
    steam_->v.Close();
    if (steam_->h) CloseHandle(steam_->h);
  }
  CloseHandle(wake_);
}

Shared Host::Defaults() const {
  Shared s{};
  s.version = kSharedVersion;
  HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{sizeof mi};
  GetMonitorInfoW(mon, &mi);
  UINT dpi = GetDpiForSystem();
  s.clientW = MulDiv(854, dpi, 96);
  s.clientH = MulDiv(480, dpi, 96);
  s.parkX = mi.rcMonitor.left + 40;
  s.parkY = mi.rcMonitor.top + 40;
  s.pcForeground = (uint64_t)(uintptr_t)GetForegroundWindow();
  return s;
}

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

// A window of the program still shown (on the pad): a question it asks...
bool Host::HasVisibleWindow(const Proc& p) {
  if (!p.v.sh) return false;
  const LONG n = std::min<LONG>(p.v.sh->windowCount, kMaxWindows);
  for (LONG i = 0; i < n; ++i)
    if (p.v.sh->windows[i].visible) return true;
  return false;
}

bool Host::StartProc(App& app, const std::wstring& exe, const std::wstring& args, const std::wstring& dir,
                     std::wstring* err) {
  std::wstring cmd = L"\"" + exe + L"\"";
  if (!args.empty()) cmd += L" " + args;
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  UserEnvironment env;
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | env.flags(), env.block,
                      dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
    const DWORD e = GetLastError();
    if (err)
      *err = e == ERROR_ELEVATION_REQUIRED
                 ? L"Cette appli demande les droits administrateur : elle ne peut pas encore s'ouvrir sur le GamePad."
                 : std::format(L"Impossible de lancer le programme (erreur {}).", e);
    return false;
  }
  BOOL wow = FALSE;
  IsWow64Process(pi.hProcess, &wow);
  if (wow) {
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (err) *err = L"Programme 32 bits : pas encore pris en charge sur le GamePad.";
    return false;
  }
  auto p = std::make_unique<Proc>();
  p->pid = pi.dwProcessId;
  p->h = pi.hProcess;
  p->started = GetTickCount64();
  Shared init = Defaults();
  init.mode = Mode::Full;
  init.adoptChildren = 1;
  std::wstring e;
  if (!CreateShared(pi.dwProcessId, &init, &p->v) || !Inject(pi.hProcess, dll_.c_str(), p->v.sh, 10000, &e)) {
    Log("space: injection failed: " + Narrow(e));
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    p->v.Close();
    CloseHandle(pi.hProcess);
    if (err) *err = L"Le programme n'a pas pu être préparé pour le GamePad.";
    return false;
  }
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  Log(std::format("space: started {} (pid {})", Narrow(exe), pi.dwProcessId));
  app.procs.push_back(std::move(p));
  return true;
}

bool Host::AttachProc(App& app, DWORD pid, const Shared& init, std::wstring* err) {
  auto p = std::make_unique<Proc>();
  p->pid = pid;
  p->h = OpenProcess(kAttachAccess, FALSE, pid);
  p->claim = true;
  p->started = GetTickCount64();
  std::wstring e;
  if (p->h && OtherBuildLoaded(p->h, dll_)) {
    Log(std::format("space: pid {} has an earlier build's module", pid));
    CloseHandle(p->h);
    if (err) *err = L"Ce programme garde le module d'une version précédente de l'appli : redémarre-le pour l'ouvrir sur le GamePad.";
    return false;
  }
  if (!p->h || !CreateShared(pid, &init, &p->v) || !Inject(p->h, dll_.c_str(), p->v.sh, 10000, &e)) {
    Log(std::format("space: attaching to pid {} failed: {}", pid, Narrow(e)));
    p->v.Close();
    if (p->h) CloseHandle(p->h);
    if (err) *err = L"Le programme ouvert sur le PC n'a pas pu être rejoint.";
    return false;
  }
  Log(std::format("space: attached to pid {} (claim mode)", pid));
  app.procs.push_back(std::move(p));
  return true;
}

bool Host::AttachSteam(std::wstring* err) {
  if (steam_ && WaitForSingleObject(steam_->h, 0) == WAIT_TIMEOUT) return true;
  if (steam_) {
    steam_->v.Close();
    CloseHandle(steam_->h);
    steam_.reset();
  }
  DWORD pid = FindProcess(L"steam.exe");
  if (!pid) {
    if (err) *err = L"Steam n'est pas lancé.";
    return false;
  }
  auto p = std::make_unique<Proc>();
  p->pid = pid;
  p->h = OpenProcess(kAttachAccess, FALSE, pid);
  p->claim = true;
  Shared init = Defaults();
  init.mode = Mode::Claim;
  init.adoptChildren = 1;
  std::wstring e;
  if (p->h && OtherBuildLoaded(p->h, dll_)) {
    Log("space: Steam has an earlier build's module");
    CloseHandle(p->h);
    if (err) *err = L"Steam garde le module d'une version précédente de l'appli : redémarre Steam.";
    return false;
  }
  if (!p->h || !CreateShared(pid, &init, &p->v) || !Inject(p->h, dll_.c_str(), p->v.sh, 10000, &e)) {
    Log("space: attaching to Steam failed: " + Narrow(e));
    p->v.Close();
    if (p->h) CloseHandle(p->h);
    if (err) *err = L"Steam n'a pas pu être rejoint.";
    return false;
  }
  p->childrenSeen = p->v.sh->childCount;
  steam_ = std::move(p);
  Log(std::format("space: attached to steam.exe (pid {}): its games go to the pad", pid));
  return true;
}

int Host::Launch(const CatalogItem& item, std::wstring* err) {
  auto app = std::make_unique<App>();
  app->name = item.name;
  app->icon = item.link;
  app->started = GetTickCount64();
  if (!item.url.empty()) {  // a Steam game: started by Steam, adopted from it
    std::lock_guard l(mu_);
    if (!AttachSteam(err)) return 0;
    app->id = nextId_++;
    app->steamGame = true;
    steamTarget_ = app->id;
    steam_->v.sh->adoptChildren = 1;
    ShellExecuteW(nullptr, L"open", item.url.c_str(), nullptr, nullptr, SW_SHOWNOACTIVATE);
    Log("space: Steam game requested: " + Narrow(item.url));
    int id = app->id;
    apps_.push_back(std::move(app));
    SetEvent(wake_);
    return id;
  }
  std::vector<DWORD> running = RunningInstances(item.target);
  std::lock_guard l(mu_);
  for (auto& a : apps_)
    for (auto& p : a->procs)
      if (std::find(running.begin(), running.end(), p->pid) != running.end() && p->claim) {
        if (err) *err = L"Cette appli a déjà une fenêtre sur le GamePad.";
        return 0;
      }
  app->id = nextId_++;
  app->starting = true;
  const int id = app->id;
  apps_.push_back(std::move(app));
  // (finished launch threads are joined as new ones start)
  for (auto it = launches_.begin(); it != launches_.end();) {
    if (it->joinable() && WaitForSingleObject(it->native_handle(), 0) == WAIT_OBJECT_0) {
      it->join();
      it = launches_.erase(it);
    } else {
      ++it;
    }
  }
  launches_.emplace_back(&Host::LaunchNow, this, id, item);
  return id;
}

// (launch thread) Already running on the PC: a new window of it, never its PC
// window. Its running instances are joined, ready to claim the window the new
// start asks them for (browsers, Explorer, single-instance programs forward
// their command line to the running one). Then the program started for the pad.
void Host::LaunchNow(int id, CatalogItem item) {
  SetThreadDescription(GetCurrentThread(), L"space-launch");
  App work;
  std::vector<DWORD> running = RunningInstances(item.target);
  std::wstring err;
  bool stale = false;  // (a running instance holds an earlier build's module)
  for (DWORD pid : running) {
    Shared init = Defaults();
    init.mode = Mode::Claim;
    init.claimUntil = GetTickCount64() + 20000;
    init.adoptChildren = 0;
    std::wstring e;
    if (!AttachProc(work, pid, init, &e) && e.find(L"version précédente") != std::wstring::npos) stale = true, err = e;
  }
  // (started anyway it would only hand its command line to the instance
  // that cannot be joined)
  const bool started = !stale && StartProc(work, item.target, item.args, item.dir, &err);
  std::lock_guard l(mu_);
  App* app = nullptr;
  for (auto& a : apps_)
    if (a->id == id) app = a.get();
  if (!app) {  // (gone meanwhile: everything quit)
    for (auto& p : work.procs) {
      InputEvent e{p->claim ? InputType::Release : InputType::Close};
      p->v.Send(e);
      p->v.Close();
      if (p->h) CloseHandle(p->h);
    }
    return;
  }
  app->starting = false;
  app->started = GetTickCount64();
  if (!running.empty()) app->claimSince = GetTickCount64();
  if (stale) app->error = item.name + L" : " + err;
  else if (!started && running.empty()) app->error = err.empty() ? L"Le programme n'a pas pu être lancé." : err;
  for (auto& p : work.procs) {
    if (app->closing) {  // closed while starting
      InputEvent e{p->claim ? InputType::Release : InputType::Close};
      p->v.Send(e);
    }
    app->procs.push_back(std::move(p));
  }
  SetEvent(wake_);
}

int Host::LaunchBigPicture(std::wstring* err) {
  {
    std::lock_guard l(mu_);
    for (auto& a : apps_)
      if (a->bigPicture) return a->id;
  }
  HWND onPc = nullptr;
  DWORD ui = SteamUiProcess(&onPc);
  if (onPc) {
    if (err) *err = L"Big Picture est déjà ouvert sur le PC.";
    return 0;
  }
  if (!ui) {
    // Steam not running: started to the tray, Big Picture asked once its UI is up.
    {
      std::wstring cmd = L"\"" + SteamExe() + L"\" -silent";
      STARTUPINFOW si{sizeof si};
      PROCESS_INFORMATION pi{};
      UserEnvironment env;
      if (CreateProcessW(SteamExe().c_str(), cmd.data(), nullptr, nullptr, FALSE, env.flags(), env.block, nullptr, &si,
                         &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
      }
    }
    Log("space: Steam started for Big Picture");
  }
  auto app = std::make_unique<App>();
  app->name = L"Steam Big Picture";
  app->icon = SteamExe();
  app->bigPicture = true;
  app->started = GetTickCount64();
  std::lock_guard l(mu_);
  app->id = nextId_++;
  int id = app->id;
  apps_.push_back(std::move(app));
  SetEvent(wake_);
  return id;
}

// Big Picture: Steam's UI process joined (its Big Picture window claimed),
// steam.exe joined (the games it starts meanwhile go to the pad), then asked.
bool Host::StartBigPicture(App& app) {
  HWND onPc = nullptr;
  DWORD ui = SteamUiProcess(&onPc);
  if (!ui) return false;  // (Steam still starting: again later)
  std::wstring err;
  if (onPc) {
    app.error = L"Big Picture est déjà ouvert sur le PC.";
    return true;
  }
  if (!AttachSteam(&err)) {
    app.error = err;
    return true;
  }
  Shared init = Defaults();
  init.mode = Mode::Claim;
  init.claimUntil = GetTickCount64() + 10 * 60 * 1000;  // (until it shows: the first start can be slow)
  wcscpy_s(init.claimTitle, L"Big Picture");
  init.adoptChildren = 0;
  if (!AttachProc(app, ui, init, &err)) {
    app.error = err;
    return true;
  }
  steamTarget_ = app.id;
  steam_->v.sh->adoptChildren = 1;
  ShellExecuteW(nullptr, L"open", L"steam://open/bigpicture", nullptr, nullptr, SW_SHOWNOACTIVATE);
  Log("space: Big Picture asked");
  return true;
}

std::vector<AppView> Host::Apps() const {
  std::lock_guard l(mu_);
  std::vector<AppView> v;
  for (auto& a : apps_) {
    if (!a->error.empty() || a->closing) continue;  // (closing: gone for the user already)
    AppView view{a->id, a->name, a->icon, a->window != nullptr, a->bigPicture, a->minimized};
    view.fromBigPicture = a->fromBigPicture;
    for (auto& p : a->procs)
      if (!p->exe.empty() && p->v.sh && p->v.sh->mainHwnd &&
          std::find(view.more.begin(), view.more.end(), p->exe) == view.more.end())
        view.more.push_back(p->exe);
    if (a->window && !a->bigPicture && !a->steamGame) {
      // A splash (Google Earth's): no caption, not resizable, smaller than
      // most of the screen. (The launch screen stays until the program's
      // real window.)
      const DWORD style = (DWORD)GetWindowLongW(a->window, GWL_STYLE);
      RECT r{};
      GetWindowRect(a->window, &r);
      MONITORINFO mi{sizeof mi};
      GetMonitorInfoW(MonitorFromWindow(a->window, MONITOR_DEFAULTTONEAREST), &mi);
      const RECT& w = mi.rcWork;
      const double area = (double)(r.right - r.left) * (r.bottom - r.top),
                   screen = (double)(w.right - w.left) * (w.bottom - w.top);
      view.splash = (style & WS_CAPTION) != WS_CAPTION && !(style & WS_THICKFRAME) && area < 0.6 * screen;
    }
    v.push_back(std::move(view));
  }
  return v;
}

bool Host::Any() const {
  std::lock_guard l(mu_);
  return !apps_.empty();
}

std::vector<std::pair<int, std::wstring>> Host::TakeErrors() {
  std::lock_guard l(mu_);
  std::vector<std::pair<int, std::wstring>> v;
  v.swap(errors_);
  return v;
}

// The window an app shows: the newest of its programs with one (a game over
// the launcher or Big Picture that started it).
HWND Host::BestWindow(const App& app, std::vector<HWND>* popups) const {
  const Proc* best = nullptr;
  for (auto& p : app.procs) {
    if (!p->v.sh || p->released) continue;
    HWND h = (HWND)(uintptr_t)p->v.sh->mainHwnd;
    if (!h || !IsWindow(h) || !IsWindowVisible(h)) continue;
    if (!best || p->started >= best->started) best = p.get();
  }
  if (!best) return nullptr;
  HWND main = (HWND)(uintptr_t)best->v.sh->mainHwnd;
  if (popups) {
    popups->clear();
    // Its other visible windows over it, bottom to top (z-order).
    std::vector<HWND> mine;
    for (uint32_t i = 0; i < best->v.sh->windowCount && i < (uint32_t)kMaxWindows; ++i) {
      HWND h = (HWND)(uintptr_t)best->v.sh->windows[i].hwnd;
      if (h != main && best->v.sh->windows[i].visible && IsWindowVisible(h)) mine.push_back(h);
    }
    for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT))
      if (std::find(mine.begin(), mine.end(), h) != mine.end()) popups->insert(popups->begin(), h);
  }
  return main;
}

void Host::Watch() {
  SetThreadDescription(GetCurrentThread(), L"space-watch");
  while (!stop_) {
    WaitForSingleObject(wake_, 150);
    if (stop_) break;
    bool changed = false;
    HWND showWindow = nullptr;
    std::vector<HWND> showPopups;
    bool showGone = false;
    // The PC's foreground window as it is now (not a pad window, cloaked):
    // what a hooked program gives back if Windows hands it the foreground.
    // (Taken once when joined, it was minutes old: a window the user had
    // left took the focus back from the one just clicked.)
    HWND pcFg = GetForegroundWindow();
    DWORD cloaked = 0;
    if (pcFg) DwmGetWindowAttribute(pcFg, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    if (cloaked) pcFg = nullptr;
    {
      std::lock_guard l(mu_);
      ULONGLONG now = GetTickCount64();
      if (pcFg) {
        for (auto& a : apps_)
          for (auto& p : a->procs)
            if (p->v.sh) p->v.sh->pcForeground = (uint64_t)(uintptr_t)pcFg;
        if (steam_ && steam_->v.sh) steam_->v.sh->pcForeground = (uint64_t)(uintptr_t)pcFg;
      }
      // Programs Steam started: to the app that asked (Big Picture, a game).
      if (steam_ && steam_->v.sh) {
        LONG n = steam_->v.sh->childCount;
        for (; steam_->childrenSeen < n && steam_->childrenSeen < kMaxChildren; ++steam_->childrenSeen) {
          DWORD cpid = steam_->v.sh->children[steam_->childrenSeen];
          App* target = nullptr;
          for (auto& a : apps_)
            if (a->id == steamTarget_) target = a.get();
          auto p = std::make_unique<Proc>();
          p->pid = cpid;
          p->h = OpenProcess(kAttachAccess, FALSE, cpid);
          p->started = now;
          if (!target || !p->h || !OpenShared(cpid, &p->v)) {
            if (p->h) CloseHandle(p->h);
            continue;
          }
          p->exe = ImagePath(p->h);
          if (target->bigPicture) {
            // A game started from Big Picture: an app of its own (its chip,
            // its icon; Big Picture stays reachable), named after its folder
            // in the Steam library. (What Steam starts for the same game
            // right after joins it.)
            App* game = nullptr;
            for (auto& a : apps_)
              if (a->fromBigPicture == target->id && !a->closing && now - a->started < 15000) game = a.get();
            if (!game) {
              auto g = std::make_unique<App>();
              g->id = nextId_++;
              g->steamGame = true;
              g->fromBigPicture = target->id;
              g->started = now;
              g->icon = p->exe;
              std::wstring name = std::filesystem::path(p->exe).stem().wstring();
              const std::wstring lower = [&] {
                std::wstring l = p->exe;
                for (auto& ch : l) ch = (wchar_t)towlower(ch);
                return l;
              }();
              const std::wstring kCommon = L"\\steamapps\\common\\";
              const size_t at = lower.find(kCommon);
              if (at != std::wstring::npos) {
                const size_t from = at + kCommon.size(), to = p->exe.find(L'\\', from);
                if (to != std::wstring::npos && to > from) name = p->exe.substr(from, to - from);
              }
              g->name = name;
              game = g.get();
              apps_.push_back(std::move(g));
            }
            Log(std::format("space: Steam started pid {} for {} (from Big Picture)", cpid, Narrow(game->name)));
            game->procs.push_back(std::move(p));
          } else {
            Log(std::format("space: Steam started pid {} for {}", cpid, Narrow(target->name)));
            target->procs.push_back(std::move(p));
          }
          changed = true;
        }
      }
      for (auto it = apps_.begin(); it != apps_.end();) {
        App& a = **it;
        if (a.bigPicture && a.procs.empty() && a.error.empty()) {
          if (!StartBigPicture(a) && now - a.started > 90000) a.error = L"Steam ne s'est pas lancé.";
        }
        // Programs the app's programs started.
        for (size_t i = 0; i < a.procs.size(); ++i) {
          Proc& p = *a.procs[i];
          if (!p.v.sh) continue;
          LONG n = p.v.sh->childCount;
          for (; p.childrenSeen < n && p.childrenSeen < kMaxChildren; ++p.childrenSeen) {
            DWORD cpid = p.v.sh->children[p.childrenSeen];
            auto c = std::make_unique<Proc>();
            c->pid = cpid;
            c->h = OpenProcess(kAttachAccess, FALSE, cpid);
            c->started = now;
            if (c->h && OpenShared(cpid, &c->v)) {
              c->exe = ImagePath(c->h);
              Log(std::format("space: {} started pid {}", Narrow(a.name), cpid));
              a.procs.push_back(std::move(c));
              changed = true;
            } else if (c->h) {
              CloseHandle(c->h);
            }
          }
        }
        // Only the PC's running instances left (what was started for the pad
        // handed its command line to them and quit): they get a few seconds
        // to open a window for the pad.
        const bool onlyClaims = a.claimSince && !a.starting && !a.procs.empty() &&
                                std::all_of(a.procs.begin(), a.procs.end(), [](auto& p) { return p->claim; });
        if (!onlyClaims) a.aloneSince = 0;
        else if (!a.aloneSince) a.aloneSince = now;
        // Programs gone.
        for (auto pi = a.procs.begin(); pi != a.procs.end();) {
          Proc& p = **pi;
          bool dead = !p.h || WaitForSingleObject(p.h, 0) == WAIT_OBJECT_0;
          // A program of the PC's whose pad window closed, or that never got one.
          bool done = p.claim && p.v.sh &&
                      ((p.v.sh->closed && p.v.sh->windowCount == 0 && p.v.sh->mainHwnd == 0 && a.sawWindow) ||
                       (!a.bigPicture && p.v.sh->windowCount == 0 && p.v.sh->mainHwnd == 0 && a.claimSince &&
                        ((now > p.v.sh->claimUntil && now - a.claimSince > 20000) ||
                         (a.aloneSince && now - a.aloneSince > 4000))));
          if (dead || done) {
            Log(std::format("space: pid {} of {} {}", p.pid, Narrow(a.name), dead ? "ended" : "left"));
            if (done && !dead && p.v.sh) {
              p.v.sh->adoptChildren = 0, p.v.sh->claimUntil = 0;
              // A window still taken for the pad goes back (its own, hidden as
              // it was) or is closed (opened for the pad): never left cloaked
              // in the PC's program (Chrome's rendering broke on the PC).
              if (p.v.sh->windowCount || p.v.sh->mainHwnd) {
                InputEvent e{InputType::Release};
                p.v.Send(e);
              }
            }
            p.v.Close();
            if (p.h) CloseHandle(p.h);
            pi = a.procs.erase(pi);
            changed = true;
          } else {
            ++pi;
          }
        }
        long minimizedSeq = 0;
        for (auto& p : a.procs)
          if (p->v.sh) {
            minimizedSeq += p->v.sh->minimizedSeq;
            if (p->v.sh->elevationAsked) a.elevation = true;
          }
        // It minimized itself: the pad goes back to the list, unless another
        // window of it comes meanwhile. (Big Picture minimizes itself when a
        // game starts: never.)
        if (minimizedSeq != a.minimizedSeen) {  // (lower: a program of it ended)
          if (minimizedSeq > a.minimizedSeen && !a.bigPicture) a.minimizedAt = now, a.minimizedWindow = a.window;
          a.minimizedSeen = minimizedSeq;
        }
        std::vector<HWND> pops;
        HWND w = BestWindow(a, &pops);
        if (a.minimizedAt && w != a.minimizedWindow) a.minimizedAt = 0;
        if (a.minimizedAt && now - a.minimizedAt > 1200) {
          a.minimizedAt = 0;
          ++a.minimized;
          changed = true;
        }
        if (w) a.sawWindow = true;
        if (w != a.window) {
          a.window = w;
          changed = true;
        }
        if (a.id == shown_) {
          showWindow = w;
          showPopups = pops;
        }
        // Closing: what was started for the pad and does not close (a
        // question it asks, a tray icon) is ended after a while.
        if (a.closing && now - a.closeAt > 6000)
          for (auto pi = a.procs.begin(); pi != a.procs.end();) {
            Proc& p = **pi;
            if (p.claim || !p.h || WaitForSingleObject(p.h, 0) != WAIT_TIMEOUT) {
              ++pi;
              continue;
            }
            if (!HasVisibleWindow(p)) {
              // Still running without a window (OneNote stays in the
              // background; ended, it asks how to start next time): given
              // back to the PC as a program of its own.
              Log(std::format("space: pid {} stays without a window: given back to the PC", p.pid));
              InputEvent e{InputType::Detach};
              p.v.Send(e);
              pi = a.procs.erase(pi);
              changed = true;
              continue;
            }
            Log(std::format("space: pid {} did not close: ended", p.pid));
            TerminateProcess(p.h, 0);
            ++pi;
          }
        // Big Picture / a Steam game: waiting for Steam meanwhile.
        bool waiting = (a.bigPicture || a.steamGame) && !a.sawWindow && !a.closing && now - a.started < 90000;
        bool ended = !a.error.empty() || (a.procs.empty() && !waiting && !a.starting);
        if (ended && a.error.empty() && !a.sawWindow && !a.closing)
          a.error = a.elevation    ? L"Cette appli demande les droits administrateur : elle ne peut pas encore "
                                     L"s'ouvrir sur le GamePad."
                    : a.steamGame  ? L"Le jeu ne s'est pas lancé."
                    : a.bigPicture ? L"Big Picture ne s'est pas ouvert."
                    : a.claimSince ? a.name + L" est déjà ouvert sur le PC et ne sait pas ouvrir une deuxième fenêtre : "
                                             L"ferme-le sur le PC pour l'ouvrir sur le GamePad."
                                   : L"L'appli s'est fermée sans s'afficher.";
        if (!a.error.empty()) errors_.push_back({a.id, a.error});
        if (ended) {
          Log("space: " + Narrow(a.name) + " closed" + (a.error.empty() ? "" : " (" + Narrow(a.error) + ")"));
          if (a.id == shown_) showGone = true;
          if (steamTarget_ == a.id) steamTarget_ = 0;
          for (auto& p : a.procs) {
            p->v.Close();
            if (p->h) CloseHandle(p->h);
          }
          it = apps_.erase(it);
          changed = true;
        } else {
          ++it;
        }
      }
      // Steam's games go to the pad only while Big Picture or a game asked
      // for is there.
      if (steam_ && steam_->v.sh) {
        bool want = std::any_of(apps_.begin(), apps_.end(), [](auto& a) { return a->bigPicture || a->steamGame; });
        steam_->v.sh->adoptChildren = want ? 1 : 0;
      }
    }
    // The capture follows the shown app's window (started and stopped here only).
    if (showGone) shown_ = 0;
    int want = shown_;
    if (!want || !showWindow) {
      if (cap_.running()) cap_.Stop();
      capFor_ = 0;
    } else if (want != capFor_ || showWindow != cap_.target()) {
      Log(std::format("space: showing window {}", (void*)showWindow));
      capFor_ = want;
      // A window's first frames are black until it has drawn (OpenGL
      // windows, a window just shown): left out, 3 s at most.
      auto drawn = std::make_shared<bool>(false);
      const ULONGLONG startAt = GetTickCount64();
      cap_.Start(showWindow, [this, drawn, startAt](std::vector<uint8_t>&& f) {
        if (!*drawn) {
          bool black = true;
          const size_t y = std::min(f.size(), (size_t)854 * 480);
          for (size_t i = 0; black && i < y; i += 97) black = f[i] <= 20;
          if (black && GetTickCount64() - startAt < 3000) return;
          *drawn = true;
        }
        OnFrame cb;
        {
          std::lock_guard l(frameMu_);
          cb = onFrame_;
        }
        if (cb) cb(std::move(f));
      });
    }
    if (cap_.running()) cap_.SetPopups(showPopups);
    // Steam takes Big Picture for the foreground window while the pad shows
    // it (its controllers get Big Picture's configuration).
    {
      std::lock_guard l(mu_);
      HWND focus = nullptr;
      for (auto& a : apps_)
        if (a->id == shown_ && (a->bigPicture || a->fromBigPicture) && !a->closing) focus = a->window;
      if (steam_ && steam_->v.sh) {
        const uint64_t f = (uint64_t)(uintptr_t)focus;
        if (steam_->v.sh->focusHwnd != f) focusSince_ = f ? GetTickCount64() : 0;
        steam_->v.sh->focusHwnd = f;
      }
    }
    if (changed && onChanged) onChanged();
  }
}

void Host::Show(int id, OnFrame onFrame) {
  {
    std::lock_guard l(frameMu_);
    onFrame_ = std::move(onFrame);
  }
  {
    std::lock_guard l(mu_);
    shown_ = id;
    touchDown_ = false;
    for (auto& a : apps_)
      for (auto& p : a->procs)
        if (p->v.sh) p->v.sh->padConnected = a->id == id ? 1 : 0;
  }
  SetEvent(wake_);
  // Its window gets the activation messages again (it may have changed).
  std::lock_guard l(mu_);
  for (auto& a : apps_)
    if (a->id == id)
      for (auto& p : a->procs)
        if (p->v.sh && p->v.sh->mainHwnd) {
          InputEvent e{InputType::Activate};
          p->v.Send(e);
        }
}

void Host::Close(int id) {
  std::lock_guard l(mu_);
  for (auto& a : apps_) {
    if (a->id != id) continue;
    a->closing = true;
    for (auto& p : a->procs) {
      InputEvent e{p->claim ? InputType::Release : InputType::Close};
      p->v.Send(e);
      if (p->claim && p->v.sh) p->v.sh->claimUntil = 0;
    }
    if (!a->closeAt) a->closeAt = GetTickCount64();
  }
  SetEvent(wake_);
}

void Host::CloseAll(bool wait) {
  std::vector<int> ids;
  {
    std::lock_guard l(mu_);
    for (auto& a : apps_) ids.push_back(a->id);
  }
  for (int id : ids) Close(id);
  if (!wait) return;
  // Programs started for the pad that do not close (a question they ask...)
  // are ended after a while; the PC's programs keep running.
  for (int i = 0; i < 50 && Any(); ++i) Sleep(100);
  std::lock_guard l(mu_);
  for (auto& a : apps_)
    for (auto& p : a->procs)
      if (!p->claim && p->h && WaitForSingleObject(p->h, 0) == WAIT_TIMEOUT) {
        if (!HasVisibleWindow(*p)) {  // (as in Watch: given back to the PC)
          Log(std::format("space: pid {} stays without a window: given back to the PC", p->pid));
          InputEvent e{InputType::Detach};
          p->v.Send(e);
          continue;
        }
        Log(std::format("space: pid {} did not close: ended", p->pid));
        TerminateProcess(p->h, 0);
      }
}

void Host::Touch(bool down, float x, float y) {
  POINT pt{};
  bool in = cap_.MapToClient(x, y, &pt);
  std::lock_guard l(mu_);
  SharedView* v = ShownView();
  if (!v) return;
  if (down && !touchDown_) {
    if (!in) return;
    touchDown_ = true;
    v->Send({InputType::MouseMove, pt.x, pt.y});
    v->Send({InputType::MouseDown, pt.x, pt.y, 0});
  } else if (down) {
    if (in) v->Send({InputType::MouseMove, pt.x, pt.y});
  } else if (touchDown_) {
    touchDown_ = false;
    v->Send({InputType::MouseUp, pt.x, pt.y, 0});
  }
}

SharedView* Host::ShownView() {
  for (auto& a : apps_) {
    if (a->id != shown_ || !a->window) continue;
    for (auto& p : a->procs)
      if (p->v.sh && (HWND)(uintptr_t)p->v.sh->mainHwnd == a->window) return &p->v;
  }
  return nullptr;
}

bool Host::ShownIsBigPicture() {
  for (auto& a : apps_) {
    if (a->id != shown_ || !a->bigPicture || !a->window) continue;
    for (auto& p : a->procs)
      if (p->claim && p->v.sh && (HWND)(uintptr_t)p->v.sh->mainHwnd == a->window) return true;
  }
  return false;
}

std::set<DWORD> Host::PadPrograms() const {
  std::lock_guard l(mu_);
  std::set<DWORD> v;
  for (auto& a : apps_)
    for (auto& p : a->procs)
      if (!p->claim && p->h && WaitForSingleObject(p->h, 0) == WAIT_TIMEOUT) v.insert(p->pid);
  return v;
}

bool Host::BigPictureOpen() const {
  std::lock_guard l(mu_);
  return std::any_of(apps_.begin(), apps_.end(),
                     [](auto& a) { return (a->bigPicture || a->fromBigPicture) && !a->closing; });
}

// (and Steam has taken it for the foreground window a moment ago: its
// controller configuration is Big Picture's by then)
// (Big Picture or a game it started: Steam gives the game the controller)
bool Host::BigPictureShown() {
  std::lock_guard l(mu_);
  bool shown = false;
  for (auto& a : apps_)
    if (a->id == shown_ && (a->bigPicture || a->fromBigPicture) && a->window && !a->closing) shown = true;
  return shown && focusSince_ && GetTickCount64() - focusSince_ > 700;
}

void Host::Pad(const drc::InputState& s, bool forApp, bool keys) {
  using namespace drc;
  uint32_t b = forApp ? s.buttons : 0;
  PadState ps{};
  auto map = [&](uint32_t from, uint16_t to) {
    if (b & from) ps.buttons |= to;
  };
  map(BTN_UP, XINPUT_GAMEPAD_DPAD_UP);
  map(BTN_DOWN, XINPUT_GAMEPAD_DPAD_DOWN);
  map(BTN_LEFT, XINPUT_GAMEPAD_DPAD_LEFT);
  map(BTN_RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT);
  map(BTN_PLUS, XINPUT_GAMEPAD_START);
  map(BTN_MINUS, XINPUT_GAMEPAD_BACK);
  map(BTN_L3, XINPUT_GAMEPAD_LEFT_THUMB);
  map(BTN_R3, XINPUT_GAMEPAD_RIGHT_THUMB);
  map(BTN_L, XINPUT_GAMEPAD_LEFT_SHOULDER);
  map(BTN_R, XINPUT_GAMEPAD_RIGHT_SHOULDER);
  // By label, as printed on the pad (A confirms, as on the Wii U).
  map(BTN_A, XINPUT_GAMEPAD_A);
  map(BTN_B, XINPUT_GAMEPAD_B);
  map(BTN_X, XINPUT_GAMEPAD_X);
  map(BTN_Y, XINPUT_GAMEPAD_Y);
  ps.lt = (b & BTN_ZL) ? 255 : 0;
  ps.rt = (b & BTN_ZR) ? 255 : 0;
  if (forApp) {
    ps.lx = Axis(s.lx), ps.ly = Axis(s.ly), ps.rx = Axis(s.rx), ps.ry = Axis(s.ry);
  }
  std::lock_guard l(mu_);
  for (auto& a : apps_) {
    if (a->id != shown_) continue;
    for (auto& p : a->procs) {
      if (!p->v.sh) continue;
      PadState& cur = p->v.sh->pad;
      if (memcmp(&cur.buttons, &ps.buttons, sizeof(PadState) - offsetof(PadState, buttons)) != 0) {
        ps.packet = ++packet_;
        cur = ps;
      }
      p->v.sh->padConnected = 1;
    }
  }
  // Big Picture itself (not a game): its keyboard controls (arrows, Enter,
  // Escape...), repeated while held, as the Steam client reads the
  // controllers itself.
  if (!keys || !ShownIsBigPicture()) {
    prevButtons_ = keys ? b : 0;
    return;
  }
  SharedView* v = ShownView();
  if (!v) return;
  uint32_t dirs = b & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT);
  if (forApp) {  // the left stick steers too
    if (s.ly > 0.6f) dirs |= BTN_UP;
    if (s.ly < -0.6f) dirs |= BTN_DOWN;
    if (s.lx < -0.6f) dirs |= BTN_LEFT;
    if (s.lx > 0.6f) dirs |= BTN_RIGHT;
  }
  uint32_t all = (b & ~(BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) | dirs;
  static const std::pair<uint32_t, UINT> kKeys[] = {
      {BTN_UP, VK_UP},       {BTN_DOWN, VK_DOWN}, {BTN_LEFT, VK_LEFT}, {BTN_RIGHT, VK_RIGHT},
      {BTN_A, VK_RETURN},    {BTN_B, VK_ESCAPE},  {BTN_PLUS, VK_F9},   {BTN_MINUS, VK_F1},
      {BTN_L, VK_PRIOR},     {BTN_R, VK_NEXT},
  };
  ULONGLONG now = GetTickCount64();
  for (auto [btn, vk] : kKeys) {
    bool was = prevButtons_ & btn, is = all & btn;
    if (is && !was) {
      InputEvent e{InputType::KeyDown};
      e.vk = vk;
      e.ch = vk == VK_RETURN ? L'\r' : vk == VK_ESCAPE ? 0x1b : 0;
      v->Send(e);
      if (btn & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) repeatKey_ = btn, repeatAt_ = now + 400;
    } else if (!is && was) {
      InputEvent e{InputType::KeyUp};
      e.vk = vk;
      v->Send(e);
      if (repeatKey_ == btn) repeatKey_ = 0;
    } else if (is && repeatKey_ == btn && now >= repeatAt_) {
      InputEvent e{InputType::KeyDown};
      e.vk = vk;
      v->Send(e);
      repeatAt_ = now + 110;
    }
  }
  prevButtons_ = all;
}

void Host::Key(UINT vk, bool down, wchar_t ch) {
  std::lock_guard l(mu_);
  SharedView* v = ShownView();
  if (!v) return;
  InputEvent e{down ? InputType::KeyDown : InputType::KeyUp};
  e.vk = vk;
  e.ch = ch;
  v->Send(e);
}

void Host::Text(const std::wstring& s) {
  std::lock_guard l(mu_);
  SharedView* v = ShownView();
  if (!v) return;
  for (wchar_t c : s) {
    InputEvent e{InputType::Char};
    e.ch = c;
    v->Send(e);
  }
}

void Host::Repeat() { cap_.Repeat(); }

bool Host::Preview(int id, int w, int h, std::vector<uint8_t>& bgra) const {
  if (id != shown_) return false;
  return cap_.Preview(w, h, bgra);
}

}  // namespace space
