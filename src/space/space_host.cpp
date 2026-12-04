// Second espace host: its apps, what the pad shows, closing them.
#include "space/space_host_internal.h"
#include <cmath>

namespace space {

Host::Host(Logger log, std::filesystem::path stateFile)
    : statePath_(std::move(stateFile)), log_(std::move(log)), cap_(log_) {
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  built_ = fs::path(self).parent_path().wstring() + L"\\space_hook.dll";
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  RestoreState();
  watch_ = std::thread(&Host::Watch, this);
  thumbs_ = std::thread(&Host::ThumbLoop, this);
  warmStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  warm_ = std::thread(&Host::WarmLoop, this);
}

// The module mapped once now, then every few minutes (the antivirus examines
// it again once its signatures change), so a launch never waits for it.
void Host::WarmLoop() {
  SetThreadDescription(GetCurrentThread(), L"space-warm");
  bool first = true;
  do {
    const std::wstring dll = Dll();
    if (first) {  // earlier builds' copies: those a program still has loaded cannot be deleted, and stay
      first = false;
      const fs::path dir = fs::path(dll).parent_path();
      std::error_code ec;
      int gone = 0;
      for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::wstring n = e.path().filename().wstring();
        if (!_wcsnicmp(n.c_str(), L"space_hook-v", 12) && e.path() != fs::path(dll) && DeleteFileW(e.path().c_str()))
          ++gone;
      }
      if (gone) Log(std::format("space: {} copies of earlier hook modules deleted", gone));
    }
    const DWORD ms = WarmModule(dll);
    if (ms > 300) Log(std::format("space: hook module examined by the antivirus in {} ms (before any launch)", ms));
  } while (WaitForSingleObject(warmStop_, 10 * 60 * 1000) == WAIT_TIMEOUT);
}

std::wstring Host::Dll() const {
  static std::mutex mu;  // (one copy at a time)
  std::lock_guard l(mu);
  return StageDll(built_);
}

Host::~Host() {
  CloseAll(true);
  for (auto& t : launches_)
    if (t.joinable()) t.join();
  stop_ = true;
  SetEvent(wake_);
  if (watch_.joinable()) watch_.join();
  SetEvent(warmStop_);
  if (warm_.joinable()) warm_.join();
  CloseHandle(warmStop_);
  {
    std::lock_guard t(thumbMu_);
    thumbCv_.notify_all();
  }
  if (thumbs_.joinable()) thumbs_.join();
  cap_.Stop();
  std::lock_guard l(mu_);
  if (steam_ && steam_->v.sh) {
    steam_->v.sh->focusHwnd = 0;  // (Steam's own foreground again)
    steam_->v.sh->muteVirtualPad = 0;
  }
  for (auto& a : apps_)
    for (auto& p : a->procs) {
      if (p->v.sh) p->v.sh->focusHwnd = 0;
      p->v.Close();
      if (p->h) CloseHandle(p->h);
    }
  apps_.clear();
  if (steam_) {
    if (steam_->v.sh) steam_->v.sh->adoptChildren = 0;
    steam_->v.Close();
    if (steam_->h) CloseHandle(steam_->h);
  }
  if (!statePath_.empty()) DeleteFileW(statePath_.c_str());  // (everything closed: nothing to take back)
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
  wcsncpy_s(s.hookPath, Dll().c_str(), _TRUNCATE);
  return s;
}

// A window of the program still shown (on the pad): a question it asks...
bool Host::HasVisibleWindow(const Proc& p) {
  if (!p.v.sh) return false;
  const LONG n = std::min<LONG>(p.v.sh->windowCount, kMaxWindows);
  for (LONG i = 0; i < n; ++i)
    if (p.v.sh->windows[i].visible) return true;
  return false;
}

std::vector<AppView> Host::Apps() const {
  std::lock_guard l(mu_);
  std::vector<AppView> v;
  for (auto& a : apps_) {
    if (!a->error.empty() || (a->closing && !a->asking)) continue;  // (closing: gone for the user already)
    AppView view{a->id, a->name, a->icon, a->window != nullptr, a->bigPicture, a->minimized};
    view.asking = a->asking;
    view.fromBigPicture = a->fromBigPicture;
    view.hwnd = a->window;
    for (HWND h : a->wins) {
      wchar_t t[256] = {};
      GetWindowTextW(h, t, 256);  // (another process's: its stored title, no message sent)
      view.windows.push_back({h, t});
    }
    // What else it started (a game from Big Picture, a launcher's game): not
    // its own programs, whose icon is the app's already (its shortcut's).
    const std::wstring own = a->dir.empty() ? L"" : Lower(a->dir) + L"\\";
    for (auto& p : a->procs) {
      if (p->exe.empty() || !p->v.sh || !p->v.sh->mainHwnd) continue;
      const std::wstring exe = Lower(p->exe);
      if (exe == Lower(a->icon) || (!own.empty() && exe.rfind(own, 0) == 0)) continue;
      if (std::find(view.more.begin(), view.more.end(), p->exe) == view.more.end()) view.more.push_back(p->exe);
    }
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
      // A game's own borderless window looks the same (Minecraft Story Mode,
      // osu!: kept behind the launch screen 15 s): not with a taskbar button
      // (a splash has none: tool window, owned or topmost), nor a screen's
      // shape (16:9, 16:10).
      const DWORD ex = (DWORD)GetWindowLongW(a->window, GWL_EXSTYLE);
      const bool taskbar = (ex & WS_EX_APPWINDOW) ||
                           (!(ex & (WS_EX_TOOLWINDOW | WS_EX_TOPMOST)) && !GetWindow(a->window, GW_OWNER));
      const double ratio = r.bottom > r.top ? (double)(r.right - r.left) / (r.bottom - r.top) : 0;
      const bool screenShape = std::abs(ratio - 16.0 / 9) < 0.03 || std::abs(ratio - 1.6) < 0.03;
      view.splash = (style & WS_CAPTION) != WS_CAPTION && !(style & WS_THICKFRAME) && area < 0.6 * screen &&
                    !taskbar && !screenShape;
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

std::vector<int> Host::TakeAsks() {
  std::lock_guard l(mu_);
  std::vector<int> v;
  v.swap(asks_);
  return v;
}

namespace {
bool HasCaption(HWND h) { return ((DWORD)GetWindowLongW(h, GWL_STYLE) & WS_CAPTION) == WS_CAPTION; }
}  // namespace

// An app's windows that the pad shows as apps of their own: its programs'
// visible top-level windows that are not popups (menus, tooltips, lists),
// dialogs included (a title bar). Not inside another window (WebView2's
// page: not capturable alone).
std::vector<HWND> Host::AppWindows(const App& app) const {
  std::vector<HWND> v;
  auto add = [&](HWND h) {
    if (h && IsWindow(h) && IsWindowVisible(h) && GetAncestor(h, GA_ROOT) == h &&
        std::find(v.begin(), v.end(), h) == v.end())
      v.push_back(h);
  };
  for (auto& p : app.procs) {
    if (!p->v.sh || p->released) continue;
    const Shared* sh = p->v.sh;
    add((HWND)(uintptr_t)sh->mainHwnd);
    for (uint32_t i = 0; i < sh->windowCount && i < (uint32_t)kMaxWindows; ++i) {
      HWND h = (HWND)(uintptr_t)sh->windows[i].hwnd;
      if (sh->windows[i].visible && (!sh->windows[i].popup || HasCaption(h))) add(h);
    }
  }
  return v;
}

// The window an app shows (the one chosen, see Watch: the newest opened
// unless the user picked another), and its popups over it (menus, tooltips:
// no title bar), bottom to top.
HWND Host::BestWindow(const App& app, std::vector<HWND>* popups) const {
  HWND main = nullptr;
  for (HWND h : app.recent)
    if (IsWindow(h) && IsWindowVisible(h)) {
      main = h;
      break;
    }
  if (!main) return nullptr;
  if (popups) {
    popups->clear();
    DWORD pid = 0;
    GetWindowThreadProcessId(main, &pid);
    std::vector<HWND> mine;
    for (auto& p : app.procs) {
      if (!p->v.sh || p->released || p->pid != pid) continue;
      const Shared* sh = p->v.sh;
      for (uint32_t i = 0; i < sh->windowCount && i < (uint32_t)kMaxWindows; ++i) {
        HWND h = (HWND)(uintptr_t)sh->windows[i].hwnd;
        if (h == main || !sh->windows[i].visible || !sh->windows[i].popup || !IsWindowVisible(h) || HasCaption(h))
          continue;
        // (its own, or nobody's: not another window's menu)
        HWND owner = GetAncestor(h, GA_ROOTOWNER);
        if (owner == main || owner == h) mine.push_back(h);
      }
    }
    for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT))
      if (std::find(mine.begin(), mine.end(), h) != mine.end()) popups->insert(popups->begin(), h);
  }
  return main;
}

void Host::Choose(int id, HWND window) {
  {
    std::lock_guard l(mu_);
    for (auto& a : apps_) {
      if (a->id != id || std::find(a->wins.begin(), a->wins.end(), window) == a->wins.end()) continue;
      std::erase(a->recent, window);
      a->recent.insert(a->recent.begin(), window);
      Log(std::format("space: {}: window {} chosen", Narrow(a->name), (void*)window));
    }
  }
  SetEvent(wake_);
}

std::map<HWND, std::vector<uint8_t>> Host::Thumbs(int id, int w, int h) {
  std::lock_guard l(thumbMu_);
  if (thumbApp_ != id || thumbW_ != w || thumbH_ != h) thumbCache_.clear();
  thumbApp_ = id, thumbW_ = w, thumbH_ = h;
  thumbAskedAt_ = GetTickCount64();
  thumbCv_.notify_one();
  return thumbCache_;
}

// The pictures of the asked app's windows: the one shown from its capture,
// the others drawn by DWM (PrintWindow, full content); on a thread of their
// own (a program that does not answer must not stop the pad's picker).
void Host::ThumbLoop() {
  SetThreadDescription(GetCurrentThread(), L"space-thumbs");
  for (;;) {
    int id, w, h;
    {
      std::unique_lock l(thumbMu_);
      thumbCv_.wait_for(l, std::chrono::milliseconds(500), [&] { return stop_.load(); });
      if (stop_) return;
      if (!thumbApp_ || GetTickCount64() - thumbAskedAt_ > 2000) continue;
      id = thumbApp_, w = thumbW_, h = thumbH_;
    }
    std::vector<HWND> wins;
    {
      std::lock_guard l(mu_);
      for (auto& a : apps_)
        if (a->id == id) wins = a->wins;
    }
    std::map<HWND, std::vector<uint8_t>> got;
    for (HWND win : wins) {
      std::vector<uint8_t> px;
      const bool shown = win == cap_.target() && id == shown_;
      if ((shown && cap_.Preview(w, h, px)) || WindowPicture(win, w, h, px)) got[win] = std::move(px);
    }
    std::lock_guard l(thumbMu_);
    if (thumbApp_ != id || thumbW_ != w || thumbH_ != h) continue;
    for (auto& [hw, px] : got) thumbCache_[hw] = std::move(px);
    std::erase_if(thumbCache_, [&](auto& e) { return std::find(wins.begin(), wins.end(), e.first) == wins.end(); });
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

void Host::ForceClose(int id) {
  std::lock_guard l(mu_);
  for (auto& a : apps_) {
    if (a->id != id) continue;
    a->closing = true;
    a->asking = false;
    if (!a->closeAt) a->closeAt = GetTickCount64();
    for (auto& p : a->procs) {
      if (p->claim) {
        InputEvent e{InputType::Release};
        p->v.Send(e);
      } else if (p->h && WaitForSingleObject(p->h, 0) == WAIT_TIMEOUT) {
        Log(std::format("space: pid {} ended (closed without answering)", p->pid));
        TerminateProcess(p->h, 0);
      }
    }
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

void Host::Repeat() { cap_.Repeat(); }

bool Host::Preview(int id, int w, int h, std::vector<uint8_t>& bgra) const {
  if (id != shown_) return false;
  return cap_.Preview(w, h, bgra);
}

}  // namespace space
