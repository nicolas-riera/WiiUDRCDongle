#include "app/controller.h"

#include "aic/aic_usb.h"
#include "drc/input.h"
#include "net/crypto.h"
#include "usb/devenum.h"
#include "usb/driver_setup.h"

#include <lmcons.h>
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
constexpr UINT_PTR kTimerShell = 1, kTimerStatus = 2, kTimerHotplug = 3;
constexpr ULONGLONG kFreshAfterMs = 5 * 60 * 1000;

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

std::wstring UserName() {
  wchar_t b[UNLEN + 1];
  DWORD n = UNLEN + 1;
  return GetUserNameW(b, &n) ? b : L"";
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

void Controller::Start() {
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
  h.wakeIn = [this](int ms) { SetTimer(hwnd_, kTimerShell, std::max(ms, 10), nullptr); };
  h.modeChanged = [this](pad::Mode m) {
    padMode_ = (int)m;
    if (m != pad::Mode::Settings) lastMode_ = m;
  };
  shell_ = std::make_unique<pad::Shell>(std::move(h));
  shell_->SetBrightness(settings_.brightness);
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
    case WM_TIMER:
      if (w == kTimerShell) {
        KillTimer(hwnd_, kTimerShell);
        if (shell_) shell_->Tick();
      } else if (w == kTimerStatus) {
        RefreshPadStatus();
        if (shell_) shell_->Tick();  // clock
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

void Controller::RefreshPadStatus() {
  if (!dongle_) return;
  int rssi = dongle_->ap().StationRssi();
  status_.rssi = rssi;
  status_.signalPct = rssi ? std::clamp(2 * (rssi + 100), 0, 100) : 0;
  status_.charging = (power_ & drc::PWR_CHARGING) != 0 || batteryLevel_ == 0;
  status_.batteryPct = BatteryPct(batteryLevel_);
  pad::Status ps;
  ps.userName = UserName();
  static std::wstring pic = UserPicture();
  ps.userPicture = pic;
  ps.pcName = ComputerName();
  ps.signalBars = !rssi ? 0 : rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : rssi > -85 ? 1 : 0;
  ps.batteryPct = status_.batteryPct;
  ps.charging = status_.charging;
  shell_->SetStatus(ps);
  Changed();
}

void Controller::OnInput(const drc::InputState& s) {
  batteryLevel_ = s.batteryLevel;
  power_ = s.power;
  uint32_t held = s.buttons;
  InputEvent ev{};
  bool post = false;
  {
    std::lock_guard l(inMutex_);
    uint32_t pressed = held & ~prevHeld_;
    if (capture_) {
      // Combination capture: collect everything held until all is released.
      if (held) captureUnion_ |= held;
      if (held != prevHeld_) {
        ev = {0, held, false, 0, 0, false};
        inEvents_.push_back(ev);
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
        ev = {0x80000000u, held, false, 0, 0, false};  // home request
        inEvents_.push_back(ev);
        post = true;
      } else if (comboLatched_ && !(held & combo)) {
        comboLatched_ = false;
      }
      bool menuish = padMode_ != (int)pad::Mode::Controller;
      if (menuish) {
        bool touchChanged = s.touched != prevTouch_ ||
                            (s.touched && (std::abs(s.touchX - prevTx_) > 0.006f || std::abs(s.touchY - prevTy_) > 0.01f));
        if ((pressed && !comboLatched_) || touchChanged) {
          inEvents_.push_back({comboLatched_ ? 0 : pressed, held, s.touched, s.touchX, s.touchY, touchChanged});
          post = true;
        }
        if (touchChanged) {
          prevTx_ = s.touchX;
          prevTy_ = s.touchY;
        }
      }
      // TODO: virtual controller output (buttons minus the latched combo).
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
    if (e.pressed == 0x80000000u) {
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

void Controller::PlaySfx(pad::Sfx) {
  // Sounds come with the Wii U sound archive loader.
}

void Controller::SetStatusMsg(const std::wstring& m) {
  status_.message = m;
  Changed();
}

void Controller::Changed() {
  if (onStatusChanged) onStatusChanged();
}

}  // namespace app
