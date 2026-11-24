#include "app/controller.h"

#include "aic/aic_usb.h"
#include "drc/input.h"
#include "net/crypto.h"
#include "usb/devenum.h"
#include "usb/driver_setup.h"
#include "video/convert.h"
#include "video/h264_encoder.h"

#include <lmcons.h>
#include <lm.h>
#define SECURITY_WIN32
#include <security.h>
#include <sddl.h>
#include <usbiodef.h>
#include <powrprof.h>
#pragma comment(lib, "PowrProf.lib")

#include <chrono>
#include <format>

namespace app {

namespace {
constexpr UINT kMsgOpened = WM_APP + 1;      // w: ok
constexpr UINT kMsgPadUp = WM_APP + 2;
constexpr UINT kMsgPadDown = WM_APP + 3;
constexpr UINT kMsgPairing = WM_APP + 4;     // w: ok
constexpr UINT kMsgInput = WM_APP + 5;
constexpr UINT kMsgDevChange = WM_APP + 6;
constexpr UINT kMsgClosed = WM_APP + 7;      // w: next DongleState
constexpr UINT kMsgCaptured = WM_APP + 8;    // w: combo
constexpr UINT kMsgVpad = WM_APP + 9;        // virtual controller state changed
constexpr UINT kMsgUsbIp = WM_APP + 10;      // usbip-win2 install finished / progress
constexpr UINT kMsgBattery = WM_APP + 11;    // charger plugged/unplugged or level changed
constexpr UINT kMsgAnimFrame = WM_APP + 12;  // display clock tick (GamePad UI animation)
constexpr UINT kMsgVolume = WM_APP + 13;     // GamePad volume slider moved
constexpr UINT kMsgStick = WM_APP + 15;      // left stick moved (battery graph scrolling)
constexpr UINT kMsgPrivacy = WM_APP + 14;    // an app started / stopped using the pad's camera or mic
constexpr UINT kMsgSpace = WM_APP + 16;       // Second espace: its apps changed
constexpr UINT kMsgSpaceIcons = WM_APP + 17;  // Second espace: icons loaded
constexpr UINT kMsgSpaceCatalog = WM_APP + 18;  // Second espace: the Start menu's programs listed
constexpr int kPadVolumeMuted = 4;           // slider at (or near) its minimum
constexpr UINT_PTR kTimerShell = 1, kTimerStatus = 2, kTimerHotplug = 3, kTimerAnim = 4, kTimerWake = 5,
                   kTimerDiagShell = 7, kTimerPrivacy = 8;
constexpr ULONGLONG kFreshAfterMs = 5 * 60 * 1000;
constexpr uint32_t kHomeRequest = 0x80000000u;
constexpr uint32_t kPowerMenuRequest = 0x40000000u;  // POWER held 1 s
constexpr uint32_t kPowerOffRequest = 0x20000000u;   // POWER held 3 s
constexpr uint32_t kPowerShortRequest = 0x10000000u; // POWER clicked: sleep / wake
constexpr uint32_t kActivityRequest = 0x08000000u;   // significant motion
constexpr uint32_t kInUseRequest = 0x04000000u;      // any motion / held input: not idle (no wake)

std::wstring Widen(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

std::wstring ComputerName() {
  wchar_t b[MAX_COMPUTERNAME_LENGTH + 1];
  DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
  return GetComputerNameW(b, &n) ? b : L"PC";
}

// Full name of the Windows account (e.g. the Microsoft account name), falling
// back to the login name.
std::wstring UserName() {
  wchar_t login[UNLEN + 1];
  DWORD n = UNLEN + 1;
  if (!GetUserNameW(login, &n)) return L"";
  USER_INFO_10* ui = nullptr;
  std::wstring full;
  if (NetUserGetInfo(nullptr, login, 10, (LPBYTE*)&ui) == NERR_Success && ui) {
    if (ui->usri10_full_name && *ui->usri10_full_name) full = ui->usri10_full_name;
    NetApiBufferFree(ui);
  }
  if (full.empty()) {
    wchar_t disp[256];
    ULONG dn = 256;
    if (GetUserNameExW(NameDisplay, disp, &dn) && *disp) full = disp;
  }
  return full.empty() ? login : full;
}

// Windows account picture (largest available), from the per-user registry
// entry Windows keeps for the lock screen / Start menu.
std::wstring UserPicture() {
  HANDLE tok;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return {};
  BYTE buf[256];
  DWORD n = 0;
  std::wstring sid;
  if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n)) {
    LPWSTR s = nullptr;
    if (ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &s)) {
      sid = s;
      LocalFree(s);
    }
  }
  CloseHandle(tok);
  if (sid.empty()) return {};
  std::wstring key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users\\" + sid;
  for (const wchar_t* v : {L"Image192", L"Image240", L"Image448", L"Image96", L"Image208"}) {
    wchar_t path[MAX_PATH];
    DWORD sz = sizeof(path);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), v, RRF_RT_REG_SZ, nullptr, path, &sz) == ERROR_SUCCESS &&
        GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
      return path;
  }
  return {};
}

}  // namespace

Controller::Controller(bool offline) {
  settings_.Load();
  combo_ = settings_.combo();
  std::error_code ec;
  std::filesystem::create_directories(Settings::Dir(), ec);
  // The previous run's log is kept as app-prev.log (a session that ended
  // with a PC restart can still be looked at). An offline Controller
  // (--screenshots, while the app may be running) touches neither the log
  // nor the cable / webcam: one truncated the running app's log, and its
  // virtual mic would have put the cable back as it was on exit.
  if (!offline) {
    MoveFileExW((Settings::Dir() / L"app.log").c_str(), (Settings::Dir() / L"app-prev.log").c_str(),
                MOVEFILE_REPLACE_EXISTING);
    log_ = _wfopen((Settings::Dir() / L"app.log").c_str(), L"wb");
  }
  battery_ = std::make_unique<BatteryTracker>(Settings::Dir());
  if (!offline) {
    mic_ = std::make_unique<win::VirtualMic>(Settings::Dir() / L"cable-restore.txt", [this](const std::string& s) { Log(s); });
    mic_->onUsage = [this](bool) { PostMessageW(hwnd_, kMsgPrivacy, 0, 0); };
    cam_ = std::make_unique<win::CameraHost>([this](const std::string& s) { Log(s); });
    cam_->onUsage = [this](bool) { PostMessageW(hwnd_, kMsgPrivacy, 0, 0); };
  }
  animWake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  WNDCLASSW wc{};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"WiiUDRCDongle.Controller";
  RegisterClassW(&wc);
  hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
}

Controller::~Controller() {
  Shutdown();
  if (hwnd_) DestroyWindow(hwnd_);
  if (log_) fclose(log_);
}

void Controller::Log(const std::string& s) {
  std::lock_guard l(logMutex_);
  if (!log_) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  fprintf(log_, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, s.c_str());
  fflush(log_);
}

std::filesystem::path Controller::FirmwareDir() const {
  wchar_t p[MAX_PATH];
  GetModuleFileNameW(nullptr, p, MAX_PATH);
  return std::filesystem::path(p).parent_path() / L"firmware" / L"aic8800d80";
}

void Controller::Start(const ui::WiiAssets& assets) {
  pad::Shell::Host h;
  h.pushFrame = [this](std::vector<uint8_t>&& f) {
    {
      std::lock_guard l(frameMutex_);  // for the PC preview window
      lastFrame_ = f;
      ++frameSeq_;
    }
    if (dongle_) dongle_->video().PushFrame(std::move(f));
  };
  h.setBacklight = [this](int level) {
    Log(std::format("GamePad : rétroéclairage {}", level));
    backlight_ = level;
    if (dongle_ && dongle_->session().active()) dongle_->session().SetBrightness(level);
  };
  h.setDisplay = [this](bool on) {
    Log(on ? "GamePad: display on" : "GamePad: display off");
    displayOff_ = !on;
    if (dongle_ && dongle_->session().active()) {
      dongle_->session().SetDisplay(on, [this, on](bool ok, const auto& r) {
        Log(std::format("GamePad: display {} -> {} ({} bytes)", on ? "on" : "off", ok ? "ok" : "failed", r.size()));
      });
      // Back on, a key frame right away (the pad may refuse frames for a
      // while then: the streamer moves its send phase until it takes them).
      if (on) dongle_->video().RequestIdr();
    }
  };
  h.saveBrightness = [this](int level) {
    settings_.brightness = level;
    settings_.Save();
  };
  h.sound = [this](pad::Sfx s) { PlaySfx(s); };
  h.saveSounds = [this](bool on) {
    settings_.sounds = on;
    settings_.Save();
  };
  h.batteryInfo = [this] {
    pad::BatteryInfo bi;
    int64_t since = (int64_t)time(nullptr) - 24 * 3600;
    for (auto& p : battery_->History(since))
      bi.points.push_back({p.t, p.pct, p.state == PowerState::Battery ? 1 : p.state == PowerState::Charging ? 2 : p.state == PowerState::Full ? 3 : 0});
    auto st = battery_->Stats();
    bi.learnedHours = st.learnedHours;
    bi.fullMinutes = st.fullMinutes;
    bi.chargeMinutes = st.chargeMinutes;
    return bi;
  };
  h.resetBattery = [this] {
    battery_->Reset();
    Log("batterie : apprentissage réinitialisé");
    if (status_.pad == PadState::Connected) RefreshPadStatus(false);
  };
  h.powerAction = [this](pad::PowerAction a) { DoPowerAction(a); };
  h.setAnimating = [this](bool on) {
    animShell_ = on;
    if (on) SetEvent(animWake_);
  };
  h.saveSensorBar = [this](bool on) {
    settings_.sensorBar = on;
    settings_.Save();
    if (dongle_ && dongle_->session().active()) dongle_->session().SetSensorBar(on);
  };
  h.saveStartMode = [this](pad::Mode m) {
    settings_.startMode = (int)m;
    settings_.Save();
  };
  h.saveAod = [this](bool on) {
    settings_.aod = on;
    settings_.Save();
  };
  h.saveAutoSleep = [this](int min) {
    settings_.autoSleepMin = min;
    settings_.Save();
  };
  h.saveAutoOff = [this](int min) {
    settings_.autoOffMin = min;
    settings_.Save();
  };
  h.sleepChanged = [this](bool asleep) {
    padAsleep_ = asleep;
    motionArmed_ = false;
    stillSince_ = 0;
    Log(asleep ? "GamePad: asleep" : "GamePad: awake");
    // (The pad's sound fades out in the audio source; menu sounds still
    // ringing fade with it.) Duplicating, the PC plays its own sound again
    // while the pad sleeps.
    ApplyPcAudioRoute();
  };
  h.wakeIn = [this](int ms) { SetTimer(hwnd_, kTimerShell, std::max(ms, 10), nullptr); };
  h.modeChanged = [this](pad::Mode m) {
    padMode_ = (int)m;
    if (m != pad::Mode::Settings) lastMode_ = m;
  };
  h.runningChanged = [this](pad::Mode r) {
    // What runs keeps running under the home menu, until quit or replaced.
    // The duplication mode is the controller mode plus the screen: its
    // controller is plugged once a screen is chosen (startDuplicate).
    Log(std::format("running mode: {}", (int)r));
    if (r != pad::Mode::Duplicate) StopDuplicate();
    // (Second espace: while Big Picture runs, Steam gets the pad as a real
    // controller)
    SetVirtualPad(r == pad::Mode::Controller || (r == pad::Mode::Duplicate && duplicating_) ||
                  (r == pad::Mode::Space && space_ && space_->BigPictureOpen()));
    spaceActive_ = r == pad::Mode::Space;  // (its apps keep running otherwise: closed only when quit)
  };
  h.listScreens = [this] {
    monitors_ = win::ListMonitors();
    std::vector<pad::ScreenChoice> v;
    for (auto& m : monitors_) {
      pad::ScreenChoice c;
      c.name = m.name;
      c.width = m.rect.right - m.rect.left;
      c.height = m.rect.bottom - m.rect.top;
      win::MonitorThumbnail(m, pad::ScreenChoice::kThumbW, pad::ScreenChoice::kThumbH, c.thumb);
      v.push_back(std::move(c));
    }
    return v;
  };
  h.startDuplicate = [this](int i) {
    if (i < 0 || i >= (int)monitors_.size()) return;
    if (!screenCap_) screenCap_ = std::make_unique<win::ScreenCapture>([this](const std::string& s) { Log(s); });
    Log("duplication : " + usb::Narrow(monitors_[i].name));
    duplicating_ = true;
    // The previous screen's frames go (a screen change fades from black into
    // the new screen's first frame, never back to the old one).
    screenCap_->Stop();
    {
      std::lock_guard l(frameMutex_);
      lastScreen_.clear();
    }
    SetVirtualPad(true);
    if (!emuPad_) {  // (the emulator plays on the PC: no PC sound rerouting)
      pcAudio_->Start();
      ApplyPcAudioRoute();
    }
    screenCap_->Start(monitors_[i], [this](std::vector<uint8_t>&& f) {
      // Not under a popup (power menu...): the shell's frames and the
      // captured ones alternated on the pad (flicker). The shell draws this
      // screen under the popup itself, from lastScreen_ (lastFrame_ holds what
      // the pad shows, the popup included: drawing that under the popup made
      // it darker every step, down to black).
      const bool shown = shell_->screenShown;
      if (int dots = shell_->privacyDots; dots && shown && f.size() == video::kI420Size) {
        // Camera / mic dots on the duplicated screen (green, top right).
        auto dot = [&](int cx) {
          const int cy = 7, r = 4;
          uint8_t* y = f.data();
          uint8_t* u = y + video::kWidth * video::kHeight;
          uint8_t* v = u + (video::kWidth / 2) * (video::kHeight / 2);
          for (int yy = cy - r; yy <= cy + r; ++yy)
            for (int xx = cx - r; xx <= cx + r; ++xx)
              if ((xx - cx) * (xx - cx) + (yy - cy) * (yy - cy) <= r * r && xx >= 0 && xx < video::kWidth) {
                y[yy * video::kWidth + xx] = 160;
                u[(yy / 2) * (video::kWidth / 2) + xx / 2] = 70;
                v[(yy / 2) * (video::kWidth / 2) + xx / 2] = 60;
              }
        };
        dot(video::kWidth - 7);  // one dot for camera and microphone
      }
      {
        std::lock_guard l(frameMutex_);
        lastScreen_ = f;
        ++screenSeq_;
        if (shown) {  // PC preview window
          lastFrame_ = f;
          ++frameSeq_;
        }
      }
      if (dongle_ && shown) dongle_->video().PushFrame(std::move(f));
    });
  };
  h.touchScreen = [this](bool down, float x, float y) {
    if (spaceActive_ && space_) {  // Second espace: the finger is the app's mouse
      space_->Touch(down, x, y);
      return;
    }
    POINT pt{};
    bool in = screenCap_ && screenCap_->MapToScreen(x, y, &pt);
    if (down && !touch_.active()) Log(std::format("touch: pad ({:.3f}, {:.3f}) -> screen ({}, {}){}", x, y, pt.x, pt.y, in ? "" : " (outside)"));
    // Exactly where the finger is: no slop, no snapping onto the previous tap
    // (Windows applies its own tap / double tap tolerances).
    if (in) touch_.Touch(down, pt);
    else if (!down) touch_.Touch(false, pt);
  };
  h.lastScreen = [this](std::vector<uint8_t>& i420, uint64_t& seq) {
    std::lock_guard l(frameMutex_);
    if (screenSeq_ == seq || lastScreen_.empty()) return false;
    i420 = lastScreen_;
    seq = screenSeq_;
    return true;
  };
  h.setThumbsLive = [this](bool on) { SetThumbsLive(on); };
  h.liveThumbs = [this](std::vector<std::vector<uint8_t>>& bgra, uint64_t& seq) {
    std::lock_guard l(thumbMutex_);
    if (thumbSeq_ == seq || thumbs_.empty()) return false;
    bgra = thumbs_;
    seq = thumbSeq_;
    return true;
  };
  h.repeatScreen = [this] {
    if (spaceActive_ && space_) space_->Repeat();
    else if (screenCap_) screenCap_->Repeat();
  };
  // Second espace.
  h.spaceItems = [this](const std::wstring& folder) { return SpaceList(folder); };
  h.spaceIcon = [this](const std::wstring& file, std::vector<uint8_t>& bgra) {
    std::lock_guard l(iconMutex_);
    auto it = icons_.find(file);
    if (it != icons_.end()) {
      if (it->second.empty()) return -1;
      bgra = it->second;
      return 1;
    }
    if (std::find(iconQueue_.begin(), iconQueue_.end(), file) == iconQueue_.end()) {
      iconQueue_.push_back(file);
      iconCv_.notify_one();
    }
    return 0;
  };
  h.spaceRunning = [this] {
    std::vector<pad::SpaceRun> v;
    if (!space_) return v;
    for (auto& a : space_->Apps()) v.push_back({a.id, a.name, a.icon, a.window, a.bigPicture, a.minimized, a.more, a.splash, a.fromBigPicture});
    return v;
  };
  h.spaceLaunch = [this](int index) {
    if (!space_ || index < 0 || index >= (int)catalog_.size()) return 0;
    std::wstring err;
    int id = space_->Launch(catalog_[index], &err);
    Log(std::format("space: launch {} -> {}", usb::Narrow(catalog_[index].name), id));
    if (!id) {
      PlaySfx(pad::Sfx::Error);
      shell_->Notify(err.empty() ? L"Impossible de lancer l'appli" : err);
    }
    return id;
  };
  h.spaceBigPicture = [this] {
    if (!space_) return 0;
    std::wstring err;
    int id = space_->LaunchBigPicture(&err);
    if (!id) {
      PlaySfx(pad::Sfx::Error);
      shell_->Notify(err.empty() ? L"Impossible d'ouvrir Big Picture" : err);
    }
    return id;
  };
  h.spaceShow = [this](int id) {
    if (!space_) return;
    if (id && space_->shown() != id) {
      std::lock_guard l(frameMutex_);
      if (spaceFrameFor_ && !lastScreen_.empty()) spaceLastFrame_[spaceFrameFor_] = lastScreen_;
      // The previous app's picture never shows for this one: its own last
      // picture if it had one, else nothing until its first frame.
      auto it = spaceLastFrame_.find(id);
      if (it != spaceLastFrame_.end()) {
        lastScreen_ = it->second;
        ++screenSeq_;
      } else {
        lastScreen_.clear();
      }
      spaceFrameFor_ = id;
      spaceSawPicture_ = false;
      spaceShowAt_ = GetTickCount64();
    }
    space_->Show(id, id ? [this, id](std::vector<uint8_t>&& f) { SpaceFrame(id, std::move(f)); } : space::Host::OnFrame{});
  };
  h.spaceClose = [this](int id) {
    {
      std::lock_guard l(frameMutex_);
      spaceLastFrame_.erase(id);
    }
    if (space_) space_->Close(id);
  };
  h.spaceCloseAll = [this] {
    Log("space: closing all its apps");
    if (space_) space_->CloseAll(false);
  };
  shell_ = std::make_unique<pad::Shell>(std::move(h));
  space_ = std::make_unique<space::Host>([this](const std::string& s) { Log(s); });
  spaceAudio_ = std::make_unique<space::AppAudio>([this](const std::string& s) { Log(s); });
  space_->onChanged = [this] { Post(kMsgSpace); };
  catalogThread_ = std::thread([this] {
    SetThreadDescription(GetCurrentThread(), L"space-catalog");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto list = space::LoadStartMenu();
    CoUninitialize();
    {
      std::lock_guard l(catalogMutex_);
      catalogLoaded_ = std::move(list);
    }
    Post(kMsgSpaceCatalog);
  });
  iconThread_ = std::thread(&Controller::IconLoop, this);
  {
    wchar_t steam[MAX_PATH] = {};
    DWORD n = sizeof steam;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe", RRF_RT_REG_SZ, nullptr, steam, &n) ==
        ERROR_SUCCESS) {
      std::wstring p = steam;
      for (auto& ch : p)
        if (ch == L'/') ch = L'\\';
      shell_->SetSpaceSteamIcon(p);
    }
  }
  animThread_ = std::thread(&Controller::AnimClock, this);
  // Created once: the GamePad audio thread reads it.
  pcAudio_ = std::make_unique<win::AudioLoopback>([this](const std::string& s) { Log(s); });
  win::AudioLoopback::RestoreLeftMuted([this](const std::string& s) { Log(s); });
  vpad_ = std::make_unique<win::SwitchPro>();
  vpad_->onRumble = [this](bool on) {
    rumble_ = on;
    if (dongle_ && dongle_->session().active()) dongle_->session().SetVibration(on);
  };
  RefreshUsbIp();
  soundsPath_ = assets.menuSounds;  // (loaded when a pad connects)
  homeSoundPaths_ = assets.homeSounds;
  shell_->SetBrightness(settings_.brightness);
  shell_->SetSounds(settings_.sounds);
  shell_->SetSensorBar(settings_.sensorBar);
  shell_->SetStartMode((pad::Mode)settings_.startMode);
  shell_->SetAod(settings_.aod);
  shell_->SetAutoSleep(settings_.autoSleepMin);
  shell_->SetAutoOff(settings_.autoOffMin);
  shell_->SetBackgroundPack(assets.menuPack);
  shell_->SetWaitRing(assets.waitRing);
  shell_->SetComboText(drc::ButtonsText(settings_.combo()));

  CM_NOTIFY_FILTER f{};
  f.cbSize = sizeof(f);
  f.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
  f.u.DeviceInterface.ClassGuid = GUID_DEVINTERFACE_USB_DEVICE;
  CM_Register_Notification(&f, this, OnCmNotify, &cmNotify_);

  status_.dongle = settings_.enabled ? DongleState::Absent : DongleState::Disabled;
  if (settings_.enabled) TryOpen();
  Changed();
}

void Controller::AnimClock() {
  SetThreadDescription(GetCurrentThread(), L"ui-clock");
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER freq, next;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&next);
  const int64_t period = freq.QuadPart * 1001 / 60000;
  while (!animStop_) {
    // Runs only while the UI animates and the GamePad is connected.
    if (!animShell_ || status_.pad != PadState::Connected) {
      WaitForSingleObject(animWake_, INFINITE);  // (set on animation start / pad connect / stop)
      QueryPerformanceCounter(&next);
      continue;
    }
    next.QuadPart += period;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (next.QuadPart < now.QuadPart) next = now;
    LARGE_INTEGER due;
    due.QuadPart = -std::max<int64_t>(1, (next.QuadPart - now.QuadPart) * 10000000 / freq.QuadPart);
    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
    WaitForSingleObject(timer, 100);
    if (!animPosted_.exchange(true)) PostMessageW(hwnd_, kMsgAnimFrame, 0, 0);
  }
  CloseHandle(timer);
}

// Duplication audio (user spec): the PC sound goes to the GamePad and the PC
// device is muted; with the pad's volume at its minimum, the PC keeps its
// sound. Follows the slider live.
void Controller::ApplyPcAudioRoute() {
  if (!pcAudio_ || !duplicating_) return;
  bool padSilent = (padVolume_ >= 0 && padVolume_ <= kPadVolumeMuted) || padAsleep_;
  pcAudio_->MutePc(!padSilent);
}

void Controller::StopDuplicate() {
  duplicating_ = false;
  if (pcAudio_) pcAudio_->Stop();
  touch_.Touch(false, {});
  if (screenCap_) screenCap_->Stop();
}

void Controller::Shutdown() {
  Log("quitting");
  StopDuplicate();
  // The Second espace's apps are closed with the app (their windows put back
  // where they believe they are; what does not close is ended).
  // (their volumes on the PC put back while their sessions still exist)
  if (spaceAudio_) spaceAudio_->Stop();
  if (space_) {
    spaceActive_ = false;
    space_->CloseAll(true);
    space_.reset();
    Log("quitting: Second espace closed");
  }
  {
    std::lock_guard l(iconMutex_);
    iconStop_ = true;
  }
  iconCv_.notify_all();
  if (iconThread_.joinable()) iconThread_.join();
  if (catalogThread_.joinable()) catalogThread_.join();
  mic_.reset();  // (the cable back as it was)
  cam_.reset();  // (the webcam removed)
  Log("quitting: cable and webcam put back");
  animStop_ = true;
  if (animWake_) SetEvent(animWake_);
  if (animThread_.joinable()) animThread_.join();
  SetThumbsLive(false);
  vpadWanted_ = false;
  if (vpadThread_.joinable()) vpadThread_.join();
  if (vpad_) vpad_->Unplug();
  if (cmNotify_) {
    CM_Unregister_Notification(cmNotify_);
    cmNotify_ = nullptr;
  }
  if (worker_.joinable()) worker_.join();
  if (dongle_) {
    dongle_->Close();
    dongle_.reset();
  }
}

DWORD CALLBACK Controller::OnCmNotify(HCMNOTIFICATION, PVOID ctx, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA,
                                      DWORD) {
  if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL || action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
    static_cast<Controller*>(ctx)->Post(kMsgDevChange);
  return ERROR_SUCCESS;
}

LRESULT CALLBACK Controller::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) {
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
    return TRUE;
  }
  auto* self = (Controller*)GetWindowLongPtrW(h, GWLP_USERDATA);
  if (self && (m >= WM_APP || m == WM_TIMER)) {
    self->Handle(m, w, l);
    return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

void Controller::Handle(UINT m, WPARAM w, LPARAM) {
  switch (m) {
    case kMsgOpened: OnOpened(w != 0); break;
    case kMsgClosed:
      if (worker_.joinable()) worker_.join();
      status_.dongle = (DongleState)w;
      if (!emuPad_) status_.pad = PadState::Off;
      Changed();
      break;
    case kMsgPadUp: OnPadConnected(); break;
    case kMsgPadDown: OnPadDisconnected(); break;
    case kMsgPairing: {
      bool ok = w != 0;
      status_.pairingSymbols.clear();
      SetStatusMsg(ok ? L"Appairage réussi" : L"Appairage échoué");
      if (dongle_ && !emuPad_) {
        if (dongle_->StartNormal()) status_.pad = PadState::Waiting;
        else status_.pad = PadState::NotPaired;
      } else if (dongle_) {
        dongle_->StartNormal();
      }
      Changed();
      break;
    }
    case kMsgInput: DrainInputEvents(); break;
    case kMsgSpace:
      if (space_) {
        for (auto& [id, msg] : space_->TakeErrors()) {
          Log("space: " + usb::Narrow(msg));
          PlaySfx(pad::Sfx::Error);
          shell_->Notify(msg);
        }
      }
      if (shell_) shell_->SpaceChanged();
      if (spaceActive_ && space_) SetVirtualPad(space_->BigPictureOpen());
      if (space_ && spaceAudio_) spaceAudio_->SetPrograms(space_->PadPrograms());
      Changed();
      break;
    case kMsgSpaceIcons:
      iconPosted_ = false;
      if (shell_) shell_->SpaceIconsReady();
      break;
    case kMsgSpaceCatalog: {
      std::lock_guard l(catalogMutex_);
      catalog_ = std::move(catalogLoaded_);
      Log(std::format("space: {} programs in the Start menu", catalog_.size()));
      if (shell_) shell_->SpaceChanged();
      break;
    }
    case kMsgPrivacy: {
      // The pad's microphone streams only while an app records it.
      // The pad's camera too, while an app uses the webcam.
      const bool rec = mic_ && mic_->inUse(), cam = cam_ && cam_->inUse();
      if (dongle_ && dongle_->session().active()) {
        dongle_->session().SetMicrophone(rec);
        dongle_->session().SetCamera(cam);
        if (cam != padCamOn_) {
          // The pad restarts its decoder 60-90 ms after the command (it asks
          // for an IDR then, with the console too): no video frame until it
          // asks (200 ms at most), then the IDR (see HoldWindow).
          padCamOn_ = cam;
          dongle_->video().HoldWindow(0, 200);
        }
      }
      // The camera indicator's animation once the video pause of the switch
      // is over (it played during the freeze and was missed).
      if (cam != camInUse_) SetTimer(hwnd_, kTimerPrivacy, 250, nullptr);
      else SetPrivacy(cam, rec);
      break;
    }
    case kMsgVolume:
      ApplyPcAudioRoute();
      break;
    case kMsgStick:
      stickPosted_ = false;
      if (shell_) shell_->OnStick(stickX_, stickY_);
      break;
    case kMsgAnimFrame:
      animPosted_ = false;
      if (shell_ && status_.pad == PadState::Connected) shell_->Tick();
      break;
    case kMsgBattery:
      if (status_.pad == PadState::Connected) RefreshPadStatus(false);
      break;
    case kMsgDevChange:
      // Debounce: the dongle re-enumerates several times while booting.
      SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
      break;
    case kMsgCaptured: {
      uint32_t combo = (uint32_t)w;
      capture_ = false;
      if (shell_) shell_->ShowCapture(false);
      if (combo) {
        settings_.homeCombo = combo == Settings::DefaultCombo() ? 0 : combo;
        settings_.Save();
        combo_ = settings_.combo();
        if (shell_) shell_->SetComboText(drc::ButtonsText(combo));
        PlaySfx(pad::Sfx::Decide);
      }
      if (onComboCaptured) onComboCaptured(combo);
      Changed();
      break;
    }
    case kMsgVpad:
      status_.vpadPlugged = vpad_ && vpad_->plugged();
      Changed();
      break;
    case kMsgUsbIp:
      RefreshUsbIp();
      if (vpadWanted_) SetVirtualPad(true);
      break;
    case WM_TIMER:
      if (w == kTimerShell) {
        KillTimer(hwnd_, kTimerShell);
        if (shell_) shell_->Tick();
      } else if (w == kTimerStatus) {
        // Diagnostics: DRC_BLACKOUT=1 cuts everything sent to the pad for 3 s every minute.
        static const bool blackout = [] {
          char v[8] = {};
          return GetEnvironmentVariableA("DRC_BLACKOUT", v, sizeof(v)) && v[0] == '1';
        }();
        static int ticks = 0;
        if (blackout && dongle_ && ++ticks % 12 == 6) {
          dongle_->session().blackoutUntilMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 3000;
          Log("diagnostics: 3 s blackout");
        }
        RefreshPadStatus();
        // Diagnostics: %APPDATA%/WiiUDRCDongle/diag-dup.txt holding a screen
        // index starts the duplication of that screen, without the pad.
        if (shell_) {
          auto dup = Settings::Dir() / L"diag-dup.txt";
          if (FILE* f = _wfopen(dup.c_str(), L"rb")) {
            int idx = 0;
            if (fscanf(f, "%d", &idx) != 1) idx = 0;
            fclose(f);
            DeleteFileW(dup.c_str());
            Log(std::format("diagnostics: duplicating screen {}", idx));
            shell_->DebugDuplicate(idx);
          }
        }
        // Diagnostics: diag-shell.txt, pad input played one step every 400 ms
        // (frame NAME: what the pad shows, an app of the Second espace too):
        // home, power, aod0 / aod1 (not saved), a, b, up, down, left, right,
        // tap X Y (pad pixels), snap NAME
        // (the pad's picture to NAME.png in the app folder), wait.
        if (shell_) {
          auto path = Settings::Dir() / L"diag-shell.txt";
          if (FILE* f = _wfopen(path.c_str(), L"rb")) {
            char tok[64];
            while (fscanf(f, "%63s", tok) == 1) diagShell_.push_back(tok);
            fclose(f);
            DeleteFileW(path.c_str());
            SetTimer(hwnd_, kTimerDiagShell, 400, nullptr);
          }
        }
        if (shell_) shell_->Tick();  // clock
      } else if (w == kTimerPrivacy) {
        KillTimer(hwnd_, kTimerPrivacy);
        SetPrivacy(cam_ && cam_->inUse(), mic_ && mic_->inUse());
      } else if (w == kTimerDiagShell) {
        if (diagShell_.empty() || !shell_) {
          KillTimer(hwnd_, kTimerDiagShell);
        } else {
          std::string c = diagShell_.front();
          diagShell_.pop_front();
          auto num = [&] {
            float v = 0;
            if (!diagShell_.empty()) v = (float)atof(diagShell_.front().c_str()), diagShell_.pop_front();
            return v;
          };
          Log("diagnostics: pad input " + c);
          if (c == "home") shell_->GoHome();
          else if (c == "power") shell_->ToggleSleep();          // POWER click
          else if (c == "cmd" && diagShell_.size() >= 3 && dongle_) {  // cmd SVC METH HEX|-
            std::string line = diagShell_[0] + " " + diagShell_[1] + " " + diagShell_[2];
            diagShell_.erase(diagShell_.begin(), diagShell_.begin() + 3);
            dongle_->session().DiagCommand(line);
          } else if (c == "blackout" && dongle_) {  // blackout MS: nothing sent (video, audio)
            dongle_->session().DiagCut((int)num(), false);
          } else if (c == "vcut" && dongle_) {  // vcut MS: video dropped
            dongle_->session().DiagCut((int)num(), true);
          } else if (c == "kick" && dongle_) {
            dongle_->session().KickPad();
          } else if (c == "idr" && dongle_) {
            dongle_->video().RequestIdr();
          } else if (c == "vreset" && dongle_) {  // video sequence back to 0, init flag
            dongle_->session().DiagResetVideo();
          }
          else if (c == "aod0" || c == "aod1") shell_->SetAod(c == "aod1");  // (not saved)
          else if (c == "a") shell_->OnButtons(drc::BTN_A, 0);
          else if (c == "b") shell_->OnButtons(drc::BTN_B, 0);
          else if (c == "up") shell_->OnButtons(drc::BTN_UP, 0);
          else if (c == "down") shell_->OnButtons(drc::BTN_DOWN, 0);
          else if (c == "left") shell_->OnButtons(drc::BTN_LEFT, 0);
          else if (c == "right") shell_->OnButtons(drc::BTN_RIGHT, 0);
          else if (c == "tap") {
            float x = num() / video::kWidth, y = num() / video::kHeight;
            shell_->OnTouch(true, x, y);
            shell_->OnTouch(false, x, y);
          } else if (c == "uvc" && diagShell_.size() >= 2 && dongle_) {  // uvc INDEX HEXVALUE
            int idx = atoi(diagShell_[0].c_str()), val = (int)strtol(diagShell_[1].c_str(), nullptr, 16);
            diagShell_.erase(diagShell_.begin(), diagShell_.begin() + 2);
            dongle_->session().DiagUvc(idx, val);
          } else if ((c == "cam1" || c == "cam0") && dongle_) {  // camera on / off, frames dumped to cam.bin
            static FILE* camDump = nullptr;
            if (c == "cam1" && !camDump) {
              camDump = _wfopen((Settings::Dir() / L"cam.bin").c_str(), L"wb");
              dongle_->session().onCameraFrame = [this](const std::vector<uint8_t>& f, bool idr) {
                static int n = 0;
                if (n++ < 5) Log(std::format("camera: frame {} bytes, idr {}", f.size(), idr));
                uint32_t len = (uint32_t)f.size() | (idr ? 0x80000000u : 0);
                if (camDump) fwrite(&len, 4, 1, camDump), fwrite(f.data(), 1, f.size(), camDump), fflush(camDump);
              };
            }
            dongle_->session().SetCamera(c == "cam1");
          } else if (c == "launch" && !diagShell_.empty()) {  // launch NAME (Second espace; '_' for spaces)
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            std::replace(n.begin(), n.end(), '_', ' ');
            if (!shell_->DebugLaunch(Widen(n))) Log("diagnostics: no app named " + n);
          } else if (c == "close" && !diagShell_.empty() && space_) {  // close NAME (an open app of the Second espace)
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            std::replace(n.begin(), n.end(), '_', ' ');
            for (auto& a : space_->Apps())
              if (_wcsicmp(a.name.c_str(), Widen(n).c_str()) == 0) space_->Close(a.id);
          } else if (c == "frame" && !diagShell_.empty()) {  // what the pad shows (an app's picture too)
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            std::vector<uint8_t> f, bgra;
            {
              std::lock_guard l(frameMutex_);
              f = lastFrame_;
            }
            if (f.size() == video::kI420Size) {
              video::I420ToBgra(f.data(), bgra);
              ui::ComPtr<IWICBitmap> bmp;
              ui::Wic()->CreateBitmapFromMemory(video::kWidth, video::kHeight, GUID_WICPixelFormat32bppBGRA,
                                                video::kWidth * 4, (UINT)bgra.size(), bgra.data(), bmp.GetAddressOf());
              ui::ComPtr<IWICStream> st;
              ui::ComPtr<IWICBitmapEncoder> enc;
              ui::ComPtr<IWICBitmapFrameEncode> fr;
              std::wstring path = (Settings::Dir() / (Widen(n) + L".png")).wstring();
              if (bmp && SUCCEEDED(ui::Wic()->CreateStream(st.GetAddressOf())) &&
                  SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                  SUCCEEDED(ui::Wic()->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
                  SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
                  SUCCEEDED(enc->CreateNewFrame(fr.GetAddressOf(), nullptr)) && SUCCEEDED(fr->Initialize(nullptr))) {
                fr->WriteSource(bmp.Get(), nullptr);
                fr->Commit();
                enc->Commit();
              }
            }
          } else if (c == "snap" && !diagShell_.empty()) {
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            shell_->SaveSnapshot((Settings::Dir() / (Widen(n) + L".png")).wstring());
          }
        }
      } else if (w == kTimerAnim) {
        // Diagnostics (--anim): keep the picture moving without touching the pad.
        static int f = 0;
        if (shell_ && dongle_ && status_.pad == PadState::Connected) {
          shell_->DebugFocus(f++ % 5);  // (silent: the pad may be next to someone)
          // Page changes every 2 s: the big frames that the pad drops.
          if (f % 8 == 0) shell_->DebugSetMode((f / 8) % 2 ? pad::Mode::Settings : pad::Mode::Menu);
          // Video timestamp sweep, 20 s per step (DRC_VTS_CYCLE=1).
          static const bool vtsCycle = [] {
            char v[8] = {};
            return GetEnvironmentVariableA("DRC_VTS_CYCLE", v, sizeof(v)) && v[0] == '1';
          }();
          if (vtsCycle && (f - 1) % 80 == 0) {
            static const int shifts[] = {-16683, 0, 16683, 33366, 50000};
            int step = ((f - 1) / 80) % 5;
            dongle_->video().tsShiftUs = shifts[step];
            shell_->SetDebugLabel(std::format(L"{} · vidéo {:+} ms", step, shifts[step] / 1000));
            Log(std::format("diagnostic : étape {} décalage vidéo {} µs", step, shifts[step]));
          }
          // Motion vector sweep, 20 s per step (DRC_MV_CYCLE=1): which vectors
          // the GamePad's decoder gets wrong (it leaves old content behind).
          static const bool mvCycle = [] {
            char v[8] = {};
            return GetEnvironmentVariableA("DRC_MV_CYCLE", v, sizeof(v)) && v[0] == '1';
          }();
          if (mvCycle && (f - 1) % 80 == 0) {
            constexpr int F = 9999;
            static const int lims[][4] = {{0, 0, 0, 0}, {0, F, 0, 0}, {-F, 0, 0, 0},
                                          {0, 0, 0, F}, {0, 0, -F, 0}, {0, F, 0, F}};
            static const wchar_t* names[] = {L"aucun mouvement", L"vers la droite", L"vers la gauche",
                                             L"vers le bas", L"vers le haut", L"droite + bas"};
            int step = ((f - 1) / 80) % 6;
            video::SetMvBounds(lims[step][0], lims[step][1], lims[step][2], lims[step][3]);
            shell_->SetDebugLabel(std::format(L"{} · {}", step, names[step]));
            Log(std::format("diagnostic : étape {} vecteurs {}", step, step));
          }
          // Every 15 s, switch encoder settings and audio timestamp shift and
          // show which ones on the pad (hunting decoder artefacts and the
          // missing sound).
          // Second sweep: audio lead first (base video), then video settings
          // with a fixed audio lead. Each step lasts `secs` seconds.
          struct V {
            const wchar_t* name;
            video::EncoderTuning t;
            bool pir;
          };
          static const V vids[] = {
              {L"base", {}, true},
              {L"sans PIR", {}, false},
              {L"sans I4x4", {0, 0, -1, -1}, true},
              {L"fullpel", {-1, -1, 0, -1}, true},
          };
          struct Step {
            int vid;
            int32_t lead;
            int secs;
          };
          // Third sweep: audio AND video timestamps moved by the same lead
          // (video keeps its one-frame offset behind audio).
          static const Step steps[] = {
              {0, 0, 15},     {0, 20000, 15},  {0, 40000, 15},  {0, 60000, 15},  {0, 80000, 15},
              {0, 100000, 15}, {0, 150000, 15}, {0, 200000, 15}, {0, 300000, 15}, {0, 500000, 15},
          };
          static int stepIdx = -1, stepTicks = 0;
          static const bool cycle = [] {
            char v[8] = {};
            return GetEnvironmentVariableA("DRC_CYCLE", v, sizeof(v)) && v[0] == '1';
          }();
          if (cycle && (stepIdx < 0 || ++stepTicks >= steps[stepIdx % 10].secs * 4)) {
            stepIdx = (stepIdx + 1) % 10;
            stepTicks = 0;
            const Step& st = steps[stepIdx];
            const V& v = vids[st.vid];
            dongle_->video().SetTuning(v.t, v.pir);
            dongle_->session().audioTsShift = st.lead;
            dongle_->video().tsShiftUs = st.lead;
            shell_->SetDebugLabel(std::format(L"{} · A+V +{} ms", stepIdx, st.lead / 1000));
            Log(std::format("diagnostic : étape {} vidéo {} audio +{} µs", stepIdx, st.vid, st.lead));
          }
        }
      } else if (w == kTimerWake) {
        // The pad may only listen now and then while off (and not at all for
        // a while after turning off): a burst every 500 ms for 60 s, until it
        // connects.
        if (status_.pad == PadState::Connected || !dongle_ || --wakeTries_ <= 0) {
          KillTimer(hwnd_, kTimerWake);
          if (status_.pad != PadState::Connected && wakeTries_ <= 0) Log("GamePad: no answer to the wake frames");
          wakeTries_ = 0;
          if (status_.pad != PadState::Connected) sleepOnConnect_ = false;
        } else {
          dongle_->WakePad();
        }
      } else if (w == kTimerHotplug) {
        KillTimer(hwnd_, kTimerHotplug);
        CheckDevicePresence();
      }
      break;
  }
}

// ------------------------------------------------------------------ dongle lifecycle

void Controller::TryOpen() {
  if (!settings_.enabled || dongle_ || busy_) return;
  if (!usb::DonglePresent()) {
    status_.dongle = DongleState::Absent;
    Changed();
    return;
  }
  auto ds = usb::QueryDriverState();
  if (ds == usb::DriverState::NotInstalled) {
    status_.dongle = DongleState::NoDriver;
    Changed();
    return;
  }
  status_.dongle = DongleState::Starting;
  Changed();
  busy_ = true;
  if (worker_.joinable()) worker_.join();
  worker_ = std::thread([this] {
    auto d = std::make_unique<core::Dongle>([this](const std::string& s) { Log(s); });
    bool ok = d->Open(FirmwareDir());
    if (ok) {
      d->onPadConnected = [this](const net::MacAddr&) { Post(kMsgPadUp); };
      d->onPadDisconnected = [this] { Post(kMsgPadDown); };
      d->onPairingDone = [this](bool r) { Post(kMsgPairing, r ? 1 : 0); };
      d->session().onInput = [this](const drc::InputState& s) { OnInput(s); };
      if (d->hasPairing()) d->StartNormal();
    } else {
      d->Close();
      d.reset();
    }
    {
      std::lock_guard l(openedMutex_);
      opened_ = std::move(d);
    }
    Post(kMsgOpened, ok ? 1 : 0);
  });
}

void Controller::OnOpened(bool ok) {
  if (worker_.joinable()) worker_.join();
  busy_ = false;
  {
    std::lock_guard l(openedMutex_);
    dongle_ = std::move(opened_);
  }
  if (!ok || !dongle_) {
    status_.dongle = DongleState::Error;
    SetStatusMsg(L"La clé n'a pas pu démarrer (voir app.log)");
    Changed();
    return;
  }
  if (!settings_.enabled) {  // disabled while starting
    CloseDongle(DongleState::Disabled);
    return;
  }
  status_.dongle = DongleState::Ready;
  if (!emuPad_)  // (the emulator's fake pad stays connected)
    status_.pad = dongle_->hasPairing() ? PadState::Waiting : PadState::NotPaired;
  status_.message.clear();
  Changed();
  MaybeWakeAtStart();
}

// Once the dongle is up: turn the pad back on after a restart made from it
// (or by Windows while it was on), or at every app start if the setting asks
// (then it goes straight to sleep: it was turned on with the PC).
void Controller::MaybeWakeAtStart() {
  if (wakeWhenReady_) {
    wakeWhenReady_ = false;
    WakePad();
    return;
  }
  if (startChecked_) return;
  startChecked_ = true;
  auto flag = Settings::Dir() / L"wake-after-restart";
  std::error_code ec;
  if (std::filesystem::exists(flag, ec)) {
    auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(flag, ec);
    std::filesystem::remove(flag, ec);
    if (age < std::chrono::minutes(15)) {
      Log("GamePad: turning back on after the PC restart");
      WakePad();
      return;
    }
  }
  if (settings_.wakeOnStart) {
    Log("GamePad: turning on with the app (setting)");
    WakePad();
    if (wakeTries_) sleepOnConnect_ = true;
  }
}

void Controller::TurnPadOff() {
  if (!PadConnected()) return;
  Log("GamePad: turning off (asked from the PC)");
  if (shell_ && (!shell_->asleep() || settings_.aod)) shell_->FadeToBlack(450);
  DoPowerAction(pad::PowerAction::PadOff);
}

void Controller::SetWakeOnStart(bool on) {
  settings_.wakeOnStart = on;
  settings_.Save();
}

void Controller::PadOffForPc(bool wakeAfter) {
  const bool real = status_.pad == PadState::Connected && !emuPad_ && dongle_ && dongle_->session().active();
  std::error_code ec;
  auto flag = Settings::Dir() / L"wake-after-restart";
  if (wakeAfter && real) {
    FILE* f = _wfopen(flag.c_str(), L"wb");
    if (f) fclose(f);
  } else {
    std::filesystem::remove(flag, ec);
  }
  if (!real) return;
  Log("GamePad: fading out and turning off (PC power)");
  shell_->FadeToBlack(450);
  if (displayOff_) dongle_->session().SetDisplay(true);  // (like Padcon: LCD back on before the shutdown)
  dongle_->session().PowerOff();
  Sleep(150);  // let the command go out
}

void Controller::OnSystemSuspend() {
  if (status_.pad == PadState::Connected && !emuPad_) padWasOn_ = true;
  PadOffForPc(false);
  // The chip does not keep its state through sleep / hibernation (it comes
  // back running its boot ROM, firmware and access point gone, while the old
  // handle still accepts transfers): close it now, start it again at resume.
  if (dongle_) {
    Log("Windows going to sleep: dongle closed");
    CloseDongle(DongleState::Starting);
    if (worker_.joinable()) worker_.join();
  }
}

void Controller::OnSystemResume() {
  Log("Windows back from sleep: starting the dongle again");
  if (dongle_) {  // (the suspend notice was missed)
    CloseDongle(DongleState::Starting);
    if (worker_.joinable()) worker_.join();
  }
  if (padWasOn_) wakeWhenReady_ = true;  // (MaybeWakeAtStart, once it is up)
  padWasOn_ = false;
  // Through the hotplug path: the dongle may not be enumerated yet.
  SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
}

void Controller::SetPcLocked(bool locked) {
  if (locked == pcLocked_) return;
  pcLocked_ = locked;
  Log(locked ? "PC locked: the GamePad is kept asleep until it is unlocked" : "PC unlocked");
  if (shell_) shell_->SetPcLocked(locked);
}

void Controller::CloseDongle(DongleState next) {
  if (!dongle_) {
    status_.dongle = next;
    if (!emuPad_) status_.pad = PadState::Off;
    Changed();
    return;
  }
  KillTimer(hwnd_, kTimerStatus);
  busy_ = true;
  if (worker_.joinable()) worker_.join();
  worker_ = std::thread([this, d = std::move(dongle_), next]() mutable {
    d->Close();
    d.reset();
    busy_ = false;
    Post(kMsgClosed, (WPARAM)next);
  });
  if (!emuPad_) {
    status_.pad = PadState::Off;
    status_.padMac.clear();
  }
  Changed();
}

void Controller::CheckDevicePresence() {
  if (busy_) {
    SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
    return;
  }
  bool present = usb::DonglePresent();
  if (dongle_ && !present) {
    Log("clé débranchée");
    CloseDongle(DongleState::Absent);
  } else if (!dongle_ && settings_.enabled) {
    TryOpen();
  }
}

bool Controller::CanWakeRealPad() const {
  return dongle_ && status_.dongle == DongleState::Ready && status_.pad == PadState::Waiting && dongle_->canWake();
}

bool Controller::CanWakePad() const {
  // The real pad first; the emulator's only when the real one can't be woken.
  return CanWakeRealPad() || (emu_ && !emuPadOn_ && status_.pad != PadState::Connected);
}

void Controller::WakePad() {
  if (!CanWakeRealPad() && emu_ && !emuPadOn_ && status_.pad != PadState::Connected) {
    Log("emulator: GamePad turned on");
    SetEmulatedPadOn(true);
    return;
  }
  if (!CanWakeRealPad()) {
    Log("GamePad: cannot send the wake frame now (dongle not ready, pad connected, or no wake info yet)");
    return;
  }
  Log("GamePad: turning on (wake frames)");
  dongle_->WakePad();
  wakeTries_ = 120;
  wakeAskedAt_ = GetTickCount64();
  wakeRetried_ = false;  // (a new request: one automatic retry again)
  SetTimer(hwnd_, kTimerWake, 500, nullptr);
}

void Controller::SetEnabled(bool on) {
  if (settings_.enabled == on) return;
  settings_.enabled = on;
  settings_.Save();
  if (on) {
    status_.dongle = DongleState::Absent;
    TryOpen();
  } else {
    CloseDongle(DongleState::Disabled);
    if (space_ && space_->Any()) {  // (the connection off: the pad's apps are closed)
      Log("space: connection disabled, closing its apps");
      space_->CloseAll(false);
    }
  }
  Changed();
}

// ------------------------------------------------------------------ GamePad

void Controller::OnPadConnected() {
  const bool real = dongle_ && dongle_->session().active();
  if (!real && !emuPad_) return;
  if (real && emuPad_) {  // the real pad takes over from the emulator
    emuPad_ = false;
    Log("emulator: the real GamePad connected, taking over");
  }
  ULONGLONG now = GetTickCount64();
  bool fresh = !everConnected_ || now - disconnectedAt_ > kFreshAfterMs;
  padConnectedAt_ = now;
  everConnected_ = true;
  status_.pad = PadState::Connected;
  LoadSounds();
  SetEvent(animWake_);  // (the UI clock may be needed again)
  {
    std::lock_guard l(inMutex_);
    prevHeld_ = 0;
    prevTouch_ = false;
    comboLatched_ = false;
    freshInput_ = true;
  }
  if (emuPad_) {
    status_.padMac = L"émulateur";
    RefreshPadStatus(false);
    displayOff_ = false;  // (a pad turned on has its LCD on)
    shell_->Start(fresh, lastMode_, sleepOnConnect_);
    sleepOnConnect_ = false;
    SetTimer(hwnd_, kTimerStatus, 5000, nullptr);
    Log("emulator: fake GamePad connected");
    Changed();
    return;
  }
  const auto& mac = dongle_->pairing().pad;
  status_.padMac = Widen(net::MacStr(mac));
  // Generic 5/0x01 ("sensor bar", unverified) is not sent on connect: sending it
  // with 0 at every connection coincided with the pad speaker going silent.
  // GamePad audio: Wii U menu sounds + the PC sound in the duplication mode.
  dongle_->session().SetAudioSource([this](int16_t* o, size_t n) {
    bool any = false;
    {
      std::lock_guard sl(soundMutex_);
      any = player_ && player_->Pull(o, n);
    }
    if (!any) memset(o, 0, n * 4);
    if (pcAudio_ && duplicating_ && pcAudio_->MixInto(o, n)) any = true;
    if (spaceAudio_ && spaceAudio_->MixInto(o, n)) any = true;  // (the Second espace's programs)
    if (MixChime(o, n, !any)) any = true;
    // Asleep: the sound fades out over ~0.8 s (not cut at once), and back in
    // over ~0.1 s on waking.
    const float target = padAsleep_ ? 0.f : 1.f;
    if (padGain_ != target || target < 1.f) {
      const float step = (float)n / 48000.f / (padAsleep_ ? 0.8f : 0.1f);
      for (size_t i = 0; i < n; ++i) {
        padGain_ = padGain_ < target ? std::min(target, padGain_ + step / n) : std::max(target, padGain_ - step / n);
        o[2 * i] = (int16_t)(o[2 * i] * padGain_);
        o[2 * i + 1] = (int16_t)(o[2 * i + 1] * padGain_);
      }
      if (padGain_ <= 0.f) {
        memset(o, 0, n * 4);
        any = false;
        std::lock_guard sl(soundMutex_);
        if (player_) player_->StopAll();  // (nothing left ringing on waking)
      }
    }
    return any;
  });
  RefreshPadStatus();
  displayOff_ = false;  // (a pad turned on has its LCD on)
    shell_->Start(fresh, lastMode_, sleepOnConnect_);
  if (sleepOnConnect_) Log("GamePad: turned on with the PC, going to sleep");
  sleepOnConnect_ = false;
  wakeTries_ = 0;
  KillTimer(hwnd_, kTimerWake);
  SetTimer(hwnd_, kTimerStatus, 5000, nullptr);
  dongle_->wifi().statusSampleEvery = 16;  // diagnostics: TX latency in the log
  // Diagnostics: the status of every data frame, so a frame lost on air (never
  // acked by the pad) is logged; stalls also start during still pictures.
  dongle_->wifi().statusAllData = true;
  if (animTest) {
    SetTimer(hwnd_, kTimerAnim, 250, nullptr);
    char v[8] = {};
    if (GetEnvironmentVariableA("DRC_MIC", v, sizeof(v)) && v[0] == '1')
      dongle_->session().SetMicrophone(true);  // diagnostics: mic packets carry the pad's TSF
  }
  // The pad's microphone, for Windows apps (VB-CABLE).
  if (mic_) {
    dongle_->session().onMic = [this](const int16_t* pcm, size_t n, int rate, bool) { mic_->Push(pcm, n, rate); };
    mic_->SetPadPresent(true);
    dongle_->session().SetMicrophone(mic_->inUse());
  }
  if (cam_) {
    dongle_->session().onCameraFrame = [this](const std::vector<uint8_t>& f, bool idr) { cam_->PushPadFrame(f, idr); };
    dongle_->session().onCameraFrameLost = [this] { cam_->PadFrameLost(); };
    cam_->SetPadPresent(true);
    padCamOn_ = cam_->inUse();
    dongle_->session().SetCamera(padCamOn_);
  }
  // Diagnostics: DRC_MIC_DUMP=path records the pad's microphone (raw s16), so
  // what the pad's speaker plays can be checked without a listener.
  {
    char v[260] = {};
    if (GetEnvironmentVariableA("DRC_MIC_DUMP", v, sizeof(v))) {
      static FILE* f = fopen(v, "wb");
      dongle_->session().onMic = [this](const int16_t* pcm, size_t n, int rate, bool mono) {
        static bool logged = false;
        if (!logged) Log(std::format("mic: first packet, {} samples, rate {}, mono {}", n, rate, mono));
        logged = true;
        if (f) fwrite(pcm, 2, n, f), fflush(f);
      };
      dongle_->session().SetMicrophone(true);
    }
  }
  Changed();
}

void Controller::OnPadDisconnected() {
  if (emuPad_ && !emuDisconnecting_) return;  // the real pad was not the connected one
  disconnectedAt_ = GetTickCount64();
  KillTimer(hwnd_, kTimerStatus);
  if (status_.pad == PadState::Connected) status_.pad = PadState::Waiting;
  status_.batteryPct = -1;
  status_.charging = status_.batteryFull = false;
  status_.batteryMinutes = status_.chargeMinutes = -1;
  battery_->Disconnected();
  if (mic_) mic_->SetPadPresent(false);
  if (cam_) cam_->SetPadPresent(false);
  StopDuplicate();
  shell_->Disconnected();
  // Nothing of the pad stays loaded or plugged while it is away: the virtual
  // controller is unplugged (plugged back when a mode runs again), the menu
  // sounds and the last pictures are freed.
  SetVirtualPad(false);
  UnloadSounds();
  {
    std::lock_guard l(frameMutex_);
    std::vector<uint8_t>().swap(lastFrame_);
    std::vector<uint8_t>().swap(lastScreen_);
  }
  {
    std::lock_guard l(thumbMutex_);
    std::vector<std::vector<uint8_t>>().swap(thumbs_);
  }
  padAsleep_ = false;
  status_.rssi = 0;
  if (capture_) {
    capture_ = false;
    if (onComboCaptured) onComboCaptured(0);
  }
  if (!dongle_) status_.pad = PadState::Off;
  status_.batteryAlert = 0;
  Changed();
  // The real pad left while the emulator is open: the fake pad stands in.
  if (emu_ && emuPadOn_ && !emuPad_ && !emuDisconnecting_) {
    emuPad_ = true;
    OnPadConnected();
  }
  // Right after a reconnection forced by the streamer, the pad sometimes
  // turns itself off instead of coming back: turn it on again (harmless if
  // it is only looking for us).
  if (dongle_ && dongle_->video().lastKickMs_ && GetTickCount64() - dongle_->video().lastKickMs_ < 15000) {
    Log("GamePad: left right after a forced reconnection, turning it on again");
    WakePad();
  } else if (dongle_ && wakeAskedAt_ && disconnectedAt_ - wakeAskedAt_ < 90000 &&
             disconnectedAt_ - padConnectedAt_ < 3000 && !wakeRetried_) {
    // Turned on from here, it connected and left within a second (2026-11-23
    // 17:59:33, then ~20 clicks got no answer): once more, by itself.
    Log("GamePad: left right after being turned on, turning it on again");
    WakePad();
    wakeRetried_ = true;
  }
}

void Controller::SetEmulator(bool on) {
  if (on == emu_) return;
  emu_ = on;
  Log(on ? "emulator: opened" : "emulator: closed");
  SetEmulatedPadOn(on);
}

void Controller::SetEmulatedPadOn(bool on) {
  emuPadOn_ = on && emu_;
  if (emuPadOn_ && !emuPad_ && status_.pad != PadState::Connected) {
    emuPad_ = true;
    OnPadConnected();
  } else if (!emuPadOn_ && emuPad_) {
    emuDisconnecting_ = true;
    OnPadDisconnected();
    emuDisconnecting_ = false;
    emuPad_ = false;
    if (dongle_) status_.pad = dongle_->hasPairing() ? PadState::Waiting : PadState::NotPaired;
    Log("emulator: fake GamePad off");
    Changed();
  }
}

void Controller::SetPrivacy(bool camera, bool mic) {
  camInUse_ = camera;
  micInUse_ = mic;
  Log(std::format("privacy indicators: camera {}, microphone {}", camera, mic));
  if (shell_) shell_->SetPrivacy(camera, mic);
}

// A soft bell in the spirit of the Wii U menu sounds: sine partials with a
// fast attack and exponential decay, a light echo. Low: two notes going
// down; critical: three, lower.
void Controller::PlayChime(bool critical) {
  const double kRate = 48000;
  const std::vector<std::pair<double, double>> notes =  // (Hz, start s)
      critical ? std::vector<std::pair<double, double>>{{1046.5, 0}, {880.0, 0.15}, {698.5, 0.30}}
               : std::vector<std::pair<double, double>>{{1318.5, 0}, {1046.5, 0.16}};
  const double len = notes.back().second + 0.9;
  std::vector<float> mono((size_t)(len * kRate), 0.f);
  for (auto [f, start] : notes) {
    size_t s0 = (size_t)(start * kRate);
    for (size_t i = 0; s0 + i < mono.size(); ++i) {
      double t = i / kRate;
      double env = (1 - std::exp(-t * 900)) * std::exp(-t * 6.5);
      double v = std::sin(2 * 3.14159265 * f * t) + 0.32 * std::sin(2 * 3.14159265 * 2 * f * t) * std::exp(-t * 9) +
                 0.12 * std::sin(2 * 3.14159265 * 3.01 * f * t) * std::exp(-t * 14);
      mono[s0 + i] += (float)(v * env * 0.22);
    }
  }
  const size_t echo = (size_t)(0.11 * kRate);  // soft echo
  for (size_t i = echo; i < mono.size(); ++i) mono[i] += mono[i - echo] * 0.25f;
  std::vector<int16_t> st(mono.size() * 2);
  for (size_t i = 0; i < mono.size(); ++i) {
    int v = (int)std::clamp(mono[i] * 32767.f, -32767.f, 32767.f);
    st[2 * i] = st[2 * i + 1] = (int16_t)v;
  }
  std::lock_guard l(chimeMutex_);
  chime_ = std::move(st);
  chimePos_ = 0;
}

void Controller::LoadSounds() {
  if (player_ || soundsPath_.empty()) return;
  auto a = std::make_unique<snd::Archive>();
  if (!a->Load(soundsPath_)) {
    Log("Wii U sounds: could not load the sound archive");
    return;
  }
  for (const auto& f : homeSoundPaths_) a->AddDsp(f.stem().string(), f);  // SE_HBM_*
  auto p = std::make_unique<snd::Player>(*a);
  std::lock_guard sl(soundMutex_);
  sounds_ = std::move(a);
  player_ = std::move(p);
  Log("Wii U sounds loaded");
}

void Controller::UnloadSounds() {
  std::unique_ptr<snd::Player> p;
  std::unique_ptr<snd::Archive> a;
  {
    std::lock_guard sl(soundMutex_);
    p = std::move(player_);
    a = std::move(sounds_);
  }
  p.reset();  // (joins its thread, before the archive it reads goes)
  a.reset();
}

bool Controller::MixChime(int16_t* o, size_t n, bool silentSoFar) {
  std::lock_guard l(chimeMutex_);
  if (chimePos_ >= chime_.size()) return false;
  if (silentSoFar) memset(o, 0, n * 4);
  for (size_t i = 0; i < n * 2 && chimePos_ < chime_.size(); ++i, ++chimePos_)
    o[i] = (int16_t)std::clamp((int)o[i] + chime_[chimePos_], -32768, 32767);
  return true;
}

void Controller::SetEmulatorPower(const EmuPower& p) {
  emuPower_ = p;
  if (emuPad_) RefreshPadStatus(false);
}

bool Controller::PullEmulatorAudio(int16_t* stereo, size_t frames) {
  if (!emuPad_) return false;
  bool any = false;
  {
    std::lock_guard sl(soundMutex_);
    any = player_ && player_->Pull(stereo, frames);
  }
  if (MixChime(stereo, frames, !any)) any = true;
  return any;
}

void Controller::RefreshPadStatus(bool periodic) {
  if (!dongle_ && !emuPad_) return;
  int rssi = emuPad_ ? -48 : dongle_->ap().StationRssi();
  status_.rssi = rssi;
  status_.signalPct = rssi ? std::clamp(2 * (rssi + 100), 0, 100) : 0;
  if (emuPad_) {  // the emulator's battery (the real pad's history stays untouched)
    status_.charging = emuPower_.charging && !emuPower_.full;
    status_.batteryFull = emuPower_.full;
    status_.batteryPct = status_.charging ? -1 : emuPower_.full ? 100 : emuPower_.pct;
    status_.batteryMinutes = status_.charging || emuPower_.full ? -1 : emuPower_.pct * 270 / 100;
    status_.chargeMinutes = status_.charging ? (100 - emuPower_.pct) * 150 / 100 : -1;
    status_.batteryAlert = emuPower_.charging || emuPower_.full ? 0 : emuPower_.pct <= 5 ? 2 : emuPower_.pct <= 15 ? 1 : 0;
  } else {
    BatteryView bv = battery_->Update(batteryLevel_, batteryRaw_, power_);
    status_.charging = bv.state == PowerState::Charging;
    status_.batteryFull = bv.state == PowerState::Full;
    status_.batteryPct = bv.pct;
    status_.batteryMinutes = bv.minutesLeft;
    status_.chargeMinutes = bv.minutesToFull;
    // The pad's own states: 3 low (red LED), 2 very low (LED blinking).
    int lvl = batteryLevel_;
    status_.batteryAlert = status_.charging || status_.batteryFull ? 0 : lvl == 2 ? 2 : lvl == 3 ? 1 : 0;
  }
  if (periodic && shell_) {
    static uint64_t r0 = 0, u0 = 0, b0 = 0, c0 = 0;
    uint64_t n = shell_->renders - r0;
    if (n)
      Log(std::format("interface: {} renders, draw {} us, of which background {} us, I420 {} us (average)", n,
                      (shell_->renderUs - u0) / n, (shell_->bgUs - b0) / n, (shell_->convertUs - c0) / n));
    r0 = shell_->renders, u0 = shell_->renderUs, b0 = shell_->bgUs, c0 = shell_->convertUs;
  }
  if (periodic && !emuPad_) {
    Log(std::format("GamePad : batterie niveau {} brut {} alim 0x{:02x} -> {} %, rssi {}, volume {}", (int)batteryLevel_,
                    (int)batteryRaw_, (int)power_, status_.batteryPct, rssi, padVolume_.load()));
    // Stream diagnostics over the last period.
    auto& v = dongle_->video();
    auto& se = dongle_->session();
    StreamCounters now{v.sent, v.encoded, v.idrs, v.idrsDropped, se.idrRequests, se.audioPackets};
    auto hist = dongle_->wifi().TxStatusHistogram();
    std::string tx;
    for (auto& [k, n] : hist) {
      uint64_t d = n - lastTxHist_[k];
      if (d) tx += std::format(" {:08x}:{}", k, d);
    }
    lastTxHist_ = hist;
    uint64_t bytes = v.bytesSent - lastStreamBytes_;
    lastStreamBytes_ = v.bytesSent;
    if (const uint64_t lost = dongle_->session().cameraFramesLost.exchange(0),
                       late = dongle_->session().cameraPacketsLate.exchange(0);
        lost || late)
      Log(std::format("camera: {} frames lost on the way (a packet missing), {} packets came out of order", lost, late));
    Log(std::format("flux : débit {} kbit/s, image max {} o, tranche max {} o", bytes * 8 / 5000,
                    v.maxFrameBytes.exchange(0), v.maxChunkBytes.exchange(0)));
    Log(std::format("flux : {} envoyées, {} encodées, {} IDR ({} ignorées), {} demandes IDR, encodage max {} µs, "
                    "envoi max {} µs, audio {} paquets dont {} avec du son (crête {}, horloge PC {:+} ppm), statuts TX{}",
                    now.sent - lastStream_.sent, now.encoded - lastStream_.encoded, now.idrs - lastStream_.idrs,
                    now.dropped - lastStream_.dropped, now.req - lastStream_.req, v.maxEncodeUs.exchange(0), v.maxSendUs.exchange(0),
                    now.audio - lastStream_.audio, se.audioSoundPackets - lastSoundPackets_, se.audioPeak.exchange(0), se.audioClockPpm.load(), tx));
    lastSoundPackets_ = se.audioSoundPackets;
    lastStream_ = now;
    Log(std::format("stream: encoder entry QP {}, {} macroblocks refining, {} refined, {} skip frames reused, IDR budget {} B/chunk, {} stream resets, {} forced reconnections, video TID {}, on-time budget {} %, rate budget {} %, max packet lag {} us, stamp error max {} us, {} stamp jumps, TSF offset step max {} us, {} frames skipped (radio backlog), link budget {} %, encoder effort level {}, CPU budget {} %",
                    v.lastQpEntry.load(), v.pendingMbs.load(), v.refinedMbs.load(), v.skipFrames.load(), v.idrChunkBytes.load(),
                    v.streamResets.load(), v.padKicks.load(), dongle_->session().VideoTid(), v.onTimeScalePct.load(), v.rateScalePct.load(), v.maxLagUs.exchange(0), v.maxTsErrUs.exchange(0), v.tsReanchors.load(),
                    dongle_->ap().tsfStepMaxUs.exchange(0), v.congestionSkips.load(), v.linkScalePct.load(), v.encSpeed.load(), v.loadScalePct.load()));
    Log("stream: motion: " + video::TakeMvStats());
    if (int64_t n = v.ageCount.exchange(0)) {
      // PC side of the latency: a new picture waits for its tick, is encoded,
      // and its last chunk leaves at tick + 14.1 ms (3 ms + 4 chunk slots).
      int64_t age = v.ageSumUs.exchange(0) / n, enc = v.encSumUs.exchange(0) / n;
      Log(std::format("latency: {} new pictures, wait for the tick avg {} us max {} us, tick -> encoded avg {} us, last chunk out at tick + 14.1 ms",
                      n, age, v.ageMaxUs.exchange(0), enc));
    }
    Log(std::format("interface : mode {}, animation {}, {} rendus{}{}", (int)shell_->mode(), shell_->animating() ? "oui" : "non",
                    shell_->renders - lastRenders_, shell_->asleep() ? ", asleep" : "",
                    shell_->screenShown ? ", duplicated screen shown" : ""));
    lastRenders_ = shell_->renders;
    auto lat = dongle_->wifi().TakeTxLatency();
    std::string rate;
    int prob = -1;
    uint8_t sta = dongle_->ap().StationIndex();  // (a new index at every association)
    if (sta == 0xFF || !dongle_->wifi().RateInfo(sta, &rate, &prob)) rate = "?";
    Log(std::format("radio : débit {} (réussite {} %), délai d'émission moyen {} µs max {} µs sur {} paquets, {} sans ack",
                    rate, prob, lat.count ? lat.sumUs / lat.count : 0, lat.maxUs, lat.count, lat.notAcked));
  }
  pad::Status ps;
  ps.userName = UserName();
  static std::wstring pic = UserPicture();
  ps.userPicture = pic;
  ps.pcName = ComputerName();
  ps.signalBars = !rssi ? 0 : rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : rssi > -85 ? 1 : 0;
  ps.batteryPct = status_.batteryPct;
  ps.rssi = rssi;
  ps.charging = status_.charging;
  ps.batteryFull = status_.batteryFull;
  ps.batteryMinutes = status_.batteryMinutes;
  ps.chargeMinutes = status_.chargeMinutes;
  ps.batteryAlert = status_.batteryAlert;
  shell_->SetStatus(ps);
  Changed();
}

void Controller::OnInput(const drc::InputState& s) {
  // The status bar follows the battery instantly (the console's HOME menu
  // does): any change of level or charger state is pushed right away.
  bool batteryChanged = batteryLevel_.exchange(s.batteryLevel) != s.batteryLevel ||
                        ((power_.exchange(s.power) ^ s.power) & ~drc::PWR_BUTTON) != 0;
  batteryRaw_ = s.battery;
  if (batteryChanged) Post(kMsgBattery);
  int vol = s.volume, oldVol = padVolume_.exchange(vol);
  if (duplicating_ && (oldVol <= kPadVolumeMuted) != (vol <= kPadVolumeMuted)) Post(kMsgVolume);
  uint32_t held = s.buttons;
  constexpr uint32_t kDirs = drc::BTN_UP | drc::BTN_DOWN | drc::BTN_LEFT | drc::BTN_RIGHT;
  bool post = false;
  {
    std::lock_guard l(inMutex_);
    if (capture_) {
      // Combination capture: collect everything held until all is released.
      if (held) captureUnion_ |= held;
      if (held != prevHeld_) {
        inEvents_.push_back({0, held, false, 0, 0, false});
        post = true;
      }
      if (!held && prevHeld_ && captureUnion_) {
        Post(kMsgCaptured, captureUnion_);
        captureUnion_ = 0;
      }
      prevHeld_ = held;
    } else {
      // POWER held: 1 s opens the power menu, 3 s turns the pad off (the
      // pad also cuts its power by itself after a much longer press).
      // The press that turned the pad on may still be held when it connects:
      // ignored (its release went to sleep: the screen came up dimmed).
      if (freshInput_) {
        freshInput_ = false;
        if (s.power & drc::PWR_BUTTON) powerSince_ = GetTickCount64(), powerStage_ = 3;
      }
      if (s.power & drc::PWR_BUTTON) {
        ULONGLONG now = GetTickCount64();
        if (!powerSince_) powerSince_ = now, powerStage_ = 0;
        if (powerStage_ < 1 && now - powerSince_ >= 1000) {
          powerStage_ = 1;
          inEvents_.push_back({kPowerMenuRequest, held, false, 0, 0, false});
          post = true;
        }
        if (powerStage_ < 2 && now - powerSince_ >= 3000) {
          powerStage_ = 2;
          inEvents_.push_back({kPowerOffRequest, held, false, 0, 0, false});
          post = true;
        }
      } else {
        // A click (released before the menu opened): sleep / wake.
        if (powerSince_ && powerStage_ == 0 && GetTickCount64() - powerSince_ >= 30) {
          inEvents_.push_back({kPowerShortRequest, held, false, 0, 0, false});
          post = true;
        }
        powerSince_ = 0;
      }
      // Motion: once the pad has stayed still ~2 s (it may be put to sleep in
      // hand), a clear movement wakes it; awake, movement keeps it awake.
      {
        float a[3] = {(float)s.accel[0], (float)s.accel[1], (float)s.accel[2]};
        float mag = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        if (!accInit_) std::copy(a, a + 3, accRef_), accInit_ = true;
        float d = std::sqrt((a[0] - accRef_[0]) * (a[0] - accRef_[0]) + (a[1] - accRef_[1]) * (a[1] - accRef_[1]) +
                            (a[2] - accRef_[2]) * (a[2] - accRef_[2]));
        for (int i = 0; i < 3; ++i) accRef_[i] += (a[i] - accRef_[i]) * 0.02f;  // slow reference
        ULONGLONG now = GetTickCount64();
        if (mag > 100) {
          bool still = d < mag * 0.04f, moved = d > mag * 0.18f;
          if (!still) stillSince_ = 0;
          else if (!stillSince_) stillSince_ = now;
          // Any motion, gentle or not, means the pad is in hand: not idle
          // (only waking up needs a clear movement).
          if (!still && now - lastUsePost_ >= 1000) {
            lastUsePost_ = now;
            inEvents_.push_back({kInUseRequest, held, false, 0, 0, false});
            post = true;
          }
          if (padAsleep_ && !motionArmed_ && stillSince_ && now - stillSince_ > 2000) motionArmed_ = true;
          // Waking needs the pad really picked up or turned: a clear tilt held
          // for ~0.15 s (a score that rises on each strongly moved sample and
          // drains otherwise), not one jolt or a nudge on the table.
          wakeScore_ = d > mag * 0.3f ? wakeScore_ + 1.0f : std::max(0.0f, wakeScore_ - 0.5f);
          if (!padAsleep_ || !motionArmed_) wakeScore_ = 0;
          bool wake = padAsleep_ ? motionArmed_ && wakeScore_ >= 25 : moved;
          if (wake && now - lastMotionPost_ > 1000) {
            wakeScore_ = 0;
            lastMotionPost_ = now;
            inEvents_.push_back({kActivityRequest, held, false, 0, 0, false});
            post = true;
          }
        }
      }
      // In use: buttons held or a stick pushed keep the pad from turning
      // itself off (games, the virtual controller), once a second.
      {
        ULONGLONG now = GetTickCount64();
        bool use = held || std::abs(s.lx) > 0.3f || std::abs(s.ly) > 0.3f || std::abs(s.rx) > 0.3f ||
                   std::abs(s.ry) > 0.3f;
        if (use && now - lastUsePost_ >= 1000) {
          lastUsePost_ = now;
          inEvents_.push_back({kInUseRequest, held, false, 0, 0, false});
          post = true;
        }
      }
      uint32_t combo = combo_;
      if (!comboLatched_ && combo && (held & combo) == combo) {
        comboLatched_ = true;
        inEvents_.push_back({kHomeRequest, held, false, 0, 0, false});
        post = true;
      } else if (comboLatched_ && !(held & combo)) {
        comboLatched_ = false;
      }
      const bool popup = shell_ && shell_->popupShown;
      if (padMode_ != (int)pad::Mode::Controller || popup || (shell_ && shell_->sleeping)) {
        // Left stick acts as a d-pad (with hysteresis), and held directions
        // repeat like on the Wii U menu.
        uint32_t stick = 0;
        auto axis = [&](float v, uint32_t neg, uint32_t pos) {
          float on = 0.55f, off = 0.35f;
          if (v > on || (v > off && (prevStick_ & pos))) stick |= pos;
          if (v < -on || (v < -off && (prevStick_ & neg))) stick |= neg;
        };
        axis(s.lx, drc::BTN_LEFT, drc::BTN_RIGHT);
        axis(s.ly, drc::BTN_DOWN, drc::BTN_UP);
        // The raw stick too (the battery graph scrolls in proportion).
        if (std::abs(s.lx - stickX_) > 0.03f || std::abs(s.ly - stickY_) > 0.03f) {
          stickX_ = s.lx;
          stickY_ = s.ly;
          if (!stickPosted_.exchange(true)) PostMessageW(hwnd_, kMsgStick, 0, 0);
        }
        prevStick_ = stick;
        uint32_t nav = (held & ~kDirs) | ((held | stick) & kDirs);
        uint32_t pressed = nav & ~prevNav_;
        ULONGLONG now = GetTickCount64();
        if (pressed & kDirs) repeatAt_ = now + 400;
        else if ((nav & kDirs) && now >= repeatAt_) {
          pressed |= nav & kDirs;
          repeatAt_ = now + 120;
        }
        prevNav_ = nav;
        // Touch: the panel reports brief releases when the pressure drops
        // (one tap gave several touch sounds): a release counts only after
        // ~75 ms (14 reports) without contact. On release, keep the last
        // touched position (a released panel carries no coordinates).
        // A press counts after 3 reports in contact (~15 ms), once the
        // position has settled.
        if (s.touched != rawTouchPrev_) {  // diagnostics: raw panel contact edges
          rawTouchPrev_ = s.touched;
          Log(std::format("touch raw: {} p={} {:.0f},{:.0f}", s.touched ? "on" : "off", (int)s.touchPressure,
                          s.touchX * 854, s.touchY * 480));
        }
        touchOn_ = s.touched ? touchOn_ + 1 : 0;
        bool touched = prevTouch_ ? (s.touched || ++touchOff_ < 14) : touchOn_ >= 3;
        if (s.touched) touchOff_ = 0;
        // While in contact: on the duplicated screen every position change is
        // passed on (it follows the finger exactly); the menus only need moves
        // of a few pixels. Nothing before the press counts.
        const float mx = duplicating_ ? 0.f : 0.006f, my = duplicating_ ? 0.f : 0.01f;
        bool touchChanged = touched != prevTouch_ ||
                            (touched && s.touched && (std::abs(s.touchX - prevTx_) > mx || std::abs(s.touchY - prevTy_) > my));
        // Duplication: Windows drops an injected contact that stops getting
        // updates, so a held finger is repeated every 50 ms.
        ULONGLONG nowTouch = GetTickCount64();
        if (duplicating_ && touched && nowTouch - lastTouchSent_ >= 50) touchChanged = true;
        if (touchChanged) lastTouchSent_ = nowTouch;
        float tx = s.touched ? s.touchX : prevTx_, ty = s.touched ? s.touchY : prevTy_;
        if ((pressed && !comboLatched_) || touchChanged) {
          inEvents_.push_back({comboLatched_ ? 0 : pressed, held, touched, tx, ty, touchChanged});
          post = true;
        }
        if (s.touched) {
          prevTx_ = s.touchX;
          prevTy_ = s.touchY;
        }
        prevTouch_ = touched;
      } else {
        prevTouch_ = s.touched;
      }
      // Buttons held when the pad's input goes back to what runs (A on
      // "Resume" in the home menu) stay the menu's until released: the game
      // never sees that press.
      const bool padIn = shell_ && shell_->padInput;
      if (padIn && !padInPrev_) heldMask_ = s.buttons;
      padInPrev_ = padIn;
      heldMask_ &= s.buttons;
      const drc::InputState sIn = [&] {
        drc::InputState m = s;
        m.buttons &= ~heldMask_;
        return m;
      }();
      // Big Picture: the virtual controller once plugged, its keyboard
      // controls until then.
      const bool vpadOn = vpadWanted_ && vpad_ && vpad_->plugged();
      bool bigPicture = false;
      if (spaceActive_ && space_) {
        space_->Pad(sIn, padIn && !comboLatched_, !vpadOn);
        bigPicture = space_->BigPictureShown();
      }
      if (vpad_ && !gyroCalSet_ && dongle_ && dongle_->session().device().valid) {
        const auto& d = dongle_->session().device();
        vpad_->SetGyroCalibration(d.gyroZero, d.gyroRot);
        gyroCalSet_ = true;
        Log(std::format("gyroscope calibration: zero {} {} {}, one turn a second {} {} {}", d.gyroZero[0], d.gyroZero[1],
                        d.gyroZero[2], d.gyroRot[0], d.gyroRot[1], d.gyroRot[2]));
      }
      if (vpadWanted_ && vpad_) {
        // (Second espace: only Big Picture shown on the pad gets it; Steam
        // drives the PC's mouse with it otherwise)
        if (!(shell_ && shell_->padInput) || (spaceActive_ && !bigPicture)) {
          // The home menu or a popup has the buttons: the virtual controller
          // sees everything released.
          drc::InputState n = s;
          n.buttons = 0;
          n.lx = n.ly = n.rx = n.ry = 0;
          vpad_->Update(n, 0);
        } else {
          vpad_->Update(sIn, comboLatched_ ? combo : 0);
        }
      }
      prevHeld_ = held;
    }
    if (post && !inPosted_) {
      inPosted_ = true;
      Post(kMsgInput);
    }
  }
}

void Controller::DrainInputEvents() {
  std::deque<InputEvent> evs;
  {
    std::lock_guard l(inMutex_);
    evs.swap(inEvents_);
    inPosted_ = false;
  }
  for (auto& e : evs) {
    if (capture_) {
      shell_->SetCaptureHeld(e.held);
      continue;
    }
    if (e.pressed == kHomeRequest) {
      shell_->GoHome();
      continue;
    }
    if (e.pressed == kPowerMenuRequest) {
      shell_->ShowPowerMenu();
      continue;
    }
    if (e.pressed == kPowerOffRequest) {
      DoPowerAction(pad::PowerAction::PadOff);
      continue;
    }
    if (e.pressed == kPowerShortRequest) {
      shell_->ToggleSleep();
      continue;
    }
    if (e.pressed == kInUseRequest) {
      shell_->NoteInUse();
      continue;
    }
    if (e.pressed == kActivityRequest) {
      shell_->UserActivity();
      continue;
    }
    if (e.pressed) shell_->OnButtons(e.pressed, e.held);
    if (e.touchChanged) {
      Log(std::format("touch: {} {:.0f},{:.0f}", e.touch ? "down" : "up", e.x * 854, e.y * 480));
      shell_->OnTouch(e.touch, e.x, e.y);
    }
  }
}

// ------------------------------------------------------------------ actions

void Controller::SetThumbsLive(bool on) {
  if (!on) {
    if (thumbThread_.joinable()) {
      SetEvent(thumbStop_);
      thumbThread_.join();  // at most one capture round (a few ms)
    }
    std::lock_guard l(thumbMutex_);
    std::vector<std::vector<uint8_t>>().swap(thumbs_);
    return;
  }
  if (thumbThread_.joinable()) return;
  if (!thumbStop_) thumbStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ResetEvent(thumbStop_);
  thumbThread_ = std::thread([this, mons = monitors_] {
    SetThreadDescription(GetCurrentThread(), L"screen-thumbnails");
    do {
      std::vector<std::vector<uint8_t>> th(mons.size());
      for (size_t i = 0; i < mons.size(); ++i)
        win::MonitorThumbnail(mons[i], pad::ScreenChoice::kThumbW, pad::ScreenChoice::kThumbH, th[i]);
      std::lock_guard l(thumbMutex_);
      thumbs_ = std::move(th);
      ++thumbSeq_;
    } while (WaitForSingleObject(thumbStop_, 100) == WAIT_TIMEOUT);
  });
}

bool Controller::LastFrame(std::vector<uint8_t>& i420, uint64_t& seq) {
  std::lock_guard l(frameMutex_);
  if (frameSeq_ == seq || lastFrame_.empty()) return false;
  i420 = lastFrame_;
  seq = frameSeq_;
  return true;
}

DiagSnapshot Controller::Diag(bool rate) {
  DiagSnapshot d;
  d.tickMs = GetTickCount64();
  if (!dongle_ || status_.dongle != DongleState::Ready) return d;
  auto Wide = [](const std::string& s) { return std::wstring(s.begin(), s.end()); };
  d.dongleOpen = true;
  auto& w = dongle_->wifi();
  d.firmware = Wide(w.firmwareVersion());
  d.mac = Wide(net::MacStr(w.mac()));
  d.has5g = w.has5GHz();
  d.channel = dongle_->ap().settings().channel;
  d.ssid = Wide(dongle_->ap().settings().ssid);
  d.usbTx = w.usbTxBytes;
  d.usbRx = w.usbRxBytes;
  auto lat = w.TxLatencyTotal();
  d.txCount = lat.count;
  d.txSumUs = lat.sumUs;
  d.txMaxUs = lat.maxUs;
  d.txNotAcked = lat.notAcked;
  d.padConnected = status_.pad == PadState::Connected;
  if (d.padConnected) {
    d.padMac = status_.padMac;
    d.rssi = status_.rssi;
    d.batteryLevel = batteryLevel_;
    d.batteryRaw = batteryRaw_;
    d.power = power_;
    if (rate) {
      std::string r;
      if (uint8_t sta = dongle_->ap().StationIndex(); sta != 0xFF && w.RateInfo(sta, &r, &d.rateSuccess)) d.rate = Wide(r);
    }
  }
  auto& v = dongle_->video();
  auto& se = dongle_->session();
  d.vSent = v.sent;
  d.vEncoded = v.encoded;
  d.vIdrs = v.idrs;
  d.vIdrsDropped = v.idrsDropped;
  d.idrRequests = se.idrRequests;
  d.vBytes = v.bytesSent;
  d.audioPackets = se.audioPackets;
  d.lastEncodeUs = v.lastEncodeUs;
  d.lastFrameBytes = v.lastFrameBytes;
  d.clockPpm = se.audioClockPpm;
  return d;
}

void Controller::DoPowerAction(pad::PowerAction a) {
  wakeAskedAt_ = 0;  // (turned off on purpose: no automatic turn-on retry)
  if (emuPad_) {
    static const wchar_t* kSim[] = {L"", L"extinction", L"redémarrage", L"veille", L"veille prolongée",
                                    L"redémarrage (sans le GamePad)"};
    if (a == pad::PowerAction::PadOff) {
      Log("emulator: GamePad turned off");
      SetEmulatedPadOn(false);
    } else {
      Log("emulator: PC power action simulated");
      shell_->Notify(std::wstring(L"Émulateur : ") + kSim[(int)a] + L" du PC simulée");
    }
    return;
  }
  if (a == pad::PowerAction::PadOff) {
    Log("GamePad : extinction demandée");
    if (dongle_ && dongle_->session().active()) {
      if (displayOff_) dongle_->session().SetDisplay(true);  // (like Padcon: LCD back on before the shutdown)
      dongle_->session().PowerOff();
    }
    return;
  }
  static const char* kNames[] = {"", "extinction", "redémarrage", "veille", "veille prolongée", "redémarrage"};
  Log(std::format("PC : {} demandée depuis le GamePad", kNames[(int)a]));
  // The pad fades out and turns off first; after a restart (unless asked
  // not to) it comes back on with the app.
  PadOffForPc(a == pad::PowerAction::PcRestart);
  if (a == pad::PowerAction::PcSleep || a == pad::PowerAction::PcHibernate) padWasOn_ = true;
  if (a == pad::PowerAction::PcRestartNoWake) a = pad::PowerAction::PcRestart;
  // Leave time for the confirmation sound, then act (needs the shutdown privilege).
  std::thread([a] {
    Sleep(200);
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
      TOKEN_PRIVILEGES tp{1};
      LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid);
      tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
      AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
      CloseHandle(tok);
    }
    constexpr DWORD kReason = SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;
    switch (a) {
      case pad::PowerAction::PcShutdown: InitiateShutdownW(nullptr, nullptr, 0, SHUTDOWN_POWEROFF | SHUTDOWN_HYBRID, kReason); break;
      case pad::PowerAction::PcRestart: InitiateShutdownW(nullptr, nullptr, 0, SHUTDOWN_RESTART, kReason); break;
      case pad::PowerAction::PcSleep: SetSuspendState(FALSE, FALSE, FALSE); break;
      case pad::PowerAction::PcHibernate: SetSuspendState(TRUE, FALSE, FALSE); break;
      default: break;
    }
  }).detach();
}

void Controller::StartPairing() {
  if (!dongle_ || status_.dongle != DongleState::Ready) return;
  uint8_t r[4];
  net::crypto::Random(r, 4);
  std::string sym;
  for (uint8_t b : r) sym += (char)('0' + (b & 3));
  if (!dongle_->StartPairing(sym)) {
    SetStatusMsg(L"Impossible de lancer l'appairage");
    return;
  }
  status_.pad = PadState::Pairing;
  status_.pairingSymbols = Widen(core::SymbolsToText(sym));
  status_.message.clear();
  Changed();
}

void Controller::CancelPairing() {
  if (status_.pad != PadState::Pairing || !dongle_) return;
  status_.pairingSymbols.clear();
  status_.pad = dongle_->StartNormal() ? PadState::Waiting : PadState::NotPaired;
  Changed();
}

void Controller::BeginComboCapture() {
  if (status_.pad != PadState::Connected) return;
  {
    std::lock_guard l(inMutex_);
    captureUnion_ = 0;
    prevHeld_ = 0;
  }
  capture_ = true;
  shell_->ShowCapture(true);
  PlaySfx(pad::Sfx::Decide);
  Changed();
}

void Controller::CancelComboCapture() {
  if (!capture_) return;
  capture_ = false;
  shell_->ShowCapture(false);
  Changed();
}

void Controller::ResetCombo() {
  settings_.homeCombo = 0;
  settings_.Save();
  combo_ = settings_.combo();
  shell_->SetComboText(drc::ButtonsText(settings_.combo()));
  Changed();
}

void Controller::SetSounds(bool on) {
  settings_.sounds = on;
  settings_.Save();
}

bool Controller::InstallDriver() {
  int rc = usb::RunElevated(L"--install-driver");
  SetStatusMsg(rc == 0 ? L"Pilote installé" : rc < 0 ? L"Installation annulée" : L"Échec de l'installation du pilote");
  SetTimer(hwnd_, kTimerHotplug, 500, nullptr);
  return rc == 0;
}

bool Controller::UninstallDriver() {
  if (dongle_) CloseDongle(DongleState::NoDriver);
  if (worker_.joinable()) worker_.join();
  int rc = usb::RunElevated(L"--uninstall-driver");
  SetStatusMsg(rc == 0 ? L"Pilote désinstallé" : rc < 0 ? L"Désinstallation annulée" : L"Échec de la désinstallation");
  SetTimer(hwnd_, kTimerHotplug, 500, nullptr);
  return rc == 0;
}

// Plugs / unplugs the emulated Pro Controller on a worker thread (usbip
// attach takes a moment).
void Controller::SetVirtualPad(bool on) {
  // Never waits here (UI thread): usbip attach can take seconds, and once
  // hung forever, freezing the whole app. One worker applies the latest wish;
  // a call while it runs only updates the wish.
  vpadWanted_ = on;
  if (vpadBusy_.exchange(true)) return;
  if (vpadThread_.joinable()) vpadThread_.join();  // already finished (not busy)
  vpadThread_ = std::thread([this] {
    for (;;) {
      bool want = vpadWanted_;
      std::wstring err;
      if (want) {
        if (!vpad_->Plug(&err)) Log("manette virtuelle : " + usb::Narrow(err));
        else Log("manette virtuelle branchée");
      } else {
        vpad_->Unplug();
      }
      status_.vpadError = err;
      Post(kMsgVpad);
      if (want != vpadWanted_) continue;  // changed meanwhile
      vpadBusy_ = false;
      // A wish that arrived between the check and the flag is ours to apply.
      if (want == vpadWanted_ || vpadBusy_.exchange(true)) break;
    }
  });
}

void Controller::RefreshUsbIp() {
  auto c = win::DetectUsbIpClient();
  status_.usbipInstalled = c.installed;
  status_.usbipVersion = c.version;
  if (shell_) shell_->SetVirtualPadReady(c.installed);
  Changed();
}

void Controller::InstallUsbIp() {
  std::thread([this] {
    win::InstallUsbIpClient([this](const std::wstring& m) {
      status_.message = m;  // read on the UI thread at the next refresh
      Post(kMsgVpad);
    });
    Post(kMsgUsbIp);
  }).detach();
}

void Controller::PlaySfx(pad::Sfx s) {
  if (s == pad::Sfx::WaitingEnd) {  // (whatever the settings now: it may be playing)
    if (player_) player_->Stop("SE_CMN_WAITING");
    return;
  }
  if (!settings_.sounds || !player_) return;
  if (!emuPad_ && (!dongle_ || !dongle_->session().active())) return;
  if (padAsleep_) return;
  if (s == pad::Sfx::Waiting) {
    // (its notes are spaced by their wave now: rendered offline, peak 1407,
    // a ninth of a click's, settling lower after four ticks; silent 120 ms
    // after the stop; tools/sndtest "~SE_CMN_WAITING")
    player_->Loop("SE_CMN_WAITING");
    Log("sfx: SE_CMN_WAITING (loop)");
    return;
  }
  if (s == pad::Sfx::BatteryLow || s == pad::Sfx::BatteryCritical) {
    // Melodies of our own on the Wii U "attention" instrument.
    player_->Play(s == pad::Sfx::BatteryCritical ? "@BATTERY_CRITICAL" : "@BATTERY_LOW");
    Log("sfx: battery alert");
    return;
  }
  const char* name = nullptr;
  switch (s) {
    case pad::Sfx::Cursor: name = "SE_CMN_SELECT_CURSOR"; break;
    case pad::Sfx::Touch: name = "SE_CMN_SELECT_TOUCH"; break;
    case pad::Sfx::TouchCancel: name = "SE_CMN_UNSELECT"; break;
    case pad::Sfx::Decide: name = "SE_CMN_DECIDE"; break;
    case pad::Sfx::DecideApp: name = "SE_MEN_DECIDE_APP"; break;
    case pad::Sfx::Cancel: name = "SE_CMN_CANCEL"; break;
    case pad::Sfx::Error: name = "SE_CMN_ERROR"; break;
    case pad::Sfx::ToggleOn: name = "SE_CMN_CHECK_BTN"; break;
    case pad::Sfx::ToggleOff: name = "SE_CMN_CHECKOFF_BTN"; break;
    case pad::Sfx::Slider: name = "SE_MEN_RADIO_BTN"; break;
    case pad::Sfx::Popup: name = "SE_MEN_APPEAR_WINDOW"; break;
    case pad::Sfx::HomeOpen: name = "SE_HBM_APPER"; break;
    case pad::Sfx::HomeClose: name = "SE_HBM_DISAPPEAR"; break;
    case pad::Sfx::Quit: name = "SE_CMN_FINISH"; break;
    case pad::Sfx::FolderOpen: name = "SE_FOLDER_OPEN"; break;
    case pad::Sfx::FolderClose: name = "SE_FOLDER_CLOSE"; break;
    case pad::Sfx::PageScroll: name = "SE_MEN_SCROLL_ICON"; break;
    default: break;
  }
  // Activated by touch: the "_OFF" variant (no select click: the touch sound
  // already played when the finger came down).
  std::string full = name ? name : "";
  if (name && shell_ && shell_->touchActivation) {
    static const char* kWithOff[] = {"SE_CMN_DECIDE",  "SE_MEN_DECIDE_APP",   "SE_CMN_CANCEL",   "SE_CMN_CHECK_BTN",
                                     "SE_CMN_CHECKOFF_BTN", "SE_MEN_RADIO_BTN", "SE_CMN_FINISH", "SE_HBM_DISAPPEAR",
                                     "SE_FOLDER_OPEN", "SE_FOLDER_CLOSE"};
    for (const char* n : kWithOff)
      if (full == n) full += "_OFF";
  }
  if (name) player_->Play(full);
  if (name) Log(std::format("sfx: {}", full));  // diagnostics (touch investigation)
}

void Controller::SetStatusMsg(const std::wstring& m) {
  status_.message = m;
  Changed();
}

void Controller::Changed() {
  if (onStatusChanged) onStatusChanged();
}

// ------------------------------------------------------------------ Second espace

void Controller::SpaceFrame(int id, std::vector<uint8_t>&& f) {
  // As the duplicated screen's: to the pad only while it is what the pad
  // shows; kept for the shell to draw under its popups.
  const bool shown = shell_ && shell_->screenShown;
  {
    std::lock_guard l(frameMutex_);
    if (id != spaceFrameFor_) return;  // (a frame of the app shown before)
    if (!spaceSawPicture_) {
      // A window that has not drawn yet (cloaked, just started, Big
      // Picture's first frames) is captured black: its last picture, the
      // launch screen, stay until it has drawn (2 s at most).
      bool black = f.size() >= (size_t)video::kWidth * video::kHeight;
      for (size_t i = 0; black && i < (size_t)video::kWidth * video::kHeight; i += 97) black = f[i] <= 20;
      if (black && GetTickCount64() - spaceShowAt_ < 2000) return;
      spaceSawPicture_ = true;
    }
    lastScreen_ = f;
    ++screenSeq_;
    if (shown) {
      lastFrame_ = f;
      ++frameSeq_;
    }
  }
  if (dongle_ && shown) dongle_->video().PushFrame(std::move(f));
}

// The app list: the top level (folders first where the Start menu has them,
// then programs, in its order), or a folder's programs.
std::vector<pad::SpaceItem> Controller::SpaceList(const std::wstring& folder) const {
  std::vector<pad::SpaceItem> v;
  std::map<std::wstring, size_t> folders;
  for (size_t i = 0; i < catalog_.size(); ++i) {
    const auto& c = catalog_[i];
    if (!folder.empty()) {
      if (c.folder == folder) v.push_back({c.name, c.link, (int)i, {}});
      continue;
    }
    if (c.folder.empty()) {
      v.push_back({c.name, c.link, (int)i, {}});
      continue;
    }
    auto it = folders.find(c.folder);
    if (it == folders.end()) {
      folders[c.folder] = v.size();
      v.push_back({c.folder, L"", -1, {c.link}});
    } else if (v[it->second].minis.size() < 4) {
      v[it->second].minis.push_back(c.link);
    }
  }
  return v;
}

void Controller::IconLoop() {
  SetThreadDescription(GetCurrentThread(), L"space-icons");
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  for (;;) {
    std::wstring file;
    {
      std::unique_lock l(iconMutex_);
      iconCv_.wait(l, [this] { return iconStop_ || !iconQueue_.empty(); });
      if (iconStop_) break;
      file = iconQueue_.front();
      iconQueue_.pop_front();
    }
    std::vector<uint8_t> px;
    if (!space::ShellIcon(file, 64, px)) px.clear();
    bool more;
    {
      std::lock_guard l(iconMutex_);
      icons_[file] = std::move(px);
      more = !iconQueue_.empty();
    }
    // (one refresh per batch)
    if (!more && !iconPosted_.exchange(true)) Post(kMsgSpaceIcons);
  }
  CoUninitialize();
}

}  // namespace app
