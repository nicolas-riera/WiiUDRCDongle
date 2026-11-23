#include "win/camera_decoder.h"

#include <windows.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

#include <cstring>
#include <format>

using Microsoft::WRL::ComPtr;

namespace win {

namespace {

struct Bits {
  std::vector<uint8_t> out;
  int n = 0;  // bits used in the last byte
  void Bit(int b) {
    if (n == 0) out.push_back(0);
    if (b) out.back() |= (uint8_t)(0x80 >> n);
    n = (n + 1) & 7;
  }
  void U(int count, uint32_t v) {
    for (int i = count - 1; i >= 0; --i) Bit((v >> i) & 1);
  }
  void Ue(uint32_t v) {
    ++v;
    int len = 0;
    for (uint32_t t = v; t; t >>= 1) ++len;
    U(len - 1, 0);
    U(len, v);
  }
  void Se(int v) { Ue(v > 0 ? 2 * v - 1 : -2 * v); }
  void Align1() {
    while (n) Bit(1);
  }
  void Trailing() {
    Bit(1);
    while (n) Bit(0);
  }
};

// NAL unit with start code and emulation prevention bytes.
void PutNal(std::vector<uint8_t>& o, int type, const std::vector<uint8_t>& rbsp) {
  o.insert(o.end(), {0, 0, 0, 1, (uint8_t)(0x60 | type)});
  int zeros = 0;
  for (uint8_t c : rbsp) {
    if (zeros >= 2 && c <= 3) {
      o.push_back(3);
      zeros = 0;
    }
    o.push_back(c);
    zeros = c == 0 ? zeros + 1 : 0;
  }
}

constexpr int kLog2MaxFrameNum = 16, kSliceQp = 32;

}  // namespace

std::vector<uint8_t> WrapPadCameraFrame(const std::vector<uint8_t>& frame, bool idr, uint32_t frameNum, uint32_t idrId) {
  std::vector<uint8_t> o;
  o.reserve(frame.size() + 64);
  if (idr) {
    Bits s;  // SPS: Main, level 3.1, POC type 2, one reference, 640x480
    s.U(8, 77), s.U(8, 0), s.U(8, 31);
    s.Ue(0);
    s.Ue(kLog2MaxFrameNum - 4);
    s.Ue(2);
    s.Ue(1);
    s.U(1, 0);
    s.Ue(CameraDecoder::kWidth / 16 - 1), s.Ue(CameraDecoder::kHeight / 16 - 1);
    s.U(1, 1), s.U(1, 1), s.U(1, 0), s.U(1, 0);
    s.Trailing();
    PutNal(o, 7, s.out);
    Bits p;  // PPS: CABAC, QP 26 base, deblocking control, constrained intra
    p.Ue(0), p.Ue(0);
    p.U(1, 1), p.U(1, 0);
    p.Ue(0), p.Ue(0), p.Ue(0);
    p.U(1, 0), p.U(2, 0);
    p.Se(0), p.Se(0), p.Se(0);
    p.U(1, 1), p.U(1, 1), p.U(1, 0);
    p.Trailing();
    PutNal(o, 8, p.out);
  }
  Bits h;  // slice header, then the pad's CABAC data (byte aligned)
  h.Ue(0);
  h.Ue(idr ? 7 : 5);
  h.Ue(0);
  h.U(kLog2MaxFrameNum, frameNum & ((1u << kLog2MaxFrameNum) - 1));
  if (idr) {
    h.Ue(idrId & 0xffff);
    h.U(1, 0), h.U(1, 0);  // no_output_of_prior_pics, long_term_reference
  } else {
    h.U(1, 0), h.U(1, 0);  // num_ref_idx override, ref list modification
    h.U(1, 0);             // adaptive ref pic marking
    h.Ue(0);               // cabac_init_idc
  }
  h.Se(kSliceQp - 26);
  h.Ue(0), h.Se(0), h.Se(0);  // deblocking on, offsets 0
  h.Align1();
  std::vector<uint8_t> rbsp = std::move(h.out);
  rbsp.insert(rbsp.end(), frame.begin(), frame.end());
  PutNal(o, idr ? 5 : 1, rbsp);
  return o;
}

struct CameraDecoder::Impl {
  Logger log;
  ComPtr<IMFTransform> mft;
  bool ready = false, failed = false, mfStarted = false;
  uint32_t frameNum = 0, idrId = 0;
  bool haveIdr = false;
  int failures = 0;
  int64_t pts = 0;

  void Log(const std::string& s) {
    if (log) log(s);
  }
  bool SetOutput() {
    for (DWORD i = 0;; ++i) {
      ComPtr<IMFMediaType> t;
      if (FAILED(mft->GetOutputAvailableType(0, i, &t))) return false;
      GUID sub{};
      t->GetGUID(MF_MT_SUBTYPE, &sub);
      if (sub == MFVideoFormat_NV12) return SUCCEEDED(mft->SetOutputType(0, t.Get(), 0));
    }
  }
  bool Init() {
    if (ready || failed) return ready;
    failed = true;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
    mfStarted = true;
    HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft));
    if (FAILED(hr)) {
      Log(std::format("camera: no H.264 decoder (0x{:08x})", (uint32_t)hr));
      return false;
    }
    ComPtr<IMFAttributes> a;
    if (SUCCEEDED(mft->GetAttributes(&a))) a->SetUINT32(MF_LOW_LATENCY, TRUE);
    ComPtr<IMFMediaType> in;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, kWidth, kHeight);
    MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, 30000, 1001);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mft->SetInputType(0, in.Get(), 0);
    if (FAILED(hr) || !SetOutput()) {
      Log(std::format("camera: H.264 decoder setup failed (0x{:08x})", (uint32_t)hr));
      return false;
    }
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    failed = false;
    ready = true;
    return true;
  }
  ~Impl() {
    mft.Reset();
    if (mfStarted) MFShutdown();
  }
};

CameraDecoder::CameraDecoder(Logger log) : m_(std::make_unique<Impl>()) { m_->log = std::move(log); }
CameraDecoder::~CameraDecoder() = default;

CameraDecoder::Result CameraDecoder::Decode(const std::vector<uint8_t>& frame, bool idr, std::vector<uint8_t>& nv12,
                                            int& width, int& height) {
  if (!m_->Init()) return kFailed;
  if (idr) {
    m_->haveIdr = true;
    m_->frameNum = 0;
    ++m_->idrId;
  }
  if (!m_->haveIdr) return kNoPicture;  // (P frames before the first IDR: nothing to refer to)
  std::vector<uint8_t> au = WrapPadCameraFrame(frame, idr, m_->frameNum++, m_->idrId);

  ComPtr<IMFMediaBuffer> buf;
  if (FAILED(MFCreateMemoryBuffer((DWORD)au.size(), &buf))) return kFailed;
  BYTE* p = nullptr;
  buf->Lock(&p, nullptr, nullptr);
  memcpy(p, au.data(), au.size());
  buf->Unlock();
  buf->SetCurrentLength((DWORD)au.size());
  ComPtr<IMFSample> in;
  MFCreateSample(&in);
  in->AddBuffer(buf.Get());
  in->SetSampleTime(m_->pts);
  in->SetSampleDuration(333667);
  m_->pts += 333667;
  if (idr) in->SetUINT32(MFSampleExtension_CleanPoint, TRUE);

  bool got = false;
  HRESULT hr = m_->mft->ProcessInput(0, in.Get(), 0);
  if (hr == MF_E_NOTACCEPTING) {
    // Output pending: take it, then give the frame again (dropping it would
    // leave the next ones without their reference).
    got = Drain(nv12, width, height);
    hr = m_->mft->ProcessInput(0, in.Get(), 0);
  }
  if (FAILED(hr)) {
    if (m_->failures++ < 5) m_->Log(std::format("camera: decoder refused a frame (0x{:08x})", (uint32_t)hr));
    return got ? kPicture : kFailed;
  }
  got |= Drain(nv12, width, height);
  return got ? kPicture : kNoPicture;
}

bool CameraDecoder::Drain(std::vector<uint8_t>& nv12, int& width, int& height) {
  bool got = false;
  for (int guard = 0; guard < 4; ++guard) {
    MFT_OUTPUT_STREAM_INFO si{};
    m_->mft->GetOutputStreamInfo(0, &si);
    MFT_OUTPUT_DATA_BUFFER ob{};
    ComPtr<IMFSample> out;
    if (!(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
      ComPtr<IMFMediaBuffer> ob2;
      MFCreateMemoryBuffer(std::max<DWORD>(si.cbSize, kWidth * kHeight * 3 / 2), &ob2);
      MFCreateSample(&out);
      out->AddBuffer(ob2.Get());
      ob.pSample = out.Get();
    }
    DWORD status = 0;
    HRESULT hr = m_->mft->ProcessOutput(0, 1, &ob, &status);
    if (ob.pEvents) ob.pEvents->Release();
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      m_->SetOutput();
      continue;
    }
    if (FAILED(hr)) break;  // MF_E_TRANSFORM_NEED_MORE_INPUT
    IMFSample* s = ob.pSample;
    ComPtr<IMFMediaBuffer> mb;
    if (s && SUCCEEDED(s->ConvertToContiguousBuffer(&mb))) {
      BYTE* d = nullptr;
      DWORD len = 0;
      if (SUCCEEDED(mb->Lock(&d, nullptr, &len))) {
        // The decoder may pad rows / the height to 16 (480 is already aligned).
        const size_t want = (size_t)kWidth * kHeight * 3 / 2;
        if (len >= want) {
          nv12.assign(d, d + want);
          width = kWidth;
          height = kHeight;
          got = true;
        }
        mb->Unlock();
      }
    }
    if (s && s != out.Get()) s->Release();
  }
  return got;
}

}  // namespace win
