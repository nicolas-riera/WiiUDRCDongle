#include "space/app_audio.h"

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <map>

#pragma comment(lib, "mmdevapi.lib")

using Microsoft::WRL::ComPtr;

namespace space {
namespace {

// Completion of ActivateAudioInterfaceAsync (any thread: agile).
struct Activation : IActivateAudioInterfaceCompletionHandler, IAgileObject {
  LONG refs = 1;
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ComPtr<IAudioClient> client;
  HRESULT hr = E_FAIL;
  ~Activation() { CloseHandle(done); }
  STDMETHODIMP QueryInterface(REFIID id, void** out) override {
    if (id == __uuidof(IUnknown) || id == __uuidof(IActivateAudioInterfaceCompletionHandler))
      *out = (IActivateAudioInterfaceCompletionHandler*)this;
    else if (id == __uuidof(IAgileObject))
      *out = (IAgileObject*)this;
    else
      return *out = nullptr, E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
  STDMETHODIMP_(ULONG) Release() override {
    LONG n = InterlockedDecrement(&refs);
    if (!n) delete this;
    return n;
  }
  STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
    ComPtr<IUnknown> unk;
    HRESULT act = E_FAIL;
    op->GetActivateResult(&act, &unk);
    hr = act;
    if (SUCCEEDED(act)) unk.As(&client);
    SetEvent(done);
    return S_OK;
  }
};

}  // namespace

struct AppAudio::Capture {
  DWORD pid = 0;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioCaptureClient> cap;
  HANDLE event = nullptr;
  win::PcmFifo fifo;
  // Its sound comes before its session's volume (Sonic Racing CrossWorlds:
  // full level however low its session is turned): not brought up.
  bool preVolume = false;
  // Its sound at -100 dB seen (real sound, above a program's own noise
  // floor brought up: Sonic's, -132 dB, was static): brought up from then
  // on; until then (or until known to come before its volume) only its
  // packets of real sound are.
  bool postVolume = false;
  // Seconds of sound far above -100 dB / of real sound at -100 dB, leaking
  // away at 0.2 a second (a session's first moments before it is turned
  // down stay well under 1).
  float loudScore = 0, quietScore = 0;
  ULONGLONG scoreAt = 0;
  ~Capture() {
    if (client) client->Stop();
    if (event) CloseHandle(event);
  }
};

AppAudio::AppAudio(Logger log) : log_(log), volume_(log) {
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  thread_ = std::thread(&AppAudio::Run, this);
}

void AppAudio::Stop() {
  stop_ = true;
  if (wake_) SetEvent(wake_);
  if (thread_.joinable()) thread_.join();
  if (wake_) CloseHandle(wake_);
  wake_ = nullptr;
  volume_.Stop();
}

void AppAudio::SetPrograms(const std::set<DWORD>& pids) {
  volume_.SetPrograms(pids);  // (every one of them: sessions are per process)
  // Captured from the roots only (a capture includes the process tree: a
  // child captured too would be heard twice).
  std::map<DWORD, DWORD> parent;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap != INVALID_HANDLE_VALUE) {
    PROCESSENTRY32W pe{sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
      if (pids.count(pe.th32ProcessID)) parent[pe.th32ProcessID] = pe.th32ParentProcessID;
    CloseHandle(snap);
  }
  std::set<DWORD> roots;
  for (DWORD p : pids)
    if (!pids.count(parent[p])) roots.insert(p);
  {
    std::lock_guard l(mutex_);
    if (roots == wanted_) return;
    wanted_ = roots;
  }
  SetEvent(wake_);
}

bool AppAudio::MixInto(int16_t* mix, size_t frames) {
  std::vector<std::shared_ptr<Capture>> caps;
  {
    std::lock_guard l(mutex_);
    caps = captures_;
  }
  bool any = false;
  for (auto& c : caps)
    if (c->fifo.MixInto(mix, frames)) any = true;
  return any;
}

void AppAudio::Run() {
  SetThreadDescription(GetCurrentThread(), L"space-audio");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  std::vector<int16_t> out;
  while (!stop_) {
    std::set<DWORD> wanted;
    std::vector<std::shared_ptr<Capture>> caps;
    {
      std::lock_guard l(mutex_);
      wanted = wanted_;
      // Programs no longer for the pad: their capture goes.
      std::erase_if(captures_, [&](auto& c) { return !wanted.count(c->pid); });
      caps = captures_;
    }
    // New programs: captured (format: float, so the -100 dB the PC plays them
    // at is brought back exactly).
    for (DWORD pid : wanted) {
      if (std::any_of(caps.begin(), caps.end(), [&](auto& c) { return c->pid == pid; })) continue;
      AUDIOCLIENT_ACTIVATION_PARAMS ap{};
      ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
      ap.ProcessLoopbackParams.TargetProcessId = pid;
      ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
      PROPVARIANT pv{};
      pv.vt = VT_BLOB;
      pv.blob.cbSize = sizeof ap;
      pv.blob.pBlobData = (BYTE*)&ap;
      auto* act = new Activation;
      ComPtr<IActivateAudioInterfaceAsyncOperation> op;
      auto c = std::make_shared<Capture>();
      c->pid = pid;
      HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, act, &op);
      if (SUCCEEDED(hr) && WaitForSingleObject(act->done, 3000) == WAIT_OBJECT_0 && act->client) {
        c->client = act->client;
        WAVEFORMATEX wf{WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0};
        c->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hr = c->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                   200000, 0, &wf, nullptr);
        if (SUCCEEDED(hr)) hr = c->client->SetEventHandle(c->event);
        if (SUCCEEDED(hr)) hr = c->client->GetService(IID_PPV_ARGS(&c->cap));
        if (SUCCEEDED(hr)) hr = c->client->Start();
      } else if (SUCCEEDED(hr)) {
        hr = act->hr;
      }
      act->Release();
      if (FAILED(hr) || !c->cap) {
        Log(std::format("son des applis : programme {} non capturé (0x{:08x})", pid, (uint32_t)hr));
        c->client.Reset();
        // (not again at once: next time its list changes)
      } else {
        Log(std::format("son des applis : programme {} capturé pour le GamePad", pid));
      }
      std::lock_guard l(mutex_);
      captures_.push_back(c);
      caps.push_back(c);
    }
    // Their packets: brought back up, into each one's buffer.
    std::vector<HANDLE> events{wake_};
    for (auto& c : caps)
      if (c->event && c->cap) events.push_back(c->event);
    WaitForMultipleObjects((DWORD)std::min<size_t>(events.size(), MAXIMUM_WAIT_OBJECTS), events.data(), FALSE, 50);
    const float gain = 1.f / AppVolume::Low();
    // (until every session of theirs is down, their sound is not brought
    // up: a session at its normal volume would be 100 dB too loud)
    const bool confirmed = volume_.Confirmed();
    for (auto& c : caps) {
      if (!c->cap) continue;
      UINT32 n = 0;
      while (SUCCEEDED(c->cap->GetNextPacketSize(&n)) && n) {
        BYTE* data = nullptr;
        UINT32 got = 0;
        DWORD flags = 0;
        if (FAILED(c->cap->GetBuffer(&data, &got, &flags, nullptr, nullptr))) break;
        out.resize((size_t)got * 2);
        const float* f = (const float*)data;
        float peak = 0;
        if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT))
          for (size_t i = 0; i < out.size(); ++i) peak = std::max(peak, std::fabs(f[i]));
        // Its sound at a normal level for 2 s on end while its sessions are
        // turned down: it comes before their volume (the PC does not play
        // it; the pad gets it as it is). Sound at -100 dB in between: not.
        constexpr float kReal = 5e-7f;  // (-126 dB: real sound turned down by 100 dB)
        if (!c->preVolume) {
          const ULONGLONG now = GetTickCount64();
          if (c->scoreAt) {
            const float leak = (now - c->scoreAt) * 0.0002f;
            c->loudScore = std::max(0.f, c->loudScore - leak);
            c->quietScore = std::max(0.f, c->quietScore - leak);
          }
          c->scoreAt = now;
          if (peak > 1e-2f) c->loudScore += got / 48000.f;
          else if (peak > kReal && confirmed) c->quietScore += got / 48000.f;
          if (!c->postVolume && c->quietScore > 0.5f && c->loudScore == 0) c->postVolume = true;
          if (c->loudScore > 1.f) {
            c->preVolume = true;
            Log(std::format("son des applis : programme {} capté avant son volume (son à plein niveau malgré sa "
                            "session baissée) : pas de gain", c->pid));
          }
        }
        const float g = c->preVolume ? 1.f : gain;
        // Last guard: a packet far above full scale once brought up was not
        // turned down (a program that set its own volume back): silence.
        const bool loud = peak * g > 4.f;
        // (while it may be: nothing, not its quieter packets brought up into noise)
        const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) || (!confirmed && !c->preVolume) || loud ||
                            (c->loudScore > 0 && !c->preVolume) ||
                            (!c->preVolume && !c->postVolume && peak <= kReal);
        if (loud) volume_.SessionCreated();  // (turned down again at once)
        for (size_t i = 0; i < out.size(); ++i)
          out[i] = silent ? 0 : (int16_t)std::clamp((int)std::lround(f[i] * g * 32767.f), -32768, 32767);
        c->cap->ReleaseBuffer(got);
        c->fifo.Push(out.data(), got);
      }
    }
  }
  {
    std::lock_guard l(mutex_);
    captures_.clear();
  }
  CoUninitialize();
}

}  // namespace space
