// apltest: does Windows' process loopback capture a program whose audio
// session is muted on the PC? (Nothing is heard: the tone is muted before it
// starts.) "apltest" runs the check; "apltest --tone" is the child playing
// the muted tone.
#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <cstdio>
#include <vector>

#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

int Tone() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ComPtr<IMMDeviceEnumerator> en;
  ComPtr<IMMDevice> dev;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioRenderClient> render;
  ComPtr<ISimpleAudioVolume> vol;
  WAVEFORMATEX* fmt = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
      FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) ||
      FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf())) ||
      FAILED(client->GetMixFormat(&fmt)) ||
      FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, fmt, nullptr)) ||
      FAILED(client->GetService(IID_PPV_ARGS(&render))) || FAILED(client->GetService(IID_PPV_ARGS(&vol))))
    return 2;
  // before anything plays: muted, or (--tone quiet) at -80 dB
  const bool control = wcsstr(GetCommandLineW(), L"control") != nullptr;  // not muted, the tone itself at -66 dB
  if (wcsstr(GetCommandLineW(), L"quiet")) vol->SetMasterVolume(0.0001f, nullptr);
  else if (!control) vol->SetMute(TRUE, nullptr);
  if (control) {  // (Windows keeps a program's session volume / mute from run to run)
    vol->SetMute(FALSE, nullptr);
    vol->SetMasterVolume(1.f, nullptr);
  } else if (!wcsstr(GetCommandLineW(), L"quiet")) {
    vol->SetMasterVolume(1.f, nullptr);
  } else {
    vol->SetMute(FALSE, nullptr);
  }
  // (--tone control late: silence for 400 ms, the session's time to be turned
  // down by the Second espace, then -14 dB: -114 dB on the PC)
  const bool late = wcsstr(GetCommandLineW(), L"late") != nullptr;
  const float amp = late ? 0.2f : control ? 0.0005f : 0.05f;
  const ULONGLONG toneAt = GetTickCount64() + (late ? 400 : 0);
  UINT32 frames = 0;
  client->GetBufferSize(&frames);
  const int ch = fmt->nChannels;
  const bool isFloat = fmt->wBitsPerSample == 32;  // (the mix format is float on every PC here)
  if (!isFloat) return 3;
  client->Start();
  double phase = 0, step = 2 * 3.14159265358979 * 1000.0 / fmt->nSamplesPerSec;
  const ULONGLONG end = GetTickCount64() + 3000;
  while (GetTickCount64() < end) {
    UINT32 pad = 0;
    client->GetCurrentPadding(&pad);
    UINT32 n = frames - pad;
    if (n) {
      BYTE* data = nullptr;
      if (SUCCEEDED(render->GetBuffer(n, &data))) {
        float* f = (float*)data;
        for (UINT32 i = 0; i < n; ++i, phase += step)
          for (int c = 0; c < ch; ++c)
            f[i * ch + c] = GetTickCount64() < toneAt ? 0.f : amp * (float)sin(phase);  // (very low: even unmuted, barely heard)
        render->ReleaseBuffer(n, 0);
      }
    }
    Sleep(10);
  }
  client->Stop();
  return 0;
}

struct Handler : IActivateAudioInterfaceCompletionHandler, IAgileObject {
  LONG refs = 1;
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ComPtr<IAudioClient> client;
  HRESULT hr = E_FAIL;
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
  STDMETHODIMP_(ULONG) Release() override { return InterlockedDecrement(&refs); }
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

int wmain(int argc, wchar_t** argv) {
  if (argc > 1 && !wcscmp(argv[1], L"--tone")) return Tone();
  const bool quiet = argc > 1 && !wcscmp(argv[1], L"quiet"), control = argc > 1 && !wcscmp(argv[1], L"control");
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring cmd = L"\"" + std::wstring(self) + L"\" --tone" + (quiet ? L" quiet" : control ? L" control" : L"");
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(self, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 1;
  AUDIOCLIENT_ACTIVATION_PARAMS ap{};
  ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
  const bool exclude = argc > 2 && !wcscmp(argv[2], L"exclude");  // everything but this tool's tree
  ap.ProcessLoopbackParams.TargetProcessId = exclude ? GetCurrentProcessId() : pi.dwProcessId;
  ap.ProcessLoopbackParams.ProcessLoopbackMode =
      exclude ? PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE : PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
  PROPVARIANT pv{};
  pv.vt = VT_BLOB;
  pv.blob.cbSize = sizeof ap;
  pv.blob.pBlobData = (BYTE*)&ap;
  Handler h;
  HRESULT hr = S_OK;
  const bool endpoint = wcsstr(GetCommandLineW(), L"endpoint") != nullptr;  // the default device's whole mix (check)
  if (endpoint) {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)h.client.GetAddressOf());
  } else {
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, &h, &op);
    if (FAILED(hr)) return printf("activate failed 0x%08lx\n", hr), 1;
    WaitForSingleObject(h.done, 5000);
  }
  if (!h.client) return printf("activation result 0x%08lx\n", h.hr), 1;
  const bool pcm = wcsstr(GetCommandLineW(), L"pcm") != nullptr;
  WAVEFORMATEX wf = pcm ? WAVEFORMATEX{WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0}
                        : WAVEFORMATEX{WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0};
  hr = h.client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                (endpoint ? AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY : 0),
                            200000, 0, &wf, nullptr);
  if (FAILED(hr)) return printf("initialize 0x%08lx\n", hr), 1;
  HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  h.client->SetEventHandle(ev);
  ComPtr<IAudioCaptureClient> cap;
  h.client->GetService(IID_PPV_ARGS(&cap));
  h.client->Start();
  double peak = 0;
  size_t total = 0, packets = 0, silent = 0;
  const ULONGLONG end = GetTickCount64() + 3500;
  while (GetTickCount64() < end) {
    WaitForSingleObject(ev, 100);
    UINT32 n = 0;
    while (SUCCEEDED(cap->GetNextPacketSize(&n)) && n) {
      BYTE* data = nullptr;
      DWORD flags = 0;
      UINT32 got = 0;
      if (FAILED(cap->GetBuffer(&data, &got, &flags, nullptr, nullptr))) break;
      ++packets;
      if (flags & AUDCLNT_BUFFERFLAGS_SILENT) ++silent;
      if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT))
        for (UINT32 i = 0; i < got * 2; ++i)
          peak = std::max(peak, pcm ? abs(((int16_t*)data)[i]) / 32768.0 : (double)fabsf(((float*)data)[i]));
      total += got;
      cap->ReleaseBuffer(got);
    }
  }
  h.client->Stop();
  printf("%zu packets, %zu silent", packets, silent);
  puts("");
  WaitForSingleObject(pi.hProcess, 3000);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  printf("tone child exit %lu, captured %zu frames, peak %.7f (tone 0.05; x10000 = %.4f)\n", code, total, peak,
         peak * 10000);
  return 0;
}
