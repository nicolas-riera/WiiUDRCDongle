// GamePad session: the command protocol (queries, UVC/UAC, time, device info, display / mic / camera).
#include "drc/session_internal.h"

namespace drc {

// ------------------------------------------------------------------ cmd protocol

void Session::Query(uint16_t type, const Bytes& payload, Reply cb) {
  uint16_t seq;
  {
    std::lock_guard l(cmdMutex_);
    seq = cmdSeq_++;
    CmdState& st = cmds_[seq];
    st.queryType = type;
    st.payload = payload;
    st.cb = std::move(cb);
  }
  loop_.Post([this, seq] { SendCmd(seq); });
}

void Session::SendCmd(uint16_t seq) {
  Bytes pkt;
  {
    std::lock_guard l(cmdMutex_);
    auto it = cmds_.find(seq);
    if (it == cmds_.end()) return;
    CmdState& st = it->second;
    pkt = {CMD_QUERY & 0xff, 0, (uint8_t)st.queryType, (uint8_t)(st.queryType >> 8), (uint8_t)st.payload.size(),
           (uint8_t)(st.payload.size() >> 8), (uint8_t)seq, (uint8_t)(seq >> 8)};
    pkt.insert(pkt.end(), st.payload.begin(), st.payload.end());
    st.state = CMD_QUERY_ACK;
    st.timer = loop_.After(std::chrono::milliseconds(kCmdTimeoutMs), [this, seq] {
      Reply cb;
      bool retry = false;
      {
        std::lock_guard l2(cmdMutex_);
        auto it2 = cmds_.find(seq);
        if (it2 == cmds_.end()) return;
        if (it2->second.queryType == Q_UVCUAC || it2->second.retries >= 2)
          Log(std::format("cmd: query type {} seq {} unanswered for 1 s (state {}), retry {}", it2->second.queryType, seq,
                          it2->second.state, it2->second.retries + 1));
        if (++it2->second.retries >= kCmdMaxRetries) {
          cb = std::move(it2->second.cb);
          cmds_.erase(it2);
        } else {
          retry = true;
        }
      }
      if (retry)
        SendCmd(seq);
      else if (cb)
        cb(false, {});
    });
  }
  ip_.SendUdp(padIp_, PORT_CMD, PAD_CMD, pkt.data(), pkt.size(), 1);  // TID 1 like the console
  Record(PORT_CMD, PAD_CMD, pkt.data(), pkt.size());
}

void Session::OnCmd(const uint8_t* p, size_t n) {
  if (n < 8) return;
  uint16_t type = (uint16_t)(p[0] | (p[1] << 8)), qtype = (uint16_t)(p[2] | (p[3] << 8));
  uint16_t size = (uint16_t)(p[4] | (p[5] << 8)), seq = (uint16_t)(p[6] | (p[7] << 8));
  if (type == CMD_REPLY) {  // always ack replies
    uint8_t ack[8] = {CMD_REPLY_ACK, 0, (uint8_t)qtype, (uint8_t)(qtype >> 8), 0, 0, (uint8_t)seq, (uint8_t)(seq >> 8)};
    ip_.SendUdp(padIp_, PORT_CMD, PAD_CMD, ack, sizeof(ack), 1);
    Record(PORT_CMD, PAD_CMD, ack, sizeof(ack));
  }
  Reply cb;
  Bytes payload;
  {
    std::lock_guard l(cmdMutex_);
    auto it = cmds_.find(seq);
    if (it == cmds_.end() || it->second.state != type) return;
    if (type == CMD_QUERY_ACK) {
      it->second.state = CMD_REPLY;
      return;
    }
    loop_.Cancel(it->second.timer);
    cb = std::move(it->second.cb);
    cmds_.erase(it);
    payload.assign(p + 8, p + std::min<size_t>(n, 8 + (size_t)size));
  }
  if (cb) cb(true, payload);
}

void Session::Generic(uint8_t service, uint8_t method, const Bytes& payload, Reply cb, uint8_t flags) {
  Bytes g(12, 0);
  g[0] = 0x7e;
  g[1] = 0x01;
  g[3] = 0x08;  // final fragment
  g[5] = flags;  // 0x40: query
  g[6] = service;
  g[7] = method;
  g[10] = (uint8_t)(payload.size() >> 8);
  g[11] = (uint8_t)payload.size();
  g.insert(g.end(), payload.begin(), payload.end());
  Query(Q_GENERIC, g, [cb = std::move(cb)](bool ok, const Bytes& r) {
    if (!cb) return;
    if (!ok || r.size() < 12) return cb(false, {});
    uint16_t err = (uint16_t)((r[8] << 8) | r[9]);
    cb(err == 0, Bytes(r.begin() + 12, r.end()));
  });
}

void Session::SendUvcUac() {
  if (!active_) return;
  // The pad answers with its own state, as the console's capture shows
  // (2026-11-23 22:50): microphone volumes, and while its camera runs the
  // exposure and white balance its automatic control settled on; the console
  // copies them into its next command (bytes 6-9, 20-23, 40-43). Sending
  // fixed values instead set them back every second: the camera's picture
  // pumped (flicker) and its white balance never settled.
  Query(Q_UVCUAC, Bytes(uvc_.begin(), uvc_.end()), [this](bool ok, const Bytes& r) {
    if (ok && r.size() >= 12) {
      std::copy(r.begin(), r.begin() + 4, uvc_.begin() + 6);
      std::copy(r.begin() + 4, r.begin() + 8, uvc_.begin() + 20);
      std::copy(r.begin() + 8, r.begin() + 12, uvc_.begin() + 40);
    }
  });
  uvcTimer_ = loop_.After(1s, [this] { SendUvcUac(); });
}

// The console sends this every 1.035 s, always the same 96 bytes but a
// counter, from UDP 50025 to the pad's 50125, camera or not (captures of
// 2026-11-22 and 2026-11-23 22:50); its meaning is unknown, we sent nothing
// there. Sent the same way.
void Session::SendBeat() {
  if (!active_) return;
  static const uint8_t kBeat[96] = {
      0x00, 0x00, 0x00, 0x00, 0x58, 0x00, 0x00, 0x00, 0x5a, 0xa5, 0x58, 0x00, 0x00, 0x03, 0x00, 0x00,
      0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10, 0x00,
      0x10, 0x00, 0x18, 0x00, 0x20, 0x00, 0x28, 0x00, 0x30, 0x00, 0x38, 0x00, 0x40, 0x00, 0x48, 0x00,
      0x50, 0x00, 0x58, 0x00, 0x60, 0x00, 0x68, 0x00, 0x70, 0x00, 0x78, 0x00, 0x80, 0x00, 0x88, 0x00,
      0x90, 0x00, 0x98, 0x00, 0xa0, 0x00, 0xa8, 0x00, 0xb0, 0x00, 0xb8, 0x00, 0xc0, 0x00, 0xc8, 0x00,
      0xd0, 0x00, 0xd8, 0x00, 0xe0, 0x00, 0xe8, 0x00, 0xeb, 0x00, 0xeb, 0x00, 0xeb, 0x00, 0x00, 0x00};
  uint8_t b[96];
  memcpy(b, kBeat, sizeof(b));
  b[6] = (uint8_t)beatSeq_;
  b[7] = (uint8_t)(beatSeq_ >> 8);
  ++beatSeq_;
  ip_.SendUdp(padIp_, 50025, 50125, b, sizeof(b), 1);
  Record(50025, 50125, b, sizeof(b));
  beatTimer_ = loop_.After(std::chrono::milliseconds(1035), [this] { SendBeat(); });
}

void Session::SendTime() {
  // Wii U epoch: 2000-01-01 00:00:00 (local time).
  time_t now = time(nullptr);
  tm lt{};
  localtime_s(&lt, &now);
  tm epoch{};
  epoch.tm_year = 100;
  epoch.tm_mday = 1;
  time_t e = mktime(&epoch);
  int64_t secs = (int64_t)difftime(mktime(&lt), e);
  uint16_t days = (uint16_t)(secs / 86400);
  uint32_t sod = (uint32_t)(secs % 86400);
  Bytes t = {(uint8_t)days, (uint8_t)(days >> 8), 0, 0, (uint8_t)sod, (uint8_t)(sod >> 8), (uint8_t)(sod >> 16),
             (uint8_t)(sod >> 24)};
  Query(Q_TIME, t, nullptr);
}

void Session::FetchDeviceInfo() {
  Generic(5, 0x06, {}, [this](bool ok, const Bytes& r) {
    if (!ok || r.size() < 4 + 0x300) {
      Log("GamePad : lecture de l'EEPROM impossible, calibration par défaut");
      return;
    }
    DeviceInfo d;
    d.uicFirmware = (uint32_t)((r[0] << 24) | (r[1] << 16) | (r[2] << 8) | r[3]);
    const uint8_t* b = r.data() + 4;
    for (size_t off : {0x244, 0x153, 0x1d3}) {
      if (CrcOk(b + off, 16)) {
        d.touch.ref1x = Le16(b + off);
        d.touch.ref1y = Le16(b + off + 2);
        d.touch.ref2x = Le16(b + off + 4);
        d.touch.ref2y = Le16(b + off + 6);
        d.touch.raw1x = Le16(b + off + 8);
        d.touch.raw1y = Le16(b + off + 10);
        d.touch.raw2x = Le16(b + off + 12);
        d.touch.raw2y = Le16(b + off + 14);
        break;
      }
    }
    for (size_t off : {0x213, 0x11e, 0x19e}) {
      if (CrcOk(b + off, 12)) {
        for (int i = 0; i < 3; ++i) {
          d.accel0g[i] = Le16(b + off + 2 * i);
          d.accel1g[i] = Le16(b + off + 6 + 2 * i);
        }
        break;
      }
    }
    for (size_t off : {0x12c, 0x1ac}) {
      if (CrcOk(b + off, 19)) {
        for (int i = 0; i < 3; ++i) {
          d.gyroZero[i] = Le24(b + off + 3 * i);
          d.gyroRot[i] = Le24(b + off + 9 + 3 * i);
        }
        break;
      }
    }
    for (size_t off : {0x11a, 0x19a})
      if (CrcOk(b + off, 2)) {
        d.volumeMin = b[off];
        d.volumeMax = b[off + 1];
        break;
      }
    if (CrcOk(b + 0x6d, 16) && CrcOk(b + 0x7f, 6)) {
      memcpy(d.wowlKey.data(), b + 0x6d, 16);
      memcpy(d.wowlMac.data(), b + 0x7f, 6);
      d.wowlValid = true;
    }
    if (CrcOk(b + 0x87, 1)) d.wowlSetting = b[0x87];
    if (CrcOk(b + 0x8a, 1)) d.lastChannel = b[0x8a];
    d.eeprom.assign(b, b + 0x300);
    if (CrcOk(b + 0x103, 1)) d.region = b[0x103];
    if (CrcOk(b + 0x200, 1)) d.language = b[0x200];
    d.valid = true;
    device_ = d;
    Log(std::format("GamePad : EEPROM lue (UIC 0x{:08x}, région {}, langue {})", d.uicFirmware, d.region,
                    d.language));
    Log(std::format("GamePad: wake on WLAN {}, address {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}, setting {}, last channel {}",
                    d.wowlValid ? "key valid" : "no key", d.wowlMac[0], d.wowlMac[1], d.wowlMac[2], d.wowlMac[3],
                    d.wowlMac[4], d.wowlMac[5], d.wowlSetting, d.lastChannel));
    // EEPROM field 0x18 (at 0x2a7: u16 + CRC, found by writing it). The
    // console writes 01 00 there at the start of a session (svc 5 meth 0x0c,
    // decrypted capture 2026-11-22). Our pad had it blank after pairing with
    // the dongle, and did not answer the wake frame once turned off: write
    // it as the console does, only when it differs.
    if (!(CrcOk(b + 0x2a7, 2) && b[0x2a7] == 0x01 && b[0x2a8] == 0x00)) {
      Log(std::format("GamePad: EEPROM field 0x18 is {:02x} {:02x} {:02x} {:02x}, writing 01 00 like the console",
                      b[0x2a7], b[0x2a8], b[0x2a9], b[0x2aa]));
      Generic(5, 0x0c, {0x18, 0x04, 0x01, 0x00, 0x60, 0xe9}, [this](bool ok, const Bytes&) {
        Log(ok ? "GamePad: EEPROM field 0x18 written" : "GamePad: EEPROM field 0x18 write refused");
      });
    }
    if (onDeviceInfo) onDeviceInfo(d);
  });
}

void Session::SetBrightness(int level) { Generic(5, 0x14, {(uint8_t)std::clamp(level, 1, 5)}); }
void Session::SetSensorBar(bool on) { Generic(5, 0x01, {(uint8_t)(on ? 1 : 0)}); }
// As the console does (last command of a session it ends, decrypted capture
// 2026-11-22): service 4 method 0x1a with flags 0x42. The pad then keeps
// listening for the wake frame and the HOME button turns it back on.
// (Service 4 method 0x01 payload 6, used before, is a deeper off: no wake on
// WLAN, HOME only blinks the power LED red, only the power button works.)
void Session::PowerOff() { Generic(4, 0x1a, {}, nullptr, 0x42); }
// Display and sound on are payload ff, as the console (decrypted capture,
// HOME Menu screen off / on): the pad refuses 01 for the sound.
void Session::SetDisplay(bool on, Reply cb) {
  Generic(5, 0x08, {(uint8_t)(on ? 0xff : 0)}, std::move(cb));
  Generic(5, 0x0a, {(uint8_t)(on ? 0xff : 0)});
}
void Session::SetMicrophone(bool on) {
  loop_.Post([this, on] { uvc_[4] = on ? 1 : 0; });
}
// Camera on: enable, power, power frequency, bytes 36 and 37 set and byte 17
// (auto exposure?) cleared, on top of the console's state; the pad then
// streams 640x480 at 29.97 Hz (found 2026-11-23 20:37; enable and power
// alone, or 17 / 37 alone, give nothing). Off: the console's values.
// Sent at once (not at the next 1 s send): switching the camera takes the
// pad's codec away from its decoder, whose reference picture is then lost
// (the frames after showed a green garbage band, then it asked for an IDR
// ~200 ms later); the caller sends IDRs right after.
// Camera on / off (capture of the console's Mii Maker taking a photo,
// 2026-11-23 22:50): on, it reads then sets the pad's service 4 value 8
// (0x00020fbc; the pad says 0x000207de before the first time: the camera's
// bitrate, its frames are twice as big after), then UVC/UAC byte 16 0 -> 1,
// and once the pad has answered byte 17 1 -> 0; off, the reverse. Byte 16
// stays at 1 here (see the constructor): byte 17 alone switches it. Bytes
// 14, 15, 36, 37 stay as the console has them.
void Session::SetCamera(bool on) {
  loop_.Post([this, on] {
    if ((uvc_[17] == 0) == on) return;
    {
      std::lock_guard l(videoMutex_);
      ResetCamera();  // (a new camera stream)
    }
    auto apply = [this, on] {
      uvc_[17] = on ? 0 : 1;
      if (!active_) return;
      loop_.Cancel(uvcTimer_);
      SendUvcUac();
    };
    if (on && active_) {
      Generic(4, 0x09, {}, [this, apply](bool, const Bytes& r) {
        std::string h;
        for (uint8_t c : r) h += std::format("{:02x} ", c);
        Log("camera: pad value 4/8 was " + h);
        Generic(4, 0x08, {0x00, 0x02, 0x0f, 0xbc}, [apply](bool, const Bytes&) { apply(); });
      });
    } else {
      apply();
    }
  });
}
void Session::DiagUvc(int index, int value) {
  if (index < 0 || index >= (int)uvc_.size()) return;
  loop_.Post([this, index, value] {
    uvc_[index] = (uint8_t)value;
    Log(std::format("diagnostics: UVC/UAC byte {} = 0x{:02x}", index, value));
  });
}
void Session::SetTvRemoteIds(const std::array<uint8_t, 5>& id1, const std::array<uint8_t, 5>& id2) {
  Bytes p(id1.begin(), id1.end());
  p.insert(p.end(), id2.begin(), id2.end());
  Generic(5, 0x18, p);
}
void Session::IrCommand(const Bytes& payload, Reply cb) { Generic(5, 0x11, payload, std::move(cb)); }
void Session::NfcCommand(const Bytes& payload, Reply cb) { Generic(5, 0x10, payload, std::move(cb)); }

}  // namespace drc
