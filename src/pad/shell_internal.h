#pragma once
// Shared by the shell's source files: layout, timings, drawing helpers.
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

namespace detail {

constexpr float kW = (float)video::kWidth, kH = (float)video::kHeight;
constexpr float kBarH = 40;

enum Id {
  kTileController = 0, kTileDuplicate, kTileExtend, kTileSpace, kSettings,
  kBright1 = 10, kBack = 20, kSounds = 30, kAod = 32,
  kStickTestL = 34, kStickTestR, kStickCal, kStickClose, kStickReset,  // joystick test (settings) and its popup
  kBattGraph = 40, kBattReset, kGraphClose, kConfirmYes, kConfirmNo, kConfirmAlt = 46,
  kGraphZoomOut = 47, kGraphZoomIn = 48,
  kPwrPadOff = 50, kPwrScreenOff, kPwrShutdown, kPwrRestart, kPwrSleep, kPwrHibernate,
  kVpadPro = 56, kVpadX360 = 57,  // the PC's controller for the pad (settings)
  kSensorBar = 31, kStart0 = 60,  // kStart0 + (int)Mode, Menu..Space
  kSleep0 = 100, kOff0 = 110,     // automatic sleep / turn off choices (+ index)
  kScreen0 = 70,                  // duplication: kScreen0 + screen index
  kRunResume = 90, kRunChange, kRunQuit, kRunWindows,  // running mode panel
  kWin0 = 270, kWinClose = 280,  // window picker: its windows (6 at most), Close
  // Second espace: tiles of the page, page arrows, Big Picture, the apps on
  // the pad (+ their close buttons).
  kSpaceTile0 = 200, kSpacePrev = 230, kSpaceNext, kSpaceBP, kSpaceRun0 = 240, kSpaceRunX0 = 250,
};

// Home menu: the four modes in a row; with a mode running, it takes the top
// (full width, Resume / Change screen / Quit) and the three others go below.
constexpr D2D1_RECT_F kRunPanel{20, 54, (float)video::kWidth - 20, 178};
inline D2D1_RECT_F MenuTile(int i, Mode running) {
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
inline std::vector<std::pair<int, D2D1_RECT_F>> RunButtons(bool change, bool windows = false) {
  std::vector<std::pair<int, D2D1_RECT_F>> v;
  float x = kRunPanel.right - 18, y1 = kRunPanel.bottom - 16, y0 = y1 - 46;
  auto add = [&](int id, float w) {
    v.insert(v.begin(), {id, D2D1_RECT_F{x - w, y0, x, y1}});
    x -= w + 10;
  };
  add(kRunQuit, windows ? 120 : 140);
  if (change) add(kRunChange, windows ? 130 : 196);
  if (windows) add(kRunWindows, 140);
  add(kRunResume, windows ? 140 : 160);
  return v;
}

// Window picker: 3 cards a row, 2 rows, in the popup card.
constexpr D2D1_RECT_F kWinCard{30, 52, (float)video::kWidth - 30, 468};
inline D2D1_RECT_F WinCard(int i, int n) {
  const float w = 230, h = 150, gap = 14;
  const int cols = std::min(n, 3), row = i / 3, col = i % 3;
  const float x0 = ((float)video::kWidth - cols * w - (cols - 1) * gap) / 2;
  const float y = 104 + row * (h + 12);
  return {x0 + col * (w + gap), y, x0 + col * (w + gap) + w, y + h};
}
constexpr D2D1_RECT_F kWinCloseBtn{(float)video::kWidth - 234, 410, (float)video::kWidth - 54, 456};

// Duplication picker: up to 4 cards per row.
inline D2D1_RECT_F ScreenCard(int i, int n) {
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
constexpr int kRows = 10;
constexpr float kMaxScroll = kRows * kRowPitch - (kRowPitch - kRowH) - (kListBottom - kListTop);

// Battery graph: plot area and zoom buttons (top right of the card).
constexpr D2D1_RECT_F kGraphPlot{94, 108, kW - 58, 318};
constexpr D2D1_RECT_F kGraphMinus{kW - 54 - 44 - 70 - 44, 62, kW - 54 - 44 - 70, 96};
constexpr D2D1_RECT_F kGraphLabel{kW - 54 - 44 - 70, 62, kW - 54 - 44, 96};
constexpr D2D1_RECT_F kGraphPlus{kW - 54 - 44, 62, kW - 54, 96};

// Joystick test: the stick in its gate on the left, readings on the right.
constexpr D2D1_RECT_F kStickCard{30, 52, kW - 30, 468};
constexpr D2D1_POINT_2F kStickCentre{206, 268};
constexpr float kStickGateR = 150;
constexpr D2D1_RECT_F kStickResetBtn{kW - 54 - 3 * 150 - 2 * 12, 410, kW - 54 - 2 * 150 - 2 * 12, 456};
constexpr D2D1_RECT_F kStickCalBtn{kW - 54 - 2 * 150 - 12, 410, kW - 54 - 150 - 12, 456};
constexpr D2D1_RECT_F kStickCloseBtn{kW - 54 - 150, 410, kW - 54, 456};

// Power menu, anchored near the POWER button (bottom right of the pad).
constexpr float kPwrRowH = 42, kPwrW = 300;
constexpr int kPwrIds[] = {kPwrPadOff, kPwrScreenOff, kPwrShutdown, kPwrRestart, kPwrSleep, kPwrHibernate};
inline D2D1_RECT_F PowerCard() {
  float h = 12 + 24 + 2 * kPwrRowH + 12 + 24 + 4 * kPwrRowH + 12;
  return {(float)video::kWidth - 16 - kPwrW, (float)video::kHeight - 16 - h, (float)video::kWidth - 16,
          (float)video::kHeight - 16};
}
inline D2D1_RECT_F PowerRow(int i) {
  D2D1_RECT_F c = PowerCard();
  float y = c.top + 12 + 24 + i * kPwrRowH + (i >= 2 ? 12 + 24 : 0);
  return {c.left + 10, y, c.right - 10, y + kPwrRowH - 4};
}

// Settings rows, for up/down navigation (kRows = Back).
inline int SettingsRow(int id) {
  if (id >= kBright1 && id < kBright1 + 5) return 0;
  if (id == kSounds) return 1;
  if (id == kSensorBar) return 2;
  if (id == kAod) return 3;
  if (id >= kSleep0 && id < kSleep0 + 5) return 4;
  if (id >= kOff0 && id < kOff0 + 5) return 5;
  if (id >= kStart0 && id < kStart0 + 5) return 6;
  if (id == kBattGraph || id == kBattReset) return 7;
  if (id == kStickTestL || id == kStickTestR) return 8;
  if (id == kVpadPro || id == kVpadX360) return 9;
  return kRows;
}

// Automatic sleep / turn off choices, in minutes (0 = never).
constexpr int kSleepChoices[5] = {0, 1, 3, 5, 10};
constexpr int kOffChoices[5] = {15, 30, 60, 180, 0};
inline int ChoiceIndex(const int (&v)[5], int min) {
  for (int i = 0; i < 5; ++i)
    if (v[i] == min) return i;
  return 0;
}
inline std::wstring ChoiceName(int min) {
  if (min == 0) return L"Jamais";
  if (min % 60 == 0) return std::format(L"{} h", min / 60);
  return std::format(L"{} min", min);
}

inline int64_t NowMs() { return (int64_t)GetTickCount64(); }

inline bool In(D2D1_RECT_F r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

inline D2D1_RECT_F Grow(D2D1_RECT_F r, float d) { return {r.left - d, r.top - d, r.right + d, r.bottom + d}; }

inline Mode TileMode(int id) {
  switch (id) {
    case kTileController: return Mode::Controller;
    case kTileDuplicate: return Mode::Duplicate;
    case kTileExtend: return Mode::Extend;
    case kTileSpace: return Mode::Space;
    default: return Mode::Settings;
  }
}

inline std::wstring DateText() {
  static const wchar_t* days[] = {L"dim.", L"lun.", L"mar.", L"mer.", L"jeu.", L"ven.", L"sam."};
  static const wchar_t* months[] = {L"janv.", L"févr.", L"mars", L"avr.", L"mai",  L"juin",
                                    L"juil.", L"août",  L"sept.", L"oct.", L"nov.", L"déc."};
  SYSTEMTIME t;
  GetLocalTime(&t);
  return std::format(L"{} {} {}", days[t.wDayOfWeek], t.wDay, months[t.wMonth - 1]);
}

inline std::wstring TimeText() {
  SYSTEMTIME t;
  GetLocalTime(&t);
  return std::format(L"{:02}:{:02}", t.wHour, t.wMinute);
}

// "3 h 05", "45 min".
inline std::wstring Dur(int minutes) {
  if (minutes >= 60) return std::format(L"{} h {:02}", minutes / 60, minutes % 60);
  return std::format(L"{} min", std::max(minutes, 1));
}

constexpr int kAnimMs = 450;  // charging animation step
constexpr int kPopOutMs = 200, kSleepFadeMs = 650;
constexpr int kTransMs = 220, kPopupMs = 200, kBgFadeMs = 700, kZoomMs = 340, kMenuOutMs = 280;

// Wii U look: dark grey ink, translucent white panels over the floating
// icons, glossy white buttons, a pulsing cyan selection frame.
constexpr D2D1_COLOR_F kInk = pal::Rgb(0x333333), kInkDim = pal::Rgb(0x7c7c7c);

inline float EaseOut(float t) {
  t = std::clamp(t, 0.f, 1.f);
  return 1 - (1 - t) * (1 - t) * (1 - t);
}

// Panels and buttons: translucent, whatever is behind.
inline float g_glass = 0.72f;
inline void Glass(Canvas& c, D2D1_RECT_F r, float radius, bool pressed = false, float opacity = -1) {
  if (opacity < 0) opacity = g_glass;
  c.Shadow(r, radius, 3);
  c.VGradient(r, pal::Rgb(pressed ? 0xe2e5e8 : 0xffffff, opacity + 0.06f),
              pal::Rgb(pressed ? 0xd6dade : 0xf1f3f5, opacity), radius);
  c.Stroke(Grow(r, -1.2f), pal::Rgb(0xffffff, 0.75f), 1.2f, radius - 1);
  c.Stroke(r, pal::Rgb(0x8c9298, 0.35f), 1, radius);
}

inline void GlossButton(Canvas& c, D2D1_RECT_F r, float radius, bool pressed) {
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

inline std::wstring LongDate() {
  static const wchar_t* days[] = {L"dimanche", L"lundi", L"mardi", L"mercredi", L"jeudi", L"vendredi", L"samedi"};
  static const wchar_t* months[] = {L"janvier", L"février", L"mars",      L"avril",   L"mai",      L"juin",
                                    L"juillet", L"août",    L"septembre", L"octobre", L"novembre", L"décembre"};
  SYSTEMTIME t;
  GetLocalTime(&t);
  return std::format(L"{} {} {}", days[t.wDayOfWeek], t.wDay, months[t.wMonth - 1]);
}

// Second espace layout (see the section at the end).
constexpr int kSpaceCols = 5, kSpacePer = 15;
constexpr int kSpaceMaxRuns = kSpaceRunX0 - kSpaceRun0;  // chips in the bottom row
constexpr float kSpTileW = 132, kSpTileH = 90, kSpGapX = 12, kSpGapY = 8;
constexpr float kSpGridX = (kW - kSpaceCols * kSpTileW - (kSpaceCols - 1) * kSpGapX) / 2, kSpGridY = 94;
constexpr D2D1_RECT_F kSpGrid{0, kSpGridY - 6, kW, kSpGridY + 3 * kSpTileH + 2 * kSpGapY + 6};
constexpr D2D1_RECT_F kSpPrev{10, 196, 54, 276}, kSpNext{kW - 54, 196, kW - 10, 276};
constexpr D2D1_RECT_F kSpBP{kW - 222, 47, kW - 20, 85};
constexpr int kSpPageMs = 300;

inline D2D1_RECT_F SpaceTileRect(int i) {
  int r = i / kSpaceCols, c = i % kSpaceCols;
  float x = kSpGridX + c * (kSpTileW + kSpGapX), y = kSpGridY + r * (kSpTileH + kSpGapY);
  return {x, y, x + kSpTileW, y + kSpTileH};
}

// The running apps' chips, right of Back: up to 200 wide with their names;
// many, only their icons (86 wide); more still, the strip scrolls.
constexpr float kChipX0 = 244, kChipX1 = kW - 20, kChipGap = 10, kChipFull = 200, kChipNamed = 150, kChipIcon = 86;
constexpr D2D1_RECT_F kChipStrip{kChipX0, 400, kChipX1, 460};
inline float SpaceChipW(int n) {
  const float w = std::min(kChipFull, (kChipX1 - kChipX0 - (n - 1) * kChipGap) / std::max(n, 1));
  return w >= kChipNamed ? w : std::max(kChipIcon, w);
}
inline float SpaceChipsWidth(int n) { return n * SpaceChipW(n) + std::max(0, n - 1) * kChipGap; }
inline float SpaceChipsMaxScroll(int n) { return std::max(0.f, SpaceChipsWidth(n) - (kChipX1 - kChipX0)); }
// (unscrolled: the strip's scroll is taken off where it is drawn)
inline D2D1_RECT_F SpaceChip(int i, int n) {
  const float w = SpaceChipW(n);
  return {kChipX0 + i * (w + kChipGap), 400, kChipX0 + i * (w + kChipGap) + w, 460};
}
inline D2D1_RECT_F SpaceChipClose(D2D1_RECT_F chip) { return {chip.right - 36, chip.top + 14, chip.right - 6, chip.top + 44}; }

// One line, shortened with an ellipsis to fit.
inline std::wstring Ellipsize(Canvas& c, const std::wstring& s, float w, float size, bool bold = false) {
  if (c.TextWidth(s, size, bold) <= w) return s;
  std::wstring t = s;
  while (!t.empty() && c.TextWidth(t + L"…", size, bold) > w) t.pop_back();
  while (!t.empty() && t.back() == L' ') t.pop_back();
  return t + L"…";
}
// Two lines at most (words kept whole on the first one).
inline std::wstring TwoLines(Canvas& c, const std::wstring& s, float w, float size) {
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

constexpr int kIndGrowMs = 260, kIndHoldMs = 2000, kIndShrinkMs = 420, kIndFadeMs = 300, kAlertMs = 4500;

constexpr int kRevealMs = 380, kLaunchMs = 420;


// Toast: fades in, and out during its last quarter second.
inline void DrawToast(Canvas& c, const std::wstring& text, int64_t shownAt, int64_t until) {
  int64_t now = NowMs();
  float a = std::min(EaseOut((now - shownAt) / 180.f), std::clamp((until - now) / 250.f, 0.f, 1.f));
  // One line if it fits, else wrapped on as many as it takes (a long
  // message ran off both sides of the screen), growing upwards.
  constexpr float kMaxTextW = kW - 120;
  const float tw = c.TextWidth(text, 17);
  if (tw <= kMaxTextW) {
    const float w = tw + 48;
    D2D1_RECT_F r{(kW - w) / 2, 340, (kW + w) / 2, 380};
    c.Fill(r, pal::Rgb(0x2e2e2e, 0.86f * a), 20);
    c.Text(text, r, 17, pal::Rgb(0xffffff, a), Align::Center);
    return;
  }
  const float h = std::ceil(c.TextHeight(text, 17, kMaxTextW));
  D2D1_RECT_F r{(kW - kMaxTextW) / 2 - 24, 380 - h - 20, (kW + kMaxTextW) / 2 + 24, 380};
  c.Fill(r, pal::Rgb(0x2e2e2e, 0.86f * a), 20);
  c.Text(text, {r.left + 24, r.top + 10, r.right - 24, r.bottom - 10}, 17, pal::Rgb(0xffffff, a), Align::Center);
}

// GamePad battery in words: percentage and time left (or charge state).
inline std::wstring BatteryLine(const Status& s) {
  if (s.charging) return s.chargeMinutes >= 0 ? L"En charge, plein dans " + Dur(s.chargeMinutes) : L"En charge";
  if (s.batteryFull) return L"Batterie : 100 %";
  if (s.batteryPct >= 0)
    return std::format(L"Batterie : {} %", s.batteryPct) +
           (s.batteryMinutes >= 0 ? L", environ " + Dur(s.batteryMinutes) + L" restantes" : L"");
  return {};
}

}  // namespace detail
using namespace detail;

}  // namespace pad
