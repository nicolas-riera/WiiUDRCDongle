#include "win/virtual_mic.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace win {

namespace {

// (Defined here rather than through functiondiscoverykeys_devpkey.h + initguid.)
constexpr PROPERTYKEY kDeviceDesc = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 2};
constexpr PROPERTYKEY kInterfaceName = {{0x026e516e, 0xb814, 0x414b, {0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22}}, 2};

// The interface behind the Sound control panel's "Disable" / "Enable"
// (undocumented, stable since Windows 7; only its last method is used here,
// the others are declared to keep the vtable layout).
struct DECLSPEC_UUID("f8679f50-850a-41cf-9c72-430f290290c8") IPolicyConfig : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
  virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, INT, const PROPERTYKEY&, PROPVARIANT*) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, INT, const PROPERTYKEY&, PROPVARIANT*) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
const CLSID kPolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

std::string Narrow(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

std::wstring Prop(IMMDevice* d, const PROPERTYKEY& k) {
  ComPtr<IPropertyStore> ps;
  if (FAILED(d->OpenPropertyStore(STGM_READ, &ps))) return {};
  PROPVARIANT v;
  PropVariantInit(&v);
  std::wstring r;
  if (SUCCEEDED(ps->GetValue(k, &v)) && v.vt == VT_LPWSTR) r = v.pwszVal;
  PropVariantClear(&v);
  return r;
}

struct Endpoint {
  std::wstring id;
  DWORD state = 0;
  ComPtr<IMMDevice> dev;
};

// The cable's endpoint named `desc` ("CABLE Input" / "CABLE Output"), in any state.
Endpoint FindCable(IMMDeviceEnumerator* en, EDataFlow flow, const wchar_t* desc) {
  Endpoint e;
  ComPtr<IMMDeviceCollection> c;
  if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE | DEVICE_STATE_DISABLED | DEVICE_STATE_UNPLUGGED, &c)))
    return e;
  UINT n = 0;
  c->GetCount(&n);
  for (UINT i = 0; i < n; ++i) {
    ComPtr<IMMDevice> d;
    if (FAILED(c->Item(i, &d))) continue;
    if (Prop(d.Get(), kDeviceDesc) != desc) continue;
    if (Prop(d.Get(), kInterfaceName).find(L"VB-Audio") == std::wstring::npos) continue;
    LPWSTR id = nullptr;
    if (FAILED(d->GetId(&id))) continue;
    e.id = id;
    CoTaskMemFree(id);
    d->GetState(&e.state);
    e.dev = d;
    break;
  }
  return e;
}

// Whether some app records from `dev` right now.
bool Recording(IMMDevice* dev) {
  ComPtr<IAudioSessionManager2> mgr;
  if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)mgr.GetAddressOf()))) return false;
  ComPtr<IAudioSessionEnumerator> en;
  if (FAILED(mgr->GetSessionEnumerator(&en))) return false;
  int n = 0;
  en->GetCount(&n);
  for (int i = 0; i < n; ++i) {
    ComPtr<IAudioSessionControl> s;
    AudioSessionState st;
    if (SUCCEEDED(en->GetSession(i, &s)) && SUCCEEDED(s->GetState(&st)) && st == AudioSessionStateActive) return true;
  }
  return false;
}

}  // namespace

VirtualMic::VirtualMic(std::filesystem::path stateFile, Logger log) : stateFile_(std::move(stateFile)), log_(std::move(log)) {
  thread_ = std::thread([this] { Run(); });
}

VirtualMic::~VirtualMic() {
  {
    std::lock_guard l(mutex_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void VirtualMic::SetPadPresent(bool present) {
  {
    std::lock_guard l(mutex_);
    wantPresent_ = present;
    if (!present) buf_.clear();
  }
  cv_.notify_all();
}

void VirtualMic::Push(const int16_t* pcm, size_t samples, int rate) {
  std::lock_guard l(mutex_);
  if (!wantPresent_) return;
  rate_ = rate;
  buf_.insert(buf_.end(), pcm, pcm + samples);
  pushed_ += samples;
  for (size_t i = 0; i < samples; ++i) peak_ = std::max(peak_, std::abs((int)pcm[i]));
  // More than 100 ms queued (the reader stopped, or the pad's clock runs
  // ahead): keep the last 40 ms.
  const size_t maxQ = (size_t)rate / 10, keep = (size_t)rate * 4 / 100;
  if (buf_.size() > maxQ) buf_.erase(buf_.begin(), buf_.end() - keep);
}

void VirtualMic::Run() {
  SetThreadDescription(GetCurrentThread(), L"virtual-mic");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IPolicyConfig> policy;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&policy));
    if (!en) {
      Log("virtual mic: no audio device enumerator");
      CoUninitialize();
      return;
    }

    // Endpoints we enabled, to disable again (kept on disk).
    std::vector<std::wstring> toRestore;
    {
      std::wifstream f(stateFile_);
      for (std::wstring line; std::getline(f, line);)
        if (!line.empty()) toRestore.push_back(line);
    }
    auto saveRestore = [&] {
      std::error_code ec;
      if (toRestore.empty()) {
        std::filesystem::remove(stateFile_, ec);
        return;
      }
      std::wofstream f(stateFile_, std::ios::trunc);
      for (auto& id : toRestore) f << id << L"\n";
    };

    bool enabled = false;               // the cable is on for the pad
    uint64_t absentSince = GetTickCount64();  // (a restart with the pad still on reconnects within seconds)
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    UINT32 bufFrames = 0;
    bool primed = false;
    uint64_t lastPoll = 0, lastFind = 0, lastStat = 0;
    Endpoint in, out;
    bool loggedMissing = false;

    auto closeRender = [&] {
      if (client) client->Stop();
      render.Reset();
      client.Reset();
      primed = false;
    };
    auto setVisible = [&](const Endpoint& e, bool on) {
      if (!policy || e.id.empty()) return false;
      HRESULT hr = policy->SetEndpointVisibility(e.id.c_str(), on ? 1 : 0);
      if (FAILED(hr)) Log(std::format("virtual mic: {} {} failed (0x{:08x})", on ? "enabling" : "disabling", Narrow(e.id), (uint32_t)hr));
      return SUCCEEDED(hr);
    };
    auto restore = [&] {
      closeRender();
      if (toRestore.empty()) return;
      for (auto& id : toRestore) {
        Endpoint e;
        e.id = id;
        setVisible(e, false);
      }
      Log(std::format("virtual mic: cable put back as it was ({} endpoint(s) disabled again)", toRestore.size()));
      toRestore.clear();
      saveRestore();
    };

    for (;;) {
      bool present;
      {
        std::unique_lock l(mutex_);
        cv_.wait_for(l, std::chrono::milliseconds(primed ? 8 : 20));
        if (stop_) break;
        present = wantPresent_;
      }
      const uint64_t now = GetTickCount64();
      if (present) absentSince = 0;
      else if (!absentSince) absentSince = now;

      // (Re)locate the endpoints now and then: their ids are stable, their state is not.
      if (now - lastFind > 3000 || (present && !enabled)) {
        lastFind = now;
        in = FindCable(en.Get(), eRender, L"CABLE Input");
        out = FindCable(en.Get(), eCapture, L"CABLE Output");
        found_ = !in.id.empty() && !out.id.empty();
        if (!found_ && !loggedMissing) Log("virtual mic: VB-Audio Virtual Cable not found (CABLE Input / CABLE Output)");
        loggedMissing = !found_;
      }

      // On, but an endpoint got disabled meanwhile (by hand, or another
      // program): on again (the states are read every 3 s).
      if (present && enabled && found_ && (in.state != DEVICE_STATE_ACTIVE || out.state != DEVICE_STATE_ACTIVE) &&
          now - lastFind < 100) {
        Log("virtual mic: the cable was disabled meanwhile, on again");
        enabled = false;
      }
      if (present && !enabled && found_) {
        // Pad here: both endpoints on, remembering which ones were off.
        for (Endpoint* e : {&in, &out}) {
          if (e->state == DEVICE_STATE_ACTIVE) continue;
          if (setVisible(*e, true) && std::find(toRestore.begin(), toRestore.end(), e->id) == toRestore.end())
            toRestore.push_back(e->id);
        }
        saveRestore();
        enabled = true;
        lastFind = 0;  // (states changed)
        Log(std::format("virtual mic: cable on for the GamePad ({} endpoint(s) to disable again when it leaves)", toRestore.size()));
        continue;
      }
      // Gone for 15 s (short reconnections keep the cable for the apps using it).
      if (!present && absentSince && now - absentSince > 15000 && (enabled || !toRestore.empty())) {
        enabled = false;
        restore();
        if (inUse_.exchange(false) && onUsage) onUsage(false);
        continue;
      }

      // Feeding "CABLE Input".
      if (enabled && present && in.dev && in.state == DEVICE_STATE_ACTIVE && !client) {
        WAVEFORMATEX wf = {};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = 1;
        {
          std::lock_guard l(mutex_);
          wf.nSamplesPerSec = rate_;
        }
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = 2;
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * 2;
        HRESULT hr = in.dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf());
        // (Windows converts 16 kHz mono to the cable's format.)
        if (SUCCEEDED(hr))
          hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 300000, 0,
                                  &wf, nullptr);
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&bufFrames);
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
        if (SUCCEEDED(hr)) hr = client->Start();
        if (FAILED(hr)) {
          Log(std::format("virtual mic: cannot play into CABLE Input (0x{:08x})", (uint32_t)hr));
          closeRender();
          lastFind = now;  // (retry after the next look-up)
          in.dev.Reset();
        } else {
          Log(std::format("virtual mic: GamePad microphone -> CABLE Input ({} Hz mono)", wf.nSamplesPerSec));
        }
      }
      if (client && (!present || !enabled)) closeRender();
      if (client) {
        UINT32 padding = 0;
        HRESULT hr = client->GetCurrentPadding(&padding);
        if (SUCCEEDED(hr)) {
          // Keep ~20 ms in the device buffer; silence when the pad's packets
          // are late (after 32 ms queued again, back to its sound). (40 + 48
          // ms before: the user heard the latency.)
          std::vector<int16_t> chunk;
          {
            std::lock_guard l(mutex_);
            const UINT32 target = (UINT32)rate_ * 20 / 1000;
            UINT32 want = padding < target ? target - padding : 0;
            want = std::min(want, bufFrames - padding);
            if (!primed && buf_.size() >= (size_t)rate_ * 32 / 1000) primed = true;
            if (primed && buf_.empty()) primed = false;
            // Nobody recording: silence into the cable (Second écran plays
            // what the PC sends to "CABLE Input" on the pad: the pad's own
            // mic would come back in its speaker otherwise).
            if (!inUse_) buf_.clear(), primed = false;
            const size_t take = primed ? std::min<size_t>(want, buf_.size()) : 0;
            chunk.assign(buf_.begin(), buf_.begin() + take);
            buf_.erase(buf_.begin(), buf_.begin() + take);
            written_ += take;
            chunk.resize(want, 0);  // (silence for what is missing)
          }
          if (!chunk.empty()) {
            BYTE* p = nullptr;
            hr = render->GetBuffer((UINT32)chunk.size(), &p);
            if (SUCCEEDED(hr)) {
              memcpy(p, chunk.data(), chunk.size() * 2);
              hr = render->ReleaseBuffer((UINT32)chunk.size(), 0);
            }
          }
        }
        if (FAILED(hr)) {
          Log(std::format("virtual mic: CABLE Input lost (0x{:08x})", (uint32_t)hr));
          closeRender();
          lastFind = 0;
        }
      }

      if (now - lastStat > 10000) {
        lastStat = now;
        std::lock_guard l(mutex_);
        if (pushed_ || written_)
          Log(std::format("virtual mic: {} samples from the pad (peak {}), {} played into the cable", pushed_, peak_, written_));
        pushed_ = written_ = 0;
        peak_ = 0;
      }
      // Somebody recording? (For the pad's indicator.)
      if (now - lastPoll > 500) {
        lastPoll = now;
        const bool rec = enabled && out.dev && out.state == DEVICE_STATE_ACTIVE && Recording(out.dev.Get());
        if (inUse_.exchange(rec) != rec) {
          Log(rec ? "virtual mic: an app records the GamePad microphone" : "virtual mic: no app records the GamePad microphone");
          if (onUsage) onUsage(rec);
        }
      }
    }
    restore();
  }
  CoUninitialize();
}

}  // namespace win
