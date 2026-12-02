#include "space/app_volume.h"

#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <cmath>
#include <cstring>
#include <format>
#include <tuple>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace space {
namespace {

constexpr wchar_t kKey[] = L"Software\\WiiUDRCDongle\\PadAudio";

void Note(const std::wstring& id, float volume) {
  DWORD bits;
  memcpy(&bits, &volume, 4);
  RegSetKeyValueW(HKEY_CURRENT_USER, kKey, id.c_str(), REG_DWORD, &bits, sizeof bits);
}
void Forget(const std::wstring& id) { RegDeleteKeyValueW(HKEY_CURRENT_USER, kKey, id.c_str()); }

std::map<std::wstring, float> Noted() {
  std::map<std::wstring, float> m;
  HKEY k;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return m;
  for (DWORD i = 0;; ++i) {
    wchar_t name[2048];
    DWORD n = 2048, type = 0, bits = 0, size = sizeof bits;
    if (RegEnumValueW(k, i, name, &n, nullptr, &type, (BYTE*)&bits, &size) != ERROR_SUCCESS) break;
    if (type != REG_DWORD) continue;
    float v;
    memcpy(&v, &bits, 4);
    m[name] = v;
  }
  RegCloseKey(k);
  return m;
}

// New sessions, as they are created (before they play): the captures stay
// silent until they are turned down.
struct Notifier : IAudioSessionNotification {
  AppVolume* owner;
  LONG refs = 1;
  explicit Notifier(AppVolume* o) : owner(o) {}
  STDMETHODIMP QueryInterface(REFIID id, void** out) override {
    if (id == __uuidof(IUnknown) || id == __uuidof(IAudioSessionNotification)) {
      *out = (IAudioSessionNotification*)this;
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
  STDMETHODIMP_(ULONG) Release() override {
    LONG n = InterlockedDecrement(&refs);
    if (!n) delete this;
    return n;
  }
  STDMETHODIMP OnSessionCreated(IAudioSessionControl*) override {
    owner->SessionCreated();
    return S_OK;
  }
};

ULONGLONG CreatedAt(DWORD pid) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return 0;
  FILETIME c{}, e{}, k{}, u{};
  ULONGLONG t = GetProcessTimes(h, &c, &e, &k, &u) ? ((ULONGLONG)c.dwHighDateTime << 32 | c.dwLowDateTime) : 0;
  CloseHandle(h);
  return t;
}

// `roots` and every process below them (a child started after its parent: a
// parent id taken again by a later process is not its parent).
std::set<DWORD> WithDescendants(const std::set<DWORD>& roots) {
  std::set<DWORD> all = roots;
  if (roots.empty()) return all;
  std::vector<std::pair<DWORD, DWORD>> procs;  // (pid, parent)
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return all;
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    procs.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
  CloseHandle(snap);
  std::map<DWORD, ULONGLONG> created;
  auto createdAt = [&](DWORD pid) {
    auto it = created.find(pid);
    return it != created.end() ? it->second : created[pid] = CreatedAt(pid);
  };
  for (bool grew = true; grew;) {
    grew = false;
    for (auto [pid, parent] : procs) {
      if (all.count(pid) || !all.count(parent)) continue;
      const ULONGLONG c = createdAt(pid), p = createdAt(parent);
      if (!c || !p || c < p) continue;
      all.insert(pid);
      grew = true;
    }
  }
  return all;
}

std::string Narrow(const std::wstring& w) {
  std::string s;
  for (wchar_t c : w) s += c < 128 ? (char)c : '?';
  return s;
}

}  // namespace

AppVolume::AppVolume(Logger log) : log_(std::move(log)) {
  lowered_ = Noted();  // (left by a run that ended without putting them back)
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  thread_ = std::thread(&AppVolume::Run, this);
}

void AppVolume::Stop() {
  stop_ = true;
  SetEvent(wake_);
  if (thread_.joinable()) thread_.join();
  if (wake_) CloseHandle(wake_);
  wake_ = nullptr;
}

void AppVolume::SetPrograms(const std::set<DWORD>& pids) {
  {
    std::lock_guard l(mutex_);
    if (pids == pids_) return;
    pids_ = pids;
  }
  SetEvent(wake_);
}

void AppVolume::SessionCreated() {
  confirmed_ = false;
  dirty_ = true;
  SetEvent(wake_);
}

void AppVolume::Run() {
  SetThreadDescription(GetCurrentThread(), L"space-volume");
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  // Told of every new session on every playback device (devices that come
  // later: seen at the next start).
  std::vector<std::pair<ComPtr<IAudioSessionManager2>, Notifier*>> watched;
  {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDeviceCollection> devs;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
        SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) {
      UINT nd = 0;
      devs->GetCount(&nd);
      for (UINT d = 0; d < nd; ++d) {
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioSessionManager2> mgr;
        ComPtr<IAudioSessionEnumerator> first;  // (notifications start once sessions were enumerated)
        if (FAILED(devs->Item(d, &dev)) ||
            FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)mgr.GetAddressOf())))
          continue;
        mgr->GetSessionEnumerator(&first);
        auto* n = new Notifier(this);
        if (SUCCEEDED(mgr->RegisterSessionNotification(n))) watched.push_back({mgr, n});
        else n->Release();
      }
    }
  }
  while (!stop_) {
    Pass(false);
    WaitForSingleObject(wake_, 300);
  }
  Pass(true);  // (everything put back)
  for (auto& [mgr, n] : watched) {
    mgr->UnregisterSessionNotification(n);
    n->Release();
  }
  watched.clear();
  CoUninitialize();
}

// Every session of every playback device: a pad program's turned down, one
// turned down before (now on the PC, or seen again after a run that ended)
// put back.
void AppVolume::Pass(bool finalPass) {
  std::set<DWORD> pids;
  {
    std::lock_guard l(mutex_);
    if (!finalPass) pids = pids_;
  }
  pids = WithDescendants(pids);  // (each pass: a child that just opened a session)
  const bool wasDirty = dirty_.exchange(false);
  if (pids.empty() && lowered_.empty()) {
    confirmed_ = !dirty_;
    return;
  }
  (void)wasDirty;
  bool allLow = true;
  ComPtr<IMMDeviceEnumerator> en;
  ComPtr<IMMDeviceCollection> devs;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
      FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) {
    confirmed_ = false;
    dirty_ = true;
    return;
  }
  UINT nd = 0;
  devs->GetCount(&nd);
  std::set<std::wstring> stillLow;  // identifiers of pad sessions kept down this pass
  std::vector<std::tuple<std::wstring, ComPtr<ISimpleAudioVolume>, ComPtr<IChannelAudioVolume>>> toRestore;
  for (UINT d = 0; d < nd; ++d) {
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioSessionManager2> mgr;
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(devs->Item(d, &dev)) ||
        FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)mgr.GetAddressOf())) ||
        FAILED(mgr->GetSessionEnumerator(&sessions)))
      continue;
    int ns = 0;
    sessions->GetCount(&ns);
    for (int i = 0; i < ns; ++i) {
      ComPtr<IAudioSessionControl> ctl;
      ComPtr<IAudioSessionControl2> ctl2;
      ComPtr<ISimpleAudioVolume> vol;
      ComPtr<IChannelAudioVolume> chans;
      if (FAILED(sessions->GetSession(i, &ctl)) || FAILED(ctl.As(&ctl2)) || FAILED(ctl.As(&vol)) || FAILED(ctl.As(&chans)))
        continue;
      DWORD pid = 0;
      ctl2->GetProcessId(&pid);
      LPWSTR raw = nullptr;
      if (FAILED(ctl2->GetSessionIdentifier(&raw)) || !raw) continue;
      const std::wstring id = raw;
      CoTaskMemFree(raw);
      // Its channels' volumes are turned down, not its volume: a program
      // reading its session's volume sees its own (Sonic Racing CrossWorlds
      // stopped making any sound at -100 dB). (A session turned down by an
      // earlier version, its volume: put back.)
      float master = 1;
      vol->GetMasterVolume(&master);
      UINT nc = 0;
      chans->GetChannelCount(&nc);
      float ch = 1;
      if (nc) chans->GetChannelVolume(0, &ch);
      const bool legacy = master <= 2e-5f;
      if (pid && pids.count(pid)) {
        stillLow.insert(id);
        if (!lowered_.count(id)) {
          lowered_[id] = legacy ? 1.f : ch;
          Note(id, lowered_[id]);
          Log(std::format("son des applis : programme {} baissé sur le PC (volume {:.2f})", pid, ch));
        }
        if (legacy) vol->SetMasterVolume(lowered_[id], nullptr);
        // (again if the program set its own)
        bool low = nc > 0;
        for (UINT c = 0; c < nc && low; ++c) {
          float x = 1;
          chans->GetChannelVolume(c, &x);
          low = std::fabs(x - Low()) <= Low() * 0.01f;
        }
        if (!low) {
          std::vector<float> all(nc, Low());
          if (!nc || FAILED(chans->SetAllVolumes(nc, all.data(), nullptr))) allLow = false;
        }
      } else if (lowered_.count(id)) {
        toRestore.push_back({id, vol, chans});
      }
    }
  }
  // Turned down before and no longer for the pad: put back (unless the same
  // program still plays for the pad from another process).
  for (auto& [id, vol, chans] : toRestore) {
    if (stillLow.count(id)) continue;
    float master = 1;
    vol->GetMasterVolume(&master);
    if (master <= 2e-5f) vol->SetMasterVolume(lowered_[id], nullptr);  // (an earlier version's)
    UINT nc = 0;
    chans->GetChannelCount(&nc);
    std::vector<float> all(nc, lowered_[id] > 2e-5f ? lowered_[id] : 1.f);
    if (nc) chans->SetAllVolumes(nc, all.data(), nullptr);
    Log(std::format("son des applis : volume rendu au PC ({:.2f}) pour {}", lowered_[id], Narrow(id).substr(0, 120)));
    Forget(id);
    lowered_.erase(id);
  }
  // A pad program gone (its sessions with it): noted until its session is
  // seen again on the PC (Windows keeps the low volume for the next run).
  // Confirmed unless a session appeared during this pass.
  confirmed_ = allLow && !dirty_;
}

}  // namespace space
