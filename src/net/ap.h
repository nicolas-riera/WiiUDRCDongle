#pragma once
// Access point logic ("hostapd lite") on top of the AIC fullmac driver:
// probe/auth/assoc handling, WPS pairing or Nintendo WPA2 handshake, key
// installation, station lifetime, data frame dispatch and TSF tracking.
//
// Management and EAPOL processing run on the event loop thread; data frames
// are dispatched directly from the radio RX thread (low latency).
#include "aic/wifi.h"
#include "core/event_loop.h"
#include "net/ieee80211.h"
#include "net/wpa.h"
#include "net/wps.h"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace net {

struct ApSettings {
  enum class Mode { Normal, Pairing } mode = Mode::Normal;
  uint8_t channel = 44;  // the console's channel in the reference capture
  // Normal mode: hidden SSID, WPA2-PSK with Nintendo selectors.
  std::string ssid;                // "WiiU" + hex(bssid)
  std::array<uint8_t, 32> psk{};   // raw PSK (= PMK)
  // Pairing mode: open AP "WiiU..._STA1" with WPS (PIN).
  std::string pin;                 // 8 digits
};

class AccessPoint {
 public:
  using Logger = std::function<void(const std::string&)>;
  AccessPoint(aic::Wifi& wifi, core::EventLoop& loop, Logger log);
  ~AccessPoint();

  bool Start(const ApSettings& s);
  void Stop();
  bool running() const { return running_; }
  const MacAddr& bssid() const { return bssid_; }
  const ApSettings& settings() const { return settings_; }

  // Data plane (thread-safe). `tid` selects the WMM queue (5 = video, 6 = voice).
  // A complete 802.11 frame, sent as is (no station, no hardware encryption).
  bool SendRaw(const std::vector<uint8_t>& frame);
  bool Send(const MacAddr& dst, uint16_t ethertype, const uint8_t* payload, size_t len, uint8_t tid = 0);

  // Estimated radio TSF (µs) now / at a given QueryPerformanceCounter value.
  // TSF - host clock offset taken from RX descriptors; host-side delays only
  // make a sample look later, so the largest offset of the last ~1 s wins.
  uint64_t TsfNow() const;
  uint64_t DataSinceKey() const { return wifi_.dataSinceKey; }
  int TxInFlight() const { return wifi_.txInFlight; }
  int TxDelayUs() const { return wifi_.txDelayUs; }
  // The firmware aggregates its frames to the pad (A-MPDU), ~5 s after it associated.
  bool Aggregating() const { return aggregating_; }
  uint64_t TsfAtQpc(int64_t qpc) const;
  // Smoothed RSSI (dBm) of frames from associated stations, 0 if none yet.
  int StationRssi() const { return rssiX16_.load() / 16; }
  // Firmware station index of the (first) associated station, 0xFF if none.
  // It changes at every association (0, 1, 2...).
  uint8_t StationIndex();
  // Deauthenticates every station (they reconnect by themselves).
  void KickStations();

  // Callbacks
  std::function<void(const MacAddr& src, uint16_t ethertype, const uint8_t* payload, size_t len, uint64_t tsf)>
      onPacket;                                              // RX thread
  std::function<void(const MacAddr&)> onConnected;           // loop thread: authorized station
  std::function<void(const MacAddr&)> onDisconnected;        // loop thread
  std::function<void(const MacAddr&, bool ok)> onPairingResult;  // loop thread

  // Credentials handed out during pairing (filled by the caller).
  wps::Config wpsConfig;

 private:
  struct Station {
    MacAddr mac{};
    uint8_t staIdx = 0xFF;
    uint16_t aid = 0;
    bool qos = false;
    bool authorized = false;
    uint8_t hwKey = 0xFF;
    std::unique_ptr<wpa::Authenticator> wpa;
    std::unique_ptr<wps::Registrar> wps;
    core::EventLoop::TimerId retryTimer = 0;
    int retries = 0;
    std::chrono::steady_clock::time_point lastSeen;
    std::array<int, 17> lastDataSeq;  // per TID (16 = non-QoS), duplicate detection
    Station() { lastDataSeq.fill(-1); }
  };

  void OnFrame(const aic::RxFrame& f);           // RX thread
  void OnMgmt(std::vector<uint8_t> frame);       // loop
  void OnEapol(const MacAddr& src, std::vector<uint8_t> body);  // loop
  void HandleProbe(const uint8_t* f, size_t n);
  void HandleAuth(const uint8_t* f, size_t n);
  void HandleAction(const uint8_t* f, size_t n);
  void HandleAssoc(const uint8_t* f, size_t n, bool reassoc);
  void RemoveStation(const MacAddr& mac, bool sendDeauth, uint16_t reason = 3);
  void SendEapol(Station& st, uint8_t type, const std::vector<uint8_t>& body);
  void ArmRetry(const MacAddr& mac);
  void CheckInactivity();
  std::vector<uint8_t> BeaconTail() const;
  BssConfig Bss(bool forProbe) const;
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  aic::Wifi& wifi_;
  core::EventLoop& loop_;
  Logger log_;
  ApSettings settings_;
  std::map<MacAddr, int> mgmtSeq_;  // last management sequence control per source (loop thread)
  std::set<std::string> probesSeen_;  // pairing diagnostics: (mac, ssid) already logged
  MacAddr bssid_{};
  uint8_t vif_ = 0xFF;
  bool ifaceAdded_ = false;
  std::atomic<bool> running_{false};
  std::array<uint8_t, 16> gtk_{};
  uint8_t gtkHwKey_ = 0xFF;
  uint16_t nextAid_ = 1;

  std::mutex staMutex_;                       // guards stations_ for the data path
  std::map<MacAddr, Station> stations_;
  core::EventLoop::TimerId inactivityTimer_ = 0;

  // TSF correlation
  mutable std::mutex tsfMutex_;
  int64_t qpcFreq_ = 1;
  std::atomic<int> rssiX16_{0};
  int64_t QpcUs(int64_t qpc) const { return qpc / qpcFreq_ * 1'000'000 + qpc % qpcFreq_ * 1'000'000 / qpcFreq_; }
  bool tsfValid_ = false;
  std::atomic<bool> aggregating_{false};
  int64_t offCur_ = 0, offPrev_ = 0;  // TSF - host µs, max over current / previous window
  int64_t offWinStart_ = 0;           // host µs
 public:
  // Largest change of the TSF offset between two 1 s windows since last read
  // (diagnostics: the pad refuses frames stamped ~2 ms off).
  std::atomic<int64_t> tsfStepMaxUs{0};
 private:
};

}  // namespace net
