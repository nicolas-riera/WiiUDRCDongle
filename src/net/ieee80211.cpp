#include "net/ieee80211.h"

#include <cstring>
#include <format>

namespace net {

std::string MacStr(const MacAddr& m) {
  return std::format("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", m[0], m[1], m[2], m[3], m[4], m[5]);
}

MacAddr MacAt(const uint8_t* p) {
  MacAddr m;
  memcpy(m.data(), p, 6);
  return m;
}

void PutMgmtHeader(std::vector<uint8_t>& f, uint8_t fc, const MacAddr& da, const MacAddr& sa, const MacAddr& bssid) {
  f.push_back(fc);
  f.push_back(0);
  f.push_back(0);  // duration (filled by HW)
  f.push_back(0);
  f.insert(f.end(), da.begin(), da.end());
  f.insert(f.end(), sa.begin(), sa.end());
  f.insert(f.end(), bssid.begin(), bssid.end());
  f.push_back(0);  // sequence control (filled by HW)
  f.push_back(0);
}

static void Ie(std::vector<uint8_t>& f, uint8_t id, std::initializer_list<uint8_t> body) {
  f.push_back(id);
  f.push_back((uint8_t)body.size());
  f.insert(f.end(), body.begin(), body.end());
}

std::vector<uint8_t> RatesIe() {
  // 5 GHz OFDM rates; 6, 12, 24 Mbit/s basic.
  return {EID_RATES, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
}

std::vector<uint8_t> RsnIeNintendo() {
  return {EID_RSN, 20,
          0x01, 0x00,              // version 1
          0xa4, 0xc0, 0xe1, 0x04,  // group: CCMP (Nintendo OUI)
          0x01, 0x00, 0xa4, 0xc0, 0xe1, 0x04,  // pairwise: CCMP
          0x01, 0x00, 0xa4, 0xc0, 0xe1, 0x02,  // AKM: PSK
          0x08, 0x00};             // RSN capabilities, as the console (4 PTKSA replay counters)
}

std::vector<uint8_t> HtCapIe() {
  std::vector<uint8_t> f = {EID_HT_CAP, 26};
  uint16_t capInfo = 0x000c;  // SM power save disabled (hostapd default)
  f.push_back((uint8_t)capInfo);
  f.push_back((uint8_t)(capInfo >> 8));
  // A-MPDU parameters as the console: 16 KiB at most, 8 µs spacing (0x19).
  // With 64 KiB (0x17) the pad sent its camera in aggregates 4 times bigger
  // than to the console; hundreds of its packets came out of order (resent)
  // and every minute or so it stopped sending anything for ~2.5 s, input
  // included ("signal disturbed"), 2026-11-23 23:23 (console capture 22:50).
  f.push_back(0x19);
  uint8_t mcs[16] = {0xff};  // MCS 0-7
  mcs[12] = 0x01;            // TX MCS set defined
  f.insert(f.end(), mcs, mcs + 16);
  f.insert(f.end(), {0, 0, 0, 0, 0, 0, 0});  // ext caps (2), TxBF (4), ASEL (1)
  return f;
}

std::vector<uint8_t> HtOpIe(uint8_t channel) {
  std::vector<uint8_t> f = {EID_HT_OP, 22, channel, 0x00 /* 20 MHz */, 0x00, 0x00, 0x00, 0x00};
  f.resize(2 + 22, 0);  // basic MCS set: empty
  return f;
}

std::vector<uint8_t> WmmParamIe() {
  // hostapd wiiu_ap_*.conf: AIFSN / ECWmin / ECWmax / TXOP(32 µs units)
  struct Ac { uint8_t aci, aifsn, ecwmin, ecwmax; uint16_t txop; };
  const Ac acs[4] = {{0, 2, 4, 5, 47}, {1, 7, 4, 10, 0}, {2, 3, 4, 5, 94}, {3, 3, 4, 5, 47}};  // BE BK VI VO
  std::vector<uint8_t> f = {EID_VENDOR, 24, 0x00, 0x50, 0xf2, 0x02, 0x01, 0x01,
                            0x86,  // QoS info: U-APSD supported, param set count 6 (as the console)
                            0x00}; // reserved
  for (const Ac& a : acs) {
    f.push_back((uint8_t)((a.aci << 5) | a.aifsn));
    f.push_back((uint8_t)((a.ecwmax << 4) | a.ecwmin));
    f.push_back((uint8_t)a.txop);
    f.push_back((uint8_t)(a.txop >> 8));
  }
  return f;
}

static void PutFixed(std::vector<uint8_t>& f, const BssConfig& c) {
  f.insert(f.end(), 8, 0);  // timestamp (HW)
  f.push_back((uint8_t)c.beaconInterval);
  f.push_back((uint8_t)(c.beaconInterval >> 8));
  uint16_t cap = 0x0001 | (c.rsn ? 0x0010 : 0);  // ESS, privacy
  f.push_back((uint8_t)cap);
  f.push_back((uint8_t)(cap >> 8));
}

// IE order and vendor IEs copied from a real console (Broadcom-based):
//   beacon:     [TIM] RSN HTcap HTop 00:90:4c(7) [WPS] 00:10:18 WMM
//   probe resp:       RSN HTcap HTop [a4:c0:e1:f5, WPS full] 00:10:18 WMM
static void PutTail(std::vector<uint8_t>& f, const BssConfig& c, bool probe) {
  if (c.rsn) {
    auto r = RsnIeNintendo();
    f.insert(f.end(), r.begin(), r.end());
  }
  auto ht = HtCapIe();
  f.insert(f.end(), ht.begin(), ht.end());
  auto op = HtOpIe(c.channel);
  f.insert(f.end(), op.begin(), op.end());
  if (!probe) f.insert(f.end(), {EID_VENDOR, 8, 0x00, 0x90, 0x4c, 0x07, 0x00, 0x45, 0x55, 0x17});
  const auto& wps = probe && !c.probeWpsIe.empty() ? c.probeWpsIe : c.wpsIe;
  if (!wps.empty()) {
    if (probe) f.insert(f.end(), {EID_VENDOR, 5, 0xa4, 0xc0, 0xe1, 0xf5, 0x00});
    f.insert(f.end(), wps.begin(), wps.end());
  }
  f.insert(f.end(), {EID_VENDOR, 9, 0x00, 0x10, 0x18, 0x02, 0x00, 0x00, 0x04, 0x00, 0x00});
  auto wmm = WmmParamIe();
  f.insert(f.end(), wmm.begin(), wmm.end());
}

Beacon BuildBeacon(const BssConfig& c) {
  Beacon b;
  auto& f = b.frame;
  PutMgmtHeader(f, FC_BEACON, kBroadcast, c.bssid, c.bssid);
  PutFixed(f, c);
  f.push_back(EID_SSID);
  f.push_back((uint8_t)c.ssid.size());
  if (c.hideSsid)
    f.insert(f.end(), c.ssid.size(), 0);
  else
    f.insert(f.end(), c.ssid.begin(), c.ssid.end());
  auto rates = RatesIe();
  f.insert(f.end(), rates.begin(), rates.end());
  b.timOffset = (uint16_t)f.size();
  Ie(f, EID_TIM, {0, c.dtimPeriod, 0, 0});
  b.timLen = 6;
  PutTail(f, c, false);
  return b;
}

std::vector<uint8_t> BuildProbeResponse(const BssConfig& c, const MacAddr& dst) {
  std::vector<uint8_t> f;
  PutMgmtHeader(f, FC_PROBE_RESP, dst, c.bssid, c.bssid);
  PutFixed(f, c);
  f.push_back(EID_SSID);
  f.push_back((uint8_t)c.ssid.size());
  f.insert(f.end(), c.ssid.begin(), c.ssid.end());
  auto rates = RatesIe();
  f.insert(f.end(), rates.begin(), rates.end());
  PutTail(f, c, true);
  return f;
}

std::optional<std::span<const uint8_t>> FindIe(std::span<const uint8_t> ies, uint8_t id) {
  size_t i = 0;
  while (i + 2 <= ies.size()) {
    uint8_t eid = ies[i], len = ies[i + 1];
    if (i + 2 + len > ies.size()) break;
    if (eid == id) return ies.subspan(i + 2, len);
    i += 2 + len;
  }
  return std::nullopt;
}

std::optional<std::span<const uint8_t>> FindVendorIe(std::span<const uint8_t> ies, uint32_t ouiType) {
  size_t i = 0;
  while (i + 2 <= ies.size()) {
    uint8_t eid = ies[i], len = ies[i + 1];
    if (i + 2 + len > ies.size()) break;
    if (eid == EID_VENDOR && len >= 4) {
      uint32_t v = ((uint32_t)ies[i + 2] << 24) | (ies[i + 3] << 16) | (ies[i + 4] << 8) | ies[i + 5];
      if (v == ouiType) return ies.subspan(i + 2, len);
    }
    i += 2 + len;
  }
  return std::nullopt;
}

}  // namespace net
