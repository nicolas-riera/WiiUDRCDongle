// Second espace host: the watch loop (programs, windows, capture).
#include "space/space_host_internal.h"

namespace space {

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
