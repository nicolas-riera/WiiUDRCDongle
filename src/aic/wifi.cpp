#include "aic/wifi.h"

#include "usb/winusb_device.h"

#include <algorithm>
#include <cstring>
#include <format>

namespace aic {

using namespace lmac;

namespace {
void Put16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}
uint16_t Get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t Get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

constexpr int kRxQueued = 4;
constexpr uint32_t kRxBufSize = 64 * 1024;

void ToMacAddr(mac_addr& out, const MacAddr& in) { memcpy(out.array, in.data(), 6); }

// Per-rate TX power (dBm) from the vendor's aic_userconfig_8800d80.txt.
txpwr_lvl_conf_v3_t DefaultTxPower() {
  txpwr_lvl_conf_v3_t t{};
  t.enable = 1;
  const int8_t b11ag2g[12] = {18, 18, 18, 18, 18, 18, 18, 18, 16, 16, 15, 15};
  const int8_t n2g[10] = {18, 18, 18, 18, 16, 16, 15, 15, 14, 14};
  const int8_t ax2g[12] = {18, 18, 18, 18, 16, 16, 15, 15, 14, 14, 13, 13};
  const int8_t a5g[12] = {-128, -128, -128, -128, 18, 18, 18, 18, 16, 16, 15, 15};
  const int8_t n5g[10] = {18, 18, 18, 18, 16, 16, 15, 15, 14, 14};
  const int8_t ax5g[12] = {18, 18, 18, 18, 16, 16, 14, 14, 13, 13, 12, 12};
  memcpy(t.pwrlvl_11b_11ag_2g4, b11ag2g, 12);
  memcpy(t.pwrlvl_11n_11ac_2g4, n2g, 10);
  memcpy(t.pwrlvl_11ax_2g4, ax2g, 12);
  memcpy(t.pwrlvl_11a_5g, a5g, 12);
  memcpy(t.pwrlvl_11n_11ac_5g, n5g, 10);
  memcpy(t.pwrlvl_11ax_5g, ax5g, 12);
  return t;
}

mac_htcapability OurHtCap() {
  mac_htcapability h{};
  // LDPC | 20/40 | SGI20 | SGI40 | TX STBC | RX STBC(1)
  h.ht_capa_info = 0x0001 | 0x0002 | 0x0020 | 0x0040 | 0x0080 | 0x0100;
  h.a_mpdu_param = 3 | (7 << 2);  // 64K, 16 µs
  h.mcs_rate[0] = 0xff;           // MCS 0-7, 1 spatial stream
  h.mcs_rate[10] = 150;           // rx highest (le16)
  h.mcs_rate[12] = 0x01;          // TX MCS set defined
  return h;
}
}  // namespace

std::string MacToString(const MacAddr& m) {
  return std::format("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", m[0], m[1], m[2], m[3], m[4], m[5]);
}

Wifi::Wifi(std::unique_ptr<usb::WinUsbDevice> dev, Logger log) : usb_(std::move(dev)), log_(std::move(log)) {
  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

Wifi::~Wifi() {
  Stop();
  for (auto& s : txSlots_)
    if (s.ov.hEvent) CloseHandle(s.ov.hEvent);
  CloseHandle(stopEvent_);
}

// ------------------------------------------------------------------ lifecycle

bool Wifi::SetupPipes() {
  if (epIn_) return true;
  // Endpoints: first bulk OUT = data, second bulk OUT = messages, bulk IN.
  for (const auto& p : usb_->pipes()) {
    if (p.type != UsbdPipeTypeBulk) continue;
    if (p.address & 0x80) {
      if (!epIn_) epIn_ = p.address;
    } else if (!epData_) {
      epData_ = p.address;
    } else if (!epMsg_) {
      epMsg_ = p.address;
    }
  }
  if (!epIn_ || !epData_) {
    Log("endpoints introuvables");
    epIn_ = 0;
    return false;
  }
  if (!epMsg_) epMsg_ = epData_;
  usb_->SetPipePolicyBool(epData_, SHORT_PACKET_TERMINATE, true);
  usb_->SetPipePolicyBool(epMsg_, SHORT_PACKET_TERMINATE, true);
  usb_->SetPipePolicyBool(epIn_, ALLOW_PARTIAL_READS, true);
  return true;
}

bool Wifi::Start() {
  if (!SetupPipes()) return false;
  usb_->FlushPipe(epIn_);
  ResetEvent(stopEvent_);
  rxThread_ = std::thread(&Wifi::RxThread, this);
  if (!InitSequence()) {
    Stop();
    return false;
  }
  return true;
}

bool Wifi::Reboot() {
  // DBG_START_APP with HOST_START_APP_REBOOT: the chip resets after `delay` ms
  // and comes back through the ROM bootloader. No confirmation is waited for:
  // the device drops off the bus.
  if (!SetupPipes()) return false;
  const uint32_t prm[2] = {2000 /* delay ms */, 3 /* HOST_START_APP_REBOOT */};
  constexpr uint16_t kDbgStartAppReq = (TASK_DBG << 10) | 13;
  return Request(kDbgStartAppReq, TASK_DBG, prm, sizeof(prm), 0);
}

void Wifi::Stop() {
  DrainTx();
  if (!rxThread_.joinable()) return;
  SetEvent(stopEvent_);
  usb_->AbortPipe(epIn_);
  rxThread_.join();
}

bool Wifi::InitSequence() {
  // Mirrors rwnx_cfg80211_init() for PRODUCT_ID_AIC8800D81 (D80 after boot).
  mm_set_stack_start_req ss{1, 0, 1 << 5, 0};
  mm_set_stack_start_cfm ssc{};
  if (!Request(MM_SET_STACK_START_REQ, TASK_MM, ss, MM_SET_STACK_START_CFM, &ssc)) return false;
  has5g_ = ssc.is_5g_support != 0;

  mm_get_fw_version_cfm fv{};
  if (std::vector<uint8_t> raw; Request(MM_GET_FW_VERSION_REQ, TASK_MM, nullptr, 0, MM_GET_FW_VERSION_CFM, &raw)) {
    memcpy(&fv, raw.data(), std::min(raw.size(), sizeof(fv)));
    fwVersion_.assign(fv.fw_version, std::min<size_t>(fv.fw_version_len, sizeof(fv.fw_version)));
    while (!fwVersion_.empty() && (fwVersion_.back() == 0 || fwVersion_.back() == '\n')) fwVersion_.pop_back();
  }
  Log(std::format("firmware « {} », 5 GHz : {}", fwVersion_, has5g_ ? "oui" : "non"));

  // RF: TX power table, then calibration.
  txpwr_lvl_conf_v3_t pw = DefaultTxPower();
  if (!Request(MM_SET_TXPWR_IDX_LVL_REQ, TASK_MM, &pw, sizeof(pw), MM_SET_TXPWR_IDX_LVL_CFM)) return false;
  mm_set_rf_calib_req cal{};
  cal.cal_cfg_24g = 0x0f8f;
  cal.cal_cfg_5g = 0x0f0f;
  cal.param_alpha = 0x0c34c008;
  cal.bt_calib_param = 0x264203;
  mm_set_rf_calib_cfm calc{};
  if (!Request(MM_SET_RF_CALIB_REQ, TASK_MM, cal, MM_SET_RF_CALIB_CFM, &calc)) return false;

  mm_get_mac_addr_req mreq{1};
  mm_get_mac_addr_cfm mcfm{};
  if (!Request(MM_GET_MAC_ADDR_REQ, TASK_MM, mreq, MM_GET_MAC_ADDR_CFM, &mcfm)) return false;
  memcpy(mac_.data(), mcfm.mac_addr, 6);
  Log("adresse MAC : " + MacToString(mac_));

  if (!Request(MM_RESET_REQ, TASK_MM, nullptr, 0, MM_RESET_CFM)) return false;
  mm_version_cfm ver{};
  std::vector<uint8_t> raw;
  if (!Request(MM_VERSION_REQ, TASK_MM, nullptr, 0, MM_VERSION_CFM, &raw)) return false;
  memcpy(&ver, raw.data(), std::min(raw.size(), sizeof(ver)));
  Log(std::format("lmac 0x{:08X}, features 0x{:08X}, {} stations max, {} interfaces max", ver.version_lmac,
                  ver.features, ver.max_sta_nb, ver.max_vif_nb));

  me_config_req mc{};
  mc.ht_cap = OurHtCap();
  mc.ht_supp = true;
  mc.vht_supp = false;
  mc.he_supp = false;
  mc.tx_lft = 1000;  // RWNX_TX_LIFETIME_MS
  mc.phy_bw_max = PHY_CHNL_BW_40;
  mc.ps_on = false;
  if (!Request(ME_CONFIG_REQ, TASK_ME, &mc, sizeof(mc), ME_CONFIG_CFM)) return false;

  me_chan_config_req cc{};
  for (int ch = 1; ch <= 13; ++ch)
    cc.chan2G4[cc.chan2G4_cnt++] = {(uint16_t)(2407 + 5 * ch), PHY_BAND_2G4, 0, 20};
  const uint16_t ch5[] = {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
                          149, 153, 157, 161, 165};
  for (uint16_t ch : ch5) {
    uint8_t flags = (ch >= 52 && ch <= 144) ? (CHAN_RADAR | CHAN_NO_IR) : 0;
    cc.chan5G[cc.chan5G_cnt++] = {(uint16_t)(5000 + 5 * ch), PHY_BAND_5G, flags, 20};
  }
  if (!Request(ME_CHAN_CONFIG_REQ, TASK_ME, &cc, sizeof(cc), ME_CHAN_CONFIG_CFM)) return false;

  mm_start_req st{};
  st.uapsd_timeout = 300;
  st.lp_clk_accuracy = 20;
  if (!Request(MM_START_REQ, TASK_MM, &st, sizeof(st), MM_START_CFM)) return false;
  Log("radio initialisée");
  return true;
}

// ------------------------------------------------------------------ commands

bool Wifi::Request(uint16_t id, uint16_t task, const void* param, size_t len, uint16_t cfmId,
                   std::vector<uint8_t>* cfm, uint32_t timeoutMs) {
  std::lock_guard cmdLock(cmdMutex_);
  const uint32_t msgLen = 8 + (uint32_t)len;
  std::vector<uint8_t> buf(msgLen + 8, 0);
  Put16(&buf[0], (uint16_t)((msgLen + 4) & 0x0fff));
  buf[2] = USB_TYPE_CFG_CMD_RSP;
  Put16(&buf[8], id);
  Put16(&buf[10], task);
  Put16(&buf[12], DRV_TASK_ID);
  Put16(&buf[14], (uint16_t)len);
  if (len) memcpy(&buf[16], param, len);

  {
    std::lock_guard l(cfmMutex_);
    waitingCfm_ = cfmId;
    cfmArrived_ = false;
  }
  if (DWORD e = usb_->Write(epMsg_, buf.data(), (uint32_t)buf.size(), 2000)) {
    Log(std::format("commande 0x{:04X} : erreur USB {}", id, e));
    return false;
  }
  if (!cfmId) return true;
  std::unique_lock l(cfmMutex_);
  if (!cfmCv_.wait_for(l, std::chrono::milliseconds(timeoutMs), [&] { return cfmArrived_; })) {
    waitingCfm_ = 0;
    Log(std::format("commande 0x{:04X} : pas de confirmation", id));
    return false;
  }
  waitingCfm_ = 0;
  if (cfm) *cfm = std::move(cfmData_);
  return true;
}

bool Wifi::AddInterface(uint8_t type, const MacAddr& addr, uint8_t* vifIdx) {
  mm_add_if_req r{};
  r.type = type;
  ToMacAddr(r.addr, addr);
  mm_add_if_cfm c{};
  if (!Request(MM_ADD_IF_REQ, TASK_MM, r, MM_ADD_IF_CFM, &c)) return false;
  if (c.status) {
    Log(std::format("MM_ADD_IF refusé (statut {})", c.status));
    return false;
  }
  *vifIdx = c.inst_nbr;
  return true;
}

bool Wifi::RemoveInterface(uint8_t vifIdx) {
  mm_remove_if_req r{vifIdx};
  return Request(MM_REMOVE_IF_REQ, TASK_MM, &r, sizeof(r), MM_REMOVE_IF_CFM);
}

bool Wifi::UpdateBeacon(uint8_t vifIdx, const std::vector<uint8_t>& beacon) {
  if (beacon.size() > sizeof(apm_set_bcn_ie_req::bcn_ie)) return false;
  auto r = std::make_unique<apm_set_bcn_ie_req>();
  memset(r.get(), 0, sizeof(*r));
  r->vif_idx = vifIdx;
  r->bcn_ie_len = (uint16_t)beacon.size();
  memcpy(r->bcn_ie, beacon.data(), beacon.size());
  return Request(APM_SET_BEACON_IE_REQ, TASK_APM, r.get(), sizeof(*r), APM_SET_BEACON_IE_CFM);
}

bool Wifi::StartAp(uint8_t vifIdx, const ApConfig& cfg, apm_start_cfm* cfm) {
  if (!UpdateBeacon(vifIdx, cfg.beacon)) return false;
  apm_start_req r{};
  r.basic_rates.length = (uint8_t)std::min<size_t>(cfg.basicRates.size(), 12);
  memcpy(r.basic_rates.array, cfg.basicRates.data(), r.basic_rates.length);
  r.chan.freq = cfg.freq;
  r.chan.band = cfg.freq > 3000 ? PHY_BAND_5G : PHY_BAND_2G4;
  r.chan.tx_power = 20;
  r.center_freq1 = cfg.freq;
  r.ch_width = PHY_CHNL_BW_20;
  r.bcn_len = (uint16_t)cfg.beacon.size();
  r.tim_oft = cfg.timOffset;
  r.tim_len = cfg.timLen;
  r.bcn_int = cfg.beaconInterval;
  r.flags = CONTROL_PORT_HOST | (cfg.wpa2 ? WPA_WPA2_IN_USE : 0);
  // Network byte order (cfg80211 passes a __be16), like hostdesc.ethertype:
  // the firmware compares the two raw to let EAPOL through a closed port.
  r.ctrl_port_ethertype = 0x8E88;
  r.vif_idx = vifIdx;
  if (!Request(APM_START_REQ, TASK_APM, r, APM_START_CFM, cfm)) return false;
  if (cfm->status) {
    Log(std::format("APM_START refusé (statut {})", cfm->status));
    return false;
  }
  return true;
}

bool Wifi::StopAp(uint8_t vifIdx) {
  apm_stop_req r{vifIdx};
  return Request(APM_STOP_REQ, TASK_APM, &r, sizeof(r), APM_STOP_CFM);
}

bool Wifi::AddStation(uint8_t vifIdx, const StationParams& p, uint8_t* staIdx) {
  me_sta_add_req r{};
  ToMacAddr(r.mac_addr_, p.mac);
  r.rate_set.length = (uint8_t)std::min<size_t>(p.rates.size(), 12);
  memcpy(r.rate_set.array, p.rates.data(), r.rate_set.length);
  if (p.ht) {
    r.flags |= STA_HT_CAPA;
    r.ht_cap = p.htCap;
  }
  if (p.qos) r.flags |= STA_QOS_CAPA;
  r.aid = p.aid;
  r.uapsd_queues = p.uapsdQueues;
  r.max_sp_len = (uint8_t)(p.maxSp * 2);
  r.vif_idx = vifIdx;
  me_sta_add_cfm c{};
  if (!Request(ME_STA_ADD_REQ, TASK_ME, r, ME_STA_ADD_CFM, &c)) return false;
  if (c.status) {
    Log(std::format("ME_STA_ADD refusé (statut {})", c.status));
    return false;
  }
  *staIdx = c.sta_idx;
  return true;
}

bool Wifi::DelStation(uint8_t staIdx) {
  me_sta_del_req r{staIdx, false};
  return Request(ME_STA_DEL_REQ, TASK_ME, &r, sizeof(r), ME_STA_DEL_CFM);
}

bool Wifi::AddKey(uint8_t vifIdx, uint8_t staIdx, bool pairwise, const uint8_t* key, uint8_t keyLen, uint8_t keyIdx,
                  uint8_t cipher, uint8_t* hwKeyIdx) {
  mm_key_add_req r{};
  r.sta_idx = staIdx;
  if (staIdx == 0xFF) r.key_idx = keyIdx;
  r.pairwise = pairwise;
  r.inst_nbr = vifIdx;
  r.key.length = keyLen;
  memcpy(r.key.array, key, std::min<size_t>(keyLen, sizeof(r.key.array)));
  r.cipher_suite = cipher;
  if (pairwise) {
    dataSinceKey = 0;
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    std::lock_guard l(statMutex_);
    // (Statuses of the previous connection's frames will not come.)
    std::fill(std::begin(txSentUs_), std::end(txSentUs_), 0);
    txInFlight = 0;
    txDelayUs = 500;
    traceStartUs_ = t.QuadPart * 1000000 / f.QuadPart;
    traceBucket_ = -1;
    traceN_ = traceSum_ = traceMax_ = traceNack_ = 0;
  }
  mm_key_add_cfm c{};
  if (!Request(MM_KEY_ADD_REQ, TASK_MM, r, MM_KEY_ADD_CFM, &c)) return false;
  if (c.status) {
    Log(std::format("MM_KEY_ADD refusé (statut {})", c.status));
    return false;
  }
  if (hwKeyIdx) *hwKeyIdx = c.hw_key_idx;
  return true;
}

bool Wifi::DelKey(uint8_t hwKeyIdx) {
  mm_key_del_req r{hwKeyIdx};
  return Request(MM_KEY_DEL_REQ, TASK_MM, &r, sizeof(r), MM_KEY_DEL_CFM);
}

bool Wifi::SetControlPort(uint8_t staIdx, bool open) {
  me_set_control_port_req r{staIdx, open};
  return Request(ME_SET_CONTROL_PORT_REQ, TASK_ME, &r, sizeof(r), ME_SET_CONTROL_PORT_CFM);
}

// ------------------------------------------------------------------ TX

void Wifi::CompleteTx(TxSlot& s, DWORD waitMs) {
  if (!s.busy) return;
  if (WaitForSingleObject(s.ov.hEvent, waitMs) == WAIT_TIMEOUT) {
    Log("émission : transfert USB bloqué, annulé");
    usb_->AbortPipe(epData_);
  }
  uint32_t got = 0;
  DWORD e = usb_->GetResult(&s.ov, &got, true);
  s.busy = false;
  if (e) Log(std::format("émission : erreur USB {}", e));
  else usbTxBytes += s.buf.size();
}

void Wifi::DrainTx() {
  std::lock_guard l(txMutex_);
  for (auto& s : txSlots_) CompleteTx(s, 500);
}

bool Wifi::WriteData(const std::vector<uint8_t>& buf) {
  std::lock_guard l(txMutex_);
  TxSlot& s = txSlots_[txHead_];
  if (!s.ov.hEvent) s.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  CompleteTx(s, 1000);  // the oldest transfer, usually long done
  s.buf = buf;
  DWORD e = usb_->WriteAsync(epData_, s.buf.data(), (uint32_t)s.buf.size(), &s.ov);
  if (e && e != ERROR_IO_PENDING) {
    Log(std::format("émission : erreur USB {}", e));
    return false;
  }
  s.busy = true;
  txHead_ = (txHead_ + 1) % kTxSlots;
  return true;
}

static std::vector<uint8_t> BuildTx(const hostdesc& d, const uint8_t* payload, size_t len) {
  size_t total = 4 + sizeof(hostdesc) + len;
  total = (total + 3) & ~size_t(3);
  std::vector<uint8_t> buf(total, 0);
  buf[0] = (uint8_t)total;
  buf[1] = (uint8_t)((total >> 8) & 0x0f);
  buf[2] = 0x01;  // data
  memcpy(&buf[4], &d, sizeof(d));
  memcpy(&buf[4 + sizeof(d)], payload, len);
  return buf;
}

namespace {
// The descriptor's `ac` field selects the hardware TX queue (rwnx_tid2hwq):
// BK 0, BE 1, VI 2, VO 3. Management frames go on VO.
uint8_t HwQueue(uint8_t tid) {
  static const uint8_t kTid2Hwq[8] = {1, 0, 0, 1, 2, 2, 3, 3};
  return tid < 8 ? kTid2Hwq[tid] : 3;
}
}  // namespace

bool Wifi::SendMgmt(uint8_t vifIdx, uint8_t staIdx, const uint8_t* frame, size_t len, bool wantStatus) {
  hostdesc d{};
  d.packet_len = (uint16_t)len;
  d.vif_idx = vifIdx;
  d.staid = staIdx;
  d.tid = 0xFF;
  d.ac = HwQueue(0xFF);
  d.flags = TXU_CNTRL_MGMT | TXU_CNTRL_MGMT_NO_CCK;
  // Action (0xd0), assoc resp (0x10), reassoc resp (0x30) are confirmed in the
  // vendor driver; the firmware may expect that.
  uint8_t fc = len ? frame[0] : 0;
  if (wantStatus || fc == 0xd0 || fc == 0x10 || fc == 0x30)
    d.status_desc_addr = (1u << 31) | (txStatusIdx_++ & 0xff);
  return WriteData(BuildTx(d, frame, len));
}

bool Wifi::SendData(uint8_t vifIdx, uint8_t staIdx, uint8_t tid, const MacAddr& dst, const MacAddr& src,
                    uint16_t ethertype, const uint8_t* payload, size_t len, bool wantStatus) {
  hostdesc d{};
  d.packet_len = (uint16_t)len;
  ToMacAddr(d.eth_dest_addr, dst);
  ToMacAddr(d.eth_src_addr, src);
  d.ethertype = (uint16_t)((ethertype >> 8) | (ethertype << 8));  // network order, as in skb
  d.tid = tid;
  d.ac = HwQueue(tid);
  d.vif_idx = vifIdx;
  d.staid = staIdx;
  if (staIdx != 0xFF && ethertype != 0x888E) ++dataSinceKey;
  int every = statusSampleEvery;
  bool sample = every > 0 && (dataFrames_++ % (uint32_t)every) == 0;
  if (wantStatus || statusAllData || sample || ethertype == 0x888E) {
    uint32_t idx = txStatusIdx_++ & 0xff;
    d.status_desc_addr = (1u << 31) | idx;
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    std::lock_guard l(statMutex_);
    if (!txSentUs_[idx]) ++txInFlight;  // (else that frame's status never came)
    txSentUs_[idx] = t.QuadPart * 1000000 / f.QuadPart;
  }
  return WriteData(BuildTx(d, payload, len));
}

// ------------------------------------------------------------------ RX

void Wifi::RxThread() {
  SetThreadDescription(GetCurrentThread(), L"aic-rx");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);  // (TX statuses, TSF, input: timing)
  struct Slot {
    OVERLAPPED ov{};
    std::vector<uint8_t> buf = std::vector<uint8_t>(kRxBufSize);
  };
  std::vector<Slot> slots(kRxQueued);
  for (auto& s : slots) {
    s.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    usb_->ReadAsync(epIn_, s.buf.data(), kRxBufSize, &s.ov);
  }
  int head = 0;
  bool lost = false;
  for (;;) {
    HANDLE waits[2] = {stopEvent_, slots[head].ov.hEvent};
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (w == WAIT_OBJECT_0) break;
    uint32_t got = 0;
    DWORD e = usb_->GetResult(&slots[head].ov, &got, false);
    if (e == 0 && got) {
      usbRxBytes += got;
      ParseTransfer(slots[head].buf.data(), got);
    } else if (e && e != ERROR_OPERATION_ABORTED) {
      Log(std::format("réception : erreur USB {}", e));
      if (e == ERROR_BAD_COMMAND || e == ERROR_DEVICE_NOT_CONNECTED || e == ERROR_GEN_FAILURE ||
          e == ERROR_NO_SUCH_DEVICE) {
        lost = true;
        break;
      }
    }
    usb_->ReadAsync(epIn_, slots[head].buf.data(), kRxBufSize, &slots[head].ov);
    head = (head + 1) % kRxQueued;
  }
  usb_->AbortPipe(epIn_);
  for (auto& s : slots) {
    uint32_t got;
    usb_->GetResult(&s.ov, &got, true);
    CloseHandle(s.ov.hEvent);
  }
  if (lost && onDeviceLost) onDeviceLost();
}

void Wifi::ParseTransfer(const uint8_t* p, size_t n) {
  // A packet may span the end of one transfer and the start of the next.
  std::vector<uint8_t> joined;
  if (!carry_.empty()) {
    joined.reserve(carry_.size() + n);
    joined.assign(carry_.begin(), carry_.end());
    joined.insert(joined.end(), p, p + n);
    carry_.clear();
    p = joined.data();
    n = joined.size();
  }
  size_t off = 0;
  while (off + 4 <= n) {
    const uint8_t* q = p + off;
    uint16_t len = Get16(q);
    if (!len) break;
    uint8_t type = q[2];
    size_t total = (type & USB_TYPE_CFG) ? ((len + 3u) & ~3u) + 4 : len + kRxHeaderLen;
    if (off + total > n) {
      if (total < 64 * 1024) carry_.assign(q, p + n);
      return;
    }
    if (type & USB_TYPE_CFG) {
      switch (type & 0x7f) {
        case USB_TYPE_CFG_CMD_RSP:
          HandleMessage(q + 4, len);
          break;
        case USB_TYPE_CFG_DATA_CFM:
          if (len >= 8) {
            {
              LARGE_INTEGER t, f;
              QueryPerformanceCounter(&t);
              QueryPerformanceFrequency(&f);
              int64_t now = t.QuadPart * 1000000 / f.QuadPart;
              std::lock_guard l(statMutex_);
              uint32_t st = Get32(q + 4);
              ++txStatusHist_[st];
              int64_t& sent = txSentUs_[Get32(q + 8) & 0xff];
              if (sent) {
                uint64_t us = (uint64_t)std::max<int64_t>(0, now - sent);
                --txInFlight;
                txDelayUs = (int)((txDelayUs * 7 + (int64_t)std::min<uint64_t>(us, 1000000)) / 8);
                for (TxLatency* t : {&txLat_, &txLatAll_}) {
                  ++t->count;
                  t->sumUs += us;
                  t->maxUs = std::max(t->maxUs, us);
                  if (!(st & 0x8)) ++t->notAcked;
                }
                if (traceStartUs_ && now - traceStartUs_ < 8'000'000) {
                  int b = (int)((now - traceStartUs_) / 100'000);
                  if (b != traceBucket_ && traceBucket_ >= 0 && traceN_)
                    Log(std::format("tx trace +{:.1f} s: {} frames, delay avg {} max {} us, {} not acked",
                                    traceBucket_ / 10.0, traceN_, traceSum_ / traceN_, traceMax_, traceNack_));
                  if (b != traceBucket_) traceBucket_ = b, traceN_ = traceSum_ = traceMax_ = traceNack_ = 0;
                  ++traceN_;
                  traceSum_ += us;
                  traceMax_ = std::max<uint64_t>(traceMax_, us);
                  if (!(st & 0x8)) ++traceNack_;
                }
                sent = 0;
              }
            }
            if (onTxStatus) onTxStatus(Get32(q + 8), Get32(q + 4));
          }
          break;
        case USB_TYPE_CFG_PRINT:
          Log("fw: " + std::string((const char*)q + 4, strnlen((const char*)q + 4, len)));
          break;
      }
    } else {
      HandleData(q, total);
    }
    off += total;
  }
}

void Wifi::HandleMessage(const uint8_t* m, size_t n) {
  if (n < 12) return;
  uint16_t id = Get16(m), plen = Get16(m + 6);
  const uint8_t* prm = m + 12;
  plen = (uint16_t)std::min<size_t>(plen, n - 12);
  {
    std::lock_guard l(cfmMutex_);
    if (waitingCfm_ && id == waitingCfm_ && !cfmArrived_) {
      cfmData_.assign(prm, prm + plen);
      cfmArrived_ = true;
      cfmCv_.notify_all();
      return;
    }
  }
  if (onIndication) onIndication(id, prm, plen);
}

void Wifi::HandleData(const uint8_t* p, size_t n) {
  if (n < kRxHeaderLen) return;
  RxFrame f{};
  f.len = Get16(p + kRxOffLen);
  if (kRxHeaderLen + f.len > n) return;
  f.data = p + kRxHeaderLen;
  f.tsf = Get32(p + kRxOffTsfLo) | ((uint64_t)Get32(p + kRxOffTsfHi) << 32);
  f.rssi = (int8_t)p[kRxOffVect1 + 2];
  uint32_t status = Get32(p + kRxOffStatus);
  f.decrStatus = (uint8_t)((status >> 2) & 7);
  f.freq = Get16(p + kRxOffPhyInfo + 2);
  uint32_t flags = Get32(p + kRxOffFlags);
  f.isMpdu = (flags >> 1) & 1;
  f.vif = (uint8_t)(flags >> 8);
  f.sta = (uint8_t)(flags >> 16);
  if (onFrame) onFrame(f);
}

}  // namespace aic

namespace aic {

bool Wifi::SetFixedRate(uint8_t staIdx, uint16_t rateCfg) {
  // struct me_rc_set_rate_req { u8 sta_idx; u16 fixed_rate_cfg; } (natural alignment).
  uint8_t req[4] = {staIdx, 0, (uint8_t)rateCfg, (uint8_t)(rateCfg >> 8)};
  return Request(0x1410, TASK_ME, req, sizeof(req), 0);
}

bool Wifi::RateInfo(uint8_t staIdx, std::string* rate, int* successPct) {
  // ME_RC_STATS_REQ / CFM (firmware rate control). Layout of the confirmation
  // (natural alignment): sta_idx u8, no_samples u16 @2, ampdu_len u16 @4,
  // ampdu_packets u16 @6, avg_ampdu_len u32 @8, sw_retry_step u8 @12,
  // sample_wait u8 @13, retry_step_idx u16[4] @14, rate_stats[11] @22 (12
  // bytes each: attempts, success, probability, rate_config, ...).
  uint8_t req[4] = {staIdx};
  std::vector<uint8_t> buf;
  if (!Request(0x140E, TASK_ME, req, 1, 0x140F, &buf) || buf.size() < 22 + 12 * 11) return false;
  int step = Get16(buf.data() + 14);
  if (step < 0 || step > 10) return false;
  const uint8_t* rs = buf.data() + 22 + 12 * step;
  uint16_t prob = Get16(rs + 4), cfg = Get16(rs + 6);
  int mcs = cfg & 0x7f, bw = (cfg >> 7) & 3, sgi = (cfg >> 9) & 1, fmt = (cfg >> 11) & 7;
  static const char* kFmt[] = {"legacy", "legacy-dup", "HT", "HT-GF", "VHT", "HE", "HE-MU", "HE-ER"};
  static const int kLegacy[] = {1, 2, 5, 11, 6, 9, 12, 18, 24, 36, 48, 54};
  if (fmt <= 1)
    *rate = std::format("{} {} Mbit/s", kFmt[fmt], mcs < 12 ? kLegacy[mcs] : -1);
  else
    *rate = std::format("{} MCS{} {}MHz{}", kFmt[fmt], mcs, 20 << bw, sgi ? " SGI" : "");
  *successPct = prob * 100 / 0xffff;
  // Aggregation over the rate control's sample window (diagnostics).
  *rate += std::format(", A-MPDU: {} of {} B, avg 0x{:x}", Get16(buf.data() + 6), Get16(buf.data() + 4),
                       Get16(buf.data() + 8) | (uint32_t)Get16(buf.data() + 10) << 16);
  return true;
}

}  // namespace aic
