#pragma once
// "Second espace" host (in the app): starts programs for the GamePad with
// space_hook.dll in them (or claims a new window of a program already running
// on the PC: Steam's Big Picture, a browser's new window), follows them and
// the programs they start, shows one of them on the pad (window capture), and
// passes the pad's input to it. Their windows never show on the PC.
#include <windows.h>

#include <map>
#include <set>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "drc/input.h"
#include "space/catalog.h"
#include "space/space_inject.h"
#include "space/window_capture.h"

namespace space {

struct AppView {
  int id = 0;
  std::wstring name;
  std::wstring icon;     // file with its icon (shortcut / program)
  bool window = false;   // has a window to show
  bool bigPicture = false;
  long minimized = 0;    // times it minimized itself (the pad then shows the app list)
  std::vector<std::wstring> more;  // programs it started that have a window (a game from Big Picture): their files
  bool splash = false;   // its window is a start-up splash (no frame, fixed size, small): still loading
  int fromBigPicture = 0;  // a game started from Big Picture (that app's id): shown once it has a window
  HWND hwnd = nullptr;     // its window on the pad (the PC window's previews)
  // Its windows, each shown on the pad as an app of its own (a dialog, a
  // game's window beside its emulator's list), oldest first; `hwnd` is the one shown.
  struct Win {
    HWND h;
    std::wstring title;
  };
  std::vector<Win> windows;
  bool asking = false;     // closing, it waits for an answer to a question of its
};

class Host {
 public:
  using Logger = std::function<void(const std::string&)>;
  using OnFrame = std::function<void(std::vector<uint8_t>&& i420)>;
  // `stateFile`: where the open apps are kept, so that the next run takes
  // back the programs this one leaves open (ended, crashed).
  explicit Host(Logger log, std::filesystem::path stateFile = {});
  ~Host();  // closes everything

  // Starts a Start menu item for the pad; its id (> 0), or 0 with `err` set
  // (shown to the user).
  int Launch(const CatalogItem& item, std::wstring* err);
  int LaunchBigPicture(std::wstring* err);
  std::vector<AppView> Apps() const;
  bool Any() const;
  // The app shown on the pad (0: none): its frames go to `onFrame`.
  void Show(int id, OnFrame onFrame);
  int shown() const { return shown_; }
  void Close(int id);  // asks it to close (its windows put back where it believes they are)
  void CloseAll(bool wait);
  // Input for the shown app.
  void Touch(bool down, float x, float y);  // 0..1 across the pad picture
  // Controller state (forApp false: released). `keys`: Big Picture gets its
  // keyboard controls from it (no virtual controller for Steam).
  // `steamController`: the virtual controller reaches the shown app through
  // Steam: a Steam game reads it (real XInput), not the pad's emulated one.
  void Pad(const drc::InputState& s, bool forApp, bool keys = true, bool steamController = false);
  // The programs started for the pad (not the PC's programs joined in claim
  // mode): their sound goes to the pad.
  std::set<DWORD> PadPrograms() const;
  bool BigPictureOpen() const;  // Big Picture (or a Steam game) runs for the pad
  // The virtual controller, plugged for the whole Second espace: Steam is
  // joined first (a pad app that is not Steam's: Steam reads it at rest, see
  // hook/hid_mute.inl), and kept joined while `on`. Blocking (joins Steam).
  void PrepareController();
  void WantController(bool on);
  // The shown app gets the controller's input: Steam's (Big Picture, its
  // games) once Steam takes it for the foreground window, any other once
  // Steam cannot see it (not running, or joined).
  bool ControllerToShown();
  // Steam joined by the watch (started after the controller was plugged):
  // the controller is to be plugged again, for Steam to open it anew.
  int SteamJoins() const { return steamJoins_; }
  // The pad really has the shown app: Second espace running, the pad awake
  // and its input going to the app (not its HOME menu, a popup...). Only
  // then is Steam told Big Picture / its game is the foreground window (a
  // PC controller goes to the PC's foreground otherwise). Any thread.
  void SetPadFocus(bool on) {
    if (padFocus_.exchange(on) != on) SetEvent(wake_);
  }
  void Key(UINT vk, bool down, wchar_t ch = 0);
  void Text(const std::wstring& s);
  void Repeat();  // the last picture again (after a popup of ours covered it)
  bool Preview(int id, int w, int h, std::vector<uint8_t>& bgra) const;
  // One of the app's windows to show (AppView::windows): it stays the one
  // shown until another opens or it closes.
  void Choose(int id, HWND window);
  // Small pictures of an app's windows (w x h BGRA), refreshed in the
  // background while asked for (a picture each half second at most).
  std::map<HWND, std::vector<uint8_t>> Thumbs(int id, int w, int h);
  // Something changed (an app started, got its window, ended); any thread.
  std::function<void()> onChanged;
  // Apps that could not start (id, message for the user), since the last call.
  std::vector<std::pair<int, std::wstring>> TakeErrors();
  // Ends an app at once (its question unanswered): what was started for the
  // pad is terminated, the PC's programs only give their windows back.
  void ForceClose(int id);
  // Apps that, closing, ask a question first (the pad shows them), since the last call.
  std::vector<int> TakeAsks();

 private:
  struct Proc {
    DWORD pid = 0;
    HANDLE h = nullptr;
    SharedView v;
    bool claim = false;     // a program of the PC's: only claimed windows
    bool released = false;
    LONG childrenSeen = 0;
    LONG logSeen = 0;       // its module's messages logged
    ULONGLONG started = 0;
    std::wstring exe;     // started by the app's programs (or Steam for it): its file
  };
  struct App {
    int id = 0;
    std::wstring name, icon;
    std::vector<std::unique_ptr<Proc>> procs;
    bool bigPicture = false;
    bool steamGame = false;  // started by Steam (adopted from steam.exe)
    int fromBigPicture = 0;  // a game started from Big Picture: that app's id (an app of its own)
    bool sawWindow = false;
    std::wstring error;      // could not start: dropped, the user told
    HWND window = nullptr;  // shown on the pad
    ULONGLONG started = 0, claimSince = 0, closeAt = 0;
    ULONGLONG aloneSince = 0;
    long minimizedSeen = 0;            // the hooks' minimize counts, summed
    ULONGLONG minimizedAt = 0;         // minimized itself (confirmed 1.2 s later)
    HWND minimizedWindow = nullptr;    // (its window then)  // only the PC's instances left (claim mode) since
    bool closing = false;
    bool asking = false;      // closing, it asks a question first (shown on the pad again)
    ULONGLONG calmSince = 0;  // ... the question gone since
    bool starting = false;  // its programs being started / joined (launch thread)
    long minimized = 0;  // times it minimized itself (confirmed)
    bool elevation = false;  // a program of it asked to start as administrator
    ULONGLONG noWindowSince = 0;  // Big Picture: without a window since
    // Its programs' folder (a game's): what an external launcher starts from
    // there afterwards is its, too (UNO: its exe asks Ubisoft Connect, which
    // starts the game, then quits).
    std::wstring dir;
    ULONGLONG launcherSince = 0;  // all its programs gone without a window since
    ULONGLONG launcherScanAt = 0;
    std::vector<DWORD> launcherTried;  // (could not be joined: not again)
    // Its windows (apps of their own on the pad): in order of appearance,
    // and the most recently shown first; the one shown is recent.front().
    std::vector<HWND> wins, recent;
    HWND activated = nullptr;     // its program told to make it its main window
    ULONGLONG activatedAt = 0;
  };
  std::vector<HWND> AppWindows(const App& app) const;  // (mu_ held) its windows now
  void ThumbLoop();
  std::thread thumbs_;
  std::mutex thumbMu_;
  std::condition_variable thumbCv_;
  int thumbApp_ = 0;            // (thumbMu_) the app whose windows' pictures are wanted
  int thumbW_ = 0, thumbH_ = 0;
  ULONGLONG thumbAskedAt_ = 0;
  std::map<HWND, std::vector<uint8_t>> thumbCache_;  // (thumbMu_)
  bool FollowLauncher(App& a, ULONGLONG now);
  static bool HasVisibleWindow(const Proc& p);  // (a question it asks: still on the pad)
  Shared Defaults() const;
  bool StartProc(App& app, const std::wstring& exe, const std::wstring& args, const std::wstring& dir,
                 std::wstring* err);
  bool AttachProc(App& app, DWORD pid, const Shared& init, std::wstring* err);
  bool AttachSteam(std::wstring* err);   // (mu_ held)
  bool StartBigPicture(App& app);        // (mu_ held) false: Steam not ready yet
  SharedView* ShownView();               // (mu_ held) the shown window's program
  bool ShownIsBigPicture();              // (mu_ held)
  void Watch();
  // The open apps in stateFile (space_host_state.cpp).
  std::string StateText() const;  // (mu_ held)
  void SaveState();
  void RestoreState();
  std::filesystem::path statePath_;
  std::string savedState_;
  bool restored_ = false;  // apps of the last run taken back (told once the watch runs)
  HWND BestWindow(const App& app, std::vector<HWND>* popups) const;
  void Log(const std::string& s) const {
    if (log_) log_(s);
  }

  Logger log_;
  // The hook module, staged anew from the build next to the exe at each use:
  // a module rebuilt while the app runs goes to the next program started.
  std::wstring Dll() const;
  std::wstring built_;
  mutable std::mutex mu_;
  ULONGLONG focusSince_ = 0;  // Steam told Big Picture is the foreground window since
  std::atomic<bool> controllerWanted_{false};
  std::atomic<bool> padFocus_{false};
  std::atomic<int> toShownLogged_{-1};        // (diagnostics: last ControllerToShown / XInput mode logged)
  uint32_t connectedLogged_ = 0;
  std::atomic<bool> controllerSafe_{false};  // Steam cannot see the controller's input unmuted
  std::atomic<int> steamJoins_{0};
  ULONGLONG steamCheckAt_ = 0;
  std::wstring steamJoinError_;  // (logged once)
  std::vector<std::unique_ptr<App>> apps_;
  std::unique_ptr<Proc> steam_;  // steam.exe, joined while Big Picture / a Steam game is on the pad
  int steamTarget_ = 0;          // the app the games Steam starts belong to
  std::vector<std::pair<int, std::wstring>> errors_;
  std::vector<int> asks_;
  int nextId_ = 1;
  std::atomic<int> shown_{0};
  std::mutex frameMu_;
  OnFrame onFrame_;
  int capFor_ = 0;  // (watcher) the app the capture runs for
  WindowCapture cap_;
  std::thread watch_;
  std::thread warm_;  // (the module shown to the antivirus before any launch, see WarmModule)
  HANDLE warmStop_ = nullptr;
  void WarmLoop();
  // Launches run here, never on the caller's (UI) thread: joining a program,
  // injecting the module, waiting for it can take seconds.
  std::vector<std::thread> launches_;
  void LaunchNow(int id, CatalogItem item);
  bool StartPackaged(App& app, const CatalogItem& item, std::wstring* err);
  std::atomic<bool> stop_{false};
  HANDLE wake_ = nullptr;
  // Input state.
  bool touchDown_ = false;
  uint32_t prevButtons_ = 0;
  ULONGLONG repeatAt_ = 0;
  uint32_t repeatKey_ = 0;
  uint32_t packet_ = 0;
};

}  // namespace space
