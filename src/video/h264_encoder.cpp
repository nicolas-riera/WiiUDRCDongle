#include "video/h264_encoder.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <windows.h>

extern "C" {
#include <x264.h>
extern int x264_drc_mv_lim[4];
extern int x264_drc_row_qp;  // drc-x264 diagnostics (encoder/analyse.c)
}

namespace video {

void SetMvBounds(int minX, int maxX, int minY, int maxY) {
  x264_drc_mv_lim[0] = minX;
  x264_drc_mv_lim[1] = maxX;
  x264_drc_mv_lim[2] = minY;
  x264_drc_mv_lim[3] = maxY;
}

namespace {
constexpr int kMbPerFrame = ((kWidth + 15) / 16) * ((kHeight + 15) / 16);
constexpr int kMbPerChunk = kMbPerFrame / 5;
void NoLog(void*, int, const char*, va_list) {}
}  // namespace

struct H264Encoder::Impl {
  x264_t* enc = nullptr;
  // One buffer per 6-row chunk. The DRC patch only cuts a chunk once the
  // CABAC stream has grown, so with rate control (rows re-encoded, empty
  // rows) a cut can land a few macroblocks late and a chunk can come in two
  // NAL units: they are merged by the chunk their first macroblock is in.
  // Spans are recorded during encoding and read only once the frame is
  // done: CABAC carry propagation can still change the last bytes of a NAL
  // after it was handed out.
  struct Part {
    int chunk;
    const uint8_t* p;
    size_t n;
  };
  std::vector<Part> parts;
  std::array<std::vector<uint8_t>, 5> bufs;
  bool bad = false;

  static void OnNal(x264_t*, x264_nal_t* nal, void* opaque) {
    auto* self = static_cast<Impl*>(opaque);
    if (nal->i_type != NAL_SLICE && nal->i_type != NAL_SLICE_IDR) return;
    int idx = nal->i_first_mb / kMbPerChunk;
    if (idx < 0) {
      self->bad = true;
      return;
    }
    self->parts.push_back({std::min(idx, 4), nal->p_payload, (size_t)nal->i_payload});
  }
};

H264Encoder::H264Encoder(const char* preset, const EncoderTuning& t) : impl_(std::make_unique<Impl>()) {
  // Settings from libdrc (src/h264-encoder.cpp); the GamePad decoder only
  // accepts this exact stream shape.
  x264_param_t p;
  char presetEnv[16] = {};
  if (GetEnvironmentVariableA("DRC_PRESET", presetEnv, sizeof(presetEnv))) preset = presetEnv;  // diagnostics
  x264_param_default_preset(&p, preset, "zerolatency");
  p.i_width = kWidth;
  p.i_height = kHeight;
  p.analyse.inter &= ~X264_ANALYSE_PSUB16x16;
  // libdrc's settings, exactly: periodic intra refresh (keyint 10-30).
  p.i_keyint_min = 10;
  p.i_keyint_max = 30;
  p.i_scenecut_threshold = -1;
  p.i_csp = X264_CSP_I420;
  p.b_cabac = 1;
  p.b_interlaced = 0;
  p.i_bframe = 0;
  p.i_bframe_pyramid = 0;
  p.i_frame_reference = 1;
  p.b_constrained_intra = 1;
  p.b_intra_refresh = 1;
  p.analyse.i_weighted_pred = 0;
  p.analyse.b_weighted_bipred = 0;
  p.analyse.b_transform_8x8 = 0;
  p.analyse.i_chroma_qp_offset = 0;
  // Rate control: constant quality (CRF) capped by a one-frame VBV buffer,
  // like the console's own encoder. A big change arrives a little soft, the following frames fill
  // in the detail within a fraction of a second; no latency is added.
  // The slice QP stays 32 in the pad's headers; x264 codes the difference per
  // macroblock (mb_qp_delta), which the decoder accepts.
  // libdrc uses a constant QP 32: visibly soft. A constant QP 18 is sharp but
  // its IDR (~28 KB) is rejected by the pad for seconds; 21 KB frames pass.
  // So: CRF 18 with a one-frame 18 KB cap (51.7 dB on the UI test vs 44.5 at
  // QP 24). DRC_QP forces a constant QP instead.
  int capKB = 18, qpMin = 14;
  float crf = 18.f;
  int qp = 24, idrQp = 24;  // QP 20 (IDR 24) and QP 18 end in IDR loops / artefacts on the pad
  {
    // Diagnostics: DRC_VBV_KB (frame cap), DRC_CRF, DRC_QP (fixed QP instead).
    char v[16] = {};
    if (GetEnvironmentVariableA("DRC_VBV_KB", v, sizeof(v))) capKB = std::clamp(atoi(v), 2, 64), qp = 0;
    if (GetEnvironmentVariableA("DRC_CRF", v, sizeof(v))) crf = (float)atof(v);
    if (GetEnvironmentVariableA("DRC_QPMIN", v, sizeof(v))) qpMin = atoi(v);
    if (GetEnvironmentVariableA("DRC_QP", v, sizeof(v))) qp = std::clamp(atoi(v), 10, 51);
    if (GetEnvironmentVariableA("DRC_IDRQP", v, sizeof(v))) idrQp = std::clamp(atoi(v), 10, 51);
    x264_drc_row_qp = GetEnvironmentVariableA("DRC_ROWQP", v, sizeof(v)) && v[0] == '1';
  }
  if (qp) {
    p.rc.i_rc_method = X264_RC_CQP;
    // x264 codes I frames at qp - 6*log2(ip_factor): IDRs at idrQp.
    idrQp = std::max(idrQp, qp);
    p.rc.i_qp_constant = p.rc.i_qp_min = qp;
    p.rc.i_qp_max = idrQp;
    p.rc.f_ip_factor = std::pow(2.f, (qp - idrQp) / 6.f);
  } else {
    p.rc.i_rc_method = X264_RC_CRF;
    p.rc.f_rf_constant = crf;
    p.rc.i_qp_min = std::max(10, qpMin);
    p.rc.i_qp_max = 51;
    if (capKB < 64) {
      p.rc.i_vbv_buffer_size = capKB * 8;      // kbit: one frame
      p.rc.i_vbv_max_bitrate = capKB * 8 * 60;  // refilled every frame at 60 Hz
    }
    p.rc.f_vbv_buffer_init = 1.0f;
    p.rc.i_aq_mode = X264_AQ_NONE;
    p.i_fps_num = 60000;
    p.i_fps_den = 1001;
  }
  if (!qp) p.rc.f_ip_factor = 1.0;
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
  {
    // Diagnostics: DRC_INTER / DRC_INTRA / DRC_SUBME override the analysis.
    char v[16] = {};
    if (GetEnvironmentVariableA("DRC_INTER", v, sizeof(v))) p.analyse.inter = (unsigned)strtol(v, nullptr, 0);
    if (GetEnvironmentVariableA("DRC_INTRA", v, sizeof(v))) p.analyse.intra = (unsigned)strtol(v, nullptr, 0);
    if (GetEnvironmentVariableA("DRC_SUBME", v, sizeof(v))) p.analyse.i_subpel_refine = atoi(v);
  }
  if (t.inter >= 0) p.analyse.inter = (unsigned)t.inter;
  if (t.intra >= 0) p.analyse.intra = (unsigned)t.intra;
  if (t.subme >= 0) p.analyse.i_subpel_refine = t.subme;
  if (t.mvRange >= 0) p.analyse.i_mv_range = t.mvRange;
  // The GamePad decodes each picture in place, over its reference: a block
  // whose motion vector points left (or up) reads pixels already replaced by
  // the new picture and the old content stays on screen. Vectors may only
  // point right and down, into what has not been decoded yet.
  SetMvBounds(0, 9999, 0, 9999);
  {
    // Diagnostics: DRC_MVX / DRC_MVY cap the motion vectors (pixels).
    char v[16] = {};
    if (GetEnvironmentVariableA("DRC_MVX", v, sizeof(v))) x264_drc_mv_lim[0] = -(x264_drc_mv_lim[1] = atoi(v));
    if (GetEnvironmentVariableA("DRC_MVY", v, sizeof(v))) x264_drc_mv_lim[2] = -(x264_drc_mv_lim[3] = atoi(v));
  }
  x264_param_apply_profile(&p, "main");
  impl_->enc = x264_encoder_open(&p);
}

H264Encoder::~H264Encoder() {
  if (impl_->enc) x264_encoder_close(impl_->enc);
}

void H264Encoder::IntraRefresh() {
  if (impl_->enc) x264_encoder_intra_refresh(impl_->enc);
}

bool H264Encoder::ok() const { return impl_->enc != nullptr; }

bool H264Encoder::Encode(const uint8_t* i420, bool idr, Chunks& out) {
  if (!impl_->enc) return false;
  x264_picture_t in;
  x264_picture_init(&in);
  in.opaque = impl_.get();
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

  for (auto& b : impl_->bufs) b.clear();
  impl_->parts.clear();
  impl_->bad = false;
  x264_nal_t* nals;
  int n;
  x264_picture_t pic;
  if (x264_encoder_encode(impl_->enc, &nals, &n, &in, &pic) < 0) return false;
  if (impl_->bad || impl_->parts.empty()) return false;
  for (auto& pt : impl_->parts) impl_->bufs[pt.chunk].insert(impl_->bufs[pt.chunk].end(), pt.p, pt.p + pt.n);
  for (int i = 0; i < 5; ++i) out[i] = {impl_->bufs[i].data(), impl_->bufs[i].size()};
  return true;
}

}  // namespace video
