// Settings window actions: pairing, combo, driver, virtual controller, power.
#include "app/controller_internal.h"

namespace app {

void Controller::SetThumbsLive(bool on) {
  if (!on) {
    if (thumbThread_.joinable()) {
      SetEvent(thumbStop_);
      thumbThread_.join();  // at most one capture round (a few ms)
    }
    std::lock_guard l(thumbMutex_);
    std::vector<std::vector<uint8_t>>().swap(thumbs_);
    return;
  }
  if (thumbThread_.joinable()) return;
  if (!thumbStop_) thumbStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ResetEvent(thumbStop_);
  thumbThread_ = std::thread([this, mons = monitors_] {
    SetThreadDescription(GetCurrentThread(), L"screen-thumbnails");
    do {
      std::vector<std::vector<uint8_t>> th(mons.size());
      for (size_t i = 0; i < mons.size(); ++i)
        win::MonitorThumbnail(mons[i], pad::ScreenChoice::kThumbW, pad::ScreenChoice::kThumbH, th[i]);
      std::lock_guard l(thumbMutex_);
      thumbs_ = std::move(th);
      ++thumbSeq_;
    } while (WaitForSingleObject(thumbStop_, 100) == WAIT_TIMEOUT);
  });
}

bool Controller::LastFrame(std::vector<uint8_t>& i420, uint64_t& seq) {
  std::lock_guard l(frameMutex_);
  if (frameSeq_ == seq || lastFrame_.empty()) return false;
  i420 = lastFrame_;
  seq = frameSeq_;
  return true;
}

DiagSnapshot Controller::Diag(bool rate) {
  DiagSnapshot d;
  d.tickMs = GetTickCount64();
  if (!dongle_ || status_.dongle != DongleState::Ready) return d;
  auto Wide = [](const std::string& s) { return std::wstring(s.begin(), s.end()); };
  d.dongleOpen = true;
  auto& w = dongle_->wifi();
  d.firmware = Wide(w.firmwareVersion());
  d.mac = Wide(net::MacStr(w.mac()));
  d.has5g = w.has5GHz();
  d.channel = dongle_->ap().settings().channel;
  d.ssid = Wide(dongle_->ap().settings().ssid);
  d.usbTx = w.usbTxBytes;
  d.usbRx = w.usbRxBytes;
  auto lat = w.TxLatencyTotal();
  d.txCount = lat.count;
  d.txSumUs = lat.sumUs;
  d.txMaxUs = lat.maxUs;
  d.txNotAcked = lat.notAcked;
  d.padConnected = status_.pad == PadState::Connected;
  if (d.padConnected) {
    d.padMac = status_.padMac;
    d.rssi = status_.rssi;
    d.batteryLevel = batteryLevel_;
    d.batteryRaw = batteryRaw_;
    d.power = power_;
    if (rate) {
      std::string r;
      if (uint8_t sta = dongle_->ap().StationIndex(); sta != 0xFF && w.RateInfo(sta, &r, &d.rateSuccess)) d.rate = Wide(r);
    }
  }
  auto& v = dongle_->video();
  auto& se = dongle_->session();
  d.vSent = v.sent;
  d.vEncoded = v.encoded;
  d.vIdrs = v.idrs;
  d.vIdrsDropped = v.idrsDropped;
  d.idrRequests = se.idrRequests;
  d.vBytes = v.bytesSent;
  d.audioPackets = se.audioPackets;
  d.lastEncodeUs = v.lastEncodeUs;
  d.lastFrameBytes = v.lastFrameBytes;
  d.clockPpm = se.audioClockPpm;
  return d;
}

void Controller::DoPowerAction(pad::PowerAction a) {
  wakeAskedAt_ = 0;  // (turned off on purpose: no automatic turn-on retry)
  if (emuPad_) {
    static const wchar_t* kSim[] = {L"", L"extinction", L"redémarrage", L"veille", L"veille prolongée",
                                    L"redémarrage (sans le GamePad)"};
    if (a == pad::PowerAction::PadOff) {
      Log("emulator: GamePad turned off");
      SetEmulatedPadOn(false);
    } else {
      Log("emulator: PC power action simulated");
      shell_->Notify(std::wstring(L"Émulateur : ") + kSim[(int)a] + L" du PC simulée");
    }
    return;
  }
  if (a == pad::PowerAction::PadOff) {
    Log("GamePad : extinction demandée");
    if (dongle_ && dongle_->session().active()) {
      if (displayOff_) dongle_->session().SetDisplay(true);  // (like Padcon: LCD back on before the shutdown)
      dongle_->session().PowerOff();
    }
    return;
  }
  static const char* kNames[] = {"", "extinction", "redémarrage", "veille", "veille prolongée", "redémarrage"};
  Log(std::format("PC : {} demandée depuis le GamePad", kNames[(int)a]));
  // The pad fades out and turns off first; after a restart (unless asked
  // not to) it comes back on with the app.
  PadOffForPc(a == pad::PowerAction::PcRestart);
  if (a == pad::PowerAction::PcSleep || a == pad::PowerAction::PcHibernate) padWasOn_ = true;
  if (a == pad::PowerAction::PcRestartNoWake) a = pad::PowerAction::PcRestart;
  // Leave time for the confirmation sound, then act (needs the shutdown privilege).
  std::thread([a] {
    Sleep(200);
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
      TOKEN_PRIVILEGES tp{1};
      LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid);
      tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
      AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
      CloseHandle(tok);
    }
    constexpr DWORD kReason = SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;
    switch (a) {
      case pad::PowerAction::PcShutdown: InitiateShutdownW(nullptr, nullptr, 0, SHUTDOWN_POWEROFF | SHUTDOWN_HYBRID, kReason); break;
      case pad::PowerAction::PcRestart: InitiateShutdownW(nullptr, nullptr, 0, SHUTDOWN_RESTART, kReason); break;
      case pad::PowerAction::PcSleep: SetSuspendState(FALSE, FALSE, FALSE); break;
      case pad::PowerAction::PcHibernate: SetSuspendState(TRUE, FALSE, FALSE); break;
      default: break;
    }
  }).detach();
}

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
  // Never waits here (UI thread): usbip attach can take seconds, and once
  // hung forever, freezing the whole app. One worker applies the latest wish;
  // a call while it runs only updates the wish.
  vpadWanted_ = on;
  if (vpadBusy_.exchange(true)) return;
  if (vpadThread_.joinable()) vpadThread_.join();  // already finished (not busy)
  vpadThread_ = std::thread([this] {
    for (;;) {
      bool want = vpadWanted_;
      std::wstring err;
      if (want) {
        // Second espace: Steam joined before Steam sees the controller.
        if (spaceActive_ && space_) space_->PrepareController();
        // (the other kind, chosen meanwhile: unplugged first)
        win::VirtualPad* vp = Vpad();
        win::VirtualPad* other = vp == pro_.get() ? static_cast<win::VirtualPad*>(x360_.get()) : pro_.get();
        if (other->plugged()) {
          other->Unplug();
          Log("manette virtuelle débranchée (l'autre type est choisi)");
        }
        if (vpadReplug_.exchange(false) && vp->plugged()) {
          vp->Unplug();
          Log("manette virtuelle débranchée (pour Steam)");
        }
        if (!vp->plugged()) {
          if (!vp->Plug(&err)) Log("manette virtuelle : " + usb::Narrow(err));
          else Log(vp == x360_.get() ? "manette virtuelle branchée (Xbox 360)" : "manette virtuelle branchée (Switch Pro)");
        }
      } else {
        pro_->Unplug();
        x360_->Unplug();
      }
      status_.vpadError = err;
      Post(kMsgVpad);
      if (want != vpadWanted_) continue;  // changed meanwhile
      vpadBusy_ = false;
      // A wish that arrived between the check and the flag is ours to apply.
      if (want == vpadWanted_ || vpadBusy_.exchange(true)) break;
    }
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

// Second écran's driver: downloaded and checked here, installed by an
// elevated run of the app (UAC). Windows turns a new monitor on at once:
// turned off again (the mode turns it on when it runs).
void Controller::InstallVdd(bool install) {
  if (status_.vddBusy) return;
  status_.vddBusy = true;
  Changed();
  std::thread([this, install] {
    std::wstring msg;
    if (install) {
      std::wstring dir;
      msg = win::vdd::Download(&dir);
      if (msg.empty()) {
        const int rc = usb::RunElevated(L"--install-vdd \"" + dir + L"\"");
        // Windows turns the new monitor on by itself, a few seconds later:
        // off again once it has.
        for (int i = 0; i < 40 && rc == 0 && !win::vdd::Active(); ++i) Sleep(250);
        Sleep(500);
        const std::wstring off = win::vdd::SetActive(false);
        if (!off.empty()) Log("second screen: after the install: " + usb::Narrow(off));
        msg = rc == 0 ? L"Pilote d'écran virtuel installé" : rc < 0 ? L"Installation annulée"
                                                              : L"Échec de l'installation (" + std::to_wstring(rc) + L")";
        Log(std::format("second screen: driver install -> {}", rc));
      }
    } else {
      win::vdd::SetActive(false);
      const int rc = usb::RunElevated(L"--uninstall-vdd");
      msg = rc == 0 ? L"Pilote d'écran virtuel désinstallé" : rc < 0 ? L"Désinstallation annulée"
                                                               : L"Échec de la désinstallation (" + std::to_wstring(rc) + L")";
      Log(std::format("second screen: driver removal -> {}", rc));
    }
    status_.message = msg;  // (read on the UI thread at the next refresh)
    Post(kMsgVdd);
  }).detach();
}

void Controller::SetStatusMsg(const std::wstring& m) {
  status_.message = m;
  Changed();
}

void Controller::Changed() {
  if (onStatusChanged) onStatusChanged();
}

// ------------------------------------------------------------------ Second espace

}  // namespace app
