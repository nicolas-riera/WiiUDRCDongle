// Touch test window for the Second espace (with space_proto): a list that
// scrolls (a standard vertical scroll bar) on the left, a plain area that
// takes double clicks on the right; what they get is written to the file
// named on the command line (mouse messages with their extra info, the
// list's position and double clicks, WM_TOUCH, context menus).
// usage: touchtest LOGFILE [--touch]   (--touch: the window registers for WM_TOUCH)
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <string>

static FILE* g_log;
static HWND g_list;
static WNDPROC g_listProc;

static void Log(const char* fmt, ...) {
  va_list a;
  va_start(a, fmt);
  vfprintf(g_log, fmt, a);
  va_end(a);
  fputc('\n', g_log);
  fflush(g_log);
}

static const char* MouseName(UINT m) {
  switch (m) {
    case WM_LBUTTONDOWN: return "LBUTTONDOWN";
    case WM_LBUTTONUP: return "LBUTTONUP";
    case WM_LBUTTONDBLCLK: return "LBUTTONDBLCLK";
    case WM_RBUTTONDOWN: return "RBUTTONDOWN";
    case WM_RBUTTONUP: return "RBUTTONUP";
    default: return nullptr;
  }
}

static LRESULT CALLBACK ListProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (const char* n = MouseName(m)) Log("list %s %d,%d extra %#llx", n, (short)LOWORD(l), (short)HIWORD(l), (unsigned long long)GetMessageExtraInfo());
  if (m == WM_VSCROLL) {
    LRESULT r = CallWindowProcW(g_listProc, h, m, w, l);
    Log("list scroll %d -> top %d", (int)LOWORD(w), (int)SendMessageW(h, LB_GETTOPINDEX, 0, 0));
    return r;
  }
  return CallWindowProcW(g_listProc, h, m, w, l);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (const char* n = MouseName(m)) Log("area %s %d,%d extra %#llx", n, (short)LOWORD(l), (short)HIWORD(l), (unsigned long long)GetMessageExtraInfo());
  switch (m) {
    case WM_CREATE: {
      g_list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                               WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, 0, 0, 300, 400, h,
                               (HMENU)1, nullptr, nullptr);
      for (int i = 0; i < 200; ++i) SendMessageW(g_list, LB_ADDSTRING, 0, (LPARAM)(L"Item " + std::to_wstring(i)).c_str());
      g_listProc = (WNDPROC)SetWindowLongPtrW(g_list, GWLP_WNDPROC, (LONG_PTR)ListProc);
      return 0;
    }
    case WM_SIZE:
      MoveWindow(g_list, 0, 0, LOWORD(l) / 2, HIWORD(l), TRUE);
      return 0;
    case WM_COMMAND:
      if (LOWORD(w) == 1 && HIWORD(w) == LBN_DBLCLK) Log("list double click on item %d", (int)SendMessageW(g_list, LB_GETCURSEL, 0, 0));
      if (LOWORD(w) == 1 && HIWORD(w) == LBN_SELCHANGE) Log("list selects item %d", (int)SendMessageW(g_list, LB_GETCURSEL, 0, 0));
      return 0;
    case WM_CONTEXTMENU:
      Log("context menu %d,%d", (short)LOWORD(l), (short)HIWORD(l));
      return 0;
    case WM_TOUCH: {
      TOUCHINPUT t[4];
      UINT n = LOWORD(w);
      if (n > 4) n = 4;
      if (GetTouchInputInfo((HTOUCHINPUT)l, n, t, sizeof(TOUCHINPUT))) {
        for (UINT i = 0; i < n; ++i) Log("touch %#lx at %ld,%ld", t[i].dwFlags, t[i].x / 100, t[i].y / 100);
        CloseTouchInputHandle((HTOUCHINPUT)l);
        return 0;
      }
      Log("touch: GetTouchInputInfo failed %lu", GetLastError());
      break;
    }
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argc < 2 || !(g_log = _wfopen(argv[1], L"w"))) return 1;
  WNDCLASSW wc{CS_DBLCLKS, WndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), (HBRUSH)(COLOR_WINDOW + 1),
               nullptr, L"TouchTest"};
  RegisterClassW(&wc);
  HWND h = CreateWindowExW(0, L"TouchTest", L"Touch test", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 854, 480,
                           nullptr, nullptr, inst, nullptr);
  if (argc > 2 && !wcscmp(argv[2], L"--touch")) RegisterTouchWindow(h, 0);
  ShowWindow(h, SW_SHOW);
  Log("ready");
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}
