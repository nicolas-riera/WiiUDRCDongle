#include "win/audio_loopback.h"

#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <vector>

namespace win {

using Microsoft::WRL::ComPtr;

namespace {
// The pad plays each packet at its timestamp (the time it is sent), so every
// millisecond kept here is audio lag behind the picture. WASAPI loopback
// delivers 10 ms packets: keep 20 ms in reserve. The PC's sound card and our
// packet clock drift apart: the reserve is held by reading 0.5 % faster or
// slower (inaudible), never by dropping or inserting blocks (clicks).
constexpr size_t kTarget = 48 * 20 * 2;  // 20 ms of stereo samples
constexpr size_t kMax = 48 * 120 * 2;    // above 120 ms (stall): drop back to the target
constexpr size_t kCap = 48 * 250 * 2;
}  // namespace

// The PC device this app muted (while the pad plays the PC's sound): noted
// in the registry until its sound is given back, so a run that ended without
// giving it back (crash, killed) gives it back at the next start.
namespace {
constexpr wchar_t kKey[] = L"Software\\WiiUDRCDongle";
constexpr wchar_t kValue[] = L"PcMutedDevice";
void NoteMuted(const std::wstring& id) {
  if (id.empty())
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kKey, kValue);
  else
    RegSetKeyValueW(HKEY_CURRENT_USER, kKey, kValue, REG_SZ, id.c_str(), (DWORD)((id.size() + 1) * sizeof(wchar_t)));
}
}  // namespace

void AudioLoopback::RestoreLeftMuted(Logger log) {
  wchar_t id[512] = {};
  DWORD n = sizeof id;
  if (RegGetValueW(HKEY_CURRENT_USER, kKey, kValue, RRF_RT_REG_SZ, nullptr, id, &n) != ERROR_SUCCESS || !id[0]) return;
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioEndpointVolume> vol;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
        SUCCEEDED(en->GetDevice(id, &dev)) &&
        SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)vol.GetAddressOf()))) {
      vol->SetMute(FALSE, nullptr);
      if (log) log("son du PC : rendu (coupé par une session précédente qui ne l'avait pas rendu)");
    }
  }
  CoUninitialize();
  NoteMuted(L"");
}

void AudioLoopback::Start() {
  if (thread_.joinable()) return;
  stop_ = false;
  thread_ = std::thread(&AudioLoopback::Run, this);
}

void AudioLoopback::Stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
  std::lock_guard l(mutex_);
  buf_.clear();
  primed_ = false;
}

void AudioLoopback::MutePc(bool mute) { wantMute_ = mute; }

bool AudioLoopback::MixInto(int16_t* mix, size_t frames) {
  std::lock_guard l(mutex_);
  if (!primed_) {
    if (buf_.size() < kTarget) return false;
    primed_ = true;
    readPos_ = 0;
  }
  if (buf_.size() > kMax) buf_.erase(buf_.begin(), buf_.begin() + (buf_.size() - kTarget) / 2 * 2);
  size_t have = buf_.size() / 2;  // stereo frames
  double level = (double)buf_.size() - (double)kTarget;
  double step = 1.0 + std::clamp(level / (double)kTarget * 0.01, -0.005, 0.005);
  if (have < (size_t)(frames * step) + 2) {  // ran dry (nothing playing on the PC)
    primed_ = false;
    return false;
  }
  double pos = readPos_;
  for (size_t i = 0; i < frames; ++i, pos += step) {
    size_t k = (size_t)pos;
    float t = (float)(pos - (double)k);
    for (int c = 0; c < 2; ++c) {
      float a = buf_[2 * k + c], b = buf_[2 * (k + 1) + c];
      int v = (int)std::lround(a + (b - a) * t);
      mix[2 * i + c] = (int16_t)std::clamp((int)mix[2 * i + c] + v, -32768, 32767);
    }
  }
  size_t used = (size_t)pos;
  readPos_ = pos - (double)used;
  buf_.erase(buf_.begin(), buf_.begin() + used * 2);
  return true;
}

namespace {
// (PKEY_Device_FriendlyName, defined here rather than through initguid)
constexpr PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
// An active playback device by (part of) its name.
HRESULT FindRender(IMMDeviceEnumerator* en, const std::wstring& name, IMMDevice** out) {
  ComPtr<IMMDeviceCollection> devs;
  HRESULT hr = en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs);
  UINT n = 0;
  if (SUCCEEDED(hr)) devs->GetCount(&n);
  for (UINT i = 0; SUCCEEDED(hr) && i < n; ++i) {
    ComPtr<IMMDevice> d;
    ComPtr<IPropertyStore> ps;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(devs->Item(i, &d)) && SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) &&
        SUCCEEDED(ps->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR && wcsstr(v.pwszVal, name.c_str())) {
      PropVariantClear(&v);
      *out = d.Detach();
      return S_OK;
    }
    PropVariantClear(&v);
  }
  return FAILED(hr) ? hr : E_NOTFOUND;
}
}  // namespace

void AudioLoopback::Run() {
  SetThreadDescription(GetCurrentThread(), L"pc-audio");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  while (!stop_) {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> cap;
    ComPtr<IAudioEndpointVolume> vol;
    WAVEFORMATEX* fmt = nullptr;
    LPWSTR devId = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (SUCCEEDED(hr) && device_.empty()) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    else if (SUCCEEDED(hr)) hr = FindRender(en.Get(), device_, &dev);
    if (SUCCEEDED(hr)) dev->GetId(&devId);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf());
    if (SUCCEEDED(hr)) dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)vol.GetAddressOf());
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&fmt);
    if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 200000, 0, fmt, nullptr);
    if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&cap));
    if (SUCCEEDED(hr)) hr = client->Start();
    if (FAILED(hr)) {
      Log(std::format("son du PC : capture impossible (0x{:08x})", (uint32_t)hr));
      if (fmt) CoTaskMemFree(fmt);
      if (devId) CoTaskMemFree(devId);
      for (int i = 0; i < 20 && !stop_; ++i) Sleep(100);
      continue;
    }
    bool isFloat = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
      isFloat = ((WAVEFORMATEXTENSIBLE*)fmt)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    int ch = fmt->nChannels, bits = fmt->wBitsPerSample;
    double step = fmt->nSamplesPerSec / 48000.0, phase = 0;
    float prevL = 0, prevR = 0;
    Log(std::format("son du PC : capture {} Hz, {} canaux, {} bits{}", fmt->nSamplesPerSec, ch, bits, isFloat ? " flottants" : ""));
    std::wstring id = devId ? devId : L"";
    ULONGLONG lastCheck = GetTickCount64();
    std::vector<int16_t> out;
    float lastGain = 1.f;
    while (!stop_) {
      // Mute / unmute the PC device as asked (restoring the user's state).
      bool want = wantMute_;
      if (vol && want != muted_) {
        if (want) {
          BOOL m = FALSE;
          vol->GetMute(&m);
          wasMuted_ = m != FALSE;
          vol->SetMute(TRUE, nullptr);
          if (!wasMuted_) NoteMuted(id);
          Log(std::format("son du PC : coupé (le GamePad le joue){}", wasMuted_ ? ", il l'était déjà" : ""));
        } else {
          vol->SetMute(wasMuted_, nullptr);
          NoteMuted(L"");
          Log(std::format("son du PC : rendu{}", wasMuted_ ? " (coupé comme avant)" : ""));
        }
        muted_ = want;
      }
      UINT32 n = 0;
      hr = cap->GetNextPacketSize(&n);
      if (FAILED(hr)) break;  // device gone: set up again
      if (!n) {
        Sleep(4);
        // The default device may have changed (headphones...).
        if (device_.empty() && GetTickCount64() - lastCheck > 2000) {
          lastCheck = GetTickCount64();
          ComPtr<IMMDevice> d;
          LPWSTR now = nullptr;
          if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d)) && SUCCEEDED(d->GetId(&now))) {
            bool changed = id != now;
            CoTaskMemFree(now);
            if (changed) break;
          }
        }
        continue;
      }
      // The captured mix follows the device volume (software volume): the pad
      // gets the full level whatever the PC volume is (and its mute, which we
      // set ourselves, does not reach the capture).
      // The slider position (scalar) is audio-tapered: 50 % is about -10 dB,
      // so the attenuation is undone from the level in dB.
      float gain = 1.f;
      if (vol) {
        float db = 0.f;
        if (SUCCEEDED(vol->GetMasterVolumeLevel(&db))) gain = std::min(std::pow(10.f, -db / 20.f), 30.f);
        if (std::abs(gain - lastGain) > 0.01f) {
          lastGain = gain;
          Log(std::format("son du PC : volume du périphérique {:.1f} dB, gain {:.2f}", db, gain));
        }
      }
      BYTE* data;
      UINT32 frames;
      DWORD flags;
      if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
      out.clear();
      auto sample = [&](UINT32 f, int c) -> float {
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) return 0;
        c = std::min(c, ch - 1);
        const BYTE* p = data + ((size_t)f * ch + c) * (bits / 8);
        if (isFloat) return *(const float*)p;
        if (bits == 16) return *(const int16_t*)p / 32768.f;
        if (bits == 32) return *(const int32_t*)p / 2147483648.f;
        if (bits == 24) return (int32_t)((p[0] << 8) | (p[1] << 16) | (p[2] << 24)) / 2147483648.f;
        return 0;
      };
      // Linear resampling to 48 kHz (usually 48 kHz already: step 1).
      for (UINT32 f = 0; f < frames; ++f) {
        float l = sample(f, 0) * gain, r = sample(f, 1) * gain;
        while (phase < 1.0) {
          float t = (float)phase;
          out.push_back((int16_t)std::clamp((prevL + (l - prevL) * t) * 32767.f, -32768.f, 32767.f));
          out.push_back((int16_t)std::clamp((prevR + (r - prevR) * t) * 32767.f, -32768.f, 32767.f));
          phase += step;
        }
        phase -= 1.0;
        prevL = l;
        prevR = r;
      }
      cap->ReleaseBuffer(frames);
      std::lock_guard l(mutex_);
      buf_.insert(buf_.end(), out.begin(), out.end());
      if (buf_.size() > kCap) buf_.erase(buf_.begin(), buf_.begin() + (buf_.size() - kTarget) / 2 * 2);
    }
    client->Stop();
    if (vol && muted_) {
      vol->SetMute(wasMuted_, nullptr);
      NoteMuted(L"");
      Log(std::format("son du PC : rendu{}", wasMuted_ ? " (coupé comme avant)" : ""));
      muted_ = false;
    }
    CoTaskMemFree(fmt);
    if (devId) CoTaskMemFree(devId);
  }
  CoUninitialize();
}

}  // namespace win
