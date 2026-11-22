#include "net/wps.h"

#include <cstring>
#include <format>

namespace net::wps {

using crypto::Span;

namespace {
enum : uint16_t {
  ATTR_AUTH_TYPE = 0x1003, ATTR_AUTH_TYPE_FLAGS = 0x1004, ATTR_AUTHENTICATOR = 0x1005, ATTR_CONFIG_METHODS = 0x1008,
  ATTR_CONFIG_ERROR = 0x1009, ATTR_CONN_TYPE_FLAGS = 0x100d, ATTR_CRED = 0x100e, ATTR_ENCR_TYPE = 0x100f,
  ATTR_ENCR_TYPE_FLAGS = 0x1010, ATTR_DEV_NAME = 0x1011, ATTR_DEV_PASSWORD_ID = 0x1012, ATTR_E_HASH1 = 0x1014,
  ATTR_E_HASH2 = 0x1015, ATTR_E_SNONCE1 = 0x1016, ATTR_E_SNONCE2 = 0x1017, ATTR_ENCR_SETTINGS = 0x1018,
  ATTR_ENROLLEE_NONCE = 0x101a, ATTR_KEY_WRAP_AUTH = 0x101e, ATTR_MAC_ADDR = 0x1020, ATTR_MANUFACTURER = 0x1021,
  ATTR_MSG_TYPE = 0x1022, ATTR_MODEL_NAME = 0x1023, ATTR_MODEL_NUMBER = 0x1024, ATTR_NETWORK_INDEX = 0x1026,
  ATTR_NETWORK_KEY = 0x1027, ATTR_OS_VERSION = 0x102d, ATTR_PUBLIC_KEY = 0x1032, ATTR_REGISTRAR_NONCE = 0x1039,
  ATTR_RESPONSE_TYPE = 0x103b, ATTR_RF_BANDS = 0x103c, ATTR_R_HASH1 = 0x103d, ATTR_R_HASH2 = 0x103e,
  ATTR_R_SNONCE1 = 0x103f, ATTR_R_SNONCE2 = 0x1040, ATTR_SELECTED_REGISTRAR = 0x1041, ATTR_SERIAL_NUMBER = 0x1042,
  ATTR_WPS_STATE = 0x1044, ATTR_SSID = 0x1045, ATTR_UUID_E = 0x1047, ATTR_UUID_R = 0x1048,
  ATTR_VENDOR_EXT = 0x1049, ATTR_VERSION = 0x104a, ATTR_SEL_REG_CONFIG_METHODS = 0x1053,
  ATTR_PRIMARY_DEV_TYPE = 0x1054, ATTR_ASSOC_STATE = 0x1002,
};
enum : uint8_t { M1 = 0x04, M2 = 0x05, M3 = 0x07, M4 = 0x08, M5 = 0x09, M6 = 0x0a, M7 = 0x0b, M8 = 0x0c,
                 WSC_ACK = 0x0d, WSC_NACK = 0x0e, WSC_DONE = 0x0f };
enum : uint8_t { OP_START = 1, OP_ACK = 2, OP_NACK = 3, OP_MSG = 4, OP_DONE = 5, OP_FRAG_ACK = 6 };
enum : uint8_t { FLAG_MF = 0x01, FLAG_LF = 0x02 };
constexpr uint16_t kConfigMethods = 0x0084;  // label | push button (Wii U hostapd config)
constexpr uint16_t kAuthFlags = 0x0023;      // open | WPA-PSK | WPA2-PSK
constexpr uint16_t kEncrFlags = 0x000d;      // none | TKIP | AES

void Put16(Bytes& b, uint16_t v) {
  b.push_back((uint8_t)(v >> 8));
  b.push_back((uint8_t)v);
}
void Attr(Bytes& b, uint16_t type, Span v) {
  Put16(b, type);
  Put16(b, (uint16_t)v.size());
  b.insert(b.end(), v.begin(), v.end());
}
void Attr(Bytes& b, uint16_t type, const std::string& s) { Attr(b, type, Span((const uint8_t*)s.data(), s.size())); }
void Attr8(Bytes& b, uint16_t type, uint8_t v) { Attr(b, type, Span(&v, 1)); }
void Attr16(Bytes& b, uint16_t type, uint16_t v) {
  uint8_t x[2] = {(uint8_t)(v >> 8), (uint8_t)v};
  Attr(b, type, Span(x, 2));
}
// WPS 2.0 "Version2" vendor extension. The reference AP (drc-hostap, the
// config known to pair GamePads) is built without CONFIG_WPS2, so stay WPS 1.0.
constexpr bool kWps2 = false;
void WfaExt(Bytes& b) {
  if (!kWps2) return;
  const uint8_t v[] = {0x00, 0x37, 0x2a, 0x00 /* Version2 */, 0x01, 0x20};
  Attr(b, ATTR_VENDOR_EXT, Span(v, sizeof(v)));
}
void PrimaryDevType(Bytes& b) {
  const uint8_t v[] = {0x00, 0x06, 0xa4, 0xc0, 0xe1, 0xf4, 0x00, 0x01};  // "6-a4c0e1f4-1"
  Attr(b, ATTR_PRIMARY_DEV_TYPE, Span(v, sizeof(v)));
}
void DeviceAttrs(Bytes& b, const Config& c) {
  Attr(b, ATTR_MANUFACTURER, std::string("Broadcom"));
  Attr(b, ATTR_MODEL_NAME, std::string("SoftAP"));
  Attr(b, ATTR_MODEL_NUMBER, std::string("0"));
  Attr(b, ATTR_SERIAL_NUMBER, std::string("0"));
  PrimaryDevType(b);
  Attr(b, ATTR_DEV_NAME, c.deviceName);
}

bool Parse(Span p, std::multimap<uint16_t, Bytes>& out) {
  size_t i = 0;
  while (i + 4 <= p.size()) {
    uint16_t t = (uint16_t)((p[i] << 8) | p[i + 1]), l = (uint16_t)((p[i + 2] << 8) | p[i + 3]);
    if (i + 4 + l > p.size()) return false;
    out.emplace(t, Bytes(p.begin() + i + 4, p.begin() + i + 4 + l));
    i += 4 + l;
  }
  return i == p.size();
}
const Bytes* Get(const std::multimap<uint16_t, Bytes>& a, uint16_t t) {
  auto it = a.find(t);
  return it == a.end() ? nullptr : &it->second;
}
}  // namespace

Bytes BuildWpsIe(const Config& c, bool probeResp) {
  Bytes a;
  Attr8(a, ATTR_VERSION, 0x10);
  Attr8(a, ATTR_WPS_STATE, 0x02);  // configured
  Attr8(a, ATTR_SELECTED_REGISTRAR, 1);
  Attr16(a, ATTR_DEV_PASSWORD_ID, 0x0000);  // PIN
  Attr16(a, ATTR_SEL_REG_CONFIG_METHODS, kConfigMethods);
  if (probeResp) {
    Attr8(a, ATTR_RESPONSE_TYPE, 0x03);  // AP
    Attr(a, ATTR_UUID_E, Span(c.uuid));
    DeviceAttrs(a, c);
    Attr16(a, ATTR_CONFIG_METHODS, kConfigMethods);  // (no RF Bands: single-band AP, as hostapd)
  }
  WfaExt(a);
  // The console tags its WPS IE with Nintendo's OUI (a4:c0:e1, type f4)
  // instead of the WFA one (00:50:f2:04); a GamePad in SYNC mode ignores APs
  // that only carry the standard IE. Content is plain WPS 1.0.
  Bytes ie = {EID_VENDOR, (uint8_t)(4 + a.size()), 0xa4, 0xc0, 0xe1, 0xf4};
  ie.insert(ie.end(), a.begin(), a.end());
  return ie;
}

Registrar::Registrar(const Config& c, const MacAddr& enrollee, Logger log)
    : cfg_(c), enrollee_(enrollee), log_(std::move(log)) {}

// ------------------------------------------------------------------ EAP

Bytes Registrar::Begin() {
  begun_ = true;
  state_ = State::Identity;
  Bytes e = {1, ++eapId_, 0, 5, 1};  // Request / Identity
  return e;
}

Bytes Registrar::Request(uint8_t op, const Bytes& wsc) {
  Bytes e = {1, ++eapId_, 0, 0, 254, 0x00, 0x37, 0x2a, 0x00, 0x00, 0x00, 0x01, op, 0x00};
  e.insert(e.end(), wsc.begin(), wsc.end());
  e[2] = (uint8_t)(e.size() >> 8);
  e[3] = (uint8_t)e.size();
  return e;
}

Bytes Registrar::Failure() { return {4, eapId_, 0, 4}; }

Bytes Registrar::Fail(const std::string& why) {
  log_("WPS : échec — " + why);
  state_ = State::Failed;
  return Failure();
}

Bytes Registrar::OnEap(const uint8_t* p, size_t n) {
  if (n < 5 || p[0] != 2) return {};  // only Responses
  uint16_t len = (uint16_t)((p[2] << 8) | p[3]);
  if (len > n || len < 5) return {};
  if (p[1] != eapId_) return {};  // stale / duplicate
  uint8_t type = p[4];
  if (type == 1) {  // Identity
    std::string id((const char*)p + 5, len - 5);
    log_("WPS : identité « " + id + " »");
    if (id.find("WFA-SimpleConfig-Enrollee") == std::string::npos) return Fail("identité inattendue");
    state_ = State::Started;
    return Request(OP_START, {});
  }
  if (type != 254 || len < 14) return Fail("type EAP inattendu");
  if (memcmp(p + 5, "\x00\x37\x2a\x00\x00\x00\x01", 7) != 0) return Fail("vendor EAP inattendu");
  uint8_t op = p[12], flags = p[13];
  size_t off = 14;
  if (flags & FLAG_LF) off += 2;
  if (off > len) return {};
  frag_.insert(frag_.end(), p + off, p + len);
  if (flags & FLAG_MF) return Request(OP_FRAG_ACK, {});
  Bytes msg = std::move(frag_);
  frag_.clear();

  switch (op) {
    case OP_MSG:
      return HandleMsg(msg);
    case OP_DONE:
      log_("WPS : terminé, identifiants transmis au GamePad");
      state_ = State::Done;
      return Failure();  // as hostapd: EAP-Failure ends the exchange
    case OP_NACK: {
      Attrs a;
      Parse(msg, a);
      uint16_t err = 0;
      if (auto* e = Get(a, ATTR_CONFIG_ERROR); e && e->size() == 2) err = (uint16_t)(((*e)[0] << 8) | (*e)[1]);
      return Fail(std::format("NACK du GamePad (erreur de configuration {})", err));
    }
    default:
      return {};
  }
}

// ------------------------------------------------------------------ messages

Bytes Registrar::HandleMsg(const Bytes& msg) {
  Attrs a;
  if (!Parse(msg, a)) return Fail("message WSC mal formé");
  auto* mt = Get(a, ATTR_MSG_TYPE);
  if (!mt || mt->size() != 1) return Fail("type de message absent");
  uint8_t type = (*mt)[0];

  switch (type) {
    case M1: {
      if (state_ != State::Started) return {};
      auto* n = Get(a, ATTR_ENROLLEE_NONCE);
      auto* pk = Get(a, ATTR_PUBLIC_KEY);
      auto* mac = Get(a, ATTR_MAC_ADDR);
      if (!n || n->size() != 16 || !pk || !mac || mac->size() != 6) return Fail("M1 incomplet");
      nonceE_ = *n;
      pkE_ = *pk;
      macE_ = *mac;
      if (auto* f = Get(a, ATTR_AUTH_TYPE_FLAGS); f && f->size() == 2) authFlagsE_ = (uint16_t)(((*f)[0] << 8) | (*f)[1]);
      if (auto* f = Get(a, ATTR_ENCR_TYPE_FLAGS); f && f->size() == 2) encrFlagsE_ = (uint16_t)(((*f)[0] << 8) | (*f)[1]);
      std::string name;
      if (auto* d = Get(a, ATTR_DEV_NAME)) name.assign(d->begin(), d->end());
      log_(std::format("WPS : M1 reçu de « {} » (auth 0x{:04x}, chiffrement 0x{:04x})", name, authFlagsE_,
                       encrFlagsE_));
      lastMsg_ = msg;
      if (!DeriveKeys()) return Fail("calcul DH impossible");
      Bytes m2 = BuildM2();
      lastMsg_ = m2;
      state_ = State::WaitM3;
      return Request(OP_MSG, m2);
    }
    case M3: {
      if (state_ != State::WaitM3) return {};
      if (!CheckAuthenticator(msg)) return Fail("authenticator M3 invalide (code PIN faux ?)");
      auto* h1 = Get(a, ATTR_E_HASH1);
      auto* h2 = Get(a, ATTR_E_HASH2);
      if (!h1 || !h2) return Fail("M3 incomplet");
      eHash1_ = *h1;
      eHash2_ = *h2;
      lastMsg_ = msg;
      Bytes m4 = BuildM4();
      lastMsg_ = m4;
      state_ = State::WaitM5;
      return Request(OP_MSG, m4);
    }
    case M5: {
      if (state_ != State::WaitM5) return {};
      if (!CheckAuthenticator(msg)) return Fail("authenticator M5 invalide");
      Attrs s;
      if (!DecryptSettings(a, s)) return Fail("déchiffrement M5 impossible");
      auto* es1 = Get(s, ATTR_E_SNONCE1);
      if (!es1) return Fail("E-SNonce1 absent");
      auto h = crypto::HmacSha256(authKey_, {*es1, psk1_, pkE_, dh_.publicKey()});
      if (eHash1_.size() != 32 || memcmp(h.data(), eHash1_.data(), 32) != 0)
        return Fail("le GamePad a saisi un code différent (1re moitié)");
      lastMsg_ = msg;
      Bytes m6 = BuildM6();
      lastMsg_ = m6;
      state_ = State::WaitM7;
      return Request(OP_MSG, m6);
    }
    case M7: {
      if (state_ != State::WaitM7) return {};
      if (!CheckAuthenticator(msg)) return Fail("authenticator M7 invalide");
      Attrs s;
      if (!DecryptSettings(a, s)) return Fail("déchiffrement M7 impossible");
      auto* es2 = Get(s, ATTR_E_SNONCE2);
      if (!es2) return Fail("E-SNonce2 absent");
      auto h = crypto::HmacSha256(authKey_, {*es2, psk2_, pkE_, dh_.publicKey()});
      if (eHash2_.size() != 32 || memcmp(h.data(), eHash2_.data(), 32) != 0)
        return Fail("le GamePad a saisi un code différent (2e moitié)");
      lastMsg_ = msg;
      Bytes m8 = BuildM8();
      lastMsg_ = m8;
      state_ = State::WaitDone;
      log_("WPS : code PIN vérifié, envoi des identifiants (M8)");
      return Request(OP_MSG, m8);
    }
    default:
      return {};
  }
}

bool Registrar::DeriveKeys() {
  nonceR_.resize(16);
  crypto::Random(nonceR_.data(), 16);
  std::array<uint8_t, 192> shared;
  if (!dh_.Shared(pkE_, shared)) return false;
  auto dhkey = crypto::Sha256({shared});
  auto kdk = crypto::HmacSha256(dhkey, {nonceE_, macE_, nonceR_});
  crypto::RotateLeft(kdk.data(), kdk.size(), 3);  // Nintendo
  Bytes keys = crypto::WpsKdf(kdk, "Wi-Fi Easy and Secure Key Derivation", 640);
  authKey_.assign(keys.begin(), keys.begin() + 32);
  keyWrapKey_.assign(keys.begin() + 32, keys.begin() + 48);
  // PIN halves
  const std::string& pin = cfg_.pin;
  size_t h1 = (pin.size() + 1) / 2;
  auto p1 = crypto::HmacSha256(authKey_, {Span((const uint8_t*)pin.data(), h1)});
  auto p2 = crypto::HmacSha256(authKey_, {Span((const uint8_t*)pin.data() + h1, pin.size() - h1)});
  psk1_.assign(p1.begin(), p1.begin() + 16);
  psk2_.assign(p2.begin(), p2.begin() + 16);
  return true;
}

bool Registrar::CheckAuthenticator(const Bytes& msg) {
  if (msg.size() < 12) return false;
  // Authenticator is the last attribute (4-byte header + 8 bytes).
  size_t pos = msg.size() - 12;
  if (msg[pos] != 0x10 || msg[pos + 1] != 0x05) return false;
  auto h = crypto::HmacSha256(authKey_, {lastMsg_, Span(msg.data(), pos)});
  return memcmp(h.data(), msg.data() + pos + 4, 8) == 0;
}

void Registrar::AddAuthenticator(Bytes& msg) {
  auto h = crypto::HmacSha256(authKey_, {lastMsg_, msg});
  Attr(msg, ATTR_AUTHENTICATOR, Span(h.data(), 8));
}

void Registrar::AddEncrypted(Bytes& msg, Bytes plain) {
  auto kwa = crypto::HmacSha256(authKey_, {plain});
  Attr(plain, ATTR_KEY_WRAP_AUTH, Span(kwa.data(), 8));
  uint8_t pad = (uint8_t)(16 - plain.size() % 16);
  plain.insert(plain.end(), pad, pad);
  uint8_t iv[16];
  crypto::Random(iv, 16);
  Bytes enc = crypto::AesCbcEncrypt(keyWrapKey_.data(), iv, plain);
  Bytes v(iv, iv + 16);
  v.insert(v.end(), enc.begin(), enc.end());
  Attr(msg, ATTR_ENCR_SETTINGS, v);
}

bool Registrar::DecryptSettings(const Attrs& a, Attrs& out) {
  auto* e = Get(a, ATTR_ENCR_SETTINGS);
  if (!e || e->size() < 32 || (e->size() - 16) % 16) return false;
  Bytes plain = crypto::AesCbcDecrypt(keyWrapKey_.data(), e->data(), Span(e->data() + 16, e->size() - 16));
  if (plain.empty()) return false;
  uint8_t pad = plain.back();
  if (pad == 0 || pad > 16 || pad > plain.size()) return false;
  plain.resize(plain.size() - pad);
  if (plain.size() < 12) return false;
  size_t pos = plain.size() - 12;
  if (plain[pos] != 0x10 || plain[pos + 1] != 0x1e) return false;
  auto kwa = crypto::HmacSha256(authKey_, {Span(plain.data(), pos)});
  if (memcmp(kwa.data(), plain.data() + pos + 4, 8) != 0) return false;
  return Parse(Span(plain.data(), pos), out);
}

Bytes Registrar::BuildM2() {
  Bytes m;
  Attr8(m, ATTR_VERSION, 0x10);
  Attr8(m, ATTR_MSG_TYPE, M2);
  Attr(m, ATTR_ENROLLEE_NONCE, nonceE_);
  Attr(m, ATTR_REGISTRAR_NONCE, nonceR_);
  Attr(m, ATTR_UUID_R, Span(cfg_.uuid));
  Attr(m, ATTR_PUBLIC_KEY, Span(dh_.publicKey()));
  Attr16(m, ATTR_AUTH_TYPE_FLAGS, kAuthFlags);
  Attr16(m, ATTR_ENCR_TYPE_FLAGS, kEncrFlags);
  Attr8(m, ATTR_CONN_TYPE_FLAGS, 0x01);  // ESS
  Attr16(m, ATTR_CONFIG_METHODS, kConfigMethods);
  DeviceAttrs(m, cfg_);
  Attr8(m, ATTR_RF_BANDS, 0x02);
  Attr16(m, ATTR_ASSOC_STATE, 0);
  Attr16(m, ATTR_CONFIG_ERROR, 0);
  Attr16(m, ATTR_DEV_PASSWORD_ID, 0x0000);
  const uint8_t os[4] = {0x80, 0, 0, 0};
  Attr(m, ATTR_OS_VERSION, Span(os, 4));
  WfaExt(m);
  AddAuthenticator(m);
  return m;
}

Bytes Registrar::BuildM4() {
  rs1_.resize(16);
  rs2_.resize(16);
  crypto::Random(rs1_.data(), 16);
  crypto::Random(rs2_.data(), 16);
  auto rh1 = crypto::HmacSha256(authKey_, {rs1_, psk1_, pkE_, dh_.publicKey()});
  auto rh2 = crypto::HmacSha256(authKey_, {rs2_, psk2_, pkE_, dh_.publicKey()});
  Bytes m;
  Attr8(m, ATTR_VERSION, 0x10);
  Attr8(m, ATTR_MSG_TYPE, M4);
  Attr(m, ATTR_ENROLLEE_NONCE, nonceE_);
  Attr(m, ATTR_R_HASH1, Span(rh1));
  Attr(m, ATTR_R_HASH2, Span(rh2));
  Bytes plain;
  Attr(plain, ATTR_R_SNONCE1, rs1_);
  AddEncrypted(m, plain);
  WfaExt(m);
  AddAuthenticator(m);
  return m;
}

Bytes Registrar::BuildM6() {
  Bytes m;
  Attr8(m, ATTR_VERSION, 0x10);
  Attr8(m, ATTR_MSG_TYPE, M6);
  Attr(m, ATTR_ENROLLEE_NONCE, nonceE_);
  Bytes plain;
  Attr(plain, ATTR_R_SNONCE2, rs2_);
  AddEncrypted(m, plain);
  WfaExt(m);
  AddAuthenticator(m);
  return m;
}

Bytes Registrar::BuildM8() {
  Bytes cred;
  Attr8(cred, ATTR_NETWORK_INDEX, 1);
  Attr(cred, ATTR_SSID, cfg_.credSsid);
  Attr16(cred, ATTR_AUTH_TYPE, 0x0020);  // WPA2-PSK
  Attr16(cred, ATTR_ENCR_TYPE, 0x0008);  // AES
  Attr(cred, ATTR_NETWORK_KEY, cfg_.credKey);
  Attr(cred, ATTR_MAC_ADDR, macE_);
  Bytes plain;
  Attr(plain, ATTR_CRED, cred);
  Bytes m;
  Attr8(m, ATTR_VERSION, 0x10);
  Attr8(m, ATTR_MSG_TYPE, M8);
  Attr(m, ATTR_ENROLLEE_NONCE, nonceE_);
  AddEncrypted(m, plain);
  WfaExt(m);
  AddAuthenticator(m);
  return m;
}

}  // namespace net::wps
