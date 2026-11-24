#include "ui/wiiu_texture.h"

#include <cstring>
#include <fstream>
#include <iterator>

#include "ui/float_icons.h"

namespace ui {
namespace {

constexpr int kPipes = 2, kBanks = 4, kGroupBits = 8, kPipeBits = 1, kBankBits = 2;

uint32_t Be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t Be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

// Index of an element within its 8 x 8 micro tile (thin micro tiling).
int PixelIndex(int x, int y, int bpp) {
  const int x0 = x & 1, x1 = (x >> 1) & 1, x2 = (x >> 2) & 1;
  const int y0 = y & 1, y1 = (y >> 1) & 1, y2 = (y >> 2) & 1;
  int b[6];
  switch (bpp) {
    case 8: b[0] = x0, b[1] = x1, b[2] = x2, b[3] = y1, b[4] = y0, b[5] = y2; break;
    case 16: b[0] = x0, b[1] = x1, b[2] = x2, b[3] = y0, b[4] = y1, b[5] = y2; break;
    case 32: b[0] = x0, b[1] = x1, b[2] = y0, b[3] = x2, b[4] = y1, b[5] = y2; break;
    case 64: b[0] = x0, b[1] = y0, b[2] = x1, b[3] = x2, b[4] = y1, b[5] = y2; break;
    default: b[0] = y0, b[1] = x0, b[2] = x1, b[3] = x2, b[4] = y1, b[5] = y2; break;
  }
  int v = 0;
  for (int i = 0; i < 6; ++i) v |= b[i] << i;
  return v;
}

// Byte address of element (x, y) of a 2D-tiled thin1 surface (tile mode 4).
size_t MacroTiledAddress(int x, int y, int bpp, int pitch, int pipeSwizzle, int bankSwizzle) {
  const size_t elem = (size_t)bpp * PixelIndex(x, y, bpp) / 8;
  const int pipe0 = ((y >> 3) ^ (x >> 3)) & 1;
  const int bank0 = (((y / (16 * kPipes)) ^ (x >> 3)) & 1) | ((((y / (8 * kPipes)) ^ (x >> 4)) & 1) << 1);
  int bankPipe = pipe0 + kPipes * bank0;
  bankPipe ^= pipeSwizzle + kPipes * bankSwizzle;
  bankPipe %= kPipes * kBanks;
  const int pipe = bankPipe % kPipes, bank = bankPipe / kPipes;
  const int mtPitch = 8 * kBanks, mtHeight = 8 * kPipes;
  const size_t mtBytes = (size_t)bpp * mtHeight * mtPitch / 8;
  const size_t mtOffset = ((size_t)(x / mtPitch) + (size_t)(pitch / mtPitch) * (y / mtHeight)) * mtBytes;
  const size_t total = elem + (mtOffset >> (kBankBits + kPipeBits));
  const size_t high = (total & ~(((size_t)1 << kGroupBits) - 1)) << (kBankBits + kPipeBits);
  const size_t low = total & (((size_t)1 << kGroupBits) - 1);
  return ((size_t)bank << (kPipeBits + kGroupBits)) | ((size_t)pipe << kGroupBits) | low | high;
}

// One BC4 block (8 bytes) -> 16 values.
void Bc4(const uint8_t* b, uint8_t out[16]) {
  const int r0 = b[0], r1 = b[1];
  int pal[8] = {r0, r1};
  if (r0 > r1) {
    for (int i = 1; i <= 6; ++i) pal[1 + i] = ((7 - i) * r0 + i * r1) / 7;
  } else {
    for (int i = 1; i <= 4; ++i) pal[1 + i] = ((5 - i) * r0 + i * r1) / 5;
    pal[6] = 0, pal[7] = 255;
  }
  uint64_t bits = 0;
  for (int i = 0; i < 6; ++i) bits |= (uint64_t)b[2 + i] << (8 * i);
  for (int i = 0; i < 16; ++i) out[i] = (uint8_t)pal[(bits >> (3 * i)) & 7];
}

}  // namespace

bool DecodeBflim(const std::vector<uint8_t>& f, Texture* out) {
  // Footer: FLIM header (0x14) then the "imag" block (0x14).
  if (f.size() < 0x28) return false;
  const uint8_t* t = f.data() + f.size() - 0x28;
  if (memcmp(t, "FLIM", 4) != 0 || memcmp(t + 0x14, "imag", 4) != 0) return false;
  const int w = Be16(t + 0x1C), h = Be16(t + 0x1E), format = t[0x22], tile = t[0x23];
  const uint32_t imageSize = Be32(t + 0x24);
  if ((tile & 0x1F) != 4 || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
  const int swizzle = (tile >> 5) & 7, pipeSwizzle = swizzle & 1, bankSwizzle = (swizzle >> 1) & 3;
  int bpp;
  switch (format) {
    case 15: case 16: bpp = 64; break;  // BC4 (luminance / alpha)
    case 17: bpp = 128; break;          // BC5
    default: return false;
  }
  const int bw = (w + 3) / 4, bh = (h + 3) / 4;
  const int pitch = (bw + 31) / 32 * 32;
  out->w = w, out->h = h;
  out->px.assign((size_t)w * h * 4, 0);
  for (int by = 0; by < bh; ++by) {
    for (int bx = 0; bx < bw; ++bx) {
      const size_t a = MacroTiledAddress(bx, by, bpp, pitch, pipeSwizzle, bankSwizzle);
      if (a + bpp / 8 > imageSize || a + bpp / 8 > f.size()) return false;
      uint8_t c0[16], c1[16] = {};
      Bc4(f.data() + a, c0);
      if (bpp == 128) Bc4(f.data() + a + 8, c1);
      for (int i = 0; i < 16; ++i) {
        const int x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
        if (x >= w || y >= h) continue;
        uint8_t* p = out->px.data() + ((size_t)y * w + x) * 4;
        p[0] = c0[i], p[1] = c1[i], p[2] = 0, p[3] = 255;
      }
    }
  }
  return true;
}

bool LoadWaitRing(const std::filesystem::path& szs, WaitRing* out) {
  std::ifstream in(szs, std::ios::binary);
  if (!in) return false;
  std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  // (LoadingIcon.szs holds LoadingIcon.arc, the layout's own archive)
  if (std::vector<uint8_t> inner = ArchiveFile(d, ".arc"); !inner.empty()) d = std::move(inner);
  return DecodeBflim(ArchiveFile(d, "timg/LoadingRotate_01^s.bflim"), &out->track) &&
         DecodeBflim(ArchiveFile(d, "timg/LoadingRotate_05^t.bflim"), &out->arc);
}

}  // namespace ui
