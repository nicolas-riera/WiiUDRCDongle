// Second espace host: its apps, what the pad shows, closing them.
#include "space/space_host_internal.h"
#include <cmath>

namespace space {

Host::Host(Logger log, std::filesystem::path stateFile)
    : statePath_(std::move(stateFile)), log_(std::move(log)), cap_(log_) {
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring built = fs::path(self).parent_path().wstring() + L"\\space_hook.dll";
  dll_ = StageDll(built);
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  RestoreState();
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
  wcsncpy_s(s.hookPath, dll_.c_str(), _TRUNCATE);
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

// The window an app shows: the newest of its programs with one (a game over
// the launcher or Big Picture that started it).
HWND Host::BestWindow(const App& app, std::vector<HWND>* popups) const {
  const Proc* best = nullptr;
  for (auto& p : app.procs) {
    if (!p->v.sh || p->released) continue;
    HWND h = (HWND)(uintptr_t)p->v.sh->mainHwnd;
    if (!h || !IsWindow(h) || !IsWindowVisible(h)) continue;
    if (GetAncestor(h, GA_ROOT) != h) continue;  // (inside another window: WebView2's page, not capturable alone)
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
