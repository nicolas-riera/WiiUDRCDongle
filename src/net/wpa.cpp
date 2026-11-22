#include "net/wpa.h"

#include <algorithm>
#include <cstring>
#include <format>

namespace net::wpa {

using crypto::Span;

namespace {
// Key information bits
constexpr uint16_t KI_VER_AES = 2, KI_PAIRWISE = 1 << 3, KI_INSTALL = 1 << 6, KI_ACK = 1 << 7, KI_MIC = 1 << 8,
                   KI_SECURE = 1 << 9, KI_ENC_DATA = 1 << 12;
// EAPOL-Key frame offsets (from the EAPOL header start)
constexpr size_t O_INFO = 5, O_REPLAY = 9, O_NONCE = 17, O_MIC = 81, O_DATALEN = 97, O_DATA = 99;
}  // namespace

Authenticator::Authenticator(const MacAddr& aa, const MacAddr& spa, const std::array<uint8_t, 32>& pmk,
                             Bytes apRsnIe, const std::array<uint8_t, 16>& gtk, uint8_t gtkIdx, bool nintendo,
                             Logger log)
    : aa_(aa), spa_(spa), pmk_(pmk), rsnIe_(std::move(apRsnIe)), gtk_(gtk), gtkIdx_(gtkIdx), nintendo_(nintendo),
      log_(std::move(log)) {
  crypto::Random(anonce_.data(), anonce_.size());
}

Bytes Authenticator::BuildKey(uint16_t info, const Bytes& keyData, bool mic) {
  Bytes f(O_DATA + keyData.size(), 0);
  f[0] = 2;  // EAPOL version
  f[1] = 3;  // EAPOL-Key
  uint16_t bodyLen = (uint16_t)(f.size() - 4);
  f[2] = (uint8_t)(bodyLen >> 8);
  f[3] = (uint8_t)bodyLen;
  f[4] = 2;  // RSN key descriptor
  f[O_INFO] = (uint8_t)(info >> 8);
  f[O_INFO + 1] = (uint8_t)info;
  f[7] = 0;
  f[8] = 16;  // key length (CCMP)
  ++replay_;
  for (int i = 0; i < 8; ++i) f[O_REPLAY + i] = (uint8_t)(replay_ >> (56 - 8 * i));
  memcpy(&f[O_NONCE], anonce_.data(), 32);
  f[O_DATALEN] = (uint8_t)(keyData.size() >> 8);
  f[O_DATALEN + 1] = (uint8_t)keyData.size();
  memcpy(&f[O_DATA], keyData.data(), keyData.size());
  if (mic) {
    auto h = crypto::HmacSha1(Span(ptk_.data(), 16), {f});
    memcpy(&f[O_MIC], h.data(), 16);
  }
  return f;
}

bool Authenticator::CheckMic(const uint8_t* p, size_t n) const {
  Bytes copy(p, p + n);
  memset(&copy[O_MIC], 0, 16);
  auto h = crypto::HmacSha1(Span(ptk_.data(), 16), {copy});
  return memcmp(h.data(), p + O_MIC, 16) == 0;
}

Bytes Authenticator::Message1() {
  stage_ = 1;
  attempts_ = 1;
  stageReplay_ = replay_ + 1;
  lastInfo_ = KI_VER_AES | KI_PAIRWISE | KI_ACK;
  lastData_.clear();
  lastMic_ = false;
  return BuildKey(lastInfo_, lastData_, lastMic_);
}

Bytes Authenticator::Retransmit() {
  ++attempts_;
  return BuildKey(lastInfo_, lastData_, lastMic_);
}

Bytes Authenticator::OnEapol(const uint8_t* p, size_t n, bool& done) {
  done = false;
  if (n < O_DATA || p[1] != 3 || p[4] != 2) return {};
  uint16_t info = (uint16_t)((p[O_INFO] << 8) | p[O_INFO + 1]);
  uint64_t replay = 0;
  for (int i = 0; i < 8; ++i) replay = (replay << 8) | p[O_REPLAY + i];
  if (!(info & KI_MIC) || replay < stageReplay_ || replay > replay_) return {};

  if (stage_ == 1 && !(info & KI_SECURE)) {
    // Message 2: derive the PTK from the SNonce, check the MIC.
    const uint8_t* snonce = p + O_NONCE;
    Bytes data;
    const uint8_t* a1 = std::min(aa_, spa_) == aa_ ? aa_.data() : spa_.data();
    const uint8_t* a2 = a1 == aa_.data() ? spa_.data() : aa_.data();
    data.insert(data.end(), a1, a1 + 6);
    data.insert(data.end(), a2, a2 + 6);
    bool anonceFirst = memcmp(anonce_.data(), snonce, 32) < 0;
    const uint8_t* n1 = anonceFirst ? anonce_.data() : snonce;
    const uint8_t* n2 = anonceFirst ? snonce : anonce_.data();
    data.insert(data.end(), n1, n1 + 32);
    data.insert(data.end(), n2, n2 + 32);
    Bytes ptk = crypto::PrfSha1(pmk_, "Pairwise key expansion", data, 48);
    if (nintendo_) crypto::RotateLeft(ptk.data(), ptk.size(), 3);
    memcpy(ptk_.data(), ptk.data(), 48);
    if (!CheckMic(p, n)) {
      log_("WPA : MIC du message 2 invalide (mauvaise PSK ?)");
      return {};
    }
    ptkValid_ = true;
    // Message 3: our RSN IE + GTK KDE, AES-key-wrapped with the KEK.
    Bytes kd = rsnIe_;
    Bytes gtkKde = {0xdd, 22, 0x00, 0x0f, 0xac, 0x01, (uint8_t)(gtkIdx_ & 3), 0x00};
    gtkKde.insert(gtkKde.end(), gtk_.begin(), gtk_.end());
    kd.insert(kd.end(), gtkKde.begin(), gtkKde.end());
    if (kd.size() % 8 || kd.size() < 16) {
      kd.push_back(0xdd);
      while (kd.size() % 8 || kd.size() < 16) kd.push_back(0);
    }
    stage_ = 3;
    attempts_ = 1;
    stageReplay_ = replay_ + 1;
    lastInfo_ = KI_VER_AES | KI_PAIRWISE | KI_INSTALL | KI_ACK | KI_MIC | KI_SECURE | KI_ENC_DATA;
    lastData_ = crypto::AesKeyWrap(ptk_.data() + 16, kd);
    lastMic_ = true;
    return BuildKey(lastInfo_, lastData_, lastMic_);
  }
  if (stage_ == 3 && (info & KI_SECURE)) {
    if (!CheckMic(p, n)) {
      log_("WPA : MIC du message 4 invalide");
      return {};
    }
    stage_ = 4;
    done = true;
    return {};
  }
  return {};
}

}  // namespace net::wpa
