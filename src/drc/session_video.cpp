// GamePad session: video pacing and packets, uplink, the pad's video replies.
#include "drc/session_internal.h"

namespace drc {

// ------------------------------------------------------------------ video

uint64_t Session::TsfAtQpc(int64_t qpc) const { return ap_.TsfAtQpc(qpc); }

int Session::OldMask() {
  // Also read live (at most once a second) from %APPDATA%\WiiUDRCDongle\diag-old.txt,
  // so transport variants can be compared without reconnecting the pad.
  static std::atomic<int> mask{OldMaskEnv()};
  static std::atomic<int64_t> checked{0};
  int64_t now = NowMs();
  if (now - checked.load() >= 1000) {
    checked = now;
    char path[MAX_PATH] = {};
    if (GetEnvironmentVariableA("APPDATA", path, sizeof(path))) {
      strcat_s(path, "/WiiUDRCDongle/diag-old.txt");
      if (FILE* f = fopen(path, "rb")) {
        char v[16] = {};
        if (fgets(v, sizeof(v), f)) mask = (int)strtol(v, nullptr, 0);
        fclose(f);
      }
    }
  }
  return mask;
}

void Session::Pace(PacedPacket p) {
  {
    std::lock_guard l(pacerMutex_);
    auto it = std::upper_bound(paced_.begin(), paced_.end(), p.due,
                               [](int64_t d, const PacedPacket& q) { return d < q.due; });
    paced_.insert(it, std::move(p));
  }
  SetEvent(pacerWake_);
}

void Session::PacerThread() {
  // Sends the queued video packets at their due time. Waits use the
  // high-resolution timer (good to ~0.5 ms), plus a short spin for the rest;
  // packets are at least 250 us apart (the console's are 0.4 to 0.8 ms apart).
  SetThreadDescription(GetCurrentThread(), L"drc-video-pacer");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
  const int64_t f = QpcFreq(), minGap = f / 4000, spin = f / 5000;
  int64_t lastSent = 0;
  while (!pacerStop_) {
    int64_t due = -1;
    {
      std::lock_guard l(pacerMutex_);
      if (!paced_.empty()) due = paced_.front().due;
    }
    if (due < 0) {
      WaitForSingleObject(pacerWake_, 100);
      continue;
    }
    if (!(OldMask() & 4)) due = std::max(due, lastSent + minGap);
    int64_t now = QpcNow();
    if (due - now > spin) {
      LARGE_INTEGER d;
      d.QuadPart = -(LONGLONG)((due - now - spin / 2) * 10000000 / f);
      SetWaitableTimer(timer, &d, 0, nullptr, nullptr, FALSE);
      HANDLE h[2] = {timer, pacerWake_};
      WaitForMultipleObjects(2, h, FALSE, 100);
      continue;  // re-evaluate: a packet due earlier may have come in
    }
    while (QpcNow() < due) YieldProcessor();
    PacedPacket p;
    {
      std::lock_guard l(pacerMutex_);
      if (paced_.empty()) continue;
      p = std::move(paced_.front());
      paced_.pop_front();
    }
    bool drop = NowMs() < blackoutUntilMs || (p.dstPort == PAD_VSTRM && NowMs() < videoCutUntilMs);
    // Diagnostics: cuts that start at a frame boundary (mode 1) or right
    // after a frame's first packet (mode 2), and end at a frame boundary.
    if (p.dstPort == PAD_VSTRM && p.data.size() > 2) {
      const bool begin = p.data[2] & 0x40;
      int st = cutState_;
      if (st == 1 && begin) st = 2, cutEndMs_ = NowMs() + cutMs_;
      else if (st == 3 && begin) st = 4;  // send this first packet, drop from the next one
      else if (st == 4) st = 2, cutEndMs_ = NowMs() + cutMs_;
      else if (st == 2 && NowMs() >= cutEndMs_ && begin) st = 0;
      cutState_ = st;
      if (st == 2) drop = true;
    }
    if (!drop) ip_.SendUdp(padIp_, p.srcPort, p.dstPort, p.data.data(), p.data.size(), videoTid_.load());
    lastSent = QpcNow();
    if (int64_t lag = (lastSent - p.due) * 1000000 / f; lag > maxVideoLagUs.load()) maxVideoLagUs = lag;
    Record(p.srcPort, p.dstPort, p.data.data(), p.data.size());
  }
  CloseHandle(timer);
}

void Session::SendVideoFormat(uint32_t ts, int64_t dueQpc) {
  if (replaying_) return;
  if (OldMask() & 1) {  // libdrc's packet
    Bytes o = {0x04, 0, 0, 24, 0x00, 0x00, 0x10, 0x00, 0, 0, 0, 0, 0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0,
               0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0, 0, 0, 0, 0};
    memcpy(o.data() + 8, &ts, 4);
    Pace({dueQpc ? dueQpc : QpcNow(), PORT_ASTRM, PAD_ASTRM, std::move(o)});
    return;
  }
  // As the console: 32 bytes, seq 0, size 0, header word 0x00080000.
  Bytes fmt = {0x04, 0, 0, 0, 0x00, 0x00, 0x08, 0x00, 0, 0, 0, 0, 0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0,
               0x08, 0x52, 0, 0, 0x08, 0x52, 0, 0, 0, 0, 0, 0};
  memcpy(fmt.data() + 8, &ts, 4);
  Pace({dueQpc ? dueQpc : QpcNow(), PORT_ASTRM, PAD_ASTRM, std::move(fmt)});
}

void Session::SendVideoFrame(const std::array<std::span<const uint8_t>, 5>& chunks, bool idr, uint32_t ts,
                             int64_t chunk0Qpc) {
  const int64_t slot = QpcFreq() * 1001 / 60000 / 6;  // 2.78 ms
  if (!chunk0Qpc) chunk0Qpc = QpcNow();
  const bool burst = OldMask() & 4;
  for (int c = 0; c < 5; ++c) SendVideoChunk(c, chunks[c], idr, ts, chunk0Qpc + (burst ? 0 : c * slot));
}

void Session::SendVideoChunk(int c, std::span<const uint8_t> chunk, bool idr, uint32_t ts, int64_t dueQpc) {
  if (NowMs() < blackoutUntilMs || NowMs() < videoCutNoSeqUntilMs_ || replaying_) return;
  const int64_t f = QpcFreq();
  const int64_t slot = f * 1001 / 60000 / 6;  // 2.78 ms
  const size_t maxPayload = VstrmPayload();
  const bool oldExt = OldMask() & 2, burst = OldMask() & 4;
  std::lock_guard l(videoMutex_);
  if (!dueQpc) dueQpc = QpcNow();
  // Packets never interleave between chunks or frames.
  dueQpc = std::max(dueQpc, videoTail_ + (burst ? 0 : f / 4000));
  if (c == 0) {
    // The console sets the "init" flag on its IDR frames.
    frameInit_ = oldExt ? !vstrmInit_ : idr;
    vstrmInit_ = true;
  }
  const uint8_t* data = chunk.data();
  size_t left = chunk.size();
  const int64_t n = (int64_t)std::max<size_t>(1, (left + maxPayload - 1) / maxPayload);
  // ~0.75 ms between packets like the console, tighter for big chunks so
  // each chunk stays within its slot.
  const int64_t gap = burst ? 0 : std::min<int64_t>(f * 3 / 4000, slot * 95 / 100 / n);
  bool first = true;
  int k = 0;
  do {
    size_t sz = std::min(left, maxPayload);
    bool last = sz == left;
    uint16_t seq = vstrmSeq_;
    vstrmSeq_ = (vstrmSeq_ + 1) % 1024;
    Bytes pkt(16 + sz, 0);
    pkt[0] = (uint8_t)(0xF0 | ((seq >> 8) & 3));  // magic F, type 0
    pkt[1] = (uint8_t)seq;
    pkt[2] = (uint8_t)((frameInit_ ? 0x80 : 0) | (c == 0 && first ? 0x40 : 0) | (last ? 0x20 : 0) |
                       (c == 4 && last ? 0x10 : 0) | 0x08 /* has timestamp */ | ((sz >> 8) & 7));
    pkt[3] = (uint8_t)sz;
    pkt[4] = (uint8_t)(ts >> 24);
    pkt[5] = (uint8_t)(ts >> 16);
    pkt[6] = (uint8_t)(ts >> 8);
    pkt[7] = (uint8_t)ts;
    int o = 8;
    if (oldExt) {
      pkt[o++] = 0x83;
      pkt[o++] = 0x85;
      pkt[o++] = 6;
      if (idr) pkt[o++] = 0x80;
      pkt[o++] = 0x82;
      pkt[o++] = 0x00;
    } else {
      // Extended header in the console's order: IDR, frame rate 59.94 Hz,
      // force decoding, 6 rows per chunk.
      if (idr) pkt[o++] = 0x80;
      pkt[o++] = 0x82;
      pkt[o++] = 0x00;
      const int ext = diagExt.load();  // diagnostics: 1 = no force-decode, 2 = unset force flag
      if (ext == 0) pkt[o++] = 0x83;
      else if (ext == 2) pkt[o++] = 0x84;
      pkt[o++] = 0x85;
      pkt[o++] = 6;
    }
    if (sz) memcpy(pkt.data() + 16, data, sz);
    videoTail_ = dueQpc + k * gap;
    Pace({videoTail_, PORT_VSTRM, PAD_VSTRM, std::move(pkt)});
    data += sz;
    left -= sz;
    first = false;
    ++k;
  } while (left);
}

void Session::NoteUplink(Uplink which) {
  const int64_t now = NowMs();
  const int64_t last = upLast_[which].exchange(now);
  if (!last) return;
  const int64_t gap = now - last;
  if (which == kUpInput) {
    if (gap > upInputMaxGap_) upInputMaxGap_ = gap;
    if (gap >= 150) Log(std::format("pad uplink: no input for {} ms", gap));
    return;
  }
  // (The mic and camera stop for good when switched off: a silence over 10 s is that.)
  if (gap < 200 || gap > 10000) return;
  const int64_t other = upLast_[which == kUpMic ? kUpCamera : kUpMic];
  Log(std::format("pad uplink: {} silent for {} ms (input meanwhile: longest gap {} ms; {} {})",
                  which == kUpMic ? "microphone" : "camera", gap, upInputMaxGap_.exchange(0),
                  which == kUpMic ? "camera last heard" : "microphone last heard",
                  other ? std::format("{} ms ago", now - other) : std::string("never")));
}

void Session::OnVstrm(const uint8_t* p, size_t n, uint64_t tsf) {
  // Camera from the pad: same vstrm framing. Reassemble one frame and hand the
  // concatenated payload over (decoding comes with the camera support).
  {
    static std::atomic<int> seen{0};
    if (seen++ < 3) {
      std::string h;
      for (size_t i = 0; i < std::min<size_t>(n, 24); ++i) h += std::format("{:02x} ", p[i]);
      Log(std::format("camera: packet {} bytes: {}", n, h));
    }
  }
  if (n < 16) return;
  NoteUplink(kUpCamera);
  uint16_t seq = (uint16_t)(((p[0] & 3) << 8) | p[1]);
  bool begin = p[2] & 0x40, end = p[2] & 0x10;
  size_t sz = ((size_t)(p[2] & 7) << 8) | p[3];
  if (16 + sz > n) return;
  bool idr = false;
  for (int i = 8; i < 16; ++i)
    if (p[i] == 0x80) idr = true;
  // Frames are put together from their packets by seq, whatever order they
  // come in (with aggregation a packet can come after the next ones: a frame
  // was counted lost when its last packet came before a middle one). A
  // packet still missing 60 ms after later ones came is lost: the frame is
  // dropped, and the next ones decode against a picture we don't have.
  bool lost = false;
  std::vector<std::pair<Bytes, bool>> out;
  {
    std::lock_guard l(videoMutex_);
    const int64_t now = NowMs();
    auto ahead = [](int from, int to) { return (to - from + 1024) % 1024; };  // distance from -> to
    if (begin) {
      camFrameTs = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
      camFrameRxTsf = tsf;
      ++camFrames;
    }
    if (camHigh_ >= 0 && ahead(camHigh_, seq) >= 512) ++cameraPacketsLate;  // (behind the highest seen)
    else camHigh_ = seq;
    if (camPkts_.size() > 400) ResetCamera();
    camPkts_[seq] = {Bytes(p + 16, p + 16 + sz), begin, end, idr, now};
    if (camNext_ < 0 && begin) camNext_ = seq;
    while (camNext_ >= 0) {
      // The frame starting at camNext_, if all there.
      Bytes frame;
      int s = camNext_, last = -1;
      bool frameIdr = false;
      for (int k = 0; k < 64; ++k, s = (s + 1) % 1024) {
        auto it = camPkts_.find((uint16_t)s);
        if (it == camPkts_.end() || (k == 0 && !it->second.begin) || (k > 0 && it->second.begin)) break;
        if (k == 0) frameIdr = it->second.idr;
        frame.insert(frame.end(), it->second.data.begin(), it->second.data.end());
        if (it->second.end) {
          last = s;
          break;
        }
      }
      if (last >= 0) {
        for (int t = camNext_;; t = (t + 1) % 1024) {
          camPkts_.erase((uint16_t)t);
          if (t == last) break;
        }
        out.emplace_back(std::move(frame), frameIdr);
        camNext_ = (last + 1) % 1024;
        continue;
      }
      // Incomplete: wait, unless a packet came 60 ms ago and the hole is still
      // there. Then skip to the next frame's first packet.
      int64_t oldest = now;
      for (auto& [q, pk] : camPkts_) oldest = std::min(oldest, pk.at);
      if (now - oldest < 60) break;
      int best = -1, bestD = 1024;
      for (auto& [q, pk] : camPkts_) {
        const int d = ahead(camNext_, q);
        if (pk.begin && d > 0 && d < bestD) best = q, bestD = d;
      }
      if (best < 0) break;
      for (int t = camNext_; t != best; t = (t + 1) % 1024) camPkts_.erase((uint16_t)t);
      camNext_ = best;
      lost = true;
    }
  }
  if (onCameraFrame)
    for (auto& [f, i] : out) onCameraFrame(f, i);
  if (lost) {
    ++cameraFramesLost;
    if (onCameraFrameLost) onCameraFrameLost();
  }
}

}  // namespace drc
