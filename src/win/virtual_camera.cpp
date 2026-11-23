#include "win/virtual_camera.h"

#include <windows.h>
#include <sddl.h>
#include <shellapi.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>

#include "vcam/vcam_registry.h"
#include "vcam/vcam_shared.h"

namespace win {

using Microsoft::WRL::ComPtr;

namespace {

std::filesystem::path ExeDir() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
  return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

std::wstring ReadDefault(HKEY root, const std::wstring& sub) {
  HKEY k = nullptr;
  if (RegOpenKeyExW(root, sub.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return {};
  wchar_t buf[1024];
  DWORD sz = sizeof(buf), type = 0;
  std::wstring out;
  if (RegQueryValueExW(k, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(buf), &sz) == ERROR_SUCCESS &&
      type == REG_SZ)
    out.assign(buf, wcsnlen(buf, sizeof(buf) / sizeof(wchar_t)));
  RegCloseKey(k);
  return out;
}

}  // namespace

struct VirtualCamera::Impl {
  Logger log;
  std::mutex lock;
  ComPtr<IMFVirtualCamera> cam;
  bool mfStarted = false;
  bool comInit = false;
  bool allowElevation = false;
  bool elevatedTried = false;

  HANDLE map = nullptr;
  vcam::SharedFrame* view = nullptr;
  ULONGLONG nextOpen = 0;

  void Log(const std::string& s) {
    if (log) log(s);
  }

  std::filesystem::path DllPath() const { return ExeDir() / vcam::kDllName; }

  void OpenMap() {
    if (view) return;
    ULONGLONG now = GetTickCount64();
    if (now < nextOpen) return;
    nextOpen = now + 500;
    // The DLL (frame server, session 0) normally creates it; an interactive
    // user can only create Global\ objects with SeCreateGlobalPrivilege.
    map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, vcam::kMappingName);
    if (!map) {
      SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
      if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
              vcam::kMappingSddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr)) {
        map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
                                 DWORD(vcam::kMappingSize), vcam::kMappingName);
        if (!map)
          map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
                                   DWORD(vcam::kMappingSize), vcam::kMappingNameLocal);
        LocalFree(sa.lpSecurityDescriptor);
      }
    }
    if (!map) map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, vcam::kMappingNameLocal);
    if (!map) return;
    view = static_cast<vcam::SharedFrame*>(
        MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, vcam::kMappingSize));
    if (!view) {
      CloseHandle(map);
      map = nullptr;
      return;
    }
    if (view->magic != vcam::kMagic) {
      view->version = vcam::kVersion;
      InterlockedExchange(reinterpret_cast<volatile LONG*>(&view->magic), LONG(vcam::kMagic));
    }
    Log("camera: shared section opened");
  }

  void CloseMap() {
    if (view) UnmapViewOfFile(view);
    if (map) CloseHandle(map);
    view = nullptr;
    map = nullptr;
  }

  bool Create(HRESULT& hr) {
    ComPtr<IMFVirtualCamera> c;
    hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource,
                               MFVirtualCameraLifetime_Session, MFVirtualCameraAccess_CurrentUser,
                               vcam::kCameraName, vcam::kClsidString, nullptr, 0, &c);
    if (FAILED(hr)) {
      Log("camera: MFCreateVirtualCamera failed");
      return false;
    }
    hr = c->Start(nullptr);
    if (FAILED(hr)) {
      Log("camera: IMFVirtualCamera::Start failed");
      c->Remove();
      return false;
    }
    cam = c;
    return true;
  }

  bool ElevatedRegister() {
    elevatedTried = true;
    std::wstring dll = DllPath().wstring();
    std::wstring args = L"/s \"" + dll + L"\"";
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"regsvr32.exe";
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
      Log("camera: elevated registration refused or failed to start");
      return false;
    }
    DWORD w = WaitForSingleObject(sei.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return w == WAIT_OBJECT_0 && code == 0;
  }
};

VirtualCamera::VirtualCamera() : m_(std::make_unique<Impl>()) {}
VirtualCamera::~VirtualCamera() {
  Stop();
  m_->CloseMap();
}

void VirtualCamera::SetLogger(Logger log) { m_->log = std::move(log); }

bool VirtualCamera::IsRegistered() const {
  // Only a machine-wide (HKLM) registration counts: the Frame Server runs as
  // LOCAL SERVICE and does not see per-user COM registrations.
  std::wstring sub = std::wstring(L"Software\\Classes\\CLSID\\") + vcam::kClsidString + L"\\InprocServer32";
  std::wstring p = ReadDefault(HKEY_LOCAL_MACHINE, sub);
  std::error_code ec;
  return !p.empty() && std::filesystem::exists(p, ec) &&
         _wcsicmp(p.c_str(), m_->DllPath().c_str()) == 0;
}

bool VirtualCamera::Register(bool allowElevation) {
  m_->allowElevation = allowElevation;
  auto dll = m_->DllPath();
  if (!std::filesystem::exists(dll)) {
    m_->Log("camera: " + dll.string() + " not found");
    return false;
  }
  if (IsRegistered()) {
    vcam::UnregisterClsid(HKEY_CURRENT_USER);  // would shadow nothing useful, drop it
    return true;
  }
  if (allowElevation && !m_->elevatedTried) {
    if (m_->ElevatedRegister() && IsRegistered()) {
      m_->Log("camera: registered machine-wide");
      vcam::UnregisterClsid(HKEY_CURRENT_USER);
      return true;
    }
  }
  // Per-user fallback (no elevation): enough for in-process use, but the
  // Frame Server cannot see it.
  if (!vcam::RegisterClsid(HKEY_CURRENT_USER, dll.wstring())) {
    m_->Log("camera: per-user registration failed");
    return false;
  }
  return true;
}

void VirtualCamera::Unregister() { vcam::UnregisterClsid(HKEY_CURRENT_USER); }

bool VirtualCamera::Start() {
  std::lock_guard<std::mutex> l(m_->lock);
  if (m_->cam) return true;
  if (!IsRegistered() && !Register(m_->allowElevation)) return false;

  HRESULT hrc = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (SUCCEEDED(hrc)) m_->comInit = true;
  if (!m_->mfStarted) {
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
      m_->Log("camera: MFStartup failed");
      return false;
    }
    m_->mfStarted = true;
  }
  HRESULT hr = S_OK;
  bool ok = m_->Create(hr);
  if (!ok) {
    char b[96];
    snprintf(b, sizeof(b), "camera: virtual camera start failed (0x%08lX)%s", hr,
             IsRegistered() ? "" : " - not registered machine-wide (administrator needed)");
    m_->Log(b);
    return false;
  }
  m_->Log("camera: virtual camera started");
  return true;
}

void VirtualCamera::Stop() {
  std::lock_guard<std::mutex> l(m_->lock);
  if (m_->cam) {
    m_->cam->Remove();
    m_->cam.Reset();
    m_->Log("camera: virtual camera removed");
  }
  if (m_->mfStarted) {
    MFShutdown();
    m_->mfStarted = false;
  }
  if (m_->comInit) {
    CoUninitialize();
    m_->comInit = false;
  }
}

bool VirtualCamera::Started() const { return m_->cam != nullptr; }

void VirtualCamera::PushFrame(const uint8_t* nv12, int w, int h, bool live) {
  if (!nv12 || w < 2 || h < 2 || (w & 1) || (h & 1) || w > vcam::kMaxWidth || h > vcam::kMaxHeight)
    return;
  std::lock_guard<std::mutex> l(m_->lock);
  m_->OpenMap();
  vcam::SharedFrame* f = m_->view;
  if (!f) return;
  volatile LONG* seq = reinterpret_cast<volatile LONG*>(&f->seq);
  InterlockedIncrement(seq);  // odd: writing
  f->width = w;
  f->height = h;
  memcpy(f->data, nv12, size_t(w) * h * 3 / 2);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  InterlockedExchange64(&f->lastQpc, now.QuadPart);
  if (live) InterlockedIncrement(reinterpret_cast<volatile LONG*>(&f->liveSeq));
  InterlockedIncrement(seq);  // even: done
}

bool VirtualCamera::InUse() {
  std::lock_guard<std::mutex> l(m_->lock);
  m_->OpenMap();
  // An app asked for a frame within the last second. (A started stream is
  // not enough: something on the user's PC opens and starts every camera now
  // and then without reading it, and a stream dropped without being stopped
  // left the count at 1 for good.)
  if (!m_->view) return false;
  const int64_t last = InterlockedCompareExchange64(&m_->view->lastRequestTick, 0, 0);
  return last && (int64_t)GetTickCount64() - last < 1000;
}

}  // namespace win
