#pragma once
// Minimal IPv4 stack for the GamePad link: ARP, ICMP echo, UDP, and a DHCP
// server handing out 192.168.1.11 (first pad) / .12 (second pad).
// We are 192.168.1.10, like the Wii U. No fragmentation (MTU 1800).
#include "net/ap.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>

namespace net {

using Ipv4 = uint32_t;  // host byte order
constexpr Ipv4 MakeIp(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  return ((Ipv4)a << 24) | ((Ipv4)b << 16) | ((Ipv4)c << 8) | d;
}
inline constexpr Ipv4 kHostIp = MakeIp(192, 168, 1, 10);
inline constexpr size_t kMtu = 1800;
inline constexpr size_t kMaxUdpPayload = kMtu - 20 - 8;

class IpStack {
 public:
  using Logger = std::function<void(const std::string&)>;
  // Called from the radio RX thread.
  using UdpHandler = std::function<void(Ipv4 src, uint16_t srcPort, const uint8_t* data, size_t len, uint64_t tsf)>;

  IpStack(AccessPoint& ap, Logger log);

  void BindUdp(uint16_t port, UdpHandler h);
  // Thread-safe. `tid`: WMM priority (5 video, 6 voice, 0 best effort).
  bool SendUdp(Ipv4 dst, uint16_t srcPort, uint16_t dstPort, const uint8_t* data, size_t len, uint8_t tid = 0);

  // IP assigned to a station (by DHCP), 0 if none yet.
  Ipv4 IpOf(const MacAddr& mac);
  std::function<void(const MacAddr&, Ipv4)> onLease;  // RX thread

 private:
  void OnPacket(const MacAddr& src, uint16_t ethertype, const uint8_t* p, size_t n, uint64_t tsf);
  void OnArp(const MacAddr& src, const uint8_t* p, size_t n);
  void OnIpv4(const MacAddr& src, const uint8_t* p, size_t n, uint64_t tsf);
  void OnDhcp(const MacAddr& src, const uint8_t* p, size_t n);
  bool SendIpv4(const MacAddr& dstMac, Ipv4 dst, uint8_t proto, const uint8_t* payload, size_t len, uint8_t tid);
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  AccessPoint& ap_;
  Logger log_;
  std::mutex m_;
  std::map<uint16_t, UdpHandler> udp_;
  std::map<MacAddr, Ipv4> leases_;
  std::map<Ipv4, MacAddr> arp_;
  uint16_t ipId_ = 0;
};

}  // namespace net
