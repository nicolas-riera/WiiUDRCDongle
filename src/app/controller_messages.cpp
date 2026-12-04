// Window messages, timers, device notifications, diagnostics shell.
#include "app/controller_internal.h"

namespace app {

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
    case kMsgDongleLost: OnDongleLost((unsigned)w); break;
    case kMsgClosed:
      if (worker_.joinable()) worker_.join();
      status_.dongle = (DongleState)w;
      if (!emuPad_) status_.pad = PadState::Off;
      Changed();
      break;
    case kMsgPadUp: OnPadConnected(); break;
    case kMsgPadDown: OnPadDisconnected(); break;
    case kMsgPairing: {
      bool ok = w != 0;
      status_.pairingSymbols.clear();
      SetStatusMsg(ok ? L"Appairage réussi" : L"Appairage échoué");
      if (dongle_ && !emuPad_) {
        if (dongle_->StartNormal()) status_.pad = PadState::Waiting;
        else status_.pad = PadState::NotPaired;
      } else if (dongle_) {
        dongle_->StartNormal();
      }
      Changed();
      break;
    }
    case kMsgInput: DrainInputEvents(); break;
    case kMsgSpace:
      if (space_) {
        for (auto& [id, msg] : space_->TakeErrors()) {
          Log("space: " + usb::Narrow(msg));
          PlaySfx(pad::Sfx::Error);
          shell_->Notify(msg);
        }
      }
      if (shell_) shell_->SpaceChanged();
      // Closing, an app asks a question first: back on the pad for an answer.
      if (space_ && shell_)
        for (int id : space_->TakeAsks()) shell_->SpaceAsk(id);
      // Steam started after the controller was plugged, now joined: plugged
      // again, for Steam to open it through its hook.
      if (spaceActive_ && space_ && space_->SteamJoins() != steamJoinsSeen_) {
        steamJoinsSeen_ = space_->SteamJoins();
        if (vpadWanted_) {
          vpadReplug_ = true;
          SetVirtualPad(true);
        }
      }
      if (space_ && spaceAudio_) spaceAudio_->SetPrograms(space_->PadPrograms());
      Changed();
      break;
    case kMsgSpaceIcons:
      iconPosted_ = false;
      if (shell_) shell_->SpaceIconsReady();
      break;
    case kMsgSpaceCatalog: {
      std::lock_guard l(catalogMutex_);
      catalog_ = std::move(catalogLoaded_);
      Log(std::format("space: {} programs in the Start menu", catalog_.size()));
      if (shell_) shell_->SpaceChanged();
      break;
    }
    case kMsgPrivacy: {
      // The pad's microphone streams only while an app records it.
      // The pad's camera too, while an app uses the webcam.
      const bool rec = mic_ && mic_->inUse(), cam = cam_ && cam_->inUse();
      if (dongle_ && dongle_->session().active()) {
        dongle_->session().SetMicrophone(rec);
        dongle_->session().SetCamera(cam);
        if (cam != padCamOn_) {
          // The pad restarts its decoder 60-90 ms after the command (it asks
          // for an IDR then, with the console too): no video frame until it
          // asks (200 ms at most), then the IDR (see HoldWindow).
          padCamOn_ = cam;
          dongle_->video().HoldWindow(0, 200);
        }
      }
      // The camera indicator's animation once the video pause of the switch
      // is over (it played during the freeze and was missed).
      if (cam != camInUse_) SetTimer(hwnd_, kTimerPrivacy, 250, nullptr);
      else SetPrivacy(cam, rec);
      break;
    }
    case kMsgVolume:
      ApplyPcAudioRoute();
      break;
    case kMsgStick:
    {
      stickPosted_ = false;
      pad::Sticks st;
      {
        std::lock_guard sl(stickMutex_);
        st = sticks_;
      }
      if (shell_) shell_->OnSticks(st);
    }
      break;
    case kMsgAnimFrame:
      animPosted_ = false;
      if (shell_ && status_.pad == PadState::Connected) shell_->Tick();
      break;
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
      status_.vpadPlugged = Vpad() && Vpad()->plugged();
      Changed();
      break;
    case kMsgVdd:
      status_.vddBusy = false;
      status_.vddInstalled = win::vdd::Installed();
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
        // Diagnostics: DRC_BLACKOUT=1 cuts everything sent to the pad for 3 s every minute.
        static const bool blackout = [] {
          char v[8] = {};
          return GetEnvironmentVariableA("DRC_BLACKOUT", v, sizeof(v)) && v[0] == '1';
        }();
        static int ticks = 0;
        if (blackout && dongle_ && ++ticks % 12 == 6) {
          dongle_->session().blackoutUntilMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 3000;
          Log("diagnostics: 3 s blackout");
        }
        RefreshPadStatus();
        // Diagnostics: %APPDATA%/WiiUDRCDongle/diag-dup.txt holding a screen
        // index starts the duplication of that screen, without the pad.
        if (shell_) {
          auto dup = Settings::Dir() / L"diag-dup.txt";
          if (FILE* f = _wfopen(dup.c_str(), L"rb")) {
            int idx = 0;
            if (fscanf(f, "%d", &idx) != 1) idx = 0;
            fclose(f);
            DeleteFileW(dup.c_str());
            Log(std::format("diagnostics: duplicating screen {}", idx));
            shell_->DebugDuplicate(idx);
          }
        }
        // Diagnostics: diag-shell.txt, pad input played one step every 400 ms
        // (frame NAME: what the pad shows, an app of the Second espace too):
        // home, power, aod0 / aod1 (not saved), a, b, up, down, left, right,
        // tap X Y (pad pixels), snap NAME
        // (the pad's picture to NAME.png in the app folder), wait.
        if (shell_) {
          auto path = Settings::Dir() / L"diag-shell.txt";
          if (FILE* f = _wfopen(path.c_str(), L"rb")) {
            char tok[64];
            while (fscanf(f, "%63s", tok) == 1) diagShell_.push_back(tok);
            fclose(f);
            DeleteFileW(path.c_str());
            SetTimer(hwnd_, kTimerDiagShell, 400, nullptr);
          }
        }
        if (shell_) shell_->Tick();  // clock
      } else if (w == kTimerPrivacy) {
        KillTimer(hwnd_, kTimerPrivacy);
        SetPrivacy(cam_ && cam_->inUse(), mic_ && mic_->inUse());
      } else if (w == kTimerDiagShell) {
        if (diagShell_.empty() || !shell_) {
          KillTimer(hwnd_, kTimerDiagShell);
        } else {
          std::string c = diagShell_.front();
          diagShell_.pop_front();
          auto num = [&] {
            float v = 0;
            if (!diagShell_.empty()) v = (float)atof(diagShell_.front().c_str()), diagShell_.pop_front();
            return v;
          };
          Log("diagnostics: pad input " + c);
          if (c == "home") shell_->GoHome();
          else if (c == "power") shell_->ToggleSleep();          // POWER click
          else if (c == "cmd" && diagShell_.size() >= 3 && dongle_) {  // cmd SVC METH HEX|-
            std::string line = diagShell_[0] + " " + diagShell_[1] + " " + diagShell_[2];
            diagShell_.erase(diagShell_.begin(), diagShell_.begin() + 3);
            dongle_->session().DiagCommand(line);
          } else if (c == "blackout" && dongle_) {  // blackout MS: nothing sent (video, audio)
            dongle_->session().DiagCut((int)num(), false);
          } else if (c == "vcut" && dongle_) {  // vcut MS: video dropped
            dongle_->session().DiagCut((int)num(), true);
          } else if (c == "kick" && dongle_) {
            dongle_->session().KickPad();
          } else if (c == "idr" && dongle_) {
            dongle_->video().RequestIdr();
          } else if (c == "vreset" && dongle_) {  // video sequence back to 0, init flag
            dongle_->session().DiagResetVideo();
          }
          else if (c == "aod0" || c == "aod1") shell_->SetAod(c == "aod1");  // (not saved)
          else if (c == "a") shell_->OnButtons(drc::BTN_A, 0);
          else if (c == "b") shell_->OnButtons(drc::BTN_B, 0);
          else if (c == "up") shell_->OnButtons(drc::BTN_UP, 0);
          else if (c == "down") shell_->OnButtons(drc::BTN_DOWN, 0);
          else if (c == "left") shell_->OnButtons(drc::BTN_LEFT, 0);
          else if (c == "right") shell_->OnButtons(drc::BTN_RIGHT, 0);
          else if (c == "x") shell_->OnButtons(drc::BTN_X, 0);
          else if (c == "y") shell_->OnButtons(drc::BTN_Y, 0);
          else if (c == "plus") shell_->OnButtons(drc::BTN_PLUS, 0);
          else if (c == "kbd") shell_->ToggleKeyboard();  // the keyboard combination
          else if (c == "mode") shell_->DebugSetMode((pad::Mode)(int)num());  // mode N (pad::Mode)
          else if (c == "focus") shell_->DebugFocus((int)num());            // focus ID (pad/shell_internal.h)
          else if (c == "tap") {
            float x = num() / video::kWidth, y = num() / video::kHeight;
            shell_->OnTouch(true, x, y);
            shell_->OnTouch(false, x, y);
          } else if (c == "dtap") {  // dtap X Y: a double tap (80 ms apart)
            float x = num() / video::kWidth, y = num() / video::kHeight;
            for (int i = 0; i < 2; ++i) {
              shell_->OnTouch(true, x, y);
              Sleep(60);
              shell_->OnTouch(false, x, y);
              if (!i) Sleep(80);
            }
          } else if (c == "hold") {  // hold X Y MS: a finger kept still
            float x = num() / video::kWidth, y = num() / video::kHeight;
            int ms = (int)num();
            shell_->OnTouch(true, x, y);
            Sleep(std::clamp(ms, 0, 3000));
            shell_->OnTouch(false, x, y);
          } else if (c == "swipe") {  // swipe X1 Y1 X2 Y2: a finger dragged over 300 ms
            float x1 = num() / video::kWidth, y1 = num() / video::kHeight;
            float x2 = num() / video::kWidth, y2 = num() / video::kHeight;
            shell_->OnTouch(true, x1, y1);
            for (int i = 1; i <= 18; ++i) {
              Sleep(16);
              shell_->OnTouch(true, x1 + (x2 - x1) * i / 18, y1 + (y2 - y1) * i / 18);
            }
            Sleep(16);
            shell_->OnTouch(false, x2, y2);
          } else if (c == "uvc" && diagShell_.size() >= 2 && dongle_) {  // uvc INDEX HEXVALUE
            int idx = atoi(diagShell_[0].c_str()), val = (int)strtol(diagShell_[1].c_str(), nullptr, 16);
            diagShell_.erase(diagShell_.begin(), diagShell_.begin() + 2);
            dongle_->session().DiagUvc(idx, val);
          } else if ((c == "cam1" || c == "cam0") && dongle_) {  // camera on / off, frames dumped to cam.bin
            static FILE* camDump = nullptr;
            if (c == "cam1" && !camDump) {
              camDump = _wfopen((Settings::Dir() / L"cam.bin").c_str(), L"wb");
              dongle_->session().onCameraFrame = [this](const std::vector<uint8_t>& f, bool idr) {
                static int n = 0;
                if (n++ < 5) Log(std::format("camera: frame {} bytes, idr {}", f.size(), idr));
                uint32_t len = (uint32_t)f.size() | (idr ? 0x80000000u : 0);
                if (camDump) fwrite(&len, 4, 1, camDump), fwrite(f.data(), 1, f.size(), camDump), fflush(camDump);
              };
            }
            dongle_->session().SetCamera(c == "cam1");
          } else if (c == "launch" && !diagShell_.empty()) {  // launch NAME (Second espace; '_' for spaces)
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            std::replace(n.begin(), n.end(), '_', ' ');
            if (!shell_->DebugLaunch(Widen(n))) Log("diagnostics: no app named " + n);
          } else if (c == "close" && !diagShell_.empty() && space_) {  // close NAME (an open app of the Second espace)
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            std::replace(n.begin(), n.end(), '_', ' ');
            for (auto& a : space_->Apps())
              if (_wcsicmp(a.name.c_str(), Widen(n).c_str()) == 0) space_->Close(a.id);
          } else if (c == "frame" && !diagShell_.empty()) {  // what the pad shows (an app's picture too)
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            std::vector<uint8_t> f, bgra;
            {
              std::lock_guard l(frameMutex_);
              f = lastFrame_;
            }
            if (f.size() == video::kI420Size) {
              video::I420ToBgra(f.data(), bgra);
              ui::ComPtr<IWICBitmap> bmp;
              ui::Wic()->CreateBitmapFromMemory(video::kWidth, video::kHeight, GUID_WICPixelFormat32bppBGRA,
                                                video::kWidth * 4, (UINT)bgra.size(), bgra.data(), bmp.GetAddressOf());
              ui::ComPtr<IWICStream> st;
              ui::ComPtr<IWICBitmapEncoder> enc;
              ui::ComPtr<IWICBitmapFrameEncode> fr;
              std::wstring path = (Settings::Dir() / (Widen(n) + L".png")).wstring();
              if (bmp && SUCCEEDED(ui::Wic()->CreateStream(st.GetAddressOf())) &&
                  SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                  SUCCEEDED(ui::Wic()->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
                  SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
                  SUCCEEDED(enc->CreateNewFrame(fr.GetAddressOf(), nullptr)) && SUCCEEDED(fr->Initialize(nullptr))) {
                fr->WriteSource(bmp.Get(), nullptr);
                fr->Commit();
                enc->Commit();
              }
            }
          } else if (c == "snap" && !diagShell_.empty()) {
            std::string n = diagShell_.front();
            diagShell_.pop_front();
            shell_->SaveSnapshot((Settings::Dir() / (Widen(n) + L".png")).wstring());
          }
        }
      } else if (w == kTimerAnim) {
        // Diagnostics (--anim): keep the picture moving without touching the pad.
        static int f = 0;
        if (shell_ && dongle_ && status_.pad == PadState::Connected) {
          shell_->DebugFocus(f++ % 5);  // (silent: the pad may be next to someone)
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
            dongle_->video().tsShiftUs = st.lead;
            shell_->SetDebugLabel(std::format(L"{} · A+V +{} ms", stepIdx, st.lead / 1000));
            Log(std::format("diagnostic : étape {} vidéo {} audio +{} µs", stepIdx, st.vid, st.lead));
          }
        }
      } else if (w == kTimerVideoBar) {
        // The pad shows the stream: its decoder asked for a key frame (then
        // a moment for it to come and be shown), or 6 s at most. The
        // emulator shows it at once.
        const ULONGLONG now = GetTickCount64();
        const bool real = !emuPad_ && dongle_;
        if (real && !videoBarIdrAt_ && dongle_->session().idrRequests != videoBarIdrs_) videoBarIdrAt_ = now;
        const bool shown = real ? (videoBarIdrAt_ && now - videoBarIdrAt_ >= 400) || now - padConnectedAt_ >= 6000
                                : now - padConnectedAt_ >= 300;
        if (status_.pad != PadState::Connected) {
          KillTimer(hwnd_, kTimerVideoBar);
        } else if (shown) {
          KillTimer(hwnd_, kTimerVideoBar);
          Log(std::format("GamePad: stream shown {} ms after connecting", now - padConnectedAt_));
          shell_->VideoShowing();
        }
      } else if (w == kTimerWake) {
        // The pad may only listen now and then while off (and not at all for
        // a while after turning off): a burst every 500 ms for 60 s, until it
        // connects.
        if (status_.pad == PadState::Connected || !dongle_ || --wakeTries_ <= 0) {
          KillTimer(hwnd_, kTimerWake);
          if (status_.pad != PadState::Connected && wakeTries_ <= 0) Log("GamePad: no answer to the wake frames");
          wakeTries_ = 0;
          if (status_.pad != PadState::Connected) sleepOnConnect_ = false;
        } else {
          dongle_->WakePad();
        }
      } else if (w == kTimerHotplug) {
        KillTimer(hwnd_, kTimerHotplug);
        CheckDevicePresence();
      }
      break;
  }
}

// ------------------------------------------------------------------ dongle lifecycle

}  // namespace app
