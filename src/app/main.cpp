// WiiUDRCDongle: tray application. Starts hidden in the notification area
// (--tray, used at Windows startup) or with the settings window.
#include "win/virtual_camera.h"
#include "win/virtual_display.h"
#include "app/controller.h"
#include "app/emulator_window.h"
#include "app/settings_window.h"
#include "app/tray.h"
#include "drc/input.h"
#include "pad/shell.h"
#include "win/screen_capture.h"
#include "win/switch_pro.h"
#include "win/x360_pad.h"

#include <setupapi.h>
#include <xinput.h>
#pragma comment(lib, "xinput.lib")
#include "video/convert.h"
#include "ui/wiisound.h"
#include <algorithm>
#include <mutex>
#include "video/h264_encoder.h"
#include "ui/assets.h"
#include "ui/gfx.h"
#include "usb/driver_setup.h"

#include <windows.h>
#include <objbase.h>
#include <wtsapi32.h>

#include <algorithm>
#include <ctime>
#include <memory>
#include <string>

namespace {
constexpr wchar_t kAppClass[] = L"WiiUDRCDongle.App";
constexpr UINT kMsgTray = WM_APP + 100;
constexpr UINT kMsgShow = WM_APP + 101;  // from a second instance
constexpr UINT kMsgWake = WM_APP + 102;  // from a second instance (--wake)
constexpr UINT kMsgPadOff = WM_APP + 103;  // from a second instance (--pad-off)
constexpr UINT kMsgSetupVdd = WM_APP + 105;  // from a second instance (--setup-second-screen): as the settings' button
constexpr UINT kMsgEmulator = WM_APP + 104;  // from a second instance (--emulator)
UINT g_taskbarCreated = 0;

struct App {
  std::unique_ptr<app::Controller> ctl;
  std::unique_ptr<app::Tray> tray;
  std::unique_ptr<app::SettingsWindow> settings;
  std::unique_ptr<app::EmulatorWindow> emulator;
  void ShowEmulator() {
    if (!emulator) emulator = std::make_unique<app::EmulatorWindow>(*ctl);
    emulator->Show();
  }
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
        switch (g_app.tray->ShowMenu(g_app.ctl->settings().enabled, g_app.ctl->PadConnected(),
                                         g_app.ctl->CanWakePad())) {
          case app::Tray::kCmdWake: g_app.ctl->WakePad(); break;
          case app::Tray::kCmdPadOff: g_app.ctl->TurnPadOff(); break;
          case app::Tray::kCmdEmulator: g_app.ShowEmulator(); break;
          case app::Tray::kCmdSettings: g_app.settings->Show(); break;
          case app::Tray::kCmdToggle: g_app.ctl->SetEnabled(!g_app.ctl->settings().enabled); break;
          case app::Tray::kCmdQuit:
            g_app.ctl->PadOffForPc(false);  // the pad fades out and turns off with the app
            DestroyWindow(h);
            break;
          default: break;
        }
        break;
    }
    return 0;
  }
  if (m == kMsgEmulator) {
    g_app.ShowEmulator();
    return 0;
  }
  if (m == kMsgPadOff) {
    g_app.ctl->TurnPadOff();
    return 0;
  }
  if (m == kMsgSetupVdd) {
    g_app.ctl->InstallVdd(true);
    return 0;
  }
  if (m == kMsgWake) {
    g_app.ctl->WakePad();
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
  // Windows shutting down / restarting: the pad fades out and turns off, and
  // comes back on if the app starts again within minutes (a restart).
  if (m == WM_QUERYENDSESSION) return TRUE;
  if (m == WM_ENDSESSION) {
    if (w && !(l & ENDSESSION_LOGOFF)) g_app.ctl->PadOffForPc(true);
    return 0;
  }
  // Session locked / unlocked (Win+L, lock screen, screen saver lock).
  if (m == WM_WTSSESSION_CHANGE) {
    if (w == WTS_SESSION_LOCK) g_app.ctl->SetPcLocked(true);
    else if (w == WTS_SESSION_UNLOCK) g_app.ctl->SetPcLocked(false);
    return 0;
  }
  if (m == WM_POWERBROADCAST) {
    if (w == PBT_APMSUSPEND) g_app.ctl->OnSystemSuspend();
    else if (w == PBT_APMRESUMEAUTOMATIC) g_app.ctl->OnSystemResume();
    return TRUE;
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
// Debug: simulates the video streamer offline on real UI frames (focus moving
// every 15 frames, like --anim) and writes what the GamePad would receive as a
// standard Annex B stream (pad-style SPS/PPS/slice headers, frame_num reset on
// IDR and incremented on every frame, re-sent ones included), plus the source
// pictures, so a reference decoder can show encoder/decoder drift.
int StreamSim(const std::wstring& dir, bool resend, bool pir) {
  std::vector<uint8_t> latest;
  bool changed = false;
  pad::Shell::Host h;
  h.pushFrame = [&](std::vector<uint8_t>&& f) {
    latest = std::move(f);
    changed = true;
  };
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
  shell.SetStatus(ps);
  shell.Start(true, pad::Mode::Menu);

  FILE* out = _wfopen((dir + L"/stream.h264").c_str(), L"wb");
  FILE* src = _wfopen((dir + L"/source.yuv").c_str(), L"wb");
  if (!out || !src) return 1;
  const uint8_t start[] = {0, 0, 0, 1};
  const uint8_t sps[] = {0x67, 0x64, 0x00, 0x20, 0xac, 0x2b, 0x40, 0x6c, 0x1e, 0xf3, 0x68};
  const uint8_t pps[] = {0x68, 0xee, 0x06, 0x0c, 0xe8};
  uint32_t frameNum = 0;
  auto Write = [&](const video::Chunks& c, bool idr) {
    if (idr) {
      fwrite(start, 4, 1, out);
      fwrite(sps, sizeof(sps), 1, out);
      fwrite(start, 4, 1, out);
      fwrite(pps, sizeof(pps), 1, out);
    }
    uint8_t hdr[4];
    if (idr) {
      frameNum = 0;
      const uint8_t hh[] = {0x25, 0xb8, 0x04, 0xff};
      memcpy(hdr, hh, 4);
    } else {
      frameNum = (frameNum + 1) & 0xFF;
      const uint8_t hh[] = {0x21, (uint8_t)(0xe0 | (frameNum >> 3)), (uint8_t)(0x03 | (frameNum << 5)), 0xff};
      memcpy(hdr, hh, 4);
    }
    fwrite(start, 4, 1, out);
    fwrite(hdr, 4, 1, out);
    // Concatenated chunks with emulation prevention (as the pad does).
    std::vector<uint8_t> data;
    for (auto& ch : c) data.insert(data.end(), ch.begin(), ch.end());
    std::vector<uint8_t> esc;
    int zeros = 0;
    for (uint8_t b : data) {
      if (zeros >= 2 && b <= 3) {
        esc.push_back(3);
        zeros = 0;
      }
      esc.push_back(b);
      zeros = b == 0 ? zeros + 1 : 0;
    }
    fwrite(esc.data(), esc.size(), 1, out);
  };

  video::H264Encoder enc;
  std::vector<uint8_t> current, lastP;
  bool staticPic = false;
  int focus = 0, statics = 0, encodes = 0;
  int64_t maxUs = 0, totalUs = 0;
  size_t idrBytes = 0, maxBytes = 0, maxChunk = 0;
  FILE* f0 = _wfopen((dir + L"/chunks.txt").c_str(), L"wb");
  for (int tick = 0; tick < 600; ++tick) {
    if (tick % 15 == 0 && tick < 450) shell.DebugFocus(focus++ % 5);  // then still
    if (tick % 60 == 30 && tick < 450) shell.DebugSetMode((tick / 60) % 2 ? pad::Mode::Menu : pad::Mode::Settings);
    bool idr = tick == 0;
    if (changed) {
      current = latest;
      changed = false;
      staticPic = false;
      if (pir) enc.IntraRefresh();
    }
    // Diagnostics: DRC_SIM_DROP=t1,t2,... encodes those ticks but leaves them
    // out of the stream (a frame the pad would skip), to check recovery.
    static const std::vector<int> drops = [] {
      std::vector<int> d;
      char v[256] = {};
      if (GetEnvironmentVariableA("DRC_SIM_DROP", v, sizeof(v)))
        for (char* t = strtok(v, ","); t; t = strtok(nullptr, ",")) d.push_back(atoi(t));
      return d;
    }();
    const bool dropThis = std::find(drops.begin(), drops.end(), tick) != drops.end();
    if (!dropThis) fwrite(current.data(), current.size(), 1, src);
    video::Chunks c;
    if (staticPic && resend) {
      size_t o = 0;
      std::array<std::vector<uint8_t>, 1> keep{lastP};
      c[0] = {lastP.data(), lastP.size()};
      for (int i = 1; i < 5; ++i) c[i] = {};
      Write(c, false);
      ++statics;
      continue;
    }
    LARGE_INTEGER fq, t0, t1;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&t0);
    if (!enc.Encode(current.data(), idr, c)) return 2;
    QueryPerformanceCounter(&t1);
    int64_t us = (t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart;
    if (!idr) maxUs = std::max(maxUs, us), totalUs += us;
    size_t bytes = 0;
    for (auto& ch : c) bytes += ch.size();
    if (idr) idrBytes = bytes;
    maxBytes = std::max(maxBytes, bytes);
    for (auto& ch : c) maxChunk = std::max(maxChunk, ch.size());
    if ((bytes > 8000 || idr) && f0) {
      fprintf(f0, "tick %d %s chunks", tick, idr ? "IDR" : "P");
      for (auto& ch : c) fprintf(f0, " %zu", ch.size());
      fprintf(f0, "\n");
    }
    ++encodes;
    if (!dropThis) Write(c, idr);
    std::vector<uint8_t> flat;
    for (auto& ch : c) flat.insert(flat.end(), ch.begin(), ch.end());
    staticPic = !idr && flat.size() <= 32 && flat == lastP;
    lastP = std::move(flat);
  }
  fclose(out);
  fclose(src);
  if (f0) fclose(f0);
  FILE* f = _wfopen((dir + L"/sim.txt").c_str(), L"wb");
  if (f) {
    fprintf(f, "maxchunk %zu ", maxChunk);
    fprintf(f, "encodes %d statics %d  P avg %lld us max %lld us  IDR %zu bytes  max frame %zu bytes\n", encodes,
            statics, (long long)(totalUs / std::max(1, encodes - 1)), (long long)maxUs, idrBytes, maxBytes);
    fclose(f);
  }
  return 0;
}

// Saves an I420 854x480 frame as PNG.
bool SaveI420Png(const std::vector<uint8_t>& i420, const std::wstring& path) {
  std::vector<uint8_t> bgra;
  video::I420ToBgra(i420.data(), bgra);
  ui::ComPtr<IWICBitmap> bmp;
  ui::ComPtr<IWICStream> stream;
  ui::ComPtr<IWICBitmapEncoder> enc;
  ui::ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(ui::Wic()->CreateBitmapFromMemory(video::kWidth, video::kHeight, GUID_WICPixelFormat32bppBGRA,
                                               video::kWidth * 4, (UINT)bgra.size(), bgra.data(), bmp.GetAddressOf())))
    return false;
  return SUCCEEDED(ui::Wic()->CreateStream(stream.GetAddressOf())) &&
         SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
         SUCCEEDED(ui::Wic()->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
         SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
         SUCCEEDED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
         SUCCEEDED(frame->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}

int Screenshots(const std::wstring& dir) {
  // Duplication: real capture of the primary screen.
  {
    auto mons = win::ListMonitors();
    if (!mons.empty()) {
      win::ScreenCapture cap([](const std::string& s) { fprintf(stderr, "%s\n", s.c_str()); });
      std::mutex m;
      std::vector<uint8_t> got;
      int frames = 0;
      cap.Start(mons[0], [&](std::vector<uint8_t>&& f) {
        std::lock_guard l(m);
        got = std::move(f);
        ++frames;
      });
      for (int i = 0; i < 30 && !frames; ++i) Sleep(100);
      cap.Repeat();
      Sleep(200);
      cap.Stop();
      fprintf(stderr, "capture : %d images\n", frames);
      if (!got.empty()) SaveI420Png(got, dir + L"/capture.png");
    }
  }
  pad::Shell::Host h;
  h.pushFrame = [](std::vector<uint8_t>&&) {};
  h.setBacklight = [](int) {};
  h.saveBrightness = [](int) {};
  h.saveSounds = [](bool) {};
  h.sound = [](pad::Sfx) {};
  h.wakeIn = [](int) {};
  h.modeChanged = [](pad::Mode) {};
  h.listScreens = [] {
    std::vector<pad::ScreenChoice> v;
    for (auto& m : win::ListMonitors()) {
      pad::ScreenChoice c;
      c.name = m.name;
      c.width = m.rect.right - m.rect.left;
      c.height = m.rect.bottom - m.rect.top;
      win::MonitorThumbnail(m, pad::ScreenChoice::kThumbW, pad::ScreenChoice::kThumbH, c.thumb);
      v.push_back(std::move(c));
    }
    v.push_back(v.empty() ? pad::ScreenChoice{L"Écran", 1920, 1080} : v[0]);  // a second card for the layout
    return v;
  };
  h.batteryInfo = [] {
    // Fake day: discharge, charge, full, discharge again.
    pad::BatteryInfo bi;
    int64_t now = (int64_t)time(nullptr), t = now - 10 * 3600;
    for (int i = 0; t < now - 6 * 3600; t += 60, ++i) bi.points.push_back({t, 95 - i / 4, 1});
    for (; t < now - 4 * 3600; t += 60) bi.points.push_back({t, -1, 2});
    for (; t < now - 3 * 3600; t += 60) bi.points.push_back({t, 100, 3});
    t += 1800;  // pad off
    for (int i = 0; t < now; t += 60, ++i) bi.points.push_back({t, 100 - i / 3, 1});
    bi.learnedHours = 6.5;
    bi.fullMinutes = 262;
    bi.chargeMinutes = 150;
    return bi;
  };
  pad::Shell shell(std::move(h));
  pad::Status ps;
  ps.userName = L"Utilisateur";
  ps.pcName = L"MON-PC";
  ps.signalBars = 3;
  ps.batteryPct = 80;
  ps.batteryMinutes = 194;
  ps.rssi = -52;
  shell.SetStatus(ps);
  shell.SetComboText(L"L + \u2193 + \u2212");
  shell.Start(true, pad::Mode::Menu);
  shell.SaveSnapshot(dir + L"/pad-menu.png");
  shell.DebugFocus(4);
  shell.SaveSnapshot(dir + L"/pad-menu-settings-focus.png");
  shell.DebugSetMode(pad::Mode::Settings);
  shell.SaveSnapshot(dir + L"/pad-settings.png");
  for (int i = 0; i < 40; ++i) ::Sleep(16), shell.DebugFocus(111);  // (scrolls to the sleep rows)
  shell.SaveSnapshot(dir + L"/pad-settings-sleep.png");
  shell.DebugFocus(40);
  shell.OnButtons(drc::BTN_A, drc::BTN_A);
  shell.SaveSnapshot(dir + L"/pad-battery-graph.png");
  shell.OnButtons(drc::BTN_B, drc::BTN_B);
  shell.DebugFocus(41);
  shell.OnButtons(drc::BTN_A, drc::BTN_A);
  shell.SaveSnapshot(dir + L"/pad-battery-reset.png");
  shell.OnButtons(drc::BTN_B, drc::BTN_B);
  shell.DebugSetMode(pad::Mode::Settings);
  for (int i = 0; i < 40; ++i) ::Sleep(16), shell.DebugFocus(57);  // (scrolls to the virtual controller)
  shell.SaveSnapshot(dir + L"/pad-settings-vpad.png");
  for (int i = 0; i < 40; ++i) ::Sleep(16), shell.DebugFocus(34);  // (scrolls to the joysticks)
  shell.SaveSnapshot(dir + L"/pad-settings-sticks.png");
  shell.OnButtons(drc::BTN_A, drc::BTN_A);
  {
    pad::Sticks st;
    st.raw[0] = 2048, st.raw[1] = 2050, st.raw[2] = 2010, st.raw[3] = 1950;
    for (int i = 0; i <= 64; ++i) {  // a turn along the edge, ending pushed up-right
      const float a = i * 6.2832f / 64 + 0.8f;
      st.v[0] = std::cos(a), st.v[1] = std::sin(a);
      shell.OnSticks(st);
    }
    st.v[0] = 0.35f, st.v[1] = 0.42f;
    st.click[0] = true;
    shell.OnSticks(st);
    ::Sleep(300);
    shell.Tick();
    shell.SaveSnapshot(dir + L"/pad-stick-test.png");
    shell.OnButtons(drc::BTN_LEFT, drc::BTN_LEFT);
    shell.OnButtons(drc::BTN_A, drc::BTN_A);  // calibrate: the first step
    st.v[0] = st.v[1] = 0;
    st.click[0] = false;
    for (int i = 0; i < 30; ++i) ::Sleep(30), shell.OnSticks(st);
    shell.Tick();
    shell.SaveSnapshot(dir + L"/pad-stick-cal-centre.png");
    for (int i = 0; i < 30; ++i) ::Sleep(30), shell.OnSticks(st);
    shell.Tick();
    shell.SaveSnapshot(dir + L"/pad-stick-cal-up.png");
    shell.OnButtons(drc::BTN_B, drc::BTN_B);  // (cancels)
    shell.OnButtons(drc::BTN_B, drc::BTN_B);  // (closes)
  }
  ps.charging = true;
  ps.batteryPct = -1;
  ps.chargeMinutes = 72;
  shell.SetStatus(ps);
  shell.SaveSnapshot(dir + L"/pad-settings-charging.png");
  shell.DebugSetMode(pad::Mode::Menu);
  shell.ShowPowerMenu();
  shell.SaveSnapshot(dir + L"/pad-power.png");
  shell.OnButtons(drc::BTN_DOWN, drc::BTN_DOWN);
  shell.OnButtons(drc::BTN_DOWN, drc::BTN_DOWN);
  shell.OnButtons(drc::BTN_A, drc::BTN_A);
  shell.SaveSnapshot(dir + L"/pad-power-confirm.png");
  shell.OnButtons(drc::BTN_B, drc::BTN_B);
  shell.OnButtons(drc::BTN_B, drc::BTN_B);
  shell.DebugSetMode(pad::Mode::Duplicate);
  shell.SaveSnapshot(dir + L"/pad-duplicate.png");
  shell.OnButtons(drc::BTN_B, drc::BTN_B);
  shell.OnButtons(drc::BTN_B, drc::BTN_B);
  shell.DebugSetMode(pad::Mode::Controller);
  shell.SaveSnapshot(dir + L"/pad-controller.png");
  shell.DebugSetMode(pad::Mode::Menu);
  shell.ShowCapture(true);
  shell.SetCaptureHeld(0x20 | 0x100);
  shell.SaveSnapshot(dir + L"/pad-capture.png");
  shell.ShowCapture(false);
  shell.Notify(L"VLC media player est déjà ouvert sur le PC et ne sait pas ouvrir une deuxième fenêtre : ferme-le sur "
               L"le PC pour l'ouvrir sur le GamePad.");
  ::Sleep(300);
  shell.Tick();
  shell.SaveSnapshot(dir + L"/pad-toast-long.png");
  shell.SetPcLocked(true);  // AOD with the padlock (after its fade-in)
  ::Sleep(2600);
  shell.Tick();
  shell.SaveSnapshot(dir + L"/pad-aod-locked.png");
  shell.SetPcLocked(false);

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
  app::Controller ctl(true);  // (offline: the running app's log and devices untouched)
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
  if (args.find(L"--register-camera") != std::wstring::npos) {  // once, as admin (UAC prompt): the webcam's DLL
    win::VirtualCamera cam;
    return cam.Register(true) ? 0 : 1;
  }
  if (args.find(L"--install-driver") != std::wstring::npos) return RunSetup(true);
  if (args.find(L"--uninstall-driver") != std::wstring::npos) return RunSetup(false);
  if (auto p = args.find(L"--install-vdd \""); p != std::wstring::npos) {  // as admin: the virtual display driver
    const size_t b = p + 15, e = args.find(L'"', b);
    return win::vdd::InstallElevated(args.substr(b, e == std::wstring::npos ? std::wstring::npos : e - b));
  }
  if (args.find(L"--uninstall-vdd") != std::wstring::npos) return win::vdd::UninstallElevated();
  bool trayOnly = args.find(L"--tray") != std::wstring::npos;
  if (auto p = args.find(L"--sound-test "); p != std::wstring::npos) {
    // Debug: renders a few Wii U menu sounds to WAV files in the given folder.
    std::wstring dir = args.substr(p + 13);
    snd::Archive a;
    const ui::WiiAssets assets = ui::FindWiiAssets();
    if (!a.Load(assets.menuSounds)) return 2;
    for (const auto& f : assets.homeSounds) a.AddDsp(f.stem().string(), f);
    // DRC_SOUNDS=NAME,NAME... picks the sounds; the archive's names go to names.txt.
    std::vector<std::string> list = {"SE_CMN_SELECT_TOUCH", "SE_CMN_DECIDE", "SE_CMN_CANCEL", "SE_CMN_UNSELECT",
                                     "SE_CMN_SELECT_CURSOR", "SE_MEN_DECIDE_APP", "SE_CMN_ERROR", "SE_MEN_RADIO_BTN",
                                     "@BATTERY_LOW", "@BATTERY_CRITICAL"};
    {
      char v[2048] = {};
      if (GetEnvironmentVariableA("DRC_SOUNDS", v, sizeof(v))) {
        list.clear();
        for (char* t = strtok(v, ","); t; t = strtok(nullptr, ",")) list.push_back(t);
      }
      FILE* nf = _wfopen((dir + L"/names.txt").c_str(), L"w");
      if (nf) {
        for (auto& n : a.Names()) fprintf(nf, "%s\n", n.c_str());
        fclose(nf);
      }
    }
    for (const std::string& nameStr : list) {
      const char* name = nameStr.c_str();
      // Pull mode, as the GamePad audio stream uses it (288 frames per packet).
      std::vector<int16_t> pcm;
      {
        snd::Player pl(a);
        // "~NAME": looped as the app loops it (its level), stopped after 1.5 s
        // (what follows must be silence).
        const bool looped = name[0] == '~';
        if (looped) pl.Loop(name + 1, 0.35f);
        else pl.Play(name);
        int16_t buf[288 * 2];
        int peak = 0, active = 0, peakAfter = 0;
        for (int i = 0; i < 500; ++i) {
          if (looped && i == 250) pl.Stop(name + 1);
          bool on = pl.Pull(buf, 288);
          if (looped && on && i >= 260)
            for (int16_t v : buf) peakAfter = std::max(peakAfter, std::abs((int)v));
          if (!on) memset(buf, 0, sizeof(buf));
          active += on;
          for (int16_t v : buf) peak = std::max(peak, std::abs((int)v));
          pcm.insert(pcm.end(), buf, buf + 576);
        }
        fprintf(stderr, "%s : %d paquets actifs, crête %d, crête après arrêt %d\n", name, active, peak, peakAfter);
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
  if (args.find(L"--test-x360") != std::wstring::npos) {
    // Debug: plug the emulated Xbox 360 controller at rest (no button), see
    // whether XInput finds it, log to vpad-test.log.
    std::error_code ec;
    std::filesystem::create_directories(app::Settings::Dir(), ec);
    FILE* f = _wfopen((app::Settings::Dir() / L"vpad-test.log").c_str(), L"wb");
    win::X360Pad pad;
    pad.trace = [&](const std::string& t) {
      if (f) fwprintf(f, L"  %S\n", t.c_str()), fflush(f);
    };
    pad.Update(drc::InputState{}, 0);
    std::wstring err;
    bool ok = pad.Plug(&err);
    if (f) fwprintf(f, L"plug=%d err=%s\n", (int)ok, err.c_str());
    bool seen = false;
    for (int i = 0; i < 40 && ok && !seen; ++i) {
      Sleep(250);
      for (DWORD u = 0; u < 4; ++u) {
        XINPUT_CAPABILITIES c{};
        XINPUT_STATE st{};
        if (XInputGetCapabilities(u, 0, &c) == ERROR_SUCCESS && XInputGetState(u, &st) == ERROR_SUCCESS && f) {
          fwprintf(f, L"t=%d ms user %lu: type %u sub %u, buttons %04x lx %d ly %d packet %lu\n", i * 250, u, c.Type,
                   c.SubType, st.Gamepad.wButtons, st.Gamepad.sThumbLX, st.Gamepad.sThumbLY, st.dwPacketNumber);
          seen = true;
        }
      }
    }
    // Its reports reach XInput: a stick moved by 0.4 % (inside every game's
    // dead zone: nothing happens anywhere).
    drc::InputState tiny{};
    tiny.lx = 0.004f;
    pad.Update(tiny, 0);
    int got = 0;
    for (int i = 0; i < 20 && seen && !got; ++i) {
      Sleep(100);
      for (DWORD u = 0; u < 4 && !got; ++u) {
        XINPUT_STATE st{};
        if (XInputGetState(u, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX) got = st.Gamepad.sThumbLX;
        if (i == 19 && f) fwprintf(f, L"user %lu: packet %lu lx %d\n", u, st.dwPacketNumber, st.Gamepad.sThumbLX);
      }
    }
    if (f) fwprintf(f, L"report lx=%d (want 131)\n", got);
    // (XInput gives a process without the focus a neutral state: the
    // driver's own, read straight from its devices)
    {
      static const GUID kXusb = {0xec87f1e3, 0xc13b, 0x4100, {0xb5, 0xf7, 0x8b, 0x84, 0xd5, 0x42, 0x60, 0xcb}};
      HDEVINFO set = SetupDiGetClassDevsW(&kXusb, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
      SP_DEVICE_INTERFACE_DATA di{sizeof di};
      for (DWORD k = 0; set != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &kXusb, k, &di); ++k) {
        BYTE buf[1024];
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf;
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &di, det, sizeof buf, nullptr, nullptr)) continue;
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (f) fwprintf(f, L"xusb %lu: %s open=%d\n", k, det->DevicePath, h != INVALID_HANDLE_VALUE);
        if (h == INVALID_HANDLE_VALUE) continue;
        for (BYTE idx = 0; idx < 4; ++idx) {
          BYTE in[3] = {0x01, 0x01, idx}, out[29] = {};
          DWORD n = 0;
          if (DeviceIoControl(h, 0x8000E00C, in, sizeof in, out, sizeof out, &n, nullptr) && f) {
            fwprintf(f, L"  user %u:", idx);
            for (DWORD b = 0; b < n; ++b) fwprintf(f, L" %02x", out[b]);
            fwprintf(f, L"\n");
          }
        }
        CloseHandle(h);
      }
      if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set);
    }
    pad.Update(drc::InputState{}, 0);
    Sleep(200);
    if (f) fwprintf(f, L"seen=%d plugged=%d\n", (int)seen, (int)pad.plugged());
    pad.Unplug();
    if (f) fclose(f);
    return seen ? 0 : 1;
  }
  if (auto p = args.find(L"--stream-sim "); p != std::wstring::npos) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ui::LoadUiFont(ui::FindWiiAssets().fontStd);
    bool noResend = args.find(L"--no-resend") != std::wstring::npos;
    bool noPir = args.find(L"--no-pir") != std::wstring::npos;
    std::wstring dir = args.substr(p + 13);
    dir = dir.substr(0, dir.find(L' '));
    return StreamSim(dir, !noResend, !noPir);
  }
  if (auto p = args.find(L"--screenshots "); p != std::wstring::npos) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ui::LoadUiFont(ui::FindWiiAssets().fontStd);
    return Screenshots(args.substr(p + 14));
  }

  HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\WiiUDRCDongle.App");
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    HWND other = FindWindowW(kAppClass, nullptr);
    if (other && args.find(L"--quit") != std::wstring::npos) {  // clean exit (cable put back, webcam removed)
      DWORD pid = 0;
      GetWindowThreadProcessId(other, &pid);
      HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
      PostMessageW(other, WM_CLOSE, 0, 0);
      if (h) WaitForSingleObject(h, 10000), CloseHandle(h);
      return 0;
    }
    if (other && args.find(L"--wake") != std::wstring::npos) PostMessageW(other, kMsgWake, 0, 0);
    else if (other && args.find(L"--pad-off") != std::wstring::npos) PostMessageW(other, kMsgPadOff, 0, 0);
    else if (other && args.find(L"--setup-second-screen") != std::wstring::npos) PostMessageW(other, kMsgSetupVdd, 0, 0);
    else if (other && args.find(L"--emulator") != std::wstring::npos) PostMessageW(other, kMsgEmulator, 0, 0);
    else if (other && !trayOnly) PostMessageW(other, kMsgShow, 0, 0);
    return 0;
  }

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  // The stream has hard deadlines (a frame every 16.7 ms): with the CPU busy
  // (a game, an encode), normal-class threads lost the CPU for several ms,
  // the encoder ran 4x slower, frames came late and the pad refused them
  // (2026-11-23). Above normal keeps the app ahead of ordinary programs; it
  // uses little CPU, so it does not slow them down noticeably.
  SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

  g_app.ctl = std::make_unique<app::Controller>();
  g_app.ctl->animTest = args.find(L"--anim") != std::wstring::npos;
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
  WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION);
  {  // already locked at startup?
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx,
                                    (LPWSTR*)&info, &bytes)) {
      if (info->Level == 1 && info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK)
        g_app.ctl->SetPcLocked(true);
      WTSFreeMemory(info);
    }
  }
  g_app.Update();
  if (args.find(L"--emulator") != std::wstring::npos) g_app.ShowEmulator();
  else if (!trayOnly) g_app.settings->Show();

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  WTSUnRegisterSessionNotification(hwnd);
  g_app.ctl->Log("quit requested");
  g_app.ctl->onStatusChanged = nullptr;
  g_app.emulator.reset();
  g_app.settings.reset();
  g_app.tray.reset();
  g_app.ctl->Shutdown();
  g_app.ctl.reset();
  CoUninitialize();
  ReleaseMutex(mutex);
  return 0;
}
