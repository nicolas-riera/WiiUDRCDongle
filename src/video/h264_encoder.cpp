#include "video/h264_encoder.h"

#include <algorithm>
#include <cstdarg>
#include <cstdlib>

#include <windows.h>

extern "C" {
#include <x264.h>
}

namespace video {

namespace {
constexpr int kMbPerFrame = ((kWidth + 15) / 16) * ((kHeight + 15) / 16);
constexpr int kMbPerChunk = kMbPerFrame / 5;
void NoLog(void*, int, const char*, va_list) {}
}  // namespace

struct H264Encoder::Impl {
  x264_t* enc = nullptr;
  Chunks chunks{};
  int count = 0;
  bool bad = false;

  static void OnNal(x264_t*, x264_nal_t* nal, void* opaque) {
    auto* self = static_cast<Impl*>(opaque);
    if (nal->i_type == NAL_SEI) return;
    int idx = nal->i_first_mb / kMbPerChunk;
    if (idx < 0 || idx >= 5 || self->count >= 5) {
      self->bad = true;
      return;
    }
    self->chunks[idx] = {nal->p_payload, (size_t)nal->i_payload};
    ++self->count;
  }
};

H264Encoder::H264Encoder(const char* preset) : impl_(std::make_unique<Impl>()) {
  // Settings from libdrc (src/h264-encoder.cpp); the GamePad decoder only
  // accepts this exact stream shape.
  x264_param_t p;
  x264_param_default_preset(&p, preset, "zerolatency");
  p.i_width = kWidth;
  p.i_height = kHeight;
  p.analyse.inter &= ~X264_ANALYSE_PSUB16x16;
  // No periodic IDR: the GamePad asks for one when it fails to decode a
  // frame (Session::onIdrRequest). Its decoder still drifts slowly on P
  // frames without reporting it (libdrc runs a permanent intra refresh for
  // that reason), so intra refresh waves are run on demand: see IntraRefresh.
  p.i_keyint_min = p.i_keyint_max = X264_KEYINT_MAX_INFINITE;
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
  p.rc.i_rc_method = X264_RC_CQP;
  // Picture QP 24. The slice QP is fixed at 32 in the pad's own headers, but
  // x264 (DRC patch) codes the difference per macroblock (mb_qp_delta), which
  // the decoder accepts. At 32 (libdrc's value) the fine stripes of the Wii U
  // style background turn into shimmering blotches.
  int qp = 24;
  {
    // Diagnostics: DRC_QP overrides it.
    char v[8] = {};
    if (GetEnvironmentVariableA("DRC_QP", v, sizeof(v))) qp = std::clamp(atoi(v), 10, 40);
  }
  p.rc.i_qp_constant = p.rc.i_qp_min = p.rc.i_qp_max = qp;
  p.rc.f_ip_factor = 1.0;
  p.b_repeat_headers = 0;
  p.b_aud = 0;
  p.b_drh_mode = 1;  // one NAL per 6 macroblock rows, no slice header
  p.i_threads = 1;
  p.b_sliced_threads = 0;
  p.i_slice_count = 1;
  p.nalu_process = &Impl::OnNal;
  p.i_log_level = X264_LOG_NONE;
  p.pf_log = NoLog;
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

  impl_->count = 0;
  impl_->bad = false;
  impl_->chunks = {};
  x264_nal_t* nals;
  int n;
  x264_picture_t pic;
  if (x264_encoder_encode(impl_->enc, &nals, &n, &in, &pic) < 0) return false;
  if (impl_->bad || impl_->count != 5) return false;
  out = impl_->chunks;
  return true;
}

}  // namespace video
