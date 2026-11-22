#pragma once
// WPS registrar (EAP-WSC, PIN method) with Nintendo's twist: KDK rotated
// 3 bytes to the left before the key derivation. We play the Wii U: the
// GamePad is the enrollee and receives the normal-mode SSID + PSK in M8.
#include "net/crypto.h"
#include "net/ieee80211.h"

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace net::wps {

using Bytes = std::vector<uint8_t>;

struct Config {
  MacAddr apMac{};
  std::string pin;         // 8 digits: 4 chosen symbols (0-3) + "5678"
  std::string credSsid;    // normal-mode SSID, "WiiU" + hex(bssid)
  std::string credKey;     // 64 hex chars (raw PSK)
  std::string deviceName;  // "WiiU<mac>"
  std::array<uint8_t, 16> uuid = {0x22, 0x21, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                   0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
};

// Vendor IE (dd ...) for beacons (probeResp=false) and probe responses.
Bytes BuildWpsIe(const Config& c, bool probeResp);

class Registrar {
 public:
  using Logger = std::function<void(const std::string&)>;
  Registrar(const Config& c, const MacAddr& enrollee, Logger log);

  // EAP packet (code..) to send right after association: Request/Identity.
  Bytes Begin();
  // Feeds an EAP packet from the enrollee; returns the EAP packet to send (may be empty).
  Bytes OnEap(const uint8_t* eap, size_t len);

  bool started() const { return begun_; }  // Begin() was called
  bool succeeded() const { return state_ == State::Done; }
  bool failed() const { return state_ == State::Failed; }

 private:
  enum class State { Identity, Started, WaitM3, WaitM5, WaitM7, WaitDone, Done, Failed };
  using Attrs = std::multimap<uint16_t, Bytes>;

  Bytes Request(uint8_t op, const Bytes& wsc);
  Bytes Failure();
  Bytes Fail(const std::string& why);
  Bytes HandleMsg(const Bytes& msg);
  bool DeriveKeys();
  bool CheckAuthenticator(const Bytes& msg);
  bool DecryptSettings(const Attrs& a, Attrs& out);
  void AddAuthenticator(Bytes& msg);
  void AddEncrypted(Bytes& msg, Bytes plain);

  Bytes BuildM2();
  Bytes BuildM4();
  Bytes BuildM6();
  Bytes BuildM8();

  Config cfg_;
  MacAddr enrollee_;
  Logger log_;
  State state_ = State::Identity;
  bool begun_ = false;
  uint8_t eapId_ = 0;
  Bytes frag_;  // reassembly of fragmented WSC messages

  crypto::DhGroup5 dh_;
  Bytes lastMsg_;
  Bytes nonceE_, nonceR_, pkE_, macE_;
  uint16_t authFlagsE_ = 0, encrFlagsE_ = 0;
  Bytes authKey_, keyWrapKey_;
  Bytes psk1_, psk2_, rs1_, rs2_, eHash1_, eHash2_;
};

}  // namespace net::wps
