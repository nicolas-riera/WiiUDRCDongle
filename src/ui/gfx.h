#pragma once
// Small Direct2D/DirectWrite drawing layer shared by the PC window and the
// GamePad screen. Look: light, rounded, soft shadows, cyan accent (in the
// spirit of the Wii U system UI, drawn from scratch).
#include <d2d1_1.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <filesystem>
#include <map>
#include <string>

namespace ui {

using Microsoft::WRL::ComPtr;

namespace pal {
constexpr D2D1_COLOR_F Rgb(uint32_t rgb, float a = 1.f) {
  return {((rgb >> 16) & 0xff) / 255.f, ((rgb >> 8) & 0xff) / 255.f, (rgb & 0xff) / 255.f, a};
}
inline constexpr D2D1_COLOR_F kBgTop = Rgb(0xf7f7f7);
inline constexpr D2D1_COLOR_F kBgBottom = Rgb(0xe4e4e4);
inline constexpr D2D1_COLOR_F kStripe = Rgb(0xffffff, 0.55f);
inline constexpr D2D1_COLOR_F kCard = Rgb(0xffffff);
inline constexpr D2D1_COLOR_F kCardBorder = Rgb(0xd2d2d2);
inline constexpr D2D1_COLOR_F kShadow = Rgb(0x000000, 0.12f);
inline constexpr D2D1_COLOR_F kText = Rgb(0x3c3c3c);
inline constexpr D2D1_COLOR_F kTextDim = Rgb(0x8c8c8c);
inline constexpr D2D1_COLOR_F kAccent = Rgb(0x00a6e0);
inline constexpr D2D1_COLOR_F kAccentDark = Rgb(0x0086c0);
inline constexpr D2D1_COLOR_F kAccentSoft = Rgb(0x00a6e0, 0.18f);
inline constexpr D2D1_COLOR_F kBar = Rgb(0x5a5a5a);
inline constexpr D2D1_COLOR_F kGreen = Rgb(0x3cb43c);
inline constexpr D2D1_COLOR_F kOrange = Rgb(0xf0a000);
inline constexpr D2D1_COLOR_F kRed = Rgb(0xe03c3c);
inline constexpr D2D1_COLOR_F kWhite = Rgb(0xffffff);
inline constexpr D2D1_COLOR_F kBlack = Rgb(0x000000);
}  // namespace pal

// Process-wide factories (created on first use, COM must be initialized).
ID2D1Factory1* D2D();
IDWriteFactory5* DWrite();
IWICImagingFactory* Wic();

// Use the Wii U system font from the user's dump if available (call once at
// startup, before drawing). Returns the family name in use.
std::wstring LoadUiFont(const std::filesystem::path& cafeStdTtf);

enum class Align { Left, Center, Right };

class Canvas {
 public:
  explicit Canvas(ID2D1RenderTarget* rt, bool fitText = false) : rt_(rt), fit_(fitText) {}
  ID2D1RenderTarget* rt() const { return rt_; }

  void Clear(D2D1_COLOR_F c) { rt_->Clear(c); }
  void Fill(D2D1_RECT_F r, D2D1_COLOR_F c, float radius = 0);
  void Stroke(D2D1_RECT_F r, D2D1_COLOR_F c, float width = 1, float radius = 0);
  void VGradient(D2D1_RECT_F r, D2D1_COLOR_F top, D2D1_COLOR_F bottom, float radius = 0);
  void Shadow(D2D1_RECT_F r, float radius, float spread = 4);  // soft drop shadow
  void Card(D2D1_RECT_F r, float radius = 14, bool pressed = false);
  void Circle(D2D1_POINT_2F c, float r, D2D1_COLOR_F col);
  void Ring(D2D1_POINT_2F c, float r, D2D1_COLOR_F col, float width);
  void Line(D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_COLOR_F c, float width = 1);
  // Text in a box. size in DIPs. Vertically centered. With fitText (the PC
  // windows), a text too long for its box wraps if the box has room for more
  // lines, else gets smaller (to 80 %), else ends with an ellipsis; without
  // (the pad, whose animations move boxes), it is clipped.
  void Text(const std::wstring& s, D2D1_RECT_F r, float size, D2D1_COLOR_F c, Align a = Align::Left,
            bool bold = false);
  float TextWidth(const std::wstring& s, float size, bool bold = false);
  // Height of the text wrapped to `width`.
  float TextHeight(const std::wstring& s, float size, float width, bool bold = false);
  void Bitmap(ID2D1Bitmap* b, D2D1_RECT_F r, float opacity = 1.f);
  // Wii U-like background: vertical gradient with faint horizontal stripes.
  void Background(D2D1_RECT_F r);

  // Icons (drawn in the given box, line-art style).
  void IconGamepad(D2D1_RECT_F r, D2D1_COLOR_F body, D2D1_COLOR_F screen);
  void IconMonitors(D2D1_RECT_F r, D2D1_COLOR_F c, bool mirrored);
  void IconExtend(D2D1_RECT_F r, D2D1_COLOR_F c);
  void IconSpace(D2D1_RECT_F r, D2D1_COLOR_F c);
  void IconGear(D2D1_RECT_F r, D2D1_COLOR_F c);
  void IconSignal(D2D1_RECT_F r, int bars /*0-4*/, D2D1_COLOR_F on, D2D1_COLOR_F off);
  // alert: the pad's own low state (0 none, 1 low, 2 very low: its LED red),
  // which alone fills it red; -1: from the level.
  void IconBattery(D2D1_RECT_F r, int level /*0-100*/, bool charging, D2D1_COLOR_F c, int alert = -1);
  void IconUser(D2D1_RECT_F r, D2D1_COLOR_F c);
  void IconLock(D2D1_RECT_F r, D2D1_COLOR_F c);  // padlock (shackle + body with a keyhole)

 private:
  ID2D1SolidColorBrush* Brush(D2D1_COLOR_F c);
  IDWriteTextFormat* Format(float size, bool bold, Align a, bool wrap = true);

  ID2D1RenderTarget* rt_;
  bool fit_ = false;
  ComPtr<ID2D1SolidColorBrush> brush_;
};

// Loads an image file (PNG/JPEG/...) as a D2D bitmap for `rt`.
ComPtr<ID2D1Bitmap> LoadBitmapFile(ID2D1RenderTarget* rt, const std::wstring& path);

}  // namespace ui
