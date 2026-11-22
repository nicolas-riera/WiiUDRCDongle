#include "app/controller.h"

#include "aic/aic_usb.h"
#include "drc/input.h"
#include "net/crypto.h"
#include "usb/devenum.h"
#include "usb/driver_setup.h"

#include <lmcons.h>
#include <lm.h>
#define SECURITY_WIN32
#include <security.h>
#include <sddl.h>
#include <usbiodef.h>

#include <format>

namespace app {

namespace {
constexpr UINT kMsgOpened = WM_APP + 1;      // w: ok
constexpr UINT kMsgPadUp = WM_APP + 2;
constexpr UINT kMsgPadDown = WM_APP + 3;
constexpr UINT kMsgPairing = WM_APP + 4;     // w: ok
constexpr UINT kMsgInput = WM_APP + 5;
constexpr UINT kMsgDevChange = WM_APP + 6;
constexpr UINT kMsgClosed = WM_APP + 7;      // w: next DongleState
constexpr UINT kMsgCaptured = WM_APP + 8;    // w: combo
constexpr UINT kMsgVpad = WM_APP + 9;        // virtual controller state changed
constexpr UINT kMsgUsbIp = WM_APP + 10;      // usbip-win2 install finished / progress
constexpr UINT kMsgBattery = WM_APP + 11;    // charger plugged/unplugged or level changed
constexpr UINT_PTR kTimerShell = 1, kTimerStatus = 2, kTimerHotplug = 3, kTimerAnim = 4;
constexpr ULONGLONG kFreshAfterMs = 5 * 60 * 1000;
constexpr uint32_t kHomeRequest = 0x80000000u;

std::wstring Widen(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

std::wstring ComputerName() {
  wchar_t b[MAX_COMPUTERNAME_LENGTH + 1];
  DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
  return GetComputerNameW(b, &n) ? b : L"PC";
}

// Full name of the Windows account (e.g. the Microsoft account name), falling
// back to the login name.
std::wstring UserName() {
  wchar_t login[UNLEN + 1];
  DWORD n = UNLEN + 1;
  if (!GetUserNameW(login, &n)) return L"";
  USER_INFO_10* ui = nullptr;
  std::wstring full;
  if (NetUserGetInfo(nullptr, login, 10, (LPBYTE*)&ui) == NERR_Success && ui) {
    if (ui->usri10_full_name && *ui->usri10_full_name) full = ui->usri10_full_name;
    NetApiBufferFree(ui);
  }
  if (full.empty()) {
    wchar_t disp[256];
    ULONG dn = 256;
    if (GetUserNameExW(NameDisplay, disp, &dn) && *disp) full = disp;
  }
  return full.empty() ? login : full;
}

// Windows account picture (largest available), from the per-user registry
// entry Windows keeps for the lock screen / Start menu.
std::wstring UserPicture() {
  HANDLE tok;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return {};
  BYTE buf[256];
  DWORD n = 0;
  std::wstring sid;
  if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n)) {
    LPWSTR s = nullptr;
    if (ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &s)) {
      sid = s;
      LocalFree(s);
    }
  }
  CloseHandle(tok);
  if (sid.empty()) return {};
  std::wstring key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users\\" + sid;
  for (const wchar_t* v : {L"Image192", L"Image240", L"Image448", L"Image96", L"Image208"}) {
    wchar_t path[MAX_PATH];
    DWORD sz = sizeof(path);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), v, RRF_RT_REG_SZ, nullptr, path, &sz) == ERROR_SUCCESS &&
        GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
      return path;
  }
  return {};
}

int BatteryPct(uint8_t level) {
  switch (level) {
    case 2: return 10;
    case 3: return 30;
    case 4: return 55;
    case 5: return 80;
    case 6: return 100;
    default: return -1;
  }
}
}  // namespace

Controller::Controller() {
  settings_.Load();
  combo_ = settings_.combo();
  std::error_code ec;
  std::filesystem::create_directories(Settings::Dir(), ec);
  log_ = _wfopen((Settings::Dir() / L"app.log").c_str(), L"wb");

  WNDCLASSW wc{};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"WiiUDRCDongle.Controller";
  RegisterClassW(&wc);
  hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
}

Controller::~Controller() {
  Shutdown();
  if (hwnd_) DestroyWindow(hwnd_);
  if (log_) fclose(log_);
}

void Controller::Log(const std::string& s) {
  std::lock_guard l(logMutex_);
  if (!log_) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  fprintf(log_, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, s.c_str());
  fflush(log_);
}

std::filesystem::path Controller::FirmwareDir() const {
  wchar_t p[MAX_PATH];
  GetModuleFileNameW(nullptr, p, MAX_PATH);
  return std::filesystem::path(p).parent_path() / L"firmware" / L"aic8800d80";
}

void Controller::Start(const ui::WiiAssets& assets) {
  pad::Shell::Host h;
  h.pushFrame = [this](std::vector<uint8_t>&& f) {
    if (dongle_) dongle_->video().PushFrame(std::move(f));
  };
  h.setBacklight = [this](int level) {
    if (dongle_ && dongle_->session().active()) dongle_->session().SetBrightness(level);
  };
  h.saveBrightness = [this](int level) {
    settings_.brightness = level;
    settings_.Save();
  };
  h.sound = [this](pad::Sfx s) { PlaySfx(s); };
  h.saveSounds = [this](bool on) {
    settings_.sounds = on;
    settings_.Save();
  };
  h.wakeIn = [this](int ms) { SetTimer(hwnd_, kTimerShell, std::max(ms, 10), nullptr); };
  h.modeChanged = [this](pad::Mode m) {
    padMode_ = (int)m;
    if (m != pad::Mode::Settings) lastMode_ = m;
    SetVirtualPad(m == pad::Mode::Controller);
  };
  shell_ = std::make_unique<pad::Shell>(std::move(h));
  vpad_ = std::make_unique<win::SwitchPro>();
  vpad_->onRumble = [this](bool on) {
    if (dongle_ && dongle_->session().active()) dongle_->session().SetVibration(on);
  };
  RefreshUsbIp();
  if (!assets.menuSounds.empty() && sounds_.Load(assets.menuSounds)) {
    player_ = std::make_unique<snd::Player>(
        sounds_,
        [this](const int16_t* pcm, size_t frames) {
          if (dongle_ && dongle_->session().active()) dongle_->session().PushAudio(pcm, frames);
        },
        [this](bool on) {
          if (dongle_ && dongle_->session().active()) dongle_->session().SetAudioActive(on);
        });
    Log("sons Wii U chargés");
  }
  shell_->SetBrightness(settings_.brightness);
  shell_->SetSounds(settings_.sounds);
  shell_->SetComboText(drc::ButtonsText(settings_.combo()));

  CM_NOTIFY_FILTER f{};
  f.cbSize = sizeof(f);
  f.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
  f.u.DeviceInterface.ClassGuid = GUID_DEVINTERFACE_USB_DEVICE;
  CM_Register_Notification(&f, this, OnCmNotify, &cmNotify_);

  status_.dongle = settings_.enabled ? DongleState::Absent : DongleState::Disabled;
  if (settings_.enabled) TryOpen();
  Changed();
}

void Controller::Shutdown() {
  vpadWanted_ = false;
  if (vpadThread_.joinable()) vpadThread_.join();
  if (vpad_) vpad_->Unplug();
  if (cmNotify_) {
    CM_Unregister_Notification(cmNotify_);
    cmNotify_ = nullptr;
  }
  if (worker_.joinable()) worker_.join();
  if (dongle_) {
    dongle_->Close();
    dongle_.reset();
  }
}

DWORD CALLBACK Controller::OnCmNotify(HCMNOTIFICATION, PVOID ctx, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA,
                                      DWORD) {
  if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL || action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
    static_cast<Controller*>(ctx)->Post(kMsgDevChange);
  return ERROR_SUCCESS;
}

LRESULT CALLBACK Controller::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) {
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
    return TRUE;
  }
  auto* self = (Controller*)GetWindowLongPtrW(h, GWLP_USERDATA);
  if (self && (m >= WM_APP || m == WM_TIMER)) {
    self->Handle(m, w, l);
    return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

void Controller::Handle(UINT m, WPARAM w, LPARAM) {
  switch (m) {
    case kMsgOpened: OnOpened(w != 0); break;
    case kMsgClosed:
      if (worker_.joinable()) worker_.join();
      status_.dongle = (DongleState)w;
      status_.pad = PadState::Off;
      Changed();
      break;
    case kMsgPadUp: OnPadConnected(); break;
    case kMsgPadDown: OnPadDisconnected(); break;
    case kMsgPairing: {
      bool ok = w != 0;
      status_.pairingSymbols.clear();
      SetStatusMsg(ok ? L"Appairage réussi" : L"Appairage échoué");
      if (dongle_) {
        if (dongle_->StartNormal()) status_.pad = PadState::Waiting;
        else status_.pad = PadState::NotPaired;
      }
      Changed();
      break;
    }
    case kMsgInput: DrainInputEvents(); break;
    case kMsgBattery:
      if (status_.pad == PadState::Connected) RefreshPadStatus(false);
      break;
    case kMsgDevChange:
      // Debounce: the dongle re-enumerates several times while booting.
      SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
      break;
    case kMsgCaptured: {
      uint32_t combo = (uint32_t)w;
      capture_ = false;
      if (shell_) shell_->ShowCapture(false);
      if (combo) {
        settings_.homeCombo = combo == Settings::DefaultCombo() ? 0 : combo;
        settings_.Save();
        combo_ = settings_.combo();
        if (shell_) shell_->SetComboText(drc::ButtonsText(combo));
        PlaySfx(pad::Sfx::Decide);
      }
      if (onComboCaptured) onComboCaptured(combo);
      Changed();
      break;
    }
    case kMsgVpad:
      status_.vpadPlugged = vpad_ && vpad_->plugged();
      Changed();
      break;
    case kMsgUsbIp:
      RefreshUsbIp();
      if (vpadWanted_) SetVirtualPad(true);
      break;
    case WM_TIMER:
      if (w == kTimerShell) {
        KillTimer(hwnd_, kTimerShell);
        if (shell_) shell_->Tick();
      } else if (w == kTimerStatus) {
        RefreshPadStatus();
        if (shell_) shell_->Tick();  // clock
      } else if (w == kTimerAnim) {
        // Diagnostics (--anim): keep the picture moving without touching the pad.
        static int f = 0;
        if (shell_ && dongle_ && status_.pad == PadState::Connected) {
          shell_->DebugFocus(f++ % 5);
          PlaySfx(pad::Sfx::Cursor);
          // Page changes every 2 s: the big frames that the pad drops.
          if (f % 8 == 0) shell_->DebugSetMode((f / 8) % 2 ? pad::Mode::Settings : pad::Mode::Menu);
          // Video timestamp sweep, 20 s per step (DRC_VTS_CYCLE=1).
          static const bool vtsCycle = [] {
            char v[8] = {};
            return GetEnvironmentVariableA("DRC_VTS_CYCLE", v, sizeof(v)) && v[0] == '1';
          }();
          if (vtsCycle && (f - 1) % 80 == 0) {
            static const int shifts[] = {-16683, 0, 16683, 33366, 50000};
            int step = ((f - 1) / 80) % 5;
            dongle_->video().tsShiftUs = shifts[step];
            shell_->SetDebugLabel(std::format(L"{} · vidéo {:+} ms", step, shifts[step] / 1000));
            Log(std::format("diagnostic : étape {} décalage vidéo {} µs", step, shifts[step]));
          }
          // Motion vector sweep, 20 s per step (DRC_MV_CYCLE=1): which vectors
          // the GamePad's decoder gets wrong (it leaves old content behind).
          static const bool mvCycle = [] {
            char v[8] = {};
            return GetEnvironmentVariableA("DRC_MV_CYCLE", v, sizeof(v)) && v[0] == '1';
          }();
          if (mvCycle && (f - 1) % 80 == 0) {
            constexpr int F = 9999;
            static const int lims[][4] = {{0, 0, 0, 0}, {0, F, 0, 0}, {-F, 0, 0, 0},
                                          {0, 0, 0, F}, {0, 0, -F, 0}, {0, F, 0, F}};
            static const wchar_t* names[] = {L"aucun mouvement", L"vers la droite", L"vers la gauche",
                                             L"vers le bas", L"vers le haut", L"droite + bas"};
            int step = ((f - 1) / 80) % 6;
            video::SetMvBounds(lims[step][0], lims[step][1], lims[step][2], lims[step][3]);
            shell_->SetDebugLabel(std::format(L"{} · {}", step, names[step]));
            Log(std::format("diagnostic : étape {} vecteurs {}", step, step));
          }
          // Every 15 s, switch encoder settings and audio timestamp shift and
          // show which ones on the pad (hunting decoder artefacts and the
          // missing sound).
          // Second sweep: audio lead first (base video), then video settings
          // with a fixed audio lead. Each step lasts `secs` seconds.
          struct V {
            const wchar_t* name;
            video::EncoderTuning t;
            bool pir;
          };
          static const V vids[] = {
              {L"base", {}, true},
              {L"sans PIR", {}, false},
              {L"sans I4x4", {0, 0, -1, -1}, true},
              {L"fullpel", {-1, -1, 0, -1}, true},
          };
          struct Step {
            int vid;
            int32_t lead;
            int secs;
          };
          // Third sweep: audio AND video timestamps moved by the same lead
          // (video keeps its one-frame offset behind audio).
          static const Step steps[] = {
              {0, 0, 15},     {0, 20000, 15},  {0, 40000, 15},  {0, 60000, 15},  {0, 80000, 15},
              {0, 100000, 15}, {0, 150000, 15}, {0, 200000, 15}, {0, 300000, 15}, {0, 500000, 15},
          };
          static int stepIdx = -1, stepTicks = 0;
          static const bool cycle = [] {
            char v[8] = {};
            return GetEnvironmentVariableA("DRC_CYCLE", v, sizeof(v)) && v[0] == '1';
          }();
          if (cycle && (stepIdx < 0 || ++stepTicks >= steps[stepIdx % 10].secs * 4)) {
            stepIdx = (stepIdx + 1) % 10;
            stepTicks = 0;
            const Step& st = steps[stepIdx];
            const V& v = vids[st.vid];
            dongle_->video().SetTuning(v.t, v.pir);
            dongle_->session().audioTsShift = st.lead;
            dongle_->video().tsShiftUs = st.lead - 16683;
            shell_->SetDebugLabel(std::format(L"{} · A+V +{} ms", stepIdx, st.lead / 1000));
            Log(std::format("diagnostic : étape {} vidéo {} audio +{} µs", stepIdx, st.vid, st.lead));
          }
        }
      } else if (w == kTimerHotplug) {
        KillTimer(hwnd_, kTimerHotplug);
        CheckDevicePresence();
      }
      break;
  }
}

// ------------------------------------------------------------------ dongle lifecycle

void Controller::TryOpen() {
  if (!settings_.enabled || dongle_ || busy_) return;
  if (!usb::DonglePresent()) {
    status_.dongle = DongleState::Absent;
    Changed();
    return;
  }
  auto ds = usb::QueryDriverState();
  if (ds == usb::DriverState::NotInstalled) {
    status_.dongle = DongleState::NoDriver;
    Changed();
    return;
  }
  status_.dongle = DongleState::Starting;
  Changed();
  busy_ = true;
  if (worker_.joinable()) worker_.join();
  worker_ = std::thread([this] {
    auto d = std::make_unique<core::Dongle>([this](const std::string& s) { Log(s); });
    bool ok = d->Open(FirmwareDir());
    if (ok) {
      d->onPadConnected = [this](const net::MacAddr&) { Post(kMsgPadUp); };
      d->onPadDisconnected = [this] { Post(kMsgPadDown); };
      d->onPairingDone = [this](bool r) { Post(kMsgPairing, r ? 1 : 0); };
      d->session().onInput = [this](const drc::InputState& s) { OnInput(s); };
      if (d->hasPairing()) d->StartNormal();
    } else {
      d->Close();
      d.reset();
    }
    {
      std::lock_guard l(openedMutex_);
      opened_ = std::move(d);
    }
    Post(kMsgOpened, ok ? 1 : 0);
  });
}

void Controller::OnOpened(bool ok) {
  if (worker_.joinable()) worker_.join();
  busy_ = false;
  {
    std::lock_guard l(openedMutex_);
    dongle_ = std::move(opened_);
  }
  if (!ok || !dongle_) {
    status_.dongle = DongleState::Error;
    SetStatusMsg(L"La clé n'a pas pu démarrer (voir app.log)");
    Changed();
    return;
  }
  if (!settings_.enabled) {  // disabled while starting
    CloseDongle(DongleState::Disabled);
    return;
  }
  status_.dongle = DongleState::Ready;
  status_.pad = dongle_->hasPairing() ? PadState::Waiting : PadState::NotPaired;
  status_.message.clear();
  Changed();
}

void Controller::CloseDongle(DongleState next) {
  if (!dongle_) {
    status_.dongle = next;
    status_.pad = PadState::Off;
    Changed();
    return;
  }
  KillTimer(hwnd_, kTimerStatus);
  busy_ = true;
  if (worker_.joinable()) worker_.join();
  worker_ = std::thread([this, d = std::move(dongle_), next]() mutable {
    d->Close();
    d.reset();
    busy_ = false;
    Post(kMsgClosed, (WPARAM)next);
  });
  status_.pad = PadState::Off;
  status_.padMac.clear();
  Changed();
}

void Controller::CheckDevicePresence() {
  if (busy_) {
    SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
    return;
  }
  bool present = usb::DonglePresent();
  if (dongle_ && !present) {
    Log("clé débranchée");
    CloseDongle(DongleState::Absent);
  } else if (!dongle_ && settings_.enabled) {
    TryOpen();
  }
}

void Controller::SetEnabled(bool on) {
  if (settings_.enabled == on) return;
  settings_.enabled = on;
  settings_.Save();
  if (on) {
    status_.dongle = DongleState::Absent;
    TryOpen();
  } else {
    CloseDongle(DongleState::Disabled);
  }
  Changed();
}

// ------------------------------------------------------------------ GamePad

void Controller::OnPadConnected() {
  if (!dongle_) return;
  ULONGLONG now = GetTickCount64();
  bool fresh = !everConnected_ || now - disconnectedAt_ > kFreshAfterMs;
  everConnected_ = true;
  status_.pad = PadState::Connected;
  const auto& mac = dongle_->pairing().pad;
  status_.padMac = Widen(net::MacStr(mac));
  {
    std::lock_guard l(inMutex_);
    prevHeld_ = 0;
    prevTouch_ = false;
    comboLatched_ = false;
  }
  RefreshPadStatus();
  shell_->Start(fresh, lastMode_);
  SetTimer(hwnd_, kTimerStatus, 5000, nullptr);
  dongle_->wifi().statusSampleEvery = 16;  // diagnostics: TX latency in the log
  if (animTest) {
    SetTimer(hwnd_, kTimerAnim, 250, nullptr);
    char v[8] = {};
    if (GetEnvironmentVariableA("DRC_MIC", v, sizeof(v)) && v[0] == '1')
      dongle_->session().SetMicrophone(true);  // diagnostics: mic packets carry the pad's TSF
  }
  Changed();
}

void Controller::OnPadDisconnected() {
  disconnectedAt_ = GetTickCount64();
  KillTimer(hwnd_, kTimerStatus);
  if (status_.pad == PadState::Connected) status_.pad = PadState::Waiting;
  status_.batteryPct = -1;
  status_.rssi = 0;
  if (capture_) {
    capture_ = false;
    if (onComboCaptured) onComboCaptured(0);
  }
  Changed();
}

void Controller::RefreshPadStatus(bool periodic) {
  if (!dongle_) return;
  int rssi = dongle_->ap().StationRssi();
  status_.rssi = rssi;
  status_.signalPct = rssi ? std::clamp(2 * (rssi + 100), 0, 100) : 0;
  status_.charging = (power_ & drc::PWR_CHARGING) != 0 || batteryLevel_ == 0;
  // The 3-bit level is reported only on battery; while charging, estimate
  // from the raw charge byte (calibration to refine: ~178 when full).
  int pct = BatteryPct(batteryLevel_);
  if (pct < 0 && batteryRaw_) pct = std::clamp((batteryRaw_ - 140) * 100 / 38, 0, 100) / 5 * 5;
  if (pct >= 0) lastBatteryPct_ = pct;
  status_.batteryPct = pct >= 0 ? pct : lastBatteryPct_;
  if (periodic) {
    Log(std::format("GamePad : batterie niveau {} brut {} alim 0x{:02x} -> {} %, rssi {}", (int)batteryLevel_,
                    (int)batteryRaw_, (int)power_, status_.batteryPct, rssi));
    // Stream diagnostics over the last period.
    auto& v = dongle_->video();
    auto& se = dongle_->session();
    StreamCounters now{v.sent, v.encoded, v.idrs, v.idrsDropped, se.idrRequests, se.audioPackets};
    auto hist = dongle_->wifi().TxStatusHistogram();
    std::string tx;
    for (auto& [k, n] : hist) {
      uint64_t d = n - lastTxHist_[k];
      if (d) tx += std::format(" {:08x}:{}", k, d);
    }
    lastTxHist_ = hist;
    Log(std::format("flux : débit {} kbit/s, image max {} o, tranche max {} o", v.bytesSent.exchange(0) * 8 / 5000,
                    v.maxFrameBytes.exchange(0), v.maxChunkBytes.exchange(0)));
    Log(std::format("flux : {} envoyées, {} encodées, {} IDR ({} ignorées), {} demandes IDR, encodage max {} µs, "
                    "audio {} paquets, statuts TX{}",
                    now.sent - lastStream_.sent, now.encoded - lastStream_.encoded, now.idrs - lastStream_.idrs,
                    now.dropped - lastStream_.dropped, now.req - lastStream_.req, v.maxEncodeUs.exchange(0),
                    now.audio - lastStream_.audio, tx));
    lastStream_ = now;
    auto lat = dongle_->wifi().TakeTxLatency();
    std::string rate;
    int prob = -1;
    if (!dongle_->wifi().RateInfo(0, &rate, &prob)) rate = "?";
    Log(std::format("radio : débit {} (réussite {} %), délai d'émission moyen {} µs max {} µs sur {} paquets, {} sans ack",
                    rate, prob, lat.count ? lat.sumUs / lat.count : 0, lat.maxUs, lat.count, lat.notAcked));
  }
  pad::Status ps;
  ps.userName = UserName();
  static std::wstring pic = UserPicture();
  ps.userPicture = pic;
  ps.pcName = ComputerName();
  ps.signalBars = !rssi ? 0 : rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : rssi > -85 ? 1 : 0;
  ps.batteryPct = status_.batteryPct;
  ps.rssi = rssi;
  ps.charging = status_.charging;
  shell_->SetStatus(ps);
  Changed();
}

void Controller::OnInput(const drc::InputState& s) {
  // The status bar follows the battery instantly (the console's HOME menu
  // does): any change of level or charger state is pushed right away.
  bool batteryChanged = batteryLevel_.exchange(s.batteryLevel) != s.batteryLevel ||
                        ((power_.exchange(s.power) ^ s.power) & drc::PWR_CHARGING) != 0;
  batteryRaw_ = s.battery;
  if (batteryChanged) Post(kMsgBattery);
  uint32_t held = s.buttons;
  constexpr uint32_t kDirs = drc::BTN_UP | drc::BTN_DOWN | drc::BTN_LEFT | drc::BTN_RIGHT;
  bool post = false;
  {
    std::lock_guard l(inMutex_);
    if (capture_) {
      // Combination capture: collect everything held until all is released.
      if (held) captureUnion_ |= held;
      if (held != prevHeld_) {
        inEvents_.push_back({0, held, false, 0, 0, false});
        post = true;
      }
      if (!held && prevHeld_ && captureUnion_) {
        Post(kMsgCaptured, captureUnion_);
        captureUnion_ = 0;
      }
      prevHeld_ = held;
    } else {
      uint32_t combo = combo_;
      if (!comboLatched_ && combo && (held & combo) == combo) {
        comboLatched_ = true;
        inEvents_.push_back({kHomeRequest, held, false, 0, 0, false});
        post = true;
      } else if (comboLatched_ && !(held & combo)) {
        comboLatched_ = false;
      }
      if (padMode_ != (int)pad::Mode::Controller) {
        // Left stick acts as a d-pad (with hysteresis), and held directions
        // repeat like on the Wii U menu.
        uint32_t stick = 0;
        auto axis = [&](float v, uint32_t neg, uint32_t pos) {
          float on = 0.55f, off = 0.35f;
          if (v > on || (v > off && (prevStick_ & pos))) stick |= pos;
          if (v < -on || (v < -off && (prevStick_ & neg))) stick |= neg;
        };
        axis(s.lx, drc::BTN_LEFT, drc::BTN_RIGHT);
        axis(s.ly, drc::BTN_DOWN, drc::BTN_UP);
        prevStick_ = stick;
        uint32_t nav = (held & ~kDirs) | ((held | stick) & kDirs);
        uint32_t pressed = nav & ~prevNav_;
        ULONGLONG now = GetTickCount64();
        if (pressed & kDirs) repeatAt_ = now + 400;
        else if ((nav & kDirs) && now >= repeatAt_) {
          pressed |= nav & kDirs;
          repeatAt_ = now + 120;
        }
        prevNav_ = nav;
        // Touch: on release, keep the last touched position (the report of
        // a released panel carries no coordinates).
        bool touchChanged = s.touched != prevTouch_ ||
                            (s.touched && (std::abs(s.touchX - prevTx_) > 0.006f || std::abs(s.touchY - prevTy_) > 0.01f));
        float tx = s.touched ? s.touchX : prevTx_, ty = s.touched ? s.touchY : prevTy_;
        if ((pressed && !comboLatched_) || touchChanged) {
          inEvents_.push_back({comboLatched_ ? 0 : pressed, held, s.touched, tx, ty, touchChanged});
          post = true;
        }
        if (s.touched) {
          prevTx_ = s.touchX;
          prevTy_ = s.touchY;
        }
      }
      if (padMode_ == (int)pad::Mode::Controller && vpad_) vpad_->Update(s, comboLatched_ ? combo : 0);
      prevTouch_ = s.touched;
      prevHeld_ = held;
    }
    if (post && !inPosted_) {
      inPosted_ = true;
      Post(kMsgInput);
    }
  }
}

void Controller::DrainInputEvents() {
  std::deque<InputEvent> evs;
  {
    std::lock_guard l(inMutex_);
    evs.swap(inEvents_);
    inPosted_ = false;
  }
  for (auto& e : evs) {
    if (capture_) {
      shell_->SetCaptureHeld(e.held);
      continue;
    }
    if (e.pressed == kHomeRequest) {
      shell_->GoHome();
      continue;
    }
    if (e.pressed) shell_->OnButtons(e.pressed, e.held);
    if (e.touchChanged) shell_->OnTouch(e.touch, e.x, e.y);
  }
}

// ------------------------------------------------------------------ actions

void Controller::StartPairing() {
  if (!dongle_ || status_.dongle != DongleState::Ready) return;
  uint8_t r[4];
  net::crypto::Random(r, 4);
  std::string sym;
  for (uint8_t b : r) sym += (char)('0' + (b & 3));
  if (!dongle_->StartPairing(sym)) {
    SetStatusMsg(L"Impossible de lancer l'appairage");
    return;
  }
  status_.pad = PadState::Pairing;
  status_.pairingSymbols = Widen(core::SymbolsToText(sym));
  status_.message.clear();
  Changed();
}

void Controller::CancelPairing() {
  if (status_.pad != PadState::Pairing || !dongle_) return;
  status_.pairingSymbols.clear();
  status_.pad = dongle_->StartNormal() ? PadState::Waiting : PadState::NotPaired;
  Changed();
}

void Controller::BeginComboCapture() {
  if (status_.pad != PadState::Connected) return;
  {
    std::lock_guard l(inMutex_);
    captureUnion_ = 0;
    prevHeld_ = 0;
  }
  capture_ = true;
  shell_->ShowCapture(true);
  PlaySfx(pad::Sfx::Decide);
  Changed();
}

void Controller::CancelComboCapture() {
  if (!capture_) return;
  capture_ = false;
  shell_->ShowCapture(false);
  Changed();
}

void Controller::ResetCombo() {
  settings_.homeCombo = 0;
  settings_.Save();
  combo_ = settings_.combo();
  shell_->SetComboText(drc::ButtonsText(settings_.combo()));
  Changed();
}

void Controller::SetSounds(bool on) {
  settings_.sounds = on;
  settings_.Save();
}

bool Controller::InstallDriver() {
  int rc = usb::RunElevated(L"--install-driver");
  SetStatusMsg(rc == 0 ? L"Pilote installé" : rc < 0 ? L"Installation annulée" : L"Échec de l'installation du pilote");
  SetTimer(hwnd_, kTimerHotplug, 500, nullptr);
  return rc == 0;
}

bool Controller::UninstallDriver() {
  if (dongle_) CloseDongle(DongleState::NoDriver);
  if (worker_.joinable()) worker_.join();
  int rc = usb::RunElevated(L"--uninstall-driver");
  SetStatusMsg(rc == 0 ? L"Pilote désinstallé" : rc < 0 ? L"Désinstallation annulée" : L"Échec de la désinstallation");
  SetTimer(hwnd_, kTimerHotplug, 500, nullptr);
  return rc == 0;
}

// Plugs / unplugs the emulated Pro Controller on a worker thread (usbip
// attach takes a moment).
void Controller::SetVirtualPad(bool on) {
  vpadWanted_ = on;
  if (vpadThread_.joinable()) vpadThread_.join();
  vpadThread_ = std::thread([this, on] {
    std::wstring err;
    if (on && vpadWanted_) {
      if (!vpad_->Plug(&err)) Log("manette virtuelle : " + usb::Narrow(err));
      else Log("manette virtuelle branchée");
    } else if (!on) {
      vpad_->Unplug();
    }
    status_.vpadError = err;
    Post(kMsgVpad);
  });
}

void Controller::RefreshUsbIp() {
  auto c = win::DetectUsbIpClient();
  status_.usbipInstalled = c.installed;
  status_.usbipVersion = c.version;
  if (shell_) shell_->SetVirtualPadReady(c.installed);
  Changed();
}

void Controller::InstallUsbIp() {
  std::thread([this] {
    win::InstallUsbIpClient([this](const std::wstring& m) {
      status_.message = m;  // read on the UI thread at the next refresh
      Post(kMsgVpad);
    });
    Post(kMsgUsbIp);
  }).detach();
}

void Controller::PlaySfx(pad::Sfx s) {
  if (!settings_.sounds || !player_ || !dongle_ || !dongle_->session().active()) return;
  const char* name = nullptr;
  switch (s) {
    case pad::Sfx::Cursor: name = "SE_CMN_SELECT_CURSOR"; break;
    case pad::Sfx::Touch: name = "SE_CMN_SELECT_TOUCH"; break;
    case pad::Sfx::TouchCancel: name = "SE_CMN_UNSELECT"; break;
    case pad::Sfx::Decide: name = "SE_CMN_DECIDE"; break;
    case pad::Sfx::DecideApp: name = "SE_MEN_DECIDE_APP"; break;
    case pad::Sfx::Cancel: name = "SE_CMN_CANCEL"; break;
    case pad::Sfx::Error: name = "SE_CMN_ERROR"; break;
    case pad::Sfx::ToggleOn: name = "SE_CMN_CHECK_BTN"; break;
    case pad::Sfx::ToggleOff: name = "SE_CMN_CHECKOFF_BTN"; break;
    case pad::Sfx::Slider: name = "SE_MEN_RADIO_BTN"; break;
    case pad::Sfx::Popup: name = "SE_MEN_APPEAR_WINDOW"; break;
  }
  if (name) player_->Play(name);
}

void Controller::SetStatusMsg(const std::wstring& m) {
  status_.message = m;
  Changed();
}

void Controller::Changed() {
  if (onStatusChanged) onStatusChanged();
}

}  // namespace app
