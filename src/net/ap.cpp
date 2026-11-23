#include "net/ap.h"

#include <windows.h>

#include <cstring>
#include <algorithm>
#include <format>

namespace net {

using namespace std::chrono_literals;
using aic::lmac::MAC_CIPHER_CCMP;

namespace {
constexpr uint16_t kEthEapol = 0x888E;
constexpr int kMaxRetries = 4;
constexpr auto kRetryDelay = 1000ms;
constexpr auto kInactivityTimeout = 20s;

int64_t Qpc() {
  LARGE_INTEGER v;
  QueryPerformanceCounter(&v);
  return v.QuadPart;
}

std::string Hex(const MacAddr& m, size_t chars = 12) {
  std::string s = std::format("{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}", m[0], m[1], m[2], m[3], m[4], m[5]);
  return s.substr(0, chars);
}

aic::lmac::mac_htcapability ParseHtCap(std::span<const uint8_t> ie) {
  aic::lmac::mac_htcapability h{};
  if (ie.size() < 26) return h;
  h.ht_capa_info = (uint16_t)(ie[0] | (ie[1] << 8));
  h.a_mpdu_param = ie[2];
  memcpy(h.mcs_rate, &ie[3], 16);
  h.ht_extended_capa = (uint16_t)(ie[19] | (ie[20] << 8));
  h.tx_beamforming_capa = ie[21] | (ie[22] << 8) | (ie[23] << 16) | ((uint32_t)ie[24] << 24);
  h.asel_capa = ie[25];
  return h;
}
}  // namespace

AccessPoint::AccessPoint(aic::Wifi& wifi, core::EventLoop& loop, Logger log)
    : wifi_(wifi), loop_(loop), log_(std::move(log)) {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  qpcFreq_ = f.QuadPart;
}

AccessPoint::~AccessPoint() { Stop(); }

// ------------------------------------------------------------------ lifecycle

BssConfig AccessPoint::Bss(bool forProbe) const {
  BssConfig c;
  c.bssid = bssid_;
  c.channel = settings_.channel;
  c.beaconInterval = 100;
  c.dtimPeriod = 3;
  if (settings_.mode == ApSettings::Mode::Normal) {
    c.ssid = settings_.ssid;
    c.hideSsid = !forProbe;
    c.rsn = true;
  } else {
    // Console format: "WiiU" + MAC truncated to 11 hex digits + full MAC + "_STA1".
    c.ssid = "WiiU" + Hex(bssid_, 11) + Hex(bssid_) + "_STA1";
    c.wpsIe = wps::BuildWpsIe(wpsConfig, false);      // short, as the console's beacon
    c.probeWpsIe = wps::BuildWpsIe(wpsConfig, true);  // full, in probe responses
  }
  return c;
}

bool AccessPoint::Start(const ApSettings& s) {
  if (running_) Stop();
  settings_ = s;
  probesSeen_.clear();
  mgmtSeq_.clear();
  bssid_ = wifi_.mac();
  if (!ifaceAdded_) {
    if (!wifi_.AddInterface(aic::lmac::MM_AP, bssid_, &vif_)) return false;
    ifaceAdded_ = true;
  }
  wifi_.onFrame = [this](const aic::RxFrame& f) { OnFrame(f); };
  wifi_.onTxStatus = [this](uint32_t idx, uint32_t status) {
    if (settings_.mode == ApSettings::Mode::Pairing)
      Log(std::format("statut TX #{} : 0x{:08x}", idx, status));
    else if (!(status & 0x8))  // diagnostics: a frame the pad never acked (lost on air)
      Log(std::format("émission : trame non acquittée #{} (statut 0x{:08x})", idx, status));
  };
  // Diagnostics: firmware indications (power save changes, traffic requests...).
  wifi_.onIndication = [this, n = std::make_shared<std::atomic<int>>(0)](uint16_t id, const uint8_t* p, size_t len) {
    // TX credits per TID: sent once the firmware has its Block Ack
    // agreements with the pad (5.0 s after the association, its own timer).
    if (id == 0x140b) aggregating_ = true;
    if (++*n > 400) return;
    std::string hex;
    for (size_t i = 0; i < std::min<size_t>(len, 16); ++i) hex += std::format("{:02x} ", p[i]);
    Log(std::format("fw indication 0x{:04x} ({} B): {}", id, len, hex));
  };

  auto b = BuildBeacon(Bss(false));
  aic::ApConfig cfg;
  cfg.freq = (uint16_t)(5000 + 5 * s.channel);
  cfg.beaconInterval = 100;
  cfg.wpa2 = s.mode == ApSettings::Mode::Normal;
  cfg.beacon = b.frame;
  cfg.timOffset = b.timOffset;
  cfg.timLen = b.timLen;
  cfg.basicRates = {0x8c, 0x98, 0xb0};
  aic::lmac::apm_start_cfm cfm{};
  if (!wifi_.StartAp(vif_, cfg, &cfm)) return false;

  if (s.mode == ApSettings::Mode::Normal) {
    crypto::Random(gtk_.data(), gtk_.size());
    if (!wifi_.AddKey(vif_, 0xFF, false, gtk_.data(), 16, 1, MAC_CIPHER_CCMP, &gtkHwKey_))
      Log("installation de la clé de groupe impossible");
  }
  running_ = true;
  Log(std::format("point d'accès {} « {} », canal {}",
                  s.mode == ApSettings::Mode::Normal ? "normal (WPA2 Nintendo)" : "d'appairage (WPS)",
                  Bss(true).ssid, s.channel));
  return true;
}

uint8_t AccessPoint::StationIndex() {
  std::lock_guard l(staMutex_);
  for (auto& [mac, st] : stations_)
    if (st.staIdx != 0xFF) return st.staIdx;
  return 0xFF;
}

void AccessPoint::KickStations() {
  loop_.Post([this] {
    std::vector<MacAddr> macs;
    {
      std::lock_guard l(staMutex_);
      for (auto& [m, st] : stations_) macs.push_back(m);
    }
    for (auto& m : macs) RemoveStation(m, true, 4);  // reason 4: inactivity
  });
}

void AccessPoint::Stop() {
  if (!running_) return;
  std::vector<MacAddr> macs;
  {
    std::lock_guard l(staMutex_);
    for (auto& [m, st] : stations_) macs.push_back(m);
  }
  for (auto& m : macs) RemoveStation(m, true);
  loop_.Cancel(inactivityTimer_);
  inactivityTimer_ = 0;
  if (gtkHwKey_ != 0xFF) wifi_.DelKey(gtkHwKey_);
  gtkHwKey_ = 0xFF;
  wifi_.StopAp(vif_);
  running_ = false;
}

// ------------------------------------------------------------------ RX

void AccessPoint::OnFrame(const aic::RxFrame& f) {
  {
    int64_t hostUs = QpcUs(Qpc());
    int64_t off = (int64_t)f.tsf - hostUs;
    std::lock_guard l(tsfMutex_);
    if (!tsfValid_) {
      tsfValid_ = true;
      offCur_ = offPrev_ = off;
      offWinStart_ = hostUs;
    } else {
      if (hostUs - offWinStart_ > 1'000'000) {
        int64_t step = offCur_ - offPrev_;
        if (std::abs(step) > std::abs(tsfStepMaxUs.load())) tsfStepMaxUs = step;
        offPrev_ = offCur_;
        offCur_ = off;
        offWinStart_ = hostUs;
      } else if (off > offCur_) {
        offCur_ = off;
      }
    }
  }
  if (!running_ || f.len < 24) return;
  const uint8_t* d = f.data;
  uint8_t fc0 = d[0], fc1 = d[1];
  uint8_t type = (fc0 >> 2) & 3;

  if (type == 0) {  // management
    if (memcmp(d + 4, bssid_.data(), 6) != 0 && memcmp(d + 4, kBroadcast.data(), 6) != 0) return;
    loop_.Post([this, frame = std::vector<uint8_t>(d, d + f.len)]() mutable { OnMgmt(std::move(frame)); });
    return;
  }
  if (type != 2) return;
  MacAddr src = MacAt(d + 10);
  if (settings_.mode == ApSettings::Mode::Pairing) {
    // Diagnostics (pairing traffic is tiny): every data frame we receive.
    std::string hex;
    for (size_t i = 24; i < std::min<size_t>(f.len, 48); ++i) hex += std::format("{:02x}", d[i]);
    Log(std::format("données de {} fc={:02x}{:02x} len={} mpdu={} sta={} : {}", MacStr(src), fc0, fc1, f.len, f.isMpdu,
                    f.sta, hex));
  }
  if ((fc1 & 0x03) != 0x01) return;  // must be ToDS
  {
    std::lock_guard l(staMutex_);
    auto it = stations_.find(src);
    if (it == stations_.end()) return;
    it->second.lastSeen = std::chrono::steady_clock::now();
    if (f.rssi < 0) {
      // Smoothed signal level (dBm x16) of the last active station.
      int prev = rssiX16_.load();
      rssiX16_ = prev == 0 ? f.rssi * 16 : prev + (f.rssi * 16 - prev) / 32;
    }
    int sc = d[22] | (d[23] << 8);
    int tid = (fc0 & 0x80) && f.len >= 26 ? (d[24] & 0x0f) : 16;
    if (it->second.lastDataSeq[tid] == sc) return;  // retransmission / duplicate
    it->second.lastDataSeq[tid] = sc;
  }
  if (!(fc0 & 0x08) && (fc0 & 0xf0) == 0x40) return;  // null data (no QoS)
  size_t hdr = 24;
  bool qos = (fc0 & 0x80) != 0;
  if (qos) hdr += 2;
  if (qos && (fc1 & 0x80)) hdr += 4;  // HT control
  if (fc0 & 0x40) return;             // (QoS) null function: no payload
  if (f.decrStatus == aic::lmac::RX_DECR_CCMP128 || f.decrStatus == aic::lmac::RX_DECR_TKIP) hdr += 8;
  if (f.len < hdr + 8) return;
  const uint8_t* llc = d + hdr;
  if (llc[0] != 0xaa || llc[1] != 0xaa || llc[2] != 0x03) return;
  uint16_t ethertype = (uint16_t)((llc[6] << 8) | llc[7]);
  const uint8_t* payload = llc + 8;
  size_t len = f.len - hdr - 8;
  if (ethertype == kEthEapol) {
    loop_.Post([this, src, body = std::vector<uint8_t>(payload, payload + len)]() mutable {
      OnEapol(src, std::move(body));
    });
    return;
  }
  if (onPacket) onPacket(src, ethertype, payload, len, f.tsf);
}

void AccessPoint::OnMgmt(std::vector<uint8_t> f) {
  if (!running_) return;
  // Duplicate detection (802.11 §10.3.2.14): a retransmission carries the same
  // sequence control as the frame already received.
  if (f[0] != FC_PROBE_REQ && f[0] != FC_BEACON) {
    int sc = f[22] | (f[23] << 8);
    auto [it, fresh] = mgmtSeq_.try_emplace(MacAt(f.data() + 10), sc);
    if (!fresh && it->second == sc) return;
    it->second = sc;
  }
  switch (f[0]) {
    case FC_PROBE_REQ:
      HandleProbe(f.data(), f.size());
      break;
    case FC_AUTH:
      HandleAuth(f.data(), f.size());
      break;
    case FC_ASSOC_REQ:
      HandleAssoc(f.data(), f.size(), false);
      break;
    case FC_REASSOC_REQ:
      HandleAssoc(f.data(), f.size(), true);
      break;
    case FC_ACTION:
      HandleAction(f.data(), f.size());
      break;
    case FC_DISASSOC:
    case FC_DEAUTH: {
      MacAddr src = MacAt(f.data() + 10);
      uint16_t reason = f.size() >= 26 ? (uint16_t)(f[24] | (f[25] << 8)) : 0;
      uint64_t sent = wifi_.dataSinceKey;
      Log(std::format("{} : {} (raison {}), {} data frames (0x{:x}) sent to it since its key", MacStr(src),
                      f[0] == FC_DEAUTH ? "désauthentification" : "dissociation", reason, sent, sent));
      RemoveStation(src, false);
      break;
    }
    default:
      break;
  }
}

void AccessPoint::HandleProbe(const uint8_t* f, size_t n) {
  auto ssid = FindIe({f + 24, n - 24}, EID_SSID);
  BssConfig c = Bss(true);
  bool wildcard = !ssid || ssid->empty();
  bool match = ssid && ssid->size() == c.ssid.size() && memcmp(ssid->data(), c.ssid.data(), c.ssid.size()) == 0;
  bool answer = settings_.mode == ApSettings::Mode::Normal ? match : (wildcard || match);
  if (settings_.mode == ApSettings::Mode::Pairing) {
    // Diagnostics: log each (station, SSID) pair once.
    std::string who = MacStr(MacAt(f + 10)) + " « " + (ssid ? std::string(ssid->begin(), ssid->end()) : "") + " »";
    if (probesSeen_.insert(who).second)
      Log(std::format("sonde de {}{}", who, answer ? "" : " (ignorée)"));
  }
  if (!answer) return;
  auto resp = BuildProbeResponse(c, MacAt(f + 10));
  wifi_.SendMgmt(vif_, 0xFF, resp.data(), resp.size());
}

void AccessPoint::HandleAction(const uint8_t* f, size_t n) {
  // Block Ack setup (category 3). The GamePad asks for an RX agreement right
  // after associating; the fullmac firmware doesn't answer, so decline it
  // (status 37): the GamePad then sends without aggregation, which is all
  // standard 802.11. Its few uplink packets don't need A-MPDU.
  if (n >= 26 && f[24] == 3)  // diagnostics: Block Ack handshake timing
    Log(std::format("{} : action Block Ack {} ({} bytes)", MacStr(MacAt(f + 10)), f[25], n));
  if (n < 24 + 9 || f[24] != 3 || f[25] != 0) return;  // ADDBA Request only
  MacAddr src = MacAt(f + 10);
  uint8_t sta = 0xFF;
  {
    std::lock_guard l(staMutex_);
    auto it = stations_.find(src);
    if (it == stations_.end()) return;
    sta = it->second.staIdx;
  }
  std::vector<uint8_t> r;
  PutMgmtHeader(r, FC_ACTION, src, bssid_, bssid_);
  r.insert(r.end(), {3, 1, f[26], 37, 0, f[27], f[28], f[29], f[30]});  // ADDBA Response: token, status, params, timeout
  wifi_.SendMgmt(vif_, sta, r.data(), r.size());
  Log(std::format("{} : demande Block Ack (TID {}) refusée", MacStr(src), (f[27] >> 2) & 0x0f));
}

void AccessPoint::HandleAuth(const uint8_t* f, size_t n) {
  if (n < 30) return;
  MacAddr src = MacAt(f + 10);
  uint16_t alg = (uint16_t)(f[24] | (f[25] << 8)), seq = (uint16_t)(f[26] | (f[27] << 8));
  if (seq != 1) return;
  bool known;
  {
    std::lock_guard l(staMutex_);
    known = stations_.count(src) != 0;
  }
  if (known) RemoveStation(src, false);
  std::vector<uint8_t> r;
  PutMgmtHeader(r, FC_AUTH, src, bssid_, bssid_);
  uint16_t status = alg == 0 ? 0 : 13;  // 13: unsupported algorithm
  r.insert(r.end(), {(uint8_t)alg, (uint8_t)(alg >> 8), 2, 0, (uint8_t)status, (uint8_t)(status >> 8)});
  wifi_.SendMgmt(vif_, 0xFF, r.data(), r.size());
  Log(std::format("{} : authentification (algorithme {})", MacStr(src), alg));
}

void AccessPoint::HandleAssoc(const uint8_t* f, size_t n, bool reassoc) {
  size_t fixed = 24 + 4 + (reassoc ? 6 : 0);
  if (n < fixed) return;
  MacAddr src = MacAt(f + 10);
  std::span<const uint8_t> ies(f + fixed, n - fixed);
  BssConfig c = Bss(true);

  auto ssid = FindIe(ies, EID_SSID);
  uint16_t status = 0;
  if (!ssid || ssid->size() != c.ssid.size() || memcmp(ssid->data(), c.ssid.data(), c.ssid.size()) != 0)
    status = 1;  // unspecified failure
  if (settings_.mode == ApSettings::Mode::Normal && !FindIe(ies, EID_RSN)) status = 43;  // invalid AKMP

  {
    bool known;
    {
      std::lock_guard l(staMutex_);
      known = stations_.count(src) != 0;
    }
    if (known) RemoveStation(src, false);
  }

  aic::StationParams p;
  p.mac = src;
  if (auto r = FindIe(ies, EID_RATES)) p.rates.assign(r->begin(), r->end());
  if (auto r = FindIe(ies, EID_EXT_RATES)) p.rates.insert(p.rates.end(), r->begin(), r->end());
  if (auto ht = FindIe(ies, EID_HT_CAP); ht && ht->size() >= 26) {
    p.ht = true;
    p.htCap = ParseHtCap(*ht);
  }
  auto wmm = FindVendorIe(ies, 0x0050f202);
  if (wmm && wmm->size() >= 7) {
    p.qos = true;
    uint8_t qosInfo = (*wmm)[6];
    p.uapsdQueues = qosInfo & 0x0f;
    p.maxSp = (qosInfo >> 5) & 3;
  }
  p.aid = nextAid_;
  nextAid_ = (uint16_t)(nextAid_ % 2007 + 1);

  Station st;
  st.mac = src;
  st.aid = p.aid;
  st.qos = p.qos;
  st.lastSeen = std::chrono::steady_clock::now();
  if (status == 0 && !wifi_.AddStation(vif_, p, &st.staIdx)) status = 17;  // AP unable to handle more

  // Association response
  std::vector<uint8_t> r;
  PutMgmtHeader(r, reassoc ? FC_REASSOC_RESP : FC_ASSOC_RESP, src, bssid_, bssid_);
  uint16_t cap = 0x0001 | (settings_.mode == ApSettings::Mode::Normal ? 0x0010 : 0);
  uint16_t aid = (uint16_t)(p.aid | 0xC000);
  r.insert(r.end(), {(uint8_t)cap, (uint8_t)(cap >> 8), (uint8_t)status, (uint8_t)(status >> 8), (uint8_t)aid,
                     (uint8_t)(aid >> 8)});
  auto rates = RatesIe();
  r.insert(r.end(), rates.begin(), rates.end());
  if (status == 0) {
    auto ht = HtCapIe();
    r.insert(r.end(), ht.begin(), ht.end());
    auto op = HtOpIe(settings_.channel);
    r.insert(r.end(), op.begin(), op.end());
    if (p.qos) {
      auto w = WmmParamIe();
      r.insert(r.end(), w.begin(), w.end());
    }
  }
  wifi_.SendMgmt(vif_, status == 0 ? st.staIdx : 0xFF, r.data(), r.size());
  Log(std::format("{} : association {} (sta {}, aid {}, HT {}, WMM {})", MacStr(src),
                  status == 0 ? "acceptée" : std::format("refusée ({})", status), st.staIdx, p.aid, p.ht, p.qos));
  if (status != 0) return;
  aggregating_ = false;

  if (settings_.mode == ApSettings::Mode::Normal) {
    st.wpa = std::make_unique<wpa::Authenticator>(bssid_, src, settings_.psk, RsnIeNintendo(), gtk_, 1, true,
                                                  [this](const std::string& s) { Log(s); });
  } else {
    st.wps = std::make_unique<wps::Registrar>(wpsConfig, src, [this](const std::string& s) { Log(s); });
  }
  {
    std::lock_guard l(staMutex_);
    stations_[src] = std::move(st);
  }
  if (!inactivityTimer_) inactivityTimer_ = loop_.After(3s, [this] { CheckInactivity(); });

  // Kick off the security exchange. WPA: message 1 right after the
  // association response (as the console). WPS: the GamePad sends EAPOL-Start
  // about 1 s after associating and the console waits for it; only start the
  // EAP exchange ourselves if it doesn't come.
  bool wps = settings_.mode == ApSettings::Mode::Pairing;
  loop_.After(wps ? 2000ms : 20ms, [this, src] {
    std::lock_guard l(staMutex_);
    auto it = stations_.find(src);
    if (it == stations_.end()) return;
    Station& s = it->second;
    if (s.wpa) {
      SendEapol(s, 3, s.wpa->Message1());
    } else if (s.wps) {
      if (s.wps->started()) return;  // EAPOL-Start already received
      SendEapol(s, 0, s.wps->Begin());
    }
    ArmRetry(src);
  });
}

// ------------------------------------------------------------------ EAPOL

void AccessPoint::SendEapol(Station& st, uint8_t type, const std::vector<uint8_t>& body) {
  std::vector<uint8_t> frame;
  if (type == 3) {
    frame = body;  // already a full EAPOL-Key frame
  } else {
    frame = {1, type, (uint8_t)(body.size() >> 8), (uint8_t)body.size()};  // EAPOL v1 (Wii U pairing config)
    frame.insert(frame.end(), body.begin(), body.end());
  }
  bool ok = wifi_.SendData(vif_, st.staIdx, 7, st.mac, bssid_, kEthEapol, frame.data(), frame.size());
  if (settings_.mode == ApSettings::Mode::Pairing)
    Log(std::format("EAPOL type {} ({} octets) envoyé à {} (sta {}){}", type, frame.size(), MacStr(st.mac), st.staIdx,
                    ok ? "" : " : ÉCHEC USB"));
}

void AccessPoint::ArmRetry(const MacAddr& mac) {
  // caller holds staMutex_
  auto it = stations_.find(mac);
  if (it == stations_.end()) return;
  loop_.Cancel(it->second.retryTimer);
  if (it->second.wps) {
    // The enrollee drives WPS retransmissions; just bound the whole exchange.
    it->second.retryTimer = loop_.After(30s, [this, mac] {
      Log(std::format("{} : appairage WPS trop long, abandon", MacStr(mac)));
      if (onPairingResult) onPairingResult(mac, false);
      RemoveStation(mac, true, 1);
    });
    return;
  }
  it->second.retryTimer = loop_.After(kRetryDelay, [this, mac] {
    bool drop = false;
    {
      std::lock_guard l(staMutex_);
      auto it2 = stations_.find(mac);
      if (it2 == stations_.end() || it2->second.authorized) return;
      Station& s = it2->second;
      s.retryTimer = 0;
      if (++s.retries > kMaxRetries) {
        drop = true;
      } else if (s.wpa) {
        SendEapol(s, 3, s.wpa->Retransmit());
        ArmRetry(mac);
      }
    }
    if (drop) {
      Log(std::format("{} : pas de réponse, déconnexion", MacStr(mac)));
      RemoveStation(mac, true, 15);  // 4-way handshake timeout
    }
  });
}

void AccessPoint::OnEapol(const MacAddr& src, std::vector<uint8_t> body) {
  if (body.size() < 4) return;
  uint8_t type = body[1];
  bool connected = false, pairingDone = false, pairingOk = false;
  {
    std::lock_guard l(staMutex_);
    auto it = stations_.find(src);
    if (it == stations_.end()) return;
    Station& st = it->second;
    if (st.wpa && type == 3) {
      bool done = false;
      auto reply = st.wpa->OnEapol(body.data(), body.size(), done);
      if (!reply.empty()) {
        SendEapol(st, 3, reply);
        st.retries = 0;
        ArmRetry(src);
      }
      if (done) {
        loop_.Cancel(st.retryTimer);
        st.retryTimer = 0;
        if (!wifi_.AddKey(vif_, st.staIdx, true, st.wpa->tk(), 16, 0, MAC_CIPHER_CCMP, &st.hwKey))
          Log("installation de la clé de session impossible");
        wifi_.SetControlPort(st.staIdx, true);
        st.authorized = true;
        connected = true;
      }
    } else if (st.wps) {
      std::vector<uint8_t> reply;
      if (type == 1)  // EAPOL-Start
        reply = st.wps->Begin();
      else if (type == 0)
        reply = st.wps->OnEap(body.data() + 4, body.size() - 4);
      if (!reply.empty()) {
        SendEapol(st, 0, reply);
        st.retries = 0;
        ArmRetry(src);
      }
      if (st.wps->succeeded() || st.wps->failed()) {
        loop_.Cancel(st.retryTimer);
        st.retryTimer = 0;
        pairingDone = true;
        pairingOk = st.wps->succeeded();
      }
    }
  }
  if (connected) {
    Log(std::format("{} : connecté (WPA2 Nintendo)", MacStr(src)));
    if (onConnected) onConnected(src);
  }
  if (pairingDone) {
    if (onPairingResult) onPairingResult(src, pairingOk);
    loop_.After(500ms, [this, src] { RemoveStation(src, true, 3); });
  }
}

// ------------------------------------------------------------------ stations

void AccessPoint::RemoveStation(const MacAddr& mac, bool sendDeauth, uint16_t reason) {
  Station st;
  {
    std::lock_guard l(staMutex_);
    auto it = stations_.find(mac);
    if (it == stations_.end()) return;
    st = std::move(it->second);
    stations_.erase(it);
  }
  loop_.Cancel(st.retryTimer);
  if (sendDeauth) {
    std::vector<uint8_t> d;
    PutMgmtHeader(d, FC_DEAUTH, mac, bssid_, bssid_);
    d.push_back((uint8_t)reason);
    d.push_back((uint8_t)(reason >> 8));
    wifi_.SendMgmt(vif_, st.staIdx, d.data(), d.size());
  }
  if (st.hwKey != 0xFF) wifi_.DelKey(st.hwKey);
  if (st.staIdx != 0xFF) wifi_.DelStation(st.staIdx);
  if (st.authorized && onDisconnected) onDisconnected(mac);
}

void AccessPoint::CheckInactivity() {
  inactivityTimer_ = 0;
  std::vector<MacAddr> stale;
  bool any;
  {
    std::lock_guard l(staMutex_);
    auto now = std::chrono::steady_clock::now();
    for (auto& [m, s] : stations_)
      if (now - s.lastSeen > kInactivityTimeout) stale.push_back(m);
    any = stations_.size() > stale.size();
  }
  for (auto& m : stale) {
    Log(std::format("{} : inactif, déconnexion", MacStr(m)));
    RemoveStation(m, true, 4);  // inactivity
  }
  if (any && running_) inactivityTimer_ = loop_.After(3s, [this] { CheckInactivity(); });
}

// ------------------------------------------------------------------ TX / TSF

bool AccessPoint::SendRaw(const std::vector<uint8_t>& frame) {
  if (vif_ == 0xFF) return false;
  return wifi_.SendMgmt(vif_, 0xFF, frame.data(), frame.size(), true);
}

bool AccessPoint::Send(const MacAddr& dst, uint16_t ethertype, const uint8_t* payload, size_t len, uint8_t tid) {
  uint8_t staIdx;
  bool qos;
  {
    std::lock_guard l(staMutex_);
    auto it = stations_.find(dst);
    if (it == stations_.end() || !it->second.authorized) return false;
    staIdx = it->second.staIdx;
    qos = it->second.qos;
  }
  return wifi_.SendData(vif_, staIdx, qos ? tid : 0, dst, bssid_, ethertype, payload, len);
}

uint64_t AccessPoint::TsfNow() const { return TsfAtQpc(Qpc()); }

uint64_t AccessPoint::TsfAtQpc(int64_t qpc) const {
  std::lock_guard l(tsfMutex_);
  if (!tsfValid_) return 0;
  return (uint64_t)(QpcUs(qpc) + std::max(offCur_, offPrev_));
}

}  // namespace net
