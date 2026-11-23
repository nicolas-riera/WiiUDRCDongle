#include "win/camera_host.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <format>

#include "win/camera_decoder.h"
#include "win/virtual_camera.h"

namespace win {

CameraHost::CameraHost(Logger log) : log_(std::move(log)) {
  thread_ = std::thread([this] { Run(); });
}

CameraHost::~CameraHost() {
  {
    std::lock_guard l(mutex_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void CameraHost::SetPadPresent(bool present) {
  {
    std::lock_guard l(mutex_);
    wantPresent_ = present;
  }
  cv_.notify_all();
}

void CameraHost::PushFrame(const uint8_t* nv12, int width, int height) {
  std::lock_guard l(mutex_);  // (the camera is not removed meanwhile)
  if (auto* c = (VirtualCamera*)cam_.load()) c->PushFrame(nv12, width, height);
}

void CameraHost::PushPadFrame(std::vector<uint8_t> frame, bool idr) {
  {
    std::lock_guard l(mutex_);
    // Decoding late: drop what waits, and wait for the next key frame (the
    // following frames refer to the dropped ones).
    if (padFrames_.size() > 8) {
      padFrames_.clear();
      lost_ = true;
    }
    padFrames_.push_back({std::move(frame), idr, GetTickCount64()});
  }
  cv_.notify_all();
}

void CameraHost::Run() {
  SetThreadDescription(GetCurrentThread(), L"virtual-camera");
  VirtualCamera cam;
  cam.SetLogger(log_);
  const bool registered = cam.IsRegistered();
  if (!registered && log_) log_("virtual camera: WiiUDRCCamera.dll not registered (run once: WiiUDRCDongle --register-camera)");
  bool started = false;
  uint64_t absentSince = 0, lastTry = 0, lastPoll = 0;
  CameraDecoder dec(log_);
  std::vector<uint8_t> nv12, held, black;  // held: the last good picture
  int heldW = 0, heldH = 0;
  uint64_t lastPushed = 0;
  bool waitIdr = false;
  uint64_t waitSince = 0, askedAt = 0;
  // Statistics, logged every 30 s while an app uses the camera.
  uint64_t statsAt = GetTickCount64();
  int nFrames = 0, nShown = 0, nKeys = 0, nSkipped = 0, nFailed = 0, nHeld = 0;
  // Flicker: frame-to-frame change of the mean brightness (and the U / V
  // balance: white balance swings).
  int lastY = -1, nJumps = 0, maxJump = 0, minY = 255, maxY = 0, lastU = -1, lastV = -1, maxUvJump = 0;
  // The pad restarts its camera whenever its video decoder restarts (it
  // refused frames: after a radio drop), ~375 ms without frames, then a key
  // frame and pictures starting dark while its exposure comes back: the last
  // picture stays until their brightness settles (1.5 s at most).
  uint64_t lastArrival = 0, settleSince = 0, silence = 0;
  bool settling = false;
  int heldY = -1, steady = 0, settleFirstY = -1, lastSettleY = -1;
  for (;;) {
    bool present;
    std::deque<PadFrame> frames;
    {
      std::unique_lock l(mutex_);
      cv_.wait_for(l, std::chrono::milliseconds(started ? 100 : 500),
                   [&] { return stop_ || !padFrames_.empty(); });
      if (stop_) break;
      present = wantPresent_;
      frames.swap(padFrames_);
    }
    const uint64_t nowMs = GetTickCount64();
    if (lost_.exchange(false) && !waitIdr) {
      waitIdr = true;
      waitSince = askedAt = nowMs;
      if (onNeedKeyFrame) onNeedKeyFrame();
    }
    if (waitIdr && nowMs - askedAt > 1500) {
      // Still none: ask again; after 4 s decode on anyway (a damaged picture
      // that moves beats a still one).
      askedAt = nowMs;
      if (nowMs - waitSince > 4000) waitIdr = false;
      else if (onNeedKeyFrame) onNeedKeyFrame();
    }
    for (auto& f : frames) {
      ++nFrames;
      if (lastArrival && f.at - lastArrival >= 200 && heldY >= 0) {
        settling = true;
        settleSince = f.at;
        silence = f.at - lastArrival;
        steady = 0;
        settleFirstY = -1;
      }
      lastArrival = f.at;
      if (f.idr) {
        ++nKeys;
        if (log_) log_(std::format("camera: key frame ({} bytes)", f.data.size()));
      }
      if (waitIdr && !f.idr) {
        ++nSkipped;
        continue;
      }
      if (f.idr) waitIdr = false;
      int w = 0, h = 0;
      switch (dec.Decode(f.data, f.idr, nv12, w, h)) {
        case CameraDecoder::kPicture: {
          int my = -1;
          if (w > 0 && h > 0) {
            uint64_t sy = 0, su = 0, sv = 0;
            int ny = 0, nc = 0;
            for (int y = 0; y < h; y += 8)
              for (int x = 0; x < w; x += 8) sy += nv12[(size_t)y * w + x], ++ny;
            const uint8_t* uv = nv12.data() + (size_t)w * h;
            for (int y = 0; y < h / 2; y += 8)
              for (int x = 0; x < w; x += 16) su += uv[(size_t)y * w + x], sv += uv[(size_t)y * w + x + 1], ++nc;
            my = (int)(sy / ny);
            const int mu = (int)(su / nc), mv = (int)(sv / nc);
            if (lastY >= 0) {
              const int d = std::abs(my - lastY);
              if (d >= 6) ++nJumps;
              maxJump = std::max(maxJump, d);
              maxUvJump = std::max({maxUvJump, std::abs(mu - lastU), std::abs(mv - lastV)});
            }
            lastY = my, lastU = mu, lastV = mv;
            minY = std::min(minY, my), maxY = std::max(maxY, my);
          }
          // A camera starting: its first pictures are dark while its exposure
          // comes up; black until they are steady (1 s at most).
          if (heldY < 0 && !settling) {
            settling = true;
            settleSince = f.at;
            silence = 0;
            steady = 0;
            settleFirstY = -1;
          }
          if (settling) {
            const int prev = settleFirstY < 0 ? -1 : lastSettleY;
            if (settleFirstY < 0) settleFirstY = my;
            steady = prev >= 0 && std::abs(my - prev) <= 3 ? steady + 1 : 0;
            lastSettleY = my;
            const uint64_t held4 = f.at - settleSince;
            // (Steady and back near the old brightness; or 1.5 s: the scene
            // itself changed. Steady alone was not enough: after a restart the
            // exposure climbs back slowly, 72 -> 128 in small steps, 22:38.)
            if (heldY < 0 ? steady >= 3 || held4 > 1000 : (steady >= 3 && std::abs(my - heldY) <= 20) || held4 > 1500) {
              settling = false;
              if (log_ && heldY < 0)
                log_(std::format("camera: first picture shown after {} ms (brightness {} -> {})", held4, settleFirstY, my));
              else if (log_)
                log_(std::format("camera: restarted by the pad after {} ms without frames; last picture kept {} ms "
                                 "while its exposure settled (brightness {} -> {}, was {})",
                                 silence, held4, settleFirstY, my, heldY));
            } else {
              // Shown meanwhile: the last picture, at the pad's pace.
              if (started && !held.empty()) cam.PushFrame(held.data(), heldW, heldH);
              lastPushed = GetTickCount64();
              ++nHeld;
              break;
            }
          }
          ++nShown;
          heldY = my;
          held.swap(nv12);
          heldW = w, heldH = h;
          if (started) cam.PushFrame(held.data(), w, h, true);
          lastPushed = GetTickCount64();
          break;
        }
        case CameraDecoder::kNoPicture:
          break;
        case CameraDecoder::kFailed:
          // The decoder dropped it: what follows refers to it.
          ++nFailed;
          if (!f.idr && !waitIdr) {
            waitIdr = true;
            waitSince = askedAt = GetTickCount64();
            if (onNeedKeyFrame) onNeedKeyFrame();
          }
          break;
      }
    }
    // The pad pauses its camera now and then (and nothing comes while waiting
    // for a key frame): the webcam shows the last picture meanwhile rather
    // than its "no signal" pattern, as long as the pad is there.
    // Before the pad's first picture (an app just opened the camera): black,
    // not the webcam's "no signal" pattern.
    if (started && present && GetTickCount64() - lastPushed >= 100) {
      if (!held.empty()) {
        cam.PushFrame(held.data(), heldW, heldH);
        ++nHeld;
      } else {
        if (black.empty()) {
          black.assign((size_t)CameraDecoder::kWidth * CameraDecoder::kHeight * 3 / 2, 128);
          std::fill_n(black.begin(), (size_t)CameraDecoder::kWidth * CameraDecoder::kHeight, (uint8_t)16);
        }
        cam.PushFrame(black.data(), CameraDecoder::kWidth, CameraDecoder::kHeight);
      }
      lastPushed = GetTickCount64();
    }
    if (nowMs - statsAt >= 30000) {
      if (inUse_ && log_ && nFrames)
        log_(std::format("camera: {} frames in 30 s, {} shown, {} key frames, {} skipped waiting for one, {} decoder "
                         "failures, last picture repeated {} times; brightness {}..{}, {} jumps of 6+ (max {}), "
                         "colour step max {} (U {} V {})",
                         nFrames, nShown, nKeys, nSkipped, nFailed, nHeld, minY, maxY, nJumps, maxJump, maxUvJump, lastU,
                         lastV));
      statsAt = nowMs;
      nFrames = nShown = nKeys = nSkipped = nFailed = nHeld = 0;
      nJumps = maxJump = maxUvJump = 0, minY = 255, maxY = 0;
    }
    if (!present) held.clear(), heldY = -1, settling = false;
    const uint64_t now = GetTickCount64();
    if (present) absentSince = 0;
    else if (!absentSince) absentSince = now;
    if (registered && present && !started && now - lastTry > 30000) {
      lastTry = now;
      if (cam.Start()) {
        started = true;
        std::lock_guard l(mutex_);
        cam_ = &cam;
        if (log_) log_("virtual camera: \"Wii U GamePad\" present");
      }
    }
    if (started && !present && now - absentSince > 15000) {
      {
        std::lock_guard l(mutex_);
        cam_ = nullptr;
      }
      cam.Stop();
      started = false;
      lastTry = 0;
      if (log_) log_("virtual camera: removed (GamePad gone)");
    }
    if (now - lastPoll >= 500) {
      lastPoll = now;
      const bool use = started && cam.InUse();
      if (inUse_.exchange(use) != use) {
        if (log_) log_(use ? "virtual camera: an app uses the GamePad camera" : "virtual camera: no app uses the GamePad camera");
        // Black between uses: an app opening the camera then shows black
        // until the pad's first picture, not the previous use's last one
        // (shown flickering until the stream came, the user said). And
        // nothing decodes before the pad's first key frame.
        held.clear(), heldY = -1, settling = false;
        if (use) waitIdr = true, waitSince = askedAt = now;
        if (onUsage) onUsage(use);
      }
    }
  }
  {
    std::lock_guard l(mutex_);
    cam_ = nullptr;
  }
  if (started) cam.Stop();
}

}  // namespace win
