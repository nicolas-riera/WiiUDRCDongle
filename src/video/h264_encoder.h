#pragma once
// H.264 encoder for the GamePad screen, modelled on the Wii U console's own
// encoder (measured in docs/console-stream.md): 854x480, CABAC, one slice per
// frame cut into 5 chunks of 6 macroblock rows, no SPS/PPS/slice header (the
// GamePad has them hard-coded), and per-macroblock progressive refinement:
// - a macroblock whose picture changed is coded at an entry QP (18 to 40,
//   chosen so the changed area fits the frame budget);
// - a macroblock that did not change is re-coded at QP 12, then at QP 1
//   (near lossless), as far as each chunk's byte budget allows;
// - a macroblock already at QP 1 is skipped.
// IDR frames only on request (no periodic refresh); motion vectors are free.
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace video {

constexpr int kWidth = 854;
constexpr int kHeight = 480;
// I420: Y plane (854x480) then U and V planes (427x240).
constexpr size_t kI420Size = kWidth * kHeight * 3 / 2;

using Chunks = std::array<std::span<const uint8_t>, 5>;
// Receives each chunk (0-4, in order) as soon as its bytes are final, while
// the rest of the frame is still being encoded. The span is valid until the
// next Encode() call.
using ChunkSink = std::function<void(int chunk, std::span<const uint8_t> data)>;

// Optional overrides of x264 analysis settings (-1 = keep), diagnostics.
struct EncoderTuning {
  int inter = -1;     // x264 analyse.inter flags (P-frame partitions / intra in P)
  int intra = -1;     // x264 analyse.intra flags (I frames)
  int subme = -1;     // subpixel refinement (0 = full-pel motion vectors)
  int mvRange = -1;   // max vertical MV range (pixels)
  bool deadzone = false;
};

// What the last Encode() did (diagnostics).
struct EncodeStats {
  int changed = 0;   // macroblocks whose picture changed
  int refined = 0;   // unchanged macroblocks re-coded at a finer QP
  int pending = 0;   // macroblocks still above QP 1 after this frame
  int qpEntry = 0;   // QP of the changed macroblocks
  int idrQp = 0;     // QP of the IDR frame (IDR only)
  bool reused = false;  // nothing to code: the cached all-skip frame was returned
  size_t bytes = 0;
};

class H264Encoder {
 public:
  explicit H264Encoder(const char* preset = "faster", const EncoderTuning& t = {});
  ~H264Encoder();
  H264Encoder(const H264Encoder&) = delete;
  H264Encoder& operator=(const H264Encoder&) = delete;

  // Kept for the diagnostics tools: re-codes the whole picture (all
  // macroblocks back to the refinement start), no intra sweep.
  void IntraRefresh();
  // Byte budget per chunk of the next IDR frames (the streamer lowers it when
  // the pad keeps asking for IDRs: one it could not take).
  void SetIdrChunkBytes(int bytes);
  // Factor (0.2-1) on the P frame budgets (lowered while the pad rejects frames).
  void SetBudgetScale(double s);
  // Analysis effort: 0 = normal ("faster" preset), 1 = cheaper (~veryfast),
  // 2 = cheapest (~superfast). Changed on the fly (no IDR): the streamer
  // lowers it while encoding runs late (busy CPU), at a small quality cost.
  void SetSpeed(int level);
  int speed() const;
  bool ok() const;
  // Encodes one I420 frame. The chunks point into the encoder and stay valid
  // until the next call. Returns false if x264 failed or did not produce the
  // 5 expected chunks.
  bool Encode(const uint8_t* i420, bool idr, Chunks& out);
  // Same, handing out each chunk as soon as it is ready (the console's
  // hardware encoder sends a frame chunk by chunk as it encodes it).
  bool Encode(const uint8_t* i420, bool idr, const ChunkSink& sink);
  // A frame that changes nothing (the previous picture again, nothing
  // refined): a few hundred bytes. The pad needs a frame at every tick: a
  // tick without one makes it ask for an IDR.
  bool EncodeUnchanged(const ChunkSink& sink);
  const EncodeStats& stats() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Diagnostics: bounds the encoder's motion vectors (pixels; +-9999 = free).
void SetMvBounds(int minX, int maxX, int minY, int maxY);
// Diagnostics: motion vectors coded since the last call (any thread; approximate).
std::string TakeMvStats();

}  // namespace video
