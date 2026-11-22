// drcctl — bring-up and driver management tool for the AIC8800 dongle.
//
//   drcctl status      list AIC device nodes and their drivers
//   drcctl install     bind WinUSB to the dongle (storage + Wi-Fi modes) [admin, auto UAC]
//   drcctl uninstall   give the dongle back to Windows' default drivers   [admin, auto UAC]
//   drcctl switch      switch storage mode -> Wi-Fi mode
//   drcctl info        USB descriptors / endpoints of the Wi-Fi device
//   drcctl boot        upload and start the Wi-Fi firmware
//   drcctl pair [code] pairing AP (WPS), code = 4 digits 0-3
//   drcctl run [s]     normal AP, print GamePad input
//   drcctl sniff [canal] [secondes] [ap]  monitor mode: dump GamePad (40:d2:8a) frames
#include "aic/aic_usb.h"
#include "aic/wifi.h"
#include "core/dongle.h"
#include "net/crypto.h"
#include "net/ieee80211.h"
#include "usb/devenum.h"
#include "usb/driver_install.h"
#include "usb/modeswitch.h"
#include "usb/winusb_device.h"
#include "video/h264_encoder.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using usb::DevNode;

static FILE* g_logFile = nullptr;

static void Out(const std::string& s0) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  std::string s = std::format("{:02}:{:02}:{:02}.{:03} {}", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, s0);
  std::fputs((s + "\n").c_str(), stdout);
  std::fflush(stdout);
  if (g_logFile) {
    std::fputs((s + "\n").c_str(), g_logFile);
    std::fflush(g_logFile);
  }
}
static void Out(const std::wstring& s) { Out(usb::Narrow(s)); }

static bool IsStoragePid(uint16_t pid) { return pid == aic::kPidStorage || pid == aic::kPidStorageAlt; }

static std::vector<DevNode> AicDevices(bool includeNonPresent) {
  auto v = usb::FindUsbDevices(aic::kVid, std::nullopt, includeNonPresent);
  auto r = usb::FindUsbDevices(aic::kVidRuntime, std::nullopt, includeNonPresent);
  v.insert(v.end(), r.begin(), r.end());
  return v;
}

static std::optional<DevNode> FindPresent(bool (*pred)(uint16_t)) {
  for (auto& d : AicDevices(false))
    if (pred(d.pid)) return d;
  return std::nullopt;
}

// Polls until a present AIC device matching pred shows up (CLI only; the app
// will use PnP notifications instead).
static std::optional<DevNode> WaitFor(bool (*pred)(uint16_t), int timeoutMs) {
  for (int t = 0; t <= timeoutMs; t += 250) {
    if (auto d = FindPresent(pred)) return d;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  return std::nullopt;
}

static bool IsWifiPid(uint16_t pid) { return !IsStoragePid(pid); }
static bool IsAnyStorage(uint16_t pid) { return IsStoragePid(pid); }

static fs::path ExeDir() {
  wchar_t p[MAX_PATH];
  GetModuleFileNameW(nullptr, p, MAX_PATH);
  return fs::path(p).parent_path();
}

// ---------------------------------------------------------------- status

static int CmdStatus() {
  auto devs = AicDevices(true);
  if (devs.empty()) {
    Out("Aucun périphérique AIC (VID a69c/368b) connu de Windows.");
    return 1;
  }
  for (auto& d : devs) {
    Out(std::format("{:<9} {:04x}:{:04x}  pilote={:<8} {}{}", d.present ? "branché" : "absent", d.vid, d.pid,
                    d.service.empty() ? "(aucun)" : usb::Narrow(d.service), usb::Narrow(d.description),
                    d.problem ? std::format("  [problème {}]", d.problem) : ""));
    Out("          " + usb::Narrow(d.instanceId));
  }
  return 0;
}

// ---------------------------------------------------------------- elevation

static int RunElevated(const std::wstring& command) {
  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  fs::path log = fs::path(tmp) / std::format(L"drcctl-{}.log", GetCurrentProcessId());
  std::wstring params = std::format(L"{} --log \"{}\"", command, log.wstring());
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);

  SHELLEXECUTEINFOW sei{sizeof(sei)};
  sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
  sei.lpVerb = L"runas";
  sei.lpFile = exe;
  sei.lpParameters = params.c_str();
  sei.nShow = SW_HIDE;
  Out("Demande des droits administrateur (UAC)...");
  if (!ShellExecuteExW(&sei) || !sei.hProcess) {
    Out(std::format("Élévation refusée ou impossible (erreur {}).", GetLastError()));
    return 1;
  }
  WaitForSingleObject(sei.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(sei.hProcess, &code);
  CloseHandle(sei.hProcess);
  if (FILE* f = _wfopen(log.c_str(), L"rb")) {
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, n, stdout);
    fclose(f);
    _wremove(log.c_str());
  }
  return (int)code;
}

// ---------------------------------------------------------------- install / uninstall

static bool InstallOne(const DevNode& d) {
  if (d.service == L"WINUSB") {
    Out(std::format("déjà sous WinUSB : {:04x}:{:04x}", d.vid, d.pid));
    return true;
  }
  auto r = usb::InstallWinUsb(d.instanceId);
  Out(r.message);
  if (r.rebootRequired) Out("(Windows demande un redémarrage)");
  return r.ok;
}

static int CmdInstall() {
  if (!usb::IsElevated()) return RunElevated(L"install");
  bool any = false, ok = true;

  // 1. Storage mode present: bind WinUSB, then switch it ourselves.
  if (auto st = FindPresent(IsAnyStorage)) {
    any = true;
    ok &= InstallOne(*st);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (auto path = usb::GetWinUsbPath(st->instanceId)) {
      std::wstring err;
      if (auto dev = usb::WinUsbDevice::Open(*path, &err)) {
        DWORD e = usb::EjectViaBulkOnly(*dev);
        Out(std::format("commande d'éjection envoyée (résultat {})", e));
      } else {
        Out(L"ouverture WinUSB du mode stockage impossible : " + err);
      }
    }
    if (!WaitFor(IsWifiPid, 8000)) Out("la clé n'est pas passée en mode Wi-Fi");
  }

  // 2. Every present Wi-Fi-mode node.
  for (auto& d : AicDevices(false)) {
    if (IsStoragePid(d.pid)) continue;
    any = true;
    ok &= InstallOne(d);
  }

  // 3. Known-but-unplugged nodes: try too (Windows may refuse for phantoms).
  for (auto& d : AicDevices(true)) {
    if (d.present || d.service == L"WINUSB") continue;
    any = true;
    auto r = usb::InstallWinUsb(d.instanceId);
    Out(std::format("(non branché) {:04x}:{:04x} : {}", d.vid, d.pid, usb::Narrow(r.message)));
  }

  if (!any) {
    Out("Aucune clé AIC trouvée. Branche-la puis relance.");
    return 1;
  }
  return ok ? 0 : 1;
}

static int CmdUninstall() {
  if (!usb::IsElevated()) return RunElevated(L"uninstall");
  bool ok = true, any = false;
  for (auto& d : AicDevices(true)) {
    if (d.service != L"WINUSB") continue;
    any = true;
    auto r = usb::UninstallDevice(d.instanceId);
    Out(r.message);
    ok &= r.ok;
  }
  if (!any) Out("Aucun périphérique AIC sous WinUSB : rien à faire.");
  return ok ? 0 : 1;
}

// ---------------------------------------------------------------- switch / info / boot

static std::unique_ptr<usb::WinUsbDevice> OpenWinUsb(const DevNode& d) {
  if (d.service != L"WINUSB") {
    Out(std::format("{:04x}:{:04x} n'est pas sous WinUSB (pilote : {}). Lance « drcctl install ».", d.vid, d.pid,
                    d.service.empty() ? "aucun" : usb::Narrow(d.service)));
    return nullptr;
  }
  auto path = usb::GetWinUsbPath(d.instanceId);
  if (!path) {
    Out("chemin d'interface WinUSB introuvable");
    return nullptr;
  }
  std::wstring err;
  auto dev = usb::WinUsbDevice::Open(*path, &err);
  if (!dev) Out(L"ouverture impossible : " + err);
  return dev;
}

static int CmdSwitch() {
  if (FindPresent(IsWifiPid) && !FindPresent(IsAnyStorage)) {
    Out("La clé est déjà en mode Wi-Fi.");
    return 0;
  }
  auto st = FindPresent(IsAnyStorage);
  if (!st) {
    Out("Clé introuvable.");
    return 1;
  }
  DWORD e;
  if (st->service == L"WINUSB") {
    auto dev = OpenWinUsb(*st);
    if (!dev) return 1;
    e = usb::EjectViaBulkOnly(*dev);
  } else {
    e = usb::EjectViaStorageStack(st->instanceId);
  }
  Out(std::format("éjection : résultat {}", e));
  if (auto w = WaitFor(IsWifiPid, 8000)) {
    Out(std::format("mode Wi-Fi : {:04x}:{:04x}", w->vid, w->pid));
    return 0;
  }
  Out("la clé n'a pas changé de mode");
  return 1;
}

static int CmdInfo() {
  auto d = FindPresent(IsWifiPid);
  if (!d) {
    Out("Clé en mode Wi-Fi introuvable (essaie « drcctl switch »).");
    return 1;
  }
  auto dev = OpenWinUsb(*d);
  if (!dev) return 1;
  auto& dd = dev->deviceDescriptor();
  auto& id = dev->interfaceDescriptor();
  Out(std::format("{:04x}:{:04x} bcdUSB={:04x} bcdDevice={:04x} classe={:02x} configs={} {}", dd.idVendor,
                  dd.idProduct, dd.bcdUSB, dd.bcdDevice, dd.bDeviceClass, dd.bNumConfigurations,
                  dev->highSpeed() ? "high-speed" : "PAS high-speed"));
  Out(L"fabricant=\"" + dev->StringDescriptor(dd.iManufacturer) + L"\" produit=\"" +
      dev->StringDescriptor(dd.iProduct) + L"\" série=\"" + dev->StringDescriptor(dd.iSerialNumber) + L"\"");
  Out(std::format("interface {} : classe {:02x}/{:02x}/{:02x}, {} endpoints", id.bInterfaceNumber,
                  id.bInterfaceClass, id.bInterfaceSubClass, id.bInterfaceProtocol, id.bNumEndpoints));
  static const char* types[] = {"control", "isochrone", "bulk", "interrupt"};
  for (auto& p : dev->pipes())
    Out(std::format("  EP 0x{:02x} {:<3} {:<9} maxPacket={}", p.address, (p.address & 0x80) ? "IN" : "OUT",
                    types[p.type & 3], p.maxPacket));
  return 0;
}

static int CmdBoot() {
  auto d = FindPresent(IsWifiPid);
  if (!d) {
    Out("Clé en mode Wi-Fi introuvable.");
    return 1;
  }
  if (d->pid != aic::kPidD80) {
    Out(std::format("La clé est en {:04x}:{:04x}, pas en 8d80 : firmware déjà chargé ?", d->vid, d->pid));
    return 1;
  }
  auto dev = OpenWinUsb(*d);
  if (!dev) return 1;
  if (!dev->highSpeed()) Out("ATTENTION : la clé n'est pas en USB high-speed");
  aic::Device chip(*dev, [](const std::string& s) { Out(s); });
  if (!chip.Open()) return 1;
  bool ok = chip.BootFirmware(ExeDir() / "firmware" / "aic8800d80");
  dev.reset();
  if (!ok) {
    Out("Échec du démarrage du firmware.");
    return 1;
  }
  Out("Firmware lancé. Attente de la ré-énumération...");
  std::this_thread::sleep_for(std::chrono::seconds(3));
  return CmdStatus();
}

// ---------------------------------------------------------------- ap (test)

static bool IsRuntime(uint16_t pid) { return pid == aic::kPidRuntimeD80; }

// Test: open AP on channel 36, answer probe requests, log what is received.
static int CmdAp(int seconds, const std::string& ssid) {
  if (!FindPresent(IsRuntime)) {
    if (FindPresent(IsAnyStorage) && CmdSwitch() != 0) return 1;
    if (CmdBoot() != 0) return 1;
    if (!WaitFor(IsRuntime, 8000)) {
      Out("la clé n'est pas revenue en 368b:8d85");
      return 1;
    }
  }
  auto d = FindPresent(IsRuntime);
  auto dev = OpenWinUsb(*d);
  if (!dev) return 1;
  aic::Wifi wifi(std::move(dev), [](const std::string& s) { Out(s); });
  if (!wifi.Start()) {
    Out("échec de l'initialisation radio");
    return 1;
  }
  uint8_t vif = 0;
  if (!wifi.AddInterface(aic::lmac::MM_AP, wifi.mac(), &vif)) return 1;

  net::BssConfig bss;
  bss.bssid = wifi.mac();
  bss.ssid = ssid;
  bss.channel = 36;
  auto bcn = net::BuildBeacon(bss);
  aic::ApConfig ap;
  ap.freq = 5180;
  ap.beacon = bcn.frame;
  ap.timOffset = bcn.timOffset;
  ap.timLen = bcn.timLen;
  ap.basicRates = {0x8c, 0x98, 0xb0};
  aic::lmac::apm_start_cfm cfm{};
  if (!wifi.StartAp(vif, ap, &cfm)) return 1;
  Out(std::format("point d'accès « {} » sur le canal 36 (vif {}, bcmc sta {})", ssid, cfm.vif_idx, cfm.bcmc_idx));

  std::atomic<int> frames{0}, probes{0};
  wifi.onFrame = [&](const aic::RxFrame& f) {
    int n = ++frames;
    if (f.len < 24) return;
    uint8_t fc = f.data[0];
    auto src = net::MacAt(f.data + 10);
    if (fc == net::FC_PROBE_REQ) {
      ++probes;
      auto resp = net::BuildProbeResponse(bss, src);
      wifi.SendMgmt(vif, 0xFF, resp.data(), resp.size());
    }
    if (n <= 40 || fc != net::FC_PROBE_REQ)
      Out(std::format("rx fc=0x{:02x} de {} len={} rssi={} tsf={} freq={} mpdu={} vif={} sta={}", fc,
                      net::MacStr(src), f.len, f.rssi, f.tsf, f.freq, f.isMpdu, f.vif, f.sta));
  };
  wifi.onIndication = [](uint16_t id, const uint8_t*, size_t len) {
    Out(std::format("indication 0x{:04X} ({} octets)", id, len));
  };
  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  Out(std::format("{} trames reçues dont {} probe requests", frames.load(), probes.load()));
  wifi.onFrame = nullptr;
  wifi.StopAp(vif);
  wifi.Stop();
  return 0;
}

// ---------------------------------------------------------------- pair / run

static int CmdPair(std::string symbols) {
  if (symbols.size() != 4 || symbols.find_first_not_of("0123") != std::string::npos) {
    uint8_t r[4];
    net::crypto::Random(r, 4);
    symbols.clear();
    for (uint8_t b : r) symbols += (char)('0' + (b & 3));
  }
  core::Dongle d([](const std::string& s) { Out(s); });
  if (!d.Open(ExeDir() / "firmware" / "aic8800d80")) return 1;
  std::atomic<int> result{-1};
  d.onPairingDone = [&](bool ok) { result = ok ? 1 : 0; };
  if (!d.StartPairing(symbols)) return 1;
  Out("");
  Out("=== Appairage ===");
  Out("Sur le GamePad : appuie sur SYNC (au dos), puis touche ces symboles :");
  Out("        " + core::SymbolsToText(symbols) + "   (code " + symbols + ")");
  Out("");
  for (int i = 0; i < 300 && result < 0; ++i) std::this_thread::sleep_for(std::chrono::seconds(1));
  if (result < 0) Out("pas d'appairage au bout de 5 minutes");
  std::this_thread::sleep_for(std::chrono::seconds(1));
  d.Close();
  return result == 1 ? 0 : 1;
}

// ---------------------------------------------------------------- sniff (diagnostic)

static std::string HexBytes(const uint8_t* p, size_t n) {
  std::string s;
  for (size_t i = 0; i < n; ++i) s += std::format("{:02x}", p[i]);
  return s;
}

// Monitor interface on one channel; dumps every frame sent by a Nintendo
// device (GamePad: 40:d2:8a, consoles: 9c:e6:35 / 40:d2:8a...), and a summary
// of the rest. With "ap", the pairing AP runs at the same time (code 0123).
static int CmdSniff(int channel, int seconds, bool withAp) {
  core::Dongle d([](const std::string& s) { Out(s); });
  if (!d.Open(ExeDir() / "firmware" / "aic8800d80")) return 1;
  auto& wifi = d.wifi();
  if (withAp && channel != 0 && !d.StartPairing("0123")) return 1;

  uint8_t monVif = 0;
  aic::MacAddr monMac = wifi.mac();
  monMac[0] |= 0x02;  // locally administered, distinct from the AP
  monMac[5] ^= 0x01;
  if (!wifi.AddInterface(aic::lmac::MM_MONITOR, monMac, &monVif)) {
    Out("impossible d'ajouter l'interface moniteur");
    return 1;
  }
  #pragma pack(push, 1)
  struct MonCfg {
    uint8_t band, type;
    uint16_t prim20, center1, center2;
    int8_t txPower;
    uint8_t flags;
    uint8_t chanSet, uf, autoReply;
  };
  #pragma pack(pop)
  auto tune = [&](int ch) {
    MonCfg mon{};
    uint16_t freq = (uint16_t)(ch > 14 ? 5000 + 5 * ch : 2407 + 5 * ch);
    mon.band = ch > 14 ? 1 : 0;
    mon.type = 0;  // 20 MHz
    mon.prim20 = mon.center1 = freq;
    mon.txPower = 20;
    mon.chanSet = 1;
    std::vector<uint8_t> cfm;
    if (!wifi.Request(0x1411 /* ME_CONFIG_MONITOR_REQ */, aic::lmac::TASK_ME, &mon, sizeof(mon), 0x1412, &cfm))
      Out(std::format("ME_CONFIG_MONITOR canal {} sans confirmation", ch));
  };
  // channel 0 = hop over the 5 GHz channels (no AP possible then).
  static const int kHop[] = {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 149, 153, 157, 161, 165};
  const bool hop = channel == 0;
  tune(hop ? kHop[0] : channel);
  uint32_t filter = (1u << 2) | (1u << 3) | (1u << 4) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 10) |
                    (1u << 13) | (1u << 15) | (1u << 17) | (1u << 24) | (1u << 26) | (1u << 28) | (1u << 29);
  if (!wifi.Request(0x000E /* MM_SET_FILTER_REQ */, aic::lmac::TASK_MM, &filter, sizeof(filter), 0x000F))
    Out("MM_SET_FILTER sans confirmation");
  Out(std::format("écoute {} pendant {} s{}", hop ? std::string("de tous les canaux 5 GHz") : std::format("du canal {}", channel), seconds,
                  withAp ? " avec le point d'accès d'appairage (code ♠♥♦♣)" : ""));

  std::mutex m;
  std::set<std::string> seen;
  std::map<std::string, int> counts;
  auto prev = wifi.onFrame;
  wifi.onFrame = [&, prev](const aic::RxFrame& f) {
    if (prev) prev(f);
    if (f.len < 24) return;
    const uint8_t* p = f.data;
    uint8_t type = (p[0] >> 2) & 3, sub = p[0] >> 4;
    auto a2 = net::MacAt(p + 10);
    bool nintendo = (a2[0] == 0x40 && a2[1] == 0xd2 && a2[2] == 0x8a) || (a2[0] == 0x9c && a2[1] == 0xe6 && a2[2] == 0x35);
    std::lock_guard l(m);
    counts[std::format("type {} sub {:x}", type, sub)]++;
    // Any frame carrying a WPS IE (an enrollee's probe requests have one), or a
    // Nintendo vendor IE (a4:c0:e1), whatever the source MAC.
    bool wps = false;
    if (type == 0 && (sub == 4 || sub == 0 || sub == 2)) {
      size_t o = 24 + (sub == 0 ? 4 : sub == 2 ? 10 : 0);
      for (size_t i = o; i + 2 <= f.len && i + 2 + p[i + 1] <= f.len; i += 2 + p[i + 1])
        if (p[i] == 221 && p[i + 1] >= 4 &&
            ((p[i + 2] == 0x00 && p[i + 3] == 0x50 && p[i + 4] == 0xf2 && p[i + 5] == 0x04) ||
             (p[i + 2] == 0xa4 && p[i + 3] == 0xc0 && p[i + 4] == 0xe1)))
          wps = true;
    }
    if (type == 0 && sub == 4) {
      std::string ssid;
      if (f.len > 26 && p[24] == 0) ssid.assign((const char*)p + 26, std::min<size_t>(p[25], f.len - 26));
      counts[std::format("sonde {} « {} » {} MHz", net::MacStr(a2), ssid, f.freq)]++;
    }
    if (!nintendo && !wps && !(type == 0 && sub == 5 && memcmp(p + 10, wifi.mac().data(), 6) == 0)) return;
    // Dedupe on the frame body (skip header seq/duration).
    std::string key = std::format("{:02x}", p[0]) + HexBytes(p + 4, 18) + HexBytes(p + 24, f.len - 24);
    if (!seen.insert(key).second) return;
    Out(std::format("[{}] fc={:02x}{:02x} de {} à {} bssid {} len={} rssi={} freq={} vif={}", f.tsf, p[0], p[1],
                    net::MacStr(a2), net::MacStr(net::MacAt(p + 4)), net::MacStr(net::MacAt(p + 16)), f.len, f.rssi,
                    f.freq, f.vif));
    size_t off = 24;
    if (type == 0 && (sub == 5 || sub == 8)) off += 12;  // probe resp / beacon fixed fields
    if (type == 0 && sub == 0) off += 4;                 // assoc req
    if (type == 0 && sub == 0xb) off += 6;               // auth
    if (type != 0) {
      Out("   corps " + HexBytes(p + 24, std::min<size_t>(f.len - 24, 64)));
      return;
    }
    for (size_t i = off; i + 2 <= f.len;) {
      uint8_t id = p[i], len = p[i + 1];
      if (i + 2 + len > f.len) break;
      std::string txt;
      if (id == 0) txt = " « " + std::string((const char*)p + i + 2, len) + " »";
      Out(std::format("   IE {:3} len {:3}: {}{}", id, len, HexBytes(p + i + 2, len), txt));
      i += 2 + len;
    }
  };
  if (hop) {
    // 120 ms per channel: longer than a beacon interval (~102 ms).
    for (int i = 0, n = seconds * 1000 / 120; i < n; ++i) {
      tune(kHop[i % std::size(kHop)]);
      std::this_thread::sleep_for(std::chrono::milliseconds(120));
    }
  } else {
    for (int i = 0; i < seconds; ++i) std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  wifi.onFrame = prev;
  {
    std::lock_guard l(m);
    for (auto& [k, v] : counts) Out(std::format("{} : {}", k, v));
  }
  wifi.RemoveInterface(monVif);
  d.Close();
  return 0;
}

static std::string Buttons(uint32_t b) {
  static const std::pair<uint32_t, const char*> names[] = {
      {drc::BTN_A, "A"}, {drc::BTN_B, "B"}, {drc::BTN_X, "X"}, {drc::BTN_Y, "Y"}, {drc::BTN_L, "L"},
      {drc::BTN_R, "R"}, {drc::BTN_ZL, "ZL"}, {drc::BTN_ZR, "ZR"}, {drc::BTN_PLUS, "+"}, {drc::BTN_MINUS, "-"},
      {drc::BTN_HOME, "HOME"}, {drc::BTN_UP, "HAUT"}, {drc::BTN_DOWN, "BAS"}, {drc::BTN_LEFT, "GAUCHE"},
      {drc::BTN_RIGHT, "DROITE"}, {drc::BTN_L3, "L3"}, {drc::BTN_R3, "R3"}, {drc::BTN_TV, "TV"}, {drc::BTN_SYNC, "SYNC"}};
  std::string s;
  for (auto& [m, n] : names)
    if (b & m) s += std::string(s.empty() ? "" : " ") + n;
  return s.empty() ? "-" : s;
}

// SMPTE-like colour bars (I420, limited range), to check that the pad decodes.
static std::vector<uint8_t> ColorBars() {
  // Y, U, V of white, yellow, cyan, green, magenta, red, blue, black.
  static const uint8_t bars[8][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
                                     {106, 202, 222}, {81, 90, 240},  {41, 240, 110}, {16, 128, 128}};
  const int W = video::kWidth, H = video::kHeight;
  std::vector<uint8_t> f(video::kI420Size);
  uint8_t* u = f.data() + W * H;
  uint8_t* v = u + (W / 2) * (H / 2);
  for (int y = 0; y < H; ++y)
    for (int x = 0; x < W; ++x) {
      int b = x * 8 / W;
      f[(size_t)y * W + x] = y > H * 3 / 4 ? (uint8_t)(16 + x * 219 / W) : bars[b][0];
      if (!(x & 1) && !(y & 1)) {
        size_t c = (size_t)(y / 2) * (W / 2) + x / 2;
        u[c] = y > H * 3 / 4 ? 128 : bars[b][1];
        v[c] = y > H * 3 / 4 ? 128 : bars[b][2];
      }
    }
  return f;
}

// Draws a touch stroke as ASCII art (screen 854x480 -> 64x18 cells).
static void DrawStroke(const std::vector<std::pair<float, float>>& pts) {
  constexpr int W = 64, H = 18;
  std::vector<std::string> g(H, std::string(W, '.'));
  for (auto [x, y] : pts) {
    int cx = std::clamp((int)(x * W), 0, W - 1), cy = std::clamp((int)(y * H), 0, H - 1);
    g[cy][cx] = '#';
  }
  Out(std::format("tracé tactile : {} points", pts.size()));
  for (auto& l : g) Out("  |" + l + "|");
}

static int CmdRun(int seconds, int idrMode, int tsShift) {
  core::Dongle d([](const std::string& s) { Out(s); });
  if (!d.hasPairing()) {
    Out("Aucun GamePad appairé : lance d'abord « drcctl pair ».");
    return 1;
  }
  if (!d.Open(ExeDir() / "firmware" / "aic8800d80")) return 1;
  d.wifi().statusAllData = true;
  d.video().PushFrame(ColorBars());
  d.video().idrMode = idrMode;
  d.video().tsShiftUs = tsShift;
  std::atomic<int> reports{0};
  std::mutex m;
  drc::InputState last;
  uint32_t prevButtons = 0;
  bool prevTouch = false;
  std::vector<std::pair<float, float>> stroke;
  d.onPadConnected = [&](const net::MacAddr& mac) {
    Out("GamePad connecté : " + net::MacStr(mac));
    d.session().SetMicrophone(true);  // diagnostics: mic packets carry the pad's TSF
  };
  d.onPadDisconnected = [] { Out("GamePad déconnecté"); };
  d.session().onInput = [&](const drc::InputState& s) {
    ++reports;
    std::lock_guard l(m);
    last = s;
    if (s.buttons != prevButtons) {
      uint32_t down = s.buttons & ~prevButtons;
      if (down) Out("appui : " + Buttons(down));
      prevButtons = s.buttons;
    }
    if (s.touched) stroke.emplace_back(s.touchX, s.touchY);
    if (prevTouch && !s.touched) {
      DrawStroke(stroke);
      stroke.clear();
    }
    prevTouch = s.touched;
  };
  if (!d.StartNormal()) return 1;
  Out("En attente du GamePad (allume-le)...");
  uint64_t lastSent = 0, lastIdrReq = 0, lastIdr = 0, lastEnc = 0;
  std::map<uint32_t, uint64_t> lastHist;
  for (int i = 0; i < seconds / 2; ++i) {
    std::this_thread::sleep_for(std::chrono::seconds(2));
    int n = reports.exchange(0);
    if (!n) continue;
    auto& v = d.video();
    uint64_t sent = v.sent, idrReq = d.session().idrRequests, idr = v.idrs;
    auto hist = d.wifi().TxStatusHistogram();
    std::string h;
    for (auto& [st, c] : hist)
      if (uint64_t dc = c - lastHist[st]) h += std::format(" {:x}:{}", st, dc);
    std::lock_guard l(m);
    Out(std::format("{} rapports/s | G({:+.2f},{:+.2f}) D({:+.2f},{:+.2f}) | batterie {} vol {} | vidéo {} img/s, "
                    "{} IDR envoyées, {} demandes IDR, {} encodées | statuts TX{}",
                    n / 2, last.lx, last.ly, last.rx, last.ry, last.battery, last.volume, (sent - lastSent) / 2,
                    idr - lastIdr, idrReq - lastIdrReq, (v.encoded - lastEnc) / 2, h));
    lastEnc = v.encoded;
    lastSent = sent;
    lastIdrReq = idrReq;
    lastIdr = idr;
    lastHist = hist;
  }
  d.Close();
  return 0;
}

// ---------------------------------------------------------------- encode-test
// Encodes a few test frames and writes them as a standard Annex B .h264 file,
// rebuilding the SPS/PPS/slice headers the GamePad has hard-coded (libdrc's
// DumpH264Frame), so any decoder can check the stream.
static int CmdEncodeTest(const std::wstring& outPath, const std::string& preset) {
  video::H264Encoder enc(preset.c_str());
  if (!enc.ok()) {
    Out("x264 : échec d'ouverture de l'encodeur");
    return 1;
  }
  FILE* f = _wfopen(outPath.c_str(), L"wb");
  if (!f) return 1;
  const uint8_t start[] = {0, 0, 0, 1};
  const uint8_t sps[] = {0x67, 0x64, 0x00, 0x20, 0xac, 0x2b, 0x40, 0x6c, 0x1e, 0xf3, 0x68};
  const uint8_t pps[] = {0x68, 0xee, 0x06, 0x0c, 0xe8};
  fwrite(start, 4, 1, f);
  fwrite(sps, sizeof(sps), 1, f);
  fwrite(start, 4, 1, f);
  fwrite(pps, sizeof(pps), 1, f);

  std::vector<uint8_t> img(video::kI420Size, (uint8_t)128);
  uint32_t frameNum = 0;
  for (int i = 0; i < 40; ++i) {
    // Frames 0-9 black, then a moving gradient with a bright square.
    for (int y = 0; y < video::kHeight; ++y)
      for (int x = 0; x < video::kWidth; ++x) {
        uint8_t v = 16;
        if (i >= 10) {
          v = (uint8_t)(16 + (x + i * 8) % 220);
          int sx = 100 + i * 10, sy = 150;
          if (x >= sx && x < sx + 120 && y >= sy && y < sy + 120) v = 235;
        }
        img[(size_t)y * video::kWidth + x] = v;
      }
    bool idr = i == 0 || i == 30;
    video::Chunks c;
    auto t0 = std::chrono::steady_clock::now();
    if (!enc.Encode(img.data(), idr, c)) {
      Out(std::format("image {} : échec de l'encodage", i));
      fclose(f);
      return 1;
    }
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    Out(std::format("image {:2} {} : {} {} {} {} {} octets, {} µs", i, idr ? "IDR" : "P  ", c[0].size(), c[1].size(),
                    c[2].size(), c[3].size(), c[4].size(), us));
    uint8_t hdr[4];
    if (idr) {
      frameNum = 0;
      const uint8_t h[] = {0x25, 0xb8, 0x04, 0xff};
      memcpy(hdr, h, 4);
    } else {
      frameNum = (frameNum + 1) & 0xFF;
      const uint8_t h[] = {0x21, (uint8_t)(0xe0 | (frameNum >> 3)), (uint8_t)(0x03 | (frameNum << 5)), 0xff};
      memcpy(hdr, h, 4);
    }
    fwrite(start, 4, 1, f);
    fwrite(hdr, 4, 1, f);
    std::vector<uint8_t> raw;
    for (auto& ch : c) raw.insert(raw.end(), ch.begin(), ch.end());
    // Emulation prevention (the previous header bytes end in 0xff).
    std::vector<uint8_t> esc;
    int zeros = 0;
    for (uint8_t b : raw) {
      if (zeros >= 2 && b <= 3) {
        esc.push_back(3);
        zeros = 0;
      }
      esc.push_back(b);
      zeros = b ? 0 : zeros + 1;
    }
    fwrite(esc.data(), esc.size(), 1, f);
  }
  fclose(f);
  Out("écrit : " + std::filesystem::path(outPath).string());
  return 0;
}

// ---------------------------------------------------------------- main

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  std::wstring cmd = argc > 1 ? argv[1] : L"status";
  for (int i = 2; i + 1 < argc; ++i)
    if (std::wstring(argv[i]) == L"--log") g_logFile = _wfopen(argv[i + 1], L"wb");

  int rc;
  if (cmd == L"status") rc = CmdStatus();
  else if (cmd == L"install") rc = CmdInstall();
  else if (cmd == L"uninstall") rc = CmdUninstall();
  else if (cmd == L"switch") rc = CmdSwitch();
  else if (cmd == L"info") rc = CmdInfo();
  else if (cmd == L"boot") rc = CmdBoot();
  else if (cmd == L"pair") rc = CmdPair(argc > 2 ? usb::Narrow(argv[2]) : "");
  else if (cmd == L"sniff")
    rc = CmdSniff(argc > 2 ? _wtoi(argv[2]) : 36, argc > 3 ? _wtoi(argv[3]) : 120, argc > 4 && std::wstring(argv[4]) == L"ap");
  else if (cmd == L"encode-test") rc = CmdEncodeTest(argc > 2 ? argv[2] : L"drc-test.h264", argc > 3 ? usb::Narrow(argv[3]) : "slow");
  else if (cmd == L"run") rc = CmdRun(argc > 2 ? _wtoi(argv[2]) : 120, argc > 3 ? _wtoi(argv[3]) : 0, argc > 4 ? _wtoi(argv[4]) : -16683);
  else if (cmd == L"ap") rc = CmdAp(argc > 2 ? _wtoi(argv[2]) : 30, argc > 3 ? usb::Narrow(argv[3]) : "DRCDongle-Test");
  else {
    Out("usage : drcctl status|install|uninstall|switch|info|boot|ap|pair [symboles]|run [secondes]");
    rc = 2;
  }
  if (g_logFile) fclose(g_logFile);
  return rc;
}
