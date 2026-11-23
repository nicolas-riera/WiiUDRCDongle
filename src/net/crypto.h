#pragma once
// Crypto primitives for WPA2 / WPS, on top of Windows CNG (bcrypt.dll).
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace net::crypto {

using Bytes = std::vector<uint8_t>;
using Span = std::span<const uint8_t>;

void Random(uint8_t* out, size_t n);

std::array<uint8_t, 20> Sha1(std::initializer_list<Span> parts);
std::array<uint8_t, 32> Sha256(std::initializer_list<Span> parts);
std::array<uint8_t, 20> HmacSha1(Span key, std::initializer_list<Span> parts);
std::array<uint8_t, 32> HmacSha256(Span key, std::initializer_list<Span> parts);

// AES-128
void AesEcbEncrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void AesEcbDecrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
Bytes AesCbcEncrypt(const uint8_t key[16], const uint8_t iv[16], Span plain);  // no padding: plain % 16 == 0
Bytes AesCbcDecrypt(const uint8_t key[16], const uint8_t iv[16], Span cipher);
// RFC 3394 key wrap (EAPOL-Key key data, key descriptor version 2)
Bytes AesKeyWrap(const uint8_t kek[16], Span plain);           // plain % 8 == 0, >= 16
bool AesKeyUnwrap(const uint8_t kek[16], Span cipher, Bytes& plain);

// IEEE 802.11 CCMP (AES-CCM, 8-byte MIC) of one MPDU, done in software for
// frames the firmware cannot encrypt (the GamePad wake frame). `hdr` is the
// 802.11 header (QoS data, no A4); returns header + CCMP header + ciphertext + MIC.
Bytes CcmpEncrypt(const uint8_t tk[16], Span hdr, uint64_t pn, uint8_t keyId, Span plain);

// IEEE 802.11 PRF-SHA1 (used for the PTK)
Bytes PrfSha1(Span key, std::string_view label, Span data, size_t outLen);
// WPS KDF (HMAC-SHA256 counter mode)
Bytes WpsKdf(Span key, std::string_view label, size_t outBits);

// Diffie-Hellman, RFC 3526 group 5 (1536-bit MODP), as used by WPS.
class DhGroup5 {
 public:
  DhGroup5();   // generates a fresh key pair
  ~DhGroup5();
  const std::array<uint8_t, 192>& publicKey() const { return pub_; }
  // Big-endian shared secret g^(ab) mod p, 192 bytes.
  bool Shared(Span peerPublic, std::array<uint8_t, 192>& out);

 private:
  void* alg_ = nullptr;
  void* key_ = nullptr;
  std::array<uint8_t, 192> pub_{};
};

// Rotate left by n bytes (Nintendo "rot3" obfuscation of PTK / KDK).
void RotateLeft(uint8_t* p, size_t len, size_t n);

}  // namespace net::crypto
