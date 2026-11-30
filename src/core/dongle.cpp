#include "core/dongle.h"

#include "aic/aic_usb.h"
#include "net/crypto.h"
#include "usb/devenum.h"
#include "usb/modeswitch.h"
#include "usb/winusb_device.h"

#include <knownfolders.h>
#include <shlobj.h>

#include <format>
#include <fstream>
#include <thread>

namespace core {

namespace {
using usb::DevNode;

std::optional<DevNode> FindAic(bool (*pred)(uint16_t, uint16_t)) {
  for (uint16_t vid : {aic::kVid, aic::kVidRuntime})
    for (auto& d : usb::FindUsbDevices(vid, std::nullopt, false))
      if (pred(d.vid, d.pid)) return d;
  return std::nullopt;
}
bool IsStorage(uint16_t vid, uint16_t pid) {
  return vid == aic::kVid && (pid == aic::kPidStorage || pid == aic::kPidStorageAlt);
}
bool IsRom(uint16_t vid, uint16_t pid) { return vid == aic::kVid && pid == aic::kPidD80; }
bool IsRuntime(uint16_t vid, uint16_t pid) { return vid == aic::kVidRuntime && pid == aic::kPidRuntimeD80; }

// Bounded wait during bring-up (a few seconds at most).
std::optional<DevNode> WaitFor(bool (*pred)(uint16_t, uint16_t), int ms) {
  for (int t = 0; t <= ms; t += 200) {
    if (auto d = FindAic(pred)) return d;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  return std::nullopt;
}

std::unique_ptr<usb::WinUsbDevice> OpenWinUsb(const DevNode& d, std::string& err) {
  if (d.service != L"WINUSB") {
    err = std::format("{:04x}:{:04x} n'utilise pas WinUSB (installer le pilote)", d.vid, d.pid);
    return nullptr;
  }
  // Right after a re-enumeration the device node shows up before its WinUSB
  // interface is registered/openable: retry for a moment.
  std::wstring werr;
  for (int i = 0; i < 25; ++i) {
    if (auto path = usb::GetWinUsbPath(d.instanceId)) {
      if (auto dev = usb::WinUsbDevice::Open(*path, &werr)) return dev;
    } else {
      werr = L"interface WinUSB introuvable";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  err = usb::Narrow(werr);
  return nullptr;
}

std::string Hex(const uint8_t* p, size_t n) {
  std::string s;
  for (size_t i = 0; i < n; ++i) s += std::format("{:02x}", p[i]);
  return s;
}
bool Unhex(const std::string& s, uint8_t* out, size_t n) {
  if (s.size() != 2 * n) return false;
  for (size_t i = 0; i < n; ++i) out[i] = (uint8_t)std::stoi(s.substr(2 * i, 2), nullptr, 16);
  return true;
}
}  // namespace

std::string SymbolsToText(const std::string& digits) {
  static const char* sym[] = {"♠", "♥", "♦", "♣"};
  std::string s;
  for (char c : digits)
    if (c >= '0' && c <= '3') s += sym[c - '0'];
  return s;
}

Dongle::Dongle(Logger log) : log_(std::move(log)) {
  loop_.Start(L"dongle-loop");
  LoadPairing();
  LoadWake();
}

// wake.txt: wake-on-WLAN key (hex), console address the pad wakes for (hex).
void Dongle::LoadWake() {
  std::ifstream f(StoreDir() / L"wake.txt");
  std::string key, mac;
  if (!f || !std::getline(f, key) || !std::getline(f, mac)) return;
  Wake w;
  w.valid = Unhex(key, w.key.data(), 16) && Unhex(mac, w.from.data(), 6);
  if (w.valid) wake_ = w;
}

void Dongle::SaveWake(const drc::DeviceInfo& d) {
  std::error_code ec;
  std::filesystem::create_directories(StoreDir(), ec);
  if (!d.eeprom.empty()) {  // kept for analysis (the pad's own configuration)
    std::ofstream e(StoreDir() / L"gamepad-eeprom.bin", std::ios::binary | std::ios::trunc);
    e.write((const char*)d.eeprom.data(), (std::streamsize)d.eeprom.size());
  }
  if (!d.wowlValid) return;
  Wake w;
  w.valid = true;
  w.key = d.wowlKey;
  memcpy(w.from.data(), d.wowlMac.data(), 6);
  if (wake_.valid && w.key == wake_.key && w.from == wake_.from) return;
  wake_ = w;
  std::ofstream f(StoreDir() / L"wake.txt", std::ios::trunc);
  f << Hex(w.key.data(), 16) << '\n' << Hex(w.from.data(), 6) << '\n';
  Log("GamePad: wake-on-WLAN info saved");
}

bool Dongle::WakePad() {
  if (!wake_.valid || !pairing_.valid || !ap_ || !ap_->running()) return false;
  // As sniffed from the console at boot: QoS data, From-DS, protected, TID 7,
  // PN 1, 25 bytes of plaintext naming the console. The console sends 13 of
  // them (each retried by the hardware) in ~50 ms.
  const net::MacAddr& from = wake_.from;
  std::vector<uint8_t> plain = {0x00};
  plain.insert(plain.end(), from.begin(), from.end());
  const uint8_t tail[] = {0x01, 0, 0, 0, 0, 0, 0, 0x24, 0x26, 0x04, 0, 0, 0, 0, 0, 0, 0, 0};
  plain.insert(plain.end(), tail, tail + sizeof(tail));
  bool ok = true;
  for (int i = 0; i < 13; ++i) {
    std::vector<uint8_t> hdr = {0x88, 0x42, 0x3c, 0x00};
    hdr.insert(hdr.end(), pairing_.pad.begin(), pairing_.pad.end());
    hdr.insert(hdr.end(), from.begin(), from.end());
    hdr.insert(hdr.end(), from.begin(), from.end());
    uint16_t sc = (uint16_t)((wakeSeq_++ & 0x0fff) << 4);
    hdr.push_back((uint8_t)sc);
    hdr.push_back((uint8_t)(sc >> 8));
    hdr.push_back(0x07);
    hdr.push_back(0x00);
    ok = ap_->SendRaw(net::crypto::CcmpEncrypt(wake_.key.data(), hdr, 1, 0, plain)) && ok;
  }
  return ok;
}

Dongle::~Dongle() { Close(); }

std::filesystem::path Dongle::StoreDir() {
  PWSTR p = nullptr;
  std::filesystem::path dir;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) dir = std::filesystem::path(p);
  CoTaskMemFree(p);
  return dir / L"WiiUDRCDongle";
}

bool Dongle::LoadPairing() {
  std::ifstream f(StoreDir() / L"pairing.txt");
  if (!f) return false;
  std::string ssid, psk, pad;
  std::getline(f, ssid);
  std::getline(f, psk);
  std::getline(f, pad);
  Pairing p;
  p.ssid = ssid;
  if (!Unhex(psk, p.psk.data(), 32)) return false;
  Unhex(pad, p.pad.data(), 6);
  p.valid = !ssid.empty();
  pairing_ = p;
  return p.valid;
}

bool Dongle::SavePairing() const {
  std::filesystem::create_directories(StoreDir());
  std::ofstream f(StoreDir() / L"pairing.txt", std::ios::trunc);
  f << pairing_.ssid << "\n" << Hex(pairing_.psk.data(), 32) << "\n" << Hex(pairing_.pad.data(), 6) << "\n";
  return (bool)f;
}

bool Dongle::Open(const std::filesystem::path& fwDir) {
  std::string err;
  // 0. Firmware already running (left by a previous process): its state is
  //    unknown (AP/stations still configured, stack already started), so
  //    reset the chip and boot it again from scratch.
  if (auto rt = FindAic(IsRuntime); rt && !FindAic(IsRom) && !FindAic(IsStorage)) {
    Log("firmware déjà actif : redémarrage de la puce");
    if (auto dev = OpenWinUsb(*rt, err)) {
      aic::Wifi w(std::move(dev), nullptr);
      w.Reboot();
    }
    if (!WaitFor([](uint16_t v, uint16_t p) { return IsRom(v, p) || IsStorage(v, p); }, 10000))
      Log("pas de redémarrage : on tente l'init telle quelle");
  }
  // 1. Storage mode -> Wi-Fi mode.
  if (auto st = FindAic(IsStorage)) {
    Log("clé en mode stockage : passage en mode Wi-Fi");
    DWORD e;
    if (st->service == L"WINUSB") {
      auto dev = OpenWinUsb(*st, err);
      e = dev ? usb::EjectViaBulkOnly(*dev) : ERROR_NOT_READY;
    } else {
      e = usb::EjectViaStorageStack(st->instanceId);
    }
    if (e) Log(std::format("éjection : erreur {}", e));
    if (!WaitFor([](uint16_t v, uint16_t p) { return IsRom(v, p) || IsRuntime(v, p); }, 10000)) {
      Log("la clé n'a pas quitté le mode stockage");
      return false;
    }
  }
  // 2. ROM bootloader -> firmware.
  if (auto rom = FindAic(IsRom)) {
    auto dev = OpenWinUsb(*rom, err);
    if (!dev) {
      Log(err);
      return false;
    }
    aic::Device chip(*dev, [this](const std::string& s) { Log(s); });
    if (!chip.Open() || !chip.BootFirmware(fwDir)) {
      Log("échec du chargement du firmware");
      return false;
    }
    dev.reset();
    if (!WaitFor(IsRuntime, 10000)) {
      Log("la clé n'est pas revenue après le firmware");
      return false;
    }
  }
  // 3. Firmware running.
  auto rt = FindAic(IsRuntime);
  if (!rt) {
    Log("clé introuvable");
    return false;
  }
  auto dev = OpenWinUsb(*rt, err);
  if (!dev) {
    Log(err);
    return false;
  }
  wifi_ = std::make_unique<aic::Wifi>(std::move(dev), [this](const std::string& s) { Log(s); });
  wifi_->onDeviceLost = [this] {
    if (onDeviceLost) onDeviceLost();
  };
  if (!wifi_->Start()) {
    wifi_.reset();
    return false;
  }
  ap_ = std::make_unique<net::AccessPoint>(*wifi_, loop_, [this](const std::string& s) { Log(s); });
  ip_ = std::make_unique<net::IpStack>(*ap_, [this](const std::string& s) { Log(s); });
  session_ = std::make_unique<drc::Session>(*ip_, *ap_, loop_, [this](const std::string& s) { Log(s); });
  video_ = std::make_unique<video::Streamer>(*session_);
  session_->onIdrRequest = [this] { video_->RequestIdr(); };
  session_->onDeviceInfo = [this](const drc::DeviceInfo& d) { SaveWake(d); };
  session_->sticks.SetFile(StoreDir() / L"sticks.txt", [this](const std::string& s) { Log(s); });

  ip_->onLease = [this](const net::MacAddr& mac, net::Ipv4 ip) {
    loop_.Post([this, mac, ip] {
      if (pairingMode_) return;
      StopSession();
      session_->Start(ip);
      video_->Start();
      if (onPadConnected) onPadConnected(mac);
    });
  };
  ap_->onDisconnected = [this](const net::MacAddr&) {
    if (session_->active()) {
      StopSession();
      if (onPadDisconnected) onPadDisconnected();
    }
  };
  ap_->onPairingResult = [this](const net::MacAddr& mac, bool ok) {
    if (ok) {
      pairing_ = pending_;
      pairing_.pad = mac;
      pairing_.valid = true;
      SavePairing();
      Log(std::format("appairage réussi avec {} (identifiants enregistrés)", net::MacStr(mac)));
    }
    if (onPairingDone) onPairingDone(ok);
  };
  session_->onTimeout = [this] {
    StopSession();
    if (onPadDisconnected) onPadDisconnected();
  };
  return true;
}

void Dongle::StopSession() {
  if (video_) video_->Stop();
  if (session_ && session_->active()) session_->Stop();
}

void Dongle::Close() {
  StopSession();
  if (ap_) ap_->Stop();
  video_.reset();
  session_.reset();
  ip_.reset();
  ap_.reset();
  if (wifi_) wifi_->Stop();
  wifi_.reset();
}

bool Dongle::StartPairing(const std::string& symbols) {
  if (!ap_) return false;
  pairingMode_ = true;
  StopSession();
  const auto& mac = wifi_->mac();
  pending_ = {};
  pending_.ssid = "WiiU" + Hex(mac.data(), 6);
  // Keep the existing PSK if we already have one for this dongle, so a second
  // GamePad can be paired without breaking the first one.
  if (pairing_.valid && pairing_.ssid == pending_.ssid)
    pending_.psk = pairing_.psk;
  else
    net::crypto::Random(pending_.psk.data(), 32);

  ap_->wpsConfig = {};
  ap_->wpsConfig.apMac = mac;
  ap_->wpsConfig.pin = symbols + "5678";
  ap_->wpsConfig.credSsid = pending_.ssid;
  ap_->wpsConfig.credKey = Hex(pending_.psk.data(), 32);
  ap_->wpsConfig.deviceName = pending_.ssid;
  net::ApSettings s;
  s.mode = net::ApSettings::Mode::Pairing;
  s.pin = ap_->wpsConfig.pin;
  return ap_->Start(s);
}

bool Dongle::StartNormal() {
  if (!ap_ || !pairing_.valid) return false;
  pairingMode_ = false;
  net::ApSettings s;
  s.mode = net::ApSettings::Mode::Normal;
  s.ssid = pairing_.ssid;
  s.psk = pairing_.psk;
  return ap_->Start(s);
}

}  // namespace core
