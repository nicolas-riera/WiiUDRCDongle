#pragma once
// The GamePad's own user interface (home menu, settings, mode screens),
// rendered by the PC into 854x480 frames. Event driven: a frame is drawn only
// when something visible changes; the video streamer re-sends it for free.
// Not thread-safe: call everything from one thread (the app's UI thread).
#include "ui/gfx.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pad {

enum class Mode { Menu, Controller, Duplicate, Extend, Space, Settings };
enum class PowerAction { PadOff, PcShutdown, PcRestart, PcSleep, PcHibernate };
enum class Sfx { Cursor, Touch, TouchCancel, Decide, DecideApp, Cancel, Error, ToggleOn, ToggleOff, Slider, Popup };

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
};

// Duplication mode: a screen of the PC to choose from.
struct ScreenChoice {
  std::wstring name;
  int width = 0, height = 0;
  std::vector<uint8_t> thumb;  // BGRA kThumbW x kThumbH
  static constexpr int kThumbW = 192, kThumbH = 108;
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
};

class Shell {
 public:
  // True while the duplicated PC screen is what the pad shows (no popup over
  // it): captured frames may go to the pad only then (read by other threads).
  std::atomic<bool> screenShown{false};
  // True while a popup (power menu, confirmation...) is up: the pad's
  // buttons and sticks then go to it, not to the virtual controller.
  std::atomic<bool> popupShown{false};
  struct Host {
    std::function<void(std::vector<uint8_t>&& i420)> pushFrame;
    std::function<void(int level)> setBacklight;    // 1..5 (applied now)
    std::function<void(int level)> saveBrightness;  // user changed the setting
    std::function<void(bool on)> saveSounds;
    std::function<void(Sfx)> sound;
    std::function<void(int ms)> wakeIn;             // call Tick() in ~ms
    std::function<void(Mode)> modeChanged;
    std::function<BatteryInfo()> batteryInfo;
    std::function<void()> resetBattery;
    std::function<void(PowerAction)> powerAction;
    std::function<void(bool on)> saveSensorBar;
    std::function<void(Mode m)> saveStartMode;
    // Continuous animation wanted (particle background): call Tick() at the
    // display rate while on.
    std::function<void(bool on)> setAnimating;
    // Duplication mode.
    std::function<std::vector<ScreenChoice>()> listScreens;
    std::function<void(int index)> startDuplicate;  // the screen frames replace the UI
    std::function<void(bool down, float x, float y)> touchScreen;
    std::function<void()> repeatScreen;  // re-send the last screen frame (a popup closed)
    // Latest duplicated frame if newer than seq (drawn live under popups).
    std::function<bool(std::vector<uint8_t>& i420, uint64_t& seq)> lastScreen;
    // Screen picker: live thumbnails (setThumbsLive starts/stops their capture;
    // liveThumbs returns the latest set if newer than seq).
    std::function<void(bool on)> setThumbsLive;
    std::function<bool(std::vector<std::vector<uint8_t>>& bgra, uint64_t& seq)> liveThumbs;
  };

  explicit Shell(Host host);
  ~Shell();

  // GamePad (re)connected. `fresh`: show the home menu, else resume `resume`.
  void Start(bool fresh, Mode resume);
  void SetStatus(const Status& s);
  void SetBrightness(int level);           // stored setting 1..5
  void SetSounds(bool on) { sounds_ = on; }
  void SetSensorBar(bool on) { sensorBar_ = on; }
  void SetStartMode(Mode m) { startMode_ = m; }  // screen shown on a fresh connection
  void SetComboText(const std::wstring& s);
  void SetModeAvailable(Mode m, bool available);
  void SetVirtualPadReady(bool ready) { vpad_ = ready; }
  void GoHome();                           // the home combination was pressed
  void ShowPowerMenu();                    // POWER held 1 s
  void Notify(const std::wstring& s);      // short message at the bottom

  // Input edges (not every report): buttons newly pressed, buttons held.
  void OnButtons(uint32_t pressed, uint32_t held);
  void OnTouch(bool down, float x, float y);  // x, y in 0..1

  // Combination capture popup (settings window "Modifier").
  void ShowCapture(bool on);
  void SetCaptureHeld(uint32_t held);

  void Tick();  // timers (toast, clock)
  bool SaveSnapshot(const std::wstring& pngPath);  // last rendered frame (debug)
  void DebugSetMode(Mode m) { SetMode(m); Render(); }
  void DebugFocus(int id) {
    focus_ = id;
    if (mode_ == Mode::Settings) EnsureVisible(id);
    Render();
  }
  void SetDebugLabel(const std::wstring& s) { debugLabel_ = s; Render(); }
  Mode mode() const { return mode_; }
  bool animating() const { return animating_; }
  bool duplicating() const { return mode_ == Mode::Duplicate && dupStreaming_; }
  uint64_t renders = 0;  // diagnostics

 private:
  struct Item {
    D2D1_RECT_F r;
    int id;
  };
  void Render();
  void Draw(ui::Canvas& c);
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
  std::array<bool, 6> available_{true, true, true, false, false, true};
  // Duplication: screen picker, then the PC screen replaces the UI.
  std::vector<ScreenChoice> screens_;
  std::vector<ui::ComPtr<ID2D1Bitmap>> screenThumbs_;
  bool dupStreaming_ = false;
  bool coveredScreen_ = false;  // a popup was drawn over the duplicated screen
  ui::ComPtr<ID2D1Bitmap> screenUnder_;  // that screen, under the popup
  uint64_t screenUnderSeq_ = 0;
  uint64_t thumbSeq_ = 0;
  bool Popup() const { return capture_ || powerMenu_ || confirm_ || graph_; }
  bool ShowingScreen() const { return mode_ == Mode::Duplicate && dupStreaming_ && !Popup() && !screenOff_; }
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
  BatteryInfo graphInfo_;
  struct Confirm {
    std::wstring title, text, yes;
    std::function<void()> action;
  };
  std::unique_ptr<Confirm> confirm_;
  int overlayFocus_ = 0;  // focus to restore when an overlay closes
  bool powerMenu_ = false;
  int powerReturnFocus_ = 0;
  bool screenOff_ = false;  // "turn off screen": black, backlight off, any input wakes
  bool sensorBar_ = false;
  Mode startMode_ = Mode::Menu;
  // Settings list scrolling (D-pad keeps the focus visible, the finger drags).
  float scroll_ = 0;
  float dragX_ = 0, dragY_ = 0, dragScroll0_ = 0;
  bool dragging_ = false;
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
  void DrawParticles(ui::Canvas& c);
  void UpdateAnimating();

  ui::ComPtr<IWICBitmap> bitmap_;
  ui::ComPtr<ID2D1RenderTarget> rt_;
  ui::ComPtr<ID2D1Bitmap> userPic_;
  std::wstring userPicPath_;
  std::vector<uint8_t> frame_;
};

}  // namespace pad
