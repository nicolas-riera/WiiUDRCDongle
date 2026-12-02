// "Second espace": a window's picture for the pad's window picker.
#include "space/window_capture.h"

#include <algorithm>

namespace space {

bool WindowPicture(HWND h, int w, int ht, std::vector<uint8_t>& bgra) {
  RECT cr{};
  if (!IsWindow(h) || !GetClientRect(h, &cr) || cr.right <= 0 || cr.bottom <= 0 || w <= 0 || ht <= 0) return false;
  const int cw = cr.right, ch = cr.bottom;
  BITMAPINFO bi{};
  bi.bmiHeader = {sizeof(BITMAPINFOHEADER), cw, -ch, 1, 32, BI_RGB};
  void* bits = nullptr;
  HDC screen = GetDC(nullptr);
  HDC dc = CreateCompatibleDC(screen);
  HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!dc || !bmp || !bits) {
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
    return false;
  }
  HGDIOBJ old = SelectObject(dc, bmp);
  constexpr UINT kFullContent = 2;  // PW_RENDERFULLCONTENT
  const bool ok = PrintWindow(h, dc, PW_CLIENTONLY | kFullContent) != FALSE;
  SelectObject(dc, old);
  DeleteDC(dc);
  bool any = false;
  if (ok) {
    // Fitted, its shape kept (black bars), nearest of the block centre.
    const float s = std::min((float)w / cw, (float)ht / ch);
    const int dw = std::max(1, (int)(cw * s)), dh = std::max(1, (int)(ch * s));
    const int x0 = (w - dw) / 2, y0 = (ht - dh) / 2;
    bgra.assign((size_t)w * ht * 4, 0);
    for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
    const uint8_t* src = (const uint8_t*)bits;
    for (int y = 0; y < dh; ++y) {
      const uint8_t* row = src + (size_t)((y * ch + ch / 2) / dh) * cw * 4;
      uint8_t* out = &bgra[((size_t)(y0 + y) * w + x0) * 4];
      for (int x = 0; x < dw; ++x) {
        const uint8_t* p = row + (size_t)((x * cw + cw / 2) / dw) * 4;
        out[x * 4] = p[0], out[x * 4 + 1] = p[1], out[x * 4 + 2] = p[2];
        any = any || p[0] > 8 || p[1] > 8 || p[2] > 8;
      }
    }
  }
  DeleteObject(bmp);
  return ok && any;
}

}  // namespace space
