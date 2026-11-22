// Known-answer tests for the crypto primitives used by WPA2 / WPS.
#include "net/crypto.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace net::crypto;

static int g_fail = 0;

static Bytes Hex(const char* s) {
  Bytes b;
  for (size_t i = 0; s[i] && s[i + 1]; i += 2) {
    while (s[i] == ' ') ++i;
    unsigned v;
    sscanf(s + i, "%2x", &v);
    b.push_back((uint8_t)v);
  }
  return b;
}

static void Expect(const char* name, Span got, const char* hex) {
  Bytes want = Hex(hex);
  bool ok = got.size() == want.size() && memcmp(got.data(), want.data(), want.size()) == 0;
  printf("%-28s %s\n", name, ok ? "OK" : "ÉCHEC");
  if (!ok) ++g_fail;
}

int main() {
  // RFC 4231 test case 1
  Bytes k(20, 0x0b);
  const char* hi = "Hi There";
  Span msg((const uint8_t*)hi, 8);
  Expect("HMAC-SHA256 (RFC 4231)", HmacSha256(k, {msg}),
         "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  // RFC 2202 test case 1
  Expect("HMAC-SHA1 (RFC 2202)", HmacSha1(k, {msg}), "b617318655057264e28bc0b6fb378c8ef146be00");
  // IEEE 802.11i PRF test vector (key 0x0b*20, "prefix", "Hi There", 64 bytes)
  Expect("PRF-SHA1-512 (802.11i)", PrfSha1(k, "prefix", msg, 64),
         "bcd4c650b30b9684951829e0d75f9d54b862175ed9f00606e17d8da35402ffee"
         "75df78c3d31e0f889f012120c0862beb67753e7439ae242edb8373698356cf5a");
  // RFC 3394 4.1
  Bytes kek = Hex("000102030405060708090A0B0C0D0E0F"), key = Hex("00112233445566778899AABBCCDDEEFF");
  Bytes wrapped = AesKeyWrap(kek.data(), key);
  Expect("AES key wrap (RFC 3394)", wrapped, "1FA68B0A8112B447AEF34BD8FB5A7B829D3E862371D2CFE5");
  Bytes back;
  bool unwrapOk = AesKeyUnwrap(kek.data(), wrapped, back);
  Expect("AES key unwrap", unwrapOk ? Span(back) : Span(), "00112233445566778899AABBCCDDEEFF");
  // FIPS-197 C.1
  uint8_t out[16];
  Bytes aesKey = Hex("000102030405060708090a0b0c0d0e0f"), pt = Hex("00112233445566778899aabbccddeeff");
  AesEcbEncrypt(aesKey.data(), pt.data(), out);
  Expect("AES-128 (FIPS-197)", Span(out, 16), "69c4e0d86a7b0430d8cdb78070b4c55a");
  // CBC round trip
  uint8_t iv[16] = {1, 2, 3};
  Bytes plain(48, 0x5a);
  Bytes enc = AesCbcEncrypt(aesKey.data(), iv, plain), dec = AesCbcDecrypt(aesKey.data(), iv, enc);
  printf("%-28s %s\n", "AES-CBC aller-retour", dec == plain ? "OK" : "ÉCHEC");
  g_fail += dec != plain;
  // DH group 5: both sides agree
  DhGroup5 a, b;
  std::array<uint8_t, 192> sa, sb;
  bool dhOk = a.Shared(b.publicKey(), sa) && b.Shared(a.publicKey(), sb) && sa == sb;
  printf("%-28s %s\n", "DH groupe 5 (accord)", dhOk ? "OK" : "ÉCHEC");
  g_fail += !dhOk;
  // Rotation
  uint8_t r[6] = {1, 2, 3, 4, 5, 6};
  RotateLeft(r, 6, 3);
  Expect("rotation de 3 octets", Span(r, 6), "040506010203");
  printf(g_fail ? "\n%d test(s) en échec\n" : "\nTous les tests passent.\n", g_fail);
  return g_fail ? 1 : 0;
}
