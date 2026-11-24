// GamePad session: audio to the pad, the pad's microphone.
#include "drc/session_internal.h"

namespace drc {

// ------------------------------------------------------------------ audio

void Session::SetVibration(bool on) {
  vibrate_ = on;
  if (on) SetEvent(audioWake_);
}

void Session::SetAudioSource(AudioSource source) {
  std::lock_guard l(audioMutex_);
  audioSource_ = std::move(source);
}

void Session::EnsureAudioThread() {
  if (audioThread_.joinable() || !active_) return;
  // The audio stream runs continuously while the pad is connected. (It once
  // seemed to make the pad reject the video: that was the IDR loop, fixed in
  // the streamer.) Diagnostics: DRC_AUDIO=0 turns it off.
  static const bool enabled = [] {
    char v[8] = {};
    return !GetEnvironmentVariableA("DRC_AUDIO", v, sizeof(v)) || v[0] != '0';
  }();
  if (!enabled) return;
  audioThread_ = std::thread(&Session::AudioThread, this);
}

void Session::AudioThread() {
  SetThreadDescription(GetCurrentThread(), L"drc-audio");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  // Like the console: 416 frames per packet, one every 8.667 ms, stamped with
  // the capture time of the first sample, which is ~9.8 ms in the past (radio
  // TSF) when the packet goes out; the stamps advance exactly with the samples.
  // They are slewed slowly toward the TSF estimate (its offset jumps), and the
  // sending is paced on the PC clock: TSF-paced sending once left the pad
  // silent. The timer only wakes us up.
  const size_t frames = AudioFrames();
  const uint64_t period3 = frames * 3000000 / 48000;  // thirds of us: 26000 for 416 frames
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due;
  due.QuadPart = -10000LL;  // 1 ms
  SetWaitableTimer(timer, &due, 1, nullptr, nullptr, FALSE);
  uint64_t tsf0 = 0;
  int64_t qpc0 = 0;
  const int64_t qpcFreq = QpcFreq();
  uint64_t sent = 0;
  std::vector<int16_t> pcm(frames * 2);
  std::vector<uint8_t> pkt(8 + frames * 4);
  static const bool tone = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("DRC_TONE", v, sizeof(v)) && v[0] == '1';
  }();
  {
    char v[16] = {};
    if (GetEnvironmentVariableA("DRC_ATS", v, sizeof(v))) audioTsShift = atoi(v);
  }
  double ph = 0;
  uint64_t ts3 = 0;  // next stamp, thirds of us
  bool anchored = false;
  while (!audioStop_ && active_) {
    WaitForSingleObject(timer, 100);
    uint64_t tsfNow = ap_.TsfNow();
    int64_t qpc = QpcNow();
    if (!qpc0) qpc0 = qpc, tsf0 = tsfNow;
    if (uint64_t el = tsfNow - tsf0; tsf0 && el > 10000000)
      audioClockPpm = (int32_t)(((double)(qpc - qpc0) * 1e6 / qpcFreq - (double)el) * 1e6 / (double)el);
    uint64_t elapsed3 = (uint64_t)((qpc - qpc0) * 1000000 / qpcFreq) * 3;
    uint64_t dueCount = elapsed3 / period3 + 1;
    if (dueCount > sent + 6) sent = dueCount - 1;  // stalled (>50 ms): don't burst
    while (sent < dueCount) {
      ++sent;
      bool vib = vibrate_, aud = false;
      {
        std::lock_guard l(audioMutex_);
        if (audioSource_) aud = audioSource_(pcm.data(), frames);
      }
      if (!aud) std::fill(pcm.begin(), pcm.end(), 0);
      else ++audioSoundPackets;
      {
        int peak = 0;
        for (int16_t v : pcm) peak = std::max(peak, std::abs((int)v));
        if (peak > audioPeak) audioPeak = peak;
        const uint64_t us = frames * 1000000 / 48000;
        if (vib) vibrationUs += us;
        if (aud) {
          double e = 0;
          for (int16_t v : pcm) e += (double)v * v;
          speakerUs += (uint64_t)(us * std::min(1.0, std::sqrt(e / pcm.size()) / 32768 * 2));  // (x2: music RMS ~ -6 dBFS)
        }
        // Diagnostics: DRC_AUDIO_DUMP=path appends what is sent (s16 stereo 48 kHz raw).
        static FILE* dump = [] {
          char v[260] = {};
          return GetEnvironmentVariableA("DRC_AUDIO_DUMP", v, sizeof(v)) ? fopen(v, "wb") : nullptr;
        }();
        if (dump) fwrite(pcm.data(), 2, pcm.size(), dump), fflush(dump);
      }
      if (tone) {  // diagnostics: DRC_TONE=1, continuous 440 Hz
        for (size_t i = 0; i < frames; ++i) {
          int16_t v = (int16_t)(8000 * sin(ph));
          ph += 2 * 3.14159265358979 * 440 / 48000;
          pcm[2 * i] = pcm[2 * i + 1] = v;
        }
        ph = fmod(ph, 2 * 3.14159265358979);
      }
      // Audio has its own sequence; the video format packets keep seq 0.
      uint16_t seq = (uint16_t)(astrmSeq_++ & 0x3ff);
      // format 1 (PCM 48 kHz) <<5 | mono 0 | vibrate <<3 | type 0 (audio) | seq hi
      pkt[0] = (uint8_t)((1 << 5) | (vib ? 0x08 : 0) | ((seq >> 8) & 3));
      pkt[1] = (uint8_t)seq;
      uint16_t size = (uint16_t)(frames * 4);
      pkt[2] = (uint8_t)(size >> 8);
      pkt[3] = (uint8_t)size;
      int32_t shift = audioTsShift;
      // Measured on the pad: stamps 9.8 ms in the past (console) -> no sound
      // at all; stamped "now" (libdrc) -> broken, crackling sound (packets on
      // the edge of being late). 15 ms ahead leaves margin for the radio.
      // DRC_OLD bit 16: stamped "now" (read live).
      const int32_t kTsLeadUs = (OldMask() & 16) ? 0 : 15000;
      uint32_t target = (uint32_t)ap_.TsfNow() + (uint32_t)(kTsLeadUs + (shift == INT32_MIN ? 0 : shift));
      int32_t err = (int32_t)(target - (uint32_t)(ts3 / 3));
      if (!anchored || err > 5000 || err < -5000) {
        anchored = true;
        ts3 = (uint64_t)target * 3;
      } else if (err > 200 || err < -200) {
        ts3 += err > 0 ? 60 : (uint64_t)-60;  // 20 us
      }
      uint32_t ts = shift == INT32_MIN ? 0 : (uint32_t)(ts3 / 3);
      ts3 += period3;
      memcpy(pkt.data() + 4, &ts, 4);
      memcpy(pkt.data() + 8, pcm.data(), size);
      // TID 6 (voice), while the console uses 5 like its video: our dongle
      // queues audio behind the video bursts (up to 26 ms measured) and the pad
      // drops late audio (crackles); the voice queue goes first.
      if (NowMs() >= blackoutUntilMs) ip_.SendUdp(padIp_, PORT_ASTRM, PAD_ASTRM, pkt.data(), pkt.size(), 6);
      Record(PORT_ASTRM, PAD_ASTRM, pkt.data(), pkt.size());
      ++audioPackets;
    }
  }
  CloseHandle(timer);
}

void Session::OnAstrm(const uint8_t* p, size_t n) {
  // Microphone from the pad.
  if (n < 8) return;
  uint8_t format = p[0] >> 5;
  bool mono = (p[0] >> 4) & 1, isVideoFmt = (p[0] >> 2) & 1;
  if (isVideoFmt) return;
  {
    // Diagnostics: the pad stamps its packets with its TSF (synced to our
    // beacons); compare with the TSF we put on video frames.
    uint32_t padTs = (uint32_t)(p[4] | (p[5] << 8) | (p[6] << 16) | ((uint32_t)p[7] << 24));
    int64_t now = NowMs();
    if (padTs && now - lastTsfLog_ > 2000) {
      lastTsfLog_ = now;
      uint32_t local = (uint32_t)ap_.TsfNow();
      Log(std::format("micro : horodatage pad {} / TSF local {} (écart {} µs)", padTs, local, (int32_t)(local - padTs)));
    }
  }
  uint16_t size = (uint16_t)((p[2] << 8) | p[3]);
  if (8 + (size_t)size > n) return;
  // Format 6 (what the pad sends for the console's UVC/UAC state): 16 kHz
  // mono s16, 256 samples every 16 ms, stamp 0.
  if (format == 6) {
    NoteUplink(kUpMic);
    if (onMic) onMic((const int16_t*)(p + 8), size / 2, 16000, true);
    return;
  }
  if (format != 0 && format != 1) {
    static bool warned = false;
    if (!warned) Log(std::format("micro : format {} non géré", format));
    warned = true;
    return;
  }
  // The rate announced by the pad's format field is 24/48 kHz; UVC/UAC asks 16 kHz.
  if (onMic) onMic((const int16_t*)(p + 8), size / 2, format == 1 ? 48000 : 24000, mono);
}

}  // namespace drc
