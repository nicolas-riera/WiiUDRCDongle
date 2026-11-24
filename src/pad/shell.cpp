#include "pad/shell.h"

#include "ui/wiiu_texture.h"

#include "drc/input.h"
#include "video/convert.h"
#include "video/h264_encoder.h"

#include <windows.h>

#include <ctime>
#include <format>
#include <random>

#include <d2d1_1helper.h>
#include <d2d1effects.h>
#pragma comment(lib, "dxguid.lib")

namespace pad {

using namespace ui;

namespace {
constexpr float kW = (float)video::kWidth, kH = (float)video::kHeight;
constexpr float kBarH = 40;

enum Id {
  kTileController = 0, kTileDuplicate, kTileExtend, kTileSpace, kSettings,
  kBright1 = 10, kBack = 20, kSounds = 30, kAod = 32,
  kBattGraph = 40, kBattReset, kGraphClose, kConfirmYes, kConfirmNo, kConfirmAlt = 46,
  kGraphZoomOut = 47, kGraphZoomIn = 48,
  kPwrPadOff = 50, kPwrScreenOff, kPwrShutdown, kPwrRestart, kPwrSleep, kPwrHibernate,
  kSensorBar = 31, kStart0 = 60,  // kStart0 + (int)Mode, Menu..Space
  kSleep0 = 100, kOff0 = 110,     // automatic sleep / turn off choices (+ index)
  kScreen0 = 70,                  // duplication: kScreen0 + screen index
  kRunResume = 90, kRunChange, kRunQuit,  // running mode panel
  // Second espace: tiles of the page, page arrows, Big Picture, the apps on
  // the pad (+ their close buttons).
  kSpaceTile0 = 200, kSpacePrev = 230, kSpaceNext, kSpaceBP, kSpaceRun0 = 240, kSpaceRunX0 = 250,
};

// Home menu: the four modes in a row; with a mode running, it takes the top
// (full width, Resume / Change screen / Quit) and the three others go below.
constexpr D2D1_RECT_F kRunPanel{20, 54, (float)video::kWidth - 20, 178};
D2D1_RECT_F MenuTile(int i, Mode running) {
  if (running == Mode::Menu) {
    const float tw = 186, th = 236, gap = 16, x0 = ((float)video::kWidth - 4 * tw - 3 * gap) / 2, y0 = 76;
    return {x0 + i * (tw + gap), 76, x0 + i * (tw + gap) + tw, y0 + th};
  }
  int run = (int)running - 1;  // tile of the running mode
  if (i == run) return kRunPanel;
  int k = i < run ? i : i - 1;
  const float gap = 16, tw = ((float)video::kWidth - 40 - 2 * gap) / 3, y0 = 192, th = 196;
  return {20 + k * (tw + gap), y0, 20 + k * (tw + gap) + tw, y0 + th};
}
std::vector<std::pair<int, D2D1_RECT_F>> RunButtons(bool change) {
  std::vector<std::pair<int, D2D1_RECT_F>> v;
  float x = kRunPanel.right - 18, y1 = kRunPanel.bottom - 16, y0 = y1 - 46;
  auto add = [&](int id, float w) {
    v.insert(v.begin(), {id, D2D1_RECT_F{x - w, y0, x, y1}});
    x -= w + 10;
  };
  add(kRunQuit, 140);
  if (change) add(kRunChange, 196);
  add(kRunResume, 160);
  return v;
}

// Duplication picker: up to 4 cards per row.
D2D1_RECT_F ScreenCard(int i, int n) {
  const float w = 196, h = 168, gap = 14;
  int cols = std::min(n, 4), row = i / 4, col = i % 4;
  float x0 = ((float)video::kWidth - cols * w - (cols - 1) * gap) / 2;
  float y = 112 + row * (h + gap);
  return {x0 + col * (w + gap), y, x0 + col * (w + gap) + w, y + h};
}

// Settings: a scrolling list of cards between the title and the Back button,
// with a Wii U style scrollbar on the right.
constexpr float kListTop = 96, kListBottom = 390, kRowH = 70, kRowPitch = 78;
constexpr float kListRight = kW - 50, kCtlRight = kListRight - 24;  // card edge, controls edge
constexpr D2D1_RECT_F kBarTrack{kW - 38, kListTop + 24, kW - 18, kListBottom - 24};
constexpr int kRows = 8;
constexpr float kMaxScroll = kRows * kRowPitch - (kRowPitch - kRowH) - (kListBottom - kListTop);

// Battery graph: plot area and zoom buttons (top right of the card).
constexpr D2D1_RECT_F kGraphPlot{94, 108, kW - 58, 318};
constexpr D2D1_RECT_F kGraphMinus{kW - 54 - 44 - 70 - 44, 62, kW - 54 - 44 - 70, 96};
constexpr D2D1_RECT_F kGraphLabel{kW - 54 - 44 - 70, 62, kW - 54 - 44, 96};
constexpr D2D1_RECT_F kGraphPlus{kW - 54 - 44, 62, kW - 54, 96};

// Power menu, anchored near the POWER button (bottom right of the pad).
constexpr float kPwrRowH = 42, kPwrW = 300;
constexpr int kPwrIds[] = {kPwrPadOff, kPwrScreenOff, kPwrShutdown, kPwrRestart, kPwrSleep, kPwrHibernate};
D2D1_RECT_F PowerCard() {
  float h = 12 + 24 + 2 * kPwrRowH + 12 + 24 + 4 * kPwrRowH + 12;
  return {(float)video::kWidth - 16 - kPwrW, (float)video::kHeight - 16 - h, (float)video::kWidth - 16,
          (float)video::kHeight - 16};
}
D2D1_RECT_F PowerRow(int i) {
  D2D1_RECT_F c = PowerCard();
  float y = c.top + 12 + 24 + i * kPwrRowH + (i >= 2 ? 12 + 24 : 0);
  return {c.left + 10, y, c.right - 10, y + kPwrRowH - 4};
}

// Settings rows, for up/down navigation (kRows = Back).
int SettingsRow(int id) {
  if (id >= kBright1 && id < kBright1 + 5) return 0;
  if (id == kSounds) return 1;
  if (id == kSensorBar) return 2;
  if (id == kAod) return 3;
  if (id >= kSleep0 && id < kSleep0 + 5) return 4;
  if (id >= kOff0 && id < kOff0 + 5) return 5;
  if (id >= kStart0 && id < kStart0 + 5) return 6;
  if (id == kBattGraph || id == kBattReset) return 7;
  return kRows;
}

// Automatic sleep / turn off choices, in minutes (0 = never).
constexpr int kSleepChoices[5] = {0, 1, 3, 5, 10};
constexpr int kOffChoices[5] = {15, 30, 60, 180, 0};
int ChoiceIndex(const int (&v)[5], int min) {
  for (int i = 0; i < 5; ++i)
    if (v[i] == min) return i;
  return 0;
}
std::wstring ChoiceName(int min) {
  if (min == 0) return L"Jamais";
  if (min % 60 == 0) return std::format(L"{} h", min / 60);
  return std::format(L"{} min", min);
}

int64_t NowMs() { return (int64_t)GetTickCount64(); }

bool In(D2D1_RECT_F r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

D2D1_RECT_F Grow(D2D1_RECT_F r, float d) { return {r.left - d, r.top - d, r.right + d, r.bottom + d}; }

Mode TileMode(int id) {
  switch (id) {
    case kTileController: return Mode::Controller;
    case kTileDuplicate: return Mode::Duplicate;
    case kTileExtend: return Mode::Extend;
    case kTileSpace: return Mode::Space;
    default: return Mode::Settings;
  }
}

std::wstring DateText() {
  static const wchar_t* days[] = {L"dim.", L"lun.", L"mar.", L"mer.", L"jeu.", L"ven.", L"sam."};
  static const wchar_t* months[] = {L"janv.", L"févr.", L"mars", L"avr.", L"mai",  L"juin",
                                    L"juil.", L"août",  L"sept.", L"oct.", L"nov.", L"déc."};
  SYSTEMTIME t;
  GetLocalTime(&t);
  return std::format(L"{} {} {}", days[t.wDayOfWeek], t.wDay, months[t.wMonth - 1]);
}

std::wstring TimeText() {
  SYSTEMTIME t;
  GetLocalTime(&t);
  return std::format(L"{:02}:{:02}", t.wHour, t.wMinute);
}

// "3 h 05", "45 min".
std::wstring Dur(int minutes) {
  if (minutes >= 60) return std::format(L"{} h {:02}", minutes / 60, minutes % 60);
  return std::format(L"{} min", std::max(minutes, 1));
}

constexpr int kAnimMs = 450;  // charging animation step
constexpr int kPopOutMs = 200, kSleepFadeMs = 650;
constexpr int kTransMs = 220, kPopupMs = 200, kBgFadeMs = 700, kZoomMs = 340, kMenuOutMs = 280;

// Wii U look: dark grey ink, translucent white panels over the floating
// icons, glossy white buttons, a pulsing cyan selection frame.
constexpr D2D1_COLOR_F kInk = pal::Rgb(0x333333), kInkDim = pal::Rgb(0x7c7c7c);

float EaseOut(float t) {
  t = std::clamp(t, 0.f, 1.f);
  return 1 - (1 - t) * (1 - t) * (1 - t);
}

// Panels and buttons: translucent, whatever is behind.
float g_glass = 0.72f;
void Glass(Canvas& c, D2D1_RECT_F r, float radius, bool pressed = false, float opacity = -1) {
  if (opacity < 0) opacity = g_glass;
  c.Shadow(r, radius, 3);
  c.VGradient(r, pal::Rgb(pressed ? 0xe2e5e8 : 0xffffff, opacity + 0.06f),
              pal::Rgb(pressed ? 0xd6dade : 0xf1f3f5, opacity), radius);
  c.Stroke(Grow(r, -1.2f), pal::Rgb(0xffffff, 0.75f), 1.2f, radius - 1);
  c.Stroke(r, pal::Rgb(0x8c9298, 0.35f), 1, radius);
}

void GlossButton(Canvas& c, D2D1_RECT_F r, float radius, bool pressed) {
  // Translucent like the panels, with the glossy top half.
  const float a = g_glass;
  c.Shadow(r, radius, pressed ? 1.f : 3.f);
  c.VGradient(r, pal::Rgb(pressed ? 0xdadde1 : 0xffffff, a + 0.06f), pal::Rgb(pressed ? 0xeceef0 : 0xe3e6e9, a), radius);
  if (!pressed) {
    D2D1_RECT_F top{r.left + 3, r.top + 2, r.right - 3, (r.top + r.bottom) / 2};
    c.VGradient(top, pal::Rgb(0xffffff, 0.7f), pal::Rgb(0xffffff, 0.f), std::max(1.f, radius - 3));
  }
  c.Stroke(Grow(r, -1.2f), pal::Rgb(0xffffff, 0.75f), 1.2f, radius - 1);
  c.Stroke(r, pal::Rgb(0x8c9298, 0.45f), 1.2f, radius);
}

std::wstring LongDate() {
  static const wchar_t* days[] = {L"dimanche", L"lundi", L"mardi", L"mercredi", L"jeudi", L"vendredi", L"samedi"};
  static const wchar_t* months[] = {L"janvier", L"février", L"mars",      L"avril",   L"mai",      L"juin",
                                    L"juillet", L"août",    L"septembre", L"octobre", L"novembre", L"décembre"};
  SYSTEMTIME t;
  GetLocalTime(&t);
  return std::format(L"{} {} {}", days[t.wDayOfWeek], t.wDay, months[t.wMonth - 1]);
}
}  // namespace

// Second espace layout (see the section at the end).
namespace {
constexpr int kSpaceCols = 5, kSpacePer = 15;
constexpr float kSpTileW = 132, kSpTileH = 90, kSpGapX = 12, kSpGapY = 8;
constexpr float kSpGridX = (kW - kSpaceCols * kSpTileW - (kSpaceCols - 1) * kSpGapX) / 2, kSpGridY = 94;
constexpr D2D1_RECT_F kSpGrid{0, kSpGridY - 6, kW, kSpGridY + 3 * kSpTileH + 2 * kSpGapY + 6};
constexpr D2D1_RECT_F kSpPrev{10, 196, 54, 276}, kSpNext{kW - 54, 196, kW - 10, 276};
constexpr D2D1_RECT_F kSpBP{kW - 222, 47, kW - 20, 85};
constexpr int kSpPageMs = 300;

D2D1_RECT_F SpaceTileRect(int i) {
  int r = i / kSpaceCols, c = i % kSpaceCols;
  float x = kSpGridX + c * (kSpTileW + kSpGapX), y = kSpGridY + r * (kSpTileH + kSpGapY);
  return {x, y, x + kSpTileW, y + kSpTileH};
}

D2D1_RECT_F SpaceChip(int i, int n) {
  const float x0 = 244, x1 = kW - 20, gap = 10;
  float w = std::min(200.f, (x1 - x0 - (n - 1) * gap) / std::max(n, 1));
  return {x0 + i * (w + gap), 400, x0 + i * (w + gap) + w, 460};
}
D2D1_RECT_F SpaceChipClose(D2D1_RECT_F chip) { return {chip.right - 36, chip.top + 14, chip.right - 6, chip.top + 44}; }

// One line, shortened with an ellipsis to fit.
std::wstring Ellipsize(Canvas& c, const std::wstring& s, float w, float size, bool bold = false) {
  if (c.TextWidth(s, size, bold) <= w) return s;
  std::wstring t = s;
  while (!t.empty() && c.TextWidth(t + L"…", size, bold) > w) t.pop_back();
  while (!t.empty() && t.back() == L' ') t.pop_back();
  return t + L"…";
}
// Two lines at most (words kept whole on the first one).
std::wstring TwoLines(Canvas& c, const std::wstring& s, float w, float size) {
  if (c.TextWidth(s, size) <= w) return s;
  size_t cut = 0;
  for (size_t i = 0; i <= s.size(); ++i)
    if (i == s.size() || s[i] == L' ') {
      if (c.TextWidth(s.substr(0, i), size) <= w) cut = i;
      else break;
    }
  if (!cut) return Ellipsize(c, s, w, size);
  std::wstring rest = s.substr(cut + 1);
  return s.substr(0, cut) + L"\n" + Ellipsize(c, rest, w, size);
}
}  // namespace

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
  }
  // The Second espace's apps kept running while the pad was away.
  spaceRuns_ = host_.spaceRunning ? host_.spaceRunning() : std::vector<SpaceRun>{};
  if (!spaceRuns_.empty() && running_ == Mode::Menu) {
    SetRunning(Mode::Space);
    if (fresh) spacePicking_ = true;
  }
  SetSpaceWaiting(0);
  Mode start = startMode_ == Mode::Menu || available_[(int)startMode_] ? startMode_ : Mode::Menu;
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
  return mode_ == Mode::Menu || mode_ == Mode::Settings || mode_ == Mode::Extend || mode_ == Mode::Space ||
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
  if (Popup() && connected_) {
    // The popups (power menu...) fade away first, then the screen goes to
    // sleep without them (Tick).
    BeginPopupClose();
    if (powerMenu_) focus_ = powerReturnFocus_;
    graph_ = false;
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

namespace {
constexpr int kIndGrowMs = 260, kIndHoldMs = 2000, kIndShrinkMs = 420, kIndFadeMs = 300, kAlertMs = 4500;
}

constexpr int kRevealMs = 380, kLaunchMs = 420;

bool Shell::SpaceRevealing() const { return spaceRevealAt_ && NowMs() - spaceRevealAt_ < kRevealMs; }

bool Shell::OverlayAnimating() const {
  int64_t now = NowMs();
  if (SpaceRevealing()) return true;
  auto busy = [&](const Indicator& i) {
    return i.at && (i.on ? now - i.at < kIndGrowMs + kIndHoldMs + kIndShrinkMs : now - i.at < kIndFadeMs);
  };
  bool barMoving = (barOffset_ > -kBarH - 1 && barOffset_ < 0) || (barChangeAt_ && now - barChangeAt_ < kBarSlideMs + 50);
  return connected_ && (busy(cam_) || busy(mic_) || (battAlertAt_ && now - battAlertAt_ < kAlertMs) || barMoving ||
                        (dotOffAt_ && now - dotOffAt_ < kIndFadeMs) || (dotOnAt_ && now - dotOnAt_ < kIndFadeMs) || wakeBarUntil_ || popOutAt_ || zoomAt_ ||
                        (menuInAt_ && now - menuInAt_ < 400) || (menuOutAt_ && now - menuOutAt_ < kMenuOutMs + 60) || switchAt_);
}

// Camera / mic popups and corner dots (Android-like), over everything.
void Shell::DrawIndicators(Canvas& c) {
  const int64_t now = NowMs();
  const D2D1_COLOR_F green = pal::Rgb(0x2fd158);
  struct Def {
    const Indicator& ind;
    D2D1_POINT_2F origin;  // the hardware
    bool top;
    const wchar_t* text;
    float dotX;
  };
  // One dot for both (like Android): shown once a popup has shrunk into it.
  const D2D1_RECT_F dot{kW - 10.5f, 3.5f, kW - 3.5f, 10.5f};
  const int kSettleMs = kIndGrowMs + kIndHoldMs + kIndShrinkMs;
  bool settled = (cam_.on && now - cam_.at >= kSettleMs) || (mic_.on && now - mic_.at >= kSettleMs);
  if (settled && dotOnAt_ && now - dotOnAt_ < kIndFadeMs)  // (turned on asleep: fades in)
    c.Fill(dot, pal::Rgb(0x2fd158, EaseOut((now - dotOnAt_) / (float)kIndFadeMs)), 3.5f);
  else if (settled) c.Fill(dot, green, 3.5f);
  else if (dotOffAt_ && now - dotOffAt_ < kIndFadeMs)
    c.Fill(dot, pal::Rgb(0x2fd158, 1 - (now - dotOffAt_) / (float)kIndFadeMs), 3.5f);
  Def defs[] = {{cam_, {kW / 2, 0}, true, L"La caméra est active", 0},
                {mic_, {kW / 2 - 90, kH}, false, L"Le micro est actif", 0}};
  for (auto& d : defs) {
    if (!d.ind.at) continue;
    float t = (float)(now - d.ind.at), fade = 1;
    if (!d.ind.on) {  // its popup was up when it turned off: fades out from there
      if (d.ind.shownMs < 0 || t >= kIndFadeMs) continue;
      fade = 1 - EaseOut(t / kIndFadeMs);
      t = (float)d.ind.shownMs;
    }
    if (t >= kSettleMs) continue;
    float tw = c.TextWidth(d.text, 15) + 50;
    D2D1_RECT_F pill = d.top ? D2D1_RECT_F{d.origin.x - tw / 2, 8, d.origin.x + tw / 2, 42}
                             : D2D1_RECT_F{d.origin.x - tw / 2, kH - 42, d.origin.x + tw / 2, kH - 8};
    D2D1_RECT_F seed = d.top ? D2D1_RECT_F{d.origin.x - 5, 3, d.origin.x + 5, 13}
                             : D2D1_RECT_F{d.origin.x - 5, kH - 13, d.origin.x + 5, kH - 3};
    auto lerp = [](D2D1_RECT_F a, D2D1_RECT_F b, float k) {
      return D2D1_RECT_F{a.left + (b.left - a.left) * k, a.top + (b.top - a.top) * k, a.right + (b.right - a.right) * k,
                         a.bottom + (b.bottom - a.bottom) * k};
    };
    D2D1_RECT_F r;
    float textA = 0;
    if (t < kIndGrowMs) {
      float k = EaseOut(t / kIndGrowMs);
      r = lerp(seed, pill, k);
      textA = std::clamp((k - 0.6f) / 0.4f, 0.f, 1.f);
    } else if (t < kIndGrowMs + kIndHoldMs) {
      r = pill;
      textA = 1;
    } else if (t < kIndGrowMs + kIndHoldMs + kIndShrinkMs) {
      float k = EaseOut((t - kIndGrowMs - kIndHoldMs) / kIndShrinkMs);
      r = lerp(pill, dot, k);
      textA = std::clamp(1 - k * 3, 0.f, 1.f);
    } else {
      continue;
    }
    if (fade < 1) {  // shrinks a little while fading
      float s = 0.12f * (1 - fade), cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
      r = {r.left + (cx - r.left) * s, r.top + (cy - r.top) * s, r.right - (r.right - cx) * s, r.bottom - (r.bottom - cy) * s};
    }
    float rad = (r.bottom - r.top) / 2;
    bool isPill = r.right - r.left > 20;
    if (isPill) {
      c.Fill(r, pal::Rgb(0x1e1e1e, 0.86f * fade), rad);
      c.Circle({r.left + rad, (r.top + r.bottom) / 2}, std::min(6.f, rad - 4), pal::Rgb(0x2fd158, fade));
      if (textA > 0)
        c.Text(d.text, {r.left + 2 * rad + 2, r.top, r.right - 10, r.bottom}, 15, pal::Rgb(0xffffff, textA * fade));
    } else {
      c.Fill(r, pal::Rgb(0x2fd158, fade), rad);
    }
  }
}

// Low / critical battery: a card slides in at the top right for a few seconds.
void Shell::DrawBatteryAlert(Canvas& c) {
  if (!battAlertAt_) return;
  float t = (float)(NowMs() - battAlertAt_);
  if (t >= kAlertMs) return;
  float in = EaseOut(t / 260.f), out = EaseOut((kAlertMs - t) / 300.f), a = std::min(in, out);
  const float w = 300, x = kW - 12 - w + (1 - a) * 40;
  D2D1_RECT_F r{x, kBarH + 8, x + w, kBarH + 70};
  rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                       D2D1::IdentityMatrix(), a),
                 nullptr);
  Glass(c, r, 14, false, 0.95f);
  bool crit = battAlert_ >= 2;
  c.IconBattery({r.left + 16, r.top + 22, r.left + 52, r.top + 40}, crit ? 4 : 12, false, pal::kRed);
  c.Text(crit ? L"Batterie critique" : L"Batterie faible", {r.left + 64, r.top + 8, r.right - 10, r.top + 34}, 17, pal::kText,
         Align::Left, true);
  c.Text(crit ? L"Le GamePad va bientôt s'éteindre." : L"Pense à recharger le GamePad.",
         {r.left + 64, r.top + 33, r.right - 10, r.top + 56}, 13, pal::kTextDim);
  rt_->PopLayer();
}

void Shell::ToggleSleep() {
  if (asleep_) WakeScreen();
  else Sleep();
}

void Shell::NoteInUse() { lastActivity_ = NowMs(); }

void Shell::UserActivity() {
  lastActivity_ = NowMs();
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
    if (mode_ == Mode::Controller || (mode_ == Mode::Duplicate && dupStreaming_ && !picking_)) {
      wakeBarUntil_ = std::max(wakeBarUntil_, battAlertAt_ + kAlertMs - 300);
      ApplyBacklight();
    }
  }
  if (s.batteryAlert == 0) battAlertAt_ = 0;
  bool plugged = s.charging || s.batteryFull;
  const bool unplugged = Plugged() && !plugged;
  if (plugged != Plugged()) lastActivity_ = NowMs();  // (plugged / unplugged: handled)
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
  confirm_.reset();
  powerMenu_ = false;
  // In the home menu over a running mode, the combination closes it again
  // (as "Resume" does).
  if (mode_ == Mode::Menu && running_ != Mode::Menu && !Popup()) {
    Activate(kRunResume);
    return;
  }
  if (mode_ != Mode::Menu) host_.sound(running_ != Mode::Menu ? Sfx::HomeOpen : Sfx::Cancel);
  bool fromScreen = mode_ == Mode::Duplicate && dupStreaming_ && !picking_;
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

std::vector<Shell::Item> Shell::Items() const {
  std::vector<Item> v;
  if (capture_ || asleep_) return v;
  if (confirm_) {
    if (!confirm_->alt.empty()) {  // Cancel | middle choice | Yes
      const float w = 176, gap = 10, x0 = (kW - 3 * w - 2 * gap) / 2;
      v.push_back({{x0, 268, x0 + w, 316}, kConfirmNo});
      v.push_back({{x0 + w + gap, 268, x0 + 2 * w + gap, 316}, kConfirmAlt});
      v.push_back({{x0 + 2 * (w + gap), 268, x0 + 3 * w + 2 * gap, 316}, kConfirmYes});
    } else {
      v.push_back({{191, 268, kW / 2 - 8, 316}, kConfirmNo});
      v.push_back({{kW / 2 + 8, 268, kW - 191, 316}, kConfirmYes});
    }
    return v;
  }
  if (powerMenu_) {
    for (int i = 0; i < 6; ++i) v.push_back({PowerRow(i), kPwrIds[i]});
    return v;
  }
  if (graph_) {
    v.push_back({kGraphMinus, kGraphZoomOut});
    v.push_back({kGraphPlus, kGraphZoomIn});
    v.push_back({{kW - 234, 410, kW - 54, 456}, kGraphClose});
    return v;
  }
  return BaseItems();
}

// The home menu's items (also drawn while it fades away over a resumed mode).
std::vector<Shell::Item> Shell::MenuItems() const {
  std::vector<Item> v;
  if (running_ != Mode::Menu)
    for (auto& [id, r] : RunButtons((running_ == Mode::Duplicate && screens_.size() != 1) || running_ == Mode::Space))
      v.push_back({r, id});
  for (int i = 0; i < 4; ++i)
    if (running_ == Mode::Menu || i != (int)running_ - 1) v.push_back({MenuTile(i, running_), i});
  v.push_back({{20, 400, 230, 460}, kSettings});
  return v;
}

// Items of the screen itself, under any popup (drawing).
std::vector<Shell::Item> Shell::BaseItems() const {
  std::vector<Item> v;
  switch (mode_) {
    case Mode::Menu:
      return MenuItems();
    case Mode::Settings: {
      // Only the visible part of the list can be touched.
      for (auto it : SettingsItems()) {
        it.r.top = std::max(it.r.top, kListTop);
        it.r.bottom = std::min(it.r.bottom, kListBottom);
        if (it.r.bottom - it.r.top > 8) v.push_back(it);
      }
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    }
    case Mode::Duplicate:
      if (picking_)
        for (int i = 0; i < (int)screens_.size() && i < 8; ++i) v.push_back({ScreenCard(i, (int)screens_.size()), kScreen0 + i});
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    case Mode::Space:
      if (SpaceShowing()) break;
      return SpaceItems();
    case Mode::Extend:
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    default:
      break;
  }
  return v;
}

void Shell::MoveFocus(int dx, int dy) {
  int f = focus_;
  if (confirm_) {
    static const int kOrder3[] = {kConfirmNo, kConfirmAlt, kConfirmYes};
    if (dx && !confirm_->alt.empty()) {
      int i = f == kConfirmNo ? 0 : f == kConfirmAlt ? 1 : 2;
      f = kOrder3[std::clamp(i + dx, 0, 2)];
    } else if (dx) {
      f = f == kConfirmNo ? kConfirmYes : kConfirmNo;
    }
  } else if (mode_ == Mode::Space && !powerMenu_ && !graph_) {
    SpaceMove(dx, dy);
    return;
  } else if (mode_ == Mode::Duplicate && f >= kScreen0) {
    int n = std::min((int)screens_.size(), 8), i = f - kScreen0;
    if (dx) i = std::clamp(i + dx, 0, n - 1);
    if (dy > 0) i = i + 4 < n ? i + 4 : -1;
    if (dy < 0) i = i >= 4 ? i - 4 : i;
    f = i < 0 ? kBack : kScreen0 + i;
  } else if (mode_ == Mode::Duplicate && f == kBack && dy < 0 && !screens_.empty()) {
    f = kScreen0;
  } else if (powerMenu_) {
    int i = 0;
    while (i < 5 && kPwrIds[i] != f) ++i;
    if (dy) f = kPwrIds[std::clamp(i + dy, 0, 5)];
  } else if (graph_) {
    const bool onZoom = f == kGraphZoomOut || f == kGraphZoomIn;
    if (onZoom) graphZoomFocus_ = f;
    if (dy > 0) {
      f = kGraphClose;
    } else if (dy < 0) {
      f = graphZoomFocus_ == kGraphZoomOut ? kGraphZoomOut : kGraphZoomIn;
    } else if (dx && graphLevel_ > 0) {
      // Zoomed: left / right slide the window (towards older / newer).
      float step = graphSpanTgt_ * 0.25f, before = graphBackTgt_;
      GraphPan(dx < 0 ? step : -step);
      if (graphBackTgt_ != before) host_.sound(Sfx::Cursor);
      Render();
      return;
    } else if (dx && onZoom) {
      f = dx < 0 ? kGraphZoomOut : kGraphZoomIn;
      graphZoomFocus_ = f;
    }
  } else if (mode_ == Mode::Menu) {
    std::vector<int> tiles, run;
    for (auto& it : BaseItems()) {
      if (it.id < 4) tiles.push_back(it.id);
      if (it.id >= kRunResume && it.id <= kRunQuit) run.push_back(it.id);
    }
    auto step = [&](const std::vector<int>& row) {
      auto i = std::find(row.begin(), row.end(), f) - row.begin();
      return row[std::clamp<int>((int)i + dx, 0, (int)row.size() - 1)];
    };
    bool inRun = f >= kRunResume && f <= kRunQuit;
    if (dy > 0) f = inRun && !tiles.empty() ? tiles[0] : kSettings;
    else if (dy < 0 && f == kSettings) f = tiles.empty() ? kRunResume : tiles[0];
    else if (dy < 0 && f < 4 && !run.empty()) f = kRunResume;
    else if (dx && inRun) f = step(run);
    else if (dx && f < 4) f = step(tiles);
  } else if (mode_ == Mode::Settings) {
    if (dy) {
      int row = std::clamp(SettingsRow(f) + dy, 0, kRows);
      static const int kRowFirst[] = {0, kSounds, kSensorBar, kAod, 0, 0, 0, kBattGraph, kBack};
      f = row == 0   ? kBright1 + brightness_ - 1
          : row == 4 ? kSleep0 + ChoiceIndex(kSleepChoices, autoSleepMin_)
          : row == 5 ? kOff0 + ChoiceIndex(kOffChoices, autoOffMin_)
          : row == 6 ? kStart0 + (int)startMode_
                     : kRowFirst[row];
    } else if (f == kBattGraph || f == kBattReset) {
      f = dx < 0 ? kBattGraph : kBattReset;
    } else if ((f >= kSleep0 && f < kSleep0 + 5) || (f >= kOff0 && f < kOff0 + 5)) {
      // The choice follows the cursor.
      int base = f >= kOff0 ? kOff0 : kSleep0, i = std::clamp(f - base + dx, 0, 4);
      if (base + i != f) {
        focus_ = base + i;
        EnsureVisible(focus_);
        Activate(focus_);
      }
      return;
    } else if (f >= kStart0 && f < kStart0 + 5) {
      // Follows the cursor, skipping the modes not available yet.
      int m = f - kStart0;
      do m += dx; while (m > 0 && m < 4 && !available_[m]);
      if (m >= 0 && m <= 4 && (m == 0 || available_[m]) && m != f - kStart0) {
        focus_ = kStart0 + m;
        EnsureVisible(focus_);
        Activate(focus_);
      }
      return;
    } else if (f >= kBright1 && f < kBright1 + 5) {
      f = std::clamp<int>(f + dx, kBright1, kBright1 + 4);
      if (f != focus_) {
        focus_ = f;
        Activate(f);  // the slider follows the cursor
        return;
      }
    }
  }
  if (f != focus_) {
    focus_ = f;
    if (mode_ == Mode::Settings) EnsureVisible(f);
    host_.sound(Sfx::Cursor);
    Render();
  }
}

std::vector<Shell::Item> Shell::SettingsItems() const {
  std::vector<Item> v;
  auto rowTop = [&](int i) { return kListTop + i * kRowPitch - scroll_; };
  float y = rowTop(0);
  const float sw = 62, gap = 8, x0 = kCtlRight - 5 * sw - 4 * gap;
  for (int i = 0; i < 5; ++i) v.push_back({{x0 + i * (sw + gap), y + 10, x0 + i * (sw + gap) + sw, y + 60}, kBright1 + i});
  y = rowTop(1);
  v.push_back({{kCtlRight - 106, y + 17, kCtlRight, y + 53}, kSounds});
  y = rowTop(2);
  v.push_back({{kCtlRight - 106, y + 17, kCtlRight, y + 53}, kSensorBar});
  y = rowTop(3);
  v.push_back({{kCtlRight - 106, y + 17, kCtlRight, y + 53}, kAod});
  const float segW = 86, segGap = 6, s0 = kCtlRight - 5 * segW - 4 * segGap;
  auto segs = [&](int row, int id0) {
    float sy = rowTop(row);
    for (int i = 0; i < 5; ++i)
      v.push_back({{s0 + i * (segW + segGap), sy + 13, s0 + i * (segW + segGap) + segW, sy + 57}, id0 + i});
  };
  segs(4, kSleep0);
  segs(5, kOff0);
  segs(6, kStart0);
  y = rowTop(7);
  v.push_back({{kCtlRight - 170 - 12 - 130, y + 11, kCtlRight - 170 - 12, y + 59}, kBattGraph});
  v.push_back({{kCtlRight - 170, y + 11, kCtlRight, y + 59}, kBattReset});
  return v;
}

// The D-pad scrolls smoothly to the focused row (StepScroll eases towards the
// target); at the ends the whole first/last row comes into view.
void Shell::EnsureVisible(int id) {
  int row = SettingsRow(id);
  if (row >= kRows) return;
  float t = std::clamp(scrollTarget_, 0.f, kMaxScroll);
  float top = kListTop + row * kRowPitch - t, bottom = top + kRowH;
  if (top < kListTop + 10) t -= kListTop + 10 - top;
  else if (bottom > kListBottom - 10) t += bottom - (kListBottom - 10);
  scrollTarget_ = std::clamp(t, 0.f, kMaxScroll);
  scrollVel_ = 0;
}

void Shell::StepScroll(float dt) {
  if (mode_ != Mode::Settings || dragging_ || barDrag_) return;
  if (std::abs(scrollVel_) > 8) {  // fling: momentum with friction, stiffer past the ends
    scroll_ += scrollVel_ * dt;
    bool over = scroll_ < 0 || scroll_ > kMaxScroll;
    scrollVel_ *= std::exp(-dt * (over ? 18.f : 3.2f));
    scrollTarget_ = std::clamp(scroll_, 0.f, kMaxScroll);
    return;
  }
  scrollVel_ = 0;
  float tgt = std::clamp(scrollTarget_, 0.f, kMaxScroll);
  scroll_ += (tgt - scroll_) * (1 - std::exp(-dt * 14));
  if (std::abs(tgt - scroll_) < 0.3f) scroll_ = tgt;
  scrollTarget_ = tgt;
}

// ---- battery graph zoom / pan

// History shown fully zoomed out: 3 to 24 hours, depending on what was recorded.
float Shell::GraphTotal() const {
  const auto& pts = graphInfo_.points;
  int64_t now = (int64_t)time(nullptr);
  int64_t first = pts.empty() ? now : pts.front().t;
  return (float)std::clamp<int64_t>((now - first + 3599) / 3600, 3, 24) * 3600.f;
}

// Zoom levels, widest (everything) first; each at most ~60 % of the previous.
std::vector<float> Shell::GraphSpans() const {
  const float total = GraphTotal();
  std::vector<float> v{total};
  for (float s : {6 * 3600.f, 3 * 3600.f, 3600.f, 20 * 60.f, 5 * 60.f})
    if (s <= v.back() * 0.6f) v.push_back(s);
  return v;
}

void Shell::ResetGraphView() {
  graphLevel_ = 0;
  graphSpan_ = graphSpanTgt_ = GraphTotal();
  graphBack_ = graphBackTgt_ = graphVel_ = graphStick_ = 0;
  graphDrag_ = false;
  graphZoomFocus_ = kGraphZoomIn;
}

void Shell::GraphZoom(int dir) {
  auto spans = GraphSpans();
  int next = std::clamp(graphLevel_ + (dir > 0 ? 1 : -1), 0, (int)spans.size() - 1);
  if (next == graphLevel_) {
    host_.sound(Sfx::Error);
    return;
  }
  host_.sound(Sfx::Slider);
  // Zoom around the window's centre.
  float centre = graphBackTgt_ + graphSpanTgt_ / 2;
  graphLevel_ = next;
  graphSpanTgt_ = spans[next];
  graphBackTgt_ = std::clamp(centre - graphSpanTgt_ / 2, 0.f, std::max(0.f, GraphTotal() - graphSpanTgt_));
  graphVel_ = 0;
}

void Shell::GraphPan(float seconds) {
  graphBackTgt_ = std::clamp(graphBackTgt_ + seconds, 0.f, std::max(0.f, GraphTotal() - graphSpanTgt_));
  graphVel_ = 0;
}

void Shell::OnStick(float x, float y) {
  (void)y;
  float s = graph_ && !confirm_ ? x : 0;
  s = std::abs(s) < 0.15f ? 0 : (s - (s > 0 ? 0.15f : -0.15f)) / 0.85f;  // dead zone
  graphStick_ = std::clamp(s, -1.f, 1.f);
  if (graphStick_ != 0) lastActivity_ = NowMs();
}

void Shell::StepGraph(float dt) {
  if (!graph_) return;
  const float total = GraphTotal();
  graphSpan_ += (graphSpanTgt_ - graphSpan_) * (1 - std::exp(-dt * 9));
  if (std::abs(graphSpanTgt_ - graphSpan_) < 1.f) graphSpan_ = graphSpanTgt_;
  const float maxBack = std::max(0.f, total - graphSpan_);
  if (graphDrag_) {
    graphBack_ = std::clamp(graphBack_, 0.f, maxBack);
    return;
  }
  if (graphStick_ != 0 && graphLevel_ > 0) {
    // Right = newer: the window moves towards "now", a full tilt crossing it in ~2 s.
    graphBack_ -= graphStick_ * graphSpan_ * 0.5f * dt;
    graphBackTgt_ = graphBack_ = std::clamp(graphBack_, 0.f, maxBack);
    graphVel_ = 0;
    return;
  }
  if (std::abs(graphVel_) > graphSpan_ * 0.01f) {  // fling
    graphBack_ += graphVel_ * dt;
    graphVel_ *= std::exp(-dt * 3.2f);
    if (graphBack_ < 0 || graphBack_ > maxBack) graphVel_ = 0;
    graphBackTgt_ = graphBack_ = std::clamp(graphBack_, 0.f, maxBack);
    return;
  }
  graphVel_ = 0;
  graphBackTgt_ = std::clamp(graphBackTgt_, 0.f, maxBack);
  graphBack_ += (graphBackTgt_ - graphBack_) * (1 - std::exp(-dt * 12));
  if (std::abs(graphBackTgt_ - graphBack_) < 0.5f) graphBack_ = graphBackTgt_;
  graphBack_ = std::clamp(graphBack_, 0.f, maxBack);
}

void Shell::OnButtons(uint32_t pressed, uint32_t held) {
  (void)held;
  if (capture_ || !pressed) return;
  lastActivity_ = NowMs();
  if (WakeScreen()) return;
  bool overlay = powerMenu_ || confirm_;
  if (mode_ == Mode::Controller && !overlay) return;  // everything goes to the virtual controller
  if (ScreenHasInput()) return;  // duplication / an app: the buttons are theirs
  if (touchMode_) {
    // First button press after touching: just bring the cursor back.
    touchMode_ = false;
    if (!(pressed & (drc::BTN_A | drc::BTN_B))) {
      host_.sound(Sfx::Cursor);
      Render();
      return;
    }
    Render();
  }
  if (mode_ == Mode::Space && !overlay && !spaceWaiting_) {  // L / R: previous / next page
    if (pressed & drc::BTN_L) SpaceSetPage(spacePage_ - 1);
    if (pressed & drc::BTN_R) SpaceSetPage(spacePage_ + 1);
  }
  if (pressed & drc::BTN_LEFT) MoveFocus(-1, 0);
  if (pressed & drc::BTN_RIGHT) MoveFocus(1, 0);
  if (pressed & drc::BTN_UP) MoveFocus(0, -1);
  if (pressed & drc::BTN_DOWN) MoveFocus(0, 1);
  if (pressed & drc::BTN_A) {
    auto items = Items();
    for (auto& it : items)
      if (it.id == focus_) Activate(focus_);
  }
  if (pressed & drc::BTN_B) Back();
}

void Shell::OnTouch(bool down, float x, float y) {
  if (capture_) return;
  lastActivity_ = NowMs();
  if (down && !touchDown_ && WakeScreen()) {
    touchDown_ = true;
    touchIgnored_ = true;  // this contact only wakes the screen
    return;
  }
  if (mode_ == Mode::Controller && !powerMenu_ && !confirm_) return;
  if (ScreenHasInput()) {  // duplication: the finger drives the PC screen
    touchDown_ = down;
    if (host_.touchScreen) host_.touchScreen(down, x, y);
    return;
  }
  float px = x * kW, py = y * kH;
  if (down && !touchDown_ && powerMenu_ && !confirm_ && !In(PowerCard(), px, py)) {
    touchDown_ = true;  // touch outside the menu closes it
    Back();
    return;
  }
  int hit = -1;
  for (auto& it : Items())
    if (In(it.r, px, py)) hit = it.id;
  if (down && !touchDown_ && !graph_ && !confirm_ && In(batteryHit_, px, py) && status_.batteryMinutes >= 0 &&
      !status_.charging && !status_.batteryFull) {
    // Battery: time left <-> percentage (3 s), touch only.
    touchDown_ = true;
    pressed_ = -1;
    showPctUntil_ = NowMs() < showPctUntil_ ? 0 : NowMs() + 3000;
    host_.sound(Sfx::Touch);
    Render();
    return;
  }
  // A new contact right after a release is the panel bouncing (pressure
  // dropping and coming back during one tap): ignore it entirely, so a tap
  // never plays the touch sound twice nor activates twice.
  if (down && !touchDown_ && NowMs() - touchUpAt_ < 50) {  // bounces are 10-30 ms; 150 swallowed fast taps
    touchDown_ = touchIgnored_ = true;
    return;
  }
  if (touchIgnored_) {
    if (!down) touchDown_ = touchIgnored_ = false, touchUpAt_ = NowMs();
    return;
  }
  if (!down && touchDown_) touchUpAt_ = NowMs();
  // Battery graph, zoomed: dragging the plot slides the window (fling on release).
  if (graph_ && !confirm_) {
    const float span = std::max(60.f, graphSpan_), plotW = kGraphPlot.right - kGraphPlot.left;
    if (down && !touchDown_ && graphLevel_ > 0 && In(kGraphPlot, px, py)) {
      touchDown_ = touchMode_ = graphDrag_ = true;
      pressed_ = -1;
      graphDragX_ = graphLastX_ = px;
      graphDragBack0_ = graphBack_;
      graphLastT_ = NowMs();
      graphVel_ = 0;
      Render();
      return;
    }
    if (graphDrag_) {
      if (down) {
        float maxBack = std::max(0.f, GraphTotal() - span);
        float raw = graphDragBack0_ + (px - graphDragX_) / plotW * span;
        graphBack_ = graphBackTgt_ = std::clamp(raw, 0.f, maxBack);
        int64_t now = NowMs();
        if (now > graphLastT_) {
          float v = (px - graphLastX_) / plotW * span / ((now - graphLastT_) / 1000.f);
          graphVel_ = 0.6f * v + 0.4f * graphVel_;
          graphLastX_ = px;
          graphLastT_ = now;
        }
      } else {
        graphDrag_ = false;
        touchDown_ = false;
        if (NowMs() - graphLastT_ > 80) graphVel_ = 0;  // finger stopped before lifting
        graphVel_ = std::clamp(graphVel_, -span * 3.f, span * 3.f);
      }
      Render();
      return;
    }
  }
  // Second espace: a horizontal swipe over the tiles turns the page.
  if (mode_ == Mode::Space && !SpaceShowing() && !Popup() && !spaceWaiting_) {
    if (down && !touchDown_) {
      spaceDragX_ = px;
      spaceDragDx_ = 0;
      spaceDragging_ = false;
    } else if (down && touchDown_) {
      spaceDragDx_ = px - spaceDragX_;
      if (!spaceDragging_ && std::abs(spaceDragDx_) > 24 && In(kSpGrid, spaceDragX_, py) && SpacePages() > 1) {
        spaceDragging_ = true;
        pressed_ = -1;
      }
      if (spaceDragging_) {
        Render();
        return;
      }
    } else if (!down && spaceDragging_) {
      spaceDragging_ = false;
      touchDown_ = false;
      int dir = spaceDragDx_ < -60 ? 1 : spaceDragDx_ > 60 ? -1 : 0;
      int before = spacePage_;
      if (dir) SpaceSetPage(spacePage_ + dir);
      if (spacePage_ != before)  // (the slide goes on from where the finger left it)
        spacePageAt_ = NowMs() - (int64_t)(kSpPageMs * std::min(0.9f, std::abs(spaceDragDx_) / kW)),
        spacePageTicks_ = (int)((NowMs() - spacePageAt_) / (float)kSpPageMs * (kSpaceCols - 1));
      spaceDragDx_ = 0;
      Render();
      return;
    }
  }
  const bool settingsList = mode_ == Mode::Settings && !graph_ && !confirm_ && !powerMenu_;
  if (down && !touchDown_) {  // finger down
    dragX_ = px;
    dragY_ = py;
    dragScroll0_ = scroll_;
    lastDragY_ = py;
    lastDragT_ = NowMs();
    dragging_ = false;
    scrollVel_ = 0;  // a touch stops a fling
    scrollTarget_ = scroll_;
    // Scrollbar: the arrows step one row, the track/grip drags.
    if (settingsList && px >= kBarTrack.left - 8 && py >= kListTop && py < kListBottom) {
      touchDown_ = true;
      touchMode_ = true;
      if (py < kBarTrack.top) scrollTarget_ = std::clamp(scrollTarget_ - kRowPitch, 0.f, kMaxScroll);
      else if (py >= kBarTrack.bottom) scrollTarget_ = std::clamp(scrollTarget_ + kRowPitch, 0.f, kMaxScroll);
      else barDrag_ = true;
      host_.sound(Sfx::Touch);
    }
  }
  if (barDrag_) {
    if (!down) {
      barDrag_ = false;
      touchDown_ = false;
      scrollTarget_ = scroll_;
      return;
    }
    float track = kBarTrack.bottom - kBarTrack.top, view = kListBottom - kListTop;
    float grip = std::max(34.f, track * view / (view + kMaxScroll));
    scroll_ = scrollTarget_ =
        std::clamp((py - kBarTrack.top - grip / 2) / std::max(1.f, track - grip) * kMaxScroll, 0.f, kMaxScroll);
    return;
  }
  if (settingsList && down && touchDown_ && px >= kBarTrack.left - 8 && !dragging_ && pressed_ < 0) return;
  if (down && touchDown_ && settingsList) {
    // Vertical drag in the settings list scrolls it (rubber band past the
    // ends, fling on release).
    float ddy = py - dragY_;
    if (!dragging_ && dragY_ >= kListTop && dragY_ < kListBottom && std::abs(ddy) > 10 &&
        std::abs(ddy) > std::abs(px - dragX_))
      dragging_ = true, pressed_ = -1;
    if (dragging_) {
      float raw = dragScroll0_ - ddy;
      if (raw < 0) raw *= 0.35f;
      if (raw > kMaxScroll) raw = kMaxScroll + (raw - kMaxScroll) * 0.35f;
      scroll_ = scrollTarget_ = raw;
      int64_t now = NowMs();
      if (now > lastDragT_) {
        float v = -(py - lastDragY_) / ((now - lastDragT_) / 1000.f);
        scrollVel_ = 0.6f * v + 0.4f * scrollVel_;
        lastDragY_ = py;
        lastDragT_ = now;
      }
      return;
    }
  } else if (!down && dragging_) {
    dragging_ = false;
    touchDown_ = false;
    pressed_ = -1;
    if (NowMs() - lastDragT_ > 80) scrollVel_ = 0;  // finger stopped before lifting
    scrollVel_ = std::clamp(scrollVel_, -3000.f, 3000.f);
    scrollTarget_ = scroll_;
    return;
  }
  if (down && !touchDown_) {  // finger down
    touchDown_ = true;
    touchMode_ = true;
    pressed_ = hit;
    if (hit >= 0) {
      focus_ = hit;
      host_.sound(Sfx::Touch);
    }
    Render();
  } else if (down) {  // moving
    if (hit != pressed_ && pressed_ >= 0) {
      // Slider: dragging across the brightness steps.
      if (mode_ == Mode::Settings && hit >= kBright1 && hit < kBright1 + 5 && pressed_ >= kBright1 && pressed_ < kBright1 + 5) {
        pressed_ = focus_ = hit;
        touchActivation = true;
        Activate(hit);
        touchActivation = false;
        return;
      }
      pressed_ = -1;
      host_.sound(Sfx::TouchCancel);
      Render();
    }
  } else if (touchDown_) {  // finger up: activate what is still under it
    touchDown_ = false;
    int p = pressed_;
    pressed_ = -1;
    if (p >= 0 && p == hit) {
      touchActivation = true;  // (the touch sound already played: the "_OFF" sounds)
      Activate(p);
      touchActivation = false;
    } else {
      Render();
    }
  }
}

void Shell::Activate(int id) {
  if (id >= kSpaceTile0 && id < kSpaceRunX0 + 8) {
    SpaceActivate(id);
    return;
  }
  if (id >= kTileController && id <= kTileSpace) {
    Mode m = TileMode(id);
    if (!available_[(int)m]) {
      host_.sound(Sfx::Error);
      Toast(L"Ce mode arrive bientôt");
      return;
    }
    // Leaving the Second espace for another mode: its apps are closed, once confirmed.
    if (running_ == Mode::Space && m != Mode::Space && !spaceRuns_.empty()) {
      if (!spaceQuitOk_) {
        SpaceConfirmQuit([this, id] {
          spaceQuitOk_ = true;
          Activate(id);
          spaceQuitOk_ = false;
        });
        return;
      }
      if (host_.spaceCloseAll) host_.spaceCloseAll();
      spaceApp_ = 0;
      spacePicking_ = true;
      if (host_.spaceShow) host_.spaceShow(0);
    }
    if (m == Mode::Space) {  // the app list opens (as a Wii U folder)
      spacePicking_ = true;
      spaceFolder_.clear();
      SetMode(Mode::Space);
      host_.sound(Sfx::FolderOpen);
      Render();
      return;
    }
    auto t = tileNow_.find(id);
    D2D1_RECT_F from = t != tileNow_.end() ? t->second : MenuTile(id, running_);
    SetMode(m);
    host_.sound(Sfx::DecideApp);  // (the launch; a screen picked afterwards is a menu click)
    if (mode_ == Mode::Controller || (mode_ == Mode::Duplicate && dupStreaming_ && !picking_)) StartZoom(from);
  } else if (id == kRunResume) {
    // What runs is already behind: the menu just fades away (over the live
    // duplicated screen), or cross-fades into the controller mode.
    host_.sound(Sfx::HomeClose);
    if (running_ == Mode::Space) spacePicking_ = spaceApp_ == 0;
    bool screen = (running_ == Mode::Duplicate && dupStreaming_) || (running_ == Mode::Space && spaceApp_);
    SetMode(running_);
    if (screen) {
      transPending_ = false;
      transAt_ = 0;
      menuOutAt_ = NowMs();
    } else {
      transMs_ = 360;
      transForward_ = true;  // like unlocking a phone into an app
    }
    Render();
  } else if (id == kRunChange && running_ == Mode::Space) {
    spacePicking_ = true;
    SetMode(Mode::Space);
    host_.sound(Sfx::FolderOpen);
  } else if (id == kRunChange) {
    host_.sound(Sfx::Decide);
    ChangeScreen();
  } else if (id == kRunQuit && running_ == Mode::Space && !spaceQuitOk_) {
    SpaceConfirmQuit([this] {
      spaceQuitOk_ = true;
      Activate(kRunQuit);
      spaceQuitOk_ = false;
    });
    return;
  } else if (id == kRunQuit) {
    host_.sound(Sfx::Quit);
    if (running_ == Mode::Space) {
      if (host_.spaceCloseAll) host_.spaceCloseAll();
      if (host_.spaceShow) host_.spaceShow(0);
      spaceApp_ = 0;
      spacePicking_ = true;
    }
    // The duplicated screen behind fades into the floating icons (not white).
    if ((running_ == Mode::Duplicate || running_ == Mode::Space) && screenUnder_) {
      ReleaseBackground();
      bgFrom_ = screenUnder_;
    }
    int tile = (int)running_ - 1;
    SetRunning(Mode::Menu);
    focus_ = tile;
  } else if (id == kSettings) {
    host_.sound(Sfx::Decide);
    SetMode(Mode::Settings);
  } else if (id >= kBright1 && id < kBright1 + 5) {
    int level = id - kBright1 + 1;
    if (level != brightness_) {
      brightness_ = level;
      host_.sound(Sfx::Slider);
      host_.setBacklight(level);
      host_.saveBrightness(level);
    }
  } else if (id == kSounds) {
    sounds_ = !sounds_;
    toggleAt_[id] = NowMs();
    host_.saveSounds(sounds_);
    if (sounds_) host_.sound(Sfx::ToggleOn);
  } else if (id == kAod) {
    aod_ = !aod_;
    toggleAt_[id] = NowMs();
    host_.sound(aod_ ? Sfx::ToggleOn : Sfx::ToggleOff);
    if (host_.saveAod) host_.saveAod(aod_);
  } else if (id == kSensorBar) {
    sensorBar_ = !sensorBar_;
    toggleAt_[id] = NowMs();
    host_.sound(sensorBar_ ? Sfx::ToggleOn : Sfx::ToggleOff);
    if (host_.saveSensorBar) host_.saveSensorBar(sensorBar_);
  } else if (id >= kSleep0 && id < kSleep0 + 5) {
    int min = kSleepChoices[id - kSleep0];
    if (min != autoSleepMin_) {
      autoSleepMin_ = min;
      lastActivity_ = NowMs();
      host_.sound(Sfx::Slider);
      if (host_.saveAutoSleep) host_.saveAutoSleep(min);
    }
  } else if (id >= kOff0 && id < kOff0 + 5) {
    int min = kOffChoices[id - kOff0];
    if (min != autoOffMin_) {
      autoOffMin_ = min;
      lastActivity_ = NowMs();
      host_.sound(Sfx::Slider);
      if (host_.saveAutoOff) host_.saveAutoOff(min);
    }
  } else if (id >= kStart0 && id < kStart0 + 5) {
    Mode m = (Mode)(id - kStart0);
    if (m != Mode::Menu && !available_[(int)m]) {
      host_.sound(Sfx::Error);
      Toast(L"Ce mode arrive bientôt");
      return;
    }
    if (m != startMode_) {
      startMode_ = m;
      host_.sound(Sfx::Slider);
      if (host_.saveStartMode) host_.saveStartMode(m);
    }
  } else if (id == kBattGraph) {
    host_.sound(Sfx::Popup);
    if (host_.batteryInfo) graphInfo_ = host_.batteryInfo();
    overlayFocus_ = focus_;
    graph_ = true;
    ResetGraphView();
    PopupOpened();
    focus_ = kGraphClose;
  } else if (id == kGraphZoomOut || id == kGraphZoomIn) {
    graphZoomFocus_ = id;
    GraphZoom(id == kGraphZoomIn ? 1 : -1);
  } else if (id == kBattReset) {
    host_.sound(Sfx::Popup);
    overlayFocus_ = focus_;
    confirm_ = std::make_unique<Confirm>(Confirm{
        L"Réinitialiser l'apprentissage ?",
        L"L'autonomie apprise et la courbe de la batterie seront effacées.", L"Réinitialiser", [this] {
          if (host_.resetBattery) host_.resetBattery();
          if (host_.batteryInfo) graphInfo_ = host_.batteryInfo();
          Toast(L"Apprentissage de la batterie réinitialisé");
        }});
    PopupOpened();
    focus_ = kConfirmNo;
  } else if (id >= kScreen0 && id < kScreen0 + (int)screens_.size()) {
    const int index = id - kScreen0;
    if (dupStreaming_ && running_ == Mode::Duplicate) {
      // Changing the duplicated screen: the picker closes as "Resume" does;
      // the same screen again just shows it, another one fades through
      // black (the old screen never shows after the choice) into the new
      // one once its first frame is there.
      const bool same = index == dupIndex_ && screens_[index].name == dupNameRaw_;
      host_.sound(same ? Sfx::HomeClose : Sfx::Decide);
      Snapshot(switchSnap_);  // the picker as it was
      switchSame_ = same;
      switchAt_ = NowMs();
      switchInAt_ = 0;
      switchFrame_ = false;
      transPending_ = false;
      transAt_ = 0;
      zoomAt_ = 0;
      if (same) {
        if (host_.setThumbsLive) host_.setThumbsLive(false);
        picking_ = false;
        SetRunning(Mode::Duplicate);
      } else {
        StartDuplicate(index);
      }
      Render();
      return;
    }
    host_.sound(Sfx::Decide);  // (the tile already played the launch sound)
    D2D1_RECT_F card = ScreenCard(index, (int)screens_.size());
    float cx = (card.left + card.right) / 2;
    StartDuplicate(index);
    StartZoom({cx - 96, card.top + 10, cx + 96, card.top + 118});  // from its thumbnail
  } else if (id == kPwrPadOff) {
    host_.sound(Sfx::Decide);
    BeginPopupClose();
    powerMenu_ = false;
    Toast(L"Extinction du GamePad…");
    if (host_.powerAction) host_.powerAction(PowerAction::PadOff);
    return;
  } else if (id == kPwrScreenOff) {
    host_.sound(Sfx::Decide);
    focus_ = powerReturnFocus_;
    Sleep();
    return;
  } else if (id >= kPwrShutdown && id <= kPwrHibernate) {
    static const wchar_t* kTitle[] = {L"Éteindre le PC ?", L"Redémarrer le PC ?", L"Mettre le PC en veille ?",
                                      L"Mettre le PC en veille prolongée ?"};
    static const wchar_t* kText[] = {L"Les applications ouvertes seront fermées. Le GamePad se déconnectera.",
                                     L"Les applications ouvertes seront fermées. Le GamePad se reconnectera au redémarrage.",
                                     L"Le GamePad se déconnectera jusqu'au réveil du PC.",
                                     L"Le PC enregistre sa session puis s'éteint. Le GamePad se déconnectera."};
    static const wchar_t* kYes[] = {L"Éteindre", L"Redémarrer", L"Veille", L"Veille prolongée"};
    static const PowerAction kAct[] = {PowerAction::PcShutdown, PowerAction::PcRestart, PowerAction::PcSleep,
                                       PowerAction::PcHibernate};
    int k = id - kPwrShutdown;
    host_.sound(Sfx::Popup);
    overlayFocus_ = focus_;
    PowerAction act = kAct[k];
    confirm_ = std::make_unique<Confirm>(Confirm{kTitle[k], kText[k], kYes[k], [this, act] {
                                                   powerMenu_ = false;
                                                   focus_ = powerReturnFocus_;
                                                   ApplyBacklight();
                                                   if (host_.powerAction) host_.powerAction(act);
                                                 }});
    if (act == PowerAction::PcRestart) {  // or restart and leave the pad off
      confirm_->text = L"Les applications ouvertes seront fermées. Le GamePad se rallumera au redémarrage.";
      confirm_->alt = L"Sans le GamePad";
      confirm_->altAction = [this] {
        powerMenu_ = false;
        focus_ = powerReturnFocus_;
        if (host_.powerAction) host_.powerAction(PowerAction::PcRestartNoWake);
      };
    }
    PopupOpened();
    focus_ = kConfirmNo;
  } else if (id == kGraphClose || id == kConfirmNo) {
    Back();
    return;
  } else if (id == kConfirmAlt) {
    BeginPopupClose();
    auto c = std::move(confirm_);
    focus_ = overlayFocus_;
    host_.sound(Sfx::Decide);
    if (c && c->altAction) c->altAction();
  } else if (id == kConfirmYes) {
    BeginPopupClose();
    auto c = std::move(confirm_);
    focus_ = overlayFocus_;
    if (!c || !c->actionSounds) host_.sound(Sfx::Decide);
    if (c && c->action) c->action();
  } else if (id == kBack) {
    Back();
    return;
  }
  Render();
}

void Shell::Back() {
  if (Popup()) BeginPopupClose(/*topOnly=*/true);
  if (confirm_ || graph_) {
    confirm_.reset();
    graph_ = false;
    ResetGraphView();
    focus_ = overlayFocus_;
    host_.sound(Sfx::Cancel);
    Render();
    return;
  }
  if (powerMenu_) {
    powerMenu_ = false;
    focus_ = powerReturnFocus_;
    host_.sound(Sfx::Cancel);
    ApplyBacklight();
    Render();
    return;
  }
  if (mode_ == Mode::Menu || mode_ == Mode::Controller) return;
  if (mode_ == Mode::Space && spaceWaiting_) {  // starting: cancelled
    if (host_.spaceClose) host_.spaceClose(spaceWaiting_);
    // (its capture had started: the app behind the list is captured again)
    if (spaceReadyAt_ && host_.spaceShow) host_.spaceShow(spaceApp_);
    SetSpaceWaiting(0);
    BeginTransition();  // (the launch screen fades away)
    focus_ = kSpaceTile0;
    host_.sound(Sfx::Cancel);
    Render();
    return;
  }
  if (mode_ == Mode::Space && !spaceFolder_.empty()) {
    SpaceCloseFolder();
    Render();
    return;
  }
  host_.sound(mode_ == Mode::Space ? Sfx::FolderClose : Sfx::Cancel);
  int from = mode_ == Mode::Settings ? kSettings : running_ != Mode::Menu ? kRunResume : (int)mode_ - 1;
  SetMode(Mode::Menu);
  focus_ = std::max(from, 0);
  Render();
}

void Shell::StartDuplicate(int index) {
  if (host_.setThumbsLive) host_.setThumbsLive(false);
  picking_ = false;
  dupStreaming_ = true;
  dupName_.clear();
  dupIndex_ = index;
  dupNameRaw_.clear();
  if (index < (int)screens_.size()) {
    const auto& sc = screens_[index];
    dupNameRaw_ = sc.name;
    dupName_ = sc.name.empty() || sc.name == L"Écran" ? std::format(L"Écran {}", index + 1) : sc.name;
  }
  coveredScreen_ = false;
  screenShown = ShowingScreen();
  if (host_.startDuplicate) host_.startDuplicate(index);
  SetRunning(Mode::Duplicate);
}

// What runs. Replacing or quitting it stops it (the controller unplugs the
// virtual controller, stops the screen capture).
void Shell::SetRunning(Mode r) {
  if (r != Mode::Duplicate) dupStreaming_ = false;
  if (r == running_) return;
  running_ = r;
  if (host_.runningChanged) host_.runningChanged(r);
}

// Duplication running: pick another screen (the current one keeps going
// until then).
void Shell::ChangeScreen() {
  BeginTransition();
  mode_ = Mode::Duplicate;
  picking_ = true;
  pressed_ = -1;
  toast_.clear();
  screenThumbs_.clear();
  screens_ = host_.listScreens ? host_.listScreens() : std::vector<ScreenChoice>{};
  focus_ = screens_.empty() ? kBack : kScreen0;
  if (host_.setThumbsLive) host_.setThumbsLive(true);
  ApplyBacklight();
  host_.modeChanged(mode_);
}

void Shell::ShowPowerMenu() {
  if (capture_ || (asleep_ && pcLocked_)) return;
  if (asleep_) {
    EndSleep();
    barShown_ = true, barFrom_ = 0, barChangeAt_ = 0;
  }
  lastActivity_ = NowMs();
  confirm_.reset();
  graph_ = false;
  if (!powerMenu_) powerReturnFocus_ = focus_, PopupOpened(), powerAt_ = popupAt_;
  powerMenu_ = true;
  focus_ = kPwrPadOff;
  host_.sound(Sfx::Popup);
  ApplyBacklight();
  Render();
}

void Shell::Notify(const std::wstring& s) { Toast(s); }

void Shell::ApplyBacklight() {
  // Asleep: 3 for the always-on display; without it the picture fades to
  // black at the current level, then the LCD is turned off by command. The
  // controller mode keeps the backlight at its minimum (screen "off"),
  // except under a popup or while the status bar shows after waking.
  bool popup = capture_ || powerMenu_ || confirm_;
  if (asleep_ && !popup) {
    if (aod_) {
      // Into the always-on display the backlight steps down to 3 one level
      // at a time with the blur-out (5, 4, 3), not at once. (DrawAod calls
      // this every frame meanwhile; a level is sent only when it changes.)
      constexpr int kDimMs = 1800;
      const int64_t t = NowMs() - sleepAt_;
      int level = 3;
      if (t >= 0 && t < kDimMs) level = (int)std::lround(aodFrom_ + (3 - aodFrom_) * (t / (float)kDimMs));
      if (level != aodLevel_) {
        aodLevel_ = level;
        host_.setBacklight(level);
      }
    }
    return;
  }
  aodLevel_ = 0;
  bool fading = transPending_ || transAt_;  // (the screen fades into the controller mode first)
  backlightNow_ = mode_ == Mode::Controller && !popup && !wakeBarUntil_ && !zoomAt_ && !fading ? 1 : brightness_;
  host_.setBacklight(backlightNow_);
}

void Shell::EndSleep() {
  asleep_ = false;
  sleeping = false;
  if (displayOff_) {
    displayOff_ = false;
    if (host_.setDisplay) host_.setDisplay(true);
  }
  if (host_.sleepChanged) host_.sleepChanged(false);
}

bool Shell::WakeScreen() {
  if (!asleep_) return false;
  if (pcLocked_) return true;  // (the input is swallowed: only unlocking wakes it)
  Snapshot(snap_);  // the clock fades out into the screen
  transAt_ = displayOff_ || !aod_ ? 0 : NowMs();  // (from black: nothing to fade from)
  transPending_ = false;
  lastActivity_ = NowMs();
  // The status bar is there at once; in a mode without it (controller,
  // duplicated screen) it stays a moment, then slides away.
  barShown_ = true, barFrom_ = 0, barChangeAt_ = 0;
  bool barless = mode_ == Mode::Controller || (mode_ == Mode::Duplicate && dupStreaming_ && !picking_);
  wakeBarUntil_ = barless ? NowMs() + 2500 : 0;
  EndSleep();
  ApplyBacklight();
  coveredScreen_ = coveredScreen_ || (mode_ == Mode::Duplicate && dupStreaming_);
  Render();
  return true;
}

void Shell::PopupOpened() { popupAt_ = NowMs(); }

// Popup card: scales up from 94 % (or slides up: the power menu, from its
// button) and fades in; the dim behind fades too.
void Shell::PushPopupAnim(D2D1_RECT_F card, float* dimAlpha, bool slide, int64_t at) {
  float a = EaseOut((NowMs() - (at < 0 ? popupAt_ : at)) / (float)kPopupMs);
  if (dimAlpha) *dimAlpha *= a;
  float k = 0.94f + 0.06f * a;
  D2D1_POINT_2F ctr{(card.left + card.right) / 2, (card.top + card.bottom) / 2};
  rt_->SetTransform(slide ? D2D1::Matrix3x2F::Translation(0, (1 - a) * 36) : D2D1::Matrix3x2F::Scale(k, k, ctr));
  rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                       D2D1::IdentityMatrix(), a),
                 nullptr);
}

void Shell::PopPopupAnim() {
  rt_->PopLayer();
  rt_->SetTransform(D2D1::IdentityMatrix());
}

void Shell::Dim(Canvas& c, float alpha) {
  if (!layerOnly_) c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, alpha));
}

// The popups about to close are drawn once, alone (no dim, no status bar),
// into a layer that fades out over the live screen (Draw).
void Shell::BeginPopupClose(bool topOnly) {
  if (!Popup() || !rt_ || !connected_) return;
  topOnly = topOnly && powerMenu_ && (confirm_ || graph_);
  ComPtr<ID2D1BitmapRenderTarget> brt;
  if (FAILED(rt_->CreateCompatibleRenderTarget(brt.GetAddressOf()))) return;
  brt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  ComPtr<ID2D1RenderTarget> main = rt_;
  rt_ = brt;
  auto cur = std::make_tuple(curTarget_, curTargetRadius_, curSeen_);
  int64_t opened = popupAt_, powerOpened = powerAt_;
  popupAt_ = powerAt_ = 0;  // (fully open)
  layerOnly_ = true;
  brt->BeginDraw();
  brt->Clear(D2D1::ColorF(0, 0));
  {
    Canvas c(brt.Get());
    if (graph_) DrawBatteryGraph(c);
    if (powerMenu_ && !topOnly) DrawPowerMenu(c);
    if (confirm_) DrawConfirm(c);
    if (capture_) DrawCapture(c);
  }
  bool ok = SUCCEEDED(brt->EndDraw());
  layerOnly_ = false;
  popupAt_ = opened, powerAt_ = powerOpened;
  std::tie(curTarget_, curTargetRadius_, curSeen_) = cur;
  rt_ = main;
  popOut_.Reset();
  if (ok && SUCCEEDED(brt->GetBitmap(popOut_.GetAddressOf()))) {
    popOutAt_ = NowMs();
    popOutSlide_ = powerMenu_ && !confirm_;
    popOutDim_ = topOnly ? 0.45f : 0.f;
  }
  transPending_ = false;
}

void Shell::Toast(const std::wstring& s) {
  toastAt_ = NowMs();
  toast_ = s;
  toastUntil_ = NowMs() + 2000;
  Render();
}

void Shell::ShowCapture(bool on) {
  if (on && !capture_) host_.sound(Sfx::Popup), PopupOpened();
  if (!on && capture_) BeginPopupClose();
  capture_ = on;
  captureHeld_ = 0;
  ApplyBacklight();
  Render();
}

void Shell::SetCaptureHeld(uint32_t held) {
  if (held == captureHeld_) return;
  captureHeld_ = held;
  Render();
}

void Shell::Tick() {
  if (!connected_) return;
  int64_t now = NowMs();
  if (spaceLostAt_ && now - spaceLostAt_ >= 3000) SpaceChanged();  // (no window came back)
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
  if ((mode_ == Mode::Duplicate && dupStreaming_ && !picking_) || SpaceShowing()) coveredScreen_ = true;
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

// Toast: fades in, and out during its last quarter second.
static void DrawToast(Canvas& c, const std::wstring& text, int64_t shownAt, int64_t until) {
  int64_t now = NowMs();
  float a = std::min(EaseOut((now - shownAt) / 180.f), std::clamp((until - now) / 250.f, 0.f, 1.f));
  float w = c.TextWidth(text, 17) + 48;
  D2D1_RECT_F r{(kW - w) / 2, 340, (kW + w) / 2, 380};
  c.Fill(r, pal::Rgb(0x2e2e2e, 0.86f * a), 20);
  c.Text(text, r, 17, pal::Rgb(0xffffff, a), Align::Center);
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
    if (!toast_.empty()) DrawToast(c, toast_, toastAt_, toastUntil_);
    return;
  }
  if ((mode_ == Mode::Duplicate && dupStreaming_ && !picking_) || SpaceShowing()) {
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
    if (Popup() || (wakeBarUntil_ && NowMs() < wakeBarUntil_)) DrawStatusBar(c);
  } else {
    // Behind the menus: what runs (the duplicated screen, live), else the
    // Wii U Menu's floating icons.
    float in = menuInAt_ ? EaseOut((NowMs() - menuInAt_) / 300.f) : 1.f;
    if (in >= 1) menuInAt_ = 0;
    if ((dupStreaming_ && running_ == Mode::Duplicate) || (running_ == Mode::Space && spaceApp_)) {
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
  if (!toast_.empty()) DrawToast(c, toast_, toastAt_, toastUntil_);
  if (graph_) DrawBatteryGraph(c);
  if (powerMenu_) DrawPowerMenu(c);
  if (confirm_) DrawConfirm(c);
  if (capture_) DrawCapture(c);
}

float Shell::TransProgress() const {
  return transAt_ ? (NowMs() - transAt_) / (float)(transMs_ ? transMs_ : kTransMs) : 1.f;
}

void Shell::StartZoom(D2D1_RECT_F from) {
  Snapshot(zoomBg_);  // (the last frame: the menu as it was)
  zoomFrom_ = from;
  zoomAt_ = NowMs();
  transPending_ = false;
  transAt_ = 0;
}

bool Shell::PushZoom() {
  if (!zoomAt_) return false;
  float k = (NowMs() - zoomAt_) / (float)kZoomMs;
  if (k >= 1) return false;
  float e = EaseOut(k);
  D2D1_RECT_F r{zoomFrom_.left * (1 - e), zoomFrom_.top * (1 - e), zoomFrom_.right + (kW - zoomFrom_.right) * e,
                zoomFrom_.bottom + (kH - zoomFrom_.bottom) * e};
  if (zoomBg_) rt_->DrawBitmap(zoomBg_.Get(), {0, 0, kW, kH}, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  rt_->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  rt_->SetTransform(D2D1::Matrix3x2F::Scale((r.right - r.left) / kW, (r.bottom - r.top) / kH) *
                    D2D1::Matrix3x2F::Translation(r.left, r.top));
  return true;
}

void Shell::PopZoom() {
  rt_->SetTransform(D2D1::IdentityMatrix());
  rt_->PopAxisAlignedClip();
}

// The latest captured frame into screenUnder_; true if there was a new one.
bool Shell::FetchLiveScreen() {
  std::vector<uint8_t> i420, bgra;
  if (!host_.lastScreen || !host_.lastScreen(i420, screenUnderSeq_) || i420.size() != video::kI420Size) return false;
  video::I420ToBgra(i420.data(), bgra);
  if (screenUnder_)
    screenUnder_->CopyFromMemory(nullptr, bgra.data(), video::kWidth * 4);
  else
    rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bgra.data(), video::kWidth * 4,
                      D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                      screenUnder_.GetAddressOf());
  return true;
}

// Another screen picked while duplicating: the picker (snapshot) fades away
// and grows a little like the home menu on "Resume". Same screen: the live
// screen is under it. Another one: black is under it (the old screen is gone,
// its capture stopped), and the new screen fades in from black on its first
// frame (the host drops the old screen's frames when the capture changes).
void Shell::DrawScreenSwitch(Canvas& c) {
  constexpr int kOutMs = 240, kInMs = 280, kWaitMs = 2500;
  const int64_t now = NowMs(), t = now - switchAt_;
  if (switchSame_) {
    DrawLiveScreen(c);
  } else {
    c.Clear(pal::kBlack);
    if (FetchLiveScreen()) switchFrame_ = true;
    if (t >= kOutMs && (switchFrame_ || t > kOutMs + kWaitMs)) {
      if (!switchInAt_) switchInAt_ = now;
      float k = std::min(1.f, (now - switchInAt_) / (float)kInMs);
      if (switchFrame_ && screenUnder_) c.Bitmap(screenUnder_.Get(), {0, 0, kW, kH}, EaseOut(k));
      if (k >= 1) switchAt_ = 0;
    }
  }
  if (t < kOutMs && switchSnap_) {
    float e = EaseOut(t / (float)kOutMs), s = 1 + 0.03f * e;
    rt_->SetTransform(D2D1::Matrix3x2F::Scale(s, s, {kW / 2, kH / 2}));
    c.Bitmap(switchSnap_.Get(), {0, 0, kW, kH}, 1 - e);
    rt_->SetTransform(D2D1::IdentityMatrix());
  } else if (switchSame_) {
    switchAt_ = 0;
  }
  if (!switchAt_) switchSnap_.Reset();
  curSeen_ = false;
}

// The duplicated screen, from its latest captured frame.
void Shell::DrawLiveScreen(Canvas& c, bool clear, float blur) {
  FetchLiveScreen();
  if (clear) c.Clear(pal::kBlack);
  else c.Fill({0, 0, kW, kH}, pal::kBlack);
  if (!screenUnder_) return;
  if (blur > 0.02f) {
    ComPtr<ID2D1DeviceContext> dc;
    rt_.As(&dc);
    if (dc && !liveBlurFx_) dc->CreateEffect(CLSID_D2D1GaussianBlur, liveBlurFx_.GetAddressOf());
    if (dc && liveBlurFx_) {
      liveBlurFx_->SetInput(0, screenUnder_.Get());
      liveBlurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 4.f * blur);
      liveBlurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
      liveBlurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED);
      dc->DrawImage(liveBlurFx_.Get());
      liveBlurFx_->SetInput(0, nullptr);
      return;
    }
  }
  c.Bitmap(screenUnder_.Get(), {0, 0, kW, kH});
}

// Soft dots drifting slowly upwards. Straight up on purpose: the GamePad
// decodes in place and only motion vectors pointing right/down are safe; rising
// content is predicted from below.
void Shell::StepParticles() {
  int64_t now = NowMs();
  float dt = animLast_ ? std::clamp((now - animLast_) / 1000.f, 0.f, 0.1f) : 0.f;
  animLast_ = now;
  static std::mt19937 rng{12345};
  auto rnd = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
  if (particles_.empty()) {
    for (int i = 0; i < 34; ++i) {
      float r = rnd(5, 24);
      particles_.push_back({rnd(0, kW), rnd(0, kH), r, rnd(5, 16) * (1.2f - r / 40), rnd(0.3f, 0.8f), i % 3 != 0});
    }
  }
  for (auto& p : particles_) {
    p.y -= p.speed * dt;
    if (p.y + p.r < kBarH) {
      p.y = kH + p.r;
      p.x = rnd(0, kW);
    }
  }
}

void Shell::DrawParticles(Canvas& c) {
  if (!dot_[0]) {
    // 64x64 soft disk (premultiplied): white, and a pale accent tint.
    constexpr int N = 64;
    std::vector<uint32_t> px(N * N);
    for (int t = 0; t < 2; ++t) {
      int cr = t ? 0x9c : 0xff, cg = t ? 0xdc : 0xff, cb = t ? 0xf6 : 0xff;
      for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
          float dx = (x + 0.5f) / N * 2 - 1, dy = (y + 0.5f) / N * 2 - 1, d = std::sqrt(dx * dx + dy * dy);
          float a = d >= 1 ? 0 : (1 - d) * (1 - d) * 0.6f + (d < 0.7f ? 0.4f : 0.4f * (1 - d) / 0.3f);
          int A = (int)(std::clamp(a, 0.f, 1.f) * 255);
          px[y * N + x] = (uint32_t)A << 24 | (uint32_t)(cr * A / 255) << 16 | (uint32_t)(cg * A / 255) << 8 | (uint32_t)(cb * A / 255);
        }
      auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
      rt_->CreateBitmap({N, N}, px.data(), N * 4, bp, dot_[t].GetAddressOf());
    }
  }
  for (auto& p : particles_) {
    if (!dot_[p.tint]) continue;
    c.rt()->DrawBitmap(dot_[p.tint].Get(), {p.x - p.r, p.y - p.r, p.x + p.r, p.y + p.r}, p.alpha,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
}

void Shell::StepAnim() {
  int64_t now = NowMs();
  animDt_ = animStepLast_ ? std::clamp((now - animStepLast_) / 1000.f, 0.f, 0.1f) : 0.1f;
  animStepLast_ = now;
  StepScroll(animDt_);
  StepGraph(animDt_);
  StepParticles();
}

// Wii U Menu background: white while the icons load, then they fade in.
// Without the dump: the drifting dots.
void Shell::DrawBackground(Canvas& c) {
  const int64_t now = NowMs();
  bgDrawn_ = true;
  // Fading in over what was behind before (the duplicated screen just quit,
  // as it was shown: dimmed), else from white.
  auto base = [&] {
    if (bgFrom_) {
      c.Bitmap(bgFrom_.Get(), {0, 0, kW, kH});
      c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.35f));
    } else {
      c.VGradient({0, 0, kW, kH}, pal::Rgb(0xf8f9f9), pal::Rgb(0xedeff0));
    }
  };
  if (bgPack_.empty() || (bg_ && bg_->failed())) {
    bgFrom_.Reset();
    base();
    DrawParticles(c);
    return;
  }
  base();
  if (!bg_) bg_ = std::make_unique<FloatBackground>();
  if (!bg_->ready()) {
    bg_->Start(bgPack_);
    return;
  }
  if (!bgReadyAt_) bgReadyAt_ = now;
  const int stride = video::kWidth * 4;
  if (bgPixels_.size() != (size_t)stride * video::kHeight) bgPixels_.resize((size_t)stride * video::kHeight);
  LARGE_INTEGER b0, b1, bf;
  QueryPerformanceFrequency(&bf);
  QueryPerformanceCounter(&b0);
  // Its clock only runs while it is shown: it comes back where it was.
  bgTime_ += bgLast_ ? std::clamp((now - bgLast_) / 1000.0, 0.0, 0.1) : 0.0;
  bgLast_ = now;
  bool rendered = bg_->Render(bgTime_, bgPixels_.data(), stride);
  QueryPerformanceCounter(&b1);
  bgUs += (b1.QuadPart - b0.QuadPart) * 1000000 / bf.QuadPart;
  if (!rendered) return;
  if (!bgBitmap_)
    rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bgPixels_.data(), stride,
                      D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                      bgBitmap_.GetAddressOf());
  else
    bgBitmap_->CopyFromMemory(nullptr, bgPixels_.data(), stride);
  float in = EaseOut((now - bgReadyAt_) / (float)kBgFadeMs);
  if (bgBitmap_) c.Bitmap(bgBitmap_.Get(), {0, 0, kW, kH}, in);
  if (in >= 1) bgFrom_.Reset();
}

void Shell::ReleaseBackground() {
  bgLast_ = 0;
  bgFrom_.Reset();
  if (!bg_ && !bgBitmap_) return;
  bg_.reset();
  bgBitmap_.Reset();
  std::vector<uint8_t>().swap(bgPixels_);
  bgReadyAt_ = 0;
  bgLast_ = 0;
  bgFrom_.Reset();
}

// Wii U selection frame: cyan, softly glowing and pulsing; glides to the new
// item when the focus moves.
void Shell::DrawCursor(Canvas& c) {
  if (!curSeen_ || touchMode_) {
    curHas_ = false;
    return;
  }
  if (!curHas_) {
    curRect_ = curTarget_;
    curRadius_ = curTargetRadius_;
    curHas_ = true;
  } else {
    float k = 1 - std::exp(-std::max(animDt_, 0.001f) * 24);
    curRect_.left += (curTarget_.left - curRect_.left) * k;
    curRect_.top += (curTarget_.top - curRect_.top) * k;
    curRect_.right += (curTarget_.right - curRect_.right) * k;
    curRect_.bottom += (curTarget_.bottom - curRect_.bottom) * k;
    curRadius_ += (curTargetRadius_ - curRadius_) * k;
  }
  float pulse = 0.5f + 0.5f * std::sin((NowMs() % 1300) / 1300.f * 6.2832f);
  const D2D1_RECT_F& r = curRect_;
  c.Stroke(Grow(r, 3.5f), pal::Rgb(0x22c4ff, 0.10f + 0.12f * pulse), 7, curRadius_ + 3.5f);
  c.Stroke(Grow(r, 1.5f), pal::Rgb(0x22c4ff, 0.30f + 0.25f * pulse), 3.5f, curRadius_ + 1.5f);
  c.Stroke(r, pal::Rgb(0x0bb0ef), 3, curRadius_);
  c.Stroke(Grow(r, -2), pal::Rgb(0xffffff, 0.55f + 0.25f * pulse), 1, std::max(1.f, curRadius_ - 2));
}

void Shell::UpdateAnimating() {
  if (!connected_) {
    if (animating_) {
      animating_ = false;
      animLast_ = 0;
      if (host_.setAnimating) host_.setAnimating(false);
    }
    return;
  }
  bool popup = capture_ || powerMenu_ || confirm_;
  bool fading = asleep_ && !aod_ && !displayOff_ && NowMs() - sleepAt_ < kSleepFadeMs + 300;
  bool want = (!asleep_ && (mode_ != Mode::Controller || popup || transAt_) && !ShowingScreen()) || (asleep_ && aod_) ||
              fading || OverlayAnimating();
  if (want == animating_) return;
  animating_ = want;
  if (!want) animLast_ = 0;
  if (host_.setAnimating) host_.setAnimating(want);
}

// Marks the focused item: the cursor is drawn over everything afterwards.
void Shell::DrawFocus(Canvas& c, const Item& it, float radius) {
  (void)c;
  if (it.id != focus_ || touchMode_) return;
  curTarget_ = Grow(it.r, 4);
  curTargetRadius_ = radius;
  curSeen_ = true;
}

// The scenes call this where the bar belongs; it slides in from the top when
// it was not shown, and slides out (DrawStatusBarAt from Draw) when a scene
// stops drawing it.
void Shell::DrawStatusBar(Canvas& c) {
  if (layerOnly_) return;
  barWanted_ = true;
  DrawStatusBarAt(c);
}

void Shell::DrawStatusBarAt(Canvas& c) {
  if (barOffset_ <= -kBarH - 0.5f) return;
  rt_->SetTransform(D2D1::Matrix3x2F::Translation(0, barOffset_));
  DrawStatusBarContent(c);
  rt_->SetTransform(D2D1::IdentityMatrix());
}

void Shell::DrawStatusBarContent(Canvas& c) {
  c.VGradient({0, 0, kW, kBarH}, pal::Rgb(0xffffff), pal::Rgb(0xeeeeee));
  c.Line({0, kBarH}, {kW, kBarH}, pal::kCardBorder);
  // Left: user picture + signal.
  D2D1_RECT_F pic{10, 5, 40, 35};
  if (status_.userPicture != userPicPath_) {
    userPicPath_ = status_.userPicture;
    userPic_ = userPicPath_.empty() ? nullptr : LoadBitmapFile(rt_.Get(), userPicPath_);
  }
  if (userPic_) {
    ComPtr<ID2D1RoundedRectangleGeometry> clip;
    D2D()->CreateRoundedRectangleGeometry({pic, 7, 7}, clip.GetAddressOf());
    ComPtr<ID2D1Layer> layer;
    rt_->CreateLayer(layer.GetAddressOf());
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip.Get()), layer.Get());
    c.Bitmap(userPic_.Get(), pic);
    rt_->PopLayer();
    c.Stroke(pic, pal::kCardBorder, 1, 7);
  } else {
    c.IconUser(pic, pal::kTextDim);
  }
  c.Text(status_.userName, {48, 0, 260, kBarH}, 15, pal::kText);
  float nameW = std::min(212.f, c.TextWidth(status_.userName, 15));
  float sx = 56 + nameW;
  c.IconSignal({sx, 12, sx + 22, 30}, status_.signalBars, pal::kAccent, pal::Rgb(0xc8c8c8));
  if (status_.rssi) c.Text(std::format(L"{} dBm", status_.rssi), {sx + 28, 0, sx + 110, kBarH}, 14, pal::kTextDim);

  // Right: PC name, date & time, battery (far right).
  float x = kW - 12;
  batteryHit_ = {};
  if (status_.batteryPct >= 0 || status_.charging || status_.batteryFull) {
    // Charging: no percentage (the reading is meaningless then), an animated
    // icon, and the time to full once learned. On battery: the time left once
    // learned (touch: percentage for 3 s), else the percentage.
    std::wstring txt;
    int level;
    if (status_.charging) {
      animPhase_ = (int)(NowMs() / kAnimMs % 5);
      level = animPhase_ * 25;
      if (status_.chargeMinutes >= 0) txt = Dur(status_.chargeMinutes);
    } else if (status_.batteryFull) {
      level = 100;
      txt = L"100 %";
    } else {
      level = status_.batteryPct;
      bool time = status_.batteryMinutes >= 0 && NowMs() >= showPctUntil_;
      txt = time ? Dur(status_.batteryMinutes) : std::format(L"{} %", status_.batteryPct);
    }
    float right = x;
    float w = c.TextWidth(txt, 15);
    c.Text(txt, {x - w, 0, x, kBarH}, 15, pal::kText);
    x -= w + (txt.empty() ? 0 : 6);
    // The bolt stays while plugged in, charge done included.
    c.IconBattery({x - 34, 12, x, 28}, level, status_.charging || status_.batteryFull,
                  status_.batteryAlert && !status_.charging ? pal::kRed : pal::kText);
    batteryHit_ = {x - 44, 0, std::min(kW, right + 12), kBarH};
    x -= 34 + 18;
  }
  std::wstring dt = DateText() + L"  " + TimeText();
  float w = c.TextWidth(dt, 15);
  c.Text(dt, {x - w, 0, x, kBarH}, 15, pal::kText);
  x -= w + 18;
  w = c.TextWidth(status_.pcName, 15);
  c.Text(status_.pcName, {x - w, 0, x, kBarH}, 15, pal::kTextDim);
}

// Tile rectangles glide when the layout changes (a mode starts or quits).
D2D1_RECT_F Shell::TileRect(int id, D2D1_RECT_F target) {
  float k = EaseOut((NowMs() - layoutAt_) / 380.f);
  auto it = tileFrom_.find(id);
  D2D1_RECT_F a = it == tileFrom_.end() ? target : it->second;
  D2D1_RECT_F r{a.left + (target.left - a.left) * k, a.top + (target.top - a.top) * k,
                a.right + (target.right - a.right) * k, a.bottom + (target.bottom - a.bottom) * k};
  tileNow_[id] = r;
  return r;
}

void Shell::DrawMenu(Canvas& c) {
  static const wchar_t* titles[] = {L"Manette", L"Duplication", L"Second écran", L"Second espace"};
  static const wchar_t* subs[] = {L"Le GamePad devient\nune manette", L"Affiche un écran\ndu PC",
                                  L"Un écran de plus\npour Windows", L"Lance des applis\nsur le GamePad"};
  const int64_t now = NowMs();
  // The tiles glide only when the layout changes on screen (a mode quits);
  // the menu coming back shows them in place at once.
  const bool continued = menuPrev_;
  menuWasDrawn_ = true;
  if ((int)running_ != layoutKey_) {
    tileFrom_ = continued ? tileNow_ : std::map<int, D2D1_RECT_F>{};
    layoutKey_ = (int)running_;
    layoutAt_ = continued ? now : 0;
  }
  const float shown = EaseOut((now - layoutAt_) / 380.f);  // layout progress
  auto icon = [&](int id, D2D1_RECT_F box, D2D1_COLOR_F ic) {
    switch (id) {
      case kTileController: {
        float h = box.bottom - box.top, w = std::min(box.right - box.left, h * 1.8f), cx = (box.left + box.right) / 2;
        c.IconGamepad({cx - w / 2, box.top + h * 0.1f, cx + w / 2, box.bottom - h * 0.1f}, ic, pal::kWhite);
        break;
      }
      case kTileDuplicate: c.IconMonitors(box, ic, true); break;
      case kTileExtend: c.IconExtend(box, ic); break;
      case kTileSpace: c.IconSpace(box, ic); break;
    }
  };
  // The running mode: a panel across the top.
  const int run = running_ != Mode::Menu ? (int)running_ - 1 : -1;
  if (run >= 0) {
    D2D1_RECT_F r = TileRect(run, kRunPanel);
    Glass(c, r, 18, false);
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), shown),
                   nullptr);
    float ih = r.bottom - r.top - 36, iw = ih * 1.1f;
    icon(run, {r.left + 22, r.top + 18, r.left + 22 + iw, r.bottom - 18}, pal::kAccent);
    float tx = r.left + 40 + iw;
    c.Text(titles[run], {tx, r.top + 14, r.right - 20, r.top + 48}, 24, pal::kText, Align::Left, true);
    D2D1_RECT_F pill{tx + c.TextWidth(titles[run], 24, true) + 12, r.top + 21, 0, r.top + 41};
    pill.right = pill.left + c.TextWidth(L"En cours", 12, true) + 20;
    c.Fill(pill, pal::Rgb(0x2fb04a), 10);
    c.Text(L"En cours", pill, 12, pal::kWhite, Align::Center, true);
    const auto buttons = RunButtons((running_ == Mode::Duplicate && screens_.size() != 1) || running_ == Mode::Space);
    // The line under the title stops before the buttons beside it (many apps
    // open: their names went under them).
    float right = r.right - 20;
    for (auto& [id, b] : buttons)
      if (b.top < r.top + 70 && b.bottom > r.top + 48) right = std::min(right, b.left - 12);
    if (running_ == Mode::Space) {
      // The apps open, side by side (and what they started: a game from Big Picture).
      std::vector<std::wstring> icons;
      for (auto& run : spaceRuns_) {
        icons.push_back(run.icon);
        for (auto& m : run.more)
          if (std::find(icons.begin(), icons.end(), m) == icons.end()) icons.push_back(m);
      }
      constexpr float kIcon = 22, kGap = 6;
      float x = tx;
      for (size_t i = 0; i < icons.size(); ++i) {
        if (x + kIcon > right) {  // (no room left: how many more)
          c.Text(std::format(L"+{}", icons.size() - i), {x, r.top + 48, right + 30, r.top + 72}, 14, pal::kTextDim);
          break;
        }
        if (ID2D1Bitmap* b = SpaceIcon(icons[i])) c.Bitmap(b, {x, r.top + 49, x + kIcon, r.top + 49 + kIcon});
        else c.Fill({x, r.top + 49, x + kIcon, r.top + 49 + kIcon}, pal::Rgb(0xd8dde2), 5);
        x += kIcon + kGap;
      }
    } else {
      std::wstring detail = running_ == Mode::Duplicate ? (dupName_.empty() ? L"Écran du PC" : dupName_)
                            : vpad_                   ? L"Manette Switch Pro branchée sur le PC"
                                                      : L"Manette virtuelle indisponible";
      c.Text(Ellipsize(c, detail, right - tx, 14), {tx, r.top + 48, right, r.top + 70}, 14, pal::kTextDim);
    }
    for (auto& [id, b] : buttons) {
      Item it{b, id};
      DrawFocus(c, it, 26);
      GlossButton(c, b, 23, id == pressed_);
      const wchar_t* label = id == kRunResume ? L"Reprendre"
                             : id == kRunChange ? (running_ == Mode::Space ? L"Applis" : L"Changer d'écran")
                                                : L"Quitter";
      c.Text(label, b, 17, id == kRunQuit ? pal::kRed : pal::kText, Align::Center, id == kRunResume);
    }
    rt_->PopLayer();
  }
  for (auto& it : MenuItems()) {
    bool focused = it.id == focus_ && !touchMode_, pressed = it.id == pressed_;
    if (it.id == kSettings) {
      DrawFocus(c, it, 32);
      GlossButton(c, it.r, 28, pressed);
      c.IconGear({it.r.left + 18, it.r.top + 15, it.r.left + 48, it.r.top + 45}, pal::kTextDim);
      c.Text(L"Paramètres", {it.r.left + 60, it.r.top, it.r.right - 10, it.r.bottom}, 19, pal::kText);
      continue;
    }
    if (it.id >= 4) continue;  // (panel buttons: above)
    D2D1_RECT_F r = TileRect(it.id, it.r);
    bool avail = available_[(int)TileMode(it.id)];
    if (focused) {
      curTarget_ = Grow(r, 5);
      curTargetRadius_ = 23;
      curSeen_ = true;
    }
    Glass(c, r, 18, pressed);
    // Laid out by proportion: the tiles shrink when a mode runs.
    float h = r.bottom - r.top;
    D2D1_COLOR_F ic = avail ? pal::kAccent : pal::Rgb(0xb4b4b4);
    // The icon keeps its proportions (110 x 100, as drawn in the 4-tile row), centred.
    float ih = h * 0.40f, iw = std::min(ih * 1.1f, r.right - r.left - 40), cx = (r.left + r.right) / 2;
    icon(it.id, {cx - iw / 2, r.top + h * 0.09f, cx + iw / 2, r.top + h * 0.09f + iw / 1.1f}, ic);
    c.Text(titles[it.id], {r.left + 8, r.top + h * 0.53f, r.right - 8, r.top + h * 0.67f}, 21,
           avail ? pal::kText : pal::kTextDim, Align::Center, true);
    c.Text(subs[it.id], {r.left + 8, r.top + h * 0.66f, r.right - 8, r.bottom - 6}, 14, pal::kTextDim, Align::Center);
    if (!avail) {
      D2D1_RECT_F b{r.right - 78, r.top + 10, r.right - 10, r.top + 32};
      c.Fill(b, pal::kOrange, 11);
      c.Text(L"Bientôt", b, 13, pal::kWhite, Align::Center, true);
    }
  }
}

void Shell::DrawSettings(Canvas& c) {
  c.Text(L"Paramètres", {30, 46, kW - 30, 90}, 26, pal::kText, Align::Left, true);
  rt_->PushAxisAlignedClip({0, kListTop - 6, kW, kListBottom + 4}, D2D1_ANTIALIAS_MODE_ALIASED);
  auto row = [&](int i) {
    float y = kListTop + i * kRowPitch - scroll_;
    D2D1_RECT_F r{20, y, kListRight, y + kRowH};
    Glass(c, r, 16);
    return r;
  };
  D2D1_RECT_F r = row(0);
  c.Text(L"Luminosité de l'écran", {44, r.top, 400, r.bottom}, 19, pal::kText);
  r = row(1);
  c.Text(L"Sons de l'interface", {44, r.top, 400, r.bottom}, 19, pal::kText);
  r = row(2);
  c.Text(L"Barre de capteurs", {44, r.top + 8, 400, r.top + 38}, 19, pal::kText);
  c.Text(L"Émetteur infrarouge en haut du GamePad", {44, r.top + 38, 400, r.top + 62}, 13, pal::kTextDim);
  r = row(3);
  c.Text(L"Écran de veille", {44, r.top + 8, 420, r.top + 38}, 19, pal::kText);
  c.Text(L"Heure, date et batterie quand le GamePad est en veille", {44, r.top + 38, 520, r.top + 62}, 13, pal::kTextDim);
  r = row(4);
  c.Text(L"Veille automatique", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Dans le menu, sans mode ouvert", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);
  r = row(5);
  c.Text(L"Extinction automatique", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Sur batterie, sans utilisation", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);
  r = row(6);
  c.Text(L"Au démarrage", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Écran affiché à la connexion", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);
  r = row(7);
  c.Text(L"Batterie", {44, r.top + 8, 300, r.top + 38}, 19, pal::kText);
  std::wstring learn = graphInfo_.fullMinutes >= 0
                           ? L"Autonomie complète : environ " + Dur(graphInfo_.fullMinutes)
                           : L"Apprentissage de l'autonomie en cours";
  c.Text(learn, {44, r.top + 38, 360, r.top + 62}, 13, pal::kTextDim);

  auto toggle = [&](const Item& it, bool on) {
    DrawFocus(c, it, 22);
    float rad = (it.r.bottom - it.r.top) / 2;
    // The knob slides and the colour cross-fades when it flips.
    auto at = toggleAt_.find(it.id);
    float k = at == toggleAt_.end() ? 1.f : EaseOut((NowMs() - at->second) / 180.f);
    float p = on ? k : 1 - k;  // 0 = off, 1 = on
    c.Fill(it.r, pal::Rgb(0xd2d2d2), rad);
    if (p > 0) c.Fill(it.r, pal::Rgb(0x00a6e0, p), rad);
    float kx = it.r.left + rad + (it.r.right - it.r.left - 2 * rad) * p;
    c.Shadow({kx - rad + 4, it.r.top + 4, kx + rad - 4, it.r.bottom - 4}, rad - 4, 2);
    c.Circle({kx, (it.r.top + it.r.bottom) / 2}, rad - 4, pal::kWhite);
    c.Text(on ? L"Oui" : L"Non", {it.r.left - 70, it.r.top, it.r.left - 12, it.r.bottom}, 17, pal::kTextDim, Align::Right);
  };
  static const wchar_t* kStartNames[] = {L"Menu", L"Manette", L"Duplication", L"2e écran", L"2e espace"};
  for (auto& it : SettingsItems()) {
    if (it.id >= kBright1 && it.id < kBright1 + 5) {
      int level = it.id - kBright1 + 1;
      bool on = level <= brightness_;
      DrawFocus(c, it, 14);
      if (on) {
        c.VGradient(it.r, pal::Rgb(0x3cc8f4), pal::Rgb(0x0092d2), 10);
        c.Stroke(it.r, pal::kAccentDark, 1, 10);
      } else {
        GlossButton(c, it.r, 10, it.id == pressed_);
      }
      c.Text(std::to_wstring(level), it.r, 22, on ? pal::kWhite : pal::kTextDim, Align::Center, true);
    } else if (it.id == kSounds) {
      toggle(it, sounds_);
    } else if (it.id == kSensorBar) {
      toggle(it, sensorBar_);
    } else if (it.id == kAod) {
      toggle(it, aod_);
    } else if ((it.id >= kSleep0 && it.id < kSleep0 + 5) || (it.id >= kOff0 && it.id < kOff0 + 5)) {
      bool off = it.id >= kOff0;
      int min = off ? kOffChoices[it.id - kOff0] : kSleepChoices[it.id - kSleep0];
      bool sel = min == (off ? autoOffMin_ : autoSleepMin_);
      DrawFocus(c, it, 14);
      if (sel) {
        c.VGradient(it.r, pal::Rgb(0x3cc8f4), pal::Rgb(0x0092d2), 10);
        c.Stroke(it.r, pal::kAccentDark, 1, 10);
      } else {
        GlossButton(c, it.r, 10, it.id == pressed_);
      }
      c.Text(ChoiceName(min), it.r, 14, sel ? pal::kWhite : pal::kText, Align::Center, sel);
    } else if (it.id >= kStart0 && it.id < kStart0 + 5) {
      int m = it.id - kStart0;
      bool sel = m == (int)startMode_, avail = m == 0 || available_[m];
      DrawFocus(c, it, 14);
      if (sel) {
        c.VGradient(it.r, pal::Rgb(0x3cc8f4), pal::Rgb(0x0092d2), 10);
        c.Stroke(it.r, pal::kAccentDark, 1, 10);
      } else if (avail) {
        GlossButton(c, it.r, 10, it.id == pressed_);
      } else {
        c.Fill(it.r, pal::Rgb(0xffffff, 0.45f), 10);
        c.Stroke(it.r, pal::Rgb(0xc8ccd0, 0.6f), 1, 10);
      }
      c.Text(kStartNames[m], it.r, 14, sel ? pal::kWhite : avail ? pal::kText : pal::Rgb(0xbbbbbb), Align::Center, sel);
    } else if (it.id == kBattGraph || it.id == kBattReset) {
      DrawFocus(c, it, 26);
      GlossButton(c, it.r, 24, it.id == pressed_);
      c.Text(it.id == kBattGraph ? L"Courbe" : L"Réinitialiser", it.r, 17, pal::kText, Align::Center);
    }
  }
  rt_->PopAxisAlignedClip();
  // The cursor stays inside the list while it scrolls.
  if (curSeen_ && focus_ != kBack) {
    curTarget_.top = std::max(curTarget_.top, kListTop - 5);
    curTarget_.bottom = std::min(curTarget_.bottom, kListBottom + 5);
    if (curTarget_.bottom - curTarget_.top < 12) curSeen_ = false;
  }
  DrawScrollbar(c);

  for (auto& it : BaseItems()) {
    if (it.id != kBack) continue;
    DrawFocus(c, it, 32);
    GlossButton(c, it.r, 28, it.id == pressed_);
    c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
  }
}

// Wii U style scrollbar: white pill track with a glossy grip, arrows above
// and below (touch: arrows step a row, the grip drags).
void Shell::DrawScrollbar(Canvas& c) {
  const D2D1_RECT_F& t = kBarTrack;
  const float cx = (t.left + t.right) / 2;
  auto arrow = [&](float y, bool up) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(D2D()->CreatePathGeometry(g.GetAddressOf())) || FAILED(g->Open(sink.GetAddressOf()))) return;
    float d = up ? -1.f : 1.f;
    sink->BeginFigure({cx - 8, y - 4 * d}, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine({cx + 8, y - 4 * d});
    sink->AddLine({cx, y + 6 * d});
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    ComPtr<ID2D1SolidColorBrush> b;
    rt_->CreateSolidColorBrush(pal::Rgb(0x8a9096), b.GetAddressOf());
    rt_->FillGeometry(g.Get(), b.Get());
  };
  arrow(kListTop + 10, true);
  arrow(kListBottom - 10, false);
  c.Fill(t, pal::Rgb(0xffffff, 0.78f), 10);
  c.Stroke(t, pal::Rgb(0x9ca2a8, 0.8f), 1, 10);
  float track = t.bottom - t.top, view = kListBottom - kListTop;
  float grip = std::max(34.f, track * view / (view + kMaxScroll));
  float pos = std::clamp(scroll_ / kMaxScroll, 0.f, 1.f), y = t.top + pos * (track - grip);
  // Rubber band: the grip shrinks past the ends.
  float over = scroll_ < 0 ? -scroll_ : scroll_ > kMaxScroll ? scroll_ - kMaxScroll : 0;
  float gh = std::max(18.f, grip - over * 0.5f);
  if (scroll_ > kMaxScroll) y = t.bottom - gh;
  D2D1_RECT_F g{t.left + 2, y + 2, t.right - 2, y + gh - 2};
  GlossButton(c, g, 7, barDrag_);
  float my = (g.top + g.bottom) / 2;
  for (int i = -1; i <= 1; ++i) c.Line({cx - 4, my + i * 4.f}, {cx + 4, my + i * 4.f}, pal::Rgb(0x9aa0a6), 1.2f);
}

void Shell::DrawBatteryGraph(Canvas& c) {
  D2D1_RECT_F card{30, 52, kW - 30, 468};
  Dim(c, 0.4f * EaseOut((NowMs() - popupAt_) / (float)kPopupMs));
  PushPopupAnim(card, nullptr);
  Glass(c, card, 20, false, 0.95f);
  c.Text(L"Batterie", {card.left + 24, 60, card.right - 24, 96}, 22, pal::kText, Align::Left, true);

  // Visible window: [t0, t1], the whole history (3 to 24 h) when zoomed out.
  const auto& pts = graphInfo_.points;
  const int64_t now = (int64_t)time(nullptr);
  const float span = std::max(60.f, graphSpan_);
  const int64_t t1 = now - (int64_t)graphBack_, t0 = t1 - (int64_t)span;
  D2D1_RECT_F g = kGraphPlot;
  auto X = [&](int64_t t) { return g.left + (float)(t - t0) / (float)(t1 - t0) * (g.right - g.left); };
  auto Y = [&](int pct) { return g.bottom - pct / 100.f * (g.bottom - g.top); };
  for (int p = 0; p <= 100; p += 25) {
    c.Line({g.left, Y(p)}, {g.right, Y(p)}, pal::Rgb(0xe2e2e2));
    if (p % 50 == 0)
      c.Text(std::format(L"{} %", p), {card.left + 8, Y(p) - 10, g.left - 8, Y(p) + 10}, 12, pal::kTextDim, Align::Right);
  }
  // Time axis: a "nice" step (5 min .. 6 h) giving about 6 labels, aligned on local time.
  int64_t step = 6 * 3600;
  for (int64_t s : {300, 600, 900, 1800, 3600, 2 * 3600, 3 * 3600, 6 * 3600})
    if (span / s <= 6.5f) {
      step = s;
      break;
    }
  tm lnow, gnow;
  time_t tn = (time_t)now;
  localtime_s(&lnow, &tn);
  gmtime_s(&gnow, &tn);
  const int64_t tz = (int64_t)(_mkgmtime(&lnow) - _mkgmtime(&gnow));  // local offset, DST included
  rt_->PushAxisAlignedClip(D2D1::RectF(g.left - 34, g.top - 2, g.right + 34, g.bottom + 24), D2D1_ANTIALIAS_MODE_ALIASED);
  for (int64_t t = ((t0 + tz) / step + 1) * step - tz; t <= t1; t += step) {
    time_t tt = (time_t)t;
    tm lt;
    localtime_s(&lt, &tt);
    float x = X(t);
    c.Line({x, g.top}, {x, g.bottom}, pal::Rgb(0xeeeeee));
    c.Text(std::format(L"{:02}:{:02}", lt.tm_hour, lt.tm_min), {x - 30, g.bottom + 4, x + 30, g.bottom + 22}, 12,
           pal::kTextDim, Align::Center);
  }
  rt_->PopAxisAlignedClip();
  c.Line({g.left, g.bottom}, {g.right, g.bottom}, pal::kCardBorder);
  rt_->PushAxisAlignedClip(D2D1::RectF(g.left, g.top - 2, g.right, g.bottom + 2), D2D1_ANTIALIAS_MODE_ALIASED);
  bool any = false;
  for (size_t i = 0; i + 1 < pts.size(); ++i) {
    const auto& a = pts[i];
    const auto& b = pts[i + 1];
    if (b.t < t0 || a.t > t1 || b.t - a.t > 180) continue;  // outside the window, or a gap: the pad was off
    float xa = X(a.t), xb = X(b.t);
    if (a.state == 2) {
      c.Fill({xa, g.top, xb, g.bottom}, pal::Rgb(0x3cb43c, 0.16f));
      any = true;
    } else if (a.pct >= 0) {
      int pb = b.pct >= 0 ? b.pct : a.pct;
      c.Line({xa, Y(a.pct)}, {xb, Y(pb)}, a.state == 3 ? pal::kGreen : pal::kAccent, 2.5f);
      any = true;
    }
  }
  rt_->PopAxisAlignedClip();
  if (!any) c.Text(L"Pas encore de mesures sur cette période", g, 15, pal::kTextDim, Align::Center);

  std::wstring l1 = graphInfo_.fullMinutes >= 0
                        ? L"Autonomie d'une charge complète : environ " + Dur(graphInfo_.fullMinutes)
                        : L"Autonomie : pas encore assez de mesures (au moins 30 min sur batterie)";
  std::wstring l2 = graphInfo_.chargeMinutes >= 0
                        ? L"Charge complète : environ " + Dur(graphInfo_.chargeMinutes)
                        : L"Durée de charge : apprise après une charge suivie jusqu'au bout";
  std::wstring l3 = graphInfo_.learnedHours > 0
                        ? L"Appris sur " + Dur((int)(graphInfo_.learnedHours * 60)) + L" d'utilisation sur batterie"
                        : L"";
  c.Text(l1, {card.left + 24, 342, card.right - 24, 364}, 15, pal::kText);
  c.Text(l2, {card.left + 24, 364, card.right - 24, 386}, 15, pal::kText);
  c.Text(l3, {card.left + 24, 386, card.right - 24, 408}, 13, pal::kTextDim);
  c.Text(L"En vert : en charge", {card.left + 24, 418, card.left + 300, 450}, 13, pal::kTextDim);
  // Zoom label: the span of the target level.
  {
    auto spans = GraphSpans();
    float s = spans[std::clamp(graphLevel_, 0, (int)spans.size() - 1)];
    std::wstring label = graphLevel_ == 0 ? L"Tout" : s >= 3600 ? std::format(L"{:g} h", s / 3600) : std::format(L"{:g} min", s / 60);
    c.Text(label, kGraphLabel, 15, pal::kTextDim, Align::Center);
  }
  const int levels = (int)GraphSpans().size();
  for (auto& it : Items()) {
    if (it.id == kGraphZoomOut || it.id == kGraphZoomIn) {
      const bool out = it.id == kGraphZoomOut, limit = out ? graphLevel_ == 0 : graphLevel_ >= levels - 1;
      DrawFocus(c, it, 17);
      GlossButton(c, it.r, 15, it.id == pressed_);
      c.Text(out ? L"−" : L"+", it.r, 24, limit ? pal::Rgb(0xbbbbbb) : pal::kText, Align::Center, true);
      continue;
    }
    DrawFocus(c, it, 26);
    GlossButton(c, it.r, 23, it.id == pressed_);
    c.Text(L"Ⓑ Fermer", it.r, 17, pal::kText, Align::Center);
  }
  PopPopupAnim();
}

void Shell::DrawPowerMenu(Canvas& c) {
  D2D1_RECT_F card = PowerCard();
  // Under a confirmation it stays as it is (its dim too); the confirmation
  // dims it a little more.
  Dim(c, 0.45f * EaseOut((NowMs() - powerAt_) / (float)kPopupMs));
  DrawStatusBar(c);  // not dimmed
  if (!confirm_) PushPopupAnim(card, nullptr, true, powerAt_);
  Glass(c, card, 18, false, 0.94f);
  c.Text(L"GamePad", {card.left + 20, card.top + 10, card.right - 20, card.top + 36}, 13, pal::kTextDim, Align::Left, true);
  float sep = PowerRow(2).top - 30;
  c.Line({card.left + 16, sep}, {card.right - 16, sep}, pal::kCardBorder);
  c.Text(status_.pcName.empty() ? std::wstring(L"PC") : status_.pcName, {card.left + 20, sep + 4, card.right - 20, sep + 28},
         13, pal::kTextDim, Align::Left, true);
  static const wchar_t* kLabel[] = {L"Éteindre le GamePad", L"Mettre en veille", L"Éteindre",
                                    L"Redémarrer", L"Mettre en veille", L"Veille prolongée"};
  for (int i = 0; i < 6; ++i) {
    Item it{PowerRow(i), kPwrIds[i]};
    if (!confirm_) DrawFocus(c, it, 10);
    if (it.id == pressed_) c.Fill(it.r, pal::Rgb(0x000000, 0.08f), 10);
    c.Text(kLabel[i], {it.r.left + 14, it.r.top, it.r.right - 10, it.r.bottom}, 17, pal::kText);
  }
  if (!confirm_) PopPopupAnim();
}

void Shell::DrawConfirm(Canvas& c) {
  // (Wider with three buttons: 3 x 176 + 2 x 10 would overflow the 520 px card.)
  const float side = confirm_->alt.empty() ? 167.f : 120.f;
  D2D1_RECT_F card{side, 130, kW - side, 340};
  Dim(c, 0.45f * EaseOut((NowMs() - popupAt_) / (float)kPopupMs));
  DrawStatusBar(c);  // not dimmed
  PushPopupAnim(card, nullptr);
  Glass(c, card, 20, false, 0.95f);
  c.Text(confirm_->title, {card.left + 20, 146, card.right - 20, 184}, 21, pal::kText, Align::Center, true);
  c.Text(confirm_->text, {card.left + 28, 188, card.right - 28, 254}, 15, pal::kTextDim, Align::Center);
  for (auto& it : Items()) {
    DrawFocus(c, it, 26);
    GlossButton(c, it.r, 23, it.id == pressed_);
    bool yes = it.id == kConfirmYes;
    const std::wstring& label = yes ? confirm_->yes : it.id == kConfirmAlt ? confirm_->alt : std::wstring(L"Annuler");
    c.Text(label, it.r, it.id == kConfirmAlt ? 15.f : 17.f, yes ? pal::kRed : pal::kText, Align::Center, yes);
  }
  PopPopupAnim();
}

// GamePad battery in words: percentage and time left (or charge state).
static std::wstring BatteryLine(const Status& s) {
  if (s.charging) return s.chargeMinutes >= 0 ? L"En charge, plein dans " + Dur(s.chargeMinutes) : L"En charge";
  if (s.batteryFull) return L"Batterie : 100 %";
  if (s.batteryPct >= 0)
    return std::format(L"Batterie : {} %", s.batteryPct) +
           (s.batteryMinutes >= 0 ? L", environ " + Dur(s.batteryMinutes) + L" restantes" : L"");
  return {};
}

// Always-on display: what was shown blurs away to black while the clock, the
// date, the battery and a slowly drifting blue night light come in.
void Shell::DrawAod(Canvas& c) {
  const int64_t now = NowMs();
  aodDrawn_ = now;
  const float t = (now - sleepAt_) / 1000.f;
  if (t < 2.f) ApplyBacklight();  // (steps the backlight down into the AOD)
  if (running_ == Mode::Menu && !bgPack_.empty()) {
    // Nothing runs: the floating icons stay behind, very dark.
    DrawBackground(c);
    c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.7f));
  } else {
    c.Clear(pal::kBlack);
  }
  if (sleepSnap_ && t < 2.6f) {
    float k = EaseOut(t / 2.4f);
    ComPtr<ID2D1DeviceContext> dc;
    rt_.As(&dc);
    if (dc && !blurFx_) dc->CreateEffect(CLSID_D2D1GaussianBlur, blurFx_.GetAddressOf());
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), 1 - k),
                   nullptr);
    if (dc && blurFx_) {
      blurFx_->SetInput(0, sleepSnap_.Get());
      blurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 1.f + 16.f * k);
      blurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
      dc->DrawImage(blurFx_.Get());
    } else {
      c.Bitmap(sleepSnap_.Get(), {0, 0, kW, kH});
    }
    rt_->PopLayer();
  } else if (sleepSnap_) {
    sleepSnap_.Reset();
    if (blurFx_) blurFx_->SetInput(0, nullptr);
  }
  const float in = EaseOut((t - 0.5f) / 1.8f);
  // Night light: a soft blue glow at the bottom, drifting and breathing.
  D2D1_GRADIENT_STOP gs[] = {{0.f, {0.24f, 0.50f, 1.f, 0.55f * in}},
                             {0.5f, {0.15f, 0.34f, 0.95f, 0.20f * in}},
                             {1.f, {0.05f, 0.1f, 0.5f, 0.f}}};
  ComPtr<ID2D1GradientStopCollection> stops;
  rt_->CreateGradientStopCollection(gs, 3, stops.GetAddressOf());
  float gx = kW / 2 + std::sin(t * 0.13f) * 160 + std::sin(t * 0.41f + 2) * 40;
  float rx = 520 + 60 * std::sin(t * 0.23f), ry = 200 + 30 * std::sin(t * 0.31f + 1);
  ComPtr<ID2D1RadialGradientBrush> glow;
  if (stops)
    rt_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({gx, kH + 70}, {0, 0}, rx, ry), stops.Get(),
                                   glow.GetAddressOf());
  if (glow) rt_->FillRectangle({0, kH - 300, kW, kH}, glow.Get());
  // Clock: the colon blinks every second (the digits stay in place).
  {
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::wstring hh = std::format(L"{:02}", st.wHour), mm = std::format(L"{:02}", st.wMinute);
    const float size = 104;
    float wh = c.TextWidth(hh, size), wc = c.TextWidth(L":", size), wm = c.TextWidth(mm, size);
    float x0 = (kW - wh - wc - wm) / 2;
    const D2D1_COLOR_F col = pal::Rgb(0xf2f6fa, 0.94f * in);
    float ms = (float)st.wMilliseconds, colon = ms < 450 ? 1.f : ms < 550 ? (550 - ms) / 100 : ms > 900 ? (ms - 900) / 100 : 0.f;
    c.Text(hh, {x0, 120, x0 + wh + 8, 250}, size, col);
    c.Text(L":", {x0 + wh, 120, x0 + wh + wc + 8, 250}, size, pal::Rgb(0xf2f6fa, 0.94f * in * colon));
    c.Text(mm, {x0 + wh + wc, 120, x0 + wh + wc + wm + 8, 250}, size, col);
  }
  c.Text(LongDate(), {0, 248, kW, 290}, 26, pal::Rgb(0xaab8c6, in), Align::Center);
  // PC locked: a padlock between the date and the battery (fades in / out).
  float lk = EaseOut((now - lockChangeAt_) / 350.f);
  lk = pcLocked_ ? lk : 1 - lk;
  if (lk > 0.01f) {
    const float w = 22, h = 28, y = 330;
    c.IconLock({kW / 2 - w / 2, y, kW / 2 + w / 2, y + h}, pal::Rgb(0xaab8c6, in * lk));
  }
  std::wstring bat = BatteryLine(status_);
  if (!bat.empty()) c.Text(bat, {0, 436, kW, 462}, 15, pal::Rgb(0x8d9bab, in), Align::Center);
}

void Shell::DrawController(Canvas& c) {
  c.Fill({0, 0, kW, kH}, pal::kBlack);
  c.Text(L"Mode manette", {0, 376, kW, 404}, 17, pal::Rgb(0x6e6e6e), Align::Center, true);
  c.Text(combo_ + L" pour revenir au menu", {0, 404, kW, 430}, 14, pal::Rgb(0x5a5a5a), Align::Center);
  std::wstring bat = BatteryLine(status_);
  if (!bat.empty()) c.Text(bat, {0, 430, kW, 454}, 14, pal::Rgb(0x5a5a5a), Align::Center);
  if (!vpad_)
    c.Text(L"(manette virtuelle pas encore disponible)", {0, 454, kW, 474}, 12, pal::Rgb(0x464646), Align::Center);
}

void Shell::DrawScreenPicker(Canvas& c) {
  c.Text(L"Duplication", {30, 46, kW - 30, 82}, 26, pal::kText, Align::Left, true);
  c.Text(screens_.empty() ? L"Aucun écran trouvé." : L"Choisis l'écran à afficher sur le GamePad.", {30, 80, kW - 30, 104},
         15, pal::kTextDim);
  // Live thumbnails (the picker is redrawn every animation step).
  if (host_.liveThumbs) {
    std::vector<std::vector<uint8_t>> th;
    if (host_.liveThumbs(th, thumbSeq_)) {
      const size_t bytes = (size_t)ScreenChoice::kThumbW * ScreenChoice::kThumbH * 4;
      for (size_t i = 0; i < th.size() && i < screens_.size(); ++i) {
        if (th[i].size() != bytes) continue;
        screens_[i].thumb = std::move(th[i]);
        if (i < screenThumbs_.size() && screenThumbs_[i])
          screenThumbs_[i]->CopyFromMemory(nullptr, screens_[i].thumb.data(), ScreenChoice::kThumbW * 4);
      }
    }
  }
  if (screenThumbs_.size() != screens_.size()) {
    screenThumbs_.clear();
    for (auto& s : screens_) {
      ui::ComPtr<ID2D1Bitmap> b;
      if (s.thumb.size() == (size_t)ScreenChoice::kThumbW * ScreenChoice::kThumbH * 4)
        rt_->CreateBitmap({ScreenChoice::kThumbW, ScreenChoice::kThumbH}, s.thumb.data(), ScreenChoice::kThumbW * 4,
                          D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                          b.GetAddressOf());
      screenThumbs_.push_back(b);
    }
  }
  for (auto& it : BaseItems()) {
    if (it.id == kBack) {
      DrawFocus(c, it, 32);
      GlossButton(c, it.r, 28, it.id == pressed_);
      c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
      continue;
    }
    int i = it.id - kScreen0;
    if (it.id == focus_ && !touchMode_) {
      curTarget_ = Grow(it.r, 5);
      curTargetRadius_ = 19;
      curSeen_ = true;
    }
    Glass(c, it.r, 14, it.id == pressed_);
    D2D1_RECT_F t{it.r.left + 2 + 0.f, it.r.top + 10, it.r.right - 2, it.r.top + 10 + 108};
    t.left = (it.r.left + it.r.right) / 2 - 96;
    t.right = t.left + 192;
    if (i < (int)screenThumbs_.size() && screenThumbs_[i]) c.Bitmap(screenThumbs_[i].Get(), t);
    else c.Fill(t, pal::kBlack, 4);
    c.Stroke(t, pal::kCardBorder, 1, 2);
    const auto& s = screens_[i];
    c.Text(std::format(L"{}  {}", i + 1, s.name), {it.r.left + 8, it.r.top + 120, it.r.right - 8, it.r.top + 144}, 15,
           pal::kText, Align::Center, true);
    c.Text(std::format(L"{} × {}", s.width, s.height), {it.r.left + 8, it.r.top + 142, it.r.right - 8, it.r.bottom - 4},
           12, pal::kTextDim, Align::Center);
  }
}

void Shell::DrawPlaceholder(Canvas& c) {
  c.Text(L"Bientôt disponible", {0, 180, kW, 240}, 28, pal::kText, Align::Center, true);
  for (auto& it : BaseItems()) {
    DrawFocus(c, it, 32);
    GlossButton(c, it.r, 28, it.id == pressed_);
    c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
  }
}

void Shell::DrawCapture(Canvas& c) {
  D2D1_RECT_F card{110, 110, kW - 110, 370};
  Dim(c, 0.5f * EaseOut((NowMs() - popupAt_) / (float)kPopupMs));
  PushPopupAnim(card, nullptr);
  Glass(c, card, 20, false, 0.96f);
  c.Text(L"Nouvelle combinaison", {card.left, 130, card.right, 170}, 24, pal::kText, Align::Center, true);
  c.Text(L"Maintiens les boutons voulus, puis relâche-les.\nIls ne seront pas envoyés à la manette virtuelle.",
         {card.left + 20, 175, card.right - 20, 235}, 15, pal::kTextDim, Align::Center);
  D2D1_RECT_F keys{card.left + 40, 250, card.right - 40, 320};
  c.Fill(keys, pal::kAccentSoft, 14);
  c.Text(captureHeld_ ? drc::ButtonsText(captureHeld_) : L"…", keys, 26, pal::kAccentDark, Align::Center, true);
  PopPopupAnim();
}

// ------------------------------------------------------------------ Second espace
// The app list, as the Wii U Menu: pages of 5 x 3 tiles (Start menu programs
// and folders), arrows and a swipe between pages, Big Picture in the top
// right corner, the apps on the pad along the bottom (show, close). An app
// started from it fills the pad; the home menu's panel resumes it, opens the
// list again, or quits the mode (its apps closed, after a confirmation).


ID2D1Bitmap* Shell::SpaceIcon(const std::wstring& file) {
  if (file.empty() || !rt_) return nullptr;
  auto it = spaceIcons_.find(file);
  if (it != spaceIcons_.end()) return it->second.Get();
  std::vector<uint8_t> px;
  const int got = host_.spaceIcon ? host_.spaceIcon(file, px) : -1;
  if (got < 0 || (got > 0 && px.size() != 64 * 64 * 4)) {
    spaceIcons_[file] = nullptr;  // (none: no ring for it)
    return nullptr;
  }
  if (got == 0) return nullptr;  // loading
  ComPtr<ID2D1Bitmap> b;
  rt_->CreateBitmap({64, 64}, px.data(), 64 * 4,
                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                    b.GetAddressOf());
  spaceIcons_[file] = b;
  return b.Get();
}

void Shell::SpaceLoad() {
  spaceItems_ = host_.spaceItems ? host_.spaceItems(spaceFolder_) : std::vector<SpaceItem>{};
  spacePage_ = std::clamp(spacePage_, 0, SpacePages() - 1);
}

int Shell::SpacePages() const { return std::max(1, ((int)spaceItems_.size() + kSpacePer - 1) / kSpacePer); }

void Shell::SpaceSetPage(int page) {
  page = std::clamp(page, 0, SpacePages() - 1);
  if (page == spacePage_) return;
  spacePageFrom_ = spacePage_;
  spacePageAt_ = NowMs();
  spacePage_ = page;
  spacePageTicks_ = 0;  // (the scroll ticks play with the slide: DrawSpace)
  int n = std::min(kSpacePer, (int)spaceItems_.size() - page * kSpacePer);
  if (focus_ >= kSpaceTile0 && focus_ < kSpaceTile0 + kSpacePer && focus_ - kSpaceTile0 >= n)
    focus_ = kSpaceTile0 + std::max(0, n - 1);
  Render();
}

void Shell::SpaceOpenFolder(const std::wstring& name) {
  spaceFolderFocus_ = focus_;
  spaceFolderPage_ = spacePage_;
  spaceFolder_ = name;
  spacePage_ = 0;
  spacePageAt_ = 0;
  SpaceLoad();
  focus_ = kSpaceTile0;
  spaceFolderAt_ = NowMs();
  BeginTransition();
  host_.sound(Sfx::FolderOpen);
}

void Shell::SpaceCloseFolder() {
  spaceFolder_.clear();
  SpaceLoad();
  spacePage_ = std::clamp(spaceFolderPage_, 0, SpacePages() - 1);
  spacePageAt_ = 0;
  focus_ = spaceFolderFocus_;
  spaceFolderAt_ = NowMs();
  BeginTransition();
  host_.sound(Sfx::FolderClose);
}

std::wstring Shell::SpaceNames() const {
  std::wstring s;
  for (auto& r : spaceRuns_) s += (s.empty() ? L"" : L", ") + r.name;
  return s;
}

void Shell::SpaceConfirmQuit(std::function<void()> then) {
  host_.sound(Sfx::Popup);
  overlayFocus_ = focus_;
  confirm_ = std::make_unique<Confirm>(Confirm{L"Quitter le Second espace ?",
                                               L"Ces applis seront fermées : " + SpaceNames() + L".", L"Quitter",
                                               std::move(then)});
  confirm_->actionSounds = true;  // (quitting plays its own sound: once)
  PopupOpened();
  focus_ = kConfirmNo;
  Render();
}

// The app fills the pad, growing out of what was touched.
// The app fills the pad: growing out of what was touched, or (reveal) with
// what was on screen (zoomBg_: the launch screen, a closed app's last
// picture) fading into it.
void Shell::SpaceShowApp(int id, D2D1_RECT_F from, bool reveal) {
  spaceApp_ = id;
  std::erase(spaceRecent_, id);
  spaceRecent_.insert(spaceRecent_.begin(), id);
  spacePicking_ = false;
  SetSpaceWaiting(0);
  if (host_.spaceShow) host_.spaceShow(id);
  SetRunning(Mode::Space);
  if (mode_ != Mode::Space) SetMode(Mode::Space);
  coveredScreen_ = true;
  transPending_ = false;
  transAt_ = 0;
  if (reveal && zoomBg_) {
    zoomAt_ = 0;
    spaceRevealAt_ = NowMs();
  } else {
    StartZoom(from);
  }
  Render();
}

void Shell::SpaceChanged() {
  spaceRuns_ = host_.spaceRunning ? host_.spaceRunning() : std::vector<SpaceRun>{};
  auto find = [&](int id) -> SpaceRun* {
    for (auto& r : spaceRuns_)
      if (r.id == id) return &r;
    return nullptr;
  };
  if (spaceWaiting_) {
    SpaceRun* r = find(spaceWaiting_);
    if (!r) {
      SetSpaceWaiting(0);
    } else if (r->window && (!r->splash || NowMs() - spaceWaitAt_ > 15000)) {
      // (a splash: the launch screen stays until the real window, 15 s at most)
      int id = spaceWaiting_;
      if (mode_ == Mode::Space && spacePicking_ && !Popup()) {
        // Its capture starts; the launch screen fades into it with its first
        // picture (SpaceRevealIfReady), never into black.
        if (!spaceReadyAt_) {
          spaceReadyAt_ = NowMs();
          if (host_.spaceShow) host_.spaceShow(id);
        }
      } else {
        SetSpaceWaiting(0);
        spaceApp_ = id;  // (shown when the mode is resumed)
        if (host_.spaceShow) host_.spaceShow(id);
      }
    }
  }
  // A game started from Big Picture, now with its window: it comes in over
  // Big Picture (once).
  for (auto& r : spaceRuns_) {
    if (!r.fromBigPicture || !r.window ||
        std::find(spaceGamesSeen_.begin(), spaceGamesSeen_.end(), r.id) != spaceGamesSeen_.end())
      continue;
    spaceGamesSeen_.push_back(r.id);
    if (SpaceShowing() && spaceApp_ == r.fromBigPicture && SnapshotLive(zoomBg_)) {
      SpaceShowApp(r.id, {}, true);
      break;
    }
  }
  if (spaceApp_ && SpaceShowing()) {  // minimized by itself: the list (it keeps running)
    long before = -1;
    for (auto& v : spaceRunsMinimized_)
      if (v.first == spaceApp_) before = v.second;
    SpaceRun* r = find(spaceApp_);
    if (r && r->window && before >= 0 && r->minimized != before) {
      if (SnapshotLive(snap_)) {
        transPending_ = false;
        transAt_ = NowMs();
        transMs_ = 420;
        transForward_ = false;
      }
      spacePicking_ = true;
      coveredScreen_ = false;
      SpaceLoad();
      focus_ = kSpaceTile0;
      if (host_.spaceShow) host_.spaceShow(0);
    }
  }
  spaceRunsMinimized_.clear();
  for (auto& r : spaceRuns_) spaceRunsMinimized_.push_back({r.id, r.minimized});
  if (spaceApp_) {
    SpaceRun* r = find(spaceApp_);
    // Between two of its windows (a question closed, its main window coming):
    // its last picture stays a moment.
    bool between = false;
    if (r && !r->window && SpaceShowing()) {
      if (!spaceLostAt_) spaceLostAt_ = NowMs();
      between = NowMs() - spaceLostAt_ < 3000;
    } else {
      spaceLostAt_ = 0;
    }
    if (!r || (!r->window && !between)) {
      spaceLostAt_ = 0;
      // Closed (or its window gone): back to the list.
      std::wstring name;
      for (auto& v : spaceRunsShownNames_)
        if (v.first == spaceApp_) name = v.second;
      std::erase(spaceRecent_, spaceApp_);
      spaceApp_ = 0;
      if (host_.spaceShow) host_.spaceShow(0);
      // The app seen most recently before it comes back.
      const SpaceRun* other = nullptr;
      for (int recent : spaceRecent_)
        if (!other)
          for (auto& o : spaceRuns_)
            if (o.id == recent && o.window) other = &o;
      if (!other)
        for (auto& o : spaceRuns_)
          if (o.window) other = &o;
      if (mode_ == Mode::Space && !spacePicking_ && other) {  // another app open: it comes in
        SnapshotLive(zoomBg_);
        SpaceShowApp(other->id, {}, true);
        if (!name.empty()) Toast(name + L" s'est fermée");
      } else if (mode_ == Mode::Space && !spacePicking_) {
        spacePicking_ = true;
        SpaceLoad();
        focus_ = kSpaceTile0;
        // Its last picture fades out over the list (the last frame drawn
        // here is not it: it went to the pad straight from the capture).
        if (SnapshotLive(snap_)) {
          transPending_ = false;
          transAt_ = NowMs();
          transMs_ = 420;
          transForward_ = false;
          coveredScreen_ = false;
        } else {
          BeginTransition();
        }
        if (!name.empty()) Toast(name + L" s'est fermée");
      }
    }
  }
  spaceRunsShownNames_.clear();
  for (auto& r : spaceRuns_) spaceRunsShownNames_.push_back({r.id, r.name});
  if (spaceRuns_.empty()) {
    if (running_ == Mode::Space) SetRunning(Mode::Menu);
  } else if (running_ != Mode::Space && (mode_ == Mode::Space || running_ == Mode::Menu)) {
    SetRunning(Mode::Space);
  }
  // A chip focused that went away.
  if (focus_ >= kSpaceRun0 && focus_ < kSpaceRunX0 + 8 && (focus_ - kSpaceRun0) % 10 >= (int)spaceRuns_.size())
    focus_ = kBack;
  Render();
}

std::vector<Shell::Item> Shell::SpaceItems() const {
  std::vector<Item> v;
  if (spaceWaiting_) {  // only Back (cancels)
    v.push_back({{20, 400, 230, 460}, kBack});
    return v;
  }
  int n = std::min(kSpacePer, (int)spaceItems_.size() - spacePage_ * kSpacePer);
  for (int i = 0; i < n; ++i) v.push_back({SpaceTileRect(i), kSpaceTile0 + i});
  if (spacePage_ > 0) v.push_back({kSpPrev, kSpacePrev});
  if (spacePage_ < SpacePages() - 1) v.push_back({kSpNext, kSpaceNext});
  if (spaceFolder_.empty()) v.push_back({kSpBP, kSpaceBP});
  v.push_back({{20, 400, 230, 460}, kBack});
  int k = std::min<int>((int)spaceRuns_.size(), 8);
  for (int i = 0; i < k; ++i) {
    D2D1_RECT_F chip = SpaceChip(i, k);
    v.push_back({chip, kSpaceRun0 + i});
    v.push_back({SpaceChipClose(chip), kSpaceRunX0 + i});  // (after the chip: wins the touch)
  }
  return v;
}

void Shell::SpaceMove(int dx, int dy) {
  int f = focus_;
  const int n = std::min(kSpacePer, (int)spaceItems_.size() - spacePage_ * kSpacePer);
  const int runs = std::min<int>((int)spaceRuns_.size(), 8);
  std::vector<int> bottom{kBack};
  for (int i = 0; i < runs; ++i) bottom.push_back(kSpaceRun0 + i), bottom.push_back(kSpaceRunX0 + i);
  auto lastRowTile = [&](int col) {
    if (n <= 0) return spaceFolder_.empty() ? (int)kSpaceBP : (int)kBack;
    int lastRow = (n - 1) / kSpaceCols, i = std::min(lastRow * kSpaceCols + col, n - 1);
    return kSpaceTile0 + i;
  };
  if (spaceWaiting_) {
    f = kBack;
  } else if (f >= kSpaceTile0 && f < kSpaceTile0 + kSpacePer) {
    int i = f - kSpaceTile0, r = i / kSpaceCols, c = i % kSpaceCols;
    if (dx) {
      int nc = c + dx;
      if (nc < 0 || nc >= kSpaceCols || i + dx >= n) {
        // Past the edge: the next / previous page, same row.
        int page = spacePage_ + dx;
        if (page >= 0 && page < SpacePages()) {
          SpaceSetPage(page);
          int pn = std::min(kSpacePer, (int)spaceItems_.size() - page * kSpacePer);
          int want = r * kSpaceCols + (dx > 0 ? 0 : kSpaceCols - 1);
          focus_ = kSpaceTile0 + std::clamp(want, 0, std::max(0, pn - 1));
          Render();
          return;
        }
      } else {
        f = kSpaceTile0 + i + dx;
      }
    }
    if (dy < 0) f = r == 0 ? (spaceFolder_.empty() ? (int)kSpaceBP : f) : f - kSpaceCols;
    if (dy > 0) {
      if (i + kSpaceCols < n) f = f + kSpaceCols;
      else if (r < (n - 1) / kSpaceCols) f = kSpaceTile0 + n - 1;
      else f = kBack;
    }
  } else if (f == kSpaceBP) {
    if (dy > 0) f = n > 0 ? kSpaceTile0 + std::min(n, kSpaceCols) - 1 : (int)kBack;
  } else {
    auto it = std::find(bottom.begin(), bottom.end(), f);
    int i = it == bottom.end() ? 0 : (int)(it - bottom.begin());
    if (dx) f = bottom[std::clamp(i + dx, 0, (int)bottom.size() - 1)];
    if (dy < 0) f = lastRowTile(f == kBack ? 0 : std::min(kSpaceCols - 1, 1 + i / 2));
  }
  if (f != focus_) {
    focus_ = f;
    host_.sound(Sfx::Cursor);
    Render();
  }
}

// An open app picked from the list: the list (over the app behind it,
// blurred) fades into it while the blur goes away; the app already behind
// the list just comes back (the HOME Menu's closing sound).
void Shell::SpaceSwitchTo(int id) {
  host_.sound(id == spaceApp_ ? Sfx::HomeClose : Sfx::DecideApp);
  Snapshot(zoomBg_);  // (the list as last drawn)
  SpaceShowApp(id, {}, true);
}

void Shell::SpaceActivate(int id) {
  if (id >= kSpaceTile0 && id < kSpaceTile0 + kSpacePer) {
    int idx = spacePage_ * kSpacePer + (id - kSpaceTile0);
    if (idx >= (int)spaceItems_.size()) return;
    const SpaceItem it = spaceItems_[idx];
    if (it.index < 0) {
      SpaceOpenFolder(it.name);
      Render();
      return;
    }
    for (auto& r : spaceRuns_)  // on the pad already: shown
      if (r.icon == it.icon && r.window) {
        SpaceSwitchTo(r.id);
        return;
      }
    host_.sound(Sfx::DecideApp);
    int run = host_.spaceLaunch ? host_.spaceLaunch(it.index) : 0;
    if (run) {
      spaceWaitFrom_ = SpaceTileRect(id - kSpaceTile0);
      const float cx = (spaceWaitFrom_.left + spaceWaitFrom_.right) / 2;
      spaceWaitIconFrom_ = {cx - 24, spaceWaitFrom_.top + 9, cx + 24, spaceWaitFrom_.top + 57};
      spaceWaitName_ = it.name;
      spaceWaitIcon_ = it.icon;
      spaceWaitBP_ = false;
      SetSpaceWaiting(run);
    }
    Render();
  } else if (id == kSpaceBP) {
    for (auto& r : spaceRuns_)
      if (r.bigPicture && r.window) {
        SpaceSwitchTo(r.id);
        return;
      }
    host_.sound(Sfx::DecideApp);
    int run = host_.spaceBigPicture ? host_.spaceBigPicture() : 0;
    if (run) {
      spaceWaitFrom_ = kSpBP;
      spaceWaitIconFrom_ = {kSpBP.left + 10, kSpBP.top + 5, kSpBP.left + 38, kSpBP.top + 33};
      spaceWaitName_ = L"Steam Big Picture";
      spaceWaitIcon_.clear();
      spaceWaitBP_ = true;
      SetSpaceWaiting(run);
    }
    Render();
  } else if (id == kSpacePrev || id == kSpaceNext) {
    SpaceSetPage(spacePage_ + (id == kSpaceNext ? 1 : -1));
  } else if (id >= kSpaceRun0 && id < kSpaceRun0 + 8) {
    int i = id - kSpaceRun0;
    if (i >= (int)spaceRuns_.size()) return;
    const SpaceRun r = spaceRuns_[i];
    if (!r.window) {
      host_.sound(Sfx::Error);
      Toast(r.name + L" n'a pas de fenêtre ouverte");
      return;
    }
    SpaceSwitchTo(r.id);
  } else if (id >= kSpaceRunX0 && id < kSpaceRunX0 + 8) {
    int i = id - kSpaceRunX0;
    if (i >= (int)spaceRuns_.size()) return;
    host_.sound(Sfx::Quit);
    Toast(L"Fermeture de " + spaceRuns_[i].name + L"…");
    if (host_.spaceClose) host_.spaceClose(spaceRuns_[i].id);
  }
}

void Shell::DrawSpaceGrid(Canvas& c, int page, float dx, bool interactive) {
  const int n = std::min(kSpacePer, (int)spaceItems_.size() - page * kSpacePer);
  if (dx != 0) rt_->SetTransform(D2D1::Matrix3x2F::Translation(dx, 0));
  for (int i = 0; i < n; ++i) {
    const SpaceItem& it = spaceItems_[page * kSpacePer + i];
    D2D1_RECT_F r = SpaceTileRect(i);
    const int id = kSpaceTile0 + i;
    const bool pressed = interactive && id == pressed_;
    if (interactive && dx == 0) DrawFocus(c, {r, id}, 18);
    Glass(c, r, 14, pressed);
    const float cx = (r.left + r.right) / 2;
    if (it.index < 0) {  // a folder: a tab, and its first programs' icons
      D2D1_RECT_F body{cx - 30, r.top + 12, cx + 30, r.top + 56};
      c.Fill({body.left + 2, body.top - 5, body.left + 26, body.top + 6}, pal::Rgb(0x5bb8e8), 4);
      c.VGradient(body, pal::Rgb(0x8fd3f5), pal::Rgb(0x4aaee0), 6);
      for (size_t k = 0; k < it.minis.size() && k < 4; ++k) {
        float mx = body.left + 6 + (k % 2) * 25, my = body.top + 3 + (k / 2) * 20;
        if (ID2D1Bitmap* b = SpaceIcon(it.minis[k])) c.Bitmap(b, {mx, my, mx + 20, my + 20});
        else if (!spaceIcons_.count(it.minis[k])) DrawWaitRing(c, {mx + 10, my + 10}, 16);
      }
    } else {
      ID2D1Bitmap* b = SpaceIcon(it.icon);
      if (b) c.Bitmap(b, {cx - 24, r.top + 9, cx + 24, r.top + 57});
      // Its icon still loading: the Wii U waiting ring.
      if (!b && !it.icon.empty() && !spaceIcons_.count(it.icon)) DrawWaitRing(c, {cx, r.top + 33}, 40);
    }
    for (auto& run : spaceRuns_)  // on the pad: a green dot
      if (it.index >= 0 && run.icon == it.icon) c.Circle({r.right - 11, r.top + 11}, 5, pal::kGreen);
    c.Text(TwoLines(c, it.name, kSpTileW - 12, 12), {r.left + 4, r.top + 58, r.right - 4, r.bottom - 2}, 12, kInk,
           Align::Center);
  }
  if (dx != 0) rt_->SetTransform(D2D1::IdentityMatrix());
}

void Shell::DrawSpace(Canvas& c) {
  const int64_t now = NowMs();
  // Title (the folder open, if any), Big Picture in the corner.
  std::wstring title = spaceFolder_.empty() ? std::wstring(L"Second espace") : spaceFolder_;
  if (!spaceFolder_.empty()) {
    c.Fill({30, 56, 54, 76}, pal::Rgb(0x4aaee0), 4);
    c.Fill({30, 52, 42, 58}, pal::Rgb(0x5bb8e8), 2);
  }
  float tx = spaceFolder_.empty() ? 30.f : 62.f;
  c.Text(Ellipsize(c, title, kSpBP.left - tx - 20, 24, true), {tx, 46, kSpBP.left - 10, 86}, 24, kInk, Align::Left, true);
  if (spaceFolder_.empty()) {
    Item bp{kSpBP, kSpaceBP};
    if (!spaceWaiting_) DrawFocus(c, bp, 21);
    GlossButton(c, kSpBP, 19, pressed_ == kSpaceBP);
    bool running = false;
    for (auto& r : spaceRuns_) running |= r.bigPicture;
    std::wstring steam;
    for (auto& r : spaceRuns_)
      if (r.bigPicture) steam = r.icon;
    if (ID2D1Bitmap* b = SpaceIcon(steam.empty() ? spaceSteamIcon_ : steam))
      c.Bitmap(b, {kSpBP.left + 10, kSpBP.top + 5, kSpBP.left + 38, kSpBP.top + 33});
    c.Text(L"Big Picture", {kSpBP.left + 44, kSpBP.top, kSpBP.right - 10, kSpBP.bottom}, 17, kInk, Align::Left, true);
    if (running) c.Circle({kSpBP.right - 14, kSpBP.top + 10}, 5, pal::kGreen);
  }
  if (spaceItems_.empty()) {
    c.Text(host_.spaceItems ? L"Chargement des applis…" : L"Aucune appli", {0, 200, kW, 240}, 18, pal::kTextDim,
           Align::Center);
  }
  // The page (sliding in from the side it came from; following the finger).
  rt_->PushAxisAlignedClip(kSpGrid, D2D1_ANTIALIAS_MODE_ALIASED);
  float k = spacePageAt_ ? EaseOut((now - spacePageAt_) / (float)kSpPageMs) : 1.f;
  if (spacePageAt_) {
    // As the Wii U Menu: a scroll tick for each column of icons going by,
    // evenly through the slide (the first at once, the last as it settles).
    const float t = (now - spacePageAt_) / (float)kSpPageMs;
    const int due = t >= 1 ? kSpaceCols : std::min(kSpaceCols, 1 + (int)(t * (kSpaceCols - 1)));
    for (; spacePageTicks_ < due; ++spacePageTicks_) host_.sound(Sfx::PageScroll);
  }
  if (k >= 1) spacePageAt_ = 0;
  float drag = spaceDragging_ ? spaceDragDx_ : 0.f;
  if (spacePageAt_) {
    float dir = spacePage_ > spacePageFrom_ ? 1.f : -1.f;
    DrawSpaceGrid(c, spacePageFrom_, -dir * kW * k, false);
    DrawSpaceGrid(c, spacePage_, dir * kW * (1 - k), false);
  } else {
    if (drag > 0 && spacePage_ > 0) DrawSpaceGrid(c, spacePage_ - 1, drag - kW, false);
    if (drag < 0 && spacePage_ < SpacePages() - 1) DrawSpaceGrid(c, spacePage_ + 1, drag + kW, false);
    DrawSpaceGrid(c, spacePage_, drag, !spaceWaiting_);
  }
  rt_->PopAxisAlignedClip();
  // Page arrows and dots.
  const int pages = SpacePages();
  if (!spaceWaiting_) {
    auto arrow = [&](D2D1_RECT_F r, int id, bool left) {
      Item it{r, id};
      DrawFocus(c, it, 22);
      GlossButton(c, r, 20, pressed_ == id);
      float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, s = left ? -1.f : 1.f;
      c.Line({cx - 5 * s, cy - 10}, {cx + 5 * s, cy}, kInk, 3.5f);
      c.Line({cx + 5 * s, cy}, {cx - 5 * s, cy + 10}, kInk, 3.5f);
    };
    if (spacePage_ > 0) arrow(kSpPrev, kSpacePrev, true);
    if (spacePage_ < pages - 1) arrow(kSpNext, kSpaceNext, false);
  }
  if (pages > 1) {
    float w = pages * 14.f, x0 = (kW - w) / 2 + 7;
    for (int p = 0; p < pages; ++p)
      c.Circle({x0 + p * 14, 389}, p == spacePage_ ? 4.f : 3.f, p == spacePage_ ? pal::kAccent : pal::Rgb(0x9aa3ab, 0.8f));
  }
  // Bottom row: Back, the apps on the pad.
  for (auto& it : SpaceItems()) {
    if (it.id == kBack) {
      DrawFocus(c, it, 32);
      GlossButton(c, it.r, 28, it.id == pressed_);
      c.Text(spaceWaiting_ ? L"Ⓑ Annuler" : L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
    } else if (it.id >= kSpaceRun0 && it.id < kSpaceRun0 + 8) {
      const SpaceRun& r = spaceRuns_[it.id - kSpaceRun0];
      DrawFocus(c, it, 18);
      Glass(c, it.r, 14, it.id == pressed_);
      if (ID2D1Bitmap* b = SpaceIcon(r.icon)) c.Bitmap(b, {it.r.left + 8, it.r.top + 12, it.r.left + 44, it.r.top + 48});
      bool current = r.id == spaceApp_;
      c.Text(TwoLines(c, r.name, it.r.right - it.r.left - 92, 13),
             {it.r.left + 50, it.r.top + 4, it.r.right - 40, it.r.bottom - 4}, 13, r.window ? kInk : pal::kTextDim,
             Align::Left, current);
    } else if (it.id >= kSpaceRunX0 && it.id < kSpaceRunX0 + 8) {
      DrawFocus(c, it, 15);
      float cx = (it.r.left + it.r.right) / 2, cy = (it.r.top + it.r.bottom) / 2;
      c.Circle({cx, cy}, 12, it.id == pressed_ ? pal::Rgb(0xc03030) : pal::Rgb(0xe04848, 0.9f));
      c.Line({cx - 5, cy - 5}, {cx + 5, cy + 5}, pal::kWhite, 2.2f);
      c.Line({cx + 5, cy - 5}, {cx - 5, cy + 5}, pal::kWhite, 2.2f);
    }
  }
  if (spaceWaiting_) DrawSpaceLaunch(c);
}

bool Shell::DebugLaunch(const std::wstring& name) {
  if (!host_.spaceItems) return false;
  auto lower = [](std::wstring s) {
    for (auto& ch : s) ch = (wchar_t)towlower(ch);
    return s;
  };
  const std::wstring want = lower(name);
  if (want == L"big picture") {  // (its button)
    UserActivity();
    if (mode_ != Mode::Space) SetMode(Mode::Space);
    spacePicking_ = true;
    if (!spaceFolder_.empty()) SpaceCloseFolder();
    SpaceActivate(kSpaceBP);
    return true;
  }
  auto find = [&](const std::wstring& folder) {
    auto items = host_.spaceItems(folder);
    for (size_t i = 0; i < items.size(); ++i)
      if (items[i].index >= 0 && lower(items[i].name) == want) return (int)i;
    return -1;
  };
  std::wstring folder;
  int at = find(L"");
  if (at < 0)
    for (auto& it : host_.spaceItems(L""))
      if (it.index < 0 && (at = find(it.name)) >= 0) {
        folder = it.name;
        break;
      }
  if (at < 0) return false;
  UserActivity();
  if (mode_ != Mode::Space) SetMode(Mode::Space);
  spacePicking_ = true;
  if (folder != spaceFolder_) {
    if (folder.empty()) SpaceCloseFolder();
    else SpaceOpenFolder(folder);
  }
  SpaceSetPage(at / kSpacePer);
  SpaceActivate(kSpaceTile0 + at % kSpacePer);
  return true;
}

// The app started has drawn its first picture (or 2.5 s went by): the launch
// screen, as last drawn, fades into it. (Before anything is drawn: the new
// picture must not show in the launch screen's background first.)
void Shell::SpaceRevealIfReady() {
  if (!spaceReadyAt_) {
    // (only a splash so far: no news may come; its time runs out here)
    if (spaceWaiting_ && NowMs() - spaceWaitAt_ > 15000) {
      for (auto& r : spaceRuns_)
        if (r.id == spaceWaiting_ && r.window && r.splash) SpaceChanged();
    }
    return;
  }
  if (!spaceWaiting_ || mode_ != Mode::Space || !spacePicking_ || Popup()) {
    spaceReadyAt_ = 0;
    return;
  }
  if (!FetchLiveScreen() && NowMs() - spaceReadyAt_ < 2500) return;
  const int id = spaceWaiting_;
  Snapshot(zoomBg_);
  SpaceShowApp(id, spaceWaitFrom_, true);
}

bool Shell::SpaceOverApp() const { return running_ == Mode::Space && spaceApp_ != 0; }

void Shell::SetSpaceWaiting(int run) {
  if (run == spaceWaiting_) return;
  spaceReadyAt_ = 0;
  const bool was = spaceWaiting_ != 0;
  spaceWaiting_ = run;
  if (run) {
    if (!was) spaceWaitAt_ = NowMs();
    focus_ = kBack;  // (the only thing left: cancel)
  } else if (spaceWaitSound_) {
    spaceWaitSound_ = false;
    host_.sound(Sfx::WaitingEnd);  // (faded out)
  }
}

// Starting an app, as the Wii U Menu: its icon goes from the tile to the
// middle while the list fades to white, the waiting ring turns under it with
// the waiting tick (which settles to a lower level by itself); once the app
// shows, all this fades into it.
void Shell::DrawSpaceLaunch(Canvas& c) {
  const int64_t now = NowMs();
  const float k = std::clamp((now - spaceWaitAt_) / (float)kLaunchMs, 0.f, 1.f), e = EaseOut(k);
  const bool overApp = SpaceOverApp();
  if (overApp) {
    // Over an open app the list goes away into the app behind it (blurred,
    // dimmed as under the list): no white.
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), e),
                   nullptr);
    DrawLiveScreen(c, false, 1);
    c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.35f));
    rt_->PopLayer();
  } else {
    c.Fill({0, 0, kW, kH}, pal::Rgb(0xffffff, e));
  }
  constexpr float kSize = 112;
  const D2D1_RECT_F to{kW / 2 - kSize / 2, kH / 2 - kSize / 2 - 30, kW / 2 + kSize / 2, kH / 2 + kSize / 2 - 30};
  const D2D1_RECT_F& f = spaceWaitIconFrom_;
  const D2D1_RECT_F r{f.left + (to.left - f.left) * e, f.top + (to.top - f.top) * e, f.right + (to.right - f.right) * e,
                      f.bottom + (to.bottom - f.bottom) * e};
  std::wstring steam;
  for (auto& run : spaceRuns_)
    if (run.bigPicture) steam = run.icon;
  ID2D1Bitmap* b = SpaceIcon(spaceWaitBP_ ? (steam.empty() ? spaceSteamIcon_ : steam) : spaceWaitIcon_);
  if (b) c.Bitmap(b, r);
  else c.Fill(r, pal::Rgb(0xd8dde2), 16 * (r.right - r.left) / kSize);
  // The ring, once the icon is there.
  const float ringK = std::clamp((now - spaceWaitAt_ - kLaunchMs * 0.6f) / 250.f, 0.f, 1.f);
  if (ringK > 0) DrawWaitRing(c, {kW / 2, to.bottom + 44}, 46, ringK);
  if (ringK > 0 && !spaceWaitSound_) {
    spaceWaitSound_ = true;
    host_.sound(Sfx::Waiting);
  }
  c.Text(L"Ⓑ Annuler", {0, kH - 44, kW, kH - 14}, 16, overApp ? pal::Rgb(0xffffff, 0.85f * e) : pal::Rgb(0x5a6470, e),
         Align::Center);
}

bool Shell::SnapshotLive(ComPtr<ID2D1Bitmap>& into) {
  std::vector<uint8_t> i420, bgra;
  uint64_t seq = 0;
  if (!rt_ || !host_.lastScreen || !host_.lastScreen(i420, seq) || i420.size() != video::kI420Size) return false;
  video::I420ToBgra(i420.data(), bgra);
  into.Reset();
  return SUCCEEDED(rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bgra.data(), video::kWidth * 4,
                                     D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                                              D2D1_ALPHA_MODE_IGNORE)),
                                     into.GetAddressOf()));
}

// The Wii U waiting ring (HOME Menu LoadingIcon layout): its grey track, and
// the cyan arc turning clockwise over it, one turn a second (the layout's
// texture rotation: -360 degrees in 60 frames). The arc's colour is its
// material's (black #00d8fa to white #67eaf9 by the texture) times the
// pane's vertex colours (#cdfffb at the top, #00c4de at the bottom).
void Shell::DrawWaitRing(Canvas& c, D2D1_POINT_2F center, float diameter, float opacity) {
  constexpr int kFrames = 60, kSize = 96;
  if (!waitRingTried_) {
    waitRingTried_ = true;
    ui::WaitRing ring;
    if (!waitRingPath_.empty() && ui::LoadWaitRing(waitRingPath_, &ring) && ring.track.w == 100 &&
        ring.arc.w == 200) {
      waitTrack_ = std::move(ring.track.px);
      waitArc_ = std::move(ring.arc.px);
    }
  }
  if (waitTrack_.empty()) {  // (no system files: a plain ring)
    c.Ring(center, diameter / 2 - diameter * 0.1f, pal::Rgb(0x000000, 0.25f * opacity), diameter * 0.2f);
    return;
  }
  if (waitFrames_.empty()) waitFrames_.resize(kFrames);
  const int frame = (int)((NowMs() * kFrames / 1000) % kFrames);
  ComPtr<ID2D1Bitmap>& bmp = waitFrames_[frame];
  if (!bmp) {
    // Rendered at kSize from the 200 x 200 layout (bilinear), premultiplied BGRA.
    auto sample = [](const std::vector<uint8_t>& px, int w, float x, float y, int ch) {
      x = std::clamp(x, 0.f, w - 1.001f), y = std::clamp(y, 0.f, w - 1.001f);
      const int x0 = (int)x, y0 = (int)y;
      const float fx = x - x0, fy = y - y0;
      auto at = [&](int xx, int yy) { return (float)px[((size_t)yy * w + xx) * 4 + ch]; };
      return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) +
             (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
    };
    const float ang = frame * 6.f * 3.14159265f / 180.f, ca = std::cos(ang), sa = std::sin(ang);
    std::vector<uint8_t> out((size_t)kSize * kSize * 4);
    for (int y = 0; y < kSize; ++y) {
      for (int x = 0; x < kSize; ++x) {
        const float lx = (x + 0.5f) * 200.f / kSize - 0.5f, ly = (y + 0.5f) * 200.f / kSize - 0.5f;
        // Track: the quarter mirrored into the four.
        const float qx = lx < 100 ? lx : 199 - lx, qy = ly < 100 ? ly : 199 - ly;
        const float track = sample(waitTrack_, 100, qx, qy, 0) / 255.f * 0.30f;
        // Arc: the texture turned by the frame's angle (screen clockwise).
        const float dx = lx - 99.5f, dy = ly - 99.5f;
        const float sx = 99.5f + dx * ca + dy * sa, sy = 99.5f - dx * sa + dy * ca;
        const float t = sample(waitArc_, 200, sx, sy, 0) / 255.f;
        const float a = sample(waitArc_, 200, sx, sy, 1) / 255.f;
        const float v = ly / 199.f;  // vertex colours, top to bottom
        const float vr = (0xcd * (1 - v) + 0x00 * v) / 255.f, vg = (0xff * (1 - v) + 0xc4 * v) / 255.f,
                    vb = (0xfb * (1 - v) + 0xde * v) / 255.f;
        const float r = (0x00 + (0x67 - 0x00) * t) / 255.f * vr, g = (0xd8 + (0xea - 0xd8) * t) / 255.f * vg,
                    b = (0xfa + (0xf9 - 0xfa) * t) / 255.f * vb;
        // Arc over track (track is black).
        const float oa = a + track * (1 - a);
        uint8_t* o = out.data() + ((size_t)y * kSize + x) * 4;
        o[0] = (uint8_t)std::lround(std::clamp(b * a, 0.f, 1.f) * 255);
        o[1] = (uint8_t)std::lround(std::clamp(g * a, 0.f, 1.f) * 255);
        o[2] = (uint8_t)std::lround(std::clamp(r * a, 0.f, 1.f) * 255);
        o[3] = (uint8_t)std::lround(std::clamp(oa, 0.f, 1.f) * 255);
      }
    }
    rt_->CreateBitmap({kSize, kSize}, out.data(), kSize * 4,
                      D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                      bmp.GetAddressOf());
  }
  if (bmp)
    c.Bitmap(bmp.Get(), {center.x - diameter / 2, center.y - diameter / 2, center.x + diameter / 2,
                         center.y + diameter / 2}, opacity);
}

}  // namespace pad
