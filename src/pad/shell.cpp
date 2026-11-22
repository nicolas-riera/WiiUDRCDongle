#include "pad/shell.h"

#include "drc/input.h"
#include "video/convert.h"
#include "video/h264_encoder.h"

#include <windows.h>

#include <ctime>
#include <format>
#include <random>

namespace pad {

using namespace ui;

namespace {
constexpr float kW = (float)video::kWidth, kH = (float)video::kHeight;
constexpr float kBarH = 40;

enum Id {
  kTileController = 0, kTileDuplicate, kTileExtend, kTileSpace, kSettings,
  kBright1 = 10, kBack = 20, kSounds = 30,
  kBattGraph = 40, kBattReset, kGraphClose, kConfirmYes, kConfirmNo,
  kPwrPadOff = 50, kPwrScreenOff, kPwrShutdown, kPwrRestart, kPwrSleep, kPwrHibernate,
  kSensorBar = 31, kStart0 = 60,  // kStart0 + (int)Mode, Menu..Space
  kScreen0 = 70,                  // duplication: kScreen0 + screen index
};

// Duplication picker: up to 4 cards per row.
D2D1_RECT_F ScreenCard(int i, int n) {
  const float w = 196, h = 168, gap = 14;
  int cols = std::min(n, 4), row = i / 4, col = i % 4;
  float x0 = ((float)video::kWidth - cols * w - (cols - 1) * gap) / 2;
  float y = 112 + row * (h + gap);
  return {x0 + col * (w + gap), y, x0 + col * (w + gap) + w, y + h};
}

// Settings: a scrolling list of cards between the title and the Back button.
constexpr float kListTop = 96, kListBottom = 390, kRowH = 70, kRowPitch = 78;
constexpr int kRows = 5;
constexpr float kMaxScroll = kRows * kRowPitch - (kRowPitch - kRowH) - (kListBottom - kListTop);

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
  if (id >= kStart0 && id < kStart0 + 5) return 3;
  if (id == kBattGraph || id == kBattReset) return 4;
  return kRows;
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
}  // namespace

Shell::Shell(Host host) : host_(std::move(host)) {
  Wic()->CreateBitmap(video::kWidth, video::kHeight, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand,
                      bitmap_.GetAddressOf());
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
  D2D()->CreateWicBitmapRenderTarget(bitmap_.Get(), props, rt_.GetAddressOf());
  if (rt_) rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
}

Shell::~Shell() = default;

void Shell::Start(bool fresh, Mode resume) {
  capture_ = false;
  pressed_ = -1;
  touchDown_ = false;
  toast_.clear();
  Mode start = startMode_ == Mode::Menu || available_[(int)startMode_] ? startMode_ : Mode::Menu;
  SetMode(fresh ? start : resume);
  Render();
}

void Shell::SetStatus(const Status& s) {
  bool same = s.userName == status_.userName && s.userPicture == status_.userPicture && s.pcName == status_.pcName &&
              s.signalBars == status_.signalBars && s.rssi == status_.rssi && s.batteryPct == status_.batteryPct &&
              s.charging == status_.charging && s.batteryFull == status_.batteryFull &&
              s.batteryMinutes == status_.batteryMinutes && s.chargeMinutes == status_.chargeMinutes;
  status_ = s;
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
  graph_ = false;
  confirm_.reset();
  powerMenu_ = false;
  screenOff_ = false;
  if (mode_ != Mode::Menu) host_.sound(Sfx::Cancel);
  SetMode(Mode::Menu);
  Render();
}

void Shell::SetMode(Mode m) {
  mode_ = m;
  pressed_ = -1;
  toast_.clear();  // ("coming soon"...) belongs to the screen it was shown on
  // The controller mode keeps the backlight at its minimum (screen "off").
  ApplyBacklight();
  if (m == Mode::Menu) focus_ = std::min(focus_, 4);
  if (m == Mode::Duplicate) {
    dupStreaming_ = false;
    screenThumbs_.clear();
    screens_ = host_.listScreens ? host_.listScreens() : std::vector<ScreenChoice>{};
    focus_ = screens_.empty() ? kBack : kScreen0;
    if (host_.setThumbsLive) host_.setThumbsLive(screens_.size() > 1);
    if (screens_.size() == 1) StartDuplicate(0);  // nothing to choose
  } else {
    dupStreaming_ = false;
    if (host_.setThumbsLive) host_.setThumbsLive(false);
  }
  if (m == Mode::Settings) {
    focus_ = kBright1 + brightness_ - 1;
    scroll_ = 0;
    if (host_.batteryInfo) graphInfo_ = host_.batteryInfo();
  }
  host_.modeChanged(m);
}

// ------------------------------------------------------------------ input

std::vector<Shell::Item> Shell::Items() const {
  std::vector<Item> v;
  if (capture_ || screenOff_) return v;
  if (confirm_) {
    v.push_back({{191, 268, kW / 2 - 8, 316}, kConfirmNo});
    v.push_back({{kW / 2 + 8, 268, kW - 191, 316}, kConfirmYes});
    return v;
  }
  if (powerMenu_) {
    for (int i = 0; i < 6; ++i) v.push_back({PowerRow(i), kPwrIds[i]});
    return v;
  }
  if (graph_) {
    v.push_back({{kW - 234, 410, kW - 54, 456}, kGraphClose});
    return v;
  }
  return BaseItems();
}

// Items of the screen itself, under any popup (drawing).
std::vector<Shell::Item> Shell::BaseItems() const {
  std::vector<Item> v;
  switch (mode_) {
    case Mode::Menu: {
      const float tw = 186, th = 236, gap = 16, x0 = (kW - 4 * tw - 3 * gap) / 2, y0 = 76;
      for (int i = 0; i < 4; ++i) v.push_back({{x0 + i * (tw + gap), y0, x0 + i * (tw + gap) + tw, y0 + th}, i});
      v.push_back({{20, 400, 230, 460}, kSettings});
      break;
    }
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
      if (!dupStreaming_)
        for (int i = 0; i < (int)screens_.size() && i < 8; ++i) v.push_back({ScreenCard(i, (int)screens_.size()), kScreen0 + i});
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    case Mode::Extend:
    case Mode::Space:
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
    if (dx) f = f == kConfirmNo ? kConfirmYes : kConfirmNo;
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
    f = kGraphClose;
  } else if (mode_ == Mode::Menu) {
    if (dy > 0) f = kSettings;
    else if (dy < 0 && f == kSettings) f = 0;
    else if (f < 4) f = std::clamp(f + dx, 0, 3);
  } else if (mode_ == Mode::Settings) {
    if (dy) {
      int row = std::clamp(SettingsRow(f) + dy, 0, kRows);
      static const int kRowFirst[] = {0, kSounds, kSensorBar, 0, kBattGraph, kBack};
      f = row == 0 ? kBright1 + brightness_ - 1 : row == 3 ? kStart0 + (int)startMode_ : kRowFirst[row];
    } else if (f == kBattGraph || f == kBattReset) {
      f = dx < 0 ? kBattGraph : kBattReset;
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
  const float sw = 62, gap = 8, x0 = kW - 44 - 5 * sw - 4 * gap;
  for (int i = 0; i < 5; ++i) v.push_back({{x0 + i * (sw + gap), y + 10, x0 + i * (sw + gap) + sw, y + 60}, kBright1 + i});
  y = rowTop(1);
  v.push_back({{kW - 150, y + 17, kW - 44, y + 53}, kSounds});
  y = rowTop(2);
  v.push_back({{kW - 150, y + 17, kW - 44, y + 53}, kSensorBar});
  y = rowTop(3);
  const float segW = 92, segGap = 6, s0 = kW - 44 - 5 * segW - 4 * segGap;
  for (int i = 0; i < 5; ++i) v.push_back({{s0 + i * (segW + segGap), y + 13, s0 + i * (segW + segGap) + segW, y + 57}, kStart0 + i});
  y = rowTop(4);
  v.push_back({{kW - 44 - 170 - 12 - 130, y + 11, kW - 44 - 170 - 12, y + 59}, kBattGraph});
  v.push_back({{kW - 44 - 170, y + 11, kW - 44, y + 59}, kBattReset});
  return v;
}

void Shell::EnsureVisible(int id) {
  int row = SettingsRow(id);
  if (row >= kRows) return;
  float top = kListTop + row * kRowPitch - scroll_, bottom = top + kRowH;
  if (top < kListTop) scroll_ -= kListTop - top;
  else if (bottom > kListBottom) scroll_ += bottom - kListBottom;
  scroll_ = std::clamp(scroll_, 0.f, kMaxScroll);
}

void Shell::OnButtons(uint32_t pressed, uint32_t held) {
  (void)held;
  if (capture_ || !pressed) return;
  if (WakeScreen()) return;
  bool overlay = powerMenu_ || confirm_;
  if (mode_ == Mode::Controller && !overlay) return;  // everything goes to the virtual controller
  if (ShowingScreen()) return;  // duplication: the buttons go to the virtual controller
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
  if (down && !touchDown_ && WakeScreen()) {
    touchDown_ = true;
    return;
  }
  if (mode_ == Mode::Controller && !powerMenu_ && !confirm_) return;
  if (ShowingScreen()) {  // duplication: the finger drives the PC screen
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
  if (down && !touchDown_) {  // finger down
    dragX_ = px;
    dragY_ = py;
    dragScroll0_ = scroll_;
    dragging_ = false;
  } else if (down && mode_ == Mode::Settings && !graph_ && !confirm_ && !powerMenu_) {
    // Vertical drag in the settings list scrolls it.
    float ddy = py - dragY_;
    if (!dragging_ && dragY_ >= kListTop && dragY_ < kListBottom && std::abs(ddy) > 12 &&
        std::abs(ddy) > std::abs(px - dragX_))
      dragging_ = true, pressed_ = -1;
    if (dragging_) {
      scroll_ = std::clamp(dragScroll0_ - ddy, 0.f, kMaxScroll);
      Render();
      return;
    }
  } else if (!down && dragging_) {
    dragging_ = false;
    touchDown_ = false;
    pressed_ = -1;
    Render();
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
        Activate(hit);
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
    if (p >= 0 && p == hit) Activate(p);
    else Render();
  }
}

void Shell::Activate(int id) {
  if (id >= kTileController && id <= kTileSpace) {
    Mode m = TileMode(id);
    if (!available_[(int)m]) {
      host_.sound(Sfx::Error);
      Toast(L"Ce mode arrive bientôt");
      return;
    }
    host_.sound(Sfx::DecideApp);
    SetMode(m);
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
    host_.saveSounds(sounds_);
    if (sounds_) host_.sound(Sfx::ToggleOn);
  } else if (id == kSensorBar) {
    sensorBar_ = !sensorBar_;
    host_.sound(sensorBar_ ? Sfx::ToggleOn : Sfx::ToggleOff);
    if (host_.saveSensorBar) host_.saveSensorBar(sensorBar_);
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
    focus_ = kGraphClose;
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
    focus_ = kConfirmNo;
  } else if (id >= kScreen0 && id < kScreen0 + (int)screens_.size()) {
    host_.sound(Sfx::DecideApp);
    StartDuplicate(id - kScreen0);
  } else if (id == kPwrPadOff) {
    host_.sound(Sfx::Decide);
    powerMenu_ = false;
    Toast(L"Extinction du GamePad…");
    if (host_.powerAction) host_.powerAction(PowerAction::PadOff);
    return;
  } else if (id == kPwrScreenOff) {
    host_.sound(Sfx::Decide);
    powerMenu_ = false;
    focus_ = powerReturnFocus_;
    screenOff_ = true;
    ApplyBacklight();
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
    focus_ = kConfirmNo;
  } else if (id == kGraphClose || id == kConfirmNo) {
    Back();
    return;
  } else if (id == kConfirmYes) {
    auto c = std::move(confirm_);
    focus_ = overlayFocus_;
    host_.sound(Sfx::Decide);
    if (c && c->action) c->action();
  } else if (id == kBack) {
    Back();
    return;
  }
  Render();
}

void Shell::Back() {
  if (confirm_ || graph_) {
    confirm_.reset();
    graph_ = false;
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
  host_.sound(Sfx::Cancel);
  int from = mode_ == Mode::Settings ? kSettings : 0;
  SetMode(Mode::Menu);
  focus_ = from;
  Render();
}

void Shell::StartDuplicate(int index) {
  if (host_.setThumbsLive) host_.setThumbsLive(false);
  dupStreaming_ = true;
  coveredScreen_ = false;
  screenShown = ShowingScreen();
  if (host_.startDuplicate) host_.startDuplicate(index);
}

void Shell::ShowPowerMenu() {
  if (capture_) return;
  screenOff_ = false;
  confirm_.reset();
  graph_ = false;
  if (!powerMenu_) powerReturnFocus_ = focus_;
  powerMenu_ = true;
  focus_ = kPwrPadOff;
  host_.sound(Sfx::Popup);
  ApplyBacklight();
  Render();
}

void Shell::Notify(const std::wstring& s) { Toast(s); }

void Shell::ApplyBacklight() {
  // Off: 0 (the pad may keep its minimum). The controller mode keeps the
  // backlight at its minimum (screen "off"), except while a popup is shown.
  bool popup = capture_ || powerMenu_ || confirm_;
  host_.setBacklight(screenOff_ && !popup ? 0 : mode_ == Mode::Controller && !popup ? 1 : brightness_);
}

bool Shell::WakeScreen() {
  if (!screenOff_) return false;
  screenOff_ = false;
  ApplyBacklight();
  Render();
  return true;
}

void Shell::Toast(const std::wstring& s) {
  toast_ = s;
  toastUntil_ = NowMs() + 2000;
  Render();
}

void Shell::ShowCapture(bool on) {
  if (on && !capture_) host_.sound(Sfx::Popup);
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
  int64_t now = NowMs();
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
  // The controller mode only redraws for what it shows: popups, toasts.
  if (dirty && (mode_ != Mode::Controller || capture_ || Popup() || toastGone)) Render();
  else ScheduleWake();
}

void Shell::ScheduleWake() {
  int64_t now = NowMs(), next = INT64_MAX;
  if (!toast_.empty()) next = std::min(next, toastUntil_);
  if (showPctUntil_) next = std::min(next, showPctUntil_);
  if (status_.charging && (mode_ != Mode::Controller || capture_)) next = std::min(next, (now / kAnimMs + 1) * kAnimMs);
  if (next != INT64_MAX) host_.wakeIn((int)std::max<int64_t>(10, next - now));
}

bool Shell::SaveSnapshot(const std::wstring& path) {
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
  if (!rt_) return;
  if (ShowingScreen()) {
    // The duplicated screen is on the pad: draw nothing over it. After a
    // popup, put the last screen frame back.
    if (coveredScreen_ && host_.repeatScreen) host_.repeatScreen();
    coveredScreen_ = false;
    screenUnder_.Reset();
    screenUnderSeq_ = 0;
    ScheduleWake();
    UpdateAnimating();
    return;
  }
  if (mode_ == Mode::Duplicate && dupStreaming_) coveredScreen_ = true;
  StepParticles();
  ++renders;
  rt_->BeginDraw();
  Canvas c(rt_.Get());
  Draw(c);
  bool ok = SUCCEEDED(rt_->EndDraw());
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
  std::vector<uint8_t> i420;
  video::BgraToI420(data, (int)stride, i420);
  lock.Reset();
  host_.pushFrame(std::move(i420));
}

void Shell::Draw(Canvas& c) {
  if (screenOff_) {
    c.Clear(pal::kBlack);
    return;
  }
  if (mode_ == Mode::Controller && !capture_) {
    DrawController(c);
    if (powerMenu_) DrawPowerMenu(c);
    if (confirm_) DrawConfirm(c);
    if (!toast_.empty()) {
      float w = c.TextWidth(toast_, 17) + 48;
      D2D1_RECT_F r{(kW - w) / 2, 340, (kW + w) / 2, 380};
      c.Fill(r, pal::Rgb(0x323232, 0.88f), 20);
      c.Text(toast_, r, 17, pal::kWhite, Align::Center);
    }
    return;
  }
  if (mode_ == Mode::Duplicate && dupStreaming_) {
    // Under a popup: the duplicated screen stays visible and live (the
    // popup is redrawn every animation step; the captured frames reach the
    // pad only through it meanwhile).
    std::vector<uint8_t> i420, bgra;
    if (host_.lastScreen && host_.lastScreen(i420, screenUnderSeq_) && i420.size() == video::kI420Size) {
      video::I420ToBgra(i420.data(), bgra);
      if (screenUnder_)
        screenUnder_->CopyFromMemory(nullptr, bgra.data(), video::kWidth * 4);
      else
        rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bgra.data(), video::kWidth * 4,
                          D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                          screenUnder_.GetAddressOf());
    }
    c.Clear(pal::kBlack);
    if (screenUnder_) c.Bitmap(screenUnder_.Get(), {0, 0, kW, kH});
  } else {
    c.Background({0, 0, kW, kH});
    DrawParticles(c);
    switch (mode_) {
      case Mode::Menu: DrawMenu(c); break;
      case Mode::Settings: DrawSettings(c); break;
      case Mode::Duplicate: DrawScreenPicker(c); break;
      default: DrawPlaceholder(c); break;
    }
  }
  DrawStatusBar(c);
  if (!debugLabel_.empty()) {
    D2D1_RECT_F r{150, 60, kW - 150, 110};
    c.Fill(r, pal::Rgb(0x000000, 0.85f), 8);
    c.Text(debugLabel_, r, 30, pal::Rgb(0xffff40), Align::Center);
  }
  if (!toast_.empty()) {
    float w = c.TextWidth(toast_, 17) + 48;
    D2D1_RECT_F r{(kW - w) / 2, 340, (kW + w) / 2, 380};
    c.Fill(r, pal::Rgb(0x323232, 0.88f), 20);
    c.Text(toast_, r, 17, pal::kWhite, Align::Center);
  }
  if (graph_) DrawBatteryGraph(c);
  if (powerMenu_) DrawPowerMenu(c);
  if (confirm_) DrawConfirm(c);
  if (capture_) DrawCapture(c);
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

void Shell::UpdateAnimating() {
  bool popup = capture_ || powerMenu_ || confirm_;
  bool want = !screenOff_ && (mode_ != Mode::Controller || popup) && !ShowingScreen();
  if (want == animating_) return;
  animating_ = want;
  if (!want) animLast_ = 0;
  if (host_.setAnimating) host_.setAnimating(want);
}

void Shell::DrawFocus(Canvas& c, const Item& it, float radius) {
  if (it.id == focus_ && !touchMode_) c.Fill(Grow(it.r, 4), pal::kAccent, radius);
}

void Shell::DrawStatusBar(Canvas& c) {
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
      if (status_.chargeMinutes >= 0) txt = L"plein dans " + Dur(status_.chargeMinutes);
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
    c.IconBattery({x - 34, 12, x, 28}, level, status_.charging, pal::kText);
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

void Shell::DrawMenu(Canvas& c) {
  static const wchar_t* titles[] = {L"Manette", L"Duplication", L"Second écran", L"Second espace"};
  static const wchar_t* subs[] = {L"Le GamePad devient\nune manette", L"Affiche un écran\ndu PC",
                                  L"Un écran de plus\npour Windows", L"Lance des applis\nsur le GamePad"};
  auto items = BaseItems();
  for (auto& it : items) {
    bool focused = it.id == focus_ && !touchMode_, pressed = it.id == pressed_;
    D2D1_RECT_F r = it.r;
    if (it.id == kSettings) {
      if (focused) c.Fill(Grow(r, 4), pal::kAccent, 32);
      c.Card(r, 28, pressed);
      c.IconGear({r.left + 18, r.top + 15, r.left + 48, r.top + 45}, pal::kTextDim);
      c.Text(L"Paramètres", {r.left + 60, r.top, r.right - 10, r.bottom}, 19, pal::kText);
      continue;
    }
    bool avail = available_[(int)TileMode(it.id)];
    if (focused) c.Fill(Grow(r, 5), pal::kAccent, 22);
    c.Card(r, 18, pressed);
    D2D1_COLOR_F ic = avail ? pal::kAccent : pal::Rgb(0xb4b4b4);
    D2D1_RECT_F icon{r.left + 38, r.top + 30, r.right - 38, r.top + 130};
    switch (it.id) {
      case kTileController: c.IconGamepad({r.left + 24, r.top + 40, r.right - 24, r.top + 120}, ic, pal::kWhite); break;
      case kTileDuplicate: c.IconMonitors(icon, ic, true); break;
      case kTileExtend: c.IconExtend(icon, ic); break;
      case kTileSpace: c.IconSpace(icon, ic); break;
    }
    c.Text(titles[it.id], {r.left + 8, r.top + 140, r.right - 8, r.top + 172}, 21,
           avail ? pal::kText : pal::kTextDim, Align::Center, true);
    c.Text(subs[it.id], {r.left + 8, r.top + 172, r.right - 8, r.bottom - 12}, 14, pal::kTextDim, Align::Center);
    if (!avail) {
      D2D1_RECT_F b{r.right - 78, r.top + 10, r.right - 10, r.top + 32};
      c.Fill(b, pal::kOrange, 11);
      c.Text(L"Bientôt", b, 13, pal::kWhite, Align::Center, true);
    }
  }
  c.Text(L"Ⓐ Choisir", {kW - 220, 400, kW - 24, 460}, 17, pal::kTextDim, Align::Right);
}

void Shell::DrawSettings(Canvas& c) {
  c.Text(L"Paramètres", {30, 46, kW - 30, 90}, 26, pal::kText, Align::Left, true);
  rt_->PushAxisAlignedClip({0, kListTop - 6, kW, kListBottom + 4}, D2D1_ANTIALIAS_MODE_ALIASED);
  auto row = [&](int i) {
    float y = kListTop + i * kRowPitch - scroll_;
    D2D1_RECT_F r{20, y, kW - 20, y + kRowH};
    c.Card(r, 16);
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
  c.Text(L"Au démarrage", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Écran affiché à la connexion", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);
  r = row(4);
  c.Text(L"Batterie", {44, r.top + 8, 300, r.top + 38}, 19, pal::kText);
  std::wstring learn = graphInfo_.fullMinutes >= 0
                           ? L"Autonomie complète : environ " + Dur(graphInfo_.fullMinutes)
                           : L"Apprentissage de l'autonomie en cours";
  c.Text(learn, {44, r.top + 38, 360, r.top + 62}, 13, pal::kTextDim);

  auto toggle = [&](const Item& it, bool on) {
    DrawFocus(c, it, 22);
    float rad = (it.r.bottom - it.r.top) / 2;
    c.Fill(it.r, on ? pal::kAccent : pal::Rgb(0xd2d2d2), rad);
    float kx = on ? it.r.right - rad : it.r.left + rad;
    c.Circle({kx, (it.r.top + it.r.bottom) / 2}, rad - 4, pal::kWhite);
    c.Text(on ? L"Oui" : L"Non", {it.r.left - 70, it.r.top, it.r.left - 12, it.r.bottom}, 17, pal::kTextDim, Align::Right);
  };
  static const wchar_t* kStartNames[] = {L"Menu", L"Manette", L"Duplication", L"2e écran", L"2e espace"};
  for (auto& it : SettingsItems()) {
    if (it.id >= kBright1 && it.id < kBright1 + 5) {
      int level = it.id - kBright1 + 1;
      bool on = level <= brightness_;
      DrawFocus(c, it, 14);
      c.Fill(it.r, on ? pal::kAccent : pal::Rgb(0xe6e6e6), 10);
      c.Stroke(it.r, on ? pal::kAccentDark : pal::kCardBorder, 1, 10);
      c.Text(std::to_wstring(level), it.r, 22, on ? pal::kWhite : pal::kTextDim, Align::Center, true);
    } else if (it.id == kSounds) {
      toggle(it, sounds_);
    } else if (it.id == kSensorBar) {
      toggle(it, sensorBar_);
    } else if (it.id >= kStart0 && it.id < kStart0 + 5) {
      int m = it.id - kStart0;
      bool sel = m == (int)startMode_, avail = m == 0 || available_[m];
      DrawFocus(c, it, 14);
      c.Fill(it.r, sel ? pal::kAccent : avail ? pal::Rgb(0xf0f0f0) : pal::Rgb(0xf6f6f6), 10);
      c.Stroke(it.r, sel ? pal::kAccentDark : pal::kCardBorder, 1, 10);
      c.Text(kStartNames[m], it.r, 14, sel ? pal::kWhite : avail ? pal::kText : pal::Rgb(0xbbbbbb), Align::Center, sel);
    } else if (it.id == kBattGraph || it.id == kBattReset) {
      DrawFocus(c, it, 26);
      c.Card(it.r, 24, it.id == pressed_);
      c.Text(it.id == kBattGraph ? L"Courbe" : L"Réinitialiser", it.r, 17, pal::kText, Align::Center);
    }
  }
  rt_->PopAxisAlignedClip();
  // Scroll indicator.
  float track = kListBottom - kListTop, content = track + kMaxScroll;
  float th = track * track / content, ty = kListTop + scroll_ / kMaxScroll * (track - th);
  c.Fill({kW - 13, ty, kW - 8, ty + th}, pal::Rgb(0x000000, 0.18f), 2.5f);

  for (auto& it : BaseItems()) {
    if (it.id != kBack) continue;
    DrawFocus(c, it, 32);
    c.Card(it.r, 28, it.id == pressed_);
    c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
  }
}

void Shell::DrawBatteryGraph(Canvas& c) {
  c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.45f));
  D2D1_RECT_F card{30, 52, kW - 30, 468};
  c.Card(card, 20);
  c.Text(L"Batterie", {card.left + 24, 60, card.right - 24, 96}, 22, pal::kText, Align::Left, true);

  // Last 3 to 24 hours, depending on how much was recorded.
  const auto& pts = graphInfo_.points;
  int64_t now = (int64_t)time(nullptr);
  int64_t first = pts.empty() ? now : pts.front().t;
  int64_t hours = std::clamp<int64_t>((now - first + 3599) / 3600, 3, 24);
  int64_t t0 = now - hours * 3600;
  D2D1_RECT_F g{card.left + 64, 108, card.right - 28, 318};
  auto X = [&](int64_t t) { return g.left + (float)(t - t0) / (float)(now - t0) * (g.right - g.left); };
  auto Y = [&](int pct) { return g.bottom - pct / 100.f * (g.bottom - g.top); };
  for (int p = 0; p <= 100; p += 25) {
    c.Line({g.left, Y(p)}, {g.right, Y(p)}, pal::Rgb(0xe2e2e2));
    if (p % 50 == 0)
      c.Text(std::format(L"{} %", p), {card.left + 8, Y(p) - 10, g.left - 8, Y(p) + 10}, 12, pal::kTextDim, Align::Right);
  }
  int64_t step = std::max<int64_t>(1, hours / 6) * 3600;
  for (int64_t t = (t0 / step + 1) * step; t <= now; t += step) {
    time_t tt = (time_t)t;
    tm lt;
    localtime_s(&lt, &tt);
    float x = X(t);
    c.Line({x, g.top}, {x, g.bottom}, pal::Rgb(0xeeeeee));
    c.Text(std::format(L"{:02}:{:02}", lt.tm_hour, lt.tm_min), {x - 30, g.bottom + 4, x + 30, g.bottom + 22}, 12,
           pal::kTextDim, Align::Center);
  }
  c.Line({g.left, g.bottom}, {g.right, g.bottom}, pal::kCardBorder);
  bool any = false;
  for (size_t i = 0; i + 1 < pts.size(); ++i) {
    const auto& a = pts[i];
    const auto& b = pts[i + 1];
    if (b.t < t0 || b.t - a.t > 180) continue;  // gap: the pad was off
    float xa = X(std::max(a.t, t0)), xb = X(b.t);
    if (a.state == 2) {
      c.Fill({xa, g.top, xb, g.bottom}, pal::Rgb(0x3cb43c, 0.16f));
      any = true;
    } else if (a.pct >= 0) {
      int pb = b.pct >= 0 ? b.pct : a.pct;
      c.Line({xa, Y(a.pct)}, {xb, Y(pb)}, a.state == 3 ? pal::kGreen : pal::kAccent, 2.5f);
      any = true;
    }
  }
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
  for (auto& it : Items()) {
    DrawFocus(c, it, 26);
    c.Card(it.r, 23, it.id == pressed_);
    c.Text(L"Ⓑ Fermer", it.r, 17, pal::kText, Align::Center);
  }
}

void Shell::DrawPowerMenu(Canvas& c) {
  if (!confirm_) {
    c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.5f));
    DrawStatusBar(c);  // not dimmed
  }
  D2D1_RECT_F card = PowerCard();
  c.Card(card, 18);
  c.Text(L"GamePad", {card.left + 20, card.top + 10, card.right - 20, card.top + 36}, 13, pal::kTextDim, Align::Left, true);
  float sep = PowerRow(2).top - 30;
  c.Line({card.left + 16, sep}, {card.right - 16, sep}, pal::kCardBorder);
  c.Text(L"PC", {card.left + 20, sep + 4, card.right - 20, sep + 28}, 13, pal::kTextDim, Align::Left, true);
  static const wchar_t* kLabel[] = {L"Éteindre le GamePad", L"Éteindre l'écran", L"Éteindre",
                                    L"Redémarrer", L"Mettre en veille", L"Veille prolongée"};
  for (int i = 0; i < 6; ++i) {
    Item it{PowerRow(i), kPwrIds[i]};
    bool focused = it.id == focus_ && !touchMode_;
    if (focused) c.Fill(it.r, pal::kAccentSoft, 10);
    if (it.id == pressed_) c.Fill(it.r, pal::Rgb(0x000000, 0.08f), 10);
    if (focused) c.Stroke(it.r, pal::kAccent, 2, 10);
    c.Text(kLabel[i], {it.r.left + 14, it.r.top, it.r.right - 10, it.r.bottom}, 17, pal::kText);
  }
}

void Shell::DrawConfirm(Canvas& c) {
  c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.45f));
  DrawStatusBar(c);  // not dimmed
  D2D1_RECT_F card{167, 130, kW - 167, 340};
  c.Card(card, 20);
  c.Text(confirm_->title, {card.left + 20, 146, card.right - 20, 184}, 21, pal::kText, Align::Center, true);
  c.Text(confirm_->text, {card.left + 28, 188, card.right - 28, 254}, 15, pal::kTextDim, Align::Center);
  for (auto& it : Items()) {
    DrawFocus(c, it, 26);
    c.Card(it.r, 23, it.id == pressed_);
    bool yes = it.id == kConfirmYes;
    c.Text(yes ? confirm_->yes : std::wstring(L"Annuler"), it.r, 17, yes ? pal::kRed : pal::kText, Align::Center, yes);
  }
}

void Shell::DrawController(Canvas& c) {
  c.Clear(pal::kBlack);
  c.Text(L"Mode manette", {0, 376, kW, 404}, 17, pal::Rgb(0x6e6e6e), Align::Center, true);
  c.Text(combo_ + L" pour revenir au menu", {0, 404, kW, 430}, 14, pal::Rgb(0x5a5a5a), Align::Center);
  // GamePad battery: percentage and time left (or charge state).
  std::wstring bat;
  if (status_.charging)
    bat = status_.chargeMinutes >= 0 ? L"En charge, plein dans " + Dur(status_.chargeMinutes) : L"En charge";
  else if (status_.batteryFull)
    bat = L"Batterie : 100 %";
  else if (status_.batteryPct >= 0)
    bat = std::format(L"Batterie : {} %", status_.batteryPct) +
          (status_.batteryMinutes >= 0 ? L", environ " + Dur(status_.batteryMinutes) + L" restantes" : L"");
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
      c.Card(it.r, 28, it.id == pressed_);
      c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
      continue;
    }
    int i = it.id - kScreen0;
    if (it.id == focus_ && !touchMode_) c.Fill(Grow(it.r, 5), pal::kAccent, 18);
    c.Card(it.r, 14, it.id == pressed_);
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
    if (it.id == focus_ && !touchMode_) c.Fill(Grow(it.r, 4), pal::kAccent, 32);
    c.Card(it.r, 28, it.id == pressed_);
    c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
  }
}

void Shell::DrawCapture(Canvas& c) {
  c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.55f));
  D2D1_RECT_F card{110, 110, kW - 110, 370};
  c.Card(card, 20);
  c.Text(L"Nouvelle combinaison", {card.left, 130, card.right, 170}, 24, pal::kText, Align::Center, true);
  c.Text(L"Maintiens les boutons voulus, puis relâche-les.\nIls ne seront pas envoyés à la manette virtuelle.",
         {card.left + 20, 175, card.right - 20, 235}, 15, pal::kTextDim, Align::Center);
  D2D1_RECT_F keys{card.left + 40, 250, card.right - 40, 320};
  c.Fill(keys, pal::kAccentSoft, 14);
  c.Text(captureHeld_ ? drc::ButtonsText(captureHeld_) : L"…", keys, 26, pal::kAccentDark, Align::Center, true);
}

}  // namespace pad
