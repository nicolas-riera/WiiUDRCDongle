// WiiUDRCCamera.dll: Media Foundation custom media source for
// MFCreateVirtualCamera. Hosted by the Windows Camera Frame Server. Frames
// come from a shared memory section filled by the app (see vcam_shared.h).
#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <wrl/client.h>

#include "vcam/vcam_registry.h"
#include "vcam/vcam_shared.h"

using Microsoft::WRL::ComPtr;

namespace {

HMODULE g_module = nullptr;
std::atomic<long> g_objects{0};
std::atomic<long> g_locks{0};


// Debug trace: only active when C:\Users\Public\WiiUDRCCamera.log already exists.
void Trace(const char* fmt, ...) {
  HANDLE f = CreateFileW(L"C:\\Users\\Public\\WiiUDRCCamera.log", FILE_APPEND_DATA,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  char buf[512];
  int n = snprintf(buf, sizeof(buf) - 2, "[%lu] ", GetCurrentProcessId());
  va_list ap;
  va_start(ap, fmt);
  n += vsnprintf(buf + n, sizeof(buf) - 2 - n, fmt, ap);
  va_end(ap);
  buf[n++] = 10;
  DWORD w;
  WriteFile(f, buf, n, &w, nullptr);
  CloseHandle(f);
}

std::string GuidStr(REFIID g) {
  char b[48];
  snprintf(b, sizeof(b), "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g.Data1, g.Data2, g.Data3,
           g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
  return b;
}

constexpr GUID kPinCapture = {0xFB6C4281, 0x0353, 0x11d1, {0x90, 0x5F, 0x00, 0x00, 0xC0, 0xCC, 0x16, 0xBA}};
constexpr GUID kClsid = {0x7C1E5A3B, 0x4D92, 0x4F68, {0x9B, 0x0A, 0x2E, 0x6D, 0x8F, 0x13, 0xC5, 0xA7}};
constexpr LONGLONG kFrameDuration = 10000000LL / vcam::kOutFps;
constexpr UINT32 kOutFrameBytes = vcam::kOutWidth * vcam::kOutHeight * 3 / 2;

// ---------------------------------------------------------------- shared map
class Shm {
 public:
  Shm() {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(vcam::kMappingSddl, SDDL_REVISION_1,
                                                               &sa.lpSecurityDescriptor, nullptr))
      sa.lpSecurityDescriptor = nullptr;
    m_map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
                               DWORD(vcam::kMappingSize), vcam::kMappingName);
    if (!m_map) {
      Trace("CreateFileMapping Global failed %lu", GetLastError());
      m_map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
                                 DWORD(vcam::kMappingSize), vcam::kMappingNameLocal);
    }
    if (sa.lpSecurityDescriptor) LocalFree(sa.lpSecurityDescriptor);
    if (!m_map) return;
    m_view = static_cast<vcam::SharedFrame*>(
        MapViewOfFile(m_map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, vcam::kMappingSize));
    if (m_view && m_view->magic != vcam::kMagic) {
      m_view->version = vcam::kVersion;
      InterlockedExchange(reinterpret_cast<volatile LONG*>(&m_view->magic), LONG(vcam::kMagic));
    }
  }
  ~Shm() {
    if (m_view) UnmapViewOfFile(m_view);
    if (m_map) CloseHandle(m_map);
  }
  // An app pulls frames (it asks for one per frame, 30 a second).
  void Requested() {
    if (m_view) InterlockedExchange64(&m_view->lastRequestTick, (LONG64)GetTickCount64());
  }
  // The frame counter (odd while a frame is written), -1 without the section.
  LONG LiveSeq() const {
    if (!m_view || m_view->magic != vcam::kMagic) return 0;
    return InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&m_view->liveSeq), 0, 0);
  }
  LONG Seq() const {
    if (!m_view || m_view->magic != vcam::kMagic) return -1;
    return InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&m_view->seq), 0, 0);
  }
  void AddConsumer(int delta) {
    if (!m_view) return;
    volatile LONG* c = reinterpret_cast<volatile LONG*>(&m_view->consumers);
    if (InterlockedAdd(c, delta) < 0) InterlockedExchange(c, 0);
  }
  // Copies the latest fresh frame into `tmp` (kMaxFrameBytes); true if one exists.
  bool Read(std::vector<uint8_t>& tmp, int& w, int& h, LONG* readSeq = nullptr) {
    if (!m_view || m_view->magic != vcam::kMagic) return false;
    volatile LONG* seq = reinterpret_cast<volatile LONG*>(&m_view->seq);
    for (int attempt = 0; attempt < 4; ++attempt) {
      LONG s1 = InterlockedCompareExchange(seq, 0, 0);
      if (s1 & 1) continue;
      w = m_view->width;
      h = m_view->height;
      LONGLONG qpc = InterlockedCompareExchange64(&m_view->lastQpc, 0, 0);
      if (w < 2 || h < 2 || w > vcam::kMaxWidth || h > vcam::kMaxHeight || (w & 1) || (h & 1))
        return false;
      memcpy(tmp.data(), m_view->data, size_t(w) * h * 3 / 2);
      if (InterlockedCompareExchange(seq, 0, 0) != s1) continue;
      if (readSeq) *readSeq = s1;
      LARGE_INTEGER now, freq;
      QueryPerformanceCounter(&now);
      QueryPerformanceFrequency(&freq);
      if (qpc == 0 || (now.QuadPart - qpc) * 1000 / freq.QuadPart > vcam::kStaleMs) return false;
      return true;
    }
    return false;
  }

 private:
  HANDLE m_map = nullptr;
  vcam::SharedFrame* m_view = nullptr;
};

// Nearest-neighbour NV12 resize to the output size.
void ScaleNv12(const uint8_t* src, int sw, int sh, uint8_t* dst) {
  const int dw = vcam::kOutWidth, dh = vcam::kOutHeight;
  if (sw == dw && sh == dh) {
    memcpy(dst, src, kOutFrameBytes);
    return;
  }
  for (int y = 0; y < dh; ++y) {
    const uint8_t* row = src + size_t(y * sh / dh) * sw;
    uint8_t* o = dst + size_t(y) * dw;
    for (int x = 0; x < dw; ++x) o[x] = row[x * sw / dw];
  }
  const uint8_t* suv = src + size_t(sw) * sh;
  uint8_t* duv = dst + size_t(dw) * dh;
  for (int y = 0; y < dh / 2; ++y) {
    const uint8_t* row = suv + size_t(y * (sh / 2) / (dh / 2)) * sw;
    uint8_t* o = duv + size_t(y) * dw;
    for (int x = 0; x < dw / 2; ++x) {
      const uint8_t* p = row + size_t(x * (sw / 2) / (dw / 2)) * 2;
      o[x * 2] = p[0];
      o[x * 2 + 1] = p[1];
    }
  }
}

// Without a picture: black (a grey "no signal" pattern looked like a fault).
void FillPlaceholder(uint8_t* dst, unsigned) {
  const int w = vcam::kOutWidth, h = vcam::kOutHeight;
  memset(dst, 16, size_t(w) * h);
  memset(dst + size_t(w) * h, 128, size_t(w) * h / 2);
}

// ------------------------------------------------------------------ helpers
#define VCAM_REFCOUNT()                                      \
  STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; } \
  STDMETHODIMP_(ULONG) Release() override {                  \
    ULONG r = --m_ref;                                       \
    if (r == 0) delete this;                                 \
    return r;                                                \
  }                                                          \
  std::atomic<ULONG> m_ref{1};

#define VCAM_EVENT_GENERATOR()                                                   \
  STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** ev) override {              \
    ComPtr<IMFMediaEventQueue> q;                                                \
    {                                                                            \
      std::lock_guard<std::mutex> l(m_lock);                                     \
      q = m_queue;                                                               \
    }                                                                            \
    return q ? q->GetEvent(flags, ev) : MF_E_SHUTDOWN;                           \
  }                                                                              \
  STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* st) override {      \
    std::lock_guard<std::mutex> l(m_lock);                                       \
    return m_queue ? m_queue->BeginGetEvent(cb, st) : MF_E_SHUTDOWN;             \
  }                                                                              \
  STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** ev) override {     \
    std::lock_guard<std::mutex> l(m_lock);                                       \
    return m_queue ? m_queue->EndGetEvent(r, ev) : MF_E_SHUTDOWN;                \
  }                                                                              \
  STDMETHODIMP QueueEvent(MediaEventType t, REFGUID ext, HRESULT hr,             \
                          const PROPVARIANT* v) override {                       \
    std::lock_guard<std::mutex> l(m_lock);                                       \
    return m_queue ? m_queue->QueueEventParamVar(t, ext, hr, v) : MF_E_SHUTDOWN; \
  }

class Source;

// ------------------------------------------------------------------- stream
class Stream final : public IMFMediaStream2 {
 public:
  Stream(Source* src, IMFStreamDescriptor* sd, Shm* shm) : m_src(src), m_sd(sd), m_shm(shm) {
    MFCreateEventQueue(&m_queue);
    MFCreateAttributes(&m_attrs, 4);
    m_attrs->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, kPinCapture);
    m_attrs->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
    m_attrs->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
    m_attrs->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
    m_tmp.resize(vcam::kMaxFrameBytes);
    ++g_objects;
  }
  ~Stream() {
    StopWorker();
    --g_objects;
  }

  IMFAttributes* Attributes() { return m_attrs.Get(); }
  void DetachSource() {
    std::lock_guard<std::mutex> l(m_lock);
    m_src = nullptr;
  }

  HRESULT Start() {
    {
      std::lock_guard<std::mutex> l(m_lock);
      if (!m_queue) return MF_E_SHUTDOWN;
      if (!m_counted) {
        m_counted = true;
        m_shm->AddConsumer(+1);
      }
      m_state = MF_STREAM_STATE_RUNNING;
      m_queue->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr);
    }
    StartWorker();
    return S_OK;
  }
  HRESULT Stop() {
    StopWorker();
    std::lock_guard<std::mutex> l(m_lock);
    if (m_counted) {
      m_counted = false;
      m_shm->AddConsumer(-1);
    }
    m_state = MF_STREAM_STATE_STOPPED;
    m_tokens.clear();
    if (m_queue) m_queue->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
    return S_OK;
  }
  void Shutdown() {
    Stop();
    std::lock_guard<std::mutex> l(m_lock);
    if (m_queue) {
      m_queue->Shutdown();
      m_queue.Reset();
    }
  }

  // IUnknown
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
        riid == __uuidof(IMFMediaStream) || riid == __uuidof(IMFMediaStream2)) {
      *ppv = static_cast<IMFMediaStream2*>(this);
    } else if (riid == __uuidof(IMFAttributes)) {
      *ppv = m_attrs.Get();
    } else {
      *ppv = nullptr;
      return E_NOINTERFACE;
    }
    static_cast<IUnknown*>(*ppv)->AddRef();
    return S_OK;
  }
  VCAM_REFCOUNT()

  VCAM_EVENT_GENERATOR()

  // IMFMediaStream
  STDMETHODIMP GetMediaSource(IMFMediaSource** out) override;
  STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** out) override {
    if (!out) return E_POINTER;
    *out = m_sd.Get();
    (*out)->AddRef();
    return S_OK;
  }
  STDMETHODIMP RequestSample(IUnknown* token) override {
    std::lock_guard<std::mutex> l(m_lock);
    if (!m_queue) return MF_E_SHUTDOWN;
    if (m_state != MF_STREAM_STATE_RUNNING) return MF_E_INVALIDREQUEST;
    m_tokens.push_back(token);
    m_shm->Requested();
    return S_OK;
  }
  // IMFMediaStream2
  STDMETHODIMP SetStreamState(MF_STREAM_STATE s) override {
    std::lock_guard<std::mutex> l(m_lock);
    m_state = s;
    return S_OK;
  }
  STDMETHODIMP GetStreamState(MF_STREAM_STATE* s) override {
    if (!s) return E_POINTER;
    std::lock_guard<std::mutex> l(m_lock);
    *s = m_state;
    return S_OK;
  }

 private:
  void StartWorker() {
    if (m_thread.joinable()) return;
    m_quit = false;
    m_thread = std::thread([this] { Worker(); });
  }
  void StopWorker() {
    if (!m_thread.joinable()) return;
    m_quit = true;
    m_thread.join();
  }
  void Worker() {
    // Each picture goes out as soon as the app has written it, at the pad's
    // own pace (29.97 Hz, with the radio's jitter): a separate 30 Hz clock
    // picking "the latest one" doubled some pictures and skipped others.
    // Without pictures (the app gone), the placeholder at 30 Hz.
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LONG lastSeq = -1;
    LONGLONG lastOut = 0;
    unsigned tick = 0;
    // Black until a new picture comes after the start (not the last one of
    // an earlier use, which the app keeps repeating meanwhile).
    const LONG live0 = m_shm->LiveSeq();
    bool live = false;
    while (!m_quit) {
      if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -20000;  // 2 ms
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, 20);
      } else {
        Sleep(1);
      }
      const LONGLONG now = MFGetSystemTime();
      const LONG seq = m_shm->Seq();
      const bool fresh = seq >= 0 && !(seq & 1) && seq != lastSeq;
      // (The app repeats its last picture every 100 ms while it has no new
      // one; past 3 frame times without any, it is gone: placeholder, 10 a second.)
      if (!fresh && now - lastOut < 3 * kFrameDuration) continue;
      ComPtr<IUnknown> token;
      {
        std::lock_guard<std::mutex> l(m_lock);
        if (m_tokens.empty() || !m_queue) continue;  // (the picture waits for the app's next request)
        token = std::move(m_tokens.front());
        m_tokens.pop_front();
      }
      ComPtr<IMFSample> sample;
      ComPtr<IMFMediaBuffer> buf;
      if (FAILED(MFCreateSample(&sample)) || FAILED(MFCreateMemoryBuffer(kOutFrameBytes, &buf))) continue;
      BYTE* p = nullptr;
      if (FAILED(buf->Lock(&p, nullptr, nullptr))) continue;
      int w = 0, h = 0;
      LONG got = -1;
      if (!live && m_shm->LiveSeq() != live0) live = true;
      if (live && m_shm->Read(m_tmp, w, h, &got)) {
        ScaleNv12(m_tmp.data(), w, h, p);
        lastSeq = got;
      } else {
        FillPlaceholder(p, tick);
        lastSeq = seq;
      }
      ++tick;
      lastOut = now;
      buf->Unlock();
      buf->SetCurrentLength(kOutFrameBytes);
      sample->AddBuffer(buf.Get());
      sample->SetSampleTime(now);
      sample->SetSampleDuration(kFrameDuration);
      sample->SetUINT32(MFSampleExtension_CleanPoint, 1);
      if (token) sample->SetUnknown(MFSampleExtension_Token, token.Get());
      std::lock_guard<std::mutex> l(m_lock);
      if (m_queue) m_queue->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
    }
    if (timer) CloseHandle(timer);
    MFShutdown();
  }

  std::mutex m_lock;
  Source* m_src;
  ComPtr<IMFStreamDescriptor> m_sd;
  ComPtr<IMFMediaEventQueue> m_queue;
  ComPtr<IMFAttributes> m_attrs;
  Shm* m_shm;
  std::deque<ComPtr<IUnknown>> m_tokens;
  MF_STREAM_STATE m_state = MF_STREAM_STATE_STOPPED;
  bool m_counted = false;
  std::thread m_thread;
  std::atomic<bool> m_quit{false};
  std::vector<uint8_t> m_tmp;
};

// ------------------------------------------------------------------- source
class Source final : public IMFMediaSourceEx,
                     public IMFGetService,
                     public IKsControl,
                     public IMFSampleAllocatorControl {
 public:
  Source() {
    ++g_objects;
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    m_shm = std::make_unique<Shm>();
    MFCreateEventQueue(&m_queue);
    MFCreateAttributes(&m_attrs, 4);
    m_attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, vcam::kCameraName);
    m_attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    ComPtr<IMFMediaType> mt;
    MFCreateMediaType(&mt);
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, vcam::kOutWidth, vcam::kOutHeight);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, vcam::kOutFps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, 1);
    mt->SetUINT32(MF_MT_DEFAULT_STRIDE, vcam::kOutWidth);
    mt->SetUINT32(MF_MT_SAMPLE_SIZE, kOutFrameBytes);
    mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
    mt->SetUINT32(MF_MT_AVG_BITRATE, vcam::kOutWidth * vcam::kOutHeight * 12 * vcam::kOutFps);

    IMFMediaType* types[] = {mt.Get()};
    MFCreateStreamDescriptor(0, 1, types, &m_sd);
    ComPtr<IMFMediaTypeHandler> h;
    m_sd->GetMediaTypeHandler(&h);
    h->SetCurrentMediaType(mt.Get());
    m_sd->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, kPinCapture);
    m_sd->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
    m_sd->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
    m_sd->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);

    m_stream.Attach(new Stream(this, m_sd.Get(), m_shm.get()));
  }
  ~Source() {
    DoShutdown();
    m_stream.Reset();
    m_shm.reset();
    MFShutdown();
    --g_objects;
  }

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
        riid == __uuidof(IMFMediaSource) || riid == __uuidof(IMFMediaSourceEx))
      *ppv = static_cast<IMFMediaSourceEx*>(this);
    else if (riid == __uuidof(IMFGetService))
      *ppv = static_cast<IMFGetService*>(this);
    else if (riid == __uuidof(IKsControl))
      *ppv = static_cast<IKsControl*>(this);
    else if (riid == __uuidof(IMFSampleAllocatorControl))
      *ppv = static_cast<IMFSampleAllocatorControl*>(this);
    else if (riid == __uuidof(IMFAttributes))
      *ppv = m_attrs.Get();
    else {
      Trace("Source QI unsupported %s", GuidStr(riid).c_str());
      *ppv = nullptr;
      return E_NOINTERFACE;
    }
    static_cast<IUnknown*>(*ppv)->AddRef();
    return S_OK;
  }
  VCAM_REFCOUNT()

  VCAM_EVENT_GENERATOR()

  // IMFMediaSource
  STDMETHODIMP GetCharacteristics(DWORD* c) override {
    Trace("GetCharacteristics");
    if (!c) return E_POINTER;
    *c = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
  }
  STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** out) override {
    Trace("CreatePresentationDescriptor");
    if (!out) return E_POINTER;
    std::lock_guard<std::mutex> l(m_lock);
    if (!m_queue) return MF_E_SHUTDOWN;
    IMFStreamDescriptor* sds[] = {m_sd.Get()};
    ComPtr<IMFPresentationDescriptor> pd;
    HRESULT hr = MFCreatePresentationDescriptor(1, sds, &pd);
    if (FAILED(hr)) return hr;
    pd->SelectStream(0);
    *out = pd.Detach();
    return S_OK;
  }
  STDMETHODIMP Start(IMFPresentationDescriptor* pd, const GUID* timeFormat,
                     const PROPVARIANT* startPos) override {
    Trace("Source::Start");
    if (!pd) return E_POINTER;
    if (timeFormat && *timeFormat != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;
    std::lock_guard<std::mutex> l(m_lock);
    if (!m_queue) return MF_E_SHUTDOWN;
    BOOL sel = TRUE;
    ComPtr<IMFStreamDescriptor> sd;
    pd->GetStreamDescriptorByIndex(0, &sel, &sd);
    if (!sel) return S_OK;
    bool first = !m_announced;
    m_announced = true;
    m_queue->QueueEventParamUnk(first ? MENewStream : MEUpdatedStream, GUID_NULL, S_OK,
                                static_cast<IMFMediaStream*>(m_stream.Get()));
    m_stream->Start();
    PROPVARIANT v;
    PropVariantInit(&v);
    if (startPos) v = *startPos;
    return m_queue->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &v);
  }
  STDMETHODIMP Stop() override {
    Trace("Source::Stop");
    std::lock_guard<std::mutex> l(m_lock);
    if (!m_queue) return MF_E_SHUTDOWN;
    m_stream->Stop();
    return m_queue->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
  }
  STDMETHODIMP Pause() override { return MF_E_INVALID_STATE_TRANSITION; }
  STDMETHODIMP Shutdown() override {
    Trace("Source::Shutdown");
    DoShutdown();
    return S_OK;
  }

  // IMFMediaSourceEx
  STDMETHODIMP GetSourceAttributes(IMFAttributes** out) override {
    Trace("GetSourceAttributes");
    if (!out) return E_POINTER;
    *out = m_attrs.Get();
    (*out)->AddRef();
    return S_OK;
  }
  STDMETHODIMP GetStreamAttributes(DWORD id, IMFAttributes** out) override {
    Trace("GetStreamAttributes %lu", id);
    if (!out) return E_POINTER;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    *out = m_stream->Attributes();
    (*out)->AddRef();
    return S_OK;
  }
  STDMETHODIMP SetD3DManager(IUnknown*) override { Trace("SetD3DManager"); return S_OK; }

  // IMFGetService
  STDMETHODIMP GetService(REFGUID g, REFIID, LPVOID*) override { Trace("GetService %s", GuidStr(g).c_str()); return MF_E_UNSUPPORTED_SERVICE; }

  // IKsControl: no camera-control properties
  STDMETHODIMP KsProperty(PKSPROPERTY p, ULONG, LPVOID, ULONG, ULONG* ret) override {
    Trace("KsProperty set %s id %lu flags %lu", GuidStr(p->Set).c_str(), p->Id, p->Flags);
    if (ret) *ret = 0;
    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
  }
  STDMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* ret) override {
    if (ret) *ret = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  }
  STDMETHODIMP KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* ret) override {
    if (ret) *ret = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  }

  // IMFSampleAllocatorControl: samples are allocated by the source itself.
  STDMETHODIMP SetDefaultAllocator(DWORD, IUnknown*) override { return S_OK; }
  STDMETHODIMP GetAllocatorUsage(DWORD id, DWORD* inputId, MFSampleAllocatorUsage* usage) override {
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (inputId) *inputId = id;
    if (usage) *usage = MFSampleAllocatorUsage_DoesNotAllocate;
    return S_OK;
  }

  IMFMediaSource* AsMediaSource() { return static_cast<IMFMediaSourceEx*>(this); }

 private:
  void DoShutdown() {
    std::lock_guard<std::mutex> l(m_lock);
    if (!m_queue) return;
    if (m_stream) {
      m_stream->Shutdown();
      m_stream->DetachSource();
    }
    m_queue->Shutdown();
    m_queue.Reset();
  }

  std::mutex m_lock;
  std::unique_ptr<Shm> m_shm;
  ComPtr<IMFMediaEventQueue> m_queue;
  ComPtr<IMFAttributes> m_attrs;
  ComPtr<IMFStreamDescriptor> m_sd;
  ComPtr<Stream> m_stream;
  bool m_announced = false;
};

HRESULT Stream::GetMediaSource(IMFMediaSource** out) {
  if (!out) return E_POINTER;
  std::lock_guard<std::mutex> l(m_lock);
  if (!m_src) return MF_E_SHUTDOWN;
  *out = m_src->AsMediaSource();
  (*out)->AddRef();
  return S_OK;
}

// ----------------------------------------------------------------- activate
// MFCreateVirtualCamera instantiates the registered CLSID as an IMFActivate,
// whose ActivateObject creates the media source.
#define VCAM_FWD(call, ...) \
  { return m_store->call(__VA_ARGS__); }

class Activate final : public IMFActivate {
 public:
  Activate() {
    MFCreateAttributes(&m_store, 2);
    ++g_objects;
  }
  ~Activate() { --g_objects; }
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAttributes) || riid == __uuidof(IMFActivate)) {
      *ppv = static_cast<IMFActivate*>(this);
      AddRef();
      return S_OK;
    }
    Trace("Activate QI unsupported %s", GuidStr(riid).c_str());
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  VCAM_REFCOUNT()

  STDMETHODIMP ActivateObject(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    Trace("ActivateObject %s", GuidStr(riid).c_str());
    ComPtr<Source> s;
    s.Attach(new (std::nothrow) Source());
    if (!s) return E_OUTOFMEMORY;
    if (riid == __uuidof(IMFCollection)) {
      // The frame server asks for a collection of media sources.
      ComPtr<IMFCollection> col;
      HRESULT hr = MFCreateCollection(&col);
      if (FAILED(hr)) return hr;
      hr = col->AddElement(static_cast<IMFMediaSourceEx*>(s.Get()));
      if (FAILED(hr)) return hr;
      *ppv = col.Detach();
      return S_OK;
    }
    return s->QueryInterface(riid, ppv);
  }
  STDMETHODIMP ShutdownObject() override { return S_OK; }
  STDMETHODIMP DetachObject() override { return E_NOTIMPL; }

  // IMFAttributes -> inner store
  STDMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override VCAM_FWD(GetItem, k, v)
  STDMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override VCAM_FWD(GetItemType, k, t)
  STDMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override VCAM_FWD(CompareItem, k, v, r)
  STDMETHODIMP Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE t, BOOL* r) override VCAM_FWD(Compare, o, t, r)
  STDMETHODIMP GetUINT32(REFGUID k, UINT32* v) override VCAM_FWD(GetUINT32, k, v)
  STDMETHODIMP GetUINT64(REFGUID k, UINT64* v) override VCAM_FWD(GetUINT64, k, v)
  STDMETHODIMP GetDouble(REFGUID k, double* v) override VCAM_FWD(GetDouble, k, v)
  STDMETHODIMP GetGUID(REFGUID k, GUID* v) override VCAM_FWD(GetGUID, k, v)
  STDMETHODIMP GetStringLength(REFGUID k, UINT32* v) override VCAM_FWD(GetStringLength, k, v)
  STDMETHODIMP GetString(REFGUID k, LPWSTR b, UINT32 n, UINT32* l) override VCAM_FWD(GetString, k, b, n, l)
  STDMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* b, UINT32* l) override VCAM_FWD(GetAllocatedString, k, b, l)
  STDMETHODIMP GetBlobSize(REFGUID k, UINT32* v) override VCAM_FWD(GetBlobSize, k, v)
  STDMETHODIMP GetBlob(REFGUID k, UINT8* b, UINT32 n, UINT32* l) override VCAM_FWD(GetBlob, k, b, n, l)
  STDMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* l) override VCAM_FWD(GetAllocatedBlob, k, b, l)
  STDMETHODIMP GetUnknown(REFGUID k, REFIID r, LPVOID* v) override VCAM_FWD(GetUnknown, k, r, v)
  STDMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override VCAM_FWD(SetItem, k, v)
  STDMETHODIMP DeleteItem(REFGUID k) override VCAM_FWD(DeleteItem, k)
  STDMETHODIMP DeleteAllItems() override VCAM_FWD(DeleteAllItems)
  STDMETHODIMP SetUINT32(REFGUID k, UINT32 v) override VCAM_FWD(SetUINT32, k, v)
  STDMETHODIMP SetUINT64(REFGUID k, UINT64 v) override VCAM_FWD(SetUINT64, k, v)
  STDMETHODIMP SetDouble(REFGUID k, double v) override VCAM_FWD(SetDouble, k, v)
  STDMETHODIMP SetGUID(REFGUID k, REFGUID v) override VCAM_FWD(SetGUID, k, v)
  STDMETHODIMP SetString(REFGUID k, LPCWSTR v) override VCAM_FWD(SetString, k, v)
  STDMETHODIMP SetBlob(REFGUID k, const UINT8* b, UINT32 n) override VCAM_FWD(SetBlob, k, b, n)
  STDMETHODIMP SetUnknown(REFGUID k, IUnknown* v) override VCAM_FWD(SetUnknown, k, v)
  STDMETHODIMP LockStore() override VCAM_FWD(LockStore)
  STDMETHODIMP UnlockStore() override VCAM_FWD(UnlockStore)
  STDMETHODIMP GetCount(UINT32* n) override VCAM_FWD(GetCount, n)
  STDMETHODIMP GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override VCAM_FWD(GetItemByIndex, i, k, v)
  STDMETHODIMP CopyAllItems(IMFAttributes* d) override VCAM_FWD(CopyAllItems, d)

 private:
  ComPtr<IMFAttributes> m_store;
};

// ------------------------------------------------------------------ factory
class Factory final : public IClassFactory {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
      *ppv = static_cast<IClassFactory*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (outer) return CLASS_E_NOAGGREGATION;
    if (riid == __uuidof(IMFActivate) || riid == __uuidof(IMFAttributes) || riid == __uuidof(IUnknown)) {
      ComPtr<Activate> a;
      a.Attach(new (std::nothrow) Activate());
      if (!a) return E_OUTOFMEMORY;
      return a->QueryInterface(riid, ppv);
    }
    ComPtr<Source> s;
    s.Attach(new (std::nothrow) Source());
    if (!s) return E_OUTOFMEMORY;
    return s->QueryInterface(riid, ppv);
  }
  STDMETHODIMP LockServer(BOOL lock) override {
    if (lock)
      ++g_locks;
    else
      --g_locks;
    return S_OK;
  }
};
Factory g_factory;

std::wstring ModulePath() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(g_module, buf, DWORD(std::size(buf)));
  return std::wstring(buf, n);
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_module = inst;
    DisableThreadLibraryCalls(inst);
  }
  return TRUE;
}

extern "C" {
HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* ppv) {
  { wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH); char a[MAX_PATH]; WideCharToMultiByte(CP_UTF8, 0, exe, -1, a, MAX_PATH, nullptr, nullptr); Trace("host %s", a); }
  Trace("DllGetClassObject %s", GuidStr(clsid).c_str());
  if (clsid != kClsid) return CLASS_E_CLASSNOTAVAILABLE;
  return g_factory.QueryInterface(riid, ppv);
}
HRESULT __stdcall DllCanUnloadNow() { return (g_objects == 0 && g_locks == 0) ? S_OK : S_FALSE; }
HRESULT __stdcall DllRegisterServer() {
  return vcam::RegisterClsid(HKEY_LOCAL_MACHINE, ModulePath()) ? S_OK : HRESULT(0x80040201L);
}
HRESULT __stdcall DllUnregisterServer() {
  vcam::UnregisterClsid(HKEY_LOCAL_MACHINE);
  return S_OK;
}
// regsvr32 /n /i:user WiiUDRCCamera.dll -> per-user registration.
HRESULT __stdcall DllInstall(BOOL install, PCWSTR cmd) {
  bool user = cmd && _wcsicmp(cmd, L"user") == 0;
  HKEY root = user ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
  if (!install) {
    vcam::UnregisterClsid(root);
    return S_OK;
  }
  return vcam::RegisterClsid(root, ModulePath()) ? S_OK : HRESULT(0x80040201L);
}
}
