// Joystick test (settings): the stick drawn in its gate, and a guided
// calibration (let go, push each way, turn along the edge).
#include "pad/shell_internal.h"

#include <cmath>
#include <numbers>

namespace pad {

namespace {
constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kDeadZone = 0.06f;      // (drawn: the dead zone of drc::StickCalibration)
constexpr float kFull = 0.97f;          // "pushed to the edge" from here
constexpr int kStillRange = 6;          // raw units: let go, the reading moves by a few
constexpr int64_t kStillMs = 1500;      // still this long: the rest point
constexpr double kPushMin = 700;        // raw units: a push to the edge (the pads': 1100 to 1350)
constexpr double kReleased = 150;       // back near the rest point
constexpr int64_t kPushHoldMs = 150;    // pushed at least this long
constexpr float kCircleMin = 0.6f;      // along the edge (circle step): at least this far
constexpr double kTurns = 2;            // the circle step: two turns
constexpr int64_t kDoneShowMs = 3000;
constexpr int64_t kTrailMs = 260;

std::wstring Signed(float v) {
  std::wstring s = std::format(L"{:+.2f}", v);
  for (auto& ch : s)
    if (ch == L'.') ch = L',';
  return s;
}

// Index of the direction an angle points to (16 around, 0 to the right, counter-clockwise).
int Sector(float angle) {
  int i = (int)std::lround(angle / (2 * kPi / 16));
  return ((i % 16) + 16) % 16;
}
}  // namespace

void Shell::OpenStickTest(int stick) {
  host_.sound(Sfx::Popup);
  overlayFocus_ = focus_;
  stickTest_ = stick;
  stickTestShown = true;
  stickManual_ = host_.stickHasManual && host_.stickHasManual(stick - 1);
  cal_ = {};
  stickTrail_.clear();
  std::fill(std::begin(stickReach_), std::end(stickReach_), 0.f);
  PopupOpened();
  focus_ = kStickClose;
}

void Shell::OnSticks(const Sticks& s) {
  sticks_ = s;
  // The battery graph, zoomed: the right stick slides it.
  float g = graph_ && !confirm_ ? s.v[2] : 0;
  g = std::abs(g) < 0.15f ? 0 : (g - (g > 0 ? 0.15f : -0.15f)) / 0.85f;  // dead zone
  graphStick_ = std::clamp(g, -1.f, 1.f);
  if (graphStick_ != 0) lastActivity_ = NowMs();
  if (!stickTest_ || confirm_ || powerMenu_) return;
  const int k = stickTest_ - 1;
  const float x = s.v[2 * k], y = s.v[2 * k + 1], m = std::hypot(x, y);
  const int64_t now = NowMs();
  if (m > 0.02f || s.click[k]) lastActivity_ = now, activityWhy_ = "stick";
  // The trail behind the dot, and how far it went each way (the gate traced).
  if (stickTrail_.empty() || std::hypot(stickTrail_.back().x - x, stickTrail_.back().y - y) > 0.004f)
    stickTrail_.push_back({x, y, now});
  while (!stickTrail_.empty() && (now - stickTrail_.front().t > kTrailMs || stickTrail_.size() > 48))
    stickTrail_.erase(stickTrail_.begin());
  if (m > 0.3f) {
    int i = (int)std::lround(std::atan2(y, x) / (2 * kPi / 64));
    i = ((i % 64) + 64) % 64;
    stickReach_[i] = std::max(stickReach_[i], std::min(m, 1.f));
  }
  if (cal_.step != CalStep::Off && cal_.step != CalStep::Done) StickCalStep();
}

void Shell::StickCalStart() {
  cal_ = {};
  StickCalNext(CalStep::Center);
}

void Shell::StickCalNext(CalStep s) {
  const auto keep = cal_;
  cal_ = {};
  cal_.step = s;
  cal_.stepAt = NowMs();
  calWasReset_ = false;
  std::copy(std::begin(keep.center), std::end(keep.center), cal_.center);
  std::copy(std::begin(keep.travel), std::end(keep.travel), cal_.travel);
  if (s == CalStep::Center) cal_.stillSince = cal_.stepAt;
}

void Shell::StickCalStep() {
  const int k = stickTest_ - 1;
  const int raw[2] = {sticks_.raw[2 * k], sticks_.raw[2 * k + 1]};
  const int64_t now = NowMs();
  auto& c = cal_;
  switch (c.step) {
    case CalStep::Center: {
      bool moved = c.n == 0;
      for (int j = 0; j < 2 && !moved; ++j)
        moved = std::max(c.maxR[j], raw[j]) - std::min(c.minR[j], raw[j]) > kStillRange;
      if (moved) {  // (starts over from this reading)
        c.n = 0;
        c.stillSince = now;
        for (int j = 0; j < 2; ++j) c.minR[j] = c.maxR[j] = raw[j], c.sum[j] = 0;
      }
      for (int j = 0; j < 2; ++j) {
        c.minR[j] = std::min(c.minR[j], raw[j]);
        c.maxR[j] = std::max(c.maxR[j], raw[j]);
        c.sum[j] += raw[j];
      }
      ++c.n;
      if (now - c.stillSince >= kStillMs && c.n >= 10) {
        const double cx = c.sum[0] / c.n, cy = c.sum[1] / c.n;
        if (std::abs(cx - 2048) > 450 || std::abs(cy - 2048) > 450) {  // held, not at rest
          c.n = 0;
          c.stillSince = now;
          return;
        }
        c.center[0] = cx;
        c.center[1] = cy;
        host_.sound(Sfx::Cursor);
        StickCalNext(CalStep::Up);
      }
      return;
    }
    case CalStep::Up:
    case CalStep::Right:
    case CalStep::Down:
    case CalStep::Left: {
      // Up / down: the y axis (higher reading up), right / left: x.
      const bool vertical = c.step == CalStep::Up || c.step == CalStep::Down;
      const double sign = c.step == CalStep::Up || c.step == CalStep::Right ? 1 : -1;
      const int a = vertical ? 1 : 0;
      const double d = sign * (raw[a] - c.center[a]), od = raw[a ^ 1] - c.center[a ^ 1];
      if (d > kPushMin && std::abs(od) < 0.4 * d) {
        c.push = std::max(c.push, d);
        if (!c.farSince) c.farSince = now;
      }
      if (d < kReleased && c.push > 0) {  // let go: done if it was held out there
        if (now - c.farSince >= kPushHoldMs) {
          // travel[]: left, right, down, up.
          const int idx = c.step == CalStep::Left ? 0 : c.step == CalStep::Right ? 1 : c.step == CalStep::Down ? 2 : 3;
          c.travel[idx] = c.push;
          host_.sound(Sfx::Cursor);
          StickCalNext(c.step == CalStep::Up      ? CalStep::Right
                       : c.step == CalStep::Right ? CalStep::Down
                       : c.step == CalStep::Down  ? CalStep::Left
                                                  : CalStep::Circle);
          return;
        }
        c.push = 0;
        c.farSince = 0;
      }
      return;
    }
    case CalStep::Circle: {
      const double dx = raw[0] - c.center[0], dy = raw[1] - c.center[1];
      const float fx = (float)(dx / (dx > 0 ? c.travel[1] : c.travel[0]));
      const float fy = (float)(dy / (dy > 0 ? c.travel[3] : c.travel[2]));
      const float m = std::hypot(fx, fy);
      if (m < kCircleMin) {
        c.angleValid = false;
        return;
      }
      const float angle = std::atan2(fy, fx);
      if (c.angleValid) {
        float da = angle - (float)c.lastAngle;
        if (da > kPi) da -= 2 * kPi;
        if (da < -kPi) da += 2 * kPi;
        c.turned += da;
      }
      c.lastAngle = angle;
      c.angleValid = true;
      float& sec = c.sector[Sector(angle)];
      sec = std::max(sec, m);
      bool all = true;
      for (float v : c.sector) all = all && v >= kCircleMin;
      if (std::abs(c.turned) < kTurns * 2 * kPi || !all) return;
      StickCal out;
      out.stick = k;
      for (int j = 0; j < 2; ++j) out.center[j] = c.center[j];
      for (int j = 0; j < 4; ++j) out.travel[j] = c.travel[j];
      for (int j = 0; j < 16; ++j) out.gate[j] = std::clamp(c.sector[j], 0.7f, 1.3f);
      if (host_.stickCalibrated) host_.stickCalibrated(out);
      stickManual_ = true;
      host_.sound(Sfx::Decide);
      StickCalNext(CalStep::Done);
      std::fill(std::begin(stickReach_), std::end(stickReach_), 0.f);  // (traced again, calibrated)
      return;
    }
    default:
      return;
  }
}

void Shell::DrawStickTest(Canvas& c) {
  const D2D1_RECT_F card = kStickCard;
  Dim(c, 0.4f * EaseOut((NowMs() - popupAt_) / (float)kPopupMs));
  PushPopupAnim(card, nullptr);
  Glass(c, card, 20, false, 0.95f);
  const int k = std::max(stickTest_, 1) - 1;
  c.Text(k == 0 ? L"Joystick gauche" : L"Joystick droit", {card.left + 24, 60, card.right - 24, 96}, 22, pal::kText,
         Align::Left, true);
  const int64_t now = NowMs();
  if (cal_.step == CalStep::Done && now - cal_.stepAt > kDoneShowMs) cal_.step = CalStep::Off;
  const bool calibrating = cal_.step != CalStep::Off && cal_.step != CalStep::Done;

  const float x = sticks_.v[2 * k], y = sticks_.v[2 * k + 1], m = std::min(1.f, std::hypot(x, y));
  const bool click = sticks_.click[k];
  const D2D1_POINT_2F o = kStickCentre;
  const float R = kStickGateR;
  auto P = [&](float vx, float vy) { return D2D1_POINT_2F{o.x + vx * R, o.y - vy * R}; };
  auto poly = [&](const std::vector<D2D1_POINT_2F>& pts, D2D1_COLOR_F col) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> sink;
    if (pts.size() < 3 || FAILED(D2D()->CreatePathGeometry(g.GetAddressOf())) || FAILED(g->Open(sink.GetAddressOf())))
      return;
    sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 1; i < pts.size(); ++i) sink->AddLine(pts[i]);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    ComPtr<ID2D1SolidColorBrush> b;
    rt_->CreateSolidColorBrush(col, b.GetAddressOf());
    rt_->FillGeometry(g.Get(), b.Get());
  };
  // An arc of the circle of radius r (angles counter-clockwise from the right).
  auto arc = [&](float r, float a0, float a1, D2D1_COLOR_F col, float w) {
    const int n = std::max(2, (int)(std::abs(a1 - a0) / (2 * kPi) * 96));
    D2D1_POINT_2F prev{o.x + r * std::cos(a0), o.y - r * std::sin(a0)};
    for (int i = 1; i <= n; ++i) {
      const float a = a0 + (a1 - a0) * i / n;
      D2D1_POINT_2F p{o.x + r * std::cos(a), o.y - r * std::sin(a)};
      c.Line(prev, p, col, w);
      prev = p;
    }
  };

  // State: at rest (in the dead zone), moving, at the edge.
  const bool full = m >= kFull, rest = m <= 0.001f;
  const D2D1_COLOR_F stateCol = full ? pal::kGreen : rest ? pal::Rgb(0x8a9096) : pal::kAccent;

  // The gate.
  c.Circle(o, R + 6, pal::Rgb(0xffffff, 0.7f));
  c.Ring(o, R, full ? pal::kGreen : pal::Rgb(0xb4babf), full ? 5.f : 2.f);
  c.Line({o.x - R, o.y}, {o.x + R, o.y}, pal::Rgb(0xd6dadd), 1);
  c.Line({o.x, o.y - R}, {o.x, o.y + R}, pal::Rgb(0xd6dadd), 1);
  c.Ring(o, R * 0.5f, pal::Rgb(0xe4e7e9), 1);
  c.Circle(o, std::max(4.f, R * kDeadZone), pal::Rgb(0xdfe3e6));
  // How far it went each way (a round gate traced: the circularity).
  for (int i = 0; i < 64; ++i) {
    const float r0 = stickReach_[i], r1 = stickReach_[(i + 1) % 64];
    if (r0 <= 0 || r1 <= 0) continue;
    const float a0 = i * 2 * kPi / 64, a1 = (i + 1) * 2 * kPi / 64;
    const D2D1_COLOR_F col = r0 >= kFull && r1 >= kFull ? pal::Rgb(0x3cb43c, 0.7f) : pal::Rgb(0x00a6e0, 0.55f);
    c.Line(P(r0 * std::cos(a0), r0 * std::sin(a0)), P(r1 * std::cos(a1), r1 * std::sin(a1)), col, 3);
  }

  // Calibration guides, in the gate.
  if (cal_.step == CalStep::Center) {
    const float p = std::clamp((now - cal_.stillSince) / (float)kStillMs, 0.f, 1.f);
    c.Ring(o, 34, pal::Rgb(0xd6dadd), 6);
    if (p > 0.02f) arc(34, kPi / 2, kPi / 2 - p * 2 * kPi, pal::kAccent, 6);
  } else if (calibrating && cal_.step != CalStep::Circle) {
    const float a = cal_.step == CalStep::Up ? kPi / 2 : cal_.step == CalStep::Right ? 0 : cal_.step == CalStep::Down ? -kPi / 2 : kPi;
    const float ca = std::cos(a), sa = std::sin(a);
    // An arrow pointing that way, out to the edge (blinking softly).
    const float pulse = 0.55f + 0.45f * std::sin(now / 160.f);
    const D2D1_COLOR_F col = cal_.push > 0 ? pal::kGreen : pal::Rgb(0xf0a000, pulse);
    auto at = [&](float along, float side) { return P(ca * along - sa * side, sa * along + ca * side); };
    c.Line(at(0.25f, 0), at(0.75f, 0), col, 8);
    poly({at(0.98f, 0), at(0.74f, 0.13f), at(0.74f, -0.13f)}, col);
  } else if (cal_.step == CalStep::Circle) {
    for (int i = 0; i < 16; ++i) {
      const float a = i * 2 * kPi / 16;
      const bool got = cal_.sector[i] >= kCircleMin;
      arc(R + 13, a - kPi / 18, a + kPi / 18, got ? pal::kGreen : pal::Rgb(0xd0d4d8), 6);
    }
  }

  // The trail, then the dot (filled darker while the stick is clicked).
  for (size_t i = 0; i < stickTrail_.size(); ++i) {
    const auto& t = stickTrail_[i];
    const float a = std::clamp(1 - (now - t.t) / (float)kTrailMs, 0.f, 1.f) * 0.35f;
    if (a > 0.01f) c.Circle(P(t.x, t.y), 5 + 6 * a, pal::Rgb(0x00a6e0, a));
  }
  const D2D1_POINT_2F dot = P(x, y);
  c.Circle({dot.x + 1, dot.y + 3}, 18, pal::Rgb(0x000000, 0.15f));
  c.Circle(dot, 18, click ? pal::Rgb(0x2a2e33) : pal::kWhite);
  c.Ring(dot, 17, stateCol, 4);
  c.Circle(dot, 7, stateCol);

  // Readings, on the right.
  const float lx = 400, rx = card.right - 24;
  const wchar_t* state = full ? L"À fond" : rest ? L"Au centre" : L"En mouvement";
  const D2D1_RECT_F pill{lx, 108, lx + 190, 144};
  c.Fill(pill, stateCol, 18);
  c.Text(state, pill, 18, pal::kWhite, Align::Center, true);
  if (click) {
    const D2D1_RECT_F cp{lx + 202, 108, lx + 302, 144};
    c.Fill(cp, pal::Rgb(0x2a2e33), 18);
    c.Text(k == 0 ? L"L3" : L"R3", cp, 18, pal::kWhite, Align::Center, true);
  }
  c.Text(L"X  " + Signed(x) + L"      Y  " + Signed(y), {lx, 156, rx, 184}, 19, pal::kText);
  c.Text(std::format(L"Inclinaison : {} %", (int)std::lround(m * 100)), {lx, 186, rx, 210}, 15, pal::kTextDim);
  c.Text(std::format(L"Valeurs brutes : {}, {}", sticks_.raw[2 * k], sticks_.raw[2 * k + 1]), {lx, 210, rx, 234}, 15,
         pal::kTextDim);

  // What to do (calibration), or what it does.
  std::wstring head, sub;
  switch (cal_.step) {
    case CalStep::Off:
      head = L"Étalonnage";
      sub = L"Laissez le joystick au repos, poussez-le à fond dans chaque direction, puis faites-lui faire deux tours "
            L"complets en le gardant à fond.";
      break;
    case CalStep::Center:
      head = L"Lâchez le joystick";
      sub = L"Ne le touchez plus pendant un instant : son point de repos est mesuré.";
      break;
    case CalStep::Up: head = L"Poussez à fond vers le haut"; break;
    case CalStep::Right: head = L"Poussez à fond vers la droite"; break;
    case CalStep::Down: head = L"Poussez à fond vers le bas"; break;
    case CalStep::Left: head = L"Poussez à fond vers la gauche"; break;
    case CalStep::Circle: {
      head = L"Faites deux tours à fond";
      const int pct = (int)std::clamp(std::abs(cal_.turned) / (kTurns * 2 * kPi) * 100, 0.0, 100.0);
      sub = std::format(L"Tournez le joystick en le gardant contre le bord. {} %", pct);
      break;
    }
    case CalStep::Done:
      head = calWasReset_ ? L"Étalonnage réinitialisé" : L"Étalonnage enregistré";
      sub = calWasReset_ ? L"Le joystick reprend le réglage appris automatiquement."
                         : L"Le joystick est utilisé avec ces réglages partout, jeux compris.";
      break;
  }
  if (cal_.step >= CalStep::Up && cal_.step <= CalStep::Left)
    sub = cal_.push > 0 ? L"Bien. Relâchez maintenant." : L"Puis relâchez-le.";
  c.Text(head, {lx, 262, rx, 292}, 19, cal_.step == CalStep::Done ? pal::kGreen : pal::kText, Align::Left, true);
  // (the text is centred in its box: a box as tall as its lines, from the top)
  const int lines = (int)std::ceil(c.TextWidth(sub, 15) * 1.08f / (rx - lx));
  c.Text(sub, {lx, 296, rx, 296 + 21.f * std::clamp(lines, 1, 4)}, 15, pal::kTextDim);

  for (auto& it : Items()) {
    DrawFocus(c, it, 26);
    GlossButton(c, it.r, 23, it.id == pressed_);
    c.Text(it.id == kStickReset ? L"Réinitialiser"
           : it.id == kStickCal ? (calibrating ? L"Annuler" : L"Étalonner")
                                : L"Ⓑ Fermer",
           it.r, 17, pal::kText, Align::Center);
  }
  PopPopupAnim();
}

}  // namespace pad
