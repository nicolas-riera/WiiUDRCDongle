#include "win/usbip_client.h"

#include <windows.h>
#include <cfgmgr32.h>
#include <shellapi.h>
#include <shlobj.h>
#include <urlmon.h>

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <algorithm>
#include <vector>

namespace win {

namespace {
std::wstring ProgramFiles() {
  PWSTR p = nullptr;
  std::wstring r = L"C:\\Program Files";
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &p))) r = p;
  CoTaskMemFree(p);
  return r;
}

bool ServiceExists(const wchar_t* name) {
  std::wstring k = std::wstring(L"SYSTEM\\CurrentControlSet\\Services\\") + name;
  HKEY h;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, k.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return false;
  RegCloseKey(h);
  return true;
}

// The usbip2_ude root-enumerated host controller (ROOT\USBIP_WIN2\UDE).
bool UdePresent() {
  ULONG len = 0;
  const wchar_t* hwid = L"ROOT\\USBIP_WIN2\\UDE";
  if (CM_Get_Device_ID_List_SizeW(&len, nullptr, CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS || !len) return false;
  std::wstring buf(len, L'\0');
  if (CM_Get_Device_ID_ListW(nullptr, buf.data(), len, CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS) return false;
  for (const wchar_t* id = buf.c_str(); *id; id += wcslen(id) + 1) {
    DEVINST di;
    if (CM_Locate_DevNodeW(&di, (DEVINSTID_W)id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
    wchar_t ids[512] = {};
    ULONG sz = sizeof(ids), type = 0;
    if (CM_Get_DevNode_Registry_PropertyW(di, CM_DRP_HARDWAREID, &type, ids, &sz, 0) != CR_SUCCESS) continue;
    for (const wchar_t* h = ids; *h; h += wcslen(h) + 1)
      if (_wcsicmp(h, hwid) == 0) return true;
  }
  return false;
}

std::wstring Widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}
}  // namespace

bool RunUsbIp(const UsbIpClient& c, const std::wstring& args, std::wstring* output) {
  if (c.exe.empty()) return false;
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd, wr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  // Only the output pipe is inherited (not our sockets or other handles).
  SIZE_T attrSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
  std::vector<uint8_t> attrBuf(attrSize);
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
  InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(wr), nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wr;
  si.lpAttributeList = attrs;
  PROCESS_INFORMATION pi{};
  std::wstring cmd = L"\"" + c.exe + L"\" " + args;
  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                           nullptr, nullptr, &si.StartupInfo, &pi);
  DeleteProcThreadAttributeList(attrs);
  CloseHandle(wr);
  std::string out;
  bool timedOut = false;
  if (ok) {
    // Read what is available while waiting for the process, 15 s at most:
    // a stuck usbip.exe is killed instead of blocking the caller forever.
    const ULONGLONG deadline = GetTickCount64() + 15000;
    char buf[512];
    for (;;) {
      bool exited = WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0;
      DWORD avail = 0, n = 0;
      while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
             ReadFile(rd, buf, (DWORD)std::min<size_t>(sizeof(buf), avail), &n, nullptr) && n)
        out.append(buf, n);
      if (exited) break;
      if (GetTickCount64() > deadline) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        timedOut = true;
        break;
      }
    }
  }
  CloseHandle(rd);
  DWORD code = 1;
  if (ok) {
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  if (timedOut) out += out.empty() ? "no answer after 15 s" : " (no answer after 15 s)";
  if (output) *output = Widen(out);
  return ok && code == 0;
}

UsbIpClient DetectUsbIpClient() {
  UsbIpClient c;
  std::wstring exe = ProgramFiles() + L"\\USBip\\usbip.exe";
  if (GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES) c.exe = exe;
  c.driverLoaded = UdePresent();
  c.installed = !c.exe.empty() && ServiceExists(L"usbip2_ude");
  if (!c.exe.empty()) {
    std::wstring v;
    if (RunUsbIp(c, L"--version", &v)) c.version = v;
  }
  return c;
}

bool InstallUsbIpClient(const std::function<void(const std::wstring&)>& progress) {
  namespace fs = std::filesystem;
  fs::path tmp = fs::temp_directory_path() / L"WiiUDRCDongle";
  std::error_code ec;
  fs::create_directories(tmp, ec);
  progress(L"Recherche de la dernière version d'usbip-win2…");
  fs::path json = tmp / L"usbip-release.json";
  if (URLDownloadToFileW(nullptr, L"https://api.github.com/repos/vadimgrn/usbip-win2/releases/latest", json.c_str(),
                         0, nullptr) != S_OK) {
    progress(L"GitHub injoignable");
    return false;
  }
  std::ifstream f(json);
  std::stringstream ss;
  ss << f.rdbuf();
  std::string s = ss.str();
  std::smatch m;
  // InnoSetup installer for x64 (e.g. USBip-0.9.7.7-x64-Release.exe).
  std::regex re("\"browser_download_url\"\\s*:\\s*\"([^\"]*x64[^\"]*\\.exe)\"");
  if (!std::regex_search(s, m, re)) {
    progress(L"installateur introuvable dans la dernière version");
    return false;
  }
  std::wstring url = Widen(m[1].str());
  fs::path setup = tmp / fs::path(url).filename();
  progress(L"Téléchargement de " + setup.filename().wstring() + L"…");
  if (URLDownloadToFileW(nullptr, url.c_str(), setup.c_str(), 0, nullptr) != S_OK) {
    progress(L"échec du téléchargement");
    return false;
  }
  progress(L"Installation (autorise la demande d'administrateur)…");
  SHELLEXECUTEINFOW sei{sizeof(sei)};
  sei.fMask = SEE_MASK_NOCLOSEPROCESS;
  sei.lpVerb = L"runas";
  std::wstring file = setup.wstring();
  sei.lpFile = file.c_str();
  sei.lpParameters = L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART";
  sei.nShow = SW_HIDE;
  if (!ShellExecuteExW(&sei) || !sei.hProcess) {
    progress(L"installation annulée");
    return false;
  }
  WaitForSingleObject(sei.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(sei.hProcess, &code);
  CloseHandle(sei.hProcess);
  bool ok = DetectUsbIpClient().installed;
  progress(ok ? L"usbip-win2 installé" : L"l'installation n'a pas abouti (code " + std::to_wstring(code) + L")");
  return ok;
}

}  // namespace win
