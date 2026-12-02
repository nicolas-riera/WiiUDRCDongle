// Second espace host: touch, controller, keys for the shown app.
#include "space/space_host_internal.h"

namespace space {

void Host::Touch(bool down, float x, float y) {
  POINT pt{};
  bool in = cap_.MapToClient(x, y, &pt);
  std::lock_guard l(mu_);
  SharedView* v = ShownView();
  if (!v) return;
  // A dialog shown instead of the main window: its point, in the main
  // window's client coordinates (the program finds the dialog there).
  if (HWND t = cap_.target(), m = (HWND)(uintptr_t)v->sh->mainHwnd; t && m && t != m) {
    ClientToScreen(t, &pt);
    ScreenToClient(m, &pt);
  }
  if (down && !touchDown_) {
    if (!in) return;
    touchDown_ = true;
    v->Send({InputType::MouseMove, pt.x, pt.y});
    v->Send({InputType::MouseDown, pt.x, pt.y, 0});
  } else if (down) {
    if (in) v->Send({InputType::MouseMove, pt.x, pt.y});
  } else if (touchDown_) {
    touchDown_ = false;
    v->Send({InputType::MouseUp, pt.x, pt.y, 0});
  }
}

SharedView* Host::ShownView() {
  for (auto& a : apps_) {
    if (a->id != shown_ || !a->window) continue;
    for (auto& p : a->procs)
      if (p->v.sh && (HWND)(uintptr_t)p->v.sh->mainHwnd == a->window) return &p->v;
  }
  return nullptr;
}

bool Host::ShownIsBigPicture() {
  for (auto& a : apps_) {
    if (a->id != shown_ || !a->bigPicture || !a->window) continue;
    for (auto& p : a->procs)
      if (p->claim && p->v.sh && (HWND)(uintptr_t)p->v.sh->mainHwnd == a->window) return true;
  }
  return false;
}

std::set<DWORD> Host::PadPrograms() const {
  std::lock_guard l(mu_);
  std::set<DWORD> v;
  // Joined programs keep playing on the PC, except Steam's UI while Big
  // Picture is on the pad: its sound (and its audio process's) goes there
  // until Big Picture leaves it.
  for (auto& a : apps_)
    for (auto& p : a->procs)
      if ((!p->claim || (a->bigPicture && !a->closing)) && p->h && WaitForSingleObject(p->h, 0) == WAIT_TIMEOUT)
        v.insert(p->pid);
  return v;
}

bool Host::BigPictureOpen() const {
  std::lock_guard l(mu_);
  return std::any_of(apps_.begin(), apps_.end(),
                     [](auto& a) { return (a->bigPicture || a->fromBigPicture) && !a->closing; });
}

// Steam's apps (Big Picture, a game it started) once Steam has taken their
// window for the foreground one a moment ago (its controller configuration is
// theirs by then); any other once Steam cannot see the controller's input.
bool Host::ControllerToShown() {
  // (the pad's input thread: never waits, see Pad; busy: as last time)
  std::unique_lock l(mu_, std::try_to_lock);
  if (!l.owns_lock()) return toShownLogged_ == 1;
  bool r = false;
  for (auto& a : apps_) {
    if (a->id != shown_ || !a->window || a->closing) continue;
    r = a->bigPicture || a->fromBigPicture || a->steamGame ? focusSince_ && GetTickCount64() - focusSince_ > 700
                                                           : (bool)controllerSafe_;
    break;
  }
  if ((int)r != toShownLogged_) {
    toShownLogged_ = r;
    Log(std::format("space: the virtual controller {} the shown app (app {}, Steam told foreground for {} ms)",
                    r ? "reaches" : "no longer reaches", (int)shown_,
                    focusSince_ ? (long long)(GetTickCount64() - focusSince_) : -1LL));
  }
  return r;
}

void Host::WantController(bool on) {
  controllerWanted_ = on;
  if (!on) {
    std::lock_guard l(mu_);
    if (steam_ && steam_->v.sh) steam_->v.sh->muteVirtualPad = 0;
  }
  SetEvent(wake_);
}

void Host::PrepareController() {
  controllerWanted_ = true;
  const DWORD pid = FindProcess(L"steam.exe");
  std::lock_guard l(mu_);
  if (pid) {
    std::wstring err;
    if (!AttachSteam(&err) && err != steamJoinError_) {
      steamJoinError_ = err;
      Log("space: the virtual controller stays Steam's only: " + Narrow(err));
    }
  }
  controllerSafe_ = !pid || (steam_ && steam_->v.sh);
  if (steam_ && steam_->v.sh) {
    steam_->v.sh->muteVirtualPad = 1;
    // (joined for the controller only: the games it starts stay the PC's)
    steam_->v.sh->adoptChildren =
        std::any_of(apps_.begin(), apps_.end(), [](auto& a) { return (a->bigPicture || a->steamGame) && !a->closing; })
            ? 1
            : 0;
  }
  steamCheckAt_ = GetTickCount64();
}

void Host::Pad(const drc::InputState& s, bool forApp, bool keys, bool steamController) {
  using namespace drc;
  uint32_t b = forApp ? s.buttons : 0;
  PadState ps{};
  auto map = [&](uint32_t from, uint16_t to) {
    if (b & from) ps.buttons |= to;
  };
  map(BTN_UP, XINPUT_GAMEPAD_DPAD_UP);
  map(BTN_DOWN, XINPUT_GAMEPAD_DPAD_DOWN);
  map(BTN_LEFT, XINPUT_GAMEPAD_DPAD_LEFT);
  map(BTN_RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT);
  map(BTN_PLUS, XINPUT_GAMEPAD_START);
  map(BTN_MINUS, XINPUT_GAMEPAD_BACK);
  map(BTN_L3, XINPUT_GAMEPAD_LEFT_THUMB);
  map(BTN_R3, XINPUT_GAMEPAD_RIGHT_THUMB);
  map(BTN_L, XINPUT_GAMEPAD_LEFT_SHOULDER);
  map(BTN_R, XINPUT_GAMEPAD_RIGHT_SHOULDER);
  // By label, as printed on the pad (A confirms, as on the Wii U).
  map(BTN_A, XINPUT_GAMEPAD_A);
  map(BTN_B, XINPUT_GAMEPAD_B);
  map(BTN_X, XINPUT_GAMEPAD_X);
  map(BTN_Y, XINPUT_GAMEPAD_Y);
  ps.lt = (b & BTN_ZL) ? 255 : 0;
  ps.rt = (b & BTN_ZR) ? 255 : 0;
  if (forApp) {
    ps.lx = Axis(s.lx), ps.ly = Axis(s.ly), ps.rx = Axis(s.rx), ps.ry = Axis(s.ry);
  }
  // (the pad's input thread: never waits — joining Steam holds the lock up
  // to 10 s, and the pad, its input unread, left: this state is skipped,
  // the next one comes a few ms later)
  std::unique_lock l(mu_, std::try_to_lock);
  if (!l.owns_lock()) return;
  for (auto& a : apps_) {
    if (a->id != shown_) continue;
    const uint32_t connected = steamController && (a->bigPicture || a->fromBigPicture || a->steamGame) ? 2 : 1;
    for (auto& p : a->procs) {
      if (!p->v.sh) continue;
      PadState& cur = p->v.sh->pad;
      if (memcmp(&cur.buttons, &ps.buttons, sizeof(PadState) - offsetof(PadState, buttons)) != 0) {
        ps.packet = ++packet_;
        cur = ps;
      }
      p->v.sh->padConnected = connected;
      if (connected != connectedLogged_) {
        connectedLogged_ = connected;
        Log(std::format("space: app {} reads {}", a->id,
                        connected == 2 ? "the real XInput (the virtual controller through Steam)" : "the pad's emulated XInput"));
      }
    }
  }
  // Big Picture itself (not a game): its keyboard controls (arrows, Enter,
  // Escape...), repeated while held, as the Steam client reads the
  // controllers itself.
  if (!keys || !ShownIsBigPicture()) {
    prevButtons_ = keys ? b : 0;
    return;
  }
  SharedView* v = ShownView();
  if (!v) return;
  uint32_t dirs = b & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT);
  if (forApp) {  // the left stick steers too
    if (s.ly > 0.6f) dirs |= BTN_UP;
    if (s.ly < -0.6f) dirs |= BTN_DOWN;
    if (s.lx < -0.6f) dirs |= BTN_LEFT;
    if (s.lx > 0.6f) dirs |= BTN_RIGHT;
  }
  uint32_t all = (b & ~(BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) | dirs;
  static const std::pair<uint32_t, UINT> kKeys[] = {
      {BTN_UP, VK_UP},       {BTN_DOWN, VK_DOWN}, {BTN_LEFT, VK_LEFT}, {BTN_RIGHT, VK_RIGHT},
      {BTN_A, VK_RETURN},    {BTN_B, VK_ESCAPE},  {BTN_PLUS, VK_F9},   {BTN_MINUS, VK_F1},
      {BTN_L, VK_PRIOR},     {BTN_R, VK_NEXT},
  };
  ULONGLONG now = GetTickCount64();
  for (auto [btn, vk] : kKeys) {
    bool was = prevButtons_ & btn, is = all & btn;
    if (is && !was) {
      InputEvent e{InputType::KeyDown};
      e.vk = vk;
      e.ch = vk == VK_RETURN ? L'\r' : vk == VK_ESCAPE ? 0x1b : 0;
      v->Send(e);
      if (btn & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) repeatKey_ = btn, repeatAt_ = now + 400;
    } else if (!is && was) {
      InputEvent e{InputType::KeyUp};
      e.vk = vk;
      v->Send(e);
      if (repeatKey_ == btn) repeatKey_ = 0;
    } else if (is && repeatKey_ == btn && now >= repeatAt_) {
      InputEvent e{InputType::KeyDown};
      e.vk = vk;
      v->Send(e);
      repeatAt_ = now + 110;
    }
  }
  prevButtons_ = all;
}

void Host::Key(UINT vk, bool down, wchar_t ch) {
  std::lock_guard l(mu_);
  SharedView* v = ShownView();
  if (!v) return;
  InputEvent e{down ? InputType::KeyDown : InputType::KeyUp};
  e.vk = vk;
  e.ch = ch;
  v->Send(e);
}

void Host::Text(const std::wstring& s) {
  std::lock_guard l(mu_);
  SharedView* v = ShownView();
  if (!v) return;
  for (wchar_t c : s) {
    InputEvent e{InputType::Char};
    e.ch = c;
    v->Send(e);
  }
}

}  // namespace space
