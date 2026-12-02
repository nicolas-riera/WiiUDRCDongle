// Pad connection, emulator, pad status.
#include "app/controller_internal.h"

namespace app {

void Controller::OnPadConnected() {
  const bool real = dongle_ && dongle_->session().active();
  if (!real && !emuPad_) return;
  if (real && emuPad_) {  // the real pad takes over from the emulator
    emuPad_ = false;
    Log("emulator: the real GamePad connected, taking over");
  }
  ULONGLONG now = GetTickCount64();
  bool fresh = !everConnected_ || now - disconnectedAt_ > kFreshAfterMs;
  padConnectedAt_ = now;
  everConnected_ = true;
  status_.pad = PadState::Connected;
  LoadSounds();
  SetEvent(animWake_);  // (the UI clock may be needed again)
  {
    std::lock_guard l(inMutex_);
    prevHeld_ = 0;
    prevTouch_ = false;
    comboLatched_ = false;
    freshInput_ = true;
  }
  if (emuPad_) {
    status_.padMac = L"émulateur";
    RefreshPadStatus(false);
    displayOff_ = false;  // (a pad turned on has its LCD on)
    shell_->Start(fresh, lastMode_, sleepOnConnect_);
    sleepOnConnect_ = false;
    SetTimer(hwnd_, kTimerStatus, 5000, nullptr);
    videoBarIdrAt_ = 0;
    SetTimer(hwnd_, kTimerVideoBar, 100, nullptr);
    Log("emulator: fake GamePad connected");
    Changed();
    return;
  }
  const auto& mac = dongle_->pairing().pad;
  status_.padMac = Widen(net::MacStr(mac));
  // Generic 5/0x01 ("sensor bar", unverified) is not sent on connect: sending it
  // with 0 at every connection coincided with the pad speaker going silent.
  // GamePad audio: Wii U menu sounds + the PC sound in the duplication mode.
  dongle_->session().SetAudioSource([this](int16_t* o, size_t n) {
    bool any = false;
    {
      std::lock_guard sl(soundMutex_);
      any = player_ && player_->Pull(o, n);
    }
    if (!any) memset(o, 0, n * 4);
    if (pcAudio_ && duplicating_ && pcAudio_->MixInto(o, n)) any = true;
    if (spaceAudio_ && spaceAudio_->MixInto(o, n)) any = true;  // (the Second espace's programs)
    if (MixChime(o, n, !any)) any = true;
    // Asleep: the sound fades out over ~0.8 s (not cut at once), and back in
    // over ~0.1 s on waking.
    const float target = padAsleep_ ? 0.f : 1.f;
    if (padGain_ != target || target < 1.f) {
      const float step = (float)n / 48000.f / (padAsleep_ ? 0.8f : 0.1f);
      for (size_t i = 0; i < n; ++i) {
        padGain_ = padGain_ < target ? std::min(target, padGain_ + step / n) : std::max(target, padGain_ - step / n);
        o[2 * i] = (int16_t)(o[2 * i] * padGain_);
        o[2 * i + 1] = (int16_t)(o[2 * i + 1] * padGain_);
      }
      if (padGain_ <= 0.f) {
        memset(o, 0, n * 4);
        any = false;
        std::lock_guard sl(soundMutex_);
        if (player_) player_->StopAll();  // (nothing left ringing on waking)
      }
    }
    return any;
  });
  RefreshPadStatus();
  displayOff_ = false;  // (a pad turned on has its LCD on)
    shell_->Start(fresh, lastMode_, sleepOnConnect_);
  if (sleepOnConnect_) Log("GamePad: turned on with the PC, going to sleep");
  sleepOnConnect_ = false;
  wakeTries_ = 0;
  KillTimer(hwnd_, kTimerWake);
  SetTimer(hwnd_, kTimerStatus, 5000, nullptr);
  videoBarIdrs_ = dongle_->session().idrRequests;
  videoBarIdrAt_ = 0;
  SetTimer(hwnd_, kTimerVideoBar, 100, nullptr);
  dongle_->wifi().statusSampleEvery = 16;  // diagnostics: TX latency in the log
  // Diagnostics: the status of every data frame, so a frame lost on air (never
  // acked by the pad) is logged; stalls also start during still pictures.
  dongle_->wifi().statusAllData = true;
  if (animTest) {
    SetTimer(hwnd_, kTimerAnim, 250, nullptr);
    char v[8] = {};
    if (GetEnvironmentVariableA("DRC_MIC", v, sizeof(v)) && v[0] == '1')
      dongle_->session().SetMicrophone(true);  // diagnostics: mic packets carry the pad's TSF
  }
  // The pad's microphone, for Windows apps (VB-CABLE).
  if (mic_) {
    dongle_->session().onMic = [this](const int16_t* pcm, size_t n, int rate, bool) { mic_->Push(pcm, n, rate); };
    mic_->SetPadPresent(true);
    dongle_->session().SetMicrophone(mic_->inUse());
  }
  if (cam_) {
    dongle_->session().onCameraFrame = [this](const std::vector<uint8_t>& f, bool idr) { cam_->PushPadFrame(f, idr); };
    dongle_->session().onCameraFrameLost = [this] { cam_->PadFrameLost(); };
    cam_->SetPadPresent(true);
    padCamOn_ = cam_->inUse();
    dongle_->session().SetCamera(padCamOn_);
  }
  // Diagnostics: DRC_MIC_DUMP=path records the pad's microphone (raw s16), so
  // what the pad's speaker plays can be checked without a listener.
  {
    char v[260] = {};
    if (GetEnvironmentVariableA("DRC_MIC_DUMP", v, sizeof(v))) {
      static FILE* f = fopen(v, "wb");
      dongle_->session().onMic = [this](const int16_t* pcm, size_t n, int rate, bool mono) {
        static bool logged = false;
        if (!logged) Log(std::format("mic: first packet, {} samples, rate {}, mono {}", n, rate, mono));
        logged = true;
        if (f) fwrite(pcm, 2, n, f), fflush(f);
      };
      dongle_->session().SetMicrophone(true);
    }
  }
  Changed();
}

void Controller::OnPadDisconnected() {
  if (emuPad_ && !emuDisconnecting_) return;  // the real pad was not the connected one
  disconnectedAt_ = GetTickCount64();
  KillTimer(hwnd_, kTimerStatus);
  if (status_.pad == PadState::Connected) status_.pad = PadState::Waiting;
  status_.batteryPct = -1;
  status_.charging = status_.batteryFull = false;
  status_.batteryMinutes = status_.chargeMinutes = -1;
  battery_->Disconnected();
  if (mic_) mic_->SetPadPresent(false);
  if (cam_) cam_->SetPadPresent(false);
  StopDuplicate();
  shell_->Disconnected();
  // Nothing of the pad stays loaded or plugged while it is away: the virtual
  // controller is unplugged (plugged back when a mode runs again), the menu
  // sounds and the last pictures are freed.
  SetVirtualPad(false);
  if (space_) space_->SetPadFocus(false);  // (Steam's foreground is the PC's again)
  UnloadSounds();
  {
    std::lock_guard l(frameMutex_);
    std::vector<uint8_t>().swap(lastFrame_);
    std::vector<uint8_t>().swap(lastScreen_);
  }
  {
    std::lock_guard l(thumbMutex_);
    std::vector<std::vector<uint8_t>>().swap(thumbs_);
  }
  padAsleep_ = false;
  status_.rssi = 0;
  if (capture_) {
    capture_ = false;
    if (onComboCaptured) onComboCaptured(0);
  }
  if (!dongle_) status_.pad = PadState::Off;
  status_.batteryAlert = 0;
  Changed();
  // The real pad left while the emulator is open: the fake pad stands in.
  if (emu_ && emuPadOn_ && !emuPad_ && !emuDisconnecting_) {
    emuPad_ = true;
    OnPadConnected();
  }
  // Right after a reconnection forced by the streamer, the pad sometimes
  // turns itself off instead of coming back: turn it on again (harmless if
  // it is only looking for us).
  if (dongle_ && dongle_->video().lastKickMs_ && GetTickCount64() - dongle_->video().lastKickMs_ < 15000) {
    Log("GamePad: left right after a forced reconnection, turning it on again");
    WakePad();
  } else if (dongle_ && wakeAskedAt_ && disconnectedAt_ - wakeAskedAt_ < 90000 &&
             disconnectedAt_ - padConnectedAt_ < 3000 && !wakeRetried_) {
    // Turned on from here, it connected and left within a second (2026-11-23
    // 17:59:33, then ~20 clicks got no answer): once more, by itself.
    Log("GamePad: left right after being turned on, turning it on again");
    WakePad();
    wakeRetried_ = true;
  }
}

void Controller::SetEmulator(bool on) {
  if (on == emu_) return;
  emu_ = on;
  Log(on ? "emulator: opened" : "emulator: closed");
  SetEmulatedPadOn(on);
}

void Controller::SetEmulatedPadOn(bool on) {
  emuPadOn_ = on && emu_;
  if (emuPadOn_ && !emuPad_ && status_.pad != PadState::Connected) {
    emuPad_ = true;
    OnPadConnected();
  } else if (!emuPadOn_ && emuPad_) {
    emuDisconnecting_ = true;
    OnPadDisconnected();
    emuDisconnecting_ = false;
    emuPad_ = false;
    if (dongle_) status_.pad = dongle_->hasPairing() ? PadState::Waiting : PadState::NotPaired;
    Log("emulator: fake GamePad off");
    Changed();
  }
}

void Controller::SetPrivacy(bool camera, bool mic) {
  camInUse_ = camera;
  micInUse_ = mic;
  Log(std::format("privacy indicators: camera {}, microphone {}", camera, mic));
  if (shell_) shell_->SetPrivacy(camera, mic);
}

void Controller::SetEmulatorPower(const EmuPower& p) {
  emuPower_ = p;
  if (emuPad_) RefreshPadStatus(false);
}

bool Controller::PullEmulatorAudio(int16_t* stereo, size_t frames) {
  if (!emuPad_) return false;
  bool any = false;
  {
    std::lock_guard sl(soundMutex_);
    any = player_ && player_->Pull(stereo, frames);
  }
  if (MixChime(stereo, frames, !any)) any = true;
  return any;
}

void Controller::RefreshPadStatus(bool periodic) {
  if (!dongle_ && !emuPad_) return;
  int rssi = emuPad_ ? -48 : dongle_->ap().StationRssi();
  status_.rssi = rssi;
  status_.signalPct = rssi ? std::clamp(2 * (rssi + 100), 0, 100) : 0;
  if (emuPad_) {  // the emulator's battery (the real pad's history stays untouched)
    status_.charging = emuPower_.charging && !emuPower_.full;
    status_.batteryFull = emuPower_.full;
    status_.batteryPct = status_.charging ? -1 : emuPower_.full ? 100 : emuPower_.pct;
    status_.batteryMinutes = status_.charging || emuPower_.full ? -1 : emuPower_.pct * 270 / 100;
    status_.chargeMinutes = status_.charging ? (100 - emuPower_.pct) * 150 / 100 : -1;
    status_.batteryAlert = emuPower_.charging || emuPower_.full ? 0 : emuPower_.pct <= 5 ? 2 : emuPower_.pct <= 15 ? 1 : 0;
  } else {
    // What the pad is doing, for the drain model.
    PadLoad load;
    load.backlight = displayOff_ ? 0 : std::clamp(backlight_.load(), 1, 5);
    load.camera = padCamOn_;
    if (dongle_) {
      load.vibrationS = dongle_->session().vibrationUs / 1e6;
      load.speakerS = dongle_->session().speakerUs / 1e6;
    }
    load.volume = padVolume_ >= 0 ? std::clamp(padVolume_ / 255.0, 0.0, 1.0) : 1;
    BatteryView bv = battery_->Update(batteryLevel_, batteryRaw_, power_, load);
    status_.charging = bv.state == PowerState::Charging;
    status_.batteryFull = bv.state == PowerState::Full;
    padPlugged_ = status_.charging || status_.batteryFull;
    status_.batteryPct = bv.pct;
    status_.batteryMinutes = bv.minutesLeft;
    status_.chargeMinutes = bv.minutesToFull;
    // The pad's own states: 3 low (red LED), 2 very low (LED blinking).
    int lvl = batteryLevel_;
    status_.batteryAlert = status_.charging || status_.batteryFull ? 0 : lvl == 2 ? 2 : lvl == 3 ? 1 : 0;
  }
  if (pro_) pro_->SetBattery(status_.batteryPct, status_.charging, status_.batteryFull);
  if (periodic && shell_) {
    static uint64_t r0 = 0, u0 = 0, b0 = 0, c0 = 0;
    uint64_t n = shell_->renders - r0;
    if (n)
      Log(std::format("interface: {} renders, draw {} us, of which background {} us, I420 {} us (average)", n,
                      (shell_->renderUs - u0) / n, (shell_->bgUs - b0) / n, (shell_->convertUs - c0) / n));
    r0 = shell_->renders, u0 = shell_->renderUs, b0 = shell_->bgUs, c0 = shell_->convertUs;
  }
  if (periodic && !emuPad_) {
    Log(std::format("GamePad : batterie niveau {} brut {} alim 0x{:02x} -> {} %, rssi {}, volume {}", (int)batteryLevel_,
                    (int)batteryRaw_, (int)power_, status_.batteryPct, rssi, padVolume_.load()));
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
    uint64_t bytes = v.bytesSent - lastStreamBytes_;
    lastStreamBytes_ = v.bytesSent;
    if (const uint64_t lost = dongle_->session().cameraFramesLost.exchange(0),
                       late = dongle_->session().cameraPacketsLate.exchange(0);
        lost || late)
      Log(std::format("camera: {} frames lost on the way (a packet missing), {} packets came out of order", lost, late));
    Log(std::format("flux : débit {} kbit/s, image max {} o, tranche max {} o", bytes * 8 / 5000,
                    v.maxFrameBytes.exchange(0), v.maxChunkBytes.exchange(0)));
    Log(std::format("flux : {} envoyées, {} encodées, {} IDR ({} ignorées), {} demandes IDR, encodage max {} µs, "
                    "envoi max {} µs, audio {} paquets dont {} avec du son (crête {}, horloge PC {:+} ppm), statuts TX{}",
                    now.sent - lastStream_.sent, now.encoded - lastStream_.encoded, now.idrs - lastStream_.idrs,
                    now.dropped - lastStream_.dropped, now.req - lastStream_.req, v.maxEncodeUs.exchange(0), v.maxSendUs.exchange(0),
                    now.audio - lastStream_.audio, se.audioSoundPackets - lastSoundPackets_, se.audioPeak.exchange(0), se.audioClockPpm.load(), tx));
    lastSoundPackets_ = se.audioSoundPackets;
    lastStream_ = now;
    Log(std::format("stream: encoder entry QP {}, {} macroblocks refining, {} refined, {} skip frames reused, IDR budget {} B/chunk, {} stream resets, {} forced reconnections, video TID {}, on-time budget {} %, rate budget {} %, max packet lag {} us, stamp error max {} us, {} stamp jumps, TSF offset step max {} us, {} frames skipped (radio backlog), link budget {} %, encoder effort level {}, CPU budget {} %",
                    v.lastQpEntry.load(), v.pendingMbs.load(), v.refinedMbs.load(), v.skipFrames.load(), v.idrChunkBytes.load(),
                    v.streamResets.load(), v.padKicks.load(), dongle_->session().VideoTid(), v.onTimeScalePct.load(), v.rateScalePct.load(), v.maxLagUs.exchange(0), v.maxTsErrUs.exchange(0), v.tsReanchors.load(),
                    dongle_->ap().tsfStepMaxUs.exchange(0), v.congestionSkips.load(), v.linkScalePct.load(), v.encSpeed.load(), v.loadScalePct.load()));
    Log("stream: motion: " + video::TakeMvStats());
    if (int64_t n = v.ageCount.exchange(0)) {
      // PC side of the latency: a new picture waits for its tick, is encoded,
      // and its last chunk leaves at tick + 14.1 ms (3 ms + 4 chunk slots).
      int64_t age = v.ageSumUs.exchange(0) / n, enc = v.encSumUs.exchange(0) / n;
      Log(std::format("latency: {} new pictures, wait for the tick avg {} us max {} us, tick -> encoded avg {} us, last chunk out at tick + 14.1 ms",
                      n, age, v.ageMaxUs.exchange(0), enc));
    }
    Log(std::format("interface : mode {}, animation {}, {} rendus{}{}, idle {} s (last: {})", (int)shell_->mode(),
                    shell_->animating() ? "oui" : "non", shell_->renders - lastRenders_,
                    shell_->asleep() ? ", asleep" : "", shell_->screenShown ? ", duplicated screen shown" : "",
                    shell_->IdleMs() / 1000, shell_->lastActivityWhy()));
    lastRenders_ = shell_->renders;
    auto lat = dongle_->wifi().TakeTxLatency();
    std::string rate;
    int prob = -1;
    uint8_t sta = dongle_->ap().StationIndex();  // (a new index at every association)
    if (sta == 0xFF || !dongle_->wifi().RateInfo(sta, &rate, &prob)) rate = "?";
    if (const auto pc = dongle_->session().padClock.Get(30); pc.ok)
      Log(std::format("pad clock: a report every {:.3f} us ({:+.1f} ppm vs 3 per 59.94 Hz frame), {} reports in {:.0f} s",
                      pc.periodUs, (pc.periodUs * 3 / (1e6 * 1001 / 60000) - 1) * 1e6, pc.count, pc.spanS));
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
  ps.batteryFull = status_.batteryFull;
  ps.batteryMinutes = status_.batteryMinutes;
  ps.chargeMinutes = status_.chargeMinutes;
  ps.batteryAlert = status_.batteryAlert;
  shell_->SetStatus(ps);
  Changed();
}

}  // namespace app
