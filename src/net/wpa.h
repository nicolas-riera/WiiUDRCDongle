#pragma once
// WPA2-PSK 4-way handshake, authenticator side (we are the AP).
// Nintendo variant: PTK rotated 3 bytes left right after the PRF.
#include "net/crypto.h"
#include "net/ieee80211.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace net::wpa {

using Bytes = std::vector<uint8_t>;

class Authenticator {
 public:
  using Logger = std::function<void(const std::string&)>;
  Authenticator(const MacAddr& aa, const MacAddr& spa, const std::array<uint8_t, 32>& pmk, Bytes apRsnIe,
                const std::array<uint8_t, 16>& gtk, uint8_t gtkIdx, bool nintendo, Logger log);

  Bytes Message1();       // EAPOL frame (version..)
  Bytes Retransmit();     // same message again, new replay counter
  // Processes an EAPOL-Key frame from the supplicant. Returns the frame to
  // send (M3) or empty. `done` becomes true once M4 is verified.
  Bytes OnEapol(const uint8_t* p, size_t n, bool& done);

  const uint8_t* tk() const { return ptk_.data() + 32; }  // 16-byte temporal key
  int attempts() const { return attempts_; }

 private:
  Bytes BuildKey(uint16_t info, const Bytes& keyData, bool mic);
  bool CheckMic(const uint8_t* p, size_t n) const;

  MacAddr aa_, spa_;
  std::array<uint8_t, 32> pmk_;
  Bytes rsnIe_;
  std::array<uint8_t, 16> gtk_;
  uint8_t gtkIdx_;
  bool nintendo_;
  Logger log_;
  std::array<uint8_t, 32> anonce_{};
  std::array<uint8_t, 48> ptk_{};
  bool ptkValid_ = false;
  uint64_t replay_ = 0;
  int stage_ = 0;  // 1 = M1 sent, 3 = M3 sent, 4 = done
  int attempts_ = 0;
  uint16_t lastInfo_ = 0;
  Bytes lastData_;
  bool lastMic_ = false;
  uint64_t stageReplay_ = 0;  // first replay counter used in the current stage
};

}  // namespace net::wpa
