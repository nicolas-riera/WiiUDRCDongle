// Second espace feasibility probe: launches a program hidden with space_hook.dll,
// captures its main window (Windows.Graphics.Capture) and closes it.
// usage: space_proto [--secs N] [--click X Y] <exe> [args...]
#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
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

#include "space/space_shared.h"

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

static space::Shared* g_sh;
static HANDLE g_in;
static LONG g_logSeen;

static void PumpLog() {
  if (g_sh && g_sh->logSeq != g_logSeen) {
    g_logSeen = g_sh->logSeq;
    printf("  [hook] %s\n", g_sh->log);
  }
}

static void Send(const space::InputEvent& e) {
  g_sh->in[g_sh->inHead % space::kInputRing] = e;
  InterlockedIncrement(&g_sh->inHead);
  SetEvent(g_in);
}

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

int wmain(int argc, wchar_t** argv) {
  init_apartment(apartment_type::multi_threaded);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  int secs = 3, i = 1;
  std::vector<POINT> clicks;
  for (; i < argc; ++i) {
    if (!wcscmp(argv[i], L"--secs") && i + 1 < argc) secs = _wtoi(argv[++i]);
    else if (!wcscmp(argv[i], L"--click") && i + 2 < argc) {
      int x = _wtoi(argv[++i]);
      clicks.push_back({x, _wtoi(argv[++i])});
    }
    else break;
  }
  if (i >= argc) {
    printf("usage: space_proto [--secs N] [--click X Y] <exe> [args...]\n");
    return 1;
  }
  std::wstring cmd = L"\"" + std::wstring(argv[i]) + L"\"";
  for (int j = i + 1; j < argc; ++j) cmd += L" " + std::wstring(argv[j]);

  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring dll = self;
  dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"space_hook.dll";

  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  std::wstring dir = argv[i];
  dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
  SetCurrentDirectoryW(dll.substr(0, dll.find_last_of(L'\\') + 1).c_str());  // (space_last.bmp goes next to us)
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                      dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {

    printf("CreateProcess failed %lu\n", GetLastError());
    return 1;
  }
  wchar_t name[64];
  swprintf(name, 64, L"%ls%lu", space::kSharedName, pi.dwProcessId);
  HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(space::Shared), name);
  g_sh = (space::Shared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(space::Shared));
  swprintf(name, 64, L"%ls%lu", space::kInputEventName, pi.dwProcessId);
  g_in = CreateEventW(nullptr, FALSE, FALSE, name);
  HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{sizeof mi};
  GetMonitorInfoW(mon, &mi);
  UINT dpi = GetDpiForSystem();
  g_sh->version = space::kSharedVersion;
  g_sh->clientW = MulDiv(854, dpi, 96);
  g_sh->clientH = MulDiv(480, dpi, 96);
  g_sh->parkX = mi.rcMonitor.left + 40;
  g_sh->parkY = mi.rcMonitor.top + 40;
  HWND fgBefore = GetForegroundWindow();
  g_sh->pcForeground = (uint64_t)(uintptr_t)fgBefore;
  printf("pid %lu, pad client %dx%d at %d,%d (dpi %u)\n", pi.dwProcessId, g_sh->clientW, g_sh->clientH, g_sh->parkX,
         g_sh->parkY, dpi);

  size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
  void* remote = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  WriteProcessMemory(pi.hProcess, remote, dll.c_str(), bytes, nullptr);
  auto loadLib = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32"), "LoadLibraryW");
  HANDLE th = CreateRemoteThread(pi.hProcess, nullptr, 0, loadLib, remote, 0, nullptr);
  if (!th) {
    printf("CreateRemoteThread failed %lu\n", GetLastError());
    TerminateProcess(pi.hProcess, 1);
    return 1;
  }
  WaitForSingleObject(th, 10000);
  DWORD mod = 0;
  GetExitCodeThread(th, &mod);
  printf("hook loaded: %s\n", mod ? "yes" : "NO");
  for (int k = 0; k < 100 && !g_sh->hookReady; ++k) Sleep(20);
  printf("hook ready: %s\n", g_sh->hookReady ? "yes" : "NO");
  PumpLog();
  if (_wgetenv(L"SPACE_LOCKFG")) printf("LockSetForegroundWindow: %d\n", LockSetForegroundWindow(LSFW_LOCK));
  ResumeThread(pi.hThread);

  HWND main = nullptr;
  for (int k = 0; k < 200 && !main; ++k) {
    Sleep(100);
    PumpLog();
    main = (HWND)(uintptr_t)g_sh->mainHwnd;
    if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
  }
  if (!main) {
    printf("no main window (process %s)\n", WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0 ? "exited" : "running");
    TerminateProcess(pi.hProcess, 1);
    return 1;
  }
  Sleep(1500);  // let it lay out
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
         fgPid == pi.dwProcessId ? "STOLEN" : fg == fgBefore ? "untouched" : "changed, not by the program");
  POINT probe{g_sh->parkX + 200, g_sh->parkY + 200};
  HWND hit = WindowFromPoint(probe);
  DWORD hitPid = 0;
  GetWindowThreadProcessId(hit, &hitPid);
  printf("PC mouse at %ld,%ld would hit %s\n", probe.x, probe.y,
         hitPid == pi.dwProcessId ? "THE HIDDEN PROGRAM" : "the PC's own windows");
  for (POINT c : clicks) {
    space::InputEvent e{space::InputType::MouseDown, c.x, c.y};
    Send(e);
    e.type = space::InputType::MouseUp;
    Send(e);
    printf("clicked %ld,%ld\n", c.x, c.y);
    Sleep(500);
  }
  printf("PC foreground after clicks: %s\n", GetForegroundWindow() == fgBefore ? "untouched" : "CHANGED");

  Capture(main, secs);
  space::InputEvent c{space::InputType::Close};
  Send(c);
  DWORD w = WaitForSingleObject(pi.hProcess, 10000);
  PumpLog();
  printf("close: %s\n", w == WAIT_OBJECT_0 ? "process exited" : "still running (killed)");
  if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
  return 0;
}
