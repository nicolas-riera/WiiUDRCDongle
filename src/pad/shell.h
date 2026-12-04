#pragma once
// The GamePad's own user interface (home menu, settings, mode screens),
// rendered by the PC into 854x480 frames. Event driven: a frame is drawn only
// when something visible changes; the video streamer re-sends it for free.
// Not thread-safe: call everything from one thread (the app's UI thread).
#include "pad/keyboard_layout.h"
#include "ui/float_bg.h"
#include "ui/gfx.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace pad {

enum class Mode { Menu, Controller, Duplicate, Extend, Space, Settings };
enum class PowerAction { PadOff, PcShutdown, PcRestart, PcSleep, PcHibernate, PcRestartNoWake };
enum class Sfx { Cursor, Touch, TouchCancel, Decide, DecideApp, Cancel, Error, ToggleOn, ToggleOff, Slider, Popup,
                 HomeOpen, HomeClose,  // the home menu opening over a running mode, closing back to it
                 Quit,                 // a mode quit (as closing a Wii U system app)
                 BatteryLow, BatteryCritical,
                 FolderOpen, FolderClose,  // Second espace: its app list, a folder of it
                 PageScroll,               // Second espace: another page of apps
                 Waiting, WaitingEnd,      // the waiting ring's ticking (looped until WaitingEnd)
                 // The on-screen keyboard (the Wii U's software keyboard sounds).
                 KbOpen, KbClose, KbKey, KbDelete, KbEnter, KbShiftOn, KbShiftOff, KbCursor, KbChange };

struct Status {
  std::wstring userName;
  std::wstring userPicture;  // image file, may be empty
  std::wstring pcName;
  int signalBars = 0;        // 0..4
  int rssi = 0;              // dBm, 0 = unknown
  int batteryPct = -1;       // -1 unknown (and while charging)
  bool charging = false;
  bool batteryFull = false;  // on external power, charge done
  int batteryMinutes = -1;   // autonomy left, -1 = not learned yet
  int chargeMinutes = -1;    // time to full, -1 = not learned yet
  int batteryAlert = 0;      // 0 none, 1 low (red LED), 2 critical (LED blinking)
};

// Duplication mode: a screen of the PC to choose from.
struct ScreenChoice {
  std::wstring name;
  int width = 0, height = 0;
  std::vector<uint8_t> thumb;  // BGRA kThumbW x kThumbH
  static constexpr int kThumbW = 192, kThumbH = 108;
};

// Second espace: a tile of the app list (a program of the Start menu, or one
// of its folders), and an app running on the pad.
struct SpaceItem {
  std::wstring name;
  std::wstring icon;     // file whose shell icon it shows
  int index = -1;        // the program (host's catalog index); -1: a folder
  std::vector<std::wstring> minis;  // folder: icons of its first programs
};
struct SpaceRun {
  int id = 0;
  std::wstring name;
  std::wstring icon;
  bool window = false;   // has a window to show
  bool bigPicture = false;
  long minimized = 0;    // times it minimized itself
  std::vector<std::wstring> more;  // programs it started with a window (their files: icons)
  bool splash = false;   // only a start-up splash so far (still loading)
  int fromBigPicture = 0;  // a game started from Big Picture (that app's id)
  // Its windows, each shown as an app of its own (a dialog, an emulator's
  // game window), oldest first; shownWin: the one it shows.
  struct Win {
    uint64_t id = 0;
    std::wstring title;
  };
  std::vector<Win> windows;
  uint64_t shownWin = 0;
};

struct BatteryPoint {
  int64_t t;  // unix seconds
  int pct;    // -1 while charging
  int state;  // 0 unknown, 1 battery, 2 charging, 3 full
};
struct BatteryInfo {
  std::vector<BatteryPoint> points;  // last 24 h
  double learnedHours = 0;
  int fullMinutes = -1;    // autonomy of a full charge
  int chargeMinutes = -1;  // full charge duration
  int healthPct = -1;      // capacity left against a new battery (estimated)
  double share[5] = {};    // share of the usual drain: base, screen, vibration, camera, speaker
  int fastSessions = 0;    // last 7 days: sessions draining far faster than their load explains
};

// The sticks as the pad sends them: the values games get (-1..1, up = +;
// lx, ly, rx, ry), the raw readings (0..4095, same order) and the clicks.
struct Sticks {
  float v[4] = {};
  uint16_t raw[4] = {};
  bool click[2] = {};
};
// A stick calibrated by hand (settings, joystick test): its rest point, how
// far it goes each way (raw units: x left, x right, y down, y up) and, for
// 16 directions from the right going counter-clockwise, how far a full push
// along the edge reaches against those (1: as far as straight ahead).
struct StickCal {
  int stick = 0;  // 0 left, 1 right
  double center[2] = {};
  double travel[4] = {};
  float gate[16] = {};
};

class Shell {
 public:
  // True while a joystick test is shown: the sticks do not move the cursor.
  std::atomic<bool> stickTestShown{false};
  // True while the duplicated PC screen is what the pad shows (no popup over
  // it): captured frames may go to the pad only then (read by other threads).
  std::atomic<bool> screenShown{false};
  // True while an item activated by lifting the finger runs (UI thread): its
  // sounds are the Wii U's touch variants ("_OFF": without the select click,
  // which the touch already played).
  bool touchActivation = false;
  // True while a popup (power menu, confirmation...) is up: the pad's
  // buttons and sticks then go to it, not to the virtual controller.
  std::atomic<bool> popupShown{false};
  // True while the pad sleeps (screen off or always-on display): any input
  // wakes it, so the controller forwards input events in every mode.
  std::atomic<bool> sleeping{false};
  // Camera / microphone in use: the green dots in the top right corner
  // (bit 0 camera, bit 1 mic). Drawn by the controller on duplicated frames.
  std::atomic<int> privacyDots{0};
  // True while the virtual controller gets the pad's buttons (the running
  // mode is on screen, no popup, awake); else it sees everything released.
  std::atomic<bool> padInput{false};
  struct Host {
    std::function<void(std::vector<uint8_t>&& i420)> pushFrame;
    std::function<void(int level)> setBacklight;    // 1..5 (applied now)
    std::function<void(bool on)> setDisplay;        // LCD off/on (firmware screen off, sleep without AOD)
    std::function<void(int level)> saveBrightness;  // user changed the setting
    std::function<void(bool on)> saveSounds;
    std::function<void(Sfx)> sound;
    std::function<void(int ms)> wakeIn;             // call Tick() in ~ms
    std::function<void(Mode)> modeChanged;     // screen shown
    // What runs (Menu = nothing): keeps running under the home menu, until
    // quit or replaced (controller mode, duplication).
    std::function<void(Mode)> runningChanged;
    std::function<BatteryInfo()> batteryInfo;
    std::function<void()> resetBattery;
    std::function<void(PowerAction)> powerAction;
    std::function<void(bool on)> saveSensorBar;
    std::function<void(int kind)> saveVirtualPad;  // 0 Switch Pro, 1 Xbox 360
    std::function<void(Mode m)> saveStartMode;
    std::function<void(int minutes)> saveAutoSleep, saveAutoOff;  // 0 = never
    std::function<void(bool on)> saveAod;
    std::function<void(bool asleep)> sleepChanged;  // sound cut while asleep
    // Continuous animation wanted (particle background): call Tick() at the
    // display rate while on.
    std::function<void(bool on)> setAnimating;
    // Duplication mode.
    std::function<std::vector<ScreenChoice>()> listScreens;
    std::function<void(int index)> startDuplicate;  // the screen frames replace the UI
    // Second écran: its virtual screen turned on, its index in the screens
    // (listScreens' order, refreshed); -1 and why if it cannot be.
    std::function<int(std::wstring* why)> extendScreen;
    std::function<void(bool down, float x, float y)> touchScreen;
    std::function<void()> repeatScreen;  // re-send the last screen frame (a popup closed)
    // Latest duplicated frame if newer than seq (drawn live under popups).
    std::function<bool(std::vector<uint8_t>& i420, uint64_t& seq)> lastScreen;
    // Screen picker: live thumbnails (setThumbsLive starts/stops their capture;
    // liveThumbs returns the latest set if newer than seq).
    std::function<void(bool on)> setThumbsLive;
    std::function<bool(std::vector<std::vector<uint8_t>>& bgra, uint64_t& seq)> liveThumbs;
    // Second espace. Its app's frames come through lastScreen / repeatScreen,
    // the finger through touchScreen, as the duplicated screen's.
    std::function<std::vector<SpaceItem>(const std::wstring& folder)> spaceItems;  // "" = top level
    // 64x64: 1 there, 0 loading (asked again later), -1 none.
    std::function<int(const std::wstring& file, std::vector<uint8_t>& bgra)> spaceIcon;
    std::function<std::vector<SpaceRun>()> spaceRunning;
    std::function<int(int index)> spaceLaunch;  // run id, 0 if it could not start (the host says why)
    std::function<int()> spaceBigPicture;
    std::function<void(int id)> spaceShow;      // the app shown (its frames, its input); 0: none
    std::function<void(int id)> spaceClose;
    // One of an app's windows to show; its windows' pictures (192 x 108 BGRA).
    std::function<void(int id, uint64_t win)> spaceChooseWindow;
    std::function<std::map<uint64_t, std::vector<uint8_t>>(int id)> spaceWindowThumbs;
    std::function<void()> spaceCloseAll;
    // The on-screen keyboard's keys, for what the pad shows (the duplicated
    // screen: the PC; an app of the Second espace: that app). `ch`: the
    // character typed (0: a key without one: Backspace, arrows).
    std::function<void(UINT vk, bool down, wchar_t ch)> typeKey;
    // A stick calibrated by hand (joystick test): used from now on.
    std::function<void(const StickCal&)> stickCalibrated;
    std::function<bool(int stick)> stickHasManual;  // calibrated by hand (it can be reset)
    std::function<void(int stick)> stickReset;      // back to the automatic calibration
  };

  explicit Shell(Host host);
  ~Shell();

  // GamePad (re)connected. `fresh`: show the home menu, else resume `resume`.
  // `sleep`: go to sleep right away (the pad was turned on with the PC).
  void Start(bool fresh, Mode resume, bool sleep = false);
  // The pad shows the stream again after (re)connecting: in a mode without
  // the status bar, it comes for a moment (the battery, the time).
  void VideoShowing();
  void Disconnected();  // releases what only a connected pad needs (background)
  void SetBackgroundPack(const std::filesystem::path& men2Pack) { bgPack_ = men2Pack; }
  // The HOME Menu's LoadingIcon layout (the Wii U waiting ring's textures).
  void SetWaitRing(const std::filesystem::path& layout) { waitRingPath_ = layout; }
  void SetAod(bool on) { aod_ = on; }
  // Sleep after `min` minutes idle in the home menu with no mode open; on
  // battery, turn the pad off after `min` minutes without input (menu, mode or
  // asleep). 0 = never.
  void SetAutoSleep(int min) { autoSleepMin_ = min; }
  void SetAutoOff(int min) { autoOffMin_ = min; }
  void Sleep();            // short POWER press, power menu, 3 min without input
  void ToggleSleep();
  void UserActivity();     // significant motion: wakes, resets the sleep timer
  void NoteInUse(const char* why = "input");  // gentle motion / held input: not idle (no wake)
  // Since when nothing kept it awake, and what last did (diagnostics: auto sleep).
  int64_t IdleMs() const { return (int64_t)GetTickCount64() - lastActivity_; }
  const char* lastActivityWhy() const { return activityWhy_; }
  bool asleep() const { return asleep_; }
  // PC locked: the pad is forced asleep and nothing on it wakes it; unlocking
  // wakes it only if the lock put it to sleep. The AOD shows a padlock.
  void SetPcLocked(bool locked);
  // Camera / microphone in use (by a Windows app): a popup grows from the
  // hardware (camera top centre, mic bottom slightly left), stays 2 s, then
  // shrinks into a green dot in the top right corner while in use.
  void SetPrivacy(bool camera, bool mic);
  void SetStatus(const Status& s);
  void SetBrightness(int level);           // stored setting 1..5
  void SetSounds(bool on) { sounds_ = on; }
  void SetSensorBar(bool on) { sensorBar_ = on; }
  void SetVirtualPadKind(int kind) { vpadKind_ = kind; }
  void SetStartMode(Mode m) { startMode_ = m; }  // screen shown on a fresh connection
  void SetComboText(const std::wstring& s);
  void SetModeAvailable(Mode m, bool available);
  void SetVirtualPadReady(bool ready) { vpad_ = ready; }
  void GoHome();                           // the home combination was pressed
  // The keyboard combination: the on-screen keyboard opens over the
  // duplicated screen / an app (closes if open). The pad's buttons are its
  // own while it is open.
  void ToggleKeyboard();
  bool keyboardOpen() const { return kb_.open; }
  void ShowPowerMenu();                    // POWER held 1 s
  void Notify(const std::wstring& s);      // short message at the bottom
  // The picture fades to black (before the pad is turned off). Renders
  // synchronously, for `ms`: used right before the PC shuts down.
  void FadeToBlack(int ms);

  // Input edges (not every report): buttons newly pressed, buttons held.
  void OnButtons(uint32_t pressed, uint32_t held);
  void OnTouch(bool down, float x, float y);  // x, y in 0..1
  // The sticks moved: the right one pans the zoomed battery graph in
  // proportion to its tilt; the joystick test shows them (and calibrates).
  void OnSticks(const Sticks& s);

  // Combination capture popup (settings window "Modifier").
  void ShowCapture(bool on);
  void SetCaptureHeld(uint32_t held);

  void Tick();  // timers (toast, clock)
  bool SaveSnapshot(const std::wstring& pngPath);  // last rendered frame (debug)
  void DebugSetMode(Mode m) { SetMode(m); Render(); }
  void DebugDuplicate(int index) {
    UserActivity();  // (asleep, the pad shows the clock and no screen frame is sent)
    SetMode(Mode::Duplicate);
    if (picking_ && index >= 0 && index < (int)screens_.size()) StartDuplicate(index);
    Render();
  }
  void DebugFocus(int id) {
    focus_ = id;
    if (mode_ == Mode::Settings) EnsureVisible(id);
    Render();
  }
  void SetDebugLabel(const std::wstring& s) { debugLabel_ = s; Render(); }
  // Second espace: the apps changed (started, got a window, closed); icons loaded.
  void SpaceChanged();
  // Closing, the app asks a question first (save? end the session?): it
  // comes back on the pad for an answer (a notice if the pad is elsewhere).
  void SpaceAsk(int id);
  void SpaceIconsReady() { Render(); }
  void SetSpaceSteamIcon(const std::wstring& file) { spaceSteamIcon_ = file; }
  void DebugSpace(const std::wstring& folder, int page) {
    UserActivity();
    SetMode(Mode::Space);
    if (!folder.empty()) SpaceOpenFolder(folder);
    SpaceSetPage(page);
    Render();
  }
  // Diagnostics: starts the app named so (its tile, opened as a finger would).
  bool DebugLaunch(const std::wstring& name);
  Mode mode() const { return mode_; }
  bool animating() const { return animating_; }
  bool duplicating() const { return dupStreaming_; }
  Mode running() const { return running_; }
  uint64_t renders = 0;  // diagnostics
  uint64_t renderUs = 0, bgUs = 0, convertUs = 0;  // diagnostics: time spent (cumulative)

 private:
  struct Item {
    D2D1_RECT_F r;
    int id;
  };
  void Render();
  void Draw(ui::Canvas& c);
  void DrawScene(ui::Canvas& c);
  std::wstring debugLabel_;
  void DrawStatusBar(ui::Canvas& c);
  void DrawMenu(ui::Canvas& c);
  void DrawSettings(ui::Canvas& c);
  void DrawController(ui::Canvas& c);
  void DrawPlaceholder(ui::Canvas& c);
  void DrawCapture(ui::Canvas& c);
  void DrawBatteryGraph(ui::Canvas& c);
  void DrawConfirm(ui::Canvas& c);
  void DrawPowerMenu(ui::Canvas& c);
  void ApplyBacklight();
  bool WakeScreen();  // true if the screen was off (the input is consumed)
  void DrawFocus(ui::Canvas& c, const Item& it, float radius);
  void ScheduleWake();
  std::vector<Item> Items() const;      // what input can reach (popup first)
  std::vector<Item> BaseItems() const;  // the screen under any popup
  std::vector<Item> MenuItems() const;  // the home menu's
  void Activate(int id);
  void Back();
  void SetMode(Mode m);
  void Toast(const std::wstring& s);
  void MoveFocus(int dx, int dy);

  Host host_;
  Mode mode_ = Mode::Menu;
  Status status_;
  int brightness_ = 4;
  std::wstring combo_;
  std::array<bool, 6> available_{true, true, true, true, true, true};
  // Second espace: the app list (a page of tiles, a folder open), the apps on
  // the pad, the one shown.
  std::vector<SpaceItem> spaceItems_;
  std::wstring spaceFolder_;       // open folder ("" = top level)
  int spacePage_ = 0, spacePageFrom_ = 0;
  int spacePageTicks_ = 0;  // scroll ticks played for the page sliding
  int64_t spacePageAt_ = 0;        // page slide
  int spaceFolderFocus_ = 0;       // (focus to come back to when the folder closes)
  int spaceFolderPage_ = 0;
  int64_t spaceFolderAt_ = 0;      // folder opening / closing
  std::vector<SpaceRun> spaceRuns_;
  int spaceApp_ = 0;               // the current app (shown unless the list is open)
  bool spacePicking_ = true;       // the app list is shown
  int spaceWaiting_ = 0;           // started from the list, its window not there yet
  int64_t spaceWaitAt_ = 0;
  int64_t spaceLostAt_ = 0;        // the shown app without a window since (between two of its windows)
  D2D1_RECT_F spaceWaitFrom_{};
  std::wstring spaceWaitIcon_;     // (the app starting: its icon file; Big Picture: empty)
  bool spaceWaitBP_ = false;
  bool spaceWaitReturn_ = false;  // waiting for an open app's next window (Back: the list, it keeps running)
  D2D1_RECT_F spaceWaitIconFrom_{};  // its icon on the tile (the launch screen grows it from there)
  bool spaceWaitSound_ = false;    // the waiting tick playing
  int64_t spaceRevealAt_ = 0;      // the launch screen / a closed app's picture fading into an app
  int64_t spaceReadyAt_ = 0;       // the app being started has a window: its capture runs, the launch
                                   // screen stays until its first picture (SpaceRevealIfReady)
  void SpaceRevealIfReady();
  void SpaceSwitchTo(int id);
  // The window picker of an app with several windows (shell_windows.cpp).
  void OpenWindowPicker(int app);
  void DrawWindowPicker(ui::Canvas& c);
  std::vector<Item> WindowPickerItems() const;
  const SpaceRun* WinPickRun() const;
  int SpaceShownWindows() const;  // the shown app's windows (HOME's "Fenêtres" from 2)
  std::vector<int> spaceRecent_;   // apps shown, most recent first
  std::vector<int> spaceGamesSeen_;  // games from Big Picture already brought to the pad
  bool SpaceOverApp() const;       // the list drawn over an open app (live, blurred)
  void DrawSpaceLaunch(ui::Canvas& c);
  bool SpaceRevealing() const;
  float spaceDragX_ = 0, spaceDragDx_ = 0;
  bool spaceDragging_ = false;
  // Let go without turning the page: the grid springs back from there.
  float spaceSnapFrom_ = 0;
  int64_t spaceSnapAt_ = 0;
  float SpaceDragShown() const;  // the finger's drag as drawn (it resists past the first / last page)
  // The running apps' chips (bottom row): each glides to its place (another
  // closed, one more came), a closed one shrinks away; many, the strip
  // scrolls (a swipe, the focus kept in view).
  struct ChipAnim {
    D2D1_RECT_F from{}, to{};
    int64_t at = 0;
  };
  struct ChipGone {
    SpaceRun run;
    D2D1_RECT_F r{};
    int64_t at = 0;
  };
  std::map<int, ChipAnim> chipAnim_;  // by app id
  std::vector<ChipGone> chipsGone_;
  float chipScroll_ = 0, chipScrollTo_ = 0;
  int64_t chipScrollT_ = 0;
  bool chipDragging_ = false;
  float chipDragX_ = 0, chipDragScroll0_ = 0;
  bool chipsMoving_ = false;  // (keeps the frames coming)
  D2D1_RECT_F ChipNow(int id, D2D1_RECT_F target);  // unscrolled
  void DrawChip(ui::Canvas& c, const SpaceRun& r, D2D1_RECT_F rect, bool pressed, bool close);
  void DrawSpaceChips(ui::Canvas& c);
  bool spaceQuitOk_ = false;       // leaving confirmed (closing its apps)
  std::map<std::wstring, ui::ComPtr<ID2D1Bitmap>> spaceIcons_;
  ID2D1Bitmap* SpaceIcon(const std::wstring& file);
  void SpaceLoad();                // the list for spaceFolder_
  void SpaceOpenFolder(const std::wstring& name);
  void SpaceSetPage(int page);
  int SpacePages() const;
  bool SpaceShowing() const { return mode_ == Mode::Space && spaceApp_ && !spacePicking_; }
  // A screen without the status bar: the controller mode, the duplicated
  // screen, a Second espace app.
  bool Barless() const {
    return mode_ == Mode::Controller || ScreenStreaming() || SpaceShowing();
  }
  void SpaceShowApp(int id, D2D1_RECT_F from, bool reveal = false);
  void SpaceConfirmQuit(std::function<void()> then);
  std::wstring SpaceNames() const;
  std::vector<Item> SpaceItems() const;
  void SpaceMove(int dx, int dy);
  void SpaceActivate(int id);
  void SpaceCloseFolder();
  std::wstring spaceWaitName_;
  std::wstring spaceSteamIcon_;    // (Big Picture's icon before it runs)
  std::vector<std::pair<int, std::wstring>> spaceRunsShownNames_;
  std::vector<std::pair<int, long>> spaceRunsMinimized_;
  void DrawSpace(ui::Canvas& c);
  void DrawSpaceGrid(ui::Canvas& c, int page, float dx, bool interactive);
  // Duplication: screen picker, then the PC screen replaces the UI.
  std::vector<ScreenChoice> screens_;
  std::vector<ui::ComPtr<ID2D1Bitmap>> screenThumbs_;
  bool dupStreaming_ = false;   // a screen is duplicated (runs, even under the menu)
  int extendIndex_ = -1;  // Second écran: the screen to start, once its tile is activated
  // The duplicated screen (or Second écran's) is what the pad shows.
  bool ScreenStreaming() const {
    return (mode_ == Mode::Duplicate && dupStreaming_ && !picking_) ||
           (mode_ == Mode::Extend && dupStreaming_ && running_ == Mode::Extend);
  }
  static bool IsDup(Mode m) { return m == Mode::Duplicate || m == Mode::Extend; }
  void StartExtend(int index);
  bool picking_ = false;        // the screen picker is shown
  std::wstring dupName_;        // duplicated screen
  Mode running_ = Mode::Menu;   // what runs (Menu = nothing)
  void SetRunning(Mode r);
  void ChangeScreen();
  // `blur` 0..1: light Gaussian blur (behind the home menu / screen picker).
  void DrawLiveScreen(ui::Canvas& c, bool clear = true, float blur = 0);
  ui::ComPtr<ID2D1Effect> liveBlurFx_;
  bool FetchLiveScreen();
  // A screen's title on the bare background: dark over the menu's light
  // background, light over a dark live screen (a mode running behind),
  // cross-fading when that changes.
  void DrawTitle(ui::Canvas& c, const std::wstring& text, D2D1_RECT_F r, float size, D2D1_COLOR_F dark);
  // Changing the duplicated screen (picker closing, fade through black).
  int dupIndex_ = -1;
  std::wstring dupNameRaw_;
  int64_t switchAt_ = 0, switchInAt_ = 0;
  bool switchSame_ = false, switchFrame_ = false;
  ui::ComPtr<ID2D1Bitmap> switchSnap_;
  void DrawScreenSwitch(ui::Canvas& c);
  // Home menu layout glide (a running mode takes the top, the others below).
  std::map<int, D2D1_RECT_F> tileFrom_, tileNow_;
  int64_t layoutAt_ = 0;
  int layoutKey_ = -1;
  bool menuWasDrawn_ = false, menuPrev_ = false;  // the previous frame showed the home menu
  // A mode starting / resuming: its screen grows out of the button pressed,
  // over the menu as it was.
  ui::ComPtr<ID2D1Bitmap> zoomBg_;
  D2D1_RECT_F zoomFrom_{};
  int64_t zoomAt_ = 0;
  void StartZoom(D2D1_RECT_F from);
  bool PushZoom();  // maps the full screen into the growing rectangle
  void PopZoom();
  // The home menu coming over a running mode: fades and settles in.
  int64_t menuInAt_ = 0;
  // Resuming the duplicated screen: the home menu fades away over it.
  int64_t menuOutAt_ = 0;
  int transMs_ = 0;  // length of the current cross-fade (0 = the default)
  bool transForward_ = false;  // the cross-fade moves forward (old grows away, new grows in)
  float TransProgress() const;
  D2D1_RECT_F TileRect(int id, D2D1_RECT_F target);
  bool coveredScreen_ = false;  // a popup was drawn over the duplicated screen
  ui::ComPtr<ID2D1Bitmap> screenUnder_;  // that screen, under the popup
  uint64_t screenUnderSeq_ = 0;
  float liveTitleLum_ = 1;     // mean luminance (0..1) of the live screen where titles go
  bool liveBehind_ = false;    // this frame: the live screen is behind the menus
  float titleLight_ = 0;       // 0 dark titles .. 1 light ones (fading)
  int64_t titleT_ = 0;
  bool titleFading_ = false;
  uint64_t thumbSeq_ = 0;
  bool Popup() const { return capture_ || powerMenu_ || confirm_ || graph_ || stickTest_ || winPick_ || KbVisible(); }
  // Joystick test (shell_sticks.cpp): the stick drawn in its gate (at rest,
  // moving, pushed to the edge), and a guided calibration: let go, push
  // each way, turn along the edge.
  int stickTest_ = 0;  // 0: closed, 1: left stick, 2: right stick
  bool stickManual_ = false;  // that stick was calibrated by hand
  bool calWasReset_ = false;  // (the "done" message: a reset)
  Sticks sticks_;
  struct StickTrail {
    float x, y;
    int64_t t;
  };
  std::vector<StickTrail> stickTrail_;
  float stickReach_[64] = {};  // furthest reached in each direction since opened (the gate traced)
  enum class CalStep { Off, Center, Up, Right, Down, Left, Circle, Done };
  struct StickCalRun {
    CalStep step = CalStep::Off;
    int64_t stepAt = 0;
    // Centre: still since, its readings' range and sum.
    int64_t stillSince = 0;
    int minR[2] = {}, maxR[2] = {};
    double sum[2] = {};
    int n = 0;
    double center[2] = {};
    double travel[4] = {};  // left, right, down, up
    double push = 0;        // this direction: furthest so far
    int64_t farSince = 0;   // pushed past the threshold since
    // Circle: angle turned, directions reached, furthest each way.
    double lastAngle = 0, turned = 0;
    bool angleValid = false;
    float sector[16] = {};
  } cal_;
  void OpenStickTest(int stick);
  void StickCalStart();
  void StickCalStep();  // each new reading while calibrating
  void StickCalNext(CalStep s);
  void DrawStickTest(ui::Canvas& c);
  // On-screen keyboard (shell_keyboard.cpp, shell_keyboard_draw.cpp): over
  // the live screen, at the bottom (or the top), sliding in and out.
  struct Keyboard {
    bool open = false;
    bool top = false;          // at the top of the screen (else the bottom)
    int shift = 0;             // 0 off, 1 the next character, 2 locked (Caps)
    int64_t shiftAt = 0;       // (a second tap within 400 ms locks it)
    bool altGr = false;
    int row = 1, col = 0;      // focused key (buttons)
    int downRow = -1, downCol = -1;  // key under the finger
    bool fingerOnApp = false;  // this contact started outside the keyboard: the app's
    int64_t openAt = 0, closeAt = 0, moveAt = 0;
    KbLayout layout;            // (read when it opens: the PC's layout then)
  } kb_;
  bool KbVisible() const;
  float KbTop() const;  // the panel's top edge now (sliding)
  D2D1_RECT_F KbKeyRect(int row, int col) const;
  bool KbButtons(uint32_t pressed);
  bool KbTouch(bool down, float px, float py);
  void KbPress(int row, int col);
  void KbMoveFocus(int dx, int dy);
  void KbSend(UINT vk, wchar_t ch);
  std::wstring KbLabel(int row, int col) const;
  void DrawKeyboard(ui::Canvas& c);
  // The duplicated screen / an app has the pad's buttons and touch: whatever
  // animates over it (a battery alert, the status bar, a toast) never takes
  // them (A on a low battery alert opened the menu).
  bool ScreenHasInput() const {
    return (ScreenStreaming() || SpaceShowing()) && !Popup() && !asleep_;
  }
  bool ShowingScreen() const {
    return (ScreenStreaming() || SpaceShowing()) && !Popup() && !asleep_ &&
           !fadeAt_ && !OverlayAnimating();
  }
  void StartDuplicate(int index);
  void DrawScreenPicker(ui::Canvas& c);
  int focus_ = 0;
  int pressed_ = -1;  // item under the finger
  bool touchDown_ = false;
  bool touchIgnored_ = false;   // current contact is a bounce of the previous one
  int64_t touchUpAt_ = 0;       // last finger release (ms)
  bool capture_ = false;
  bool vpad_ = false;
  bool sounds_ = true;
  bool touchMode_ = false;  // last interaction was touch: hide the cursor
  uint32_t captureHeld_ = 0;
  std::wstring toast_;
  int64_t toastUntil_ = 0;
  int lastMinute_ = -1;
  // Battery in the status bar: touch toggles time left / percentage.
  D2D1_RECT_F batteryHit_{};
  int64_t showPctUntil_ = 0;
  int animPhase_ = -1;  // charging animation step
  // Overlays.
  bool graph_ = false;
  int winPick_ = 0;  // the app whose window picker is open
  // Another window of the shown app coming (picked, or opened / closed by
  // it): the picture before it (zoomBg_) is held until the new one has
  // drawn, then the new one grows out of its card (picked) or fades in.
  int64_t winHoldAt_ = 0, winHoldSwitchedAt_ = 0;
  int winHoldApp_ = 0;
  uint64_t winHoldWin_ = 0, winHoldSeq_ = 0;
  bool winHoldZoom_ = false;
  D2D1_RECT_F winHoldFrom_{};
  std::map<int, uint64_t> spaceShownWins_;  // each app's window shown, as last told
  void HoldForWindow(int app, uint64_t win, const D2D1_RECT_F* from);
  void StepWindowHold();
  std::map<uint64_t, ui::ComPtr<ID2D1Bitmap>> winThumbs_;
  int64_t winThumbAt_ = 0;
  BatteryInfo graphInfo_;
  // Battery graph view: the visible window is [now - back - span, now - back]
  // (seconds). `level` indexes GraphSpans(); span / back ease towards their
  // targets; drag, fling and stick move `back` directly.
  int graphLevel_ = 0;
  float graphSpan_ = 0, graphSpanTgt_ = 0;
  float graphBack_ = 0, graphBackTgt_ = 0, graphVel_ = 0;
  float graphStick_ = 0;
  bool graphDrag_ = false;
  float graphDragX_ = 0, graphDragBack0_ = 0, graphLastX_ = 0;
  int64_t graphLastT_ = 0;
  int graphZoomFocus_ = 0;  // last focused zoom button (to come back to it)
  float GraphTotal() const;                  // seconds of history shown when fully zoomed out
  std::vector<float> GraphSpans() const;     // zoom levels, widest first
  void ResetGraphView();
  void GraphZoom(int dir);
  void GraphPan(float seconds);              // D-pad step (eased)
  void StepGraph(float dt);
  struct Confirm {
    std::wstring title, text, yes;
    std::function<void()> action;
    std::wstring alt;  // optional middle choice
    std::function<void()> altAction;
    bool actionSounds = false;  // "yes" plays its own sound (no click before it)
  };
  std::unique_ptr<Confirm> confirm_;
  int overlayFocus_ = 0;  // focus to restore when an overlay closes
  bool powerMenu_ = false;
  int powerReturnFocus_ = 0;
  // Sleep: black (backlight off) or the always-on display (clock, date,
  // battery); any input wakes. On battery the pad turns off after 5 min.
  bool connected_ = false;  // nothing is rendered while the pad is away
  struct Indicator {
    bool on = false;
    int64_t at = 0;        // when it turned on / off
    int64_t shownMs = -1;  // turned off: how long its popup had been up (-1: not up)
  };
  Indicator cam_, mic_;
  int64_t battAlertAt_ = 0;
  int64_t dotOffAt_ = 0;  // the corner dot fades out from here (camera and mic both off)
  int64_t dotOnAt_ = 0;   // the corner dot fades in from here (turned on asleep: no popup)
  // Status bar: slides down when it appears, up when it goes.
  float barOffset_ = -41;   // 0 shown, -41 hidden
  bool barWanted_ = false;  // drawn by the current frame's scene
  bool barShown_ = false;   // slide target
  float barFrom_ = -41;     // offset when the slide started
  int64_t barChangeAt_ = 0;
  static constexpr int kBarSlideMs = 280;
  static constexpr int kWakeBarMs = 3000;  // the status bar after waking or reconnecting, in a mode without it
  void DrawStatusBarAt(ui::Canvas& c);
  void DrawStatusBarContent(ui::Canvas& c);
  int battAlert_ = 0;  // shown alert level (1 low, 2 critical)
  void DrawIndicators(ui::Canvas& c);
  void DrawBatteryAlert(ui::Canvas& c);
  bool OverlayAnimating() const;  // indicator popup or battery alert on screen
  bool asleep_ = false;
  bool aod_ = true;
  int backlightNow_ = 4;          // level last set while awake
  int aodFrom_ = 4, aodLevel_ = 0;  // backlight stepping down into the AOD (0 = not sent)
  bool displayOff_ = false;    // LCD turned off by command (sleep without AOD)
  bool pcLocked_ = false;
  int autoSleepMin_ = 3, autoOffMin_ = 30;
  bool wakeOnUnlock_ = false;  // the lock put the pad to sleep: unlocking wakes it
  int64_t lockChangeAt_ = 0;   // padlock fade in / out on the AOD
  int64_t wakeBarUntil_ = 0;   // woken in a mode without the bar: shown until then
  void EndSleep();
  int64_t sleepAt_ = 0, lastActivity_ = 0, aodDrawn_ = 0;
  const char* activityWhy_ = "start";
  ui::ComPtr<ID2D1Bitmap> sleepSnap_;  // what was shown, blurred away into the AOD
  ui::ComPtr<ID2D1Effect> blurFx_;
  void DrawAod(ui::Canvas& c);
  bool Plugged() const { return status_.charging || status_.batteryFull; }
  bool AutoSleepScreen() const;
  // The pad's picture (WIC bitmap + render target) only exists while a pad is
  // connected; everything drawn with it is freed with it.
  bool EnsureTarget();
  void ReleaseTarget();
  void Snapshot(ui::ComPtr<ID2D1Bitmap>& into);  // copy of the last rendered frame
  // Floating icons background (Wii U Menu), loaded only while shown.
  std::filesystem::path bgPack_;
  // The Wii U waiting ring: 60 frames of one turn (one per 1/60 s), drawn
  // from its textures once a render target is there.
  std::filesystem::path waitRingPath_;
  bool waitRingTried_ = false;
  std::vector<uint8_t> waitTrack_, waitArc_;  // (decoded textures: 100 x 100 quarter, 200 x 200)
  std::vector<ui::ComPtr<ID2D1Bitmap>> waitFrames_;
  void DrawWaitRing(ui::Canvas& c, D2D1_POINT_2F center, float diameter, float opacity = 1.f);
  void SetSpaceWaiting(int run);  // (0: none) with the ticking sound
  void SpaceWaitWindow(const SpaceRun& r);  // an open app without a window: the launch screen until it has one
  bool SnapshotLive(ui::ComPtr<ID2D1Bitmap>& into);  // the picture last sent to the pad
  std::unique_ptr<ui::FloatBackground> bg_;
  ui::ComPtr<ID2D1Bitmap> bgBitmap_;
  std::vector<uint8_t> bgPixels_;
  int64_t bgReadyAt_ = 0, clock0_ = 0;
  double bgTime_ = 0;       // animation time, advanced only while shown
  int64_t bgLast_ = 0;
  bool bgDrawn_ = false;    // drawn by the current frame (else unloaded)
  void DrawBackground(ui::Canvas& c);
  void ReleaseBackground();
  // Transitions: the previous frame fades out over the new one.
  ui::ComPtr<ID2D1Bitmap> snap_;
  bool transPending_ = false;
  int64_t transAt_ = 0;
  void BeginTransition() { transPending_ = true, transMs_ = 0, transForward_ = false; }
  // Popups scale and fade in.
  int64_t popupAt_ = 0;
  int64_t powerAt_ = 0;  // the power menu's own opening (a confirmation opens over it)
  int64_t sleepPendingAt_ = 0;  // sleep once the popups have faded away
  float popOutDim_ = 0;  // closing over another popup: its own dim fades too
  ui::ComPtr<ID2D1Bitmap> bgFrom_;  // the floating icons fade in over this (the quit duplicated screen)
  void PopupOpened();
  void PushPopupAnim(D2D1_RECT_F card, float* dimAlpha, bool slide = false, int64_t at = -1);
  // Closing popups fade (and slide) out: drawn once into a layer.
  ui::ComPtr<ID2D1Bitmap> popOut_;
  int64_t popOutAt_ = 0;
  bool popOutSlide_ = false;
  bool layerOnly_ = false;  // drawing that layer: no dim, no status bar
  // `topOnly`: only the confirmation / graph closes (the power menu stays).
  void BeginPopupClose(bool topOnly = false);
  void Dim(ui::Canvas& c, float alpha);
  void PopPopupAnim();
  int64_t toastAt_ = 0;
  std::map<int, int64_t> toggleAt_;  // when each switch last flipped (slide animation)
  int64_t fadeAt_ = 0;  // fading to black (pad about to turn off)
  int fadeMs_ = 500;
  // Selection cursor (glides between items, pulses).
  D2D1_RECT_F curRect_{}, curTarget_{};
  float curRadius_ = 0, curTargetRadius_ = 0;
  bool curHas_ = false, curSeen_ = false;
  float animDt_ = 0;  // seconds since the previous animation step
  int64_t animStepLast_ = 0;
  void DrawCursor(ui::Canvas& c);
  bool sensorBar_ = false;
  int vpadKind_ = 0;  // the PC's controller for the pad: 0 Switch Pro, 1 Xbox 360
  Mode startMode_ = Mode::Menu;
  // Settings list scrolling (D-pad keeps the focus visible, the finger drags).
  float scroll_ = 0, scrollTarget_ = 0, scrollVel_ = 0;  // px, px/s (momentum)
  float dragX_ = 0, dragY_ = 0, dragScroll0_ = 0, lastDragY_ = 0;
  int64_t lastDragT_ = 0;
  bool dragging_ = false, barDrag_ = false;
  void StepScroll(float dt);
  void DrawScrollbar(ui::Canvas& c);
  std::vector<Item> SettingsItems() const;  // unclipped, scrolled
  void EnsureVisible(int id);
  // Particle background (as in the Wii U system settings).
  struct Particle {
    float x, y, r, speed, alpha;
    int tint;
  };
  std::vector<Particle> particles_;
  int64_t animLast_ = 0;
  bool animating_ = false;
  ui::ComPtr<ID2D1Bitmap> dot_[2];
  void StepParticles();
  void StepAnim();
  void DrawParticles(ui::Canvas& c);
  void UpdateAnimating();

  ui::ComPtr<IWICBitmap> bitmap_;
  ui::ComPtr<ID2D1RenderTarget> rt_;
  ui::ComPtr<ID2D1Bitmap> userPic_;
  std::wstring userPicPath_;
  std::vector<uint8_t> frame_;
};

}  // namespace pad
