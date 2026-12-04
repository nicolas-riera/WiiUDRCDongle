// The app controller: set-up (the shell host), shutdown, display clock.
#include "app/controller_internal.h"

namespace app {

// Camera / mic in use: a green dot at the top right of a captured picture
// (the duplicated screen, a Second espace app), as the pad's own screens show.
void DrawPrivacyDot(std::vector<uint8_t>& f) {
  if (f.size() != video::kI420Size) return;
  const int cx = video::kWidth - 7, cy = 7, r = 4;  // one dot for camera and microphone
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
}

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
    bi.healthPct = st.healthPct;
    for (int f = 0; f < 5; ++f) bi.share[f] = st.share[f];
    bi.fastSessions = st.fastSessions;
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
  h.saveVirtualPad = [this](int kind) {
    settings_.virtualPad = kind;
    settings_.Save();
    vpadKind_ = kind;
    Log(kind ? "manette virtuelle : Xbox 360 choisie" : "manette virtuelle : Switch Pro choisie");
    if (vpadWanted_) SetVirtualPad(true);  // (the other one unplugged, this one plugged)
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
    if (r != pad::Mode::Duplicate && r != pad::Mode::Extend) StopDuplicate();
    if (r != pad::Mode::Extend && !extendGdi_.empty()) {  // Second écran left: its screen off
      const std::wstring e = win::vdd::SetActive(false);
      Log("second screen: off" + (e.empty() ? std::string() : ": " + usb::Narrow(e)));
      extendGdi_.clear();
    }
    // (Second espace: plugged from the start, for every app: games outside
    // Steam, the web; Steam is joined first, see space::Host::PrepareController)
    spaceActive_ = r == pad::Mode::Space;  // (its apps keep running otherwise: closed only when quit)
    if (space_) {
      space_->WantController(spaceActive_);
      steamJoinsSeen_ = space_->SteamJoins();
    }
    SetVirtualPad(r == pad::Mode::Controller ||
                  ((r == pad::Mode::Duplicate || r == pad::Mode::Extend) && duplicating_) ||
                  r == pad::Mode::Space);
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
  h.extendScreen = [this](std::wstring* why) -> int {
    if (!win::vdd::Installed()) {
      *why = L"Installe d'abord le pilote d'écran virtuel : paramètres de l'appli sur le PC, onglet Système.";
      return -1;
    }
    std::wstring gdi;
    if (std::wstring e = win::vdd::SetActive(true, &gdi); !e.empty() || gdi.empty()) {
      *why = e.empty() ? L"L'écran virtuel n'est pas apparu." : e;
      Log("second screen: " + usb::Narrow(*why));
      return -1;
    }
    // (Windows lists the new monitor a moment after the change)
    for (int tries = 0; tries < 30; ++tries) {
      monitors_ = win::ListMonitors();
      for (int i = 0; i < (int)monitors_.size(); ++i) {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof mi;
        if (GetMonitorInfoW(monitors_[i].handle, &mi) && !_wcsicmp(mi.szDevice, gdi.c_str())) {
          extendGdi_ = gdi;
          Log(std::format("second screen: on, {}", usb::Narrow(gdi)));
          return i;
        }
      }
      Sleep(100);
    }
    win::vdd::SetActive(false);
    *why = L"L'écran virtuel n'est pas apparu.";
    return -1;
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
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    const bool extend = !extendGdi_.empty() && GetMonitorInfoW(monitors_[i].handle, &mi) && !_wcsicmp(mi.szDevice, extendGdi_.c_str());
    dupExtend_ = extend;
    if (extend) {
      // Second écran: a screen more. The PC keeps its sound; what is sent to
      // "CABLE Input" (a speaker of its own, picked per app in Windows) plays
      // on the pad.
      if (pcAudio_) {
        pcAudio_->Stop();
        pcAudio_->SetDevice(L"CABLE Input");
        pcAudio_->Start();
      }
    } else if (!emuPad_) {  // (the emulator plays on the PC: no PC sound rerouting)
      pcAudio_->Stop();
      pcAudio_->SetDevice(L"");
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
      if (shell_->privacyDots && shown) DrawPrivacyDot(f);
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
    for (auto& a : space_->Apps()) {
      v.push_back({a.id, a.name, a.icon, a.window, a.bigPicture, a.minimized, a.more, a.splash, a.fromBigPicture});
      for (auto& w : a.windows) v.back().windows.push_back({(uint64_t)(uintptr_t)w.h, w.title});
      v.back().shownWin = (uint64_t)(uintptr_t)a.hwnd;
    }
    return v;
  };
  h.spaceChooseWindow = [this](int id, uint64_t win) {
    if (space_) space_->Choose(id, (HWND)(uintptr_t)win);
  };
  h.spaceWindowThumbs = [this](int id) {
    std::map<uint64_t, std::vector<uint8_t>> v;
    if (space_)
      for (auto& [hw, px] : space_->Thumbs(id, pad::ScreenChoice::kThumbW, pad::ScreenChoice::kThumbH))
        v[(uint64_t)(uintptr_t)hw] = std::move(px);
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
  h.typeKey = [this](UINT vk, bool down, wchar_t ch) { TypeKey(vk, down, ch); };
  h.stickCalibrated = [this](const pad::StickCal& c) {
    if (!dongle_ || emuPad_) return;
    drc::StickCalibration::Manual m;
    m.stick = c.stick;
    std::copy(std::begin(c.center), std::end(c.center), m.center);
    std::copy(std::begin(c.travel), std::end(c.travel), m.travel);
    std::copy(std::begin(c.gate), std::end(c.gate), m.gate);
    dongle_->session().sticks.SetManual(m);
  };
  h.stickHasManual = [this](int stick) { return dongle_ && !emuPad_ && dongle_->session().sticks.HasManual(stick); };
  h.stickReset = [this](int stick) {
    if (dongle_ && !emuPad_) dongle_->session().sticks.ResetManual(stick);
  };
  h.spaceCloseAll = [this] {
    Log("space: closing all its apps");
    if (space_) space_->CloseAll(false);
  };
  shell_ = std::make_unique<pad::Shell>(std::move(h));
  space_ = std::make_unique<space::Host>([this](const std::string& s) { Log(s); }, Settings::Dir() / L"space-apps.txt");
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
  pro_ = std::make_unique<win::SwitchPro>();
  x360_ = std::make_unique<win::X360Pad>();
  vpadKind_ = settings_.virtualPad;
  for (win::VirtualPad* vp : {static_cast<win::VirtualPad*>(pro_.get()), static_cast<win::VirtualPad*>(x360_.get())})
    vp->onRumble = [this](bool on) {
      rumble_ = on;
      if (dongle_ && dongle_->session().active()) dongle_->session().SetVibration(on);
    };
  RefreshUsbIp();
  // Second écran's monitor left on by an earlier run that ended in the mode: off.
  status_.vddInstalled = win::vdd::Installed();
  if (status_.vddInstalled && win::vdd::Active()) Log("second screen: left on by an earlier run, turned off: " + usb::Narrow(win::vdd::SetActive(false)));
  soundsPath_ = assets.menuSounds;  // (loaded when a pad connects)
  homeSoundPaths_ = assets.homeSounds;
  shell_->SetBrightness(settings_.brightness);
  shell_->SetSounds(settings_.sounds);
  shell_->SetSensorBar(settings_.sensorBar);
  shell_->SetVirtualPadKind(settings_.virtualPad);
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
  if (pro_) pro_->Unplug();
  if (x360_) x360_->Unplug();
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

}  // namespace app
