// Battery graph: view (zoom, pan) and drawing.
#include "pad/shell_internal.h"

namespace pad {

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
                        ? L"Autonomie d'une charge complète : environ " + Dur(graphInfo_.fullMinutes) + L" (usage habituel)"
                        : L"Autonomie : pas encore assez de mesures (au moins 30 min sur batterie)";
  std::wstring l2 = graphInfo_.chargeMinutes >= 0
                        ? L"Charge complète : environ " + Dur(graphInfo_.chargeMinutes)
                        : L"Durée de charge : apprise après une charge suivie jusqu'au bout";
  std::wstring l3 = graphInfo_.healthPct >= 0
                        ? std::format(L"Santé estimée de la batterie : {} % de sa capacité d'origine", graphInfo_.healthPct)
                        : L"";
  if (graphInfo_.learnedHours > 0)
    l3 += (l3.empty() ? L"Appris sur " : L" (appris sur ") + Dur((int)(graphInfo_.learnedHours * 60)) +
          (graphInfo_.healthPct >= 0 ? L")" : L" d'utilisation sur batterie");
  // What drains it (the features that count). Left of the Close button.
  std::wstring l4;
  static const wchar_t* kNames[] = {nullptr, L"écran", L"vibrations", L"caméra", L"son"};
  for (int f = 1; f < 5; ++f)
    if (graphInfo_.share[f] >= 0.01)
      l4 += std::format(L"{}{} {} %", l4.empty() ? L"" : L", ", kNames[f], (int)std::lround(graphInfo_.share[f] * 100));
  if (!l4.empty()) l4 = L"Part de la consommation : " + l4;
  std::wstring legend = L"En vert : en charge";
  if (graphInfo_.fastSessions > 0)
    legend += std::format(L" · {} session{} anormale{} cette semaine", graphInfo_.fastSessions,
                          graphInfo_.fastSessions > 1 ? L"s" : L"", graphInfo_.fastSessions > 1 ? L"s" : L"");
  const float textRight = kW - 250;  // (the Close button)
  c.Text(l1, {card.left + 24, 340, card.right - 24, 361}, 15, pal::kText);
  c.Text(l2, {card.left + 24, 361, card.right - 24, 382}, 15, pal::kText);
  c.Text(l3, {card.left + 24, 382, card.right - 24, 403}, 13, pal::kTextDim);
  c.Text(l4, {card.left + 24, 405, textRight, 426}, 13, pal::kTextDim);
  c.Text(legend, {card.left + 24, 428, textRight, 452}, 13, pal::kTextDim);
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

}  // namespace pad
