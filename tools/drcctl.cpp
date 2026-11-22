// drcctl — bring-up and driver management tool for the AIC8800 dongle.
//
//   drcctl status      list AIC device nodes and their drivers
//   drcctl install     bind WinUSB to the dongle (storage + Wi-Fi modes) [admin, auto UAC]
//   drcctl uninstall   give the dongle back to Windows' default drivers   [admin, auto UAC]
//   drcctl switch      switch storage mode -> Wi-Fi mode
//   drcctl info        USB descriptors / endpoints of the Wi-Fi device
//   drcctl boot        upload and start the Wi-Fi firmware
#include "aic/aic_usb.h"
#include "aic/wifi.h"
#include "net/ieee80211.h"
#include "usb/devenum.h"
#include "usb/driver_install.h"
#include "usb/modeswitch.h"
#include "usb/winusb_device.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <filesystem>
#include <format>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using usb::DevNode;

static FILE* g_logFile = nullptr;

static void Out(const std::string& s) {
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
  else if (cmd == L"ap") rc = CmdAp(argc > 2 ? _wtoi(argv[2]) : 30, argc > 3 ? usb::Narrow(argv[3]) : "DRCDongle-Test");
  else {
    Out("usage : drcctl status|install|uninstall|switch|info|boot|ap [secondes] [ssid]");
    rc = 2;
  }
  if (g_logFile) fclose(g_logFile);
  return rc;
}
