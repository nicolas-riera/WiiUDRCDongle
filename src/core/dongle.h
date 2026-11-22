#pragma once
// Top-level backend object: owns the dongle (USB bring-up, radio), the access
// point, the IP stack and the GamePad session, and remembers the pairing.
#include "aic/wifi.h"
#include "core/event_loop.h"
#include "drc/session.h"
#include "net/ap.h"
#include "net/ip.h"
#include "video/streamer.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace core {

struct Pairing {
  std::string ssid;                 // "WiiU" + hex(bssid)
  std::array<uint8_t, 32> psk{};
  net::MacAddr pad{};               // GamePad MAC (after pairing)
  bool valid = false;
};

class Dongle {
 public:
  using Logger = std::function<void(const std::string&)>;
  explicit Dongle(Logger log);
  ~Dongle();

  // Finds the dongle, switches it out of storage mode, boots the firmware if
  // needed and initializes the radio. `fwDir` holds the AIC firmware files.
  bool Open(const std::filesystem::path& fwDir);
  void Close();

  // Pairing: symbols are 4 digits 0-3 (♠ ♥ ♦ ♣), as typed on the GamePad.
  bool StartPairing(const std::string& symbols);
  // Normal mode with the stored pairing.
  bool StartNormal();

  bool hasPairing() const { return pairing_.valid; }
  const Pairing& pairing() const { return pairing_; }
  static std::filesystem::path StoreDir();

  drc::Session& session() { return *session_; }
  aic::Wifi& wifi() { return *wifi_; }
  net::AccessPoint& ap() { return *ap_; }
  video::Streamer& video() { return *video_; }
  EventLoop& loop() { return loop_; }

  // Events (loop thread unless noted)
  std::function<void(bool ok)> onPairingDone;
  std::function<void(const net::MacAddr&)> onPadConnected;  // session started
  std::function<void()> onPadDisconnected;

 private:
  bool LoadPairing();
  bool SavePairing() const;
  void StopSession();
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  Logger log_;
  EventLoop loop_;
  std::unique_ptr<aic::Wifi> wifi_;
  std::unique_ptr<net::AccessPoint> ap_;
  std::unique_ptr<net::IpStack> ip_;
  std::unique_ptr<drc::Session> session_;
  std::unique_ptr<video::Streamer> video_;
  Pairing pairing_;
  Pairing pending_;  // credentials being handed out during pairing
  bool pairingMode_ = false;
};

// "0123" -> "♠♥♦♣"
std::string SymbolsToText(const std::string& digits);

}  // namespace core
