#pragma once
// The GamePad's own user interface (home menu, settings, mode screens),
// rendered by the PC into 854x480 frames. Event driven: a frame is drawn only
// when something visible changes; the video streamer re-sends it for free.
// Not thread-safe: call everything from one thread (the app's UI thread).
#include "ui/gfx.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pad {

enum class Mode { Menu, Controller, Duplicate, Extend, Space, Settings };
enum class Sfx { Cursor, Touch, TouchCancel, Decide, DecideApp, Cancel, Error, ToggleOn, ToggleOff, Slider, Popup };

struct Status {
  std::wstring userName;
  std::wstring userPicture;  // image file, may be empty
  std::wstring pcName;
  int signalBars = 0;        // 0..4
  int rssi = 0;              // dBm, 0 = unknown
  int batteryPct = -1;       // -1 unknown
  bool charging = false;
};

class Shell {
 public:
  struct Host {
    std::function<void(std::vector<uint8_t>&& i420)> pushFrame;
    std::function<void(int level)> setBacklight;    // 1..5 (applied now)
    std::function<void(int level)> saveBrightness;  // user changed the setting
    std::function<void(bool on)> saveSounds;
    std::function<void(Sfx)> sound;
    std::function<void(int ms)> wakeIn;             // call Tick() in ~ms
    std::function<void(Mode)> modeChanged;
  };

  explicit Shell(Host host);
  ~Shell();

  // GamePad (re)connected. `fresh`: show the home menu, else resume `resume`.
  void Start(bool fresh, Mode resume);
  void SetStatus(const Status& s);
  void SetBrightness(int level);           // stored setting 1..5
  void SetSounds(bool on) { sounds_ = on; }
  void SetComboText(const std::wstring& s);
  void SetModeAvailable(Mode m, bool available);
  void SetVirtualPadReady(bool ready) { vpad_ = ready; }
  void GoHome();                           // the home combination was pressed

  // Input edges (not every report): buttons newly pressed, buttons held.
  void OnButtons(uint32_t pressed, uint32_t held);
  void OnTouch(bool down, float x, float y);  // x, y in 0..1

  // Combination capture popup (settings window "Modifier").
  void ShowCapture(bool on);
  void SetCaptureHeld(uint32_t held);

  void Tick();  // timers (toast, clock)
  bool SaveSnapshot(const std::wstring& pngPath);  // last rendered frame (debug)
  void DebugSetMode(Mode m) { SetMode(m); Render(); }
  void DebugFocus(int id) { focus_ = id; Render(); }
  void SetDebugLabel(const std::wstring& s) { debugLabel_ = s; Render(); }
  Mode mode() const { return mode_; }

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
  std::vector<Item> Items() const;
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
  std::array<bool, 6> available_{true, true, false, false, false, true};
  int focus_ = 0;
  int pressed_ = -1;  // item under the finger
  bool touchDown_ = false;
  bool capture_ = false;
  bool vpad_ = false;
  bool sounds_ = true;
  bool touchMode_ = false;  // last interaction was touch: hide the cursor
  uint32_t captureHeld_ = 0;
  std::wstring toast_;
  int64_t toastUntil_ = 0;
  int lastMinute_ = -1;

  ui::ComPtr<IWICBitmap> bitmap_;
  ui::ComPtr<ID2D1RenderTarget> rt_;
  ui::ComPtr<ID2D1Bitmap> userPic_;
  std::wstring userPicPath_;
  std::vector<uint8_t> frame_;
};

}  // namespace pad
