#include "net/crypto.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

#pragma comment(lib, "bcrypt.lib")

namespace net::crypto {

namespace {
// RFC 3526, 1536-bit MODP group (group 5), generator 2.
const uint8_t kPrime1536[192] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xC9, 0x0F, 0xDA, 0xA2, 0x21, 0x68, 0xC2, 0x34, 0xC4, 0xC6,
    0x62, 0x8B, 0x80, 0xDC, 0x1C, 0xD1, 0x29, 0x02, 0x4E, 0x08, 0x8A, 0x67, 0xCC, 0x74, 0x02, 0x0B, 0xBE, 0xA6,
    0x3B, 0x13, 0x9B, 0x22, 0x51, 0x4A, 0x08, 0x79, 0x8E, 0x34, 0x04, 0xDD, 0xEF, 0x95, 0x19, 0xB3, 0xCD, 0x3A,
    0x43, 0x1B, 0x30, 0x2B, 0x0A, 0x6D, 0xF2, 0x5F, 0x14, 0x37, 0x4F, 0xE1, 0x35, 0x6D, 0x6D, 0x51, 0xC2, 0x45,
    0xE4, 0x85, 0xB5, 0x76, 0x62, 0x5E, 0x7E, 0xC6, 0xF4, 0x4C, 0x42, 0xE9, 0xA6, 0x37, 0xED, 0x6B, 0x0B, 0xFF,
    0x5C, 0xB6, 0xF4, 0x06, 0xB7, 0xED, 0xEE, 0x38, 0x6B, 0xFB, 0x5A, 0x89, 0x9F, 0xA5, 0xAE, 0x9F, 0x24, 0x11,
    0x7C, 0x4B, 0x1F, 0xE6, 0x49, 0x28, 0x66, 0x51, 0xEC, 0xE4, 0x5B, 0x3D, 0xC2, 0x00, 0x7C, 0xB8, 0xA1, 0x63,
    0xBF, 0x05, 0x98, 0xDA, 0x48, 0x36, 0x1C, 0x55, 0xD3, 0x9A, 0x69, 0x16, 0x3F, 0xA8, 0xFD, 0x24, 0xCF, 0x5F,
    0x83, 0x65, 0x5D, 0x23, 0xDC, 0xA3, 0xAD, 0x96, 0x1C, 0x62, 0xF3, 0x56, 0x20, 0x85, 0x52, 0xBB, 0x9E, 0xD5,
    0x29, 0x07, 0x70, 0x96, 0x96, 0x6D, 0x67, 0x0C, 0x35, 0x4E, 0x4A, 0xBC, 0x98, 0x04, 0xF1, 0x74, 0x6C, 0x08,
    0xCA, 0x23, 0x73, 0x27, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

void Check(NTSTATUS s, const char* what) {
  if (!BCRYPT_SUCCESS(s)) throw std::runtime_error(what);
}

struct HashAlg {
  BCRYPT_ALG_HANDLE h = nullptr;
  HashAlg(LPCWSTR id, bool hmac) {
    Check(BCryptOpenAlgorithmProvider(&h, id, nullptr, hmac ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0), "hash provider");
  }
  ~HashAlg() { BCryptCloseAlgorithmProvider(h, 0); }
};

template <size_t N>
std::array<uint8_t, N> DoHash(LPCWSTR id, bool hmac, Span key, std::initializer_list<Span> parts) {
  static thread_local HashAlg plain(id, false), keyed(id, true);  // per (id) instantiation below
  BCRYPT_ALG_HANDLE alg = hmac ? keyed.h : plain.h;
  BCRYPT_HASH_HANDLE hh = nullptr;
  Check(BCryptCreateHash(alg, &hh, nullptr, 0, hmac ? (PUCHAR)key.data() : nullptr, hmac ? (ULONG)key.size() : 0, 0),
        "create hash");
  for (auto p : parts)
    if (!p.empty()) BCryptHashData(hh, (PUCHAR)p.data(), (ULONG)p.size(), 0);
  std::array<uint8_t, N> out{};
  BCryptFinishHash(hh, out.data(), (ULONG)N, 0);
  BCryptDestroyHash(hh);
  return out;
}

struct AesAlg {
  BCRYPT_ALG_HANDLE ecb = nullptr, cbc = nullptr;
  AesAlg() {
    Check(BCryptOpenAlgorithmProvider(&ecb, BCRYPT_AES_ALGORITHM, nullptr, 0), "aes");
    BCryptSetProperty(ecb, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0);
    Check(BCryptOpenAlgorithmProvider(&cbc, BCRYPT_AES_ALGORITHM, nullptr, 0), "aes");
    BCryptSetProperty(cbc, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof(BCRYPT_CHAIN_MODE_CBC), 0);
  }
  ~AesAlg() {
    BCryptCloseAlgorithmProvider(ecb, 0);
    BCryptCloseAlgorithmProvider(cbc, 0);
  }
};
AesAlg& Aes() {
  static thread_local AesAlg a;
  return a;
}

Bytes AesRun(BCRYPT_ALG_HANDLE alg, const uint8_t key[16], const uint8_t* iv, Span in, bool enc) {
  BCRYPT_KEY_HANDLE k = nullptr;
  Check(BCryptGenerateSymmetricKey(alg, &k, nullptr, 0, (PUCHAR)key, 16, 0), "aes key");
  Bytes out(in.size());
  uint8_t ivCopy[16];
  if (iv) memcpy(ivCopy, iv, 16);
  ULONG done = 0;
  NTSTATUS s = enc ? BCryptEncrypt(k, (PUCHAR)in.data(), (ULONG)in.size(), nullptr, iv ? ivCopy : nullptr,
                                   iv ? 16 : 0, out.data(), (ULONG)out.size(), &done, 0)
                   : BCryptDecrypt(k, (PUCHAR)in.data(), (ULONG)in.size(), nullptr, iv ? ivCopy : nullptr,
                                   iv ? 16 : 0, out.data(), (ULONG)out.size(), &done, 0);
  BCryptDestroyKey(k);
  Check(s, "aes run");
  out.resize(done);
  return out;
}
}  // namespace

void Random(uint8_t* out, size_t n) {
  BCryptGenRandom(nullptr, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

std::array<uint8_t, 20> Sha1(std::initializer_list<Span> parts) {
  return DoHash<20>(BCRYPT_SHA1_ALGORITHM, false, {}, parts);
}
std::array<uint8_t, 32> Sha256(std::initializer_list<Span> parts) {
  return DoHash<32>(BCRYPT_SHA256_ALGORITHM, false, {}, parts);
}
std::array<uint8_t, 20> HmacSha1(Span key, std::initializer_list<Span> parts) {
  return DoHash<20>(BCRYPT_SHA1_ALGORITHM, true, key, parts);
}
std::array<uint8_t, 32> HmacSha256(Span key, std::initializer_list<Span> parts) {
  return DoHash<32>(BCRYPT_SHA256_ALGORITHM, true, key, parts);
}

void AesEcbEncrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
  auto r = AesRun(Aes().ecb, key, nullptr, Span(in, 16), true);
  memcpy(out, r.data(), 16);
}
void AesEcbDecrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
  auto r = AesRun(Aes().ecb, key, nullptr, Span(in, 16), false);
  memcpy(out, r.data(), 16);
}
Bytes AesCbcEncrypt(const uint8_t key[16], const uint8_t iv[16], Span plain) {
  return AesRun(Aes().cbc, key, iv, plain, true);
}
Bytes AesCbcDecrypt(const uint8_t key[16], const uint8_t iv[16], Span cipher) {
  return AesRun(Aes().cbc, key, iv, cipher, false);
}

Bytes CcmpEncrypt(const uint8_t tk[16], Span hdr, uint64_t pn, uint8_t keyId, Span plain) {
  const bool qos = (hdr[0] & 0x80) != 0;
  const uint8_t prio = qos ? (uint8_t)(hdr[24] & 0x0f) : 0;
  uint8_t pnb[6];
  for (int i = 0; i < 6; ++i) pnb[i] = (uint8_t)(pn >> (8 * (5 - i)));  // PN5..PN0
  uint8_t nonce[13];
  nonce[0] = prio;
  memcpy(nonce + 1, hdr.data() + 10, 6);  // A2
  memcpy(nonce + 7, pnb, 6);
  // AAD: masked frame control, A1-A3, sequence number masked out, QoS TID.
  Bytes aad;
  aad.push_back(hdr[0] & 0x8f);
  aad.push_back((uint8_t)((hdr[1] & 0xc7) | 0x40));
  aad.insert(aad.end(), hdr.begin() + 4, hdr.begin() + 22);
  aad.push_back(hdr[22] & 0x0f);
  aad.push_back(0);
  if (qos) aad.push_back(prio), aad.push_back(0);
  // CBC-MAC over B0, the AAD (length-prefixed) and the payload, zero padded.
  Bytes mac;
  uint8_t b0[16] = {0x59};
  memcpy(b0 + 1, nonce, 13);
  b0[14] = (uint8_t)(plain.size() >> 8);
  b0[15] = (uint8_t)plain.size();
  mac.insert(mac.end(), b0, b0 + 16);
  mac.push_back((uint8_t)(aad.size() >> 8));
  mac.push_back((uint8_t)aad.size());
  mac.insert(mac.end(), aad.begin(), aad.end());
  mac.resize((mac.size() + 15) / 16 * 16);
  mac.insert(mac.end(), plain.begin(), plain.end());
  mac.resize((mac.size() + 15) / 16 * 16);
  uint8_t x[16] = {}, t[16];
  for (size_t o = 0; o < mac.size(); o += 16) {
    for (int i = 0; i < 16; ++i) x[i] ^= mac[o + i];
    AesEcbEncrypt(tk, x, t);
    memcpy(x, t, 16);
  }
  // CTR: S0 masks the MIC, S1.. the payload.
  auto S = [&](uint16_t i, uint8_t out[16]) {
    uint8_t a[16] = {0x01};
    memcpy(a + 1, nonce, 13);
    a[14] = (uint8_t)(i >> 8);
    a[15] = (uint8_t)i;
    AesEcbEncrypt(tk, a, out);
  };
  Bytes out(hdr.begin(), hdr.end());
  const uint8_t ccmpHdr[8] = {pnb[5], pnb[4], 0, (uint8_t)(0x20 | (keyId << 6)), pnb[3], pnb[2], pnb[1], pnb[0]};
  out.insert(out.end(), ccmpHdr, ccmpHdr + 8);
  uint8_t s[16];
  for (size_t o = 0; o < plain.size(); o += 16) {
    S((uint16_t)(o / 16 + 1), s);
    for (size_t i = 0; i < 16 && o + i < plain.size(); ++i) out.push_back(plain[o + i] ^ s[i]);
  }
  S(0, s);
  for (int i = 0; i < 8; ++i) out.push_back(x[i] ^ s[i]);
  return out;
}

Bytes AesKeyWrap(const uint8_t kek[16], Span plain) {
  const size_t n = plain.size() / 8;
  uint8_t a[8];
  memset(a, 0xa6, 8);
  Bytes r(plain.begin(), plain.end());
  uint8_t b[16];
  for (int j = 0; j <= 5; ++j) {
    for (size_t i = 1; i <= n; ++i) {
      memcpy(b, a, 8);
      memcpy(b + 8, &r[(i - 1) * 8], 8);
      AesEcbEncrypt(kek, b, b);
      uint64_t t = n * j + i;
      memcpy(a, b, 8);
      for (int k = 0; k < 8; ++k) a[7 - k] ^= (uint8_t)(t >> (8 * k));
      memcpy(&r[(i - 1) * 8], b + 8, 8);
    }
  }
  Bytes out(a, a + 8);
  out.insert(out.end(), r.begin(), r.end());
  return out;
}

bool AesKeyUnwrap(const uint8_t kek[16], Span cipher, Bytes& plain) {
  if (cipher.size() < 24 || cipher.size() % 8) return false;
  const size_t n = cipher.size() / 8 - 1;
  uint8_t a[8], b[16];
  memcpy(a, cipher.data(), 8);
  Bytes r(cipher.begin() + 8, cipher.end());
  for (int j = 5; j >= 0; --j) {
    for (size_t i = n; i >= 1; --i) {
      uint64_t t = n * j + i;
      memcpy(b, a, 8);
      for (int k = 0; k < 8; ++k) b[7 - k] ^= (uint8_t)(t >> (8 * k));
      memcpy(b + 8, &r[(i - 1) * 8], 8);
      AesEcbDecrypt(kek, b, b);
      memcpy(a, b, 8);
      memcpy(&r[(i - 1) * 8], b + 8, 8);
    }
  }
  for (int k = 0; k < 8; ++k)
    if (a[k] != 0xa6) return false;
  plain = std::move(r);
  return true;
}

Bytes PrfSha1(Span key, std::string_view label, Span data, size_t outLen) {
  Bytes out;
  uint8_t zero = 0;
  for (uint8_t counter = 0; out.size() < outLen; ++counter) {
    auto h = HmacSha1(key, {Span((const uint8_t*)label.data(), label.size()), Span(&zero, 1), data, Span(&counter, 1)});
    out.insert(out.end(), h.begin(), h.end());
  }
  out.resize(outLen);
  return out;
}

Bytes WpsKdf(Span key, std::string_view label, size_t outBits) {
  Bytes out;
  uint8_t bitsBe[4] = {(uint8_t)(outBits >> 24), (uint8_t)(outBits >> 16), (uint8_t)(outBits >> 8), (uint8_t)outBits};
  for (uint32_t i = 1; out.size() * 8 < outBits; ++i) {
    uint8_t iBe[4] = {(uint8_t)(i >> 24), (uint8_t)(i >> 16), (uint8_t)(i >> 8), (uint8_t)i};
    auto h = HmacSha256(key, {Span(iBe, 4), Span((const uint8_t*)label.data(), label.size()), Span(bitsBe, 4)});
    out.insert(out.end(), h.begin(), h.end());
  }
  out.resize(outBits / 8);
  return out;
}

void RotateLeft(uint8_t* p, size_t len, size_t n) { std::rotate(p, p + n, p + len); }

// ------------------------------------------------------------------ DH

DhGroup5::DhGroup5() {
  BCRYPT_ALG_HANDLE alg = nullptr;
  Check(BCryptOpenAlgorithmProvider(&alg, BCRYPT_DH_ALGORITHM, nullptr, 0), "dh");
  alg_ = alg;
  BCRYPT_KEY_HANDLE key = nullptr;
  Check(BCryptGenerateKeyPair(alg, &key, 1536, 0), "dh keypair");
  key_ = key;
  // Parameters blob: header + prime + generator (big-endian, cbKeyLength each).
  std::vector<uint8_t> params(sizeof(BCRYPT_DH_PARAMETER_HEADER) + 2 * 192, 0);
  auto* hdr = (BCRYPT_DH_PARAMETER_HEADER*)params.data();
  hdr->cbLength = (ULONG)params.size();
  hdr->dwMagic = BCRYPT_DH_PARAMETERS_MAGIC;
  hdr->cbKeyLength = 192;
  memcpy(params.data() + sizeof(*hdr), kPrime1536, 192);
  params.back() = 2;  // generator, big-endian
  Check(BCryptSetProperty(key, BCRYPT_DH_PARAMETERS, params.data(), (ULONG)params.size(), 0), "dh params");
  Check(BCryptFinalizeKeyPair(key, 0), "dh finalize");
  ULONG len = 0;
  BCryptExportKey(key, nullptr, BCRYPT_DH_PUBLIC_BLOB, nullptr, 0, &len, 0);
  std::vector<uint8_t> blob(len);
  Check(BCryptExportKey(key, nullptr, BCRYPT_DH_PUBLIC_BLOB, blob.data(), len, &len, 0), "dh export");
  // BCRYPT_DH_KEY_BLOB + modulus + generator + public
  memcpy(pub_.data(), blob.data() + sizeof(BCRYPT_DH_KEY_BLOB) + 2 * 192, 192);
}

DhGroup5::~DhGroup5() {
  if (key_) BCryptDestroyKey((BCRYPT_KEY_HANDLE)key_);
  if (alg_) BCryptCloseAlgorithmProvider((BCRYPT_ALG_HANDLE)alg_, 0);
}

bool DhGroup5::Shared(Span peer, std::array<uint8_t, 192>& out) {
  if (peer.size() > 192) return false;
  std::vector<uint8_t> blob(sizeof(BCRYPT_DH_KEY_BLOB) + 3 * 192, 0);
  auto* h = (BCRYPT_DH_KEY_BLOB*)blob.data();
  h->dwMagic = BCRYPT_DH_PUBLIC_MAGIC;
  h->cbKey = 192;
  uint8_t* p = blob.data() + sizeof(*h);
  memcpy(p, kPrime1536, 192);
  p[2 * 192 - 1] = 2;
  memcpy(p + 3 * 192 - peer.size(), peer.data(), peer.size());  // left-pad
  BCRYPT_KEY_HANDLE peerKey = nullptr;
  if (!BCRYPT_SUCCESS(BCryptImportKeyPair((BCRYPT_ALG_HANDLE)alg_, nullptr, BCRYPT_DH_PUBLIC_BLOB, &peerKey,
                                          blob.data(), (ULONG)blob.size(), 0)))
    return false;
  BCRYPT_SECRET_HANDLE secret = nullptr;
  NTSTATUS s = BCryptSecretAgreement((BCRYPT_KEY_HANDLE)key_, peerKey, &secret, 0);
  BCryptDestroyKey(peerKey);
  if (!BCRYPT_SUCCESS(s)) return false;
  ULONG len = 0;
  s = BCryptDeriveKey(secret, BCRYPT_KDF_RAW_SECRET, nullptr, out.data(), 192, &len, 0);
  BCryptDestroySecret(secret);
  if (!BCRYPT_SUCCESS(s) || len != 192) return false;
  std::reverse(out.begin(), out.end());  // RAW_SECRET is little-endian
  return true;
}

}  // namespace net::crypto
