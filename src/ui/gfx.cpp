#include "ui/gfx.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <tuple>

namespace ui {

namespace {
std::mutex g_mutex;
ComPtr<ID2D1Factory1> g_d2d;
ComPtr<IDWriteFactory5> g_dw;
ComPtr<IWICImagingFactory> g_wic;
ComPtr<IDWriteFontCollection1> g_fonts;  // custom collection (Wii U font) or null
std::wstring g_family = L"Segoe UI";
std::map<std::tuple<int, bool, int, bool>, ComPtr<IDWriteTextFormat>> g_formats;
std::map<std::tuple<std::wstring, int, bool>, float> g_widths;  // (g_mutex) single-line widths measured
}  // namespace

ID2D1Factory1* D2D() {
  std::lock_guard l(g_mutex);
  if (!g_d2d) D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, g_d2d.GetAddressOf());
  return g_d2d.Get();
}

IDWriteFactory5* DWrite() {
  std::lock_guard l(g_mutex);
  if (!g_dw)
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5),
                        reinterpret_cast<IUnknown**>(g_dw.GetAddressOf()));
  return g_dw.Get();
}

IWICImagingFactory* Wic() {
  std::lock_guard l(g_mutex);
  if (!g_wic)
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(g_wic.GetAddressOf()));
  return g_wic.Get();
}

std::wstring LoadUiFont(const std::filesystem::path& ttf) {
  if (ttf.empty()) return g_family;
  auto* dw = DWrite();
  ComPtr<IDWriteFontSetBuilder1> builder;
  ComPtr<IDWriteFontFile> file;
  ComPtr<IDWriteFontSet> set;
  ComPtr<IDWriteFontCollection1> coll;
  if (FAILED(dw->CreateFontSetBuilder(builder.GetAddressOf())) ||
      FAILED(dw->CreateFontFileReference(ttf.c_str(), nullptr, file.GetAddressOf())) ||
      FAILED(builder->AddFontFile(file.Get())) || FAILED(builder->CreateFontSet(set.GetAddressOf())) ||
      FAILED(dw->CreateFontCollectionFromFontSet(set.Get(), coll.GetAddressOf())) || coll->GetFontFamilyCount() == 0)
    return g_family;
  ComPtr<IDWriteFontFamily> fam;
  ComPtr<IDWriteLocalizedStrings> names;
  coll->GetFontFamily(0, fam.GetAddressOf());
  fam->GetFamilyNames(names.GetAddressOf());
  wchar_t name[128] = {};
  names->GetString(0, name, 128);
  std::lock_guard l(g_mutex);
  g_fonts = coll;
  g_family = name;
  g_formats.clear();
  g_widths.clear();
  return g_family;
}

// ------------------------------------------------------------------ Canvas

ID2D1SolidColorBrush* Canvas::Brush(D2D1_COLOR_F c) {
  if (!brush_) rt_->CreateSolidColorBrush(c, brush_.GetAddressOf());
  else brush_->SetColor(c);
  return brush_.Get();
}

IDWriteTextFormat* Canvas::Format(float size, bool bold, Align a, bool wrap) {
  auto key = std::make_tuple((int)std::lround(size * 10), bold, (int)a, wrap);
  DWrite();  // make sure the factory exists (takes the lock itself)
  std::lock_guard l(g_mutex);
  auto it = g_formats.find(key);
  if (it != g_formats.end()) return it->second.Get();
  ComPtr<IDWriteTextFormat> f;
  g_dw->CreateTextFormat(g_family.c_str(), g_fonts.Get(), bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"fr-fr", f.GetAddressOf());
  f->SetTextAlignment(a == Align::Left ? DWRITE_TEXT_ALIGNMENT_LEADING
                      : a == Align::Center ? DWRITE_TEXT_ALIGNMENT_CENTER
                                           : DWRITE_TEXT_ALIGNMENT_TRAILING);
  f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
  g_formats[key] = f;
  return f.Get();
}

void Canvas::Fill(D2D1_RECT_F r, D2D1_COLOR_F c, float radius) {
  if (radius > 0) rt_->FillRoundedRectangle({r, radius, radius}, Brush(c));
  else rt_->FillRectangle(r, Brush(c));
}

void Canvas::Stroke(D2D1_RECT_F r, D2D1_COLOR_F c, float width, float radius) {
  if (radius > 0) rt_->DrawRoundedRectangle({r, radius, radius}, Brush(c), width);
  else rt_->DrawRectangle(r, Brush(c), width);
}

void Canvas::VGradient(D2D1_RECT_F r, D2D1_COLOR_F top, D2D1_COLOR_F bottom, float radius) {
  D2D1_GRADIENT_STOP stops[2] = {{0.f, top}, {1.f, bottom}};
  ComPtr<ID2D1GradientStopCollection> coll;
  rt_->CreateGradientStopCollection(stops, 2, coll.GetAddressOf());
  ComPtr<ID2D1LinearGradientBrush> b;
  rt_->CreateLinearGradientBrush({{r.left, r.top}, {r.left, r.bottom}}, coll.Get(), b.GetAddressOf());
  if (radius > 0) rt_->FillRoundedRectangle({r, radius, radius}, b.Get());
  else rt_->FillRectangle(r, b.Get());
}

void Canvas::Shadow(D2D1_RECT_F r, float radius, float spread) {
  // Cheap soft shadow: a few expanding translucent rounded rects.
  for (int i = (int)spread; i >= 1; --i) {
    D2D1_RECT_F s{r.left - i * 0.5f, r.top - i * 0.25f + 2, r.right + i * 0.5f, r.bottom + i * 0.75f + 1};
    Fill(s, pal::Rgb(0, 0.035f), radius + i * 0.5f);
  }
}

void Canvas::Card(D2D1_RECT_F r, float radius, bool pressed) {
  if (!pressed) Shadow(r, radius);
  VGradient(r, pressed ? pal::Rgb(0xe8e8e8) : pal::kCard, pressed ? pal::Rgb(0xdedede) : pal::Rgb(0xf4f4f4), radius);
  Stroke(r, pal::kCardBorder, 1, radius);
}

void Canvas::Circle(D2D1_POINT_2F c, float r, D2D1_COLOR_F col) { rt_->FillEllipse({c, r, r}, Brush(col)); }
void Canvas::Ring(D2D1_POINT_2F c, float r, D2D1_COLOR_F col, float w) {
  rt_->DrawEllipse({c, r, r}, Brush(col), w);
}
void Canvas::Line(D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_COLOR_F c, float w) {
  rt_->DrawLine(a, b, Brush(c), w);
}

void Canvas::Text(const std::wstring& s, D2D1_RECT_F r, float size, D2D1_COLOR_F c, Align a, bool bold) {
  // Text never spills out of its box: a line too long wraps when the box
  // has room for more lines, otherwise its size goes down (to 80 %), and
  // what still does not fit ends with an ellipsis. (Single lines that fit
  // never wrap: measured widths are not pixel-exact.)
  const float w = r.right - r.left, h = r.bottom - r.top;
  if (s.empty() || w <= 0 || h <= 0) return;
  const bool lines = s.find(L'\n') != std::wstring::npos;
  auto draw = [&](float sz, bool wrap) {
    rt_->DrawTextW(s.c_str(), (UINT32)s.size(), Format(sz, bold, a, wrap), r, Brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
  };
  auto wrappedFits = [&](float sz) {
    ComPtr<IDWriteTextLayout> lay;
    DWrite()->CreateTextLayout(s.c_str(), (UINT32)s.size(), Format(sz, bold, a, true), w, 4000, lay.GetAddressOf());
    DWRITE_TEXT_METRICS m{};
    if (!lay || FAILED(lay->GetMetrics(&m))) return false;
    return m.height <= h + 1 && m.width <= w + 0.5f;
  };
  if (!fit_) return draw(size, lines || s.size() > 60);
  const float smallest = size * 0.8f;
  for (float sz = size;; sz = std::max(smallest, sz - size * 0.05f)) {
    if (!lines && TextWidth(s, sz, bold) <= w + 0.5f) return draw(sz, false);
    if ((lines || h >= sz * 2.3f) && wrappedFits(sz)) return draw(sz, true);
    if (sz <= smallest) break;
  }
  ComPtr<IDWriteTextLayout> lay;
  const bool wrap = lines || h >= smallest * 2.3f;
  DWrite()->CreateTextLayout(s.c_str(), (UINT32)s.size(), Format(smallest, bold, a, wrap), w, h, lay.GetAddressOf());
  if (!lay) return draw(smallest, wrap);
  ComPtr<IDWriteInlineObject> dots;
  DWrite()->CreateEllipsisTrimmingSign(lay.Get(), dots.GetAddressOf());
  DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
  lay->SetTrimming(&trim, dots.Get());
  rt_->DrawTextLayout({r.left, r.top}, lay.Get(), Brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float Canvas::TextWidth(const std::wstring& s, float size, bool bold) {
  const auto key = std::make_tuple(s, (int)std::lround(size * 10), bold);
  {
    std::lock_guard l(g_mutex);
    if (auto it = g_widths.find(key); it != g_widths.end()) return it->second;
  }
  ComPtr<IDWriteTextLayout> lay;
  DWrite()->CreateTextLayout(s.c_str(), (UINT32)s.size(), Format(size, bold, Align::Left), 4000, 200,
                             lay.GetAddressOf());
  DWRITE_TEXT_METRICS m{};
  if (lay) lay->GetMetrics(&m);
  std::lock_guard l(g_mutex);
  if (g_widths.size() > 4000) g_widths.clear();  // (changing texts: clocks, percentages)
  g_widths[key] = m.widthIncludingTrailingWhitespace;
  return m.widthIncludingTrailingWhitespace;
}

float Canvas::TextHeight(const std::wstring& s, float size, float width, bool bold) {
  ComPtr<IDWriteTextLayout> lay;
  DWrite()->CreateTextLayout(s.c_str(), (UINT32)s.size(), Format(size, bold, Align::Left, true), width, 4000,
                             lay.GetAddressOf());
  DWRITE_TEXT_METRICS m{};
  if (lay) lay->GetMetrics(&m);
  return m.height;
}

void Canvas::Bitmap(ID2D1Bitmap* b, D2D1_RECT_F r, float opacity) {
  if (b) rt_->DrawBitmap(b, r, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

void Canvas::Background(D2D1_RECT_F r) {
  VGradient(r, pal::kBgTop, pal::kBgBottom);
  for (float y = r.top + 3; y < r.bottom; y += 6) Line({r.left, y}, {r.right, y}, pal::kStripe, 2);
}

// ------------------------------------------------------------------ icons

namespace {
D2D1_RECT_F Inset(D2D1_RECT_F r, float dx, float dy) { return {r.left + dx, r.top + dy, r.right - dx, r.bottom - dy}; }
float W(D2D1_RECT_F r) { return r.right - r.left; }
float H(D2D1_RECT_F r) { return r.bottom - r.top; }
}  // namespace

void Canvas::IconGamepad(D2D1_RECT_F r, D2D1_COLOR_F body, D2D1_COLOR_F screen) {
  // Landscape GamePad: wide rounded body, screen in the middle, sticks + d-pad.
  float w = W(r), h = H(r);
  float bh = std::min(h, w * 0.5f);
  D2D1_RECT_F b{r.left, r.top + (h - bh) / 2, r.right, r.top + (h + bh) / 2};
  Fill(b, body, bh * 0.32f);
  D2D1_RECT_F s{b.left + w * 0.27f, b.top + bh * 0.16f, b.right - w * 0.27f, b.bottom - bh * 0.16f};
  Fill(s, screen, bh * 0.05f);
  float k = bh * 0.09f;
  Circle({b.left + w * 0.135f, b.top + bh * 0.3f}, k * 1.2f, screen);
  Circle({b.right - w * 0.135f, b.top + bh * 0.3f}, k * 1.2f, screen);
  // d-pad and face buttons
  D2D1_POINT_2F d{b.left + w * 0.135f, b.top + bh * 0.68f};
  Fill({d.x - k * 1.2f, d.y - k * 0.4f, d.x + k * 1.2f, d.y + k * 0.4f}, screen);
  Fill({d.x - k * 0.4f, d.y - k * 1.2f, d.x + k * 0.4f, d.y + k * 1.2f}, screen);
  D2D1_POINT_2F f{b.right - w * 0.135f, b.top + bh * 0.68f};
  for (auto [dx, dy] : {std::pair{0.f, -1.f}, {0.f, 1.f}, {-1.f, 0.f}, {1.f, 0.f}})
    Circle({f.x + dx * k, f.y + dy * k}, k * 0.42f, screen);
}

void Canvas::IconMonitors(D2D1_RECT_F r, D2D1_COLOR_F c, bool mirrored) {
  float w = W(r), h = H(r);
  // PC monitor (left/back) and GamePad (right/front), linked by arrows.
  D2D1_RECT_F mon{r.left, r.top + h * 0.1f, r.left + w * 0.58f, r.top + h * 0.62f};
  Stroke(mon, c, w * 0.045f, w * 0.03f);
  Line({(mon.left + mon.right) / 2, mon.bottom}, {(mon.left + mon.right) / 2, mon.bottom + h * 0.12f}, c, w * 0.045f);
  Line({mon.left + w * 0.14f, mon.bottom + h * 0.12f}, {mon.right - w * 0.14f, mon.bottom + h * 0.12f}, c, w * 0.045f);
  D2D1_RECT_F pad{r.left + w * 0.5f, r.top + h * 0.45f, r.right, r.bottom - h * 0.05f};
  IconGamepad(pad, c, pal::kWhite);
  if (mirrored) {
    Fill(Inset(mon, w * 0.07f, h * 0.08f), c, 2);
  }
}

void Canvas::IconExtend(D2D1_RECT_F r, D2D1_COLOR_F c) {
  float w = W(r), h = H(r);
  D2D1_RECT_F mon{r.left, r.top + h * 0.1f, r.left + w * 0.58f, r.top + h * 0.62f};
  Stroke(mon, c, w * 0.045f, w * 0.03f);
  Line({(mon.left + mon.right) / 2, mon.bottom}, {(mon.left + mon.right) / 2, mon.bottom + h * 0.12f}, c, w * 0.045f);
  Line({mon.left + w * 0.14f, mon.bottom + h * 0.12f}, {mon.right - w * 0.14f, mon.bottom + h * 0.12f}, c, w * 0.045f);
  // "+" inside the monitor: an extra screen
  D2D1_POINT_2F m{(mon.left + mon.right) / 2, (mon.top + mon.bottom) / 2};
  Line({m.x - w * 0.1f, m.y}, {m.x + w * 0.1f, m.y}, c, w * 0.05f);
  Line({m.x, m.y - w * 0.1f}, {m.x, m.y + w * 0.1f}, c, w * 0.05f);
  IconGamepad({r.left + w * 0.5f, r.top + h * 0.45f, r.right, r.bottom - h * 0.05f}, c, pal::kWhite);
}

void Canvas::IconSpace(D2D1_RECT_F r, D2D1_COLOR_F c) {
  float w = W(r), h = H(r);
  // Stacked app windows.
  for (int i = 2; i >= 0; --i) {
    float o = i * w * 0.12f;
    D2D1_RECT_F win{r.left + o, r.top + h * 0.3f - o * 0.8f, r.left + w * 0.66f + o, r.top + h * 0.8f - o * 0.8f};
    Fill(win, pal::kWhite, w * 0.04f);
    Stroke(win, c, w * 0.04f, w * 0.04f);
    Fill({win.left, win.top, win.right, win.top + h * 0.1f}, c, w * 0.04f);
  }
}

void Canvas::IconGear(D2D1_RECT_F r, D2D1_COLOR_F c) {
  D2D1_POINT_2F m{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
  float R = std::min(W(r), H(r)) / 2;
  for (int i = 0; i < 8; ++i) {
    float a = i * 3.14159265f / 4;
    D2D1_POINT_2F p{m.x + std::cos(a) * R * 0.78f, m.y + std::sin(a) * R * 0.78f};
    Circle(p, R * 0.2f, c);
  }
  Circle(m, R * 0.72f, c);
  Circle(m, R * 0.3f, pal::kWhite);
}

void Canvas::IconSignal(D2D1_RECT_F r, int bars, D2D1_COLOR_F on, D2D1_COLOR_F off) {
  float w = W(r), h = H(r), bw = w / 5.5f;
  for (int i = 0; i < 4; ++i) {
    float bh = h * (0.3f + 0.7f * i / 3);
    float x = r.left + i * bw * 1.45f;
    Fill({x, r.bottom - bh, x + bw, r.bottom}, i < bars ? on : off, bw * 0.25f);
  }
}

void Canvas::IconBattery(D2D1_RECT_F r, int level, bool charging, D2D1_COLOR_F c, int alert) {
  float w = W(r), h = H(r);
  float cap = std::max(2.f, w * 0.08f);
  D2D1_RECT_F body{r.left, r.top, r.right - cap - 1, r.bottom};
  float rad = h * 0.28f;
  Fill(body, pal::Rgb(0xffffff, 0.9f), rad);
  Stroke(body, c, 1.5f, rad);
  Fill({body.right + 1, r.top + h * 0.3f, r.right, r.bottom - h * 0.3f}, c, cap * 0.5f);
  const bool red = alert >= 0 ? alert > 0 : level <= 15;
  D2D1_COLOR_F fill = charging ? pal::kGreen : red ? pal::kRed : level <= 30 ? pal::kOrange : pal::Rgb(0x6c6c6c);
  float pad = 2.5f;
  float inner = (W(body) - 2 * pad) * std::clamp(level, 0, 100) / 100.f;
  if (inner > 0.5f) Fill({body.left + pad, body.top + pad, body.left + pad + inner, body.bottom - pad}, fill, rad * 0.6f);
  if (charging) {
    // Lightning bolt, outlined so it reads over the fill.
    float cx = (body.left + body.right) / 2, cy = (body.top + body.bottom) / 2, s2 = h * 0.42f;
    D2D1_POINT_2F p[] = {{cx + s2 * 0.15f, cy - s2},        {cx - s2 * 0.55f, cy + s2 * 0.12f},
                         {cx - s2 * 0.02f, cy + s2 * 0.12f}, {cx - s2 * 0.15f, cy + s2},
                         {cx + s2 * 0.55f, cy - s2 * 0.12f}, {cx + s2 * 0.02f, cy - s2 * 0.12f}};
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> sink;
    D2D()->CreatePathGeometry(g.GetAddressOf());
    g->Open(sink.GetAddressOf());
    sink->BeginFigure(p[0], D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(p + 1, 5);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt_->DrawGeometry(g.Get(), Brush(pal::Rgb(0x2a2a2a)), 1.6f);
    rt_->FillGeometry(g.Get(), Brush(pal::Rgb(0xfff27a)));
  }
}

void Canvas::IconUser(D2D1_RECT_F r, D2D1_COLOR_F c) {
  D2D1_POINT_2F m{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
  float R = std::min(W(r), H(r)) / 2;
  Circle(m, R, c);
  Circle({m.x, m.y - R * 0.22f}, R * 0.34f, pal::kWhite);
  rt_->FillEllipse({{m.x, m.y + R * 0.62f}, R * 0.58f, R * 0.42f}, Brush(pal::kWhite));
}

void Canvas::IconLock(D2D1_RECT_F r, D2D1_COLOR_F c) {
  const float w = W(r), h = H(r), cx = (r.left + r.right) / 2;
  const float bodyTop = r.top + h * 0.44f, sw = w * 0.13f, sr = w * 0.27f;
  // Shackle: a U open at the bottom, its legs going into the body.
  ComPtr<ID2D1PathGeometry> g;
  ComPtr<ID2D1GeometrySink> sink;
  D2D()->CreatePathGeometry(g.GetAddressOf());
  if (g && SUCCEEDED(g->Open(sink.GetAddressOf()))) {
    const float top = r.top + sw / 2 + sr, legY = bodyTop + 2;
    sink->BeginFigure({cx - sr, legY}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLine({cx - sr, top});
    sink->AddArc({{cx + sr, top}, {sr, sr}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL});
    sink->AddLine({cx + sr, legY});
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    rt_->DrawGeometry(g.Get(), Brush(c), sw);
  }
  D2D1_RECT_F body{r.left, bodyTop, r.right, r.bottom};
  Fill(body, c, w * 0.14f);
  // Keyhole: a darker mark on the body.
  float ky = (bodyTop + r.bottom) / 2 - h * 0.03f, kr = w * 0.1f;
  rt_->FillRectangle({cx - kr * 0.45f, ky, cx + kr * 0.45f, ky + kr * 2.4f}, Brush(pal::Rgb(0x000000, 0.55f * c.a)));
  rt_->FillEllipse({{cx, ky}, kr, kr}, Brush(pal::Rgb(0x000000, 0.55f * c.a)));
}

ComPtr<ID2D1Bitmap> LoadBitmapFile(ID2D1RenderTarget* rt, const std::wstring& path) {
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICFormatConverter> conv;
  ComPtr<ID2D1Bitmap> bmp;
  auto* wic = Wic();
  if (!wic || FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
                                                    dec.GetAddressOf())) ||
      FAILED(dec->GetFrame(0, frame.GetAddressOf())) || FAILED(wic->CreateFormatConverter(conv.GetAddressOf())) ||
      FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                              WICBitmapPaletteTypeMedianCut)) ||
      FAILED(rt->CreateBitmapFromWicBitmap(conv.Get(), bmp.GetAddressOf())))
    return nullptr;
  return bmp;
}

}  // namespace ui
