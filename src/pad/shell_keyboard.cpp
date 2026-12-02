// The on-screen keyboard: opening, closing, buttons, touch, the keys typed.
#include "pad/shell_internal.h"

namespace pad {

namespace {
constexpr float kKbH = 232, kKbPad = 8, kKbRowH = 38, kKbRowGap = 6;
constexpr int kKbMs = 220;   // sliding in / out
constexpr int kKbMoveMs = 260;  // moving between the top and the bottom
}  // namespace

bool Shell::KbVisible() const { return kb_.open || (kb_.closeAt && NowMs() - kb_.closeAt < kKbMs); }

float Shell::KbTop() const {
  const float bottom = kH - kKbH, top = 0;
  const int64_t now = NowMs();
  float at = kb_.top ? top : bottom;
  if (kb_.moveAt && now - kb_.moveAt < kKbMoveMs) {  // (gliding to the other edge)
    const float from = kb_.top ? bottom : top;
    at = from + (at - from) * EaseOut((now - kb_.moveAt) / (float)kKbMoveMs);
  }
  // Sliding in from its edge, out to it.
  float shown = 1;
  if (kb_.open && now - kb_.openAt < kKbMs) shown = EaseOut((now - kb_.openAt) / (float)kKbMs);
  if (!kb_.open) shown = 1 - EaseOut((now - kb_.closeAt) / (float)kKbMs);
  const float away = kb_.top ? -kKbH : kH;
  return away + (at - away) * shown;
}

D2D1_RECT_F Shell::KbKeyRect(int row, int col) const {
  const auto& k = kb_.layout.rows[row][col];
  const float u = (kW - 2 * kKbPad) / kb_.layout.units;
  const float y = KbTop() + kKbPad + 4 + row * (kKbRowH + kKbRowGap);
  return {kKbPad + k.x * u + 3, y, kKbPad + (k.x + k.w) * u - 3, y + kKbRowH};
}

void Shell::ToggleKeyboard() {
  if (kb_.open) {
    kb_.open = false;
    kb_.closeAt = NowMs();
    kb_.downRow = -1;
    host_.sound(Sfx::KbClose);
    Render();
    return;
  }
  // Over what the pad shows (the duplicated screen, an app), nothing else on it.
  const bool screen = (mode_ == Mode::Duplicate && dupStreaming_ && !picking_) || SpaceShowing();
  if (!screen || asleep_ || capture_ || powerMenu_ || confirm_ || graph_ || winPick_) return;
  kb_.layout = SystemKeyboard();  // (the PC's layout now: it may have changed)
  kb_.open = true;
  kb_.openAt = NowMs();
  kb_.closeAt = 0;
  kb_.shift = 0;
  kb_.altGr = false;
  kb_.row = std::min<int>(kb_.row, (int)kb_.layout.rows.size() - 1);
  kb_.col = std::min<int>(kb_.col, (int)kb_.layout.rows[kb_.row].size() - 1);
  kb_.downRow = -1;
  kb_.fingerOnApp = false;
  host_.sound(Sfx::KbOpen);
  Render();
}

// Up / down: the key of the other row nearest below / above the focused one.
void Shell::KbMoveFocus(int dx, int dy) {
  const auto& rows = kb_.layout.rows;
  if (dx) {
    const int n = (int)rows[kb_.row].size();
    kb_.col = (kb_.col + dx + n) % n;
  }
  if (dy) {
    const auto& k = rows[kb_.row][kb_.col];
    const float cx = k.x + k.w / 2;
    kb_.row = (kb_.row + dy + (int)rows.size()) % (int)rows.size();
    int best = 0;
    float bestD = 1e9f;
    for (int i = 0; i < (int)rows[kb_.row].size(); ++i) {
      const auto& o = rows[kb_.row][i];
      const float d = std::abs(o.x + o.w / 2 - cx);
      if (d < bestD) bestD = d, best = i;
    }
    kb_.col = best;
  }
  host_.sound(Sfx::KbCursor);
}

// Buttons, while it is open: the D-pad / stick move between the keys, A
// types the focused one; B erases, Y is a space, X is Shift, L / R move the
// text cursor, + is Enter, ZL is AltGr.
bool Shell::KbButtons(uint32_t pressed) {
  if (!kb_.open) return false;
  if (touchMode_) {  // (first press after touching: the cursor comes back first)
    touchMode_ = false;
    if (pressed & (drc::BTN_UP | drc::BTN_DOWN | drc::BTN_LEFT | drc::BTN_RIGHT)) {
      host_.sound(Sfx::KbCursor);
      Render();
      return true;
    }
  }
  if (pressed & drc::BTN_LEFT) KbMoveFocus(-1, 0);
  if (pressed & drc::BTN_RIGHT) KbMoveFocus(1, 0);
  if (pressed & drc::BTN_UP) KbMoveFocus(0, -1);
  if (pressed & drc::BTN_DOWN) KbMoveFocus(0, 1);
  auto pressKind = [&](KbKind kind) {
    for (int r = 0; r < (int)kb_.layout.rows.size(); ++r)
      for (int c = 0; c < (int)kb_.layout.rows[r].size(); ++c)
        if (kb_.layout.rows[r][c].kind == kind) return KbPress(r, c);
  };
  if (pressed & drc::BTN_A) KbPress(kb_.row, kb_.col);
  if (pressed & drc::BTN_B) pressKind(KbKind::Backspace);
  if (pressed & drc::BTN_Y) pressKind(KbKind::Space);
  if (pressed & drc::BTN_X) pressKind(KbKind::Shift);
  if (pressed & drc::BTN_L) pressKind(KbKind::Left);
  if (pressed & drc::BTN_R) pressKind(KbKind::Right);
  if (pressed & drc::BTN_PLUS) pressKind(KbKind::Enter);
  if (pressed & drc::BTN_ZL) pressKind(KbKind::AltGr);
  Render();
  return true;
}

// The finger: on the keyboard it types the key it is lifted from (if it is
// still the one it went down on); elsewhere it is the app's / the PC's.
bool Shell::KbTouch(bool down, float px, float py) {
  if (!KbVisible()) return false;
  const float top = KbTop();
  const bool onKb = py >= top && py < top + kKbH;
  if (down && !touchDown_) {
    touchDown_ = true;
    kb_.fingerOnApp = !onKb;
    touchMode_ = true;
    kb_.downRow = -1;
  }
  if (kb_.fingerOnApp) {  // (the finger began on the picture: it is the screen's until lifted)
    if (!down) touchDown_ = false;
    if (host_.touchScreen) host_.touchScreen(down, px / kW, py / kH);
    return true;
  }
  int hr = -1, hc = -1;
  if (kb_.open)
    for (int r = 0; r < (int)kb_.layout.rows.size(); ++r)
      for (int c = 0; c < (int)kb_.layout.rows[r].size(); ++c)
        if (In(Grow(KbKeyRect(r, c), 3), px, py)) hr = r, hc = c;
  if (down) {
    if (hr != kb_.downRow || hc != kb_.downCol) {
      if (hr >= 0 && kb_.downRow < 0) host_.sound(Sfx::Touch);
      kb_.downRow = hr;
      kb_.downCol = hc;
      Render();
    }
    return true;
  }
  touchDown_ = false;
  if (kb_.downRow >= 0 && hr == kb_.downRow && hc == kb_.downCol) {
    kb_.row = hr, kb_.col = hc;
    KbPress(hr, hc);
  }
  kb_.downRow = -1;
  Render();
  return true;
}

void Shell::KbSend(UINT vk, wchar_t ch) {
  if (!host_.typeKey) return;
  host_.typeKey(vk, true, ch);
  host_.typeKey(vk, false, 0);
}

void Shell::KbPress(int row, int col) {
  const KbKey& k = kb_.layout.rows[row][col];
  switch (k.kind) {
    case KbKind::Char: {
      const int state = (kb_.shift ? 1 : 0) | (kb_.altGr ? 2 : 0);
      const wchar_t ch = k.ch[state];
      if (!ch) {
        host_.sound(Sfx::Error);
        return;
      }
      KbSend(k.vk, ch);
      host_.sound(Sfx::KbKey);
      if (kb_.shift == 1) kb_.shift = 0;  // (once)
      break;
    }
    case KbKind::Space:
      KbSend(VK_SPACE, L' ');
      host_.sound(Sfx::KbKey);
      break;
    case KbKind::Backspace:
      KbSend(VK_BACK, 0);
      host_.sound(Sfx::KbDelete);
      break;
    case KbKind::Enter:
      KbSend(VK_RETURN, L'\r');
      host_.sound(Sfx::KbEnter);
      break;
    case KbKind::Left:
    case KbKind::Right:
      KbSend(k.vk, 0);
      host_.sound(Sfx::KbCursor);
      break;
    case KbKind::Shift: {
      // Once: the next character; a second tap soon after: locked; again: off.
      const int64_t now = NowMs();
      if (kb_.shift == 0) kb_.shift = 1;
      else if (kb_.shift == 1 && now - kb_.shiftAt < 400) kb_.shift = 2;
      else kb_.shift = 0;
      kb_.shiftAt = now;
      host_.sound(kb_.shift ? Sfx::KbShiftOn : Sfx::KbShiftOff);
      break;
    }
    case KbKind::AltGr:
      kb_.altGr = !kb_.altGr;
      host_.sound(Sfx::KbChange);
      break;
    case KbKind::Move:
      kb_.top = !kb_.top;
      kb_.moveAt = NowMs();
      host_.sound(Sfx::KbChange);
      break;
    case KbKind::Close:
      ToggleKeyboard();
      return;
  }
  Render();
}

}  // namespace pad
