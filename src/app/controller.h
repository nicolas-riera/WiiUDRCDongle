#pragma once
// App-level glue, living on the UI thread: owns the dongle, the GamePad UI and
// the settings; follows USB hotplug; turns backend events into UI state.
#include "battery/battery.h"
#include "app/settings.h"
#include "core/dongle.h"
#include "pad/shell.h"
#include "space/app_audio.h"
#include "space/space_host.h"
#include "ui/assets.h"
#include "ui/wiisound.h"
#include "win/audio_loopback.h"
#include "win/screen_capture.h"
#include "win/switch_pro.h"
#include "win/x360_pad.h"
#include "win/touch_inject.h"
#include "win/usbip_client.h"
#include "win/camera_host.h"
#include "win/virtual_mic.h"

#include <windows.h>
#include <cfgmgr32.h>

#include <atomic>
#include <condition_variable>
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
  int batteryPct = -1;   // -1 unknown (and while charging)
  bool charging = false;
  bool batteryFull = false;   // on external power, charge done
  int batteryMinutes = -1;    // estimated autonomy left, -1 = not learned yet
  int chargeMinutes = -1;     // estimated time to full, -1 = not learned yet
  int batteryAlert = 0;       // 0 none, 1 low (red LED), 2 critical (LED blinking)
  std::wstring pairingSymbols;  // while pairing ("♠♥♦♣")
  std::wstring message;         // last error / info
  // Virtual controller (USB/IP)
  bool usbipInstalled = false;
  std::wstring usbipVersion;
  bool vpadPlugged = false;
  std::wstring vpadError;
  // Second écran: the virtual display driver
  bool vddInstalled = false;
  bool vddBusy = false;  // installing / removing
};

// Raw readings for the diagnostics window (cumulative counters: the window
// computes rates between two snapshots).
struct DiagSnapshot {
  uint64_t tickMs = 0;
  bool dongleOpen = false;
  std::wstring firmware, mac, ssid;
  int channel = 0;
  bool has5g = false;
  bool padConnected = false;
  std::wstring padMac, rate;
  int rssi = 0, rateSuccess = -1;
  int batteryLevel = 0, batteryRaw = 0, power = 0;
  uint64_t vSent = 0, vEncoded = 0, vIdrs = 0, vIdrsDropped = 0, idrRequests = 0, vBytes = 0, audioPackets = 0;
  uint64_t usbTx = 0, usbRx = 0, txCount = 0, txSumUs = 0, txMaxUs = 0, txNotAcked = 0;
  int64_t lastEncodeUs = 0;
  uint64_t lastFrameBytes = 0;
  int clockPpm = 0;
};

class Controller {
 public:
  bool animTest = false;  // --anim: move the focus on a timer (stream diagnostics)
  // offline: for --screenshots and previews (no log, no virtual mic / webcam:
  // the running app's must not be touched).
  explicit Controller(bool offline = false);
  void Log(const std::string& s);
  ~Controller();

  void Start(const ui::WiiAssets& assets);  // after the UI is up
  void Shutdown();

  const AppStatus& status() const { return status_; }
  Settings& settings() { return settings_; }
  std::function<void()> onStatusChanged;           // UI thread
  std::function<void(uint32_t combo)> onComboCaptured;

  void SetEnabled(bool on);
  // GamePad emulator (testing without the pad): while on and no real pad is
  // connected, a fake pad stands in; the emulator window shows the frames
  // (LastFrame) and feeds input reports. PC power actions are only simulated.
  void SetEmulator(bool on);
  void SetEmulatedPadOn(bool on);  // the fake pad's POWER (connect/disconnect)
  bool emulator() const { return emu_; }
  bool emulatedPadOn() const { return emuPadOn_; }
  bool emulatedPad() const { return emuPad_; }  // the fake pad is the one connected
  void EmulatorInput(const drc::InputState& s) {  // any thread, ~180 Hz
    if (emuPad_) OnInput(s);
  }
  struct EmuPower {
    int pct = 80;
    bool charging = false, full = false;
  };
  void SetEmulatorPower(const EmuPower& p);
  EmuPower emulatorPower() const { return emuPower_; }
  bool PullEmulatorAudio(int16_t* stereo, size_t frames);  // audio thread
  // Camera / microphone in use (the emulator triggers them for now).
  void SetPrivacy(bool camera, bool mic);
  bool cameraInUse() const { return camInUse_; }
  bool micInUse() const { return micInUse_; }
  int backlight() const { return backlight_; }  // last level sent to the pad (0..5)
  bool displayOff() const { return displayOff_; }  // LCD off (the POWER LED blinks blue)
  bool rumble() const { return rumble_; }
  // Turns the GamePad on remotely (wake frame, repeated until it connects).
  bool CanWakePad() const;
  bool CanWakeRealPad() const;
  void WakePad();
  // Turns the connected GamePad off from the PC (settings window, tray,
  // --pad-off): the picture fades out first.
  bool PadConnected() const { return status_.pad == PadState::Connected; }
  void TurnPadOff();
  // Second espace, for the settings window: the apps open on the pad, and
  // closing one (as if it closed itself: the pad goes on with the others).
  std::vector<space::AppView> SpaceApps() const;
  void CloseSpaceApp(int id);
  void ForceCloseSpaceApp(int id);  // (it asks a question: ended unanswered)
  // Windows is shutting down / restarting / going to sleep, or the app quits:
  // the pad fades to black and turns off (blocking, < 1 s). `wakeAfter`: turn
  // it back on when the app starts again soon (a restart).
  void PadOffForPc(bool wakeAfter);
  void OnSystemSuspend();  // Windows goes to sleep: pad off, back on at resume
  void OnSystemResume();  // back from sleep: the pad comes back on if it was on
  void SetPcLocked(bool locked);  // session locked / unlocked: pad forced asleep
  void SetWakeOnStart(bool on);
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
  void InstallVdd(bool install);  // the virtual display driver: download, then installed as admin (background)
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
  void DongleGone(bool present);
  void OnDongleLost(unsigned gen);
  void OnPadConnected();
  void OnPadDisconnected();
  void OnInput(const drc::InputState& s);  // radio RX thread
  void DrainInputEvents();
  void RefreshPadStatus(bool periodic = true);
  void DoPowerAction(pad::PowerAction a);

 public:
  // Diagnostics window. `rate` asks the firmware for the radio rate (USB request).
  DiagSnapshot Diag(bool rate);
  // Preview window: the last picture sent to the GamePad (I420), if newer than `seq`.
  bool LastFrame(std::vector<uint8_t>& i420, uint64_t& seq);

 private:
  void SetStatusMsg(const std::wstring& m);
  void Changed();
  void PlaySfx(pad::Sfx s);
  std::filesystem::path FirmwareDir() const;
  bool rawTouchPrev_ = false;  // RX thread, diagnostics

  HWND hwnd_ = nullptr;
  HCMNOTIFICATION cmNotify_ = nullptr;
  Settings settings_;
  AppStatus status_;

  std::unique_ptr<core::Dongle> dongle_;
  unsigned dongleGen_ = 0;  // one per opening (a late "dongle lost" of an older one is ignored)
  std::thread worker_;  // open / close (blocking USB work)
  std::atomic<bool> busy_{false};
  std::unique_ptr<core::Dongle> opened_;  // handed over by the worker
  std::mutex openedMutex_;

  std::unique_ptr<pad::Shell> shell_;
  // The virtual controller: both made once, the one of the setting plugged.
  std::unique_ptr<win::SwitchPro> pro_;
  std::unique_ptr<win::X360Pad> x360_;
  std::atomic<int> vpadKind_{0};  // 0 Switch Pro, 1 Xbox 360 (Settings::virtualPad)
  win::VirtualPad* Vpad() const {
    return vpadKind_ ? static_cast<win::VirtualPad*>(x360_.get()) : static_cast<win::VirtualPad*>(pro_.get());
  }
  // Wii U menu sounds: loaded while a GamePad is connected only. The audio
  // threads pull under soundMutex_.
  std::filesystem::path soundsPath_;
  std::vector<std::filesystem::path> homeSoundPaths_;
  std::deque<std::string> diagShell_;  // diagnostics: pad input steps (diag-shell.txt)
  std::unique_ptr<snd::Archive> sounds_;
  std::unique_ptr<snd::Player> player_;
  std::mutex soundMutex_;
  void LoadSounds();
  void UnloadSounds();
  std::thread vpadThread_;
  std::atomic<bool> vpadWanted_{false}, vpadBusy_{false};
  std::atomic<bool> vpadReplug_{false};  // plugged again (Steam joined after it was: it opens it anew)
  int steamJoinsSeen_ = 0;
  void SetVirtualPad(bool on);
  pad::Mode lastMode_ = pad::Mode::Menu;
  bool everConnected_ = false;
  int wakeTries_ = 0;  // wake bursts left
  bool sleepOnConnect_ = false;  // turned on with the PC: straight to sleep
  bool wakeWhenReady_ = false;   // turn the pad on once the dongle is up
  bool startChecked_ = false;    // start-up wake decided (once)
  bool padWasOn_ = false;        // connected before the PC went to sleep
  bool pcLocked_ = false;
  std::atomic<bool> padPlugged_{false};  // charging or full (RX thread: gentle motion is not use then)
  ULONGLONG lastUsePost_ = 0;  // RX thread: last "in use" (held buttons / sticks) activity
  std::atomic<bool> padAsleep_{false};  // shell sleeping (sounds cut)
  // Motion (RX thread): wakes the sleeping pad once it has been still a moment.
  float accRef_[3]{};
  bool accInit_ = false, motionArmed_ = false;
  float wakeScore_ = 0;
  ULONGLONG stillSince_ = 0, lastMotionPost_ = 0;
  void MaybeWakeAtStart();
  bool emu_ = false;
  bool emuDisconnecting_ = false;
  bool emuPadOn_ = false;  // the fake pad's power
  std::atomic<bool> emuPad_{false};
  EmuPower emuPower_;
  std::atomic<int> backlight_{4};
  std::atomic<bool> displayOff_{false};  // LCD off by command (sleep without AOD)
  std::atomic<bool> rumble_{false};
  bool camInUse_ = false, micInUse_ = false;
  bool padCamOn_ = false;  // camera asked of the pad
  // Synthesized chimes (battery alerts have no Wii U sound): mixed into the
  // pad's audio (or the emulator's).
  std::mutex chimeMutex_;
  std::vector<int16_t> chime_;
  size_t chimePos_ = 0;
  void PlayChime(bool critical);
  bool MixChime(int16_t* stereo, size_t frames, bool silentSoFar);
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
  int touchOff_ = 0, touchOn_ = 0;
  ULONGLONG powerSince_ = 0;  // POWER held since (RX thread)
  ULONGLONG wakeAskedAt_ = 0, padConnectedAt_ = 0;  // turn-on retry when it leaves at once
  // After connecting: the pad shows the stream a few seconds later, once its
  // decoder asked for a key frame (then the status bar comes for a moment).
  uint64_t videoBarIdrs_ = 0;
  ULONGLONG videoBarIdrAt_ = 0;
  bool wakeRetried_ = false;
  bool freshInput_ = false;
  float padGain_ = 1.f;  // pad sound fade (audio thread): out into sleep, in on waking    // next input report is the connection's first (inMutex_)
  int powerStage_ = 0;  // reports without contact since the last touch
  float prevTx_ = 0, prevTy_ = 0;
  std::atomic<uint32_t> combo_{0};
  bool comboLatched_ = false;
  bool kbLatched_ = false;  // the keyboard combination held (sent once)
  void TypeKey(UINT vk, bool down, wchar_t ch);  // the on-screen keyboard's keys
  std::atomic<bool> capture_{false};
  uint32_t captureUnion_ = 0;
  std::atomic<int> padMode_{0};  // pad::Mode, read from the RX thread
  std::atomic<uint8_t> batteryLevel_{1}, power_{0}, batteryRaw_{0};
  uint32_t prevStick_ = 0, prevNav_ = 0;
  std::mutex stickMutex_;
  pad::Sticks sticks_;  // latest (stickMutex_), posted to the shell when they change
  std::atomic<bool> stickPosted_{false};
  ULONGLONG repeatAt_ = 0;
  std::unique_ptr<BatteryTracker> battery_;
  struct StreamCounters { uint64_t sent = 0, encoded = 0, idrs = 0, dropped = 0, req = 0, audio = 0; } lastStream_;
  std::map<uint32_t, uint64_t> lastTxHist_;
  uint64_t lastStreamBytes_ = 0, lastRenders_ = 0, lastSoundPackets_ = 0;
  // Display clock for the GamePad UI animation (59.94 Hz while wanted).
  void AnimClock();
  std::thread animThread_;
  std::atomic<bool> animShell_{false}, animStop_{false}, animPosted_{false};
  HANDLE animWake_ = nullptr;
  // Duplication mode.
  void StopDuplicate();
  std::unique_ptr<win::ScreenCapture> screenCap_;
  std::unique_ptr<win::AudioLoopback> pcAudio_;  // PC sound to the pad
  std::unique_ptr<win::VirtualMic> mic_;         // pad microphone to Windows (VB-CABLE)
  std::unique_ptr<win::CameraHost> cam_;         // pad camera as a Windows webcam
  std::atomic<int> padVolume_{-1};               // volume slider (raw), RX thread
  void ApplyPcAudioRoute();
  std::vector<win::MonitorInfo> monitors_;
  std::wstring extendGdi_;   // Second écran's virtual screen while on (its GDI name, DISPLAYn)
  bool dupExtend_ = false;   // the screen duplicated is Second écran's (the PC keeps its sound)
  // Screen picker live thumbnails (captured on their own thread, ~10 per s).
  std::thread thumbThread_;
  HANDLE thumbStop_ = nullptr;
  std::mutex thumbMutex_;
  std::vector<std::vector<uint8_t>> thumbs_;
  uint64_t thumbSeq_ = 0;
  void SetThumbsLive(bool on);
  // Latest captured PC screen (drawn live under popups in duplication).
  std::vector<uint8_t> lastScreen_;
  uint64_t screenSeq_ = 0;
  win::TouchInjector touch_;
  std::atomic<bool> duplicating_{false};  // RX thread: buttons go to the virtual controller
  ULONGLONG lastTouchSent_ = 0;
  std::mutex frameMutex_;
  std::vector<uint8_t> lastFrame_;
  uint64_t frameSeq_ = 0;

  // Second espace: apps started on the pad (space::Host), the Start menu's
  // programs (loaded on a thread of their own), their icons (idem, cached).
  std::unique_ptr<space::Host> space_;
  std::unique_ptr<space::AppAudio> spaceAudio_;  // its programs' sound, to the pad
  std::vector<space::CatalogItem> catalog_;  // UI thread
  std::thread catalogThread_;
  std::mutex catalogMutex_;
  std::vector<space::CatalogItem> catalogLoaded_;
  std::thread iconThread_;
  std::mutex iconMutex_;
  std::condition_variable iconCv_;
  std::deque<std::wstring> iconQueue_;
  std::map<std::wstring, std::vector<uint8_t>> icons_;  // empty: could not be loaded
  bool iconStop_ = false;
  std::atomic<bool> iconPosted_{false};
  std::atomic<bool> spaceActive_{false};  // RX thread: the pad's controls go to the shown app
  void IconLoop();
  void SpaceFrame(int id, std::vector<uint8_t>&& f);
  bool gyroCalSet_ = false;  // the virtual controller has the pad's gyroscope calibration
  bool padInPrev_ = false;   // the pad's input went to what runs at the last packet
  uint32_t heldMask_ = 0;    // buttons held since it went back there (not passed on until released)
  // Second espace: each app's last picture (shown at once when it comes back,
  // before its capture's first frame), and the capture's first frames, black
  // until the window has drawn, left out.
  std::map<int, std::vector<uint8_t>> spaceLastFrame_;
  int spaceFrameFor_ = 0;
  bool spaceSawPicture_ = false;
  uint64_t spaceShowAt_ = 0;
  std::vector<pad::SpaceItem> SpaceList(const std::wstring& folder) const;

  FILE* log_ = nullptr;
  std::mutex logMutex_;
};

}  // namespace app
