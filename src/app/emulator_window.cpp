#include "app/emulator_window.h"

#include "app/tray.h"
#include "drc/input.h"
#include "video/convert.h"
#include "video/h264_encoder.h"

#include <mmsystem.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <format>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "xinput.lib")

namespace app {

using namespace ui;

namespace {
constexpr wchar_t kClass[] = L"WiiUDRCDongle.Emulator";
constexpr UINT_PTR kTimer = 1;
// Layout units (the GamePad screen is 854x480 of them).
constexpr float kLW = 1260, kLH = 700;
constexpr D2D1_RECT_F kBody{20, 44, 1240, 650};
constexpr D2D1_RECT_F kScreen{203, 92, 203 + 854, 92 + 480};
constexpr D2D1_POINT_2F kLStick{108, 196}, kRStick{1152, 196}, kDpad{108, 392}, kAbxy{1152, 392};
constexpr float kStickR = 48, kStickTravel = 18;

enum MenuId {
  kMenuPower = 101,
  kMenuBatt0 = 201,  // + index in kBattLevels
  kMenuCharging = 210,
  kMenuFull = 211,
  kMenuScale0 = 301,  // + index in kScales
  kMenuHelp = 401,
  kMenuCamera = 501,
  kMenuMic = 502,
};
constexpr int kBattLevels[] = {100, 75, 50, 25, 10, 3};
constexpr float kScales[] = {0.5f, 0.75f, 1.f, 1.25f};

struct Btn {
  uint32_t mask;  // drc::Button, 0 = POWER
  D2D1_POINT_2F c;
  float r;
  const wchar_t* label;
};
const Btn kButtons[] = {
    {drc::BTN_X, {kAbxy.x, kAbxy.y - 46}, 22, L"X"},
    {drc::BTN_A, {kAbxy.x + 46, kAbxy.y}, 22, L"A"},
    {drc::BTN_B, {kAbxy.x, kAbxy.y + 46}, 22, L"B"},
    {drc::BTN_Y, {kAbxy.x - 46, kAbxy.y}, 22, L"Y"},
    {drc::BTN_PLUS, {1190, 512}, 15, L"+"},
    {drc::BTN_MINUS, {1190, 560}, 15, L"−"},
    {drc::BTN_HOME, {630, 614}, 18, L"⌂"},
    {drc::BTN_TV, {808, 614}, 13, L"TV"},
    {0, {868, 614}, 13, L"⏻"},
};
struct Shoulder {
  uint32_t mask;
  D2D1_RECT_F r;
  const wchar_t* label;
};
const Shoulder kShoulders[] = {
    {drc::BTN_ZL, {60, 4, 210, 50}, L"ZL"},
    {drc::BTN_L, {220, 16, 390, 50}, L"L"},
    {drc::BTN_ZR, {1050, 4, 1200, 50}, L"ZR"},
    {drc::BTN_R, {870, 16, 1040, 50}, L"R"},
};
struct DpadArm {
  uint32_t mask;
  D2D1_RECT_F r;
};
const DpadArm kDpadArms[] = {
    {drc::BTN_UP, {kDpad.x - 17, kDpad.y - 56, kDpad.x + 17, kDpad.y - 17}},
    {drc::BTN_DOWN, {kDpad.x - 17, kDpad.y + 17, kDpad.x + 17, kDpad.y + 56}},
    {drc::BTN_LEFT, {kDpad.x - 56, kDpad.y - 17, kDpad.x - 17, kDpad.y + 17}},
    {drc::BTN_RIGHT, {kDpad.x + 17, kDpad.y - 17, kDpad.x + 56, kDpad.y + 17}},
};

bool InRect(D2D1_RECT_F r, D2D1_POINT_2F p) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; }
float Dist(D2D1_POINT_2F a, D2D1_POINT_2F b) { return std::hypot(a.x - b.x, a.y - b.y); }

const wchar_t kHelp[] =
    L"Souris : écran tactile (clic gauche), boutons et sticks dessinés (cliquer-glisser).\n\n"
    L"Clavier (positions QWERTY, valables aussi en AZERTY) :\n"
    L"  Flèches : croix directionnelle\n"
    L"  L / K / I / J (ou Entrée / Retour arrière) : A / B / X / Y\n"
    L"  W A S D (Z Q S D en AZERTY) : stick gauche ;  pavé num. 8 4 2 6 : stick droit\n"
    L"  Q / E (A / E en AZERTY) : L / R ;  1 / 3 : ZL / ZR ;  C / V : clic des sticks\n"
    L"  [ / ] (^ / $ en AZERTY) ou pavé num. − / + : − / +\n"
    L"  H : HOME ;  P : POWER (maintenir 1 s : menu) ;  T : TV\n\n"
    L"Manette Xbox (XInput) : boutons à la même place que sur le GamePad,\n"
    L"  Back / Start : − / +, Back + Start : HOME.\n\n"
    L"Le menu GamePad règle la batterie simulée et allume / éteint le GamePad.\n"
    L"Les actions sur le PC (éteindre, redémarrer...) sont seulement simulées.";
}  // namespace

EmulatorWindow::EmulatorWindow(Controller& ctl) : ctl_(ctl) {
  WNDCLASSW wc{};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = Tray::MakeIcon(32, false, false);
  wc.lpszClassName = kClass;
  RegisterClassW(&wc);
}

EmulatorWindow::~EmulatorWindow() { Close(); }

LRESULT CALLBACK EmulatorWindow::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) {
    auto* self = (EmulatorWindow*)((CREATESTRUCTW*)l)->lpCreateParams;
    self->hwnd_ = h;
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
  }
  auto* self = (EmulatorWindow*)GetWindowLongPtrW(h, GWLP_USERDATA);
  return self ? self->Handle(m, w, l) : DefWindowProcW(h, m, w, l);
}

void EmulatorWindow::Show() {
  if (!hwnd_) {
    // Fit the screen: at most 100 %, at most 85 % of the work area.
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    float dpi = (float)GetDpiForSystem();
    float waW = (wa.right - wa.left) * 96.f / dpi, waH = (wa.bottom - wa.top) * 96.f / dpi;
    scale_ = std::min({1.f, waW * 0.85f / kLW, waH * 0.85f / kLH});
    HMENU bar = CreateMenu();
    CreateWindowExW(0, kClass, L"Émulateur de GamePad", WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
                    CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, bar, GetModuleHandleW(nullptr), this);
    BuildMenu();
    SetScale(scale_);
    stop_ = false;
    inputThread_ = std::thread(&EmulatorWindow::InputThread, this);
    audioThread_ = std::thread(&EmulatorWindow::AudioThread, this);
    SetTimer(hwnd_, kTimer, 16, nullptr);
    ctl_.SetEmulator(true);
  }
  ShowWindow(hwnd_, IsIconic(hwnd_) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(hwnd_);
  seq_ = 0;
}

void EmulatorWindow::Close() {
  if (!hwnd_) return;
  stop_ = true;
  if (inputThread_.joinable()) inputThread_.join();
  if (audioThread_.joinable()) audioThread_.join();
  ctl_.SetEmulator(false);
  HWND h = hwnd_;
  hwnd_ = nullptr;
  rt_.Reset();
  screen_.Reset();
  DestroyWindow(h);
}

void EmulatorWindow::SetScale(float s) {
  scale_ = s;
  UINT dpi = GetDpiForWindow(hwnd_);
  RECT r{0, 0, (LONG)std::lround(kLW * s * dpi / 96), (LONG)std::lround(kLH * s * dpi / 96)};
  DWORD style = (DWORD)GetWindowLongPtrW(hwnd_, GWL_STYLE);
  AdjustWindowRectExForDpi(&r, style, TRUE, 0, dpi);
  SetWindowPos(hwnd_, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
  BuildMenu();
}

void EmulatorWindow::BuildMenu() {
  HMENU bar = GetMenu(hwnd_);
  while (GetMenuItemCount(bar) > 0) DeleteMenu(bar, 0, MF_BYPOSITION);
  auto power = ctl_.emulatorPower();
  HMENU pad = CreatePopupMenu();
  AppendMenuW(pad, MF_STRING | (ctl_.emulatedPadOn() ? MF_CHECKED : 0), kMenuPower, L"Allumé");
  AppendMenuW(pad, MF_SEPARATOR, 0, nullptr);
  HMENU batt = CreatePopupMenu();
  for (int i = 0; i < (int)std::size(kBattLevels); ++i)
    AppendMenuW(batt, MF_STRING | (power.pct == kBattLevels[i] ? MF_CHECKED : 0), kMenuBatt0 + i,
                std::format(L"{} %", kBattLevels[i]).c_str());
  AppendMenuW(pad, MF_POPUP, (UINT_PTR)batt, L"Batterie");
  AppendMenuW(pad, MF_STRING | (power.charging ? MF_CHECKED : 0), kMenuCharging, L"Branché au chargeur");
  AppendMenuW(pad, MF_STRING | (power.full ? MF_CHECKED : 0) | (power.charging ? 0 : MF_GRAYED), kMenuFull,
              L"Charge terminée");
  AppendMenuW(bar, MF_POPUP, (UINT_PTR)pad, L"GamePad");
  HMENU view = CreatePopupMenu();
  for (int i = 0; i < (int)std::size(kScales); ++i)
    AppendMenuW(view, MF_STRING | (std::abs(scale_ - kScales[i]) < 0.01f ? MF_CHECKED : 0), kMenuScale0 + i,
                std::format(L"Taille {} %", (int)(kScales[i] * 100)).c_str());
  AppendMenuW(bar, MF_POPUP, (UINT_PTR)view, L"Affichage");
  HMENU ind = CreatePopupMenu();
  AppendMenuW(ind, MF_STRING | (ctl_.cameraInUse() ? MF_CHECKED : 0), kMenuCamera, L"Caméra utilisée");
  AppendMenuW(ind, MF_STRING | (ctl_.micInUse() ? MF_CHECKED : 0), kMenuMic, L"Micro utilisé");
  AppendMenuW(bar, MF_POPUP, (UINT_PTR)ind, L"Indicateurs");
  AppendMenuW(bar, MF_STRING, kMenuHelp, L"Commandes");
  DrawMenuBar(hwnd_);
}

void EmulatorWindow::OnCommand(int id) {
  auto p = ctl_.emulatorPower();
  if (id == kMenuPower) {
    ctl_.SetEmulatedPadOn(!ctl_.emulatedPadOn());
  } else if (id >= kMenuBatt0 && id < kMenuBatt0 + (int)std::size(kBattLevels)) {
    p.pct = kBattLevels[id - kMenuBatt0];
    p.full = false;
    ctl_.SetEmulatorPower(p);
  } else if (id == kMenuCharging) {
    p.charging = !p.charging;
    if (!p.charging) p.full = false;
    ctl_.SetEmulatorPower(p);
  } else if (id == kMenuFull) {
    p.full = !p.full;
    if (p.full) p.pct = 100;
    ctl_.SetEmulatorPower(p);
  } else if (id >= kMenuScale0 && id < kMenuScale0 + (int)std::size(kScales)) {
    SetScale(kScales[id - kMenuScale0]);
  } else if (id == kMenuCamera) {
    ctl_.SetPrivacy(!ctl_.cameraInUse(), ctl_.micInUse());
  } else if (id == kMenuMic) {
    ctl_.SetPrivacy(ctl_.cameraInUse(), !ctl_.micInUse());
  } else if (id == kMenuHelp) {
    MessageBoxW(hwnd_, kHelp, L"Commandes de l'émulateur", MB_OK | MB_ICONINFORMATION);
  }
  BuildMenu();
}

D2D1_POINT_2F EmulatorWindow::ToLayout(LPARAM l) const {
  float dip = 96.f / (float)GetDpiForWindow(hwnd_);
  return {(short)LOWORD(l) * dip / scale_, (short)HIWORD(l) * dip / scale_};
}

void EmulatorWindow::MouseDown(D2D1_POINT_2F p) {
  SetCapture(hwnd_);
  std::lock_guard l(inMutex_);
  if (InRect(kScreen, p)) {
    drag_ = Drag::Touch;
    touch_ = true;
    touchX_ = (p.x - kScreen.left) / 854.f;
    touchY_ = (p.y - kScreen.top) / 480.f;
    return;
  }
  if (Dist(p, kLStick) < kStickR || Dist(p, kRStick) < kStickR) {
    drag_ = Dist(p, kLStick) < kStickR ? Drag::LStick : Drag::RStick;
    stickOrigin_ = p;
    return;
  }
  for (auto& b : kButtons)
    if (Dist(p, b.c) < b.r + 4) {
      drag_ = Drag::Button;
      if (b.mask) mouseButtons_ = b.mask;
      else mousePower_ = true;
      return;
    }
  for (auto& s : kShoulders)
    if (InRect(s.r, p)) {
      drag_ = Drag::Button;
      mouseButtons_ = s.mask;
      return;
    }
  for (auto& a : kDpadArms)
    if (InRect(a.r, p)) {
      drag_ = Drag::Button;
      mouseButtons_ = a.mask;
      return;
    }
}

void EmulatorWindow::MouseMove(D2D1_POINT_2F p) {
  std::lock_guard l(inMutex_);
  if (drag_ == Drag::Touch) {
    touchX_ = std::clamp((p.x - kScreen.left) / 854.f, 0.f, 1.f);
    touchY_ = std::clamp((p.y - kScreen.top) / 480.f, 0.f, 1.f);
  } else if (drag_ == Drag::LStick || drag_ == Drag::RStick) {
    float dx = (p.x - stickOrigin_.x) / 40.f, dy = -(p.y - stickOrigin_.y) / 40.f;
    float len = std::hypot(dx, dy);
    if (len > 1) dx /= len, dy /= len;
    int o = drag_ == Drag::LStick ? 0 : 2;
    mouseStick_[o] = dx;
    mouseStick_[o + 1] = dy;
  }
}

void EmulatorWindow::MouseUp() {
  ReleaseCapture();
  std::lock_guard l(inMutex_);
  drag_ = Drag::None;
  touch_ = false;
  mouseButtons_ = 0;
  mousePower_ = false;
  for (float& v : mouseStick_) v = 0;
}

void EmulatorWindow::Key(UINT vk, UINT scan, bool down) {
  uint32_t btn = 0, dir = 0;
  bool power = false;
  switch (vk) {
    case VK_UP: btn = drc::BTN_UP; break;
    case VK_DOWN: btn = drc::BTN_DOWN; break;
    case VK_LEFT: btn = drc::BTN_LEFT; break;
    case VK_RIGHT: btn = drc::BTN_RIGHT; break;
    case VK_RETURN: btn = drc::BTN_A; break;
    case VK_BACK:
    case VK_ESCAPE: btn = drc::BTN_B; break;
    case VK_ADD: btn = drc::BTN_PLUS; break;
    case VK_SUBTRACT: btn = drc::BTN_MINUS; break;
    case VK_NUMPAD8: dir = 1 << 4; break;
    case VK_NUMPAD2: dir = 1 << 5; break;
    case VK_NUMPAD4: dir = 1 << 6; break;
    case VK_NUMPAD6: dir = 1 << 7; break;
    default:
      switch (scan) {  // physical positions (QWERTY names)
        case 0x11: dir = 1 << 0; break;  // W
        case 0x1F: dir = 1 << 1; break;  // S
        case 0x1E: dir = 1 << 2; break;  // A
        case 0x20: dir = 1 << 3; break;  // D
        case 0x26: btn = drc::BTN_A; break;  // L
        case 0x25: btn = drc::BTN_B; break;  // K
        case 0x17: btn = drc::BTN_X; break;  // I
        case 0x24: btn = drc::BTN_Y; break;  // J
        case 0x10: btn = drc::BTN_L; break;  // Q
        case 0x12: btn = drc::BTN_R; break;  // E
        case 0x02: btn = drc::BTN_ZL; break;  // 1
        case 0x04: btn = drc::BTN_ZR; break;  // 3
        case 0x2E: btn = drc::BTN_L3; break;  // C
        case 0x2F: btn = drc::BTN_R3; break;  // V
        case 0x23: btn = drc::BTN_HOME; break;  // H
        case 0x14: btn = drc::BTN_TV; break;  // T
        case 0x1A: btn = drc::BTN_MINUS; break;  // [
        case 0x1B: btn = drc::BTN_PLUS; break;  // ]
        case 0x19: power = true; break;  // P
      }
  }
  std::lock_guard l(inMutex_);
  if (btn) keyButtons_ = down ? keyButtons_ | btn : keyButtons_ & ~btn;
  if (dir) keyDirs_ = down ? keyDirs_ | dir : keyDirs_ & ~dir;
  if (power) keyPower_ = down;
}

// Input reports at the pad's rate (~180 per second): the controller's input
// logic (touch debouncing, POWER hold, stick navigation) runs as with the pad.
void EmulatorWindow::InputThread() {
  SetThreadDescription(GetCurrentThread(), L"emulator-input");
  timeBeginPeriod(1);
  int xi = -1;  // XInput slot in use
  ULONGLONG nextScan = 0;
  uint16_t seq = 0;
  while (!stop_) {
    // XInput: a disconnected slot is slow to query, so only rescan every 2 s.
    uint32_t padBtn = 0;
    float padStick[4]{};
    ULONGLONG now = GetTickCount64();
    if (xi < 0 && now >= nextScan) {
      nextScan = now + 2000;
      for (DWORD i = 0; i < XUSER_MAX_COUNT && xi < 0; ++i) {
        XINPUT_STATE st;
        if (XInputGetState(i, &st) == ERROR_SUCCESS) xi = (int)i;
      }
    }
    if (xi >= 0) {
      XINPUT_STATE st;
      if (XInputGetState((DWORD)xi, &st) != ERROR_SUCCESS) {
        xi = -1;
      } else {
        const auto& g = st.Gamepad;
        auto on = [&](WORD m) { return (g.wButtons & m) != 0; };
        // Same positions as on the GamePad (Xbox A = bottom = B...).
        if (on(XINPUT_GAMEPAD_A)) padBtn |= drc::BTN_B;
        if (on(XINPUT_GAMEPAD_B)) padBtn |= drc::BTN_A;
        if (on(XINPUT_GAMEPAD_X)) padBtn |= drc::BTN_Y;
        if (on(XINPUT_GAMEPAD_Y)) padBtn |= drc::BTN_X;
        if (on(XINPUT_GAMEPAD_LEFT_SHOULDER)) padBtn |= drc::BTN_L;
        if (on(XINPUT_GAMEPAD_RIGHT_SHOULDER)) padBtn |= drc::BTN_R;
        if (g.bLeftTrigger > 128) padBtn |= drc::BTN_ZL;
        if (g.bRightTrigger > 128) padBtn |= drc::BTN_ZR;
        if (on(XINPUT_GAMEPAD_DPAD_UP)) padBtn |= drc::BTN_UP;
        if (on(XINPUT_GAMEPAD_DPAD_DOWN)) padBtn |= drc::BTN_DOWN;
        if (on(XINPUT_GAMEPAD_DPAD_LEFT)) padBtn |= drc::BTN_LEFT;
        if (on(XINPUT_GAMEPAD_DPAD_RIGHT)) padBtn |= drc::BTN_RIGHT;
        if (on(XINPUT_GAMEPAD_LEFT_THUMB)) padBtn |= drc::BTN_L3;
        if (on(XINPUT_GAMEPAD_RIGHT_THUMB)) padBtn |= drc::BTN_R3;
        bool back = on(XINPUT_GAMEPAD_BACK), start = on(XINPUT_GAMEPAD_START);
        if (back && start) padBtn |= drc::BTN_HOME;
        else if (back) padBtn |= drc::BTN_MINUS;
        else if (start) padBtn |= drc::BTN_PLUS;
        auto axis = [](SHORT v) {
          float f = v / 32767.f;
          return std::abs(f) < 0.15f ? 0.f : std::clamp(f, -1.f, 1.f);
        };
        padStick[0] = axis(g.sThumbLX);
        padStick[1] = axis(g.sThumbLY);
        padStick[2] = axis(g.sThumbRX);
        padStick[3] = axis(g.sThumbRY);
      }
    }
    drc::InputState s{};
    {
      std::lock_guard l(inMutex_);
      xinput_ = xi >= 0;
      padButtons_ = padBtn;
      std::copy(padStick, padStick + 4, padStick_);
      keyStick_[0] = (float)(((keyDirs_ >> 3) & 1) - ((keyDirs_ >> 2) & 1));
      keyStick_[1] = (float)((keyDirs_ & 1) - ((keyDirs_ >> 1) & 1));
      keyStick_[2] = (float)(((keyDirs_ >> 7) & 1) - ((keyDirs_ >> 6) & 1));
      keyStick_[3] = (float)(((keyDirs_ >> 4) & 1) - ((keyDirs_ >> 5) & 1));
      s.buttons = keyButtons_ | mouseButtons_ | padButtons_;
      float* st[] = {&s.lx, &s.ly, &s.rx, &s.ry};
      for (int i = 0; i < 4; ++i) *st[i] = std::clamp(keyStick_[i] + mouseStick_[i] + padStick_[i], -1.f, 1.f);
      s.touched = touch_;
      s.touchX = touchX_;
      s.touchY = touchY_;
      if (keyPower_ || mousePower_) s.power |= drc::PWR_BUTTON;
    }
    s.seq = seq++;
    s.touchPressure = s.touched ? 2000 : 0;
    s.volume = 200;
    s.batteryLevel = 5;
    ctl_.EmulatorInput(s);
    Sleep(5);
  }
  timeEndPeriod(1);
}

// GamePad sounds, played on the PC (48 kHz stereo, 10 ms blocks).
void EmulatorWindow::AudioThread() {
  SetThreadDescription(GetCurrentThread(), L"emulator-audio");
  constexpr int kFrames = 480, kBufs = 4;
  WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
  HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HWAVEOUT wo = nullptr;
  if (waveOutOpen(&wo, WAVE_MAPPER, &fmt, (DWORD_PTR)ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
    CloseHandle(ev);
    return;
  }
  std::vector<int16_t> data(kFrames * 2 * kBufs);
  WAVEHDR hdr[kBufs]{};
  for (int i = 0; i < kBufs; ++i) {
    hdr[i].lpData = (LPSTR)(data.data() + i * kFrames * 2);
    hdr[i].dwBufferLength = kFrames * 4;
    waveOutPrepareHeader(wo, &hdr[i], sizeof(WAVEHDR));
    hdr[i].dwFlags |= WHDR_DONE;
  }
  while (!stop_) {
    for (auto& h : hdr) {
      if (!(h.dwFlags & WHDR_DONE)) continue;
      auto* pcm = (int16_t*)h.lpData;
      if (!ctl_.PullEmulatorAudio(pcm, kFrames)) memset(pcm, 0, kFrames * 4);
      h.dwFlags &= ~WHDR_DONE;
      waveOutWrite(wo, &h, sizeof(WAVEHDR));
    }
    WaitForSingleObject(ev, 20);
  }
  waveOutReset(wo);
  for (auto& h : hdr) waveOutUnprepareHeader(wo, &h, sizeof(WAVEHDR));
  waveOutClose(wo);
  CloseHandle(ev);
}

LRESULT EmulatorWindow::Handle(UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_CLOSE:
      Close();
      return 0;
    case WM_COMMAND:
      OnCommand(LOWORD(w));
      return 0;
    case WM_INITMENUPOPUP:
      return 0;
    case WM_TIMER:
      if (ctl_.LastFrame(i420_, seq_)) {
        video::I420ToBgra(i420_.data(), bgra_);
        fresh_ = true;
      }
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    case WM_LBUTTONDOWN:
      MouseDown(ToLayout(l));
      return 0;
    case WM_MOUSEMOVE:
      if (drag_ != Drag::None) MouseMove(ToLayout(l));
      return 0;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
      if (drag_ != Drag::None) MouseUp();
      return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
      Key((UINT)w, (l >> 16) & 0xff, m == WM_KEYDOWN);
      return 0;
    case WM_KILLFOCUS: {
      std::lock_guard g(inMutex_);
      keyButtons_ = keyDirs_ = 0;
      keyPower_ = false;
      return 0;
    }
    case WM_DPICHANGED:
      rt_.Reset();
      screen_.Reset();
      fresh_ = !bgra_.empty();
      SetScale(scale_);
      return 0;
    case WM_SIZE:
      if (rt_) rt_->Resize({LOWORD(l), HIWORD(l)});
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      BeginPaint(hwnd_, &ps);
      Paint();
      EndPaint(hwnd_, &ps);
      return 0;
    }
  }
  return DefWindowProcW(hwnd_, m, w, l);
}

void EmulatorWindow::Paint() {
  if (!rt_) {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    float dpi = (float)GetDpiForWindow(hwnd_);
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), dpi, dpi);
    D2D()->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd_, {(UINT32)rc.right, (UINT32)rc.bottom}),
                                  rt_.GetAddressOf());
    if (!rt_) return;
  }
  if (!screen_) {
    auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bp, screen_.GetAddressOf());
  }
  if (fresh_ && screen_ && bgra_.size() == (size_t)video::kWidth * video::kHeight * 4) {
    screen_->CopyFromMemory(nullptr, bgra_.data(), video::kWidth * 4);
    fresh_ = false;
  }
  uint32_t buttons;
  bool power, touch, xinput;
  float sticks[4], tx, ty;
  {
    std::lock_guard l(inMutex_);
    buttons = keyButtons_ | mouseButtons_ | padButtons_;
    power = keyPower_ || mousePower_;
    for (int i = 0; i < 4; ++i) sticks[i] = std::clamp(keyStick_[i] + mouseStick_[i] + padStick_[i], -1.f, 1.f);
    touch = touch_;
    tx = touchX_;
    ty = touchY_;
    xinput = xinput_;
  }
  const bool on = ctl_.emulatedPad(), real = !on && ctl_.status().pad == PadState::Connected;

  rt_->BeginDraw();
  rt_->SetTransform(D2D1::Matrix3x2F::Scale(scale_, scale_));
  Canvas c(rt_.Get());
  c.Clear(pal::Rgb(0xe9e9eb));
  const auto dark = pal::Rgb(0x262628), mid = pal::Rgb(0x3a3a3d), light = pal::Rgb(0x55555a), text = pal::Rgb(0xd8d8d8);
  // Shoulder buttons, behind the body.
  for (auto& s : kShoulders) {
    bool down = (buttons & s.mask) != 0;
    c.Fill(s.r, down ? light : mid, 12);
    c.Text(s.label, {s.r.left, s.r.top, s.r.right, kBody.top + 2}, 13, text, Align::Center, true);
  }
  // Body and screen.
  c.Shadow(kBody, 110, 8);
  c.VGradient(kBody, pal::Rgb(0x343437), pal::Rgb(0x1c1c1e), 110);
  c.Fill({kScreen.left - 14, kScreen.top - 14, kScreen.right + 14, kScreen.bottom + 14}, pal::Rgb(0x0c0c0d), 10);
  int bl = ctl_.backlight();
  if (on || real) {
    if (screen_ && !bgra_.empty() && !ctl_.displayOff())
      rt_->DrawBitmap(screen_.Get(), kScreen, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    else c.Fill(kScreen, pal::kBlack);  // (LCD off by command: black, the POWER LED blinks)
    // Backlight: 0 off, 1 (controller mode) dim ... 5 full.
    static const float kDim[] = {1.f, 0.62f, 0.45f, 0.3f, 0.15f, 0.f};
    float dim = kDim[std::clamp(bl, 0, 5)];
    if (dim > 0) c.Fill(kScreen, pal::Rgb(0x000000, dim));
    if (touch && on)
      c.Ring({kScreen.left + tx * 854, kScreen.top + ty * 480}, 9, pal::Rgb(0xffffff, 0.8f), 2);
    if (real) {
      D2D1_RECT_F b{kScreen.left, kScreen.top, kScreen.right, kScreen.top + 26};
      c.Fill(b, pal::Rgb(0x000000, 0.6f));
      c.Text(L"Le vrai GamePad est connecté : l'émulateur affiche son écran, ses commandes sont inactives.", b, 13,
             pal::kWhite, Align::Center);
    }
  } else {
    c.Fill(kScreen, pal::kBlack);
    c.Text(L"GamePad éteint\nAppuie sur POWER (P) ou GamePad > Allumé", kScreen, 17, pal::Rgb(0x8a8a8a), Align::Center);
  }
  // Sticks.
  auto stick = [&](D2D1_POINT_2F ctr, float x, float y, bool click) {
    c.Circle(ctr, kStickR, pal::Rgb(0x111112));
    D2D1_POINT_2F cap{ctr.x + x * kStickTravel, ctr.y - y * kStickTravel};
    c.Circle(cap, 34, click ? light : mid);
    c.Ring(cap, 34, pal::Rgb(0x5c5c60), 2);
    c.Circle(cap, 24, click ? pal::Rgb(0x606065) : pal::Rgb(0x2e2e31));
  };
  stick(kLStick, sticks[0], sticks[1], (buttons & drc::BTN_L3) != 0);
  stick(kRStick, sticks[2], sticks[3], (buttons & drc::BTN_R3) != 0);
  // D-pad.
  c.Fill({kDpad.x - 18, kDpad.y - 57, kDpad.x + 18, kDpad.y + 57}, pal::Rgb(0x111112), 6);
  c.Fill({kDpad.x - 57, kDpad.y - 18, kDpad.x + 57, kDpad.y + 18}, pal::Rgb(0x111112), 6);
  for (auto& a : kDpadArms) c.Fill(a.r, (buttons & a.mask) ? light : mid, 4);
  c.Fill({kDpad.x - 17, kDpad.y - 17, kDpad.x + 17, kDpad.y + 17}, mid);
  // Buttons.
  for (auto& b : kButtons) {
    bool down = b.mask ? (buttons & b.mask) != 0 : power;
    c.Circle(b.c, b.r, down ? light : b.mask == drc::BTN_HOME ? pal::Rgb(0x2e2e31) : mid);
    c.Ring(b.c, b.r, b.mask ? pal::Rgb(0x5c5c60) : pal::Rgb(0xb04040), 1.5f);
    c.Text(b.label, {b.c.x - b.r, b.c.y - b.r, b.c.x + b.r, b.c.y + b.r}, b.r > 18 ? 17 : 13, text, Align::Center, true);
  }
  // Front camera (bar above the screen), microphone (left of HOME), LEDs:
  // battery (red when low, blinking when critical), power (blue).
  c.Fill({540, 58, 720, 76}, pal::Rgb(0x141415), 9);
  c.Circle({630, 67}, 6, pal::Rgb(0x0a0a0b));
  c.Ring({630, 67}, 6, ctl_.cameraInUse() && (on || real) ? pal::Rgb(0x2fd158) : pal::Rgb(0x3c3c40), 1.5f);
  c.Circle({578, 614}, 2.5f, pal::Rgb(0x0a0a0b));
  c.Text(L"MIC", {560, 624, 596, 640}, 9, pal::Rgb(0x8a8a90), Align::Center);
  c.Text(L"HOME", {606, 634, 654, 648}, 9, pal::Rgb(0x8a8a90), Align::Center);
  int alert = on || real ? ctl_.status().batteryAlert : 0;
  bool ledOn = alert == 1 || (alert == 2 && GetTickCount64() / 400 % 2 == 0);
  c.Circle({752, 614}, 3.5f, ledOn ? pal::Rgb(0xff3030) : pal::Rgb(0x3a2a2a));
  c.Text(L"BATTERY", {726, 624, 778, 640}, 9, pal::Rgb(0x8a8a90), Align::Center);
  // POWER LED: blue; slowly blinking while the LCD is off by command.
  float pw = on || real ? 1.f : 0.f;
  if (pw > 0 && ctl_.displayOff()) pw = 0.15f + 0.85f * (0.5f + 0.5f * std::sin(GetTickCount64() / 1000.f * 3.1416f));
  c.Circle({868, 640}, 3.f, pw > 0 ? pal::Rgb(0x2fa8ff, pw) : pal::Rgb(0x3a3a3a));
  if (ctl_.rumble() && (on || real)) c.Text(L"〰 vibration", {560, 52, 700, 80}, 14, pal::Rgb(0xffb040), Align::Center, true);
  // Hint.
  std::wstring hint = L"Souris : tactile et boutons · Clavier et manette Xbox : menu Commandes";
  if (xinput) hint += L" · manette Xbox détectée";
  if (on) {
    auto p = ctl_.emulatorPower();
    hint += p.charging ? (p.full ? L" · chargé" : L" · en charge") : std::format(L" · batterie {} %", p.pct);
  }
  c.Text(hint, {0, 656, kLW, 696}, 14, pal::Rgb(0x6a6a70), Align::Center);
  if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
    rt_.Reset();
    screen_.Reset();
    fresh_ = !bgra_.empty();
  }
}

}  // namespace app
