#include "win/touch_inject.h"

namespace win {

TouchInjector::~TouchInjector() {
  if (down_) Inject(POINTER_FLAG_UP, last_);
  if (dev_) DestroySyntheticPointerDevice(dev_);
}

bool TouchInjector::Inject(POINTER_FLAGS flags, POINT pt) {
  if (!dev_) dev_ = CreateSyntheticPointerDevice(PT_TOUCH, 1, POINTER_FEEDBACK_DEFAULT);
  if (!dev_) return false;
  POINTER_TYPE_INFO info{};
  info.type = PT_TOUCH;
  POINTER_TOUCH_INFO& t = info.touchInfo;
  t.pointerInfo.pointerType = PT_TOUCH;
  t.pointerInfo.pointerId = 0;
  // The synthetic pointer takes its position relative to the virtual
  // screen's top-left corner, not in screen coordinates: with a monitor
  // above the primary one (virtual top < 0), screen coordinates landed that
  // many pixels too high, and negative ones (on that monitor) went nowhere.
  pt.x -= GetSystemMetrics(SM_XVIRTUALSCREEN);
  pt.y -= GetSystemMetrics(SM_YVIRTUALSCREEN);
  t.pointerInfo.ptPixelLocation = pt;
  t.pointerInfo.pointerFlags = flags;
  t.touchFlags = TOUCH_FLAG_NONE;
  t.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_ORIENTATION | TOUCH_MASK_PRESSURE;
  t.rcContact = {pt.x - 2, pt.y - 2, pt.x + 2, pt.y + 2};
  t.orientation = 90;
  t.pressure = 32000;
  return InjectSyntheticPointerInput(dev_, &info, 1) != FALSE;
}

void TouchInjector::Touch(bool down, POINT pt) {
  if (down) {
    Inject(down_ ? POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT
                 : POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT,
           pt);
    down_ = true;
    last_ = pt;
  } else if (down_) {
    Inject(POINTER_FLAG_UP, last_);
    down_ = false;
  }
}

}  // namespace win
