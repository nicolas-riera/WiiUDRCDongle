// Shared state: the pad windows, the program's side, logging.
// (part of space_hook.cpp, inside its anonymous namespace)

space::Shared* volatile g_sh = nullptr;  // null: not attached (every hook passes through)
HANDLE g_inEvent = nullptr;
HMODULE g_self = nullptr;
wchar_t g_selfPath[MAX_PATH];
std::recursive_mutex g_mu;
bool g_hooked = false;
thread_local int t_internal = 0;  // > 0 while we move windows ourselves
POINT g_cursor{};                 // the pad's pointer, screen coordinates
RECT g_clip{};                    // the pointer's confinement the program asked for (never applied)
bool g_clipped = false;
UINT g_adoptMsg = 0;              // (registered) adopt the window on its own thread
UINT g_shownMsg = 0;              // (registered, posted) a main pad window was shown: its geometry, activation
UINT g_pointerMsg = 0;            // (registered, sent) hand the window the pad's pointer message on its thread
// The program is told every screen is the pad's (small_screen.inl).
std::atomic<bool> g_smallScreen{false};
bool SmallScreen() {
  space::Shared* sh = g_sh;
  return g_smallScreen && sh && sh->mode == space::Mode::Full;
}

struct Managed {
  HWND h;
  bool popup;            // owned / tool / menu window: not a pad main window
  bool shown = false;
  bool subclassed = false;
  WINDOWPLACEMENT virt{sizeof(WINDOWPLACEMENT)};  // what the program believes
  bool virtValid = false;
  // Its own WS_EX_TOOLWINDOW / WS_EX_APPWINDOW: for real every pad window is a
  // tool window (the taskbar never lists it; cloaking alone does not keep it
  // off the taskbar), what the program reads is its own choice.
  DWORD origEx = 0;
  bool origKnown = false;
  bool activated = false;  // the activation messages were sent
  bool ownSize = false;    // refuses the pad's size (a fullscreen game): kept at its own, only moved
  LONG refusedW = 0, refusedH = 0;  // the size it kept when last refusing
  LPARAM sizeSeen = -1;    // the client size its last WM_SIZE told it
};
std::vector<Managed> g_wins;
HWND g_main = nullptr;
std::set<HWND> g_pcShown;     // the program's visible top-level windows on the PC
std::set<HWND> g_hosts;       // (g_mu) another program's pad windows holding ours (WebView2's page in the app's window)
ULONGLONG g_foreignAt = 0;    // last WM_COPYDATA from another process (a launch forwarded from the PC)

// Creation in progress on this thread (top-level windows, innermost last).
struct Creating {
  DWORD ex;
  bool pad;
};
thread_local std::vector<Creating> t_creating;
// The message this thread handles is for a pad window (WH_GETMESSAGE).
thread_local bool t_padCtx = false;
thread_local bool t_ourKillFocus = false;  // a WM_KILLFOCUS of the pad's virtual focus (let through)
// GetMessageExtraInfo for the message this thread handles: a pad touch's
// mouse message is marked as touch's, as Windows marks them (0: the real one).
thread_local LPARAM t_padExtra = 0;
int g_buttons = 0;  // MK_* held (the pad's)

constexpr DWORD kTaskbarBits = WS_EX_TOOLWINDOW | WS_EX_APPWINDOW;
DWORD RealExStyle(DWORD wanted) { return (wanted & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW; }

// Tracing (diagnostics): SPACE_LOG names the file; or, for programs started
// by another (Steam's games), %APPDATA%\WiiUDRCDongle\space-trace.on present
// when the module loads: space-trace.log beside it.
const std::string& TraceFile() {
  static const std::string path = [] {
    if (const char* lf = getenv("SPACE_LOG")) return std::string(lf);
    char dir[MAX_PATH];
    if (!GetEnvironmentVariableA("APPDATA", dir, MAX_PATH)) return std::string();
    const std::string base = std::string(dir) + "\\WiiUDRCDongle\\space-trace.";
    return GetFileAttributesA((base + "on").c_str()) != INVALID_FILE_ATTRIBUTES ? base + "log" : std::string();
  }();
  return path;
}

void HookLog(const char* fmt, ...) {
  space::Shared* sh = g_sh;
  char buf[512];
  va_list a;
  va_start(a, fmt);
  vsnprintf(buf, sizeof buf, fmt, a);
  va_end(a);
  if (const std::string& lf = TraceFile(); !lf.empty()) {
    if (FILE* f = fopen(lf.c_str(), "a")) {
      fprintf(f, "%lu [%lu] %s\n", GetTickCount(), GetCurrentProcessId(), buf);
      fclose(f);
    }
  }
  OutputDebugStringA(buf);
  if (!sh) return;
  memcpy(sh->log, buf, sizeof buf);
  InterlockedIncrement(&sh->logSeq);
}
bool Tracing() {
  static int on = TraceFile().empty() ? 0 : 1;
  return on;
}
