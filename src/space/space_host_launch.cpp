// Second espace host: starting programs, joining running ones, Big Picture.
#include "space/space_host_internal.h"

#include <shobjidl.h>
#include <wrl/client.h>

#include <set>

namespace space {

namespace {
std::set<DWORD> AllPids() {
  std::set<DWORD> s;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return s;
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) s.insert(pe.th32ProcessID);
  CloseHandle(snap);
  return s;
}
}  // namespace

// A packaged app (Microsoft Store) cannot be created suspended: started by
// the shell's activation, then joined at once as a program of ours (its
// windows already shown are taken to the pad: cloaked off the PC within
// moments). Running on the PC already, it is left there.
bool Host::StartPackaged(App& app, const CatalogItem& item, std::wstring* err) {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const std::set<DWORD> before = AllPids();
  Microsoft::WRL::ComPtr<IApplicationActivationManager> m;
  DWORD pid = 0;
  HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&m));
  if (SUCCEEDED(hr)) hr = m->ActivateApplication(item.aumid.c_str(), nullptr, AO_NOERRORUI, &pid);
  CoUninitialize();
  if (FAILED(hr) || !pid) {
    Log(std::format("space: activating {} failed (0x{:08x})", Narrow(item.aumid), (uint32_t)hr));
    if (err) *err = L"L'appli n'a pas pu être lancée.";
    return false;
  }
  if (before.count(pid)) {
    Log(std::format("space: {} already runs on the PC (pid {})", Narrow(item.aumid), pid));
    if (err) *err = item.name + L" est déjà ouvert sur le PC : ferme-le sur le PC pour l'ouvrir sur le GamePad.";
    return false;
  }
  Shared init = Defaults();
  init.mode = Mode::Full;
  init.adoptChildren = 1;
  if (!AttachProc(app, pid, init, err)) {
    if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid)) TerminateProcess(h, 1), CloseHandle(h);
    return false;
  }
  app.procs.back()->claim = false;  // (ours: closed with the app, not handed back)
  Log(std::format("space: started {} (pid {})", Narrow(item.aumid), pid));
  return true;
}

bool Host::StartProc(App& app, const std::wstring& exe, const std::wstring& args, const std::wstring& dir,
                     std::wstring* err) {
  std::wstring cmd = L"\"" + exe + L"\"";
  if (!args.empty()) cmd += L" " + args;
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  UserEnvironment env;
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | env.flags(), env.block,
                      dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
    const DWORD e = GetLastError();
    if (err)
      *err = e == ERROR_ELEVATION_REQUIRED
                 ? L"Cette appli demande les droits administrateur : elle ne peut pas encore s'ouvrir sur le GamePad."
                 : std::format(L"Impossible de lancer le programme (erreur {}).", e);
    return false;
  }
  BOOL wow = FALSE;
  IsWow64Process(pi.hProcess, &wow);
  if (wow) {
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (err) *err = L"Programme 32 bits : pas encore pris en charge sur le GamePad.";
    return false;
  }
  auto p = std::make_unique<Proc>();
  p->pid = pi.dwProcessId;
  p->h = pi.hProcess;
  p->started = GetTickCount64();
  Shared init = Defaults();
  init.mode = Mode::Full;
  init.adoptChildren = 1;
  std::wstring e;
  if (!CreateShared(pi.dwProcessId, &init, &p->v) || !Inject(pi.hProcess, Dll().c_str(), p->v.sh, kInjectMs, &e)) {
    Log("space: injection failed: " + Narrow(e));
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    p->v.Close();
    CloseHandle(pi.hProcess);
    if (err) *err = L"Le programme n'a pas pu être préparé pour le GamePad.";
    return false;
  }
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  Log(std::format("space: started {} (pid {})", Narrow(exe), pi.dwProcessId));
  app.procs.push_back(std::move(p));
  return true;
}

bool Host::AttachProc(App& app, DWORD pid, const Shared& init, std::wstring* err) {
  auto p = std::make_unique<Proc>();
  p->pid = pid;
  p->h = OpenProcess(kAttachAccess, FALSE, pid);
  p->claim = true;
  p->started = GetTickCount64();
  std::wstring e, reuse;
  if (p->h && !UsableModule(p->h, Dll(), &reuse)) {
    Log(std::format("space: pid {} has an earlier version's module", pid));
    CloseHandle(p->h);
    if (err) *err = L"Ce programme garde le module d'une version précédente de l'appli : redémarre-le pour l'ouvrir sur le GamePad.";
    return false;
  }
  const std::wstring dll = reuse.empty() ? Dll() : reuse;  // (the module it already has, if any)
  if (!p->h || !CreateShared(pid, &init, &p->v) || !Inject(p->h, dll.c_str(), p->v.sh, kInjectMs, &e)) {
    Log(std::format("space: attaching to pid {} failed: {}", pid, Narrow(e)));
    p->v.Close();
    if (p->h) CloseHandle(p->h);
    if (err) *err = L"Le programme ouvert sur le PC n'a pas pu être rejoint.";
    return false;
  }
  Log(std::format("space: attached to pid {} (claim mode)", pid));
  app.procs.push_back(std::move(p));
  return true;
}

bool Host::AttachSteam(std::wstring* err) {
  if (steam_ && WaitForSingleObject(steam_->h, 0) == WAIT_TIMEOUT) return true;
  if (steam_) {
    steam_->v.Close();
    CloseHandle(steam_->h);
    steam_.reset();
  }
  DWORD pid = FindProcess(L"steam.exe");
  if (!pid) {
    if (err) *err = L"Steam n'est pas lancé.";
    return false;
  }
  auto p = std::make_unique<Proc>();
  p->pid = pid;
  p->h = OpenProcess(kAttachAccess, FALSE, pid);
  p->claim = true;
  Shared init = Defaults();
  init.mode = Mode::Claim;
  init.adoptChildren = 1;
  std::wstring e, reuse;
  if (p->h && !UsableModule(p->h, Dll(), &reuse)) {
    Log("space: Steam has an earlier version's module");
    CloseHandle(p->h);
    if (err) *err = L"Steam garde le module d'une version précédente de l'appli : redémarre Steam.";
    return false;
  }
  const std::wstring dll = reuse.empty() ? Dll() : reuse;
  if (!p->h || !CreateShared(pid, &init, &p->v) || !Inject(p->h, dll.c_str(), p->v.sh, kInjectMs, &e)) {
    Log("space: attaching to Steam failed: " + Narrow(e));
    p->v.Close();
    if (p->h) CloseHandle(p->h);
    if (err) *err = L"Steam n'a pas pu être rejoint.";
    return false;
  }
  p->childrenSeen = p->v.sh->childCount;
  steam_ = std::move(p);
  Log(std::format("space: attached to steam.exe (pid {}): its games go to the pad", pid));
  return true;
}

int Host::Launch(const CatalogItem& item, std::wstring* err) {
  auto app = std::make_unique<App>();
  app->name = item.name;
  app->icon = item.link;
  app->started = GetTickCount64();
  if (!item.url.empty()) {  // a Steam game: started by Steam, adopted from it
    std::lock_guard l(mu_);
    if (!AttachSteam(err)) return 0;
    app->id = nextId_++;
    app->steamGame = true;
    steamTarget_ = app->id;
    steam_->v.sh->adoptChildren = 1;
    ShellExecuteW(nullptr, L"open", item.url.c_str(), nullptr, nullptr, SW_SHOWNOACTIVATE);
    Log("space: Steam game requested: " + Narrow(item.url));
    int id = app->id;
    apps_.push_back(std::move(app));
    SetEvent(wake_);
    return id;
  }
  std::vector<DWORD> running = item.aumid.empty() ? RunningInstances(item.target) : std::vector<DWORD>{};
  std::lock_guard l(mu_);
  for (auto& a : apps_) {
    // Tapped again while it starts: the same start, still on its way.
    if (a->starting && a->name == item.name && !a->closing) return a->id;
    for (auto& p : a->procs)
      if (std::find(running.begin(), running.end(), p->pid) != running.end() && p->claim) {
        if (err)
          *err = a->closing ? item.name + L" se ferme encore : réessaie dans quelques secondes."
                            : L"Cette appli a déjà une fenêtre sur le GamePad.";
        return 0;
      }
  }
  app->id = nextId_++;
  app->starting = true;
  const int id = app->id;
  apps_.push_back(std::move(app));
  // (finished launch threads are joined as new ones start)
  for (auto it = launches_.begin(); it != launches_.end();) {
    if (it->joinable() && WaitForSingleObject(it->native_handle(), 0) == WAIT_OBJECT_0) {
      it->join();
      it = launches_.erase(it);
    } else {
      ++it;
    }
  }
  launches_.emplace_back(&Host::LaunchNow, this, id, item);
  return id;
}

// (launch thread) Already running on the PC: a new window of it, never its PC
// window. Its running instances are joined, ready to claim the window the new
// start asks them for (browsers, Explorer, single-instance programs forward
// their command line to the running one). Then the program started for the pad.
void Host::LaunchNow(int id, CatalogItem item) {
  SetThreadDescription(GetCurrentThread(), L"space-launch");
  App work;
  std::vector<DWORD> running = item.aumid.empty() ? RunningInstances(item.target) : std::vector<DWORD>{};
  std::wstring err;
  bool stale = false;  // (a running instance holds an earlier build's module)
  for (DWORD pid : running) {
    Shared init = Defaults();
    init.mode = Mode::Claim;
    init.claimUntil = GetTickCount64() + 20000;
    init.adoptChildren = 0;
    std::wstring e;
    if (!AttachProc(work, pid, init, &e) && e.find(L"version précédente") != std::wstring::npos) stale = true, err = e;
  }
  // (started anyway it would only hand its command line to the instance
  // that cannot be joined)
  const bool started = !item.aumid.empty() ? StartPackaged(work, item, &err)
                       : !stale && StartProc(work, item.target, item.args, item.dir, &err);
  std::lock_guard l(mu_);
  App* app = nullptr;
  for (auto& a : apps_)
    if (a->id == id) app = a.get();
  if (!app) {  // (gone meanwhile: everything quit)
    for (auto& p : work.procs) {
      InputEvent e{p->claim ? InputType::Release : InputType::Close};
      p->v.Send(e);
      p->v.Close();
      if (p->h) CloseHandle(p->h);
    }
    return;
  }
  app->starting = false;
  app->started = GetTickCount64();
  if (!running.empty()) app->claimSince = GetTickCount64();
  if (stale) app->error = item.name + L" : " + err;
  else if (!started && running.empty()) app->error = err.empty() ? L"Le programme n'a pas pu être lancé." : err;
  for (auto& p : work.procs) {
    if (app->closing) {  // closed while starting
      InputEvent e{p->claim ? InputType::Release : InputType::Close};
      p->v.Send(e);
    }
    app->procs.push_back(std::move(p));
  }
  SetEvent(wake_);
}

int Host::LaunchBigPicture(std::wstring* err) {
  {
    std::lock_guard l(mu_);
    for (auto& a : apps_)
      if (a->bigPicture) return a->id;
  }
  HWND onPc = nullptr;
  DWORD ui = SteamUiProcess(&onPc);
  if (onPc) {
    if (err) *err = L"Big Picture est déjà ouvert sur le PC.";
    return 0;
  }
  if (!ui) {
    // Steam not running: started to the tray, Big Picture asked once its UI is up.
    {
      std::wstring cmd = L"\"" + SteamExe() + L"\" -silent";
      STARTUPINFOW si{sizeof si};
      PROCESS_INFORMATION pi{};
      UserEnvironment env;
      if (CreateProcessW(SteamExe().c_str(), cmd.data(), nullptr, nullptr, FALSE, env.flags(), env.block, nullptr, &si,
                         &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
      }
    }
    Log("space: Steam started for Big Picture");
  }
  auto app = std::make_unique<App>();
  app->name = L"Steam Big Picture";
  app->icon = SteamExe();
  app->bigPicture = true;
  app->started = GetTickCount64();
  std::lock_guard l(mu_);
  app->id = nextId_++;
  int id = app->id;
  apps_.push_back(std::move(app));
  SetEvent(wake_);
  return id;
}

// Big Picture: Steam's UI process joined (its Big Picture window claimed),
// steam.exe joined (the games it starts meanwhile go to the pad), then asked.
bool Host::StartBigPicture(App& app) {
  HWND onPc = nullptr;
  DWORD ui = SteamUiProcess(&onPc);
  if (!ui) return false;  // (Steam still starting: again later)
  std::wstring err;
  if (onPc) {
    app.error = L"Big Picture est déjà ouvert sur le PC.";
    return true;
  }
  if (!AttachSteam(&err)) {
    app.error = err;
    return true;
  }
  Shared init = Defaults();
  init.mode = Mode::Claim;
  init.claimUntil = GetTickCount64() + 10 * 60 * 1000;  // (until it shows: the first start can be slow)
  wcscpy_s(init.claimTitle, L"Big Picture");
  init.adoptChildren = 0;
  if (!AttachProc(app, ui, init, &err)) {
    app.error = err;
    return true;
  }
  steamTarget_ = app.id;
  steam_->v.sh->adoptChildren = 1;
  ShellExecuteW(nullptr, L"open", L"steam://open/bigpicture", nullptr, nullptr, SW_SHOWNOACTIVATE);
  Log("space: Big Picture asked");
  return true;
}

}  // namespace space
