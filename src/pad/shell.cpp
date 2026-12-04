// The GamePad shell: life cycle, status, rendering.
#include "pad/shell_internal.h"

namespace pad {

Shell::Shell(Host host) : host_(std::move(host)) {
  clock0_ = NowMs();
  lastActivity_ = clock0_;
}

bool Shell::EnsureTarget() {
  if (rt_) return true;
  if (!bitmap_ && FAILED(Wic()->CreateBitmap(video::kWidth, video::kHeight, GUID_WICPixelFormat32bppPBGRA,
                                             WICBitmapCacheOnDemand, bitmap_.GetAddressOf())))
    return false;
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
  if (FAILED(D2D()->CreateWicBitmapRenderTarget(bitmap_.Get(), props, rt_.GetAddressOf()))) return false;
  rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  return true;
}

void Shell::ReleaseTarget() {
  ReleaseBackground();
  popOut_.Reset();
  snap_.Reset();
  sleepSnap_.Reset();
  screenUnder_.Reset();
  screenUnderSeq_ = 0;
  screenThumbs_.clear();
  spaceIcons_.clear();
  waitFrames_.clear();
  zoomBg_.Reset();
  blurFx_.Reset();
  liveBlurFx_.Reset();
  dot_[0].Reset(), dot_[1].Reset();
  userPic_.Reset();
  userPicPath_.clear();  // (reloaded with the next target)
  std::vector<Particle>().swap(particles_);
  rt_.Reset();
  bitmap_.Reset();
}

Shell::~Shell() = default;

void Shell::Start(bool fresh, Mode resume, bool sleep) {
  connected_ = true;
  EnsureTarget();
  capture_ = false;
  pressed_ = -1;
  touchDown_ = false;
  toast_.clear();
  asleep_ = false;
  sleeping = false;
  lastActivity_ = NowMs();
  displayOff_ = false;
  wakeBarUntil_ = 0;
  const Mode wasRunning = running_;  // what ran before the pad left
  dupStreaming_ = picking_ = false;
  if (running_ != Mode::Menu) {
    running_ = Mode::Menu;
    if (host_.runningChanged) host_.runningChanged(Mode::Menu);
  }
  // Back soon after leaving (a forced reconnection takes ~130 ms, a radio
  // drop a few seconds): what ran runs again, the same screen duplicated
  // (not the screen picker), the same mode on screen.
  if (!fresh && wasRunning == Mode::Controller) {
    SetRunning(Mode::Controller);
  } else if (!fresh && wasRunning == Mode::Duplicate && !dupNameRaw_.empty() && host_.listScreens) {
    screens_ = host_.listScreens();
    int index = -1;
    for (int i = 0; i < (int)screens_.size(); ++i)
      if (screens_[i].name == dupNameRaw_ && (index < 0 || i == dupIndex_)) index = i;
    if (index >= 0) StartDuplicate(index);
  } else if (!fresh && wasRunning == Mode::Extend && host_.extendScreen) {
    std::wstring why;
    if (const int index = host_.extendScreen(&why); index >= 0) StartExtend(index);
  }
  // The Second espace's apps kept running while the pad was away.
  spaceRuns_ = host_.spaceRunning ? host_.spaceRunning() : std::vector<SpaceRun>{};
  if (!spaceRuns_.empty() && running_ == Mode::Menu) {
    SetRunning(Mode::Space);
    if (fresh) spacePicking_ = true;
  }
  SetSpaceWaiting(0);
  Mode start = startMode_ == Mode::Menu || available_[(int)startMode_] ? startMode_ : Mode::Menu;
  // A pad just turned on starts on the first tile, not where the last
  // connection left the cursor (often the Settings button).
  if (fresh) focus_ = kTileController;
  SetMode(fresh ? start : resume);
  // PC locked: straight to sleep; unlocking wakes it unless it was to sleep anyway.
  if (pcLocked_) {
    wakeOnUnlock_ = !sleep;
    sleep = true;
  }
  transPending_ = false;  // (the last frame is from the previous connection)
  transAt_ = 0;
  ApplyBacklight();  // (no fade: the controller mode dims at once)
  barShown_ = true, barFrom_ = 0, barChangeAt_ = 0;  // (no slide on a new connection)
  if (sleep) {
    sleepSnap_.Reset();
    asleep_ = true;
    sleeping = true;
    sleepAt_ = NowMs() - 10000;  // (nothing to fade from)
    ApplyBacklight();
    if (host_.sleepChanged) host_.sleepChanged(true);
  }
  Render();
}

void Shell::Disconnected() {
  connected_ = false;
  displayOff_ = false;
  popOutAt_ = 0;
  asleep_ = false;
  sleeping = false;
  transAt_ = 0;
  transPending_ = false;
  zoomAt_ = 0;
  menuOutAt_ = 0;
  switchAt_ = 0;
  switchSnap_.Reset();
  sleepPendingAt_ = 0;
  confirm_.reset();
  // No pad: nothing of the pad's picture is kept (rebuilt at the next connection).
  ReleaseTarget();
  if (host_.setThumbsLive) host_.setThumbsLive(false);
  UpdateAnimating();
}

bool Shell::AutoSleepScreen() const {
  if (running_ != Mode::Menu) return false;  // a mode is open: never by itself
  return mode_ == Mode::Menu || mode_ == Mode::Settings || (mode_ == Mode::Extend && !ScreenStreaming()) || mode_ == Mode::Space ||
         (mode_ == Mode::Duplicate && !dupStreaming_);
}

void Shell::Snapshot(ComPtr<ID2D1Bitmap>& into) {
  if (!rt_) return;
  if (!into)
    rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight},
                      D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                      into.GetAddressOf());
  if (into) into->CopyFromRenderTarget(nullptr, rt_.Get(), nullptr);
}

void Shell::Sleep() {
  if (asleep_ || (capture_ && !pcLocked_) || sleepPendingAt_) return;
  if (kb_.open) kb_.open = false, kb_.closeAt = 0;  // (gone at once, no slide)
  if (Popup() && connected_) {
    // The popups (power menu...) fade away first, then the screen goes to
    // sleep without them (Tick).
    BeginPopupClose();
    if (powerMenu_) focus_ = powerReturnFocus_;
    graph_ = false;
    winPick_ = 0;
    stickTest_ = 0;
    stickTestShown = false;
    cal_ = {};
    confirm_.reset();
    powerMenu_ = false;
    capture_ = false;
    sleepPendingAt_ = NowMs() + kPopOutMs + 20;
    ApplyBacklight();
    Render();
    return;
  }
  // What was on screen blurs away into the always-on display.
  sleepSnap_.Reset();
  if (ShowingScreen()) {
    std::vector<uint8_t> i420, bgra;
    uint64_t seq = 0;
    if (rt_ && host_.lastScreen && host_.lastScreen(i420, seq) && i420.size() == video::kI420Size) {
      video::I420ToBgra(i420.data(), bgra);
      rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bgra.data(), video::kWidth * 4,
                        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                        sleepSnap_.GetAddressOf());
    }
  } else {
    Snapshot(sleepSnap_);
  }
  // The status bar is in that picture: no slide (back at once on waking).
  barShown_ = false, barFrom_ = -kBarH - 1, barChangeAt_ = 0;
  wakeBarUntil_ = 0;
  popOut_.Reset();
  popOutAt_ = 0;
  graph_ = false;
  winPick_ = 0;
  stickTest_ = 0;
  stickTestShown = false;
  cal_ = {};
  confirm_.reset();
  powerMenu_ = false;
  asleep_ = true;
  sleeping = true;
  sleepAt_ = NowMs();
  pressed_ = -1;
  aodFrom_ = backlightNow_;
  aodLevel_ = backlightNow_;  // (no command until the first step down)
  ApplyBacklight();
  if (host_.sleepChanged) host_.sleepChanged(true);
  Render();
}

void Shell::SetPcLocked(bool locked) {
  if (locked == pcLocked_) return;
  pcLocked_ = locked;
  lockChangeAt_ = NowMs();
  if (!connected_) {
    wakeOnUnlock_ = false;
    return;
  }
  if (locked) {
    wakeOnUnlock_ = !asleep_;
    if (!asleep_) {
      if (capture_) BeginPopupClose(), capture_ = false, captureHeld_ = 0;
      Sleep();
    } else {
      Render();
    }
    return;
  }
  bool wake = wakeOnUnlock_ && asleep_;
  wakeOnUnlock_ = false;
  if (wake) WakeScreen();
  else if (asleep_) Render();
}

void Shell::SetPrivacy(bool camera, bool mic) {
  int64_t now = NowMs();
  const int64_t settle = 260 + 2000 + 420;  // grow + hold + shrink
  bool dotWas = (cam_.on && now - cam_.at >= settle) || (mic_.on && now - mic_.at >= settle);
  // Turned off while its popup is up: the popup fades out from where it is.
  // Asleep (AOD): no popup, only the corner dot, fading in.
  auto set = [&](Indicator& i, bool on) {
    if (on == i.on) return;
    int64_t up = i.on && now - i.at < settle ? now - i.at : -1;
    if (asleep_) {
      i = {on, on ? now - settle : now, -1};
      return;
    }
    i = {on, now, up};
  };
  set(cam_, camera);
  set(mic_, mic);
  if (asleep_ && !dotWas && (camera || mic)) dotOnAt_ = now;
  if (dotWas && !camera && !mic) dotOffAt_ = now;
  if (camera || mic) dotOffAt_ = 0;
  privacyDots = (camera ? 1 : 0) | (mic ? 2 : 0);
  UpdateAnimating();
  Render();
}

bool Shell::SpaceRevealing() const { return spaceRevealAt_ && NowMs() - spaceRevealAt_ < kRevealMs; }

bool Shell::OverlayAnimating() const {
  int64_t now = NowMs();
  if (SpaceRevealing() || winHoldAt_) return true;
  auto busy = [&](const Indicator& i) {
    return i.at && (i.on ? now - i.at < kIndGrowMs + kIndHoldMs + kIndShrinkMs : now - i.at < kIndFadeMs);
  };
  bool barMoving = (barOffset_ > -kBarH - 1 && barOffset_ < 0) || (barChangeAt_ && now - barChangeAt_ < kBarSlideMs + 50);
  return connected_ && (busy(cam_) || busy(mic_) || (battAlertAt_ && now - battAlertAt_ < kAlertMs) || barMoving ||
                        (dotOffAt_ && now - dotOffAt_ < kIndFadeMs) || (dotOnAt_ && now - dotOnAt_ < kIndFadeMs) || wakeBarUntil_ || popOutAt_ || zoomAt_ ||
                        (menuInAt_ && now - menuInAt_ < 400) || (menuOutAt_ && now - menuOutAt_ < kMenuOutMs + 60) || switchAt_ ||
                        titleFading_ || spaceSnapAt_ || chipsMoving_);
}

void Shell::UserActivity() {
  lastActivity_ = NowMs();
  activityWhy_ = "activity";
  WakeScreen();
}

void Shell::SetStatus(const Status& s) {
  bool same = s.userName == status_.userName && s.userPicture == status_.userPicture && s.pcName == status_.pcName &&
              s.signalBars == status_.signalBars && s.rssi == status_.rssi && s.batteryPct == status_.batteryPct &&
              s.charging == status_.charging && s.batteryFull == status_.batteryFull &&
              s.batteryMinutes == status_.batteryMinutes && s.chargeMinutes == status_.chargeMinutes &&
              s.batteryAlert == status_.batteryAlert;
  // Low / critical battery: a popup (and a chime) when it gets worse.
  if (s.batteryAlert > status_.batteryAlert && s.batteryAlert > 0 && connected_ && !asleep_) {
    battAlert_ = s.batteryAlert;
    battAlertAt_ = NowMs();
    host_.sound(s.batteryAlert >= 2 ? Sfx::BatteryCritical : Sfx::BatteryLow);
    // In the controller mode / on the duplicated screen the status bar comes
    // with it (the battery is there), backlight up meanwhile.
    if (Barless()) {
      wakeBarUntil_ = std::max(wakeBarUntil_, battAlertAt_ + kAlertMs - 300);
      ApplyBacklight();
    }
  }
  if (s.batteryAlert == 0) battAlertAt_ = 0;
  bool plugged = s.charging || s.batteryFull;
  const bool unplugged = Plugged() && !plugged;
  if (plugged != Plugged()) lastActivity_ = NowMs(), activityWhy_ = "charger";  // (plugged / unplugged: handled)
  status_ = s;
  // Taken off the charger (or the charging stand): the pad is picked up,
  // it wakes from sleep (not while the PC is locked).
  if (unplugged && connected_ && asleep_ && !pcLocked_) {
    UserActivity();
    return;
  }
  if (!same) Render();  // (the controller mode shows the battery too)
}

void Shell::SetBrightness(int level) {
  brightness_ = level;
  if (mode_ == Mode::Settings) Render();
}

void Shell::SetComboText(const std::wstring& s) {
  combo_ = s;
  Render();
}

void Shell::SetModeAvailable(Mode m, bool available) { available_[(int)m] = available; }

void Shell::GoHome() {
  if (capture_) return;
  if (WakeScreen()) return;
  graph_ = false;
  winPick_ = 0;
  stickTest_ = 0;
  stickTestShown = false;
  cal_ = {};
  confirm_.reset();
  powerMenu_ = false;
  // In the home menu over a running mode, the combination closes it again
  // (as "Resume" does).
  if (mode_ == Mode::Menu && running_ != Mode::Menu && !Popup()) {
    Activate(kRunResume);
    return;
  }
  if (mode_ != Mode::Menu) host_.sound(running_ != Mode::Menu ? Sfx::HomeOpen : Sfx::Cancel);
  bool fromScreen = ScreenStreaming();
  if (mode_ == Mode::Controller || fromScreen) menuInAt_ = NowMs();
  zoomAt_ = 0;
  zoomBg_.Reset();
  SetMode(Mode::Menu);
  // (the last frame drawn is not the duplicated screen: no cross-fade from it)
  if (fromScreen) transPending_ = false;
  Render();
}

void Shell::SetMode(Mode m) {
  if (m != mode_) BeginTransition();
  mode_ = m;
  pressed_ = -1;
  toast_.clear();  // ("coming soon"...) belongs to the screen it was shown on
  // The controller mode keeps the backlight at its minimum (screen "off").
  ApplyBacklight();
  if (m == Mode::Menu) focus_ = running_ != Mode::Menu ? kRunResume : std::min(focus_, 4);
  picking_ = false;
  if (m == Mode::Controller) SetRunning(Mode::Controller);
  if (m == Mode::Duplicate && !(dupStreaming_ && running_ == Mode::Duplicate)) {
    // Not duplicating yet: pick a screen.
    picking_ = true;
    screenThumbs_.clear();
    screens_ = host_.listScreens ? host_.listScreens() : std::vector<ScreenChoice>{};
    focus_ = screens_.empty() ? kBack : kScreen0;
    if (host_.setThumbsLive) host_.setThumbsLive(screens_.size() > 1);
    if (screens_.size() == 1) StartDuplicate(0);  // nothing to choose
  } else if (host_.setThumbsLive) {
    host_.setThumbsLive(false);
  }
  if (m == Mode::Extend && extendIndex_ >= 0) {
    StartExtend(extendIndex_);
    extendIndex_ = -1;
  }
  if (m == Mode::Space) {
    if (spacePicking_ || !spaceApp_) {
      spacePicking_ = true;
      SpaceLoad();
      spaceRuns_ = host_.spaceRunning ? host_.spaceRunning() : std::vector<SpaceRun>{};
      focus_ = spaceItems_.empty() ? (int)kSpaceBP : (int)kSpaceTile0;
    }
    if (host_.spaceShow) host_.spaceShow(spaceApp_);
  }
  if (m == Mode::Settings) {
    focus_ = kBright1 + brightness_ - 1;
    scroll_ = scrollTarget_ = scrollVel_ = 0;
    if (host_.batteryInfo) graphInfo_ = host_.batteryInfo();
  }
  host_.modeChanged(m);
}

// ------------------------------------------------------------------ input

void Shell::Tick() {
  if (!connected_) return;
  int64_t now = NowMs();
  if (spaceLostAt_ && now - spaceLostAt_ >= 3000) SpaceChanged();  // (no window came back)
  if (spaceWaitReturn_ && spaceWaiting_ && now - spaceWaitAt_ > 120000) SpaceChanged();  // (still none)
  if (winPick_ && now - winThumbAt_ > 400) Render();  // (the windows' pictures, live)
  bool dirty = animating_, toastGone = false;
  if (!toast_.empty() && now >= toastUntil_) {
    toast_.clear();
    dirty = toastGone = true;
  }
  if (showPctUntil_ && now >= showPctUntil_) {
    showPctUntil_ = 0;
    dirty = true;
  }
  if (status_.charging && (int)(now / kAnimMs % 5) != animPhase_) dirty = true;
  SYSTEMTIME t;
  GetLocalTime(&t);
  if (t.wMinute != lastMinute_) dirty = true;
  // 3 min without input in the menus: sleep. Asleep on battery for 5 min:
  // the pad turns off (plugged in, charging or full, it stays asleep).
  // Idle in the home menu (no mode open): sleep. On battery, no input for
  // the set time, whatever is shown (menu, mode, asleep): the pad turns off.
  // Plugged in (charging or full) it never turns itself off.
  const int64_t sleepMs = autoSleepMin_ * 60000LL, offMs = autoOffMin_ * 60000LL;
  if (offMs && !Plugged() && !capture_ && now - lastActivity_ >= offMs) {
    lastActivity_ = now;  // (once)
    if (!asleep_ || aod_) FadeToBlack(450);  // (the picture fades out first)
    if (host_.powerAction) host_.powerAction(PowerAction::PadOff);
    return;
  }
  if (sleepPendingAt_ && now >= sleepPendingAt_) {
    sleepPendingAt_ = 0;
    Sleep();
    return;
  }
  if (sleepMs && !asleep_ && !capture_ && AutoSleepScreen() && now - lastActivity_ >= sleepMs) {
    Sleep();
    return;
  }
  if (asleep_) {
    // The AOD animates slowly: ~20 frames per second is plenty (and costs
    // the pad's decoder and radio less) once the blur-out is done. Without
    // it: the picture fades to black, then the LCD is turned off.
    if (aod_) {
      if (now - sleepAt_ < 2600 || now - aodDrawn_ >= (running_ == Mode::Menu ? 33 : 50)) Render();
      else ScheduleWake();
    } else if (now - sleepAt_ < kSleepFadeMs + 120) {
      Render();
    } else {
      if (!displayOff_) {
        displayOff_ = true;
        if (host_.setDisplay) host_.setDisplay(false);
      }
      UpdateAnimating();
      ScheduleWake();
    }
    return;
  }
  // Woken in the controller mode / on the duplicated screen: the status bar
  // goes once it has slid away (then the backlight dims again).
  if (wakeBarUntil_ && now >= wakeBarUntil_ + kBarSlideMs + 60) {
    wakeBarUntil_ = 0;
    ApplyBacklight();
    dirty = true;
  }
  // The controller mode only redraws for what it shows: popups, toasts.
  static bool overlayWas = false;
  bool overlay = OverlayAnimating();
  if (overlay || overlayWas) dirty = true;  // (one more frame once it ends)
  bool overlayEnded = overlayWas && !overlay;
  overlayWas = overlay;
  if (dirty && (mode_ != Mode::Controller || capture_ || Popup() || toastGone || transAt_ || overlay || overlayEnded)) Render();
  else ScheduleWake();
}

void Shell::ScheduleWake() {
  int64_t now = NowMs(), next = INT64_MAX;
  if (!toast_.empty()) next = std::min(next, toastUntil_);
  if (showPctUntil_) next = std::min(next, showPctUntil_);
  if (status_.charging && (mode_ != Mode::Controller || capture_)) next = std::min(next, (now / kAnimMs + 1) * kAnimMs);
  if (autoSleepMin_ && !asleep_ && AutoSleepScreen()) next = std::min(next, lastActivity_ + autoSleepMin_ * 60000LL);
  if (autoOffMin_ && !Plugged()) next = std::min(next, lastActivity_ + autoOffMin_ * 60000LL);
  if (asleep_) next = std::min(next, now + 1000);  // clock
  if (sleepPendingAt_) next = std::min(next, sleepPendingAt_);
  if (next != INT64_MAX) host_.wakeIn((int)std::max<int64_t>(10, next - now));
}

bool Shell::SaveSnapshot(const std::wstring& path) {
  if (!bitmap_) return false;
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(Wic()->CreateStream(stream.GetAddressOf())) ||
      FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
      FAILED(Wic()->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) ||
      FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
      FAILED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr)) || FAILED(frame->Initialize(nullptr)) ||
      FAILED(frame->WriteSource(bitmap_.Get(), nullptr)) || FAILED(frame->Commit()) || FAILED(enc->Commit()))
    return false;
  return true;
}

// ------------------------------------------------------------------ drawing

void Shell::Render() {
  // The keyboard goes with the screen it types into (home menu, app closed).
  if (kb_.open && !(ScreenStreaming() || SpaceShowing()))
    kb_.open = false, kb_.closeAt = 0;
  screenShown = ShowingScreen();
  popupShown = Popup();
  padInput = !asleep_ && !Popup() && running_ != Mode::Menu && mode_ == running_ &&
             (running_ == Mode::Controller || (dupStreaming_ && !picking_) || SpaceShowing());
  if (!rt_ || !connected_) return;  // no pad: nothing to draw
  if (ShowingScreen()) {
    // The duplicated screen is on the pad: draw nothing over it. After a
    // popup, put the last screen frame back.
    if (coveredScreen_ && host_.repeatScreen) host_.repeatScreen();
    coveredScreen_ = false;
    screenUnder_.Reset();
    screenUnderSeq_ = 0;
    ReleaseBackground();
    menuWasDrawn_ = false;
    ScheduleWake();
    UpdateAnimating();
    return;
  }
  SpaceRevealIfReady();
  StepWindowHold();
  if (ScreenStreaming() || SpaceShowing()) coveredScreen_ = true;
  if (transPending_) {
    transPending_ = false;
    Snapshot(snap_);
    transAt_ = NowMs();
  }
  StepAnim();
  ++renders;
  LARGE_INTEGER q0, q1, q2, qf;
  QueryPerformanceFrequency(&qf);
  QueryPerformanceCounter(&q0);
  rt_->BeginDraw();
  bgDrawn_ = false;
  {
    Canvas c(rt_.Get());
    Draw(c);
  }
  bool ok = SUCCEEDED(rt_->EndDraw());
  // The floating icons are only kept while they are shown.
  if (!bgDrawn_) ReleaseBackground();
  // Nor the duplicated screen's copy, when nothing shows it.
  if (!dupStreaming_) screenUnder_.Reset(), screenUnderSeq_ = 0;
  ScheduleWake();
  UpdateAnimating();
  if (!ok) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  lastMinute_ = t.wMinute;

  WICRect all{0, 0, video::kWidth, video::kHeight};
  ComPtr<IWICBitmapLock> lock;
  if (FAILED(bitmap_->Lock(&all, WICBitmapLockRead, lock.GetAddressOf()))) return;
  UINT stride = 0, size = 0;
  BYTE* data = nullptr;
  lock->GetStride(&stride);
  lock->GetDataPointer(&size, &data);
  QueryPerformanceCounter(&q1);
  std::vector<uint8_t> i420;
  video::BgraToI420(data, (int)stride, i420);
  lock.Reset();
  QueryPerformanceCounter(&q2);
  renderUs += (q1.QuadPart - q0.QuadPart) * 1000000 / qf.QuadPart;
  convertUs += (q2.QuadPart - q1.QuadPart) * 1000000 / qf.QuadPart;
  host_.pushFrame(std::move(i420));
}

void Shell::Draw(Canvas& c) {
  curSeen_ = false;
  menuPrev_ = menuWasDrawn_;
  menuWasDrawn_ = false;
  barWanted_ = false;
  // Status bar slide (time based): down when a scene starts drawing it, up
  // when it stops.
  auto barPos = [this] {
    const float hidden = -kBarH - 1, target = barShown_ ? 0.f : hidden;
    float t = barChangeAt_ ? std::clamp((NowMs() - barChangeAt_) / (float)kBarSlideMs, 0.f, 1.f) : 1.f;
    return barFrom_ + (target - barFrom_) * EaseOut(t);
  };
  barOffset_ = barPos();
  DrawScene(c);
  if (barWanted_ != barShown_) {
    if (!barWanted_ && (zoomAt_ || transAt_ || transPending_)) {
      // Into a mode without it through a zoom / cross-fade: the bar is in
      // the picture going away (covered or faded with it), no slide on top.
      barShown_ = false, barFrom_ = -kBarH - 1, barChangeAt_ = 0;
      barOffset_ = barFrom_;
    } else {
      barFrom_ = barOffset_;
      barShown_ = barWanted_;
      barChangeAt_ = NowMs();
    }
  }
  if (zoomAt_ && NowMs() - zoomAt_ >= kZoomMs) {
    zoomAt_ = 0;
    zoomBg_.Reset();
    ApplyBacklight();
  }
  // Closing popups: fade out (the power menu slides back down) over the live
  // screen; the dim behind fades with them unless another popup stays.
  if (popOutAt_) {
    float k = (NowMs() - popOutAt_) / (float)kPopOutMs;
    if (k >= 1 || !popOut_) {
      popOutAt_ = 0;
      popOut_.Reset();
    } else {
      float e = EaseOut(k);
      if (!Popup()) {
        c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.45f * (1 - e)));
        if (barWanted_) DrawStatusBarAt(c);  // (not dimmed)
      } else if (popOutDim_ > 0) {  // its dim over the popup staying
        c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, popOutDim_ * (1 - e)));
        if (barWanted_) DrawStatusBarAt(c);
      }
      D2D1_POINT_2F ctr{kW / 2, kH / 2};
      rt_->SetTransform(popOutSlide_ ? D2D1::Matrix3x2F::Translation(0, 30 * e)
                                     : D2D1::Matrix3x2F::Scale(1 - 0.04f * e, 1 - 0.04f * e, ctr));
      c.Bitmap(popOut_.Get(), {0, 0, kW, kH}, 1 - e);
      rt_->SetTransform(D2D1::IdentityMatrix());
    }
  }
  DrawCursor(c);
  // A message: over everything, the cursor too.
  if (!toast_.empty() && !asleep_) DrawToast(c, toast_, toastAt_, toastUntil_);
  // Transition: the previous frame fades out over this one.
  bool trans = false;
  if (transAt_) {
    float k = TransProgress();
    if (k >= 1 || !snap_) {
      transAt_ = 0;
      transMs_ = 0;
      transForward_ = false;
      snap_.Reset();  // (never shown again by mistake)
      if (mode_ == Mode::Controller) ApplyBacklight();  // (bright until the fade is done)
    } else {
      float e = EaseOut(k);
      if (transForward_) {  // the old picture grows a little as it goes (moving past)
        float s = 1 + 0.05f * e;
        rt_->SetTransform(D2D1::Matrix3x2F::Scale(s, s, {kW / 2, kH / 2}));
      }
      c.Bitmap(snap_.Get(), {0, 0, kW, kH}, 1 - e), trans = true;
      rt_->SetTransform(D2D1::IdentityMatrix());
    }
  }
  // Leaving, or sliding in during a cross-fade: drawn over it, so the slide shows.
  bool sliding = barChangeAt_ && NowMs() - barChangeAt_ < kBarSlideMs;
  if (!barWanted_ || (trans && sliding)) DrawStatusBarAt(c);
  if (!asleep_) DrawBatteryAlert(c);
  DrawIndicators(c);
  if (fadeAt_) c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, std::clamp((NowMs() - fadeAt_) / (float)fadeMs_, 0.f, 1.f)));
}

void Shell::FadeToBlack(int ms) {
  fadeAt_ = NowMs();
  fadeMs_ = std::max(ms, 1);
  host_.sound(Sfx::Cancel);
  if (ShowingScreen()) coveredScreen_ = true;
  // Drawn here, frame by frame: the PC is about to shut down, no time for
  // the event loop. (A duplicated screen fades from its last frame.)
  while (NowMs() - fadeAt_ < fadeMs_ + 80) {
    Render();
    ::Sleep(16);
  }
  fadeAt_ = 0;
}

void Shell::DrawScene(Canvas& c) {
  if (asleep_) {
    if (aod_) {
      DrawAod(c);
    } else {  // fades to black (then the LCD goes off)
      c.Clear(pal::kBlack);
      float t = (float)(NowMs() - sleepAt_) / kSleepFadeMs;
      if (sleepSnap_ && t < 1) {
        float a = 1 - t * t * (3 - 2 * t);
        c.Bitmap(sleepSnap_.Get(), {0, 0, kW, kH}, a);
      } else {
        sleepSnap_.Reset();
      }
    }
    return;
  }
  if (mode_ == Mode::Controller && !capture_) {
    if (PushZoom()) {
      c.Fill({0, 0, kW, kH}, pal::kBlack);
      DrawController(c);
      PopZoom();
    } else if (transForward_ && transAt_) {  // resumed: comes in from slightly smaller
      float s = 0.96f + 0.04f * EaseOut(TransProgress());
      c.Fill({0, 0, kW, kH}, pal::kBlack);
      rt_->SetTransform(D2D1::Matrix3x2F::Scale(s, s, {kW / 2, kH / 2}));
      DrawController(c);
      rt_->SetTransform(D2D1::IdentityMatrix());
    } else {
      DrawController(c);
    }
    if (wakeBarUntil_ && NowMs() < wakeBarUntil_) DrawStatusBar(c);
    if (powerMenu_) DrawPowerMenu(c);
    if (confirm_) DrawConfirm(c);
    return;
  }
  if (ScreenStreaming() || SpaceShowing()) {
    // Under a popup (or an indicator, or the status bar after waking): the
    // duplicated screen stays visible and live, the captured frames reach
    // the pad only through these frames meanwhile.
    float out = menuOutAt_ ? (NowMs() - menuOutAt_) / (float)kMenuOutMs : 1.f;
    if (out >= 1) menuOutAt_ = 0;
    if (switchAt_) {
      DrawScreenSwitch(c);
    } else if (out < 1) {  // resumed: the home menu fades away (and grows a little)
      float e = EaseOut(out);
      DrawLiveScreen(c, true, 1 - e);
      c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.35f * (1 - e)));
      float s = 1 + 0.03f * e;
      rt_->SetTransform(D2D1::Matrix3x2F::Scale(s, s, {kW / 2, kH / 2}));
      rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                           D2D1::IdentityMatrix(), 1 - e),
                     nullptr);
      DrawMenu(c);
      rt_->PopLayer();
      rt_->SetTransform(D2D1::IdentityMatrix());
      curSeen_ = false;
    } else if (winHoldAt_ && zoomBg_) {  // (the window before, until the next one has drawn)
      c.Bitmap(zoomBg_.Get(), {0, 0, kW, kH});
    } else if (SpaceRevealing() && zoomBg_) {  // the launch screen (or a closed app) fading into the app
      // (the app comes in from blurred to sharp)
      float e = EaseOut((NowMs() - spaceRevealAt_) / (float)kRevealMs);
      DrawLiveScreen(c, false, 1 - e);
      c.Bitmap(zoomBg_.Get(), {0, 0, kW, kH}, 1 - e);
    } else if (PushZoom()) {
      DrawLiveScreen(c, false);
      PopZoom();
    } else {
      if (spaceRevealAt_) spaceRevealAt_ = 0, zoomBg_.Reset();
      DrawLiveScreen(c);
    }
    if (KbVisible()) DrawKeyboard(c);
    const bool popup = capture_ || powerMenu_ || confirm_ || graph_ || stickTest_ || winPick_;  // (the keyboard leaves the bar away)
    if (popup || (wakeBarUntil_ && NowMs() < wakeBarUntil_)) DrawStatusBar(c);
  } else {
    // Behind the menus: what runs (the duplicated screen, live), else the
    // Wii U Menu's floating icons.
    float in = menuInAt_ ? EaseOut((NowMs() - menuInAt_) / 300.f) : 1.f;
    if (in >= 1) menuInAt_ = 0;
    liveBehind_ = (dupStreaming_ && IsDup(running_)) || (running_ == Mode::Space && spaceApp_);
    if (liveBehind_) {
      DrawLiveScreen(c, true, in);  // lightly blurred: the menu's text stays readable
      c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.35f * in));
    } else {
      DrawBackground(c);
    }
    if (in < 1) {  // settles in: from slightly bigger, fading in
      float s = 1.04f - 0.04f * in;
      rt_->SetTransform(D2D1::Matrix3x2F::Scale(s, s, {kW / 2, kH / 2}));
      rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                           D2D1::IdentityMatrix(), in),
                     nullptr);
    }
    switch (mode_) {
      case Mode::Menu: DrawMenu(c); break;
      case Mode::Settings: DrawSettings(c); break;
      case Mode::Duplicate: DrawScreenPicker(c); break;
      case Mode::Space: DrawSpace(c); break;
      default: DrawPlaceholder(c); break;
    }
    if (in < 1) {
      rt_->PopLayer();
      rt_->SetTransform(D2D1::IdentityMatrix());
      curSeen_ = false;  // (the cursor comes with the settled menu)
    }
    DrawStatusBar(c);
  }
  if (!debugLabel_.empty()) {
    D2D1_RECT_F r{150, 60, kW - 150, 110};
    c.Fill(r, pal::Rgb(0x000000, 0.85f), 8);
    c.Text(debugLabel_, r, 30, pal::Rgb(0xffff40), Align::Center);
  }
  if (graph_) DrawBatteryGraph(c);
  if (winPick_) DrawWindowPicker(c);
  if (stickTest_) DrawStickTest(c);
  if (powerMenu_) DrawPowerMenu(c);
  if (confirm_) DrawConfirm(c);
  if (capture_) DrawCapture(c);
}

}  // namespace pad
