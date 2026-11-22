#include "core/event_loop.h"

#include <windows.h>

namespace core {
void EventLoop::SetThreadDescriptionCompat(const wchar_t* name) { SetThreadDescription(GetCurrentThread(), name); }
}  // namespace core
