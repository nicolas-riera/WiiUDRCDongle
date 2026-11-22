#pragma once
// 802.11 frame helpers: beacon / probe response construction with the
// Wii U specific IEs, IE parsing.
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace net {

using MacAddr = std::array<uint8_t, 6>;
inline constexpr MacAddr kBroadcast = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

enum : uint8_t {
  EID_SSID = 0, EID_RATES = 1, EID_DS = 3, EID_TIM = 5, EID_RSN = 48, EID_EXT_RATES = 50,
  EID_HT_CAP = 45, EID_HT_OP = 61, EID_EXT_CAP = 127, EID_VENDOR = 221,
};

// Frame control (first byte) values
enum : uint8_t {
  FC_ASSOC_REQ = 0x00, FC_ASSOC_RESP = 0x10, FC_REASSOC_REQ = 0x20, FC_REASSOC_RESP = 0x30,
  FC_PROBE_REQ = 0x40, FC_PROBE_RESP = 0x50, FC_BEACON = 0x80, FC_DISASSOC = 0xa0,
  FC_AUTH = 0xb0, FC_DEAUTH = 0xc0, FC_ACTION = 0xd0,
};

struct BssConfig {
  MacAddr bssid{};
  std::string ssid;
  bool hideSsid = false;      // beacon carries an all-zero SSID of the same length
  uint8_t channel = 36;
  uint16_t beaconInterval = 100;
  uint8_t dtimPeriod = 3;
  bool rsn = false;           // WPA2-PSK CCMP with Nintendo selectors (a4:c0:e1)
  std::vector<uint8_t> wpsIe;      // beacon WPS IE (dd ...) when pairing
  std::vector<uint8_t> probeWpsIe; // probe response WPS IE (dd ...) when pairing
};

struct Beacon {
  std::vector<uint8_t> frame;
  uint16_t timOffset = 0;
  uint8_t timLen = 6;
};

Beacon BuildBeacon(const BssConfig& c);
// Probe response: same body as the beacon, unicast, no TIM, real SSID.
std::vector<uint8_t> BuildProbeResponse(const BssConfig& c, const MacAddr& dst);

// IE blocks used in several frames
std::vector<uint8_t> RatesIe();
std::vector<uint8_t> RsnIeNintendo();
std::vector<uint8_t> HtCapIe();
std::vector<uint8_t> HtOpIe(uint8_t channel);
std::vector<uint8_t> WmmParamIe();

// Management frame header (24 bytes).
void PutMgmtHeader(std::vector<uint8_t>& f, uint8_t fc, const MacAddr& da, const MacAddr& sa, const MacAddr& bssid);

// Iterates over IEs in [p, p+n). Returns the IE body for `id` (and vendor OUI+type if given).
std::optional<std::span<const uint8_t>> FindIe(std::span<const uint8_t> ies, uint8_t id);
std::optional<std::span<const uint8_t>> FindVendorIe(std::span<const uint8_t> ies, uint32_t ouiType);

std::string MacStr(const MacAddr& m);
MacAddr MacAt(const uint8_t* p);

}  // namespace net
