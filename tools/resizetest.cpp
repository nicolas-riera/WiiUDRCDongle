// Resize test window for the Second espace (with space_proto): it changes its
// own size and style the way games and emulators do, and writes the client
// size it ends up with after each step to the file named on the command line.
// usage: resizetest LOGFILE SCENARIO
//   fullscreen: 1280x720 framed window, then borderless covering its monitor
//               (a game switching to fullscreen), then framed 1280x720 again
//   splash:     640x360 borderless splash, then a resizable 1280x720 window
//   grow:       resizable window that sets its own size 960x540, then 1600x900
//   fixed:      fixed-size framed window (no WS_THICKFRAME) going 800x600 -> 1024x768
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <string>

static FILE* g_log;
static HWND g_h;
static std::wstring g_scenario;
static int g_step = 0;

static void Log(const char* what) {
  RECT c{}, w{};
  GetClientRect(g_h, &c);
  GetWindowRect(g_h, &w);
  fprintf(g_log, "%s: client %ldx%ld, window %ldx%ld at %ld,%ld, style %#lx\n", what, c.right, c.bottom,
          w.right - w.left, w.bottom - w.top, w.left, w.top, (unsigned long)GetWindowLongW(g_h, GWL_STYLE));
  fflush(g_log);
}

static void Framed(int cw, int ch, bool resizable) {
  DWORD st = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
  if (!resizable) st &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
  SetWindowLongW(g_h, GWL_STYLE, st);
  RECT r{0, 0, cw, ch};
  AdjustWindowRect(&r, st, FALSE);
  SetWindowPos(g_h, nullptr, 100, 100, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_FRAMECHANGED);
}

static void Borderless(int x, int y, int w, int h) {
  SetWindowLongW(g_h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
  SetWindowPos(g_h, HWND_TOP, x, y, w, h, SWP_FRAMECHANGED);
}

static void Step() {
  const int s = g_step++;
  if (g_scenario == L"fullscreen") {
    if (s == 0) {
      MONITORINFO mi{sizeof mi};
      GetMonitorInfoW(MonitorFromWindow(g_h, MONITOR_DEFAULTTOPRIMARY), &mi);
      const RECT& m = mi.rcMonitor;
      Borderless(m.left, m.top, m.right - m.left, m.bottom - m.top);
      Log("went fullscreen");
    } else if (s == 1) {
      Framed(1280, 720, true);
      Log("back to a window");
    } else {
      PostQuitMessage(0);
    }
  } else if (g_scenario == L"splash") {
    if (s == 0) {
      Framed(1280, 720, true);
      Log("main window");
    } else {
      PostQuitMessage(0);
    }
  } else if (g_scenario == L"grow") {
    if (s == 0) {
      Framed(960, 540, true);
      Log("own size 960x540");
    } else if (s == 1) {
      Framed(1600, 900, true);
      Log("own size 1600x900");
    } else {
      PostQuitMessage(0);
    }
  } else if (g_scenario == L"fixed") {
    if (s == 0) {
      Framed(1024, 768, false);
      Log("own size 1024x768");
    } else {
      PostQuitMessage(0);
    }
  } else {
    PostQuitMessage(0);
  }
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_TIMER:
      Step();
      if (g_step >= 1) Log("2 s later");
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT c;
      GetClientRect(h, &c);
      // A frame at the client's edges and a cross: any cut-off or stretch shows.
      HBRUSH b = CreateSolidBrush(RGB(30, 120, 220));
      FillRect(dc, &c, b);
      DeleteObject(b);
      FrameRect(dc, &c, (HBRUSH)GetStockObject(WHITE_BRUSH));
      MoveToEx(dc, 0, 0, nullptr);
      LineTo(dc, c.right, c.bottom);
      MoveToEx(dc, c.right, 0, nullptr);
      LineTo(dc, 0, c.bottom);
      wchar_t t[64];
      swprintf(t, 64, L"%ldx%ld", c.right, c.bottom);
      TextOutW(dc, 10, 10, t, (int)wcslen(t));
      EndPaint(h, &ps);
      return 0;
    }
    case WM_SIZE:
      InvalidateRect(h, nullptr, TRUE);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argc < 3 || !(g_log = _wfopen(argv[1], L"w"))) return 1;
  g_scenario = argv[2];
  WNDCLASSW wc{0, WndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"ResizeTest"};
  RegisterClassW(&wc);
  DWORD st = WS_OVERLAPPEDWINDOW;
  int w = 1280, h = 720;
  if (g_scenario == L"splash") st = WS_POPUP, w = 640, h = 360;
  if (g_scenario == L"fixed") st &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX), w = 800, h = 600;
  RECT r{0, 0, w, h};
  if (st != WS_POPUP) AdjustWindowRect(&r, st, FALSE);
  g_h = CreateWindowExW(0, L"ResizeTest", L"Resize test", st, 100, 100, r.right - r.left, r.bottom - r.top, nullptr,
                        nullptr, inst, nullptr);
  ShowWindow(g_h, SW_SHOW);
  Log("start");
  SetTimer(g_h, 1, 2000, nullptr);
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  Log("end");
  return 0;
}
