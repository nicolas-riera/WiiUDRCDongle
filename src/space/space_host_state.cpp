// Second espace host: its apps kept in a file, so that a new run of the app
// (after it was ended, crashed, or restarted) takes back the programs the
// last one left open. Their module stays in them with its shared block (the
// module keeps a view of it): their windows stayed cloaked, off the PC, and
// with nothing to show them on the pad they could no longer be reached nor
// closed (2026-11-26).
#include "space/space_host_internal.h"

#include <cstdio>
#include <sstream>

namespace space {

namespace {

uint64_t CreationTime(HANDLE h) {
  FILETIME c{}, e{}, k{}, u{};
  if (!GetProcessTimes(h, &c, &e, &k, &u)) return 0;
  return ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
}

std::wstring Widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  std::wstring w(n, 0);
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
  return w;
}

// A field: no tab nor line break in it.
std::string Field(const std::wstring& w) {
  std::string s = Narrow(w);
  for (auto& c : s)
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  return s;
}

std::vector<std::string> Split(const std::string& line) {
  std::vector<std::string> f;
  size_t from = 0;
  for (;;) {
    size_t tab = line.find('\t', from);
    f.push_back(line.substr(from, tab == std::string::npos ? std::string::npos : tab - from));
    if (tab == std::string::npos) return f;
    from = tab + 1;
  }
}

}  // namespace

// (mu_ held) Lines: A id bigPicture steamGame fromBigPicture claimed name icon;
// P appId pid created claim childrenSeen exe; S pid created childrenSeen target.
std::string Host::StateText() const {
  std::string s;
  for (auto& a : apps_) {
    if (!a->error.empty() || a->procs.empty()) continue;
    s += std::format("A\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", a->id, (int)a->bigPicture, (int)a->steamGame, a->fromBigPicture,
                     a->claimSince ? 1 : 0, Field(a->name), Field(a->icon));
    for (auto& p : a->procs)
      if (p->h && p->v.sh)
        s += std::format("P\t{}\t{}\t{}\t{}\t{}\t{}\n", a->id, p->pid, CreationTime(p->h), (int)p->claim,
                         p->childrenSeen, Field(p->exe));
  }
  if (!s.empty() && steam_ && steam_->h && steam_->v.sh)
    s += std::format("S\t{}\t{}\t{}\t{}\n", steam_->pid, CreationTime(steam_->h), steam_->childrenSeen, steamTarget_);
  return s;
}

void Host::SaveState() {
  if (statePath_.empty()) return;
  std::string s;
  {
    std::lock_guard l(mu_);
    s = StateText();
  }
  if (s == savedState_) return;
  savedState_ = s;
  const std::filesystem::path tmp = statePath_.wstring() + L".tmp";
  if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
    fwrite(s.data(), 1, s.size(), f);
    fclose(f);
    MoveFileExW(tmp.c_str(), statePath_.c_str(), MOVEFILE_REPLACE_EXISTING);
  }
}

// (constructor, before the watch runs) The programs of the last run still
// running (same process: its creation time) with their module answering.
void Host::RestoreState() {
  if (statePath_.empty()) return;
  std::string text;
  if (FILE* f = _wfopen(statePath_.c_str(), L"rb")) {
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    fclose(f);
  }
  if (text.empty()) return;
  const ULONGLONG now = GetTickCount64();
  // Opens a program of the last run: null if it is gone (or another
  // process got its id).
  auto open = [&](DWORD pid, uint64_t created) -> std::unique_ptr<Proc> {
    auto p = std::make_unique<Proc>();
    p->pid = pid;
    p->h = OpenProcess(kAttachAccess, FALSE, pid);
    if (!p->h) return nullptr;
    if (CreationTime(p->h) != created || WaitForSingleObject(p->h, 0) != WAIT_TIMEOUT || !OpenShared(pid, &p->v)) {
      if (!p->v.sh && CreationTime(p->h) == created && WaitForSingleObject(p->h, 0) == WAIT_TIMEOUT)
        Log(std::format("space: pid {} of the last run cannot be joined again (its module is of another version)", pid));
      p->v.Close();
      CloseHandle(p->h);
      return nullptr;
    }
    p->logSeen = p->v.sh->logSeq;
    return p;
  };
  std::istringstream in(text);
  std::string line;
  int order = 0;
  while (std::getline(in, line)) try {
    auto f = Split(line);
    if (f[0] == "A" && f.size() >= 8) {
      auto a = std::make_unique<App>();
      a->id = std::stoi(f[1]);
      a->bigPicture = f[2] == "1";
      a->steamGame = f[3] == "1";
      a->fromBigPicture = std::stoi(f[4]);
      a->started = now;
      if (f[5] == "1") a->claimSince = now - 60000;  // (long since: its windows came)
      a->sawWindow = true;  // (it had its windows: an end is not "closed without showing")
      a->name = Widen(f[6]);
      a->icon = Widen(f[7]);
      nextId_ = std::max(nextId_, a->id + 1);
      apps_.push_back(std::move(a));
    } else if (f[0] == "P" && f.size() >= 7 && !apps_.empty()) {
      const int appId = std::stoi(f[1]);
      App* a = nullptr;
      for (auto& x : apps_)
        if (x->id == appId) a = x.get();
      if (!a) continue;
      auto p = open((DWORD)std::stoul(f[2]), std::stoull(f[3]));
      if (!p) continue;
      p->claim = f[4] == "1";
      p->childrenSeen = std::stol(f[5]);  // (children started meanwhile: taken by the watch)
      p->exe = Widen(f[6]);
      p->started = now + order++;  // (same order: the newest window shows)
      a->procs.push_back(std::move(p));
    } else if (f[0] == "S" && f.size() >= 5) {
      auto p = open((DWORD)std::stoul(f[1]), std::stoull(f[2]));
      if (!p) continue;
      p->claim = true;
      p->childrenSeen = std::stol(f[3]);
      steam_ = std::move(p);
      steamTarget_ = std::stoi(f[4]);
    }
  } catch (const std::exception&) {
    // (a damaged line: skipped)
  }
  // Apps none of whose programs is left: gone.
  std::erase_if(apps_, [](auto& a) { return a->procs.empty(); });
  if (steamTarget_ && std::none_of(apps_.begin(), apps_.end(), [&](auto& a) { return a->id == steamTarget_; }))
    steamTarget_ = 0;
  for (auto& a : apps_) {
    long seq = 0;
    for (auto& p : a->procs) seq += p->v.sh->minimizedSeq;
    a->minimizedSeen = seq;  // (no minimize counted from before)
    Log(std::format("space: {} of the last run taken back ({} program(s))", Narrow(a->name), a->procs.size()));
  }
  restored_ = !apps_.empty();
}

}  // namespace space
