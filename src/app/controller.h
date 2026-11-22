#pragma once
// App-level glue, living on the UI thread: owns the dongle, the GamePad UI and
// the settings; follows USB hotplug; turns backend events into UI state.
#include "app/settings.h"
#include "core/dongle.h"
#include "pad/shell.h"
#include "ui/assets.h"
#include "ui/wiisound.h"
#include "win/switch_pro.h"
#include "win/usbip_client.h"

#include <windows.h>
#include <cfgmgr32.h>

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace app {

enum class DongleState { Disabled, Absent, NoDriver, Starting, Ready, Error };
enum class PadState { Off, NotPaired, Waiting, Pairing, Connected };

struct AppStatus {
  DongleState dongle = DongleState::Absent;
  PadState pad = PadState::Off;
  std::wstring padMac;
  int rssi = 0;          // dBm, 0 = unknown
  int signalPct = 0;
  int batteryPct = -1;   // -1 unknown
  bool charging = false;
  std::wstring pairingSymbols;  // while pairing ("♠♥♦♣")
  std::wstring message;         // last error / info
  // Virtual controller (USB/IP)
  bool usbipInstalled = false;
  std::wstring usbipVersion;
  bool vpadPlugged = false;
  std::wstring vpadError;
};

class Controller {
 public:
  bool animTest = false;  // --anim: move the focus on a timer (stream diagnostics)
  Controller();
  ~Controller();

  void Start(const ui::WiiAssets& assets);  // after the UI is up
  void Shutdown();

  const AppStatus& status() const { return status_; }
  Settings& settings() { return settings_; }
  std::function<void()> onStatusChanged;           // UI thread
  std::function<void(uint32_t combo)> onComboCaptured;

  void SetEnabled(bool on);
  void StartPairing();
  void CancelPairing();
  void BeginComboCapture();  // shows the popup on the GamePad
  void CancelComboCapture();
  void ResetCombo();
  bool capturing() const { return capture_; }
  void SetSounds(bool on);

  // Driver management (UAC prompt). Returns false if declined/failed.
  bool InstallDriver();
  bool UninstallDriver();
  void InstallUsbIp();  // download + install usbip-win2 (background)
  void RefreshUsbIp();

 private:
  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l);
  static DWORD CALLBACK OnCmNotify(HCMNOTIFICATION, PVOID ctx, CM_NOTIFY_ACTION, PCM_NOTIFY_EVENT_DATA, DWORD);
  void Handle(UINT m, WPARAM w, LPARAM l);
  void Post(UINT m, WPARAM w = 0, LPARAM l = 0) { PostMessageW(hwnd_, m, w, l); }

  void TryOpen();
  void OnOpened(bool ok);
  void CloseDongle(DongleState next);
  void CheckDevicePresence();
  void OnPadConnected();
  void OnPadDisconnected();
  void OnInput(const drc::InputState& s);  // radio RX thread
  void DrainInputEvents();
  void RefreshPadStatus(bool periodic = true);
  void SetStatusMsg(const std::wstring& m);
  void Changed();
  void PlaySfx(pad::Sfx s);
  std::filesystem::path FirmwareDir() const;
  void Log(const std::string& s);

  HWND hwnd_ = nullptr;
  HCMNOTIFICATION cmNotify_ = nullptr;
  Settings settings_;
  AppStatus status_;

  std::unique_ptr<core::Dongle> dongle_;
  std::thread worker_;  // open / close (blocking USB work)
  std::atomic<bool> busy_{false};
  std::unique_ptr<core::Dongle> opened_;  // handed over by the worker
  std::mutex openedMutex_;

  std::unique_ptr<pad::Shell> shell_;
  std::unique_ptr<win::SwitchPro> vpad_;
  snd::Archive sounds_;
  std::unique_ptr<snd::Player> player_;
  std::thread vpadThread_;
  std::atomic<bool> vpadWanted_{false};
  void SetVirtualPad(bool on);
  pad::Mode lastMode_ = pad::Mode::Menu;
  bool everConnected_ = false;
  ULONGLONG disconnectedAt_ = 0;

  // Input fast path (RX thread) -> UI thread.
  struct InputEvent {
    uint32_t pressed, held;
    bool touch;
    float x, y;
    bool touchChanged;
  };
  std::mutex inMutex_;
  std::deque<InputEvent> inEvents_;
  bool inPosted_ = false;
  uint32_t prevHeld_ = 0;
  bool prevTouch_ = false;
  float prevTx_ = 0, prevTy_ = 0;
  std::atomic<uint32_t> combo_{0};
  bool comboLatched_ = false;
  std::atomic<bool> capture_{false};
  uint32_t captureUnion_ = 0;
  std::atomic<int> padMode_{0};  // pad::Mode, read from the RX thread
  std::atomic<uint8_t> batteryLevel_{1}, power_{0}, batteryRaw_{0};
  uint32_t prevStick_ = 0, prevNav_ = 0;
  ULONGLONG repeatAt_ = 0;
  int lastBatteryPct_ = -1;
  struct StreamCounters { uint64_t sent = 0, encoded = 0, idrs = 0, dropped = 0, req = 0, audio = 0; } lastStream_;
  std::map<uint32_t, uint64_t> lastTxHist_;

  FILE* log_ = nullptr;
  std::mutex logMutex_;
};

}  // namespace app
