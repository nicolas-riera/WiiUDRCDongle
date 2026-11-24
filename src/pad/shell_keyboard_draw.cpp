// The on-screen keyboard: drawing (translucent panel, glossy keys, the
// selection frame on the focused key).
#include "pad/shell_internal.h"

namespace pad {

namespace {
constexpr float kKbH = 232;
constexpr D2D1_COLOR_F kCyan = pal::Rgb(0x0bb0ef), kCyanLight = pal::Rgb(0x22c4ff);

// A chevron pointing left (-1, 0), right (1, 0), up (0, -1) or down (0, 1).
void Chevron(Canvas& c, D2D1_POINT_2F m, float s, int dx, int dy, D2D1_COLOR_F col) {
  // (the tip on the side it points to)
  if (dx) {
    c.Line({m.x - dx * s * 0.5f, m.y - s}, {m.x + dx * s * 0.5f, m.y}, col, 2.5f);
    c.Line({m.x + dx * s * 0.5f, m.y}, {m.x - dx * s * 0.5f, m.y + s}, col, 2.5f);
  } else {
    c.Line({m.x - s, m.y - dy * s * 0.5f}, {m.x, m.y + dy * s * 0.5f}, col, 2.5f);
    c.Line({m.x, m.y + dy * s * 0.5f}, {m.x + s, m.y - dy * s * 0.5f}, col, 2.5f);
  }
}
}  // namespace

std::wstring Shell::KbLabel(int row, int col) const {
  const KbKey& k = kb_.layout.rows[row][col];
  switch (k.kind) {
    case KbKind::Char: {
      const wchar_t ch = k.ch[(kb_.shift ? 1 : 0) | (kb_.altGr ? 2 : 0)];
      return ch ? std::wstring(1, ch) : L"";
    }
    case KbKind::Backspace: return L"Effacer";
    case KbKind::Enter: return L"Entrée";
    case KbKind::Shift: return kb_.shift == 2 ? L"MAJ" : L"Maj";
    case KbKind::AltGr: return L"AltGr";
    case KbKind::Space: return L"Espace";
    case KbKind::Close: return L"Fermer";
    default: return L"";
  }
}

void Shell::DrawKeyboard(Canvas& c) {
  if (kb_.layout.rows.empty()) return;
  const float top = KbTop();
  // The panel: translucent, the picture still showing through.
  Glass(c, {6, top + 2, kW - 6, top + kKbH - 2}, 14, false, 0.80f);
  for (int r = 0; r < (int)kb_.layout.rows.size(); ++r) {
    for (int col = 0; col < (int)kb_.layout.rows[r].size(); ++col) {
      const KbKey& k = kb_.layout.rows[r][col];
      const D2D1_RECT_F kr = KbKeyRect(r, col);
      const bool down = kb_.downRow == r && kb_.downCol == col;
      const D2D1_POINT_2F mid{(kr.left + kr.right) / 2, (kr.top + kr.bottom) / 2};
      const std::wstring label = KbLabel(r, col);
      if (k.kind == KbKind::Enter) {  // (the accent key)
        c.Shadow(kr, 8, down ? 1.f : 3.f);
        c.VGradient(kr, down ? kCyan : kCyanLight, kCyan, 8);
        c.Stroke(kr, pal::Rgb(0x0790c4), 1.2f, 8);
        c.Text(label, kr, 17, pal::kWhite, Align::Center, true);
        continue;
      }
      GlossButton(c, kr, 8, down);
      const bool special = k.kind != KbKind::Char && k.kind != KbKind::Space;
      if (special) c.Fill(kr, pal::Rgb(0x8c9298, 0.16f), 8);  // (the keyboard's own keys: greyer)
      const bool lit = (k.kind == KbKind::Shift && kb_.shift) || (k.kind == KbKind::AltGr && kb_.altGr);
      if (lit) c.Stroke(Grow(kr, -2), kCyan, 2, 6);
      switch (k.kind) {
        case KbKind::Left: Chevron(c, mid, 7, -1, 0, kInk); break;
        case KbKind::Right: Chevron(c, mid, 7, 1, 0, kInk); break;
        case KbKind::Move: Chevron(c, mid, 8, 0, kb_.top ? 1 : -1, kInk); break;  // (towards where it goes)
        case KbKind::Char:
          c.Text(label, kr, 21, label.empty() ? kInkDim : kInk, Align::Center);
          break;
        default:
          c.Text(label, kr, k.kind == KbKind::Space ? 15.f : 16.f, lit ? kCyan : (k.kind == KbKind::Space ? kInkDim : kInk),
                 Align::Center, lit);
          break;
      }
    }
  }
  // The selection frame (buttons), as everywhere on the pad.
  if (kb_.open && !touchMode_ && kb_.row < (int)kb_.layout.rows.size() &&
      kb_.col < (int)kb_.layout.rows[kb_.row].size()) {
    curTarget_ = Grow(KbKeyRect(kb_.row, kb_.col), 3);
    curTargetRadius_ = 10;
    curSeen_ = true;
  }
}

}  // namespace pad
