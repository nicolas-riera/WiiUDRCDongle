#pragma once
// Shared by the session's source files: ports, sizes, clocks, packet helpers.
#include "drc/session.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <cmath>
#include <filesystem>
#include <format>

namespace drc {

using namespace std::chrono_literals;

namespace detail {
constexpr uint16_t PORT_VSTRM = 50020, PORT_ASTRM = 50021, PORT_INPUT = 50022, PORT_CMD = 50023, PORT_MSG = 50010;
constexpr uint16_t PAD_VSTRM = 50120, PAD_ASTRM = 50121, PAD_CMD = 50123;
enum : uint16_t { CMD_QUERY = 0, CMD_QUERY_ACK = 1, CMD_REPLY = 2, CMD_REPLY_ACK = 3 };
enum : uint16_t { Q_GENERIC = 0, Q_UVCUAC = 1, Q_TIME = 2 };
constexpr int kCmdTimeoutMs = 1000, kCmdMaxRetries = 10;
// The console sends 416 stereo frames (1664 bytes) per audio packet, one
// every 8.667 ms, and video payloads of up to 1694 bytes (docs/console-stream.md).
// The AIC firmware cannot: IP packets of 1572 bytes and more wedge it at once
// (USB error 31 on both pipes until the dongle is unplugged; seen with 384-
// and 416-frame audio and 1694-byte video). So audio packets carry 288 frames
// (6 ms, 1180-byte IP packets) and video payloads 1400 bytes (1444-byte IP
// packets), both known to work; the pad does not depend on these sizes.
// Diagnostics: DRC_AUDIO_FRAMES and DRC_VPAYLOAD override them.
constexpr size_t kAudioFramesMax = 512;
inline size_t AudioFrames() {
  static const size_t n = [] {
    char v[16] = {};
    size_t f = GetEnvironmentVariableA("DRC_AUDIO_FRAMES", v, sizeof(v)) ? (size_t)atoi(v) : 288;
    return std::clamp<size_t>(f, 64, kAudioFramesMax);
  }();
  return n;
}
constexpr size_t kVstrmMaxPayloadLimit = 1694;
inline size_t VstrmPayload() {
  static const size_t n = [] {
    char v[16] = {};
    size_t f = GetEnvironmentVariableA("DRC_VPAYLOAD", v, sizeof(v)) ? (size_t)atoi(v) : 1400;
    return std::clamp<size_t>(f, 256, kVstrmMaxPayloadLimit);
  }();
  return n;
}
inline int OldMaskEnv() {
  // Default 8: frames stamped like libdrc relative to their arrival (the
  // streamer sends them early and stamps them 10.7 ms before their capture
  // tick), chunk by chunk spread like the console's (one chunk every
  // 2.78 ms); audio stamped 15 ms ahead (see AudioThread). Bit 16: audio
  // stamped with the current TSF (libdrc). The libdrc burst (31) limits
  // frames to ~21 KB.
  char v[16] = {};
  return GetEnvironmentVariableA("DRC_OLD", v, sizeof(v)) ? (int)strtol(v, nullptr, 0) : 8;
}
inline int64_t QpcNow() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
inline int64_t QpcFreq() {
  static const int64_t f = [] {
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    return q.QuadPart;
  }();
  return f;
}

inline int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline uint16_t Crc16(const uint8_t* d, size_t n) {
  uint16_t crc = 0xffff;
  for (size_t i = 0; i < n; ++i) {
    crc ^= d[i];
    for (int j = 0; j < 8; ++j) crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
  }
  return crc;
}
inline bool CrcOk(const uint8_t* d, size_t n) { return (uint16_t)(d[n] | (d[n + 1] << 8)) == Crc16(d, n); }
inline int16_t Le16(const uint8_t* d) { return (int16_t)(d[0] | (d[1] << 8)); }
inline int32_t Le24(const uint8_t* d) { return ((d[0] << 8) | (d[1] << 16) | (d[2] << 24)) >> 8; }
}  // namespace detail
using namespace detail;

}  // namespace drc
