// Dongle: opening, closing, waking the pad, power events.
#include "app/controller_internal.h"

namespace app {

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
  const unsigned gen = ++dongleGen_;
  worker_ = std::thread([this, gen] {
    auto d = std::make_unique<core::Dongle>([this](const std::string& s) { Log(s); });
    d->onDeviceLost = [this, gen] { Post(kMsgDongleLost, gen); };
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
  if (!emuPad_)  // (the emulator's fake pad stays connected)
    status_.pad = dongle_->hasPairing() ? PadState::Waiting : PadState::NotPaired;
  status_.message.clear();
  Changed();
  MaybeWakeAtStart();
}

// Once the dongle is up: turn the pad back on after a restart made from it
// (or by Windows while it was on), or at every app start if the setting asks
// (then it goes straight to sleep: it was turned on with the PC).
void Controller::MaybeWakeAtStart() {
  if (wakeWhenReady_) {
    wakeWhenReady_ = false;
    WakePad();
    return;
  }
  if (startChecked_) return;
  startChecked_ = true;
  auto flag = Settings::Dir() / L"wake-after-restart";
  std::error_code ec;
  if (std::filesystem::exists(flag, ec)) {
    auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(flag, ec);
    std::filesystem::remove(flag, ec);
    if (age < std::chrono::minutes(15)) {
      Log("GamePad: turning back on after the PC restart");
      WakePad();
      return;
    }
  }
  if (settings_.wakeOnStart) {
    Log("GamePad: turning on with the app (setting)");
    WakePad();
    if (wakeTries_) sleepOnConnect_ = true;
  }
}

void Controller::TurnPadOff() {
  if (!PadConnected()) return;
  Log("GamePad: turning off (asked from the PC)");
  if (shell_ && (!shell_->asleep() || settings_.aod)) shell_->FadeToBlack(450);
  DoPowerAction(pad::PowerAction::PadOff);
}

void Controller::SetWakeOnStart(bool on) {
  settings_.wakeOnStart = on;
  settings_.Save();
}

void Controller::PadOffForPc(bool wakeAfter) {
  const bool real = status_.pad == PadState::Connected && !emuPad_ && dongle_ && dongle_->session().active();
  std::error_code ec;
  auto flag = Settings::Dir() / L"wake-after-restart";
  if (wakeAfter && real) {
    FILE* f = _wfopen(flag.c_str(), L"wb");
    if (f) fclose(f);
  } else {
    std::filesystem::remove(flag, ec);
  }
  if (!real) return;
  Log("GamePad: fading out and turning off (PC power)");
  shell_->FadeToBlack(450);
  if (displayOff_) dongle_->session().SetDisplay(true);  // (like Padcon: LCD back on before the shutdown)
  dongle_->session().PowerOff();
  Sleep(150);  // let the command go out
}

void Controller::OnSystemSuspend() {
  if (status_.pad == PadState::Connected && !emuPad_) padWasOn_ = true;
  PadOffForPc(false);
  // The chip does not keep its state through sleep / hibernation (it comes
  // back running its boot ROM, firmware and access point gone, while the old
  // handle still accepts transfers): close it now, start it again at resume.
  if (dongle_) {
    Log("Windows going to sleep: dongle closed");
    CloseDongle(DongleState::Starting);
    if (worker_.joinable()) worker_.join();
  }
}

void Controller::OnSystemResume() {
  Log("Windows back from sleep: starting the dongle again");
  if (dongle_) {  // (the suspend notice was missed)
    CloseDongle(DongleState::Starting);
    if (worker_.joinable()) worker_.join();
  }
  if (padWasOn_) wakeWhenReady_ = true;  // (MaybeWakeAtStart, once it is up)
  padWasOn_ = false;
  // Through the hotplug path: the dongle may not be enumerated yet.
  SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
}

void Controller::SetPcLocked(bool locked) {
  if (locked == pcLocked_) return;
  pcLocked_ = locked;
  Log(locked ? "PC locked: the GamePad is kept asleep until it is unlocked" : "PC unlocked");
  if (shell_) shell_->SetPcLocked(locked);
}

void Controller::CloseDongle(DongleState next) {
  if (!dongle_) {
    status_.dongle = next;
    if (!emuPad_) status_.pad = PadState::Off;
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
  if (!emuPad_) {
    status_.pad = PadState::Off;
    status_.padMac.clear();
  }
  Changed();
}

void Controller::CheckDevicePresence() {
  if (busy_) {
    SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
    return;
  }
  const bool present = usb::DonglePresent();
  // Open, the dongle runs its firmware: anything else (gone, or back in
  // storage mode after being unplugged and plugged in again between two
  // checks) means the one we hold is dead.
  if (dongle_ && (!present || !usb::DongleRunning())) {
    Log(present ? "dongle: plugged in again (its firmware is gone), starting it again" : "dongle: unplugged");
    DongleGone(present);
  } else if (!dongle_ && settings_.enabled) {
    TryOpen();
  }
}

// The dongle we hold is dead: close it, and start it again if it is there
// (or once it is plugged in: the device notifications).
void Controller::DongleGone(bool present) {
  CloseDongle(present ? DongleState::Starting : DongleState::Absent);
  SetTimer(hwnd_, kTimerHotplug, 1500, nullptr);
}

void Controller::OnDongleLost(unsigned gen) {
  if (!dongle_ || gen != dongleGen_) return;  // (closed already, or an older one)
  Log("dongle: stopped answering (USB errors), closing it");
  DongleGone(usb::DonglePresent());
}

bool Controller::CanWakeRealPad() const {
  return dongle_ && status_.dongle == DongleState::Ready && status_.pad == PadState::Waiting && dongle_->canWake();
}

bool Controller::CanWakePad() const {
  // The real pad first; the emulator's only when the real one can't be woken.
  return CanWakeRealPad() || (emu_ && !emuPadOn_ && status_.pad != PadState::Connected);
}

void Controller::WakePad() {
  if (!CanWakeRealPad() && emu_ && !emuPadOn_ && status_.pad != PadState::Connected) {
    Log("emulator: GamePad turned on");
    SetEmulatedPadOn(true);
    return;
  }
  if (!CanWakeRealPad()) {
    Log("GamePad: cannot send the wake frame now (dongle not ready, pad connected, or no wake info yet)");
    return;
  }
  Log("GamePad: turning on (wake frames)");
  dongle_->WakePad();
  wakeTries_ = 120;
  wakeAskedAt_ = GetTickCount64();
  wakeRetried_ = false;  // (a new request: one automatic retry again)
  SetTimer(hwnd_, kTimerWake, 500, nullptr);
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
    if (space_ && space_->Any()) {  // (the connection off: the pad's apps are closed)
      Log("space: connection disabled, closing its apps");
      space_->CloseAll(false);
    }
  }
  Changed();
}

// ------------------------------------------------------------------ GamePad

}  // namespace app
