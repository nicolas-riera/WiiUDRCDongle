// Pad input: buttons, touch, sticks, the virtual controller.
#include "app/controller_internal.h"

namespace app {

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
          // (only waking up needs a clear movement). Not on the charger: a
          // pad lying there (a table touched, a cable pulled) never went to
          // sleep; a clear movement still counts (below).
          if (!still && !padPlugged_ && now - lastUsePost_ >= 1000) {
            lastUsePost_ = now;
            inEvents_.push_back({kMotionInUseRequest, held, false, 0, 0, false});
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
      // The keyboard combination: only where the keyboard opens (a game in
      // the controller mode keeps those buttons).
      const bool kbWhere = padMode_ == (int)pad::Mode::Duplicate || padMode_ == (int)pad::Mode::Extend ||
                           padMode_ == (int)pad::Mode::Space;
      if (!kbLatched_ && kbWhere && (held & kKeyboardCombo) == kKeyboardCombo) {
        kbLatched_ = true;
        inEvents_.push_back({kKeyboardRequest, held, false, 0, 0, false});
        post = true;
      } else if (kbLatched_ && !(held & kKeyboardCombo)) {
        kbLatched_ = false;
      }
      const uint32_t latchedMask = (comboLatched_ ? combo : 0) | (kbLatched_ ? kKeyboardCombo : 0);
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
        // (not while a joystick test shows them: they are what is tested)
        const bool stickTest = shell_ && shell_->stickTestShown;
        if (!stickTest) {
          axis(s.lx, drc::BTN_LEFT, drc::BTN_RIGHT);
          axis(s.ly, drc::BTN_DOWN, drc::BTN_UP);
        }
        // The sticks themselves too (the battery graph scrolls in proportion;
        // the joystick test draws them, every reading).
        {
          const float v[4] = {s.lx, s.ly, s.rx, s.ry};
          const bool click[2] = {(held & drc::BTN_L3) != 0, (held & drc::BTN_R3) != 0};
          std::lock_guard sl(stickMutex_);
          bool changed = click[0] != sticks_.click[0] || click[1] != sticks_.click[1];
          for (int i = 0; i < 4; ++i) {
            changed = changed || std::abs(v[i] - sticks_.v[i]) > (stickTest ? 0.002f : 0.03f) ||
                      (stickTest && s.rawSticks[i] != sticks_.raw[i]);
          }
          if (changed) {
            for (int i = 0; i < 4; ++i) sticks_.v[i] = v[i], sticks_.raw[i] = s.rawSticks[i];
            sticks_.click[0] = click[0];
            sticks_.click[1] = click[1];
            if (!stickPosted_.exchange(true)) PostMessageW(hwnd_, kMsgStick, 0, 0);
          }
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
        // While in contact: on the duplicated screen (or a Second espace
        // app) every position change is passed on (it follows the finger
        // exactly); the menus only need moves of a few pixels. Nothing before
        // the press counts.
        const bool onScreen = duplicating_ || (spaceActive_ && shell_->screenShown);
        const float mx = onScreen ? 0.f : 0.006f, my = onScreen ? 0.f : 0.01f;
        bool touchChanged = touched != prevTouch_ ||
                            (touched && s.touched && (std::abs(s.touchX - prevTx_) > mx || std::abs(s.touchY - prevTy_) > my));
        // Windows drops an injected contact that stops getting updates, so a
        // held finger is repeated every 50 ms. (Second espace too: Remote
        // Desktop sends the finger on as touch, and the remote PC dropped a
        // still one: only quick moves got through.)
        ULONGLONG nowTouch = GetTickCount64();
        if (onScreen && touched && nowTouch - lastTouchSent_ >= 50) touchChanged = true;
        if (touchChanged) lastTouchSent_ = nowTouch;
        float tx = s.touched ? s.touchX : prevTx_, ty = s.touched ? s.touchY : prevTy_;
        if ((pressed && !latchedMask) || touchChanged) {
          inEvents_.push_back({latchedMask ? 0 : pressed, held, touched, tx, ty, touchChanged});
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
      const bool vpadOn = vpadWanted_ && Vpad() && Vpad()->plugged();
      bool toShown = false;
      if (space_) space_->SetPadFocus(spaceActive_ && padIn && !(shell_ && shell_->sleeping));
      if (spaceActive_ && space_) {
        toShown = space_->ControllerToShown();
        space_->Pad(sIn, padIn && !latchedMask, !vpadOn, vpadOn && toShown);
      }
      if (pro_ && !gyroCalSet_ && dongle_ && dongle_->session().device().valid) {
        const auto& d = dongle_->session().device();
        pro_->SetGyroCalibration(d.gyroZero, d.gyroRot);
        gyroCalSet_ = true;
        Log(std::format("gyroscope calibration: zero {} {} {}, one turn a second {} {} {}", d.gyroZero[0], d.gyroZero[1],
                        d.gyroZero[2], d.gyroRot[0], d.gyroRot[1], d.gyroRot[2]));
      }
      if (gyroCalSet_ && dongle_) {
        // Diagnostics: each rotation of the pad (any axis past 40 deg/s, until
        // 0.4 s still) logged as the degrees turned around each of its axes.
        static double deg[3], pre[3], peak;  // (pre: since the pad was last still, the movement's slow start)
        static int64_t lastUs, moveStartUs, stillSinceUs;
        static bool moving;
        static int samples;
        const int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        const auto& d = dongle_->session().device();
        const double dt = lastUs ? std::min<int64_t>(nowUs - lastUs, 50000) / 1e6 : 0;
        lastUs = nowUs;
        double fastest = 0;
        double dps[3];
        for (int i = 0; i < 3; ++i) {
          dps[i] = win::SwitchPro::GyroDps(s.gyro[i], d.gyroZero[i], d.gyroRot[i]);
          fastest = std::max(fastest, std::abs(dps[i]));
        }
        if (!moving && fastest > 40) {
          moving = true;
          for (int i = 0; i < 3; ++i) deg[i] = pre[i];
          peak = 0;
          samples = 0;
          moveStartUs = stillSinceUs = nowUs;
          Log(std::format("gyro: movement starts, accelerometer {} {} {}", s.accel[0], s.accel[1], s.accel[2]));
        }
        if (!moving) {
          if (fastest < 8) pre[0] = pre[1] = pre[2] = 0;
          else
            for (int i = 0; i < 3; ++i) pre[i] += dps[i] * dt;
        }
        if (moving) {
          for (int i = 0; i < 3; ++i) deg[i] += dps[i] * dt;
          peak = std::max(peak, fastest);
          ++samples;
          if (fastest > 15) stillSinceUs = nowUs;
          else if (nowUs - stillSinceUs > 400000) {
            moving = false;
            Log(std::format("gyro: movement over {} ms: pad axis 0 {:+.0f} deg, 1 {:+.0f} deg, 2 {:+.0f} deg "
                            "(peak {:.0f} deg/s, {} samples), accelerometer now {} {} {}",
                            (nowUs - moveStartUs) / 1000, deg[0], deg[1], deg[2], peak, samples, s.accel[0], s.accel[1],
                            s.accel[2]));
          }
        }
      }
      if (win::VirtualPad* vp = vpadWanted_ ? Vpad() : nullptr) {
        // (Second espace: the shown app's, once Steam cannot drive the PC's
        // mouse with it: see space::Host::ControllerToShown)
        if (!(shell_ && shell_->padInput) || (spaceActive_ && !toShown)) {
          // The home menu or a popup has the buttons: the virtual controller
          // sees everything released.
          drc::InputState n = s;
          n.buttons = 0;
          n.lx = n.ly = n.rx = n.ry = 0;
          vp->Update(n, 0);
        } else {
          vp->Update(sIn, latchedMask);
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
    if (e.pressed == kKeyboardRequest) {
      shell_->ToggleKeyboard();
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
    if (e.pressed == kMotionInUseRequest) {
      shell_->NoteInUse("motion");
      continue;
    }
    if (e.pressed == kInUseRequest) {
      shell_->NoteInUse("held input");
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

// The on-screen keyboard's keys: to the app shown (Second espace), or to the
// PC on the duplicated screen (its foreground window, as its own keyboard
// would: characters as Unicode, whatever the PC's layout).
void Controller::TypeKey(UINT vk, bool down, wchar_t ch) {
  if (spaceActive_ && space_) {
    space_->Key(vk, down, ch);
    return;
  }
  if (!duplicating_) return;
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  if (ch && ch != L'\r') {
    in.ki.wScan = ch;
    in.ki.dwFlags = KEYEVENTF_UNICODE | (down ? 0 : KEYEVENTF_KEYUP);
  } else {
    const bool ext = vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_DELETE;
    in.ki.wVk = (WORD)vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (ext ? KEYEVENTF_EXTENDEDKEY : 0);
  }
  SendInput(1, &in, sizeof in);
}

// ------------------------------------------------------------------ actions

}  // namespace app
