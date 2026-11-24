#include "pad/keyboard_layout.h"

namespace pad {

namespace {

// The character a key gives in a state (Shift / AltGr): a dead key gives its
// own spacing character (^, ¨, `). Windows' keyboard state is left alone.
wchar_t CharOf(UINT vk, UINT sc, bool shift, bool altGr, HKL hkl) {
  BYTE st[256] = {};
  if (shift) st[VK_SHIFT] = st[VK_LSHIFT] = 0x80;
  if (altGr) st[VK_CONTROL] = st[VK_LCONTROL] = st[VK_MENU] = st[VK_RMENU] = 0x80;
  wchar_t buf[8] = {};
  const int n = ToUnicodeEx(vk, sc, st, buf, 8, 4 /* keep the keyboard state */, hkl);
  if (n == 0) return 0;
  const wchar_t c = buf[0];
  return c >= 0x20 && c != 0x7f ? c : 0;  // (control characters: not keys of this keyboard)
}

KbKey CharKey(UINT sc, float x, HKL hkl) {
  KbKey k;
  k.vk = MapVirtualKeyExW(sc, MAPVK_VSC_TO_VK, hkl);
  for (int s = 0; s < 4; ++s) k.ch[s] = k.vk ? CharOf(k.vk, sc, s & 1, s & 2, hkl) : 0;
  k.x = x;
  return k;
}

KbKey Special(KbKind kind, float x, float w, UINT vk = 0) {
  KbKey k;
  k.kind = kind;
  k.vk = vk;
  k.x = x;
  k.w = w;
  return k;
}

}  // namespace

KbLayout SystemKeyboard() {
  KbLayout l;
  l.hkl = GetKeyboardLayout(0);
  auto row = [&](float x, std::initializer_list<UINT> scs) {
    std::vector<KbKey> r;
    for (UINT sc : scs) {
      KbKey k = CharKey(sc, x, l.hkl);
      if (!k.ch[0] && !k.ch[1]) continue;  // (a key this layout leaves empty: the ISO key on US layouts)
      r.push_back(k);
      x += 1;
    }
    return r;
  };
  // Row 1: digits (and what is left of them), Backspace.
  auto r0 = row(0, {0x29, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d});
  float x0 = r0.empty() ? 0 : r0.back().x + 1;
  r0.push_back(Special(KbKind::Backspace, x0, 15 - x0, VK_BACK));
  // Row 2: letters, Enter.
  auto r1 = row(0.5f, {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b});
  float x1 = r1.empty() ? 0.5f : r1.back().x + 1;
  r1.push_back(Special(KbKind::Enter, x1, 15 - x1, VK_RETURN));
  // Row 3: letters (and the ISO key next to Enter).
  auto r2 = row(0.75f, {0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2b});
  // Row 4: Shift, letters, Shift.
  std::vector<KbKey> r3{Special(KbKind::Shift, 0, 1.5f, VK_SHIFT)};
  auto r3c = row(1.5f, {0x56, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35});
  r3.insert(r3.end(), r3c.begin(), r3c.end());
  float x3 = r3.back().x + r3.back().w;
  r3.push_back(Special(KbKind::Shift, x3, 15 - x3, VK_SHIFT));
  // Row 5: AltGr, cursor, Space, moving / closing the keyboard.
  std::vector<KbKey> r4{Special(KbKind::AltGr, 0, 2, VK_RMENU), Special(KbKind::Left, 2, 1.25f, VK_LEFT),
                        Special(KbKind::Space, 3.25f, 6.5f, VK_SPACE), Special(KbKind::Right, 9.75f, 1.25f, VK_RIGHT),
                        Special(KbKind::Move, 11, 2, 0), Special(KbKind::Close, 13, 2, 0)};
  l.rows = {r0, r1, r2, r3, r4};
  l.units = 15;
  return l;
}

}  // namespace pad
