// Pad windows of other processes.
// (part of space_hook.cpp, inside its anonymous namespace)

// ---------------------------------------------------------------- windows of other processes
// A pad window of another process (Steam bringing its Big Picture window
// forward from steam.exe): left where it is, never activated.
bool ForeignPad(HWND h) {
  if (!h) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (!pid || pid == GetCurrentProcessId()) return false;
  static std::mutex mu;
  static HWND lastH = nullptr;
  static bool lastR = false;
  static ULONGLONG lastAt = 0;
  std::lock_guard l(mu);
  ULONGLONG now = GetTickCount64();
  if (h == lastH && now - lastAt < 1000) return lastR;
  bool r = false;
  space::SharedView v;
  if (space::OpenShared(pid, &v)) {
    for (uint32_t i = 0; i < v.sh->windowCount && i < (uint32_t)space::kMaxWindows; ++i)
      if (v.sh->windows[i].hwnd == (uint64_t)(uintptr_t)h) r = true;
    v.Close();
  }
  lastH = h, lastR = r, lastAt = now;
  return r;
}
