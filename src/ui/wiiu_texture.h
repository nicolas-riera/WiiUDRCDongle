#pragma once
// Wii U layout textures (BFLIM) from the user's own system files, decoded to
// pixels: GX2 2D-tiled surfaces (R6xx/R7xx address library: 2 pipes, 4 banks,
// 256-byte interleave) in the block-compressed formats the menus use for
// masks (BC4, BC5).
#include <cstdint>
#include <filesystem>
#include <vector>

namespace ui {

struct Texture {
  int w = 0, h = 0;
  // Per pixel: the texture's channels, 4 bytes (R, G, B, A). BC4 (one
  // channel) gives it in R; BC5 in R and G.
  std::vector<uint8_t> px;
};

// A BFLIM file; false if its format is not one of those above.
bool DecodeBflim(const std::vector<uint8_t>& file, Texture* out);

// The Wii U's waiting ring ("Please wait...", HOME Menu LoadingIcon layout):
// a quarter of its grey track (mirrored into the whole ring) and the cyan arc
// that turns over it.
struct WaitRing {
  Texture track;  // 100 x 100, one quarter (top left)
  Texture arc;    // 200 x 200
};
bool LoadWaitRing(const std::filesystem::path& layoutSzs, WaitRing* out);

}  // namespace ui
