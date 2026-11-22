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

// ---------------------------------------------------------------- enrollee
// Mirror image: the PC plays the GamePad and pairs with a real Wii U (the
// registrar) to obtain its normal-mode SSID + PSK. Same Nintendo KDK rotation.

struct EnrolleeConfig {
  MacAddr mac{};            // our (enrollee) MAC
  std::string pin;          // 8 digits: 4 symbol digits (0-3) + "5678"
  // Sent in M1 as WSC Device Name. Plausible GamePad value (a guess, not a capture): "DRC".
  std::string deviceName = "DRC";
  // UUID-E as seen in a real GamePad capture.
  std::array<uint8_t, 16> uuid = {0x22, 0x21, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                   0x08, 0x09, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
};

struct Credential {
  std::string ssid;
  // Exactly the bytes of the Network Key attribute on the wire. The Wii U sends the
  // 64 ASCII hex characters of the raw 32-byte PSK (same as Config::credKey).
  Bytes networkKey;
  MacAddr mac{};
  uint16_t authType = 0, encrType = 0;
};

// Vendor IE (dd ...) for probe / association requests. Tagged with Nintendo's
// OUI (a4:c0:e1, type f4), like the registrar's IE. Attributes: Version,
// Request Type (0x01 enrollee open 802.1X), Config Methods, UUID-E, Primary
// Device Type, RF Bands, Association State, Config Error, Device Password ID (PIN).
Bytes BuildEnrolleeWpsIe(const EnrolleeConfig& c);

class Enrollee {
 public:
  using Logger = std::function<void(const std::string&)>;
  Enrollee(const EnrolleeConfig& c, const MacAddr& registrarMac, Logger log);

  // EAPOL-Start frame (EAPOL version 1, type 1, length 0), same version as ap.cpp uses.
  Bytes Start();
  // Feeds one EAPOL frame (4-byte EAPOL header included) from the AP; returns the
  // EAPOL frame to send back (may be empty).
  Bytes OnEapol(const uint8_t* eapol, size_t len);

  bool succeeded() const { return state_ == State::Done; }  // credential received and WSC_Done sent
  bool failed() const { return state_ == State::Failed; }
  const Credential& credential() const { return cred_; }

 private:
  enum class State { Idle, Identity, WaitStart, WaitM2, WaitM4, WaitM6, WaitM8, Done, Failed };
  using Attrs = std::multimap<uint16_t, Bytes>;

  Bytes Wrap(const Bytes& eap);  // EAP packet -> EAPOL frame
  Bytes Response(uint8_t op, const Bytes& wsc);
  Bytes SendMsg(const Bytes& msg);  // OP_MSG, fragmenting if needed
  Bytes NextFragment();
  Bytes Fail(const std::string& why, bool nack = true);
  Bytes HandleEap(const uint8_t* eap, size_t len);
  Bytes HandleMsg(const Bytes& msg);
  bool CheckAuthenticator(const Bytes& msg);
  bool DecryptSettings(const Attrs& a, Attrs& out);
  void AddAuthenticator(Bytes& msg);
  void AddEncrypted(Bytes& msg, Bytes plain);
  Bytes BuildM1();
  Bytes BuildM3();
  Bytes BuildM5();
  Bytes BuildM7();

  EnrolleeConfig cfg_;
  MacAddr registrar_;
  Logger log_;
  State state_ = State::Idle;
  uint8_t lastReqId_ = 0;
  bool haveReq_ = false;
  Bytes lastResp_;  // EAP response to lastReqId_, resent on duplicate requests
  Bytes rx_;        // reassembly of fragmented WSC messages
  Bytes tx_;        // outgoing message still being fragmented
  size_t txOff_ = 0;
  uint8_t txId_ = 0;

  crypto::DhGroup5 dh_;
  Bytes lastMsg_;
  Bytes nonceE_, nonceR_, pkR_;
  Bytes authKey_, keyWrapKey_;
  Bytes psk1_, psk2_, es1_, es2_, rHash1_, rHash2_;
  Credential cred_;
};

}  // namespace net::wps
