// Second espace probe: launches a program for the pad with space_hook.dll (or
// attaches to a running one and claims a window of it), captures its pad
// window (Windows.Graphics.Capture), sends it some input and closes it.
// usage: space_proto [--secs N] [--click X Y] [--key VK] <exe> [args...]
//        space_proto --attach PID [--claim TITLE] [--run URL] [--keep] (a running program: claim mode)
#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "space/space_inject.h"

using namespace winrt;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

static void SaveBmp(const char* path, const uint8_t* bgra, int w, int h, int pitch) {
  FILE* f = fopen(path, "wb");
  if (!f) return;
  BITMAPFILEHEADER fh{};
  BITMAPINFOHEADER ih{};
  ih.biSize = sizeof ih;
  ih.biWidth = w;
  ih.biHeight = -h;
  ih.biPlanes = 1;
  ih.biBitCount = 32;
  fh.bfType = 0x4d42;
  fh.bfOffBits = sizeof fh + sizeof ih;
  fh.bfSize = fh.bfOffBits + w * h * 4;
  fwrite(&fh, sizeof fh, 1, f);
  fwrite(&ih, sizeof ih, 1, f);
  for (int y = 0; y < h; ++y) fwrite(bgra + y * pitch, 4, w, f);
  fclose(f);
}

static space::SharedView g_view;
static space::Shared* g_sh;
static LONG g_logSeen;

static void PumpLog() {
  if (g_sh && g_sh->logSeq != g_logSeen) {
    g_logSeen = g_sh->logSeq;
    printf("  [hook] %s\n", g_sh->log);
  }
}

static void Send(const space::InputEvent& e) { g_view.Send(e); }

static void Capture(HWND target, int secs) {
  com_ptr<ID3D11Device> dev;
  com_ptr<ID3D11DeviceContext> ctx;
  D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                    D3D11_SDK_VERSION, dev.put(), nullptr, ctx.put());
  com_ptr<::IInspectable> insp;
  check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dev.as<IDXGIDevice>().get(), insp.put()));
  auto d3d = insp.as<wd3d::IDirect3DDevice>();
  auto interop = get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
  wgc::GraphicsCaptureItem item{nullptr};
  HRESULT hr = interop->CreateForWindow(target, guid_of<wgc::GraphicsCaptureItem>(), put_abi(item));
  if (FAILED(hr)) {
    printf("capture: CreateForWindow 0x%08lx\n", hr);
    return;
  }
  auto size = item.Size();
  auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
      d3d, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
  auto session = pool.CreateCaptureSession(item);
  try { session.IsBorderRequired(false); } catch (...) {}
  try { session.IsCursorCaptureEnabled(false); } catch (...) {}
  std::atomic<int> frames{0};
  std::mutex mu;
  std::vector<uint8_t> last;
  int lw = 0, lh = 0, lp = 0;
  pool.FrameArrived([&](auto& p, auto&) {
    auto f = p.TryGetNextFrame();
    if (!f) return;
    auto access = f.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    com_ptr<ID3D11Texture2D> tex;
    access->GetInterface(guid_of<ID3D11Texture2D>(), tex.put_void());
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    com_ptr<ID3D11Texture2D> st;
    dev->CreateTexture2D(&d, nullptr, st.put());
    std::lock_guard l(mu);
    ctx->CopyResource(st.get(), tex.get());
    D3D11_MAPPED_SUBRESOURCE m;
    ctx->Map(st.get(), 0, D3D11_MAP_READ, 0, &m);
    last.assign((uint8_t*)m.pData, (uint8_t*)m.pData + m.RowPitch * d.Height);
    lw = d.Width, lh = d.Height, lp = m.RowPitch;
    ctx->Unmap(st.get(), 0);
    ++frames;
  });
  session.StartCapture();
  for (int i = 0; i < secs * 10; ++i) {
    Sleep(100);
    PumpLog();
  }
  session.Close();
  pool.Close();
  std::lock_guard l(mu);
  printf("capture: %d frames in %d s, item %dx%d\n", frames.load(), secs, size.Width, size.Height);
  if (lw) SaveBmp("space_last.bmp", last.data(), lw, lh, lp);
}

static void Fill(space::Shared& init) {
  HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{sizeof mi};
  GetMonitorInfoW(mon, &mi);
  UINT dpi = GetDpiForSystem();
  init.version = space::kSharedVersion;
  init.clientW = MulDiv(854, dpi, 96);
  init.clientH = MulDiv(480, dpi, 96);
  init.parkX = mi.rcMonitor.left + 40;
  init.parkY = mi.rcMonitor.top + 40;
  init.pcForeground = (uint64_t)(uintptr_t)GetForegroundWindow();
}

int wmain(int argc, wchar_t** argv) {
  if (argc == 4 && !wcscmp(argv[1], L"--capture")) {  // any window: frames for N seconds, last one saved
    init_apartment(apartment_type::multi_threaded);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Capture((HWND)(uintptr_t)wcstoull(argv[2], nullptr, 0), _wtoi(argv[3]));
    return 0;
  }
  if (argc == 4 && !wcscmp(argv[1], L"--hide")) {  // --hide PID 0|1: cloaking / transparency
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    space::InputEvent e{space::InputType::HideMode};
    e.vk = _wtoi(argv[3]);
    v.Send(e);
    Sleep(300);
    printf("  log: %s\n", v.sh->log);
    return 0;
  }
  if (argc == 3 && !wcscmp(argv[1], L"--release")) {  // --release PID: its pad windows given back to the PC (Detach)
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    space::InputEvent e{space::InputType::Detach};
    v.Send(e);
    Sleep(500);
    printf("  log: %s\n", v.sh->log);
    return 0;
  }
  if (argc == 5 && !wcscmp(argv[1], L"--tap")) {  // --tap PID X Y: a click in a hooked program's main window
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    space::InputEvent e{space::InputType::MouseMove, _wtoi(argv[3]), _wtoi(argv[4])};
    v.Send(e);
    Sleep(50);
    e.type = space::InputType::MouseDown;
    v.Send(e);
    Sleep(80);
    e.type = space::InputType::MouseUp;
    v.Send(e);
    return 0;
  }
  if (argc == 7 && !wcscmp(argv[1], L"--drag")) {  // --drag PID X1 Y1 X2 Y2: a finger dragged over 0.5 s
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    const int x1 = _wtoi(argv[3]), y1 = _wtoi(argv[4]), x2 = _wtoi(argv[5]), y2 = _wtoi(argv[6]);
    v.Send({space::InputType::MouseMove, x1, y1});
    v.Send({space::InputType::MouseDown, x1, y1});
    for (int k = 1; k <= 30; ++k) {
      Sleep(16);
      v.Send({space::InputType::MouseMove, x1 + (x2 - x1) * k / 30, y1 + (y2 - y1) * k / 30});
    }
    Sleep(16);
    v.Send({space::InputType::MouseUp, x2, y2});
    Sleep(300);
    return 0;
  }
  if (argc == 6 && !wcscmp(argv[1], L"--hold")) {  // --hold PID X Y MS: a finger kept still (moves resent, as the pad's)
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    const int x = _wtoi(argv[3]), y = _wtoi(argv[4]), ms = _wtoi(argv[5]);
    v.Send({space::InputType::MouseMove, x, y});
    v.Send({space::InputType::MouseDown, x, y});
    for (int t = 0; t < ms; t += 16) {
      Sleep(16);
      v.Send({space::InputType::MouseMove, x, y});
    }
    v.Send({space::InputType::MouseUp, x, y});
    Sleep(300);
    return 0;
  }
  if (argc == 5 && !wcscmp(argv[1], L"--dtap")) {  // --dtap PID X Y: a double tap
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    const int x = _wtoi(argv[3]), y = _wtoi(argv[4]);
    for (int k = 0; k < 2; ++k) {
      v.Send({space::InputType::MouseMove, x + k, y});
      v.Send({space::InputType::MouseDown, x + k, y});
      Sleep(60);
      v.Send({space::InputType::MouseUp, x + k, y});
      Sleep(90);
    }
    Sleep(300);
    return 0;
  }
  if (argc == 7 && !wcscmp(argv[1], L"--flick")) {  // --flick PID X1 Y1 X2 Y2: a quick drag (100 ms), lifted moving
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    const int x1 = _wtoi(argv[3]), y1 = _wtoi(argv[4]), x2 = _wtoi(argv[5]), y2 = _wtoi(argv[6]);
    v.Send({space::InputType::MouseMove, x1, y1});
    v.Send({space::InputType::MouseDown, x1, y1});
    for (int k = 1; k <= 6; ++k) {
      Sleep(16);
      v.Send({space::InputType::MouseMove, x1 + (x2 - x1) * k / 6, y1 + (y2 - y1) * k / 6});
    }
    v.Send({space::InputType::MouseUp, x2, y2});
    Sleep(1500);
    return 0;
  }
  if (argc == 4 && !wcscmp(argv[1], L"--type")) {  // --type PID TEXT: keys for a hooked program
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) return 1;
    for (const wchar_t* c = argv[3]; *c; ++c) {
      space::InputEvent e{space::InputType::KeyDown};
      e.vk = LOBYTE(VkKeyScanW(*c));
      e.ch = *c;
      v.Send(e);
      Sleep(30);
      e.type = space::InputType::KeyUp;
      e.ch = 0;
      v.Send(e);
      Sleep(30);
    }
    return 0;
  }
  if (argc == 3 && !wcscmp(argv[1], L"--peek")) {  // the shared state of a hooked process
    space::SharedView v;
    if (!space::OpenShared(_wtoi(argv[2]), &v)) {
      printf("no shared block\n");
      return 1;
    }
    auto* sh = v.sh;
    printf("mode %u ready %u main %p windows %u closed %ld children %ld adopt %u padConnected %u claimUntil %llu\n",
           (unsigned)sh->mode, sh->hookReady, (void*)sh->mainHwnd, sh->windowCount, sh->closed, sh->childCount,
           sh->adoptChildren, sh->padConnected, (unsigned long long)sh->claimUntil);
    for (uint32_t k = 0; k < sh->windowCount; ++k) {
      wchar_t cls[64] = {};
      GetClassNameW((HWND)(uintptr_t)sh->windows[k].hwnd, cls, 64);
      printf("  window %p %ls visible %u popup %u\n", (void*)sh->windows[k].hwnd, cls, sh->windows[k].visible,
             sh->windows[k].popup);
    }
    for (LONG k = 0; k < sh->childCount; ++k) printf("  child %u\n", sh->children[k]);
    printf("  log: %s\n", sh->log);
    return 0;
  }
  setvbuf(stdout, nullptr, _IONBF, 0);  // (read while it runs, or after a timeout)
  init_apartment(apartment_type::multi_threaded);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  int secs = 3, i = 1;
  std::vector<POINT> clicks;
  std::vector<UINT> keys;
  DWORD attachPid = 0;
  std::vector<DWORD> also;
  std::wstring claim, run;
  bool release = true, warm = false;  // (--warm: the module mapped here first, timed)
  // A program started on a desktop of its own: running as on the PC (not
  // started for the pad) yet never seen by the user, for the claim tests.
  if (argc >= 3 && !wcscmp(argv[1], L"--hidden-start")) {
    HDESK d = CreateDesktopW(L"WiiUDRCTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!d) return printf("CreateDesktop failed %lu\n", GetLastError()), 1;
    std::wstring cmd = L"\"" + std::wstring(argv[2]) + L"\"";
    for (int j = 3; j < argc; ++j) cmd += L" " + std::wstring(argv[j]);
    STARTUPINFOW si{sizeof si};
    si.lpDesktop = (LPWSTR)L"WiiUDRCTest";
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
      return printf("CreateProcess failed %lu\n", GetLastError()), 1;
    WaitForInputIdle(pi.hProcess, 10000);
    printf("pid %lu\n", pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseDesktop(d);  // (kept by the program's threads)
    return 0;
  }
  for (; i < argc; ++i) {
    if (!wcscmp(argv[i], L"--secs") && i + 1 < argc) secs = _wtoi(argv[++i]);
    else if (!wcscmp(argv[i], L"--click") && i + 2 < argc) {
      int x = _wtoi(argv[++i]);
      clicks.push_back({x, _wtoi(argv[++i])});
    } else if (!wcscmp(argv[i], L"--key") && i + 1 < argc) keys.push_back(wcstoul(argv[++i], nullptr, 0));
    else if (!wcscmp(argv[i], L"--attach") && i + 1 < argc) attachPid = _wtoi(argv[++i]);
    else if (!wcscmp(argv[i], L"--claim") && i + 1 < argc) claim = argv[++i];
    else if (!wcscmp(argv[i], L"--run") && i + 1 < argc) run = argv[++i];
    else if (!wcscmp(argv[i], L"--keep")) release = false;
    else if (!wcscmp(argv[i], L"--warm")) warm = true;
    else if (!wcscmp(argv[i], L"--also") && i + 1 < argc) also.push_back(_wtoi(argv[++i]));
    else break;
  }
  if (i >= argc && !attachPid) {
    printf("usage: space_proto [--secs N] [--click X Y] [--key VK] <exe> [args...]\n"
           "       space_proto --attach PID [--claim TITLE] [--run URL|CMD] [--keep] [--secs N]\n");
    return 1;
  }
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring dll = self;
  dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"space_hook.dll";
  SetCurrentDirectoryW(dll.substr(0, dll.find_last_of(L'\\') + 1).c_str());  // (space_last.bmp goes next to us)
  dll = space::StageDll(dll);
  printf("module %ls\n", dll.c_str());
  if (warm) printf("warmed in %lu ms\n", space::WarmModule(dll));

  static space::Shared init{};
  Fill(init);
  HWND fgBefore = (HWND)(uintptr_t)init.pcForeground;
  PROCESS_INFORMATION pi{};
  std::wstring err;
  if (attachPid) {
    pi.dwProcessId = attachPid;
    pi.hProcess = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                  PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE,
                              FALSE, attachPid);
    if (!pi.hProcess) {
      printf("OpenProcess %lu failed %lu\n", attachPid, GetLastError());
      return 1;
    }
    init.mode = space::Mode::Claim;
    init.claimUntil = GetTickCount64() + 120000;
    wcsncpy(init.claimTitle, claim.c_str(), 63);
    init.adoptChildren = 1;
  } else {
    std::wstring cmd = L"\"" + std::wstring(argv[i]) + L"\"";
    for (int j = i + 1; j < argc; ++j) cmd += L" " + std::wstring(argv[j]);
    STARTUPINFOW si{sizeof si};
    std::wstring dir = argv[i];
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                        dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
      printf("CreateProcess failed %lu\n", GetLastError());
      return 1;
    }
    init.mode = space::Mode::Full;
    init.adoptChildren = 1;
  }
  if (!space::CreateShared(pi.dwProcessId, &init, &g_view)) {
    printf("CreateShared failed %lu\n", GetLastError());
    return 1;
  }
  g_sh = g_view.sh;
  printf("pid %lu (%s), pad client %dx%d at %d,%d\n", pi.dwProcessId, attachPid ? "attached, claim mode" : "started",
         init.clientW, init.clientH, init.parkX, init.parkY);
  const ULONGLONG injectAt = GetTickCount64();
  bool ok = space::Inject(pi.hProcess, dll.c_str(), g_sh, 10000, &err);
  printf("hook attached: %s %ls (%llu ms)\n", ok ? "yes" : "NO", err.c_str(), GetTickCount64() - injectAt);
  PumpLog();
  if (!ok) {
    if (!attachPid) TerminateProcess(pi.hProcess, 1);
    return 1;
  }
  if (!attachPid) ResumeThread(pi.hThread);
  // Other running processes (steam.exe: the games it starts go to the pad).
  static std::vector<space::SharedView> alsoViews;
  for (DWORD pid : also) {
    HANDLE ph = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE,
                            FALSE, pid);
    space::Shared a = init;
    a.mode = space::Mode::Claim;
    a.claimUntil = 0;
    a.claimTitle[0] = 0;
    a.adoptChildren = 1;
    space::SharedView v;
    std::wstring e2;
    bool ok2 = ph && space::CreateShared(pid, &a, &v) && space::Inject(ph, dll.c_str(), v.sh, 10000, &e2);
    printf("also pid %lu: %s %ls\n", pid, ok2 ? "attached" : "NOT attached", e2.c_str());
    alsoViews.push_back(v);
  }
  if (!run.empty()) {
    HINSTANCE r = ShellExecuteW(nullptr, L"open", run.c_str(), nullptr, nullptr, SW_SHOWNOACTIVATE);
    printf("run %ls: %lld\n", run.c_str(), (long long)(intptr_t)r);
  }

  HWND main = nullptr;
  for (int k = 0; k < 1200 && !main; ++k) {
    Sleep(100);
    PumpLog();
    main = (HWND)(uintptr_t)g_sh->mainHwnd;
    if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
  }
  if (!main) {
    printf("no main window (process %s)\n", WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0 ? "exited" : "running");
    if (!attachPid) TerminateProcess(pi.hProcess, 1);
    return 1;
  }
  Sleep(1500);  // let it lay out
  main = (HWND)(uintptr_t)g_sh->mainHwnd;
  RECT wr, cr;
  GetWindowRect(main, &wr);
  GetClientRect(main, &cr);
  DWORD cloaked = 0;
  DwmGetWindowAttribute(main, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
  wchar_t title[128] = {};
  GetWindowTextW(main, title, 128);
  printf("main %p \"%ls\": window %ld,%ld %ldx%ld, client %ldx%ld, cloaked 0x%lx, %u windows\n", (void*)main, title,
         wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, cr.right, cr.bottom, cloaked, g_sh->windowCount);
  for (uint32_t k = 0; k < g_sh->windowCount; ++k) {
    HWND h = (HWND)(uintptr_t)g_sh->windows[k].hwnd;
    DWORD c = 0;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &c, sizeof c);
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    printf("  window %p %ls visible %u popup %u cloaked 0x%lx\n", (void*)h, cls, g_sh->windows[k].visible,
           g_sh->windows[k].popup, c);
  }
  LONG realEx = GetWindowLongW(main, GWL_EXSTYLE);
  printf("taskbar: %s (real ex style 0x%lx, owner %p)\n",
         (realEx & WS_EX_TOOLWINDOW) && !(realEx & WS_EX_APPWINDOW) ? "left out (tool window)" : "LISTED", realEx,
         (void*)GetWindow(main, GW_OWNER));
  HWND fg = GetForegroundWindow();
  DWORD fgPid = 0;
  GetWindowThreadProcessId(fg, &fgPid);
  printf("PC foreground %p (%s)\n", (void*)fg,
         fg == main ? "STOLEN" : fg == fgBefore ? "untouched" : "changed");
  POINT probe{g_sh->parkX + 200, g_sh->parkY + 200};
  HWND hit = WindowFromPoint(probe);
  printf("PC mouse at %ld,%ld would hit %s\n", probe.x, probe.y,
         GetAncestor(hit, GA_ROOT) == main ? "THE HIDDEN WINDOW" : "the PC's own windows");
  for (POINT c : clicks) {
    space::InputEvent e{space::InputType::MouseDown, c.x, c.y};
    Send(e);
    e.type = space::InputType::MouseUp;
    Send(e);
    printf("clicked %ld,%ld\n", c.x, c.y);
    Sleep(500);
  }
  for (UINT vk : keys) {
    space::InputEvent e{space::InputType::KeyDown};
    e.vk = vk;
    Send(e);
    Sleep(60);
    e.type = space::InputType::KeyUp;
    Send(e);
    printf("key 0x%x\n", vk);
    Sleep(700);
  }
  printf("PC foreground after input: %s\n", GetForegroundWindow() == fgBefore ? "untouched" : "CHANGED");
  Capture(main, secs);
  for (LONG k = 0; k < g_sh->childCount; ++k) printf("child process %u adopted\n", g_sh->children[k]);
  for (auto& v : alsoViews)
    if (v.sh) {
      for (LONG k = 0; k < v.sh->childCount; ++k) printf("child process %u adopted (by another)\n", v.sh->children[k]);
      printf("  [other hook] %s\n", v.sh->log);
    }
  printf("PC foreground at the end: %s\n", GetForegroundWindow() == fgBefore ? "untouched" : "CHANGED");
  if (attachPid) {
    if (release) {
      space::InputEvent c{space::InputType::Release};
      Send(c);
      for (int k = 0; k < 50 && !g_sh->closed; ++k) Sleep(100);
      printf("release: %s\n", g_sh->closed ? "pad windows closed" : "still open");
    }
    PumpLog();
    return 0;
  }
  space::InputEvent c{space::InputType::Close};
  Send(c);
  DWORD w = WaitForSingleObject(pi.hProcess, 10000);
  PumpLog();
  printf("close: %s\n", w == WAIT_OBJECT_0 ? "process exited" : "still running (killed)");
  if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
  return 0;
}
