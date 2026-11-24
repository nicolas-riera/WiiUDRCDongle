// GamePad session diagnostics: recent packets, freeze dumps, replays, cuts.
#include "drc/session_internal.h"

namespace drc {

void Session::Record(uint16_t sp, uint16_t dp, const uint8_t* p, size_t n) {
  int64_t now = QpcNow(), keep = QpcFreq() * 6;
  std::lock_guard l(recMutex_);
  rec_.push_back({now, sp, dp, Bytes(p, p + n)});
  while (!rec_.empty() && now - rec_.front().qpc > keep) rec_.pop_front();
}

std::string Session::DumpRecent(const char* tag) {
  std::deque<RecPkt> copy;
  {
    std::lock_guard l(recMutex_);
    if (dumps_ >= 30 || rec_.empty()) return {};
    ++dumps_;
    copy = rec_;
  }
  char dir[MAX_PATH] = {};
  if (!GetEnvironmentVariableA("APPDATA", dir, sizeof(dir))) return {};
  SYSTEMTIME st;
  GetLocalTime(&st);
  std::string path = std::format("{}/WiiUDRCDongle/{}-{:02}{:02}{:02}.pcap", dir, tag, st.wHour, st.wMinute, st.wSecond);
  {
    // Keep the 40 most recent recordings.
    std::vector<std::filesystem::path> old;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(std::string(dir) + "/WiiUDRCDongle", ec))
      if (e.path().extension() == ".pcap" && e.path().filename().string().rfind(tag, 0) == 0) old.push_back(e.path());
    std::sort(old.begin(), old.end(), [](const auto& x, const auto& y) {
      std::error_code e1, e2;
      return std::filesystem::last_write_time(x, e1) < std::filesystem::last_write_time(y, e2);
    });
    for (size_t i = 0; i + 40 <= old.size(); ++i) std::filesystem::remove(old[i], ec);
  }
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return {};
  // Wall clock of each packet from its QPC time.
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  int64_t nowUs = (int64_t)((((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10 - 11644473600000000ULL);
  int64_t nowQpc = QpcNow(), fq = QpcFreq();
  const uint32_t hdr[6] = {0xa1b2c3d4, 0x00040002, 0, 0, 65535, 101};  // raw IP
  fwrite(hdr, 4, 6, f);
  for (auto& r : copy) {
    int64_t us = nowUs - (nowQpc - r.qpc) * 1000000 / fq;
    bool fromPad = r.sp >= 50100 && r.sp < 50200;  // pad ports are 501xx
    size_t len = 28 + r.data.size();
    uint8_t ip[28] = {0x45, 0, (uint8_t)(len >> 8), (uint8_t)len, 0, 0, 0, 0, 64, 17, 0, 0, 192, 168, 1,
                      (uint8_t)(fromPad ? 11 : 10), 192, 168, 1, (uint8_t)(fromPad ? 10 : 11)};
    ip[20] = (uint8_t)(r.sp >> 8), ip[21] = (uint8_t)r.sp, ip[22] = (uint8_t)(r.dp >> 8), ip[23] = (uint8_t)r.dp;
    size_t ulen = 8 + r.data.size();
    ip[24] = (uint8_t)(ulen >> 8), ip[25] = (uint8_t)ulen;
    const uint32_t rh[4] = {(uint32_t)(us / 1000000), (uint32_t)(us % 1000000), (uint32_t)len, (uint32_t)len};
    fwrite(rh, 4, 4, f);
    fwrite(ip, 1, 28, f);
    fwrite(r.data.data(), 1, r.data.size(), f);
  }
  fclose(f);
  Log("flux : enregistrement du gel écrit dans " + path);
  return path;
}

void Session::StartReplay(const std::string& path, int leadUs) {
  if (replaying_) return;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) {
    Log("replay: cannot open " + path);
    return;
  }
  struct Rec {
    uint32_t t;
    uint16_t port;
    Bytes data;
  };
  std::vector<Rec> recs;
  for (;;) {
    uint8_t h[8];
    if (fread(h, 1, 8, f) != 8) break;
    Rec r;
    memcpy(&r.t, h, 4);
    r.port = (uint16_t)(h[4] | (h[5] << 8));
    uint16_t len = (uint16_t)(h[6] | (h[7] << 8));
    r.data.resize(len);
    if (fread(r.data.data(), 1, len, f) != len) break;
    recs.push_back(std::move(r));
  }
  fclose(f);
  if (recs.empty()) return;
  if (replayThread_.joinable()) replayThread_.join();
  replaying_ = true;
  Log(std::format("replay: {} packets from {}, stamps {:+} us", recs.size(), path, leadUs));
  replayThread_ = std::thread([this, leadUs, recs = std::move(recs)] {
    const int64_t fq = QpcFreq(), start = QpcNow() + fq / 20;
    const size_t maxPayload = VstrmPayload();
    // The console's stamps are ~6 ms in the past when its first packet goes out.
    uint32_t firstTs = 0;
    for (auto& r : recs)
      if (r.port == PAD_VSTRM) {
        firstTs = (uint32_t)((r.data[4] << 24) | (r.data[5] << 16) | (r.data[6] << 8) | r.data[7]);
        break;
      }
    const uint32_t off = (uint32_t)ap_.TsfAtQpc(start) + (uint32_t)leadUs - firstTs;
    for (auto& r : recs) {
      if (!active_) break;
      int64_t due = start + (int64_t)r.t * fq / 1000000;
      // Do not queue far ahead: the pacer queue stays short.
      while (active_ && due - QpcNow() > fq / 20) Sleep(5);
      if (r.port == PAD_ASTRM) {
        Bytes p = r.data;
        if (p.size() >= 12) {
          uint32_t ts;
          memcpy(&ts, p.data() + 8, 4);
          ts += off;
          memcpy(p.data() + 8, &ts, 4);
        }
        Pace({due, PORT_ASTRM, PAD_ASTRM, std::move(p)});
        continue;
      }
      const Bytes& p = r.data;
      size_t sz = ((size_t)(p[2] & 7) << 8) | p[3];
      if (16 + sz > p.size()) continue;
      uint32_t ts = (uint32_t)((p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7]) + off;
      size_t done = 0;
      int part = 0;
      do {
        size_t n = std::min(sz - done, maxPayload);
        bool first = done == 0, last = done + n == sz;
        Bytes q(16 + n);
        memcpy(q.data(), p.data(), 16);
        uint16_t seq;
        {
          std::lock_guard l(videoMutex_);
          seq = vstrmSeq_;
          vstrmSeq_ = (vstrmSeq_ + 1) % 1024;
        }
        q[0] = (uint8_t)((p[0] & 0xFC) | ((seq >> 8) & 3));
        q[1] = (uint8_t)seq;
        uint8_t fl = p[2] & 0xF8;
        if (!first) fl &= ~0x40;           // frame begin only on the first part
        if (!last) fl &= ~(0x20 | 0x10);   // chunk / frame end only on the last part
        q[2] = (uint8_t)(fl | ((n >> 8) & 7));
        q[3] = (uint8_t)n;
        q[4] = (uint8_t)(ts >> 24);
        q[5] = (uint8_t)(ts >> 16);
        q[6] = (uint8_t)(ts >> 8);
        q[7] = (uint8_t)ts;
        memcpy(q.data() + 16, p.data() + 16 + done, n);
        Pace({due + part * (fq / 3000), PORT_VSTRM, PAD_VSTRM, std::move(q)});
        done += n;
        ++part;
      } while (done < sz);
    }
    // Let the queue drain, then hand the screen back to the streamer.
    Sleep(200);
    replaying_ = false;
    Log("replay: done");
    loop_.Post([this] {
      if (onIdrRequest) onIdrRequest();
    });
  });
}

void Session::DiagCut(int ms, bool videoOnly, int mode) {
  if (mode == 3) {  // video dropped before it gets sequence numbers (no hole)
    videoCutNoSeqUntilMs_ = NowMs() + ms;
    Log(std::format("diagnostics: video cut for {} ms, no sequence hole", ms));
    return;
  }
  if (mode) {
    cutMs_ = ms;
    cutState_ = mode == 1 ? 1 : 3;
    Log(std::format("diagnostics: video cut for {} ms, {}", ms, mode == 1 ? "from a frame start" : "from a frame's second packet"));
    return;
  }
  (videoOnly ? videoCutUntilMs : blackoutUntilMs) = NowMs() + ms;
  Log(std::format("diagnostics: {} cut for {} ms", videoOnly ? "video" : "everything", ms));
}

bool Session::DiagCutting() const { return NowMs() < blackoutUntilMs || NowMs() < videoCutUntilMs; }

void Session::DiagCommand(const std::string& line) {
  unsigned svc = 0, meth = 0, flags = 0x40;
  char hex[512] = {};
  int n = sscanf(line.c_str(), "%x %x %511s %x", &svc, &meth, hex, &flags);
  if (n < 2) return;
  Bytes pl;
  if (n >= 3 && strcmp(hex, "-") != 0)
    for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) pl.push_back((uint8_t)strtoul(std::string(hex + i, 2).c_str(), nullptr, 16));
  Log(std::format("diagnostics: command svc {} meth 0x{:02x}, {} bytes, flags 0x{:02x}", svc, meth, pl.size(), flags));
  loop_.Post([this, svc, meth, pl, flags] {
    Generic((uint8_t)svc, (uint8_t)meth, pl, [this, svc, meth](bool ok, const Bytes& r) {
      std::string h;
      for (size_t i = 0; i < std::min<size_t>(r.size(), 1024); ++i) h += std::format("{:02x}", r[i]);
      Log(std::format("diagnostics: command svc {} meth 0x{:02x} -> {} {}", svc, meth, ok ? "ok" : "error", h));
    }, (uint8_t)flags);
  });
}

}  // namespace drc
