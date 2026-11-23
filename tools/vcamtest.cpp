// vcamtest: exercises the virtual camera.
//   vcamtest [--seconds N]   register (per-user), start, push a moving test
//                            pattern for N seconds, print InUse transitions
//   vcamtest --read          open "Wii U GamePad" like an app (source reader)
//                            and check the frames carry the test pattern
//   vcamtest --local         load WiiUDRCCamera.dll through COM in this
//                            process (no frame server) and read from the media
//                            source it creates: checks the source + transport
#include <windows.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "vcam/vcam_shared.h"
#include "win/virtual_camera.h"

using Microsoft::WRL::ComPtr;

namespace {
constexpr int kW = 640, kH = 480;
constexpr int kBlock = 8, kBits = 16;

// Frame counter in the top-left corner: guard (white), 16 bit blocks (white/black),
// end marker (black). A moving bar shows motion.
void MakePattern(std::vector<uint8_t>& f, unsigned counter) {
  f.assign(size_t(kW) * kH * 3 / 2, 128);
  for (int y = 0; y < kH; ++y)
    for (int x = 0; x < kW; ++x) f[size_t(y) * kW + x] = uint8_t(60 + (x * 100 / kW));
  int bx = int(counter * 8 % unsigned(kW - 40));
  for (int y = 100; y < 380; ++y) memset(&f[size_t(y) * kW + bx], 220, 40);
  auto block = [&](int i, uint8_t v) {
    for (int y = 0; y < kBlock; ++y) memset(&f[size_t(y) * kW + i * kBlock], v, kBlock);
  };
  block(0, 235);
  for (int b = 0; b < kBits; ++b) block(1 + b, (counter >> b) & 1 ? 235 : 16);
  block(1 + kBits, 16);
}

// Decodes the counter from a Y plane; -1 if no pattern.
int DecodeCounter(const std::vector<uint8_t>& y, int stride) {
  auto at = [&](int i) { return int(y[size_t(kBlock / 2) * stride + i * kBlock + kBlock / 2]); };
  if (at(0) < 150 || at(1 + kBits) > 100) return -1;
  int c = 0;
  for (int b = 0; b < kBits; ++b)
    if (at(1 + b) > 125) c |= 1 << b;
  return c;
}

int ReadFrom(IMFMediaSource* srcPtr) {
  ComPtr<IMFMediaSource> src(srcPtr);
  ComPtr<IMFAttributes> ra;
  MFCreateAttributes(&ra, 1);
  ra->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, 1);
  ComPtr<IMFSourceReader> rd;
  HRESULT hr = MFCreateSourceReaderFromMediaSource(src.Get(), ra.Get(), &rd);
  if (FAILED(hr)) {
    printf("FAIL: source reader 0x%08lX\n", hr);
    return 3;
  }
  const DWORD kVideo = DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
  ComPtr<IMFMediaType> nt;
  rd->GetNativeMediaType(kVideo, 0, &nt);
  UINT32 w = 0, h = 0;
  GUID sub{};
  if (nt) {
    MFGetAttributeSize(nt.Get(), MF_MT_FRAME_SIZE, &w, &h);
    nt->GetGUID(MF_MT_SUBTYPE, &sub);
  }
  printf("native type: %ux%u subtype %s\n", w, h, sub == MFVideoFormat_NV12 ? "NV12" : "other");
  ComPtr<IMFMediaType> want;
  MFCreateMediaType(&want);
  want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
  hr = rd->SetCurrentMediaType(kVideo, nullptr, want.Get());
  if (FAILED(hr)) printf("SetCurrentMediaType NV12: 0x%08lX\n", hr);

  int good = 0, placeholder = 0, prevCounter = -1;
  bool monotonic = true;
  for (int i = 0; i < 40 && good < 10; ++i) {
    DWORD flags = 0;
    ComPtr<IMFSample> s;
    hr = rd->ReadSample(kVideo, 0, nullptr, &flags, nullptr, &s);
    if (FAILED(hr)) {
      printf("FAIL: ReadSample 0x%08lX\n", hr);
      return 4;
    }
    if (!s) continue;
    ComPtr<IMFMediaBuffer> b;
    s->ConvertToContiguousBuffer(&b);
    BYTE* p = nullptr;
    DWORD len = 0;
    b->Lock(&p, nullptr, &len);
    std::vector<uint8_t> y(p, p + len);
    b->Unlock();
    int c = DecodeCounter(y, kW);
    printf("frame %d: %lu bytes, counter %d\n", i, len, c);
    if (c < 0) {
      ++placeholder;
    } else {
      ++good;
      if (prevCounter >= 0 && c < prevCounter) monotonic = false;
      prevCounter = c;
    }
  }
  printf("%s: %d pattern frames, %d placeholder frames, counter %s\n", good > 0 ? "PASS" : "FAIL",
         good, placeholder, monotonic ? "increasing" : "NOT increasing");
  src->Shutdown();
  return good > 0 ? 0 : 5;
}

int Read() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION);
  ComPtr<IMFAttributes> a;
  MFCreateAttributes(&a, 1);
  a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  IMFActivate** devs = nullptr;
  UINT32 n = 0;
  MFEnumDeviceSources(a.Get(), &devs, &n);
  printf("video capture devices: %u\n", n);
  IMFActivate* found = nullptr;
  for (UINT32 i = 0; i < n; ++i) {
    wchar_t* name = nullptr;
    UINT32 len = 0;
    devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
    printf("  %ls\n", name ? name : L"?");
    if (name && wcsncmp(name, vcam::kCameraName, wcslen(vcam::kCameraName)) == 0) found = devs[i];  // (Windows appends " (Windows virtual camera)", localized)
    CoTaskMemFree(name);
  }
  if (!found) {
    printf("FAIL: \"Wii U GamePad\" not listed\n");
    return 2;
  }
  ComPtr<IMFMediaSource> src;
  HRESULT hr = found->ActivateObject(IID_PPV_ARGS(&src));
  if (FAILED(hr)) {
    printf("FAIL: ActivateObject 0x%08lX\n", hr);
    return 3;
  }
  int rc = ReadFrom(src.Get());
  for (UINT32 i = 0; i < n; ++i) devs[i]->Release();
  CoTaskMemFree(devs);
  return rc;
}

int Local() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION);
  win::VirtualCamera cam;
  cam.SetLogger([](const std::string& s) { printf("[log] %s\n", s.c_str()); });
  if (!cam.Register(false)) return 1;
  CLSID clsid;
  CLSIDFromString(vcam::kClsidString, &clsid);
  ComPtr<IMFActivate> act;
  HRESULT hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&act));
  if (FAILED(hr)) {
    printf("FAIL: CoCreateInstance 0x%08lX\n", hr);
    return 3;
  }
  ComPtr<IMFMediaSource> src;
  hr = act->ActivateObject(IID_PPV_ARGS(&src));
  if (FAILED(hr)) {
    printf("FAIL: ActivateObject 0x%08lX\n", hr);
    return 3;
  }
  std::atomic<bool> stop{false};
  std::atomic<int> inUse{-1};
  std::thread pusher([&] {
    std::vector<uint8_t> f;
    unsigned c = 100;
    while (!stop) {
      MakePattern(f, c++);
      cam.PushFrame(f.data(), kW, kH);
      inUse = cam.InUse() ? 1 : 0;
      Sleep(33);
    }
  });
  int rc = ReadFrom(src.Get());
  printf("InUse while reading: %d\n", inUse.load());
  stop = true;
  pusher.join();
  return rc;
}
}  // namespace

int main(int argc, char** argv) {
  int seconds = 15;
  bool read = false, local = false;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--read")) read = true;
    else if (!strcmp(argv[i], "--local")) local = true;
    else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
  }
  if (local) return Local();
  if (read) return Read();

  win::VirtualCamera cam;
  cam.SetLogger([](const std::string& s) { printf("[log] %s\n", s.c_str()); fflush(stdout); });
  printf("registered before: %d\n", cam.IsRegistered());
  if (!cam.Register(false)) {
    printf("FAIL: per-user registration\n");
    return 1;
  }
  if (!cam.Start()) {
    printf("FAIL: Start() without administrator registration (HKLM): the Frame Server cannot see a per-user COM registration\n");
    return 1;
  }
  printf("camera started; pushing pattern for %d s\n", seconds);
  std::vector<uint8_t> f;
  bool inUse = false;
  ULONGLONG t0 = GetTickCount64();
  unsigned counter = 0;
  while (GetTickCount64() - t0 < ULONGLONG(seconds) * 1000) {
    MakePattern(f, counter++);
    cam.PushFrame(f.data(), kW, kH);
    bool u = cam.InUse();
    if (u != inUse) {
      inUse = u;
      printf("[%5.1fs] InUse -> %d\n", double(GetTickCount64() - t0) / 1000.0, u);
      fflush(stdout);
    }
    Sleep(33);
  }
  cam.Stop();
  printf("done\n");
  return 0;
}
