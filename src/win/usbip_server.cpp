#include "win/usbip_server.h"

#include <ws2tcpip.h>

#include <cstring>

namespace win {

namespace {
constexpr uint16_t kVersion = 0x0111;
constexpr uint16_t kReqDevlist = 0x8005, kRepDevlist = 0x0005;
constexpr uint16_t kReqImport = 0x8003, kRepImport = 0x0003;
constexpr uint32_t kCmdSubmit = 1, kCmdUnlink = 2, kRetSubmit = 3, kRetUnlink = 4;
constexpr int32_t kEpipe = -32, kEconnreset = -104;
constexpr uint32_t kSpeedFull = 2;

void Put16(std::vector<uint8_t>& v, uint16_t x) {
  v.push_back((uint8_t)(x >> 8));
  v.push_back((uint8_t)x);
}
void Put32(std::vector<uint8_t>& v, uint32_t x) {
  for (int s = 24; s >= 0; s -= 8) v.push_back((uint8_t)(x >> s));
}
uint32_t Get32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t Get16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

// usbip_usb_device (312 bytes).
void PutDevice(std::vector<uint8_t>& v, const UsbDevice::Info& d, const std::string& busId) {
  char path[256] = {};
  snprintf(path, sizeof(path), "/sys/devices/virtual/wiiudrc/%s", busId.c_str());
  v.insert(v.end(), path, path + 256);
  char bus[32] = {};
  snprintf(bus, sizeof(bus), "%s", busId.c_str());
  v.insert(v.end(), bus, bus + 32);
  Put32(v, 1);  // busnum
  Put32(v, 1);  // devnum
  Put32(v, kSpeedFull);
  Put16(v, d.vid);
  Put16(v, d.pid);
  Put16(v, d.bcdDevice);
  v.push_back(d.cls);
  v.push_back(d.subCls);
  v.push_back(d.proto);
  v.push_back(1);  // bConfigurationValue
  v.push_back(1);  // bNumConfigurations
  v.push_back(d.numInterfaces);
}
}  // namespace

UsbIpServer::UsbIpServer(UsbDevice& dev, uint16_t port, std::string busId)
    : dev_(dev), port_(port), busId_(std::move(busId)) {
  WSADATA w;
  WSAStartup(MAKEWORD(2, 2), &w);
}

UsbIpServer::~UsbIpServer() {
  Stop();
  WSACleanup();
}

bool UsbIpServer::Start() {
  if (thread_.joinable()) return true;
  // The port of a previous instance can stay taken (usbip-win2 keeps its
  // connection to it): the next free one is used, see port().
  const uint16_t first = port_;
  for (uint16_t p = first; p < first + 10; ++p) {
    // Not inherited by the usbip.exe child processes.
    listen_ = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (listen_ == INVALID_SOCKET) return false;
    BOOL excl = TRUE;
    setsockopt(listen_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof(excl));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(p);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!bind(listen_, (sockaddr*)&a, sizeof(a)) && !listen(listen_, 2)) {
      port_ = p;
      break;
    }
    closesocket(listen_);
    listen_ = INVALID_SOCKET;
  }
  if (listen_ == INVALID_SOCKET) {
    port_ = first;
    return false;
  }
  stop_ = false;
  thread_ = std::thread([this] { AcceptLoop(); });
  return true;
}

void UsbIpServer::Stop() {
  stop_ = true;
  if (listen_ != INVALID_SOCKET) closesocket(listen_);
  listen_ = INVALID_SOCKET;
  {
    std::lock_guard l(sendMutex_);
    if (conn_ != INVALID_SOCKET) shutdown(conn_, SD_BOTH);
  }
  if (thread_.joinable()) thread_.join();
}

void UsbIpServer::AcceptLoop() {
  SetThreadDescription(GetCurrentThread(), L"usbip-server");
  while (!stop_) {
    SOCKET s = accept(listen_, nullptr, nullptr);
    if (s == INVALID_SOCKET) break;
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nd, sizeof(nd));
    Serve(s);
    {
      std::lock_guard l(sendMutex_);
      closesocket(s);
      conn_ = INVALID_SOCKET;
    }
    if (attached_.exchange(false) && onAttach) onAttach(false);
    std::lock_guard l(inMutex_);
    for (auto& q : pendingIn_) q.clear();
    for (auto& q : queuedIn_) q.clear();
  }
}

bool UsbIpServer::RecvAll(SOCKET s, void* buf, size_t n) {
  auto* p = (char*)buf;
  while (n) {
    int r = recv(s, p, (int)n, 0);
    if (r <= 0) return false;
    p += r;
    n -= r;
  }
  return true;
}

bool UsbIpServer::SendAll(const void* buf, size_t n) {
  if (conn_ == INVALID_SOCKET) return false;
  auto* p = (const char*)buf;
  while (n) {
    int r = send(conn_, p, (int)n, 0);
    if (r <= 0) return false;
    p += r;
    n -= r;
  }
  return true;
}

void UsbIpServer::ReplySubmit(uint32_t seq, int32_t status, const uint8_t* data, size_t len) {
  std::vector<uint8_t> v;
  v.reserve(48 + len);
  Put32(v, kRetSubmit);
  Put32(v, seq);
  Put32(v, 0);
  Put32(v, 0);
  Put32(v, 0);
  Put32(v, (uint32_t)status);
  Put32(v, (uint32_t)len);  // actual_length
  Put32(v, 0);              // start_frame
  Put32(v, 0xffffffff);     // number_of_packets (not ISO)
  Put32(v, 0);              // error_count
  v.resize(48, 0);
  if (len) v.insert(v.end(), data, data + len);
  std::lock_guard l(sendMutex_);
  SendAll(v.data(), v.size());
}

void UsbIpServer::Serve(SOCKET s) {
  // ---- operation phase
  uint8_t h[8];
  if (!RecvAll(s, h, 8)) return;
  uint16_t code = Get16(h + 2);
  auto info = dev_.info();
  if (code == kReqDevlist) {
    std::vector<uint8_t> v;
    Put16(v, kVersion);
    Put16(v, kRepDevlist);
    Put32(v, 0);
    Put32(v, 1);
    PutDevice(v, info, busId_);
    v.push_back(info.ifClass);
    v.push_back(info.ifSubClass);
    v.push_back(info.ifProto);
    v.push_back(0);
    send(s, (const char*)v.data(), (int)v.size(), 0);
    return;
  }
  if (code != kReqImport) return;
  char bus[32];
  if (!RecvAll(s, bus, 32)) return;
  bool ok = strncmp(bus, busId_.c_str(), 32) == 0;
  std::vector<uint8_t> v;
  Put16(v, kVersion);
  Put16(v, kRepImport);
  Put32(v, ok ? 0 : 1);
  if (ok) PutDevice(v, info, busId_);
  send(s, (const char*)v.data(), (int)v.size(), 0);
  if (!ok) return;
  {
    std::lock_guard l(sendMutex_);
    conn_ = s;
  }
  attached_ = true;
  if (onAttach) onAttach(true);

  // ---- URB phase
  for (;;) {
    uint8_t c[48];
    if (!RecvAll(s, c, 48)) return;
    uint32_t cmd = Get32(c), seq = Get32(c + 4), dir = Get32(c + 12), ep = Get32(c + 16) & 0x0f;
    if (cmd == kCmdUnlink) {
      uint32_t victim = Get32(c + 20);
      int32_t status = 0;
      {
        std::lock_guard l(inMutex_);
        for (auto& q : pendingIn_)
          for (auto it = q.begin(); it != q.end(); ++it)
            if (it->seq == victim) {
              q.erase(it);
              status = kEconnreset;
              break;
            }
      }
      std::vector<uint8_t> r;
      Put32(r, kRetUnlink);
      Put32(r, seq);
      Put32(r, 0);
      Put32(r, 0);
      Put32(r, 0);
      Put32(r, (uint32_t)status);
      r.resize(48, 0);
      std::lock_guard l(sendMutex_);
      SendAll(r.data(), r.size());
      continue;
    }
    if (cmd != kCmdSubmit) return;
    uint32_t len = Get32(c + 24);
    int32_t npackets = (int32_t)Get32(c + 32);
    const uint8_t* setup = c + 40;
    std::vector<uint8_t> out;
    if (dir == 0 && len) {
      out.resize(len);
      if (!RecvAll(s, out.data(), len)) return;
    }
    if (npackets > 0 && npackets != -1) {  // ISO descriptors (unused)
      std::vector<uint8_t> iso(16 * (size_t)npackets);
      if (!RecvAll(s, iso.data(), iso.size())) return;
    }
    if (ep == 0) {
      std::vector<uint8_t> in;
      bool okc = dev_.Control(setup, out, in);
      if (dir == 1 && in.size() > len) in.resize(len);
      ReplySubmit(seq, okc ? 0 : kEpipe, in.data(), dir == 1 ? in.size() : 0);
      continue;
    }
    if (dir == 0) {
      dev_.Out((uint8_t)ep, out.data(), out.size());
      ReplySubmit(seq, 0, nullptr, 0);
      continue;
    }
    // IN on an interrupt endpoint: complete now if data is queued, else wait.
    std::vector<uint8_t> data;
    {
      std::lock_guard l(inMutex_);
      if (!queuedIn_[ep].empty()) {
        data = std::move(queuedIn_[ep].front());
        queuedIn_[ep].pop_front();
      } else {
        pendingIn_[ep].push_back({seq, len});
        continue;
      }
    }
    if (data.size() > len) data.resize(len);
    ReplySubmit(seq, 0, data.data(), data.size());
  }
}

void UsbIpServer::SendIn(uint8_t ep, std::vector<uint8_t> data) {
  ep &= 0x0f;
  Urb u;
  {
    std::lock_guard l(inMutex_);
    if (!attached_) return;
    if (pendingIn_[ep].empty()) {
      if (queuedIn_[ep].size() < 32) queuedIn_[ep].push_back(std::move(data));
      return;
    }
    u = pendingIn_[ep].front();
    pendingIn_[ep].pop_front();
  }
  if (data.size() > u.len) data.resize(u.len);
  ReplySubmit(u.seq, 0, data.data(), data.size());
}

size_t UsbIpServer::PendingIn(uint8_t ep) {
  std::lock_guard l(inMutex_);
  return pendingIn_[ep & 0x0f].size();
}

}  // namespace win
