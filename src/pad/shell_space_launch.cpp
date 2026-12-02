// Second espace: launch screen, waiting ring, diagnostics launch.
#include "pad/shell_internal.h"

namespace pad {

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

// An open app between two of its windows (Minecraft Launcher: its splash
// closed, its main window still coming): the launch screen, with its icon in
// the middle, until it has one again (then it shows by itself).
void Shell::SpaceWaitWindow(const SpaceRun& r) {
  if (spaceWaiting_ == r.id) return;
  constexpr float kSize = 112;
  spaceWaitFrom_ = {kW / 2 - kSize / 2, kH / 2 - kSize / 2 - 30, kW / 2 + kSize / 2, kH / 2 + kSize / 2 - 30};
  spaceWaitIconFrom_ = spaceWaitFrom_;
  spaceWaitName_ = r.name;
  spaceWaitIcon_ = r.icon;
  spaceWaitBP_ = r.bigPicture;
  spacePicking_ = true;
  SetSpaceWaiting(r.id);
  spaceWaitReturn_ = true;
  Render();
}

bool Shell::SpaceOverApp() const { return running_ == Mode::Space && spaceApp_ != 0; }

void Shell::SetSpaceWaiting(int run) {
  if (run == spaceWaiting_) return;
  spaceReadyAt_ = 0;
  const bool was = spaceWaiting_ != 0;
  spaceWaiting_ = run;
  if (!run) spaceWaitReturn_ = false;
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
  c.Text(spaceWaitReturn_ ? L"Ⓑ Liste des applis" : L"Ⓑ Annuler", {0, kH - 44, kW, kH - 14}, 16, overApp ? pal::Rgb(0xffffff, 0.85f * e) : pal::Rgb(0x5a6470, e),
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
