#pragma once
// Synthetic touch input for Windows (GamePad touch screen -> PC screen in the
// Duplication mode): one finger, injected with InjectSyntheticPointerInput.
#include <windows.h>

namespace win {

class TouchInjector {
 public:
  TouchInjector() = default;
  ~TouchInjector();
  // Finger down / moved (keep calling while held: Windows cancels a contact
  // that gets no update for a while) / lifted. Coordinates in desktop pixels.
  void Touch(bool down, POINT pt);
  bool active() const { return down_; }

 private:
  bool Inject(POINTER_FLAGS flags, POINT pt);
  HSYNTHETICPOINTERDEVICE dev_ = nullptr;
  bool down_ = false;
  POINT last_{};
};

}  // namespace win
