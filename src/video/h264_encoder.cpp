#include "video/h264_encoder.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <windows.h>

#include <format>

extern "C" {
#include <x264.h>
extern int x264_drc_mv_lim[4];
extern int x264_drc_mv_out, x264_drc_mv_absmax[2], x264_drc_mv_out_type[32], x264_drc_mv_clamped;  // (encoder/encoder.c)
// drc-x264 (encoder/ratecontrol.c): per-macroblock QP and size callbacks.
extern int (*x264_drc_mb_qp_cb)(void* opaque, int mb_xy);
extern void (*x264_drc_mb_bits_cb)(void* opaque, int mb_xy, int bits, const uint8_t* cabac_start,
                                   const uint8_t* cabac_written);
extern void* x264_drc_cb_opaque;
extern int x264_drc_last_qp;  // (encoder/ratecontrol.c)
}

namespace video {

int qpDeltaLimited = 0;  // macroblocks whose QP was kept within a delta of the last one (stats)

void SetMvBounds(int minX, int maxX, int minY, int maxY) {
  x264_drc_mv_lim[0] = minX;
  x264_drc_mv_lim[1] = maxX;
  x264_drc_mv_lim[2] = minY;
  x264_drc_mv_lim[3] = maxY;
}

std::string TakeMvStats() {
  std::string s = std::format("{} macroblocks with vectors brought back within the pad's reach, {} coded outside it, "
                              "largest |x| {:.2f} |y| {:.2f} px",
                              x264_drc_mv_clamped, x264_drc_mv_out, x264_drc_mv_absmax[0] / 4.0, x264_drc_mv_absmax[1] / 4.0);
  for (int t = 0; t < 32; ++t)
    if (x264_drc_mv_out_type[t]) s += std::format(", type {}: {}", t, x264_drc_mv_out_type[t]), x264_drc_mv_out_type[t] = 0;
  s += std::format("; {} macroblocks' QP kept within a delta of the previous one", qpDeltaLimited);
  qpDeltaLimited = 0;
  x264_drc_mv_out = x264_drc_mv_clamped = x264_drc_mv_absmax[0] = x264_drc_mv_absmax[1] = 0;
  return s;
}

namespace {
constexpr int kMbW = (kWidth + 15) / 16, kMbH = (kHeight + 15) / 16;
constexpr int kMbs = kMbW * kMbH;
constexpr int kMbPerChunk = kMbs / 5;  // 6 rows

// QP ladder of the console (docs/console-stream.md): IDR frames mostly at 12,
// changed areas enter at 18-32 (we allow up to 40 for heavy motion), then 12,
// then 1.
constexpr int kQpFine = 1, kQpMid = 12, kQpEntryMin = 14, kQpChangedMax = 38, kQpEntryMax = 45, kQpIdr = 12;
// Byte budgets per chunk, held macroblock by macroblock like a hardware
// encoder's rate control: before each changed (or IDR) macroblock, the QP is
// the finest whose predicted size fits what is left of the chunk's budget
// shared among the chunk's remaining macroblocks; predictions are corrected
// by the sizes of the macroblocks already coded in the frame. The console's
// P frames average ~5 KB (2.5 Mbit/s) and peak at ~31 KB (~6.2 KB per chunk);
// its IDR frames reach 53.6 KB (chunks up to ~11.4 KB). Refinement only
// spends what is left of a 4 KB-per-chunk allowance.
// Chunks go out spread over their 2.78 ms slots like the console's, so its P
// budget applies: 6 KB per chunk (30 KB frames; the pad took frames up to
// 34 KB). IDR frames are NOT console-sized: our 52-57 KB IDRs (dense Steam
// text at QP 12) were never decoded by the pad, which then asked for an IDR
// on every frame for minutes (frozen picture, log 2026-11-22 22:21). They
// start at 5 KB per chunk and the streamer lowers that when the pad keeps
// asking; refinement brings the picture back to QP 12 / 1 within frames.
// Changed areas share a 42 KB frame target (~20 Mbit/s while everything
// moves; the radio runs at MCS7, 72 Mbit/s), chunk by chunk in proportion to
// their complexity, and what a chunk does not use goes to the next ones (when
// scrolling, only the strip of new text at the bottom costs anything); P
// chunks up to 10 KB. Refinement spends what is left up to 8 KB per chunk, so
// a new page of small text is sharp after 2-3 frames. All P budgets are
// scaled down by the streamer while the pad is rejecting frames.
constexpr int kChunkRefineBits = 8000 * 8, kChunkMaxBits = 10000 * 8, kIdrChunkBytesDefault = 5000;
constexpr double kChangedTargetBits = 42000 * 8;

enum Kind : uint8_t { kHold, kChanged, kRefine, kIdr };

void NoLog(void*, int, const char*, va_list) {}
}  // namespace

struct H264Encoder::Impl {
  x264_t* enc = nullptr;
  // Chunk delivery. The DRC patch cuts the CABAC stream into one NAL per
  // 6-row chunk; a chunk's last bytes are final only once the CABAC coder has
  // written past them (carry propagation), so each chunk is handed out from
  // the macroblock callback as soon as that is the case, while the rest of
  // the picture is still being encoded, like the console's hardware encoder.
  struct Part {
    int chunk;
    size_t off, n;  // relative to the CABAC start (robust to buffer reallocation)
  };
  std::vector<Part> parts;
  std::array<std::vector<uint8_t>, 5> bufs;
  std::array<bool, 5> sent{};
  int closedUpTo = -1;  // chunks <= this have all their parts
  const uint8_t* cabacStart = nullptr;
  const ChunkSink* sink = nullptr;
  bool bad = false;

  // Refinement state: the QP the pad's picture of each macroblock was last
  // coded at (51 = unknown), and this frame's plan.
  std::vector<uint8_t> prev;  // previous source picture
  std::array<uint8_t, kMbs> level{}, kind{}, used{}, granted{};
  std::array<int, kMbs> bits{};
  int qEntry = 24, idrQp = kQpIdr;
  // Size model: bits at QP 24 = kI * complexity (luma gradient energy of the
  // source macroblock), learned from the macroblocks that actually cost bits
  // (intra-like ones), so it is a pessimistic start for each frame; within
  // the frame, the measured/predicted ratio corrects it (cheap motion such
  // as scrolling).
  std::array<float, kMbs> cplx{};
  std::array<double, 5> cLeft{};  // complexity of the controlled macroblocks not coded yet, per chunk
  double kI = 0.05;
  int lastQ = 0;  // previous controlled macroblock's QP (QP moves smoothly)
  double predSum = 0, actSum = 0;       // this frame: predicted vs actual bits of the controlled macroblocks
  std::array<float, kMbs> pred{};
  double refineBits[2] = {1200, 4000};  // bits to refine a macroblock to QP 12 / QP 1
  int curChunk = -1, chunkBits = 0, frameBits = 0;
  int idrChunkBits = kIdrChunkBytesDefault * 8;
  double scale = 1.0;  // P budgets factor (SetBudgetScale)
  std::array<int, 5> changedBudget{};
  bool forceAll = true;
  std::array<std::vector<uint8_t>, 5> skipBufs;  // an all-skip P frame (same bytes for any picture)
  bool haveSkip = false;
  int frameNo = -1;
  int speed = 0;
  x264_param_t base{};  // the parameters as opened (speed 0)
  EncodeStats st;

  // Luma gradient energy per macroblock (+ a floor: flat blocks still cost).
  void Complexity(const uint8_t* y) {
    for (int my = 0; my < kMbH; ++my)
      for (int mx = 0; mx < kMbW; ++mx) {
        int x0 = mx * 16, x1 = std::min(x0 + 16, kWidth - 1);
        int y0 = my * 16, y1 = std::min(y0 + 16, kHeight - 1);
        int sum = 0;
        for (int yy = y0; yy < y1; ++yy) {
          const uint8_t* r = y + (size_t)yy * kWidth;
          for (int xx = x0; xx < x1; ++xx) sum += std::abs(r[xx + 1] - r[xx]) + std::abs(r[xx + kWidth] - r[xx]);
        }
        cplx[my * kMbW + mx] = (float)(sum + 1500);
      }
  }

  void Deliver(int c, const uint8_t* base) {
    if (sent[c]) return;
    auto& b = bufs[c];
    b.clear();
    for (auto& pt : parts)
      if (pt.chunk == c) b.insert(b.end(), base + pt.off, base + pt.off + pt.n);
    sent[c] = true;
    if (sink && *sink) (*sink)(c, {b.data(), b.size()});
  }

  // Hands out every closed chunk whose bytes the CABAC coder has written.
  void DeliverReady(const uint8_t* start, const uint8_t* written) {
    // A carry can still increment the last byte written (cabac_putbyte:
    // p[-1] += carry); everything before it is final.
    if (written <= start) return;
    size_t done = (size_t)(written - start) - 1;
    for (int c = 0; c <= closedUpTo && c < 5; ++c) {
      if (sent[c]) continue;
      size_t end = 0;
      for (auto& pt : parts)
        if (pt.chunk == c) end = std::max(end, pt.off + pt.n);
      if (end > done) return;  // in order
      Deliver(c, start);
    }
  }

  static void OnNal(x264_t*, x264_nal_t* nal, void* opaque) {
    auto* self = static_cast<Impl*>(opaque);
    if (nal->i_type != NAL_SLICE && nal->i_type != NAL_SLICE_IDR) return;
    int idx = nal->i_first_mb / kMbPerChunk;
    if (idx < 0 || !self->cabacStart) {
      self->bad = true;
      return;
    }
    idx = std::min(idx, 4);
    self->parts.push_back({idx, (size_t)(nal->p_payload - self->cabacStart), (size_t)nal->i_payload});
    // The next part starts in a later chunk: this one is complete.
    self->closedUpTo = std::max(self->closedUpTo, idx);
  }

  // QP for a rate-controlled macroblock: the one that fits what is left of
  // the chunk's budget to all its remaining controlled macroblocks at a
  // uniform QP (so the picture has one quality, not sharp blocks next to
  // smeared ones), moving by at most 2 from one macroblock to the next. A
  // chunk that runs out does not drop to QP 45+: at those QPs x264 keeps the
  // previous picture under the new one (ghost text on page changes); it
  // overshoots instead, up to 1.3x its budget.
  int UniformQp(int mb, int base, double budget, int softMax, int hardMax) {
    double ratio = predSum > 2000 ? std::clamp(actSum / predSum, 0.05, 4.0) : 1.0;
    int c = mb / kMbPerChunk;
    double left = budget - chunkBits;
    int q;
    if (chunkBits > budget * 1.3) {
      q = hardMax;
    } else {
      q = left > 0 ? (int)std::ceil(24 + 6 * std::log2(std::max(1e-9, kI * ratio * cLeft[c] / left))) : softMax;
      q = std::clamp(q, base, softMax);
      if (lastQ) q = std::clamp(q, std::max(base, lastQ - 2), std::max(base, std::min(softMax, lastQ + 2)));
    }
    q = std::clamp(q, 1, 51);
    pred[mb] = (float)(kI * cplx[mb] * std::exp2((24 - q) / 6.0));
    cLeft[c] -= cplx[mb];
    lastQ = q;
    return q;
  }

  static int OnMbQp(void* o, int mb) {
    auto* s = static_cast<Impl*>(o);
    if (mb < 0 || mb >= kMbs) return 32;
    int c = mb / kMbPerChunk;
    if (c != s->curChunk) {
      s->curChunk = c, s->chunkBits = 0;
      // This chunk's share of what is left of the frame target, by
      // complexity still to code.
      double later = 0;
      for (int k = c; k < 5; ++k) later += s->cLeft[k];
      double left = std::max(0.0, kChangedTargetBits * s->scale - s->frameBits);
      double cap = kChunkMaxBits * s->scale;
      s->changedBudget[c] = (int)(later > 0 ? std::min(cap, left * s->cLeft[c] / later) : cap);
    }
    int q;
    switch (s->kind[mb]) {
      case kIdr:
        // The budget is a hard limit (an oversized IDR is lost): up to QP 51.
        q = s->UniformQp(mb, s->idrQp, s->idrChunkBits / 1.3, 51, 51);
        break;
      case kChanged:
        q = s->UniformQp(mb, kQpEntryMin, s->changedBudget[c], kQpChangedMax, kQpEntryMax);
        break;
      case kRefine: {
        int target = s->level[mb] > kQpMid ? kQpMid : kQpFine;
        double need = s->refineBits[target == kQpFine] + s->kI * s->cLeft[c] * std::exp2((24 - s->qEntry) / 6.0);
        if (s->chunkBits + need <= kChunkRefineBits * s->scale) {
          q = target;
          s->granted[mb] = 1;
        } else {
          q = std::max<int>(s->level[mb], kQpMid);
        }
        break;
      }
      default:
        // Nothing to do: at QP 12 or above the residual against the pad's
        // picture quantizes to zero, so x264 skips it, while a skip whose
        // predicted vector would displace the block is still rejected.
        q = std::max<int>(s->level[mb], kQpMid);
    }
    q = std::clamp(q, 1, 51);
    // mb_qp_delta stays within -26..+25 of the last coded QP: beyond, it only
    // means something modulo 52, which the pad's decoder gets wrong (blocks
    // decoded at another QP: dark / striped squares that stayed and spread
    // around the menu's floating icons, a refined QP 1 background next to
    // moving icons at 30-45, 2026-11-24 23:38, clean radio, no IDR request).
    const int lo = std::max(1, x264_drc_last_qp - 26), hi = std::min(51, x264_drc_last_qp + 25);
    if (q < lo || q > hi) {
      q = std::clamp(q, lo, hi);
      ++qpDeltaLimited;
    }
    s->used[mb] = (uint8_t)q;
    return q;
  }

  static void OnMbBits(void* o, int mb, int b, const uint8_t* start, const uint8_t* written) {
    auto* s = static_cast<Impl*>(o);
    s->cabacStart = start;
    if (mb >= 0 && mb < kMbs) {
      s->chunkBits += b;
      s->frameBits += b;
      s->bits[mb] = b;
      if (s->kind[mb] == kChanged || s->kind[mb] == kIdr) s->predSum += s->pred[mb], s->actSum += b;
    }
    s->DeliverReady(start, written);
  }

  // Marks the macroblocks whose source pixels differ from the previous picture.
  int Diff(const uint8_t* cur) {
    int n = 0;
    const uint8_t* pu = prev.data() + kWidth * kHeight;
    const uint8_t* cu = cur + kWidth * kHeight;
    const size_t cw = kWidth / 2, ch = kHeight / 2;
    for (int my = 0; my < kMbH; ++my)
      for (int mx = 0; mx < kMbW; ++mx) {
        int x0 = mx * 16, w = std::min(16, kWidth - x0);
        bool diff = false;
        for (int y = my * 16; y < std::min(my * 16 + 16, kHeight) && !diff; ++y)
          diff = memcmp(prev.data() + (size_t)y * kWidth + x0, cur + (size_t)y * kWidth + x0, w) != 0;
        int cx0 = mx * 8, cw8 = (int)std::min<size_t>(8, cw - cx0);
        for (int plane = 0; plane < 2 && !diff; ++plane) {
          size_t po = plane * cw * ch;
          for (int y = my * 8; y < std::min<int>(my * 8 + 8, (int)ch) && !diff; ++y)
            diff = memcmp(pu + po + y * cw + cx0, cu + po + y * cw + cx0, cw8) != 0;
        }
        int mb = my * kMbW + mx;
        kind[mb] = diff ? kChanged : (level[mb] > kQpFine ? kRefine : kHold);
        n += diff;
      }
    return n;
  }

  // Diagnostics (DRC_RECON=file): x264's reconstruction of every frame, i.e.
  // what the pad's picture must be, as raw 854x480 I420, to compare
  // bit for bit with a reference decoder's output of the same stream.
  FILE* recon = nullptr;
  std::vector<uint8_t> lastRecon;  // (a reused all-skip frame repeats it)
  void RepeatRecon() {
    if (recon) fwrite(lastRecon.data(), 1, lastRecon.size(), recon);
  }
  void WriteRecon(const x264_picture_t& p) {
    const auto& im = p.img;
    auto& f = lastRecon;
    f.clear();
    for (int y = 0; y < kHeight; ++y) {
      const uint8_t* r = im.plane[0] + (size_t)y * im.i_stride[0];
      f.insert(f.end(), r, r + kWidth);
    }
    std::vector<uint8_t> u(kWidth / 2), v(kWidth / 2);
    std::vector<uint8_t> us, vs;
    for (int y = 0; y < kHeight / 2; ++y) {
      if ((im.i_csp & X264_CSP_MASK) == X264_CSP_NV12) {
        const uint8_t* r = im.plane[1] + (size_t)y * im.i_stride[1];
        for (int x = 0; x < kWidth / 2; ++x) u[x] = r[2 * x], v[x] = r[2 * x + 1];
      } else {
        memcpy(u.data(), im.plane[1] + (size_t)y * im.i_stride[1], kWidth / 2);
        memcpy(v.data(), im.plane[2] + (size_t)y * im.i_stride[2], kWidth / 2);
      }
      us.insert(us.end(), u.begin(), u.end());
      vs.insert(vs.end(), v.begin(), v.end());
    }
    f.insert(f.end(), us.begin(), us.end());
    f.insert(f.end(), vs.begin(), vs.end());
    fwrite(f.data(), 1, f.size(), recon);
  }

  bool RunX264(const uint8_t* i420, bool idr, size_t& bytes) {
    x264_picture_t in;
    x264_picture_init(&in);
    in.opaque = this;
    in.img.i_csp = X264_CSP_I420;
    in.img.i_plane = 3;
    auto* y = const_cast<uint8_t*>(i420);
    in.img.plane[0] = y;
    in.img.i_stride[0] = kWidth;
    in.img.plane[1] = y + kWidth * kHeight;
    in.img.i_stride[1] = kWidth / 2;
    in.img.plane[2] = in.img.plane[1] + (kWidth / 2) * (kHeight / 2);
    in.img.i_stride[2] = kWidth / 2;
    in.i_type = idr ? X264_TYPE_IDR : X264_TYPE_P;
    parts.clear();
    predSum = actSum = 0;
    sent.fill(false);
    closedUpTo = -1;
    cabacStart = nullptr;
    bad = false;
    curChunk = -1;
    frameBits = 0;
    chunkBits = 0;
    x264_drc_mb_qp_cb = &OnMbQp;
    x264_drc_mb_bits_cb = &OnMbBits;
    x264_drc_cb_opaque = this;
    x264_nal_t* nals;
    int n;
    x264_picture_t pic;
    int r = x264_encoder_encode(enc, &nals, &n, &in, &pic);
    x264_drc_mb_qp_cb = nullptr;
    x264_drc_mb_bits_cb = nullptr;
    x264_drc_cb_opaque = nullptr;
    if (r < 0 || bad || parts.empty()) return false;
    if (recon) WriteRecon(pic);
    // Everything is final now: the slice NALs returned by x264 point into its
    // (possibly reallocated) buffer, and the first one starts the CABAC data.
    const uint8_t* base = nullptr;
    for (int i = 0; i < n && !base; ++i)
      if (nals[i].i_type == NAL_SLICE || nals[i].i_type == NAL_SLICE_IDR) base = nals[i].p_payload;
    if (!base) return false;
    base -= parts.front().off;
    for (int c = 0; c < 5; ++c) Deliver(c, base);
    bytes = 0;
    for (auto& pt : parts) bytes += pt.n;
    return true;
  }
};

H264Encoder::H264Encoder(const char* preset, const EncoderTuning& t) : impl_(std::make_unique<Impl>()) {
  x264_param_t p;
  char presetEnv[16] = {};
  if (GetEnvironmentVariableA("DRC_PRESET", presetEnv, sizeof(presetEnv))) preset = presetEnv;  // diagnostics
  x264_param_default_preset(&p, preset, "zerolatency");
  p.i_width = kWidth;
  p.i_height = kHeight;
  p.i_csp = X264_CSP_I420;
  // Stream shape fixed by the pad's SPS/PPS: High profile tools off except
  // CABAC, 1 reference, constrained intra, no B frames, no weighted prediction.
  p.analyse.inter &= ~X264_ANALYSE_PSUB16x16;
  if (GetEnvironmentVariableA("DRC_P8X8", nullptr, 0)) p.analyse.inter |= X264_ANALYSE_PSUB16x16;  // (diagnostics)
  p.b_cabac = 1;
  p.b_interlaced = 0;
  p.i_bframe = 0;
  p.i_bframe_pyramid = 0;
  p.i_frame_reference = 1;
  p.b_constrained_intra = 1;
  p.analyse.i_weighted_pred = 0;
  p.analyse.b_weighted_bipred = 0;
  p.analyse.b_transform_8x8 = 0;
  p.analyse.i_chroma_qp_offset = 0;
  // Like the console: IDR frames only when asked for, no intra refresh sweep.
  p.i_keyint_max = X264_KEYINT_MAX_INFINITE;
  p.i_keyint_min = X264_KEYINT_MAX_INFINITE;
  p.i_scenecut_threshold = -1;
  p.b_intra_refresh = 0;
  // Rate control is ours, per macroblock (callbacks above). CRF only keeps
  // x264's QP tables open over the whole 1-51 range.
  p.rc.i_rc_method = X264_RC_CRF;
  p.rc.f_rf_constant = 23;
  p.rc.i_qp_min = 1;
  p.rc.i_qp_max = 51;
  p.rc.i_aq_mode = X264_AQ_NONE;
  p.rc.b_mb_tree = 0;
  p.rc.i_lookahead = 0;
  p.rc.i_vbv_buffer_size = 0;
  p.rc.i_vbv_max_bitrate = 0;
  p.rc.f_ip_factor = 1.0f;
  p.i_fps_num = 60000;
  p.i_fps_den = 1001;
  p.b_repeat_headers = 0;
  p.b_aud = 0;
  p.b_drh_mode = 1;  // one NAL per 6 macroblock rows, no slice header
  p.i_threads = 1;
  p.b_sliced_threads = 0;
  p.i_slice_count = 1;
  p.nalu_process = &Impl::OnNal;
  p.i_log_level = X264_LOG_NONE;
  p.pf_log = NoLog;
  if (GetEnvironmentVariableA("DRC_X264_LOG", nullptr, 0)) {  // diagnostics: stats to stderr
    p.i_log_level = X264_LOG_INFO;
    p.pf_log = [](void*, int, const char* fmt, va_list ap) { vfprintf(stderr, fmt, ap); };
  }
  if (t.inter >= 0) p.analyse.inter = (unsigned)t.inter;
  if (t.intra >= 0) p.analyse.intra = (unsigned)t.intra;
  if (t.subme >= 0) p.analyse.i_subpel_refine = t.subme;
  if (t.mvRange >= 0) p.analyse.i_mv_range = t.mvRange;
  // The console's vectors point in every direction but stay within x -70..64,
  // y -55..50 px (13 000 frames measured): the pad's decoder presumably only
  // has that window of the reference around each macroblock. Unbounded x264
  // vectors (up to 510 px) left garbled, shifted blocks on the pad while
  // ffmpeg decoded the same stream perfectly. Diagnostics: DRC_MVX / DRC_MVY.
  {
    char v[16] = {};
    int mx = GetEnvironmentVariableA("DRC_MVX", v, sizeof(v)) ? atoi(v) : 64;
    int my = GetEnvironmentVariableA("DRC_MVY", v, sizeof(v)) ? atoi(v) : 48;
    SetMvBounds(-mx, mx, -my, my);
  }
  {
    wchar_t rp[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"DRC_RECON", rp, MAX_PATH)) {
      impl_->recon = _wfopen(rp, L"wb");
      p.b_full_recon = 1;
    }
  }
  x264_param_apply_profile(&p, "main");
  impl_->enc = x264_encoder_open(&p);
  if (impl_->enc) x264_encoder_parameters(impl_->enc, &impl_->base);
  impl_->level.fill(51);
}

H264Encoder::~H264Encoder() {
  if (impl_->enc) x264_encoder_close(impl_->enc);
  if (impl_->recon) fclose(impl_->recon);
}

void H264Encoder::IntraRefresh() { impl_->forceAll = true; }

void H264Encoder::SetIdrChunkBytes(int bytes) { impl_->idrChunkBits = std::clamp(bytes, 800, 12000) * 8; }

void H264Encoder::SetBudgetScale(double s) { impl_->scale = std::clamp(s, 0.2, 1.0); }

void H264Encoder::SetSpeed(int level) {
  level = std::clamp(level, 0, 2);
  if (!impl_->enc || level == impl_->speed) return;
  x264_param_t p;
  x264_encoder_parameters(impl_->enc, &p);
  const x264_param_t& b = impl_->base;
  p.analyse.i_subpel_refine = b.analyse.i_subpel_refine;
  p.analyse.i_me_method = b.analyse.i_me_method;
  p.analyse.i_me_range = b.analyse.i_me_range;
  p.analyse.i_trellis = b.analyse.i_trellis;
  p.analyse.inter = b.analyse.inter;
  p.analyse.b_mixed_references = b.analyse.b_mixed_references;
  if (level >= 1) {  // ~veryfast
    p.analyse.i_subpel_refine = std::min(p.analyse.i_subpel_refine, 2);
    p.analyse.i_trellis = 0;
    p.analyse.inter &= ~X264_ANALYSE_PSUB8x8;
  }
  if (level >= 2) {  // ~superfast
    p.analyse.i_subpel_refine = 1;
    p.analyse.i_me_method = X264_ME_DIA;
    p.analyse.inter &= ~(X264_ANALYSE_PSUB16x16 | X264_ANALYSE_PSUB8x8);
  }
  if (x264_encoder_reconfig(impl_->enc, &p) == 0) impl_->speed = level;
}

int H264Encoder::speed() const { return impl_->speed; }

bool H264Encoder::ok() const { return impl_->enc != nullptr; }

const EncodeStats& H264Encoder::stats() const { return impl_->st; }

bool H264Encoder::Encode(const uint8_t* i420, bool idr, Chunks& out) {
  if (!Encode(i420, idr, ChunkSink{})) return false;
  for (int i = 0; i < 5; ++i) out[i] = {impl_->bufs[i].data(), impl_->bufs[i].size()};
  return true;
}

bool H264Encoder::EncodeUnchanged(const ChunkSink& sink) {
  Impl& m = *impl_;
  if (!m.enc || m.prev.size() != kI420Size || m.forceAll) return false;
  ++m.frameNo;
  m.st = {};
  if (m.haveSkip) {
    m.bufs = m.skipBufs;
    for (int i = 0; i < 5; ++i) {
      if (sink) sink(i, {m.bufs[i].data(), m.bufs[i].size()});
      m.st.bytes += m.bufs[i].size();
    }
    m.st.reused = true;
    m.RepeatRecon();
    return true;
  }
  m.granted.fill(0);
  m.kind.fill(kHold);
  m.cLeft.fill(0);
  m.lastQ = 0;
  m.sink = &sink;
  size_t bytes = 0;
  bool ok = m.RunX264(m.prev.data(), false, bytes);
  m.sink = nullptr;
  return ok;  // (levels unchanged: every macroblock was held)
}

bool H264Encoder::Encode(const uint8_t* i420, bool idr, const ChunkSink& sink) {
  Impl& m = *impl_;
  if (!m.enc) return false;
  ++m.frameNo;
  m.st = {};
  m.granted.fill(0);
  m.sink = &sink;
  size_t bytes = 0;
  m.Complexity(i420);
  m.lastQ = 0;
  if (idr) {
    m.kind.fill(kIdr);
    m.idrQp = kQpIdr;
    m.cLeft.fill(0);
    for (int i = 0; i < kMbs; ++i) m.cLeft[i / kMbPerChunk] += m.cplx[i];
    bool ok = m.RunX264(i420, true, bytes);
    m.sink = nullptr;
    if (!ok) return false;
    m.st.idrQp = m.idrQp;
    m.st.changed = kMbs;
  } else {
    int nChanged;
    if (m.forceAll || m.prev.size() != kI420Size) {
      m.kind.fill(kChanged);
      nChanged = kMbs;
    } else {
      nChanged = m.Diff(i420);
    }
    bool pending = false;
    for (int i = 0; i < kMbs && !pending; ++i) pending = m.kind[i] != kHold;
    if (!pending && m.haveSkip) {
      // Nothing changed and everything is at QP 1: the console sends an
      // all-skip frame; its bytes do not depend on the picture.
      m.bufs = m.skipBufs;
      for (int i = 0; i < 5; ++i) {
        if (sink) sink(i, {m.bufs[i].data(), m.bufs[i].size()});
        m.st.bytes += m.bufs[i].size();
      }
      m.sink = nullptr;
      m.st.reused = true;
      m.RepeatRecon();
      return true;
    }
    m.cLeft.fill(0);
    double cTotal = 0;
    for (int i = 0; i < kMbs; ++i)
      if (m.kind[i] == kChanged) m.cLeft[i / kMbPerChunk] += m.cplx[i], cTotal += m.cplx[i];
    // Planned QP (stats, refinement reserve): the changed area within its target.
    m.qEntry = cTotal > 0 ? std::clamp((int)std::ceil(24 + 6 * std::log2(m.kI * cTotal / (kChangedTargetBits * m.scale))),
                                       kQpEntryMin, kQpEntryMax)
                          : kQpEntryMin;
    bool ok = m.RunX264(i420, false, bytes);
    m.sink = nullptr;
    if (!ok) return false;
    m.st.changed = nChanged;
    m.st.qpEntry = m.qEntry;
  }
  m.forceAll = false;

  // Bookkeeping: what the pad now has, and the cost estimates.
  double chSum = 0, chC = 0, refSum[2] = {0, 0};
  int chN = 0, refN[2] = {0, 0};
  bool allSkip = !idr;
  for (int i = 0; i < kMbs; ++i) {
    if (m.bits[i] >= 4) allSkip = false;
    switch (m.kind[i]) {
      case kIdr:
      case kChanged:
        m.level[i] = m.used[i];
        if (m.bits[i] >= 48) chSum += m.bits[i] * std::exp2((m.used[i] - 24) / 6.0), chC += m.cplx[i], ++chN;
        if (m.kind[i] == kChanged) allSkip = false;
        break;
      case kRefine:
        if (m.granted[i]) {
          int f = m.used[i] == kQpFine;
          refSum[f] += m.bits[i];
          ++refN[f];
          m.level[i] = m.used[i];
          ++m.st.refined;
          allSkip = false;
        }
        break;
      default:
        break;
    }
    if (m.level[i] > kQpFine) ++m.st.pending;
  }
  if (chN >= 20 && chC > 0) m.kI = std::clamp(0.7 * m.kI + 0.3 * chSum / chC, 1e-3, 10.0);
  for (int f = 0; f < 2; ++f)
    if (refN[f]) m.refineBits[f] = std::clamp(0.7 * m.refineBits[f] + 0.3 * refSum[f] / refN[f], 50.0, 40000.0);
  if (allSkip && !m.haveSkip) {
    m.skipBufs = m.bufs;
    m.haveSkip = true;
  }
  static const bool dump = GetEnvironmentVariableA("DRC_MBDUMP", nullptr, 0) != 0;  // diagnostics
  if (dump) {
    for (int c = 0; c < 5; ++c) {
      int b = 0, n = 0, qs = 0, qmin = 99, qmax = 0;
      for (int i = c * kMbPerChunk; i < std::min(kMbs, (c + 1) * kMbPerChunk); ++i) {
        b += m.bits[i];
        if (m.kind[i] == kChanged || m.kind[i] == kIdr)
          ++n, qs += m.used[i], qmin = std::min<int>(qmin, m.used[i]), qmax = std::max<int>(qmax, m.used[i]);
      }
      fprintf(stderr, "  c%d %5d B budget %5d changed %3d q %4.1f [%d..%d]\n", c, b / 8, m.changedBudget[c] / 8, n,
              n ? (double)qs / n : 0.0, n ? qmin : 0, qmax);
    }
    fprintf(stderr, "  frame %d kI %.4f qEntry %d\n", m.frameNo, m.kI, m.qEntry);
  }
  m.prev.assign(i420, i420 + kI420Size);
  m.st.bytes = bytes;
  return true;
}

}  // namespace video
