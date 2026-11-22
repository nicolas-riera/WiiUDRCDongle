// WiiUDRCDongle: tray application. Starts hidden in the notification area
// (--tray, used at Windows startup) or with the settings window.
#include "app/controller.h"
#include "app/settings_window.h"
#include "app/tray.h"
#include "pad/shell.h"
#include "win/switch_pro.h"
#include "ui/wiisound.h"
#include <mutex>
#include "video/h264_encoder.h"
#include "ui/assets.h"
#include "ui/gfx.h"
#include "usb/driver_setup.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <memory>
#include <string>

namespace {
constexpr wchar_t kAppClass[] = L"WiiUDRCDongle.App";
constexpr UINT kMsgTray = WM_APP + 100;
constexpr UINT kMsgShow = WM_APP + 101;  // from a second instance
UINT g_taskbarCreated = 0;

struct App {
  std::unique_ptr<app::Controller> ctl;
  std::unique_ptr<app::Tray> tray;
  std::unique_ptr<app::SettingsWindow> settings;
  void Update() {
    tray->Update(ctl->status(), ctl->settings().enabled);
    settings->Refresh();
  }
} g_app;

LRESULT CALLBACK AppProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == kMsgTray) {
    switch (LOWORD(l)) {
      case WM_LBUTTONDBLCLK: g_app.settings->Show(); break;
      case WM_CONTEXTMENU:
      case WM_RBUTTONUP:
        switch (g_app.tray->ShowMenu(g_app.ctl->settings().enabled)) {
          case app::Tray::kCmdSettings: g_app.settings->Show(); break;
          case app::Tray::kCmdToggle: g_app.ctl->SetEnabled(!g_app.ctl->settings().enabled); break;
          case app::Tray::kCmdQuit: DestroyWindow(h); break;
          default: break;
        }
        break;
    }
    return 0;
  }
  if (m == kMsgShow) {
    g_app.settings->Show();
    return 0;
  }
  if (m == g_taskbarCreated && g_taskbarCreated) {
    g_app.tray->Recreate();
    g_app.Update();
    return 0;
  }
  if (m == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

// Elevated helper modes (relaunched through UAC by the settings window).
int RunSetup(bool install) {
  std::error_code ec;
  std::filesystem::create_directories(app::Settings::Dir(), ec);
  FILE* f = _wfopen((app::Settings::Dir() / L"driver-setup.log").c_str(), L"wb");
  auto log = [f](const std::string& s) {
    if (f) fprintf(f, "%s\n", s.c_str());
  };
  bool ok = install ? usb::InstallDongleDriver(log) : usb::UninstallDongleDriver(log);
  if (f) fclose(f);
  return ok ? 0 : 1;
}
// Debug: renders the GamePad screens and the settings window to PNG files.
int Screenshots(const std::wstring& dir) {
  pad::Shell::Host h;
  h.pushFrame = [](std::vector<uint8_t>&&) {};
  h.setBacklight = [](int) {};
  h.saveBrightness = [](int) {};
  h.saveSounds = [](bool) {};
  h.sound = [](pad::Sfx) {};
  h.wakeIn = [](int) {};
  h.modeChanged = [](pad::Mode) {};
  pad::Shell shell(std::move(h));
  pad::Status ps;
  ps.userName = L"Utilisateur";
  ps.pcName = L"MON-PC";
  ps.signalBars = 3;
  ps.batteryPct = 80;
  ps.rssi = -52;
  ps.charging = true;
  shell.SetStatus(ps);
  shell.SetComboText(L"L + \u2193 + \u2212");
  shell.Start(true, pad::Mode::Menu);
  shell.SaveSnapshot(dir + L"/pad-menu.png");
  shell.DebugFocus(4);
  shell.SaveSnapshot(dir + L"/pad-menu-settings-focus.png");
  shell.DebugSetMode(pad::Mode::Settings);
  shell.SaveSnapshot(dir + L"/pad-settings.png");
  shell.DebugSetMode(pad::Mode::Controller);
  shell.SaveSnapshot(dir + L"/pad-controller.png");
  shell.DebugSetMode(pad::Mode::Menu);
  shell.ShowCapture(true);
  shell.SetCaptureHeld(0x20 | 0x100);
  shell.SaveSnapshot(dir + L"/pad-capture.png");
  shell.ShowCapture(false);

  // Encoder benchmark on real UI frames (focus moving around the menu).
  {
    std::vector<std::vector<uint8_t>> frames;
    pad::Shell::Host bh;
    bh.pushFrame = [&](std::vector<uint8_t>&& f) { frames.push_back(std::move(f)); };
    bh.setBacklight = [](int) {};
    bh.saveBrightness = [](int) {};
    bh.saveSounds = [](bool) {};
    bh.sound = [](pad::Sfx) {};
    bh.wakeIn = [](int) {};
    bh.modeChanged = [](pad::Mode) {};
    pad::Shell s2(std::move(bh));
    s2.SetStatus(ps);
    s2.Start(true, pad::Mode::Menu);
    for (int i = 0; i < 10; ++i) s2.DebugFocus(i % 5);
    s2.DebugSetMode(pad::Mode::Settings);
    s2.DebugSetMode(pad::Mode::Menu);
    FILE* f = _wfopen((dir + L"/bench.txt").c_str(), L"wb");
    for (const char* preset : {"slow", "medium", "faster", "veryfast", "superfast"}) {
      video::H264Encoder enc(preset);
      video::Chunks c;
      LARGE_INTEGER fq, t0, t1;
      QueryPerformanceFrequency(&fq);
      int64_t worst = 0, total = 0;
      size_t bytes = 0;
      for (size_t i = 0; i < frames.size(); ++i) {
        QueryPerformanceCounter(&t0);
        enc.Encode(frames[i].data(), i == 0, c);
        QueryPerformanceCounter(&t1);
        int64_t us = (t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart;
        if (i) worst = std::max(worst, us), total += us;
        for (auto& ch : c) bytes += ch.size();
      }
      if (f) fprintf(f, "%-10s frames %zu  P avg %lld us  P worst %lld us  bytes %zu\n", preset, frames.size(),
                     (long long)(total / (frames.size() - 1)), (long long)worst, bytes);
    }
    if (f) fclose(f);
  }

  // Settings window (no dongle started).
  app::Controller ctl;
  app::SettingsWindow win(ctl, ui::FindWiiAssets());
  win.Show();
  HWND w = FindWindowW(L"WiiUDRCDongle.Settings", nullptr);
  UpdateWindow(w);
  RECT rc;
  GetClientRect(w, &rc);
  HDC sdc = GetDC(w);
  HDC mdc = CreateCompatibleDC(sdc);
  HBITMAP bmp = CreateCompatibleBitmap(sdc, rc.right, rc.bottom);
  SelectObject(mdc, bmp);
  PrintWindow(w, mdc, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
  ui::ComPtr<IWICBitmap> wb;
  ui::Wic()->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, wb.GetAddressOf());
  ui::ComPtr<IWICStream> stream;
  ui::ComPtr<IWICBitmapEncoder> enc;
  ui::ComPtr<IWICBitmapFrameEncode> frame;
  ui::Wic()->CreateStream(stream.GetAddressOf());
  stream->InitializeFromFilename((dir + L"/pc-settings.png").c_str(), GENERIC_WRITE);
  ui::Wic()->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf());
  enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
  enc->CreateNewFrame(frame.GetAddressOf(), nullptr);
  frame->Initialize(nullptr);
  frame->WriteSource(wb.Get(), nullptr);
  frame->Commit();
  enc->Commit();
  DeleteDC(mdc);
  ReleaseDC(w, sdc);
  DeleteObject(bmp);
  return 0;
}
}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
  std::wstring args = cmdLine ? cmdLine : L"";
  if (args.find(L"--install-driver") != std::wstring::npos) return RunSetup(true);
  if (args.find(L"--uninstall-driver") != std::wstring::npos) return RunSetup(false);
  bool trayOnly = args.find(L"--tray") != std::wstring::npos;
  if (auto p = args.find(L"--sound-test "); p != std::wstring::npos) {
    // Debug: renders a few Wii U menu sounds to WAV files in the given folder.
    std::wstring dir = args.substr(p + 13);
    snd::Archive a;
    if (!a.Load(ui::FindWiiAssets().menuSounds)) return 2;
    for (const char* name : {"SE_CMN_SELECT_TOUCH", "SE_CMN_DECIDE", "SE_CMN_CANCEL", "SE_CMN_UNSELECT",
                             "SE_CMN_SELECT_CURSOR", "SE_MEN_DECIDE_APP", "SE_CMN_ERROR", "SE_MEN_RADIO_BTN"}) {
      std::vector<int16_t> pcm;
      std::mutex m;
      {
        snd::Player pl(a, [&](const int16_t* s, size_t n) { std::lock_guard l(m); pcm.insert(pcm.end(), s, s + 2 * n); },
                       nullptr);
        pl.Play(name);
        Sleep(1500);
      }
      std::wstring path = dir + L"/" + std::wstring(name, name + strlen(name)) + L".wav";
      FILE* f = _wfopen(path.c_str(), L"wb");
      if (!f) continue;
      uint32_t bytes = (uint32_t)(pcm.size() * 2), rate = 48000, br = rate * 4, sz = 36 + bytes, fmt = 16;
      uint16_t pcmfmt = 1, ch = 2, align = 4, bits = 16;
      fwrite("RIFF", 1, 4, f); fwrite(&sz, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmt, 4, 1, f);
      fwrite(&pcmfmt, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&br, 4, 1, f);
      fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&bytes, 4, 1, f);
      fwrite(pcm.data(), 2, pcm.size(), f);
      fclose(f);
    }
    return 0;
  }
  if (args.find(L"--test-vpad") != std::wstring::npos) {
    // Debug: plug the emulated Pro Controller for 30 s, log to vpad-test.log.
    std::error_code ec;
    std::filesystem::create_directories(app::Settings::Dir(), ec);
    FILE* f = _wfopen((app::Settings::Dir() / L"vpad-test.log").c_str(), L"wb");
    win::SwitchPro pro;
    std::wstring err;
    bool ok = pro.Plug(&err);
    if (f) fwprintf(f, L"plug=%d err=%s\n", (int)ok, err.c_str());
    for (int i = 0; i < 30 && ok; ++i) {
      drc::InputState s{};
      if (i % 4 < 2) s.buttons = drc::BTN_A;
      s.lx = (i % 8) / 8.f;
      pro.Update(s, 0);
      Sleep(1000);
      if (f) fwprintf(f, L"t=%d plugged=%d\n", i, (int)pro.plugged());
      if (f) fflush(f);
    }
    pro.Unplug();
    if (f) fclose(f);
    return ok ? 0 : 1;
  }
  if (auto p = args.find(L"--screenshots "); p != std::wstring::npos) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ui::LoadUiFont(ui::FindWiiAssets().fontStd);
    return Screenshots(args.substr(p + 14));
  }

  HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\WiiUDRCDongle.App");
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    if (HWND other = FindWindowW(kAppClass, nullptr); other && !trayOnly) PostMessageW(other, kMsgShow, 0, 0);
    return 0;
  }

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  g_app.ctl = std::make_unique<app::Controller>();
  auto& st = g_app.ctl->settings();
  if (GetFileAttributesW((app::Settings::Dir() / L"settings.ini").c_str()) == INVALID_FILE_ATTRIBUTES) st.Save();
  if (st.autostart != app::AutostartEnabled()) app::SetAutostart(st.autostart);

  ui::WiiAssets assets = ui::FindWiiAssets(st.cemuDir);
  ui::LoadUiFont(assets.fontStd);

  WNDCLASSW wc{};
  wc.lpfnWndProc = AppProc;
  wc.hInstance = inst;
  wc.lpszClassName = kAppClass;
  RegisterClassW(&wc);
  HWND hwnd = CreateWindowExW(0, kAppClass, L"WiiUDRCDongle", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
  g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

  g_app.tray = std::make_unique<app::Tray>(hwnd, kMsgTray);
  g_app.settings = std::make_unique<app::SettingsWindow>(*g_app.ctl, assets);
  g_app.ctl->onStatusChanged = [] { g_app.Update(); };
  g_app.ctl->onComboCaptured = [](uint32_t) { g_app.settings->Refresh(); };
  g_app.ctl->Start(assets);
  g_app.Update();
  if (!trayOnly) g_app.settings->Show();

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  g_app.ctl->onStatusChanged = nullptr;
  g_app.settings.reset();
  g_app.tray.reset();
  g_app.ctl->Shutdown();
  g_app.ctl.reset();
  CoUninitialize();
  ReleaseMutex(mutex);
  return 0;
}
