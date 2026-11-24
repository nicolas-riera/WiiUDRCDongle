#pragma once
// The pad's on-screen keyboard: its keys, laid out as the PC's keyboard
// (AZERTY, QWERTY, QWERTZ...: the characters each key gives, read from the
// Windows layout in use), plus the keyboard's own keys (Shift, AltGr, Space,
// cursor, Enter, Backspace, moving it, closing it).
#include <windows.h>

#include <string>
#include <vector>

namespace pad {

enum class KbKind { Char, Backspace, Enter, Shift, AltGr, Space, Left, Right, Move, Close };

struct KbKey {
  KbKind kind = KbKind::Char;
  UINT vk = 0;
  // Characters of a Char key: plain, Shift, AltGr, Shift + AltGr (0: none).
  wchar_t ch[4] = {};
  float x = 0, w = 1;  // position and width in key units, in its row
};

struct KbLayout {
  std::vector<std::vector<KbKey>> rows;
  float units = 15;  // the widest row
  HKL hkl = nullptr;
};

KbLayout SystemKeyboard();

}  // namespace pad
