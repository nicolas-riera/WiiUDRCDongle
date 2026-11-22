#include "net/ip.h"

#include <cstring>
#include <format>
#include <vector>

namespace net {

namespace {
constexpr uint16_t ETH_IPV4 = 0x0800, ETH_ARP = 0x0806;
constexpr uint8_t PROTO_ICMP = 1, PROTO_UDP = 17;

uint16_t Get16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
uint32_t Get32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
void Put16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}
void Put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (24 - 8 * i));
}
uint32_t SumWords(const uint8_t* p, size_t n, uint32_t sum = 0) {
  for (size_t i = 0; i + 1 < n; i += 2) sum += Get16(p + i);
  if (n & 1) sum += (uint32_t)p[n - 1] << 8;
  return sum;
}
uint16_t Fold(uint32_t sum) {
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}
std::string IpStr(Ipv4 ip) { return std::format("{}.{}.{}.{}", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); }
}  // namespace

IpStack::IpStack(AccessPoint& ap, Logger log) : ap_(ap), log_(std::move(log)) {
  ap_.onPacket = [this](const MacAddr& src, uint16_t et, const uint8_t* p, size_t n, uint64_t tsf) {
    OnPacket(src, et, p, n, tsf);
  };
}

void IpStack::BindUdp(uint16_t port, UdpHandler h) {
  std::lock_guard l(m_);
  udp_[port] = std::move(h);
}

Ipv4 IpStack::IpOf(const MacAddr& mac) {
  std::lock_guard l(m_);
  auto it = leases_.find(mac);
  return it == leases_.end() ? 0 : it->second;
}

void IpStack::OnPacket(const MacAddr& src, uint16_t ethertype, const uint8_t* p, size_t n, uint64_t tsf) {
  if (ethertype == ETH_ARP)
    OnArp(src, p, n);
  else if (ethertype == ETH_IPV4)
    OnIpv4(src, p, n, tsf);
}

void IpStack::OnArp(const MacAddr& src, const uint8_t* p, size_t n) {
  if (n < 28 || Get16(p) != 1 || Get16(p + 2) != ETH_IPV4 || p[4] != 6 || p[5] != 4) return;
  uint16_t op = Get16(p + 6);
  Ipv4 spa = Get32(p + 14), tpa = Get32(p + 24);
  {
    std::lock_guard l(m_);
    if (spa) arp_[spa] = src;
  }
  if (op != 1 || tpa != kHostIp) return;
  uint8_t r[28];
  Put16(r, 1);
  Put16(r + 2, ETH_IPV4);
  r[4] = 6;
  r[5] = 4;
  Put16(r + 6, 2);  // reply
  memcpy(r + 8, ap_.bssid().data(), 6);
  Put32(r + 14, kHostIp);
  memcpy(r + 18, p + 8, 6);
  memcpy(r + 24, p + 14, 4);
  ap_.Send(src, ETH_ARP, r, sizeof(r), 0);
}

void IpStack::OnIpv4(const MacAddr& src, const uint8_t* p, size_t n, uint64_t tsf) {
  if (n < 20 || (p[0] >> 4) != 4) return;
  size_t ihl = (size_t)(p[0] & 0x0f) * 4;
  size_t total = Get16(p + 2);
  if (ihl < 20 || total < ihl || total > n) return;
  if (Get16(p + 6) & 0x3fff) return;  // fragments: not used on this link
  uint8_t proto = p[9];
  Ipv4 srcIp = Get32(p + 12), dstIp = Get32(p + 16);
  const uint8_t* l4 = p + ihl;
  size_t l4len = total - ihl;

  if (proto == PROTO_UDP && l4len >= 8) {
    uint16_t sport = Get16(l4), dport = Get16(l4 + 2), ulen = Get16(l4 + 4);
    if (ulen < 8 || ulen > l4len) return;
    if (dport == 67) {
      OnDhcp(src, l4 + 8, ulen - 8);
      return;
    }
    if (dstIp != kHostIp && dstIp != 0xffffffff && (dstIp & 0xff) != 0xff) return;
    UdpHandler h;
    {
      std::lock_guard l(m_);
      if (srcIp) arp_[srcIp] = src;
      auto it = udp_.find(dport);
      if (it == udp_.end()) return;
      h = it->second;
    }
    h(srcIp, sport, l4 + 8, ulen - 8, tsf);
    return;
  }
  if (proto == PROTO_ICMP && dstIp == kHostIp && l4len >= 8 && l4[0] == 8) {  // echo request
    std::vector<uint8_t> r(l4, l4 + l4len);
    r[0] = 0;  // echo reply
    r[2] = r[3] = 0;
    Put16(&r[2], Fold(SumWords(r.data(), r.size())));
    SendIpv4(src, srcIp, PROTO_ICMP, r.data(), r.size(), 0);
  }
}

// ------------------------------------------------------------------ DHCP

void IpStack::OnDhcp(const MacAddr& src, const uint8_t* p, size_t n) {
  if (n < 240 || p[0] != 1 || Get32(p + 236) != 0x63825363) return;
  uint8_t msgType = 0;
  for (size_t i = 240; i + 2 <= n && p[i] != 255;) {
    if (p[i] == 0) {
      ++i;
      continue;
    }
    if (p[i] == 53 && p[i + 1] >= 1) msgType = p[i + 2];
    i += 2 + p[i + 1];
  }
  if (msgType != 1 && msgType != 3) return;  // DISCOVER / REQUEST

  Ipv4 yiaddr;
  {
    std::lock_guard l(m_);
    auto it = leases_.find(src);
    if (it != leases_.end()) {
      yiaddr = it->second;
    } else {
      yiaddr = MakeIp(192, 168, 1, (uint8_t)(11 + leases_.size()));
      leases_[src] = yiaddr;
    }
    arp_[yiaddr] = src;
  }
  std::vector<uint8_t> r(240, 0);
  r[0] = 2;  // BOOTREPLY
  r[1] = 1;
  r[2] = 6;
  memcpy(&r[4], p + 4, 4);    // xid
  memcpy(&r[10], p + 10, 2);  // flags
  Put32(&r[16], yiaddr);
  Put32(&r[20], kHostIp);
  memcpy(&r[28], p + 28, 16);  // chaddr
  Put32(&r[236], 0x63825363);
  auto opt = [&](uint8_t code, std::initializer_list<uint8_t> v) {
    r.push_back(code);
    r.push_back((uint8_t)v.size());
    r.insert(r.end(), v.begin(), v.end());
  };
  opt(53, {(uint8_t)(msgType == 1 ? 2 : 5)});  // OFFER / ACK
  opt(54, {192, 168, 1, 10});                  // server id
  opt(51, {0x00, 0x01, 0x51, 0x80});           // lease: 1 day
  opt(1, {255, 255, 255, 0});
  opt(3, {192, 168, 1, 10});
  r.push_back(255);
  while (r.size() < 300) r.push_back(0);

  std::vector<uint8_t> udp(8 + r.size());
  Put16(&udp[0], 67);
  Put16(&udp[2], 68);
  Put16(&udp[4], (uint16_t)udp.size());
  memcpy(&udp[8], r.data(), r.size());
  bool broadcast = (p[10] & 0x80) != 0;
  Ipv4 dst = broadcast ? 0xffffffff : yiaddr;
  // UDP checksum with pseudo header
  uint8_t ph[12];
  Put32(ph, kHostIp);
  Put32(ph + 4, dst);
  ph[8] = 0;
  ph[9] = PROTO_UDP;
  Put16(ph + 10, (uint16_t)udp.size());
  uint16_t cs = Fold(SumWords(udp.data(), udp.size(), SumWords(ph, 12)));
  Put16(&udp[6], cs ? cs : 0xffff);
  SendIpv4(src, dst, PROTO_UDP, udp.data(), udp.size(), 0);
  if (msgType == 3) {
    Log(std::format("DHCP : {} → {}", MacStr(src), IpStr(yiaddr)));
    if (onLease) onLease(src, yiaddr);
  }
}

// ------------------------------------------------------------------ TX

bool IpStack::SendIpv4(const MacAddr& dstMac, Ipv4 dst, uint8_t proto, const uint8_t* payload, size_t len,
                       uint8_t tid) {
  if (len + 20 > kMtu) return false;
  std::vector<uint8_t> ip(20 + len);
  ip[0] = 0x45;
  ip[1] = tid >= 4 ? 0xb8 : 0;  // DSCP EF for real-time traffic
  Put16(&ip[2], (uint16_t)ip.size());
  {
    std::lock_guard l(m_);
    Put16(&ip[4], ++ipId_);
  }
  ip[6] = 0x40;  // DF
  ip[8] = 64;
  ip[9] = proto;
  Put32(&ip[12], kHostIp);
  Put32(&ip[16], dst);
  Put16(&ip[10], Fold(SumWords(ip.data(), 20)));
  memcpy(&ip[20], payload, len);
  return ap_.Send(dstMac, ETH_IPV4, ip.data(), ip.size(), tid);
}

bool IpStack::SendUdp(Ipv4 dst, uint16_t srcPort, uint16_t dstPort, const uint8_t* data, size_t len, uint8_t tid) {
  if (len > kMaxUdpPayload) return false;
  MacAddr mac;
  {
    std::lock_guard l(m_);
    auto it = arp_.find(dst);
    if (it == arp_.end()) return false;
    mac = it->second;
  }
  std::vector<uint8_t> udp(8 + len);
  Put16(&udp[0], srcPort);
  Put16(&udp[2], dstPort);
  Put16(&udp[4], (uint16_t)udp.size());
  memcpy(&udp[8], data, len);
  uint8_t ph[12];
  Put32(ph, kHostIp);
  Put32(ph + 4, dst);
  ph[8] = 0;
  ph[9] = PROTO_UDP;
  Put16(ph + 10, (uint16_t)udp.size());
  uint16_t cs = Fold(SumWords(udp.data(), udp.size(), SumWords(ph, 12)));
  Put16(&udp[6], cs ? cs : 0xffff);
  return SendIpv4(mac, dst, PROTO_UDP, udp.data(), udp.size(), tid);
}

}  // namespace net
