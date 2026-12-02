// Second espace host: the watch loop (programs, windows, capture).
#include "space/space_host_internal.h"

namespace space {

namespace {
// The folder a program's game lives in: its exe's, up to the folder right
// under a library (steamapps\common\X, Program Files\X...); empty for
// a program of Windows or a store's own (nothing to follow there).
std::wstring GameDir(const std::wstring& exe) {
  std::wstring dir = std::filesystem::path(exe).parent_path().wstring(), l = Lower(dir);
  for (const wchar_t* k : {L"\\windows\\", L"\\steam\\steam.exe", L"\\common files\\"})
    if (l.find(k) != std::wstring::npos) return {};
  if (l.ends_with(L"\\steam") || l.ends_with(L"\\windows") || std::count(l.begin(), l.end(), L'\\') < 2) return {};
  static const std::wstring kRoots[] = {L"\\steamapps\\common\\", L"\\program files\\", L"\\program files (x86)\\",
                                        L"\\epic games\\", L"\\ubisoft game launcher\\games\\", L"\\ea games\\"};
  for (auto& r : kRoots)
    if (size_t at = l.rfind(r); at != std::wstring::npos) {
      const size_t from = at + r.size(), to = l.find(L'\\', from);
      return to == std::wstring::npos ? dir : dir.substr(0, to);
    }
  return dir;
}
}  // namespace

// A dialog of the app shown (a window with a title bar over its main one)
// placed for the PC's screen (VLC's update notice: centred on the monitor,
// half outside the pad's picture): put in the middle of the main window,
// where the pad shows it (and touches reach it). Its own place for the
// program afterwards; a program putting it back is not fought (3 times).
void Host::FitPopups(HWND main, const std::vector<HWND>& pops) {
  if (pops.empty()) return;
  RECT area{};
  if (!GetClientRect(main, &area)) return;
  MapWindowPoints(main, nullptr, (POINT*)&area, 2);
  for (HWND h : pops) {
    const DWORD st = (DWORD)GetWindowLongW(h, GWL_STYLE);
    if ((st & WS_CAPTION) != WS_CAPTION || IsIconic(h)) continue;
    RECT vis{};
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &vis, sizeof vis))) GetWindowRect(h, &vis);
    if (vis.left >= area.left && vis.top >= area.top && vis.right <= area.right && vis.bottom <= area.bottom) continue;
    RECT wr{};
    GetWindowRect(h, &wr);
    const int aw = area.right - area.left, ah = area.bottom - area.top;
    int w = vis.right - vis.left, hh = vis.bottom - vis.top;
    // Bigger than the picture and resizable (Eden's settings, 1177 x 752):
    // the picture's size (as far as it lets itself be made smaller).
    const bool shrink = (st & WS_THICKFRAME) && (w > aw || hh > ah);
    // (the visible frame centred; still bigger: its top left corner in it)
    const int nw = shrink ? std::min(w, aw) : w, nh = shrink ? std::min(hh, ah) : hh;
    const int x = area.left + std::max(0, (aw - nw) / 2), y = area.top + std::max(0, (ah - nh) / 2);
    if (!shrink && vis.left == x && vis.top == y) continue;  // (as well placed as it can be)
    int& tries = fitted_[h];
    if (tries >= 3) continue;
    ++tries;
    const int bx = (wr.right - wr.left) - w, by = (wr.bottom - wr.top) - hh;  // (invisible borders)
    SetWindowPos(h, nullptr, x - (vis.left - wr.left), y - (vis.top - wr.top), nw + bx, nh + by,
                 (shrink ? 0 : SWP_NOSIZE) | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    Log(std::format("space: dialog {} ({}x{}) was outside the pad's picture: {}", (void*)h, w, hh,
                    shrink ? std::format("made {}x{}, in its middle", nw, nh) : std::string("put in its middle")));
  }
  std::erase_if(fitted_, [](auto& e) { return !IsWindow(e.first); });
}

// The topmost dialog of the shown app bigger than its main window's picture.
HWND Host::BigDialog(HWND main, const std::vector<HWND>& pops) const {
  RECT area{};
  if (!GetClientRect(main, &area)) return nullptr;
  for (auto it = pops.rbegin(); it != pops.rend(); ++it) {
    const DWORD st = (DWORD)GetWindowLongW(*it, GWL_STYLE);
    if ((st & WS_CAPTION) != WS_CAPTION || IsIconic(*it)) continue;
    RECT vis{};
    if (FAILED(DwmGetWindowAttribute(*it, DWMWA_EXTENDED_FRAME_BOUNDS, &vis, sizeof vis))) GetWindowRect(*it, &vis);
    if (vis.right - vis.left > area.right + 8 || vis.bottom - vis.top > area.bottom + 8) return *it;
  }
  return nullptr;
}

// (mu_ held) A program started from the app's folder since it started, not
// ours yet: joined as one of its own (its windows go to the pad).
bool Host::FollowLauncher(App& a, ULONGLONG now) {
  if (now - a.launcherScanAt < 500) return false;
  a.launcherScanAt = now;
  const std::wstring dir = Lower(a.dir) + L"\\";
  FILETIME ftNow;
  GetSystemTimeAsFileTime(&ftNow);
  const uint64_t since = (((uint64_t)ftNow.dwHighDateTime << 32) | ftNow.dwLowDateTime) - (now - a.started + 2000) * 10000;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  bool joined = false;
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok && !joined; ok = Process32NextW(snap, &pe)) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
    if (!h) continue;
    FILETIME c, e, k, u;
    const bool fresh = GetProcessTimes(h, &c, &e, &k, &u) &&
                       (((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime) >= since;
    const std::wstring path = fresh ? ImagePath(h) : L"";
    CloseHandle(h);
    if (path.empty() || Lower(path).rfind(dir, 0) != 0) continue;
    bool ours = false;
    for (auto& g : apps_)
      for (auto& p : g->procs) ours = ours || p->pid == pe.th32ProcessID;
    if (ours || std::find(a.launcherTried.begin(), a.launcherTried.end(), pe.th32ProcessID) != a.launcherTried.end())
      continue;
    a.launcherTried.push_back(pe.th32ProcessID);
    Shared init = Defaults();
    init.mode = Mode::Full;
    init.adoptChildren = 1;
    std::wstring err;
    if (AttachProc(a, pe.th32ProcessID, init, &err)) {
      a.procs.back()->claim = false;  // (the app's own: closed with it)
      a.procs.back()->exe = path;
      Log(std::format("space: {} started by its launcher: {} (pid {}) taken to the pad", Narrow(a.name), Narrow(path),
                      pe.th32ProcessID));
      joined = true;
    } else {
      Log(std::format("space: {} (pid {}) of {} could not be joined: {}", Narrow(path), pe.th32ProcessID,
                      Narrow(a.name), Narrow(err)));
    }
  }
  CloseHandle(snap);
  if (joined) a.launcherSince = 0;
  return joined;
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
            if (a->id == steamTarget_ && !a->closing) target = a.get();
          auto p = std::make_unique<Proc>();
          p->pid = cpid;
          p->h = OpenProcess(kAttachAccess, FALSE, cpid);
          p->started = now;
          if (!target || !p->h || !OpenShared(cpid, &p->v)) {
            // Started by Steam with no pad app asking any more (Big Picture
            // closed, closing): the PC's, its module idle for good.
            if (!target) {
              SharedView v;
              if (p->v.sh || OpenShared(cpid, &v)) {
                (p->v.sh ? p->v : v).Send({InputType::Detach});
                Log(std::format("space: Steam started pid {} with no pad app asking: left to the PC", cpid));
              }
              v.Close();
            }
            p->v.Close();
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
        // Big Picture quit from its own menu: Steam hides its window or
        // destroys it (a game starting only minimizes it; we only cloak it).
        // The moment its shown window goes, with none of its games running,
        // it has ended (the pad showed black for long and the app stayed
        // listed open); and in any case after 3 s without a window.
        const bool noGame =
            std::none_of(apps_.begin(), apps_.end(), [&](auto& g) { return g->fromBigPicture == a.id; });
        const bool bpGone = a.bigPicture && !a.closing && noGame && a.window && (!IsWindow(a.window) || !IsWindowVisible(a.window));
        const bool bpStale = a.bigPicture && !a.closing && noGame && a.sawWindow && a.noWindowSince &&
                             now - a.noWindowSince > 3000;
        const bool bpQuit = bpGone || bpStale;
        if (bpQuit)
          Log(std::format("space: Big Picture closed from its own menu ({})",
                          bpStale ? "no window for 3 s" : IsWindow(a.window) ? "Steam hid its window" : "Steam closed its window"));
        // Programs gone.
        for (auto pi = a.procs.begin(); pi != a.procs.end();) {
          Proc& p = **pi;
          bool dead = !p.h || WaitForSingleObject(p.h, 0) == WAIT_OBJECT_0;
          // A program of the PC's whose pad window closed, or that never got one.
          bool done = p.claim && p.v.sh &&
                      (bpQuit || (p.v.sh->closed && p.v.sh->windowCount == 0 && p.v.sh->mainHwnd == 0 && a.sawWindow) ||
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
        if (a.bigPicture) a.noWindowSince = w ? 0 : a.noWindowSince ? a.noWindowSince : now;
        if (w != a.window) {
          a.window = w;
          changed = true;
        }
        if (a.id == shown_) {
          showWindow = w;
          showPopups = pops;
        }
        // Closing, it asks a question first (save the document? end the
        // remote session?): a window of its over the main one, or the main
        // one disabled under a dialog. Never ended then: the app comes back
        // to the pad for an answer. The question gone and the app still
        // there: it was cancelled, the app stays open.
        if (a.closing) {
          const bool question = w && now - a.closeAt > 250 && (!pops.empty() || !IsWindowEnabled(w));
          if (question) {
            a.calmSince = 0;
            if (!a.asking) {
              a.asking = true;
              asks_.push_back(a.id);
              Log("space: " + Narrow(a.name) + " asks a question before closing: back on the pad");
              changed = true;
            }
          } else if (a.asking) {
            if (!a.calmSince) a.calmSince = now;
            if (now - a.calmSince > 3000) {
              Log("space: " + Narrow(a.name) + " stays open (its question was cancelled)");
              a.closing = a.asking = false;
              a.closeAt = a.calmSince = 0;
              changed = true;
            }
          }
        }
        // Closing: what was started for the pad and does not close (a tray
        // icon, hung) is ended after a while; not while it asks.
        if (a.closing && !a.asking && now - a.closeAt > 6000)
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
        // Its programs' folder, for what a launcher starts from it later.
        if (a.dir.empty() && !a.bigPicture)
          for (auto& p : a.procs) {
            if (p->exe.empty() && p->h) p->exe = ImagePath(p->h);
            if (!p->exe.empty()) {
              a.dir = GameDir(p->exe);
              break;
            }
          }
        // All gone without a window, soon after starting: an external launcher
        // may be starting it (Ubisoft Connect, EA app...): for a minute, a
        // program started from its folder is taken to the pad.
        if (a.procs.empty() && !a.sawWindow && !a.closing && !a.starting && a.error.empty() && !a.dir.empty() &&
            now - a.started < 60000) {
          if (!a.launcherSince) {
            a.launcherSince = now;
            Log("space: " + Narrow(a.name) + " left without a window: watching " + Narrow(a.dir) +
                " for what its launcher starts");
          }
          if (FollowLauncher(a, now)) changed = true;
        }
        const bool launcherWait = a.launcherSince && a.procs.empty() && !a.sawWindow && now - a.launcherSince < 60000;
        // Big Picture / a Steam game: waiting for Steam meanwhile.
        bool waiting = ((a.bigPicture || a.steamGame) && !a.sawWindow && !a.closing && now - a.started < 90000) ||
                       launcherWait;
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
            if (p->v.sh) p->v.sh->focusHwnd = 0;  // (Steam's interface: its own foreground again)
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
        // (not while they close: a game started on the PC meanwhile went to the pad)
        bool want = std::any_of(apps_.begin(), apps_.end(),
                                [](auto& a) { return (a->bigPicture || a->steamGame) && !a->closing; });
        steam_->v.sh->adoptChildren = want ? 1 : 0;
      }
    }
    // Its dialogs into the picture; one that cannot fit (Eden's settings stay
    // 725 px high) is what the pad shows, scaled, while it is open.
    if (showWindow) {
      FitPopups(showWindow, showPopups);
      if (HWND big = BigDialog(showWindow, showPopups)) {
        auto it = std::find(showPopups.begin(), showPopups.end(), big);
        showPopups.erase(showPopups.begin(), it + 1);  // (the ones over it stay)
        showWindow = big;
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
    // The modules' messages (Steam's, the apps'), into the app's log.
    {
      std::lock_guard l(mu_);
      auto take = [&](Proc& p) {
        if (!p.v.sh || p.v.sh->logSeq == p.logSeen) return;
        p.logSeen = p.v.sh->logSeq;
        const char* m = p.v.sh->log;
        if (!strncmp(m, "trace:", 6)) return;  // (SPACE_LOG tracing: its file only)
        Log(std::format("space: pid {}: {}", p.pid, std::string(m, strnlen(m, sizeof p.v.sh->log))));
      };
      for (auto& a : apps_)
        for (auto& p : a->procs) take(*p);
      if (steam_) take(*steam_);
    }
    // The virtual controller plugged: Steam started meanwhile is joined (and
    // the controller plugged again for it to open it anew, see SteamJoins).
    if (controllerWanted_ && GetTickCount64() - steamCheckAt_ > 1000) {
      steamCheckAt_ = GetTickCount64();
      bool joined;
      {
        std::lock_guard l(mu_);
        joined = steam_ && steam_->v.sh && WaitForSingleObject(steam_->h, 0) == WAIT_TIMEOUT;
      }
      if (!joined) {
        const DWORD pid = FindProcess(L"steam.exe");
        if (pid) {
          std::lock_guard l(mu_);
          std::wstring err;
          if (AttachSteam(&err)) {
            steam_->v.sh->adoptChildren = 0;
            joined = true;
            ++steamJoins_;
            changed = true;
            Log("space: Steam joined for the virtual controller");
          } else if (err != steamJoinError_) {
            steamJoinError_ = err;
            Log("space: the virtual controller stays Steam's only: " + Narrow(err));
          }
        }
        controllerSafe_ = !pid || joined;
      } else {
        controllerSafe_ = true;
      }
    }
    // Steam takes Big Picture (or its game) for the foreground window while
    // the pad shows it (its controllers get that configuration); with any
    // other app shown, it reads the virtual controller at rest.
    {
      std::lock_guard l(mu_);
      HWND focus = nullptr;
      bool steamShown = false;
      for (auto& a : apps_)
        if (a->id == shown_ && (a->bigPicture || a->fromBigPicture || a->steamGame) && !a->closing) {
          if (padFocus_) focus = a->window;
          steamShown = true;
        }
      if (steam_ && steam_->v.sh) {
        const uint64_t f = (uint64_t)(uintptr_t)focus;
        if (steam_->v.sh->focusHwnd != f) {
          focusSince_ = f ? GetTickCount64() : 0;
          Log(std::format("space: Steam told the foreground window is {} (pad focus {})", (void*)focus, (bool)padFocus_));
        }
        steam_->v.sh->focusHwnd = f;
        steam_->v.sh->muteVirtualPad = controllerWanted_ && !steamShown ? 1 : 0;
      }
      // Steam's interface too (steamwebhelper, Big Picture's program): its
      // overlay takes the controller's navigation only while its game's
      // window is the foreground one (it opened and closed, but took no
      // input, 2026-11-24 23:14).
      for (auto& a : apps_)
        if (a->bigPicture)
          for (auto& p : a->procs)
            if (p->v.sh) p->v.sh->focusHwnd = (uint64_t)(uintptr_t)focus;
    }
    if (restored_) {  // (the apps of the last run: the pad's list)
      restored_ = false;
      changed = true;
    }
    SaveState();
    if (changed && onChanged) onChanged();
  }
}

}  // namespace space
