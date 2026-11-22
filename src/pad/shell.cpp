#include "pad/shell.h"

#include "drc/input.h"
#include "video/convert.h"
#include "video/h264_encoder.h"

#include <windows.h>

#include <format>

namespace pad {

using namespace ui;

namespace {
constexpr float kW = (float)video::kWidth, kH = (float)video::kHeight;
constexpr float kBarH = 40;

enum Id { kTileController = 0, kTileDuplicate, kTileExtend, kTileSpace, kSettings, kBright1 = 10, kBack = 20, kSounds = 30 };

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
  SetMode(fresh ? Mode::Menu : resume);
  Render();
}

void Shell::SetStatus(const Status& s) {
  bool same = s.userName == status_.userName && s.userPicture == status_.userPicture && s.pcName == status_.pcName &&
              s.signalBars == status_.signalBars && s.rssi == status_.rssi && s.batteryPct == status_.batteryPct && s.charging == status_.charging;
  status_ = s;
  if (!same && mode_ != Mode::Controller) Render();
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
  if (mode_ != Mode::Menu) host_.sound(Sfx::Cancel);
  SetMode(Mode::Menu);
  Render();
}

void Shell::SetMode(Mode m) {
  mode_ = m;
  pressed_ = -1;
  // The controller mode keeps the backlight at its minimum (screen "off").
  host_.setBacklight(m == Mode::Controller ? 1 : brightness_);
  if (m == Mode::Menu) focus_ = std::min(focus_, 4);
  if (m == Mode::Settings) focus_ = kBright1 + brightness_ - 1;
  host_.modeChanged(m);
}

// ------------------------------------------------------------------ input

std::vector<Shell::Item> Shell::Items() const {
  std::vector<Item> v;
  if (capture_) return v;
  switch (mode_) {
    case Mode::Menu: {
      const float tw = 186, th = 236, gap = 16, x0 = (kW - 4 * tw - 3 * gap) / 2, y0 = 76;
      for (int i = 0; i < 4; ++i) v.push_back({{x0 + i * (tw + gap), y0, x0 + i * (tw + gap) + tw, y0 + th}, i});
      v.push_back({{20, 400, 230, 460}, kSettings});
      break;
    }
    case Mode::Settings: {
      const float sw = 92, gap = 10, x0 = 260, y = 136;
      for (int i = 0; i < 5; ++i) v.push_back({{x0 + i * (sw + gap), y, x0 + i * (sw + gap) + sw, y + 64}, kBright1 + i});
      v.push_back({{kW - 150, 252, kW - 44, 300}, kSounds});
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    }
    case Mode::Duplicate:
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
  if (mode_ == Mode::Menu) {
    if (dy > 0) f = kSettings;
    else if (dy < 0 && f == kSettings) f = 0;
    else if (f < 4) f = std::clamp(f + dx, 0, 3);
  } else if (mode_ == Mode::Settings) {
    if (dy > 0) f = f == kSounds || f == kBack ? kBack : kSounds;
    else if (dy < 0) f = f == kBack ? kSounds : kBright1 + brightness_ - 1;
    else if (f >= kBright1 && f < kBright1 + 5) {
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
    host_.sound(Sfx::Cursor);
    Render();
  }
}

void Shell::OnButtons(uint32_t pressed, uint32_t held) {
  (void)held;
  if (capture_ || !pressed) return;
  if (mode_ == Mode::Controller) return;  // everything goes to the virtual controller
  if (touchMode_) {
    // First button press after touching: just bring the cursor back.
    touchMode_ = false;
    Render();
    if (!(pressed & (drc::BTN_A | drc::BTN_B))) return;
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
  if (capture_ || mode_ == Mode::Controller) return;
  float px = x * kW, py = y * kH;
  int hit = -1;
  for (auto& it : Items())
    if (In(it.r, px, py)) hit = it.id;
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
  } else if (id == kBack) {
    Back();
    return;
  }
  Render();
}

void Shell::Back() {
  if (mode_ == Mode::Menu || mode_ == Mode::Controller) return;
  host_.sound(Sfx::Cancel);
  int from = mode_ == Mode::Settings ? kSettings : 0;
  SetMode(Mode::Menu);
  focus_ = from;
  Render();
}

void Shell::Toast(const std::wstring& s) {
  toast_ = s;
  toastUntil_ = NowMs() + 2000;
  host_.wakeIn(2000);
  Render();
}

void Shell::ShowCapture(bool on) {
  if (on && !capture_) host_.sound(Sfx::Popup);
  capture_ = on;
  captureHeld_ = 0;
  if (on) host_.setBacklight(brightness_);
  else host_.setBacklight(mode_ == Mode::Controller ? 1 : brightness_);
  Render();
}

void Shell::SetCaptureHeld(uint32_t held) {
  if (held == captureHeld_) return;
  captureHeld_ = held;
  Render();
}

void Shell::Tick() {
  bool dirty = false;
  if (!toast_.empty() && NowMs() >= toastUntil_) {
    toast_.clear();
    dirty = true;
  }
  SYSTEMTIME t;
  GetLocalTime(&t);
  if (t.wMinute != lastMinute_) dirty = true;
  if (dirty && mode_ != Mode::Controller) Render();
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
  if (!rt_) return;
  rt_->BeginDraw();
  Canvas c(rt_.Get());
  Draw(c);
  if (FAILED(rt_->EndDraw())) return;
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
  if (mode_ == Mode::Controller && !capture_) {
    DrawController(c);
    return;
  }
  c.Background({0, 0, kW, kH});
  switch (mode_) {
    case Mode::Menu: DrawMenu(c); break;
    case Mode::Settings: DrawSettings(c); break;
    default: DrawPlaceholder(c); break;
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
  if (capture_) DrawCapture(c);
}

void Shell::DrawStatusBar(Canvas& c) {
  c.VGradient({0, 0, kW, kBarH}, pal::Rgb(0xffffff, 0.9f), pal::Rgb(0xeeeeee, 0.9f));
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
  if (status_.batteryPct >= 0 || status_.charging) {
    std::wstring pct = status_.batteryPct >= 0 ? std::format(L"{} %", status_.batteryPct) : L"";
    float w = c.TextWidth(pct, 15);
    c.Text(pct, {x - w, 0, x, kBarH}, 15, pal::kText);
    x -= w + (pct.empty() ? 0 : 6);
    c.IconBattery({x - 34, 12, x, 28}, status_.batteryPct < 0 ? 100 : status_.batteryPct, status_.charging, pal::kText);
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
  auto items = Items();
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
  c.Text(L"Paramètres", {30, 52, kW - 30, 96}, 26, pal::kText, Align::Left, true);
  D2D1_RECT_F card{20, 110, kW - 20, 226};
  c.Card(card, 16);
  c.Text(L"Luminosité de l'écran", {44, 110, 250, 226}, 19, pal::kText);
  for (auto& it : Items()) {
    if (it.id >= kBright1 && it.id < kBright1 + 5) {
      int level = it.id - kBright1 + 1;
      bool on = level <= brightness_;
      if (it.id == focus_ && !touchMode_) c.Fill(Grow(it.r, 4), pal::kAccent, 14);
      c.Fill(it.r, on ? pal::kAccent : pal::Rgb(0xe6e6e6), 10);
      c.Stroke(it.r, on ? pal::kAccentDark : pal::kCardBorder, 1, 10);
      c.Text(std::to_wstring(level), it.r, 22, on ? pal::kWhite : pal::kTextDim, Align::Center, true);
    } else if (it.id == kBack) {
      if (it.id == focus_ && !touchMode_) c.Fill(Grow(it.r, 4), pal::kAccent, 32);
      c.Card(it.r, 28, it.id == pressed_);
      c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
    }
  }
  D2D1_RECT_F card2{20, 236, kW - 20, 316};
  c.Card(card2, 16);
  c.Text(L"Sons de l'interface", {44, 236, 400, 316}, 19, pal::kText);
  for (auto& it : Items()) {
    if (it.id != kSounds) continue;
    if (it.id == focus_ && !touchMode_) c.Fill(Grow(it.r, 4), pal::kAccent, 28);
    float rad = (it.r.bottom - it.r.top) / 2;
    c.Fill(it.r, sounds_ ? pal::kAccent : pal::Rgb(0xd2d2d2), rad);
    float kx = sounds_ ? it.r.right - rad : it.r.left + rad;
    c.Circle({kx, (it.r.top + it.r.bottom) / 2}, rad - 4, pal::kWhite);
    c.Text(sounds_ ? L"Oui" : L"Non", {it.r.left - 70, it.r.top, it.r.left - 12, it.r.bottom}, 17, pal::kTextDim,
           Align::Right);
  }
  c.Text(L"Le mode manette éteint l'écran (luminosité minimale) et la rétablit en revenant au menu.",
         {44, 326, kW - 44, 360}, 14, pal::kTextDim);
}

void Shell::DrawController(Canvas& c) {
  c.Clear(pal::kBlack);
  c.Text(L"Mode manette", {0, 400, kW, 428}, 17, pal::Rgb(0x6e6e6e), Align::Center, true);
  c.Text(combo_ + L" pour revenir au menu", {0, 428, kW, 456}, 14, pal::Rgb(0x5a5a5a), Align::Center);
  if (!vpad_)
    c.Text(L"(manette virtuelle pas encore disponible)", {0, 456, kW, 476}, 12, pal::Rgb(0x464646), Align::Center);
}

void Shell::DrawPlaceholder(Canvas& c) {
  c.Text(L"Bientôt disponible", {0, 180, kW, 240}, 28, pal::kText, Align::Center, true);
  for (auto& it : Items()) {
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
