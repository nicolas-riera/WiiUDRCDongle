#pragma once
// AIC8800D80 fullmac driver (firmware running, USB 368b:8d85).
//
// One background thread keeps a few overlapped bulk-IN reads queued and
// blocks on them: no polling, ~0% CPU while the radio is quiet. Everything
// received (802.11 frames with their RX descriptor, firmware messages, TX
// confirmations) is dispatched from that thread.
//
// Commands are request/confirm, one at a time, sent on the dedicated message
// endpoint. Frames go out on the data endpoint.
#include "aic/lmac.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace usb {
class WinUsbDevice;
}

namespace aic {

using MacAddr = std::array<uint8_t, 6>;

struct RxFrame {
  const uint8_t* data;  // 802.11 frame (header included; CCMP header kept if it was encrypted)
  size_t len;
  uint64_t tsf;         // MAC TSF of the reception (µs)
  int8_t rssi;          // dBm
  uint16_t freq;        // MHz
  uint8_t vif, sta;     // 0xFF if unknown
  bool isMpdu;          // management frame forwarded to the host
  uint8_t decrStatus;   // lmac::RX_DECR_*
};

struct ApConfig {
  uint16_t freq = 5180;  // channel 36
  uint16_t beaconInterval = 100;
  bool wpa2 = false;
  std::vector<uint8_t> beacon;  // full beacon frame: header + fixed fields + IEs
  uint16_t timOffset = 0;       // offset of the TIM IE in `beacon`
  uint8_t timLen = 0;           // TIM IE total length (2 + payload)
  std::vector<uint8_t> basicRates;  // e.g. {0x8c, 0x98, 0xb0}
};

struct StationParams {
  MacAddr mac{};
  uint16_t aid = 1;
  std::vector<uint8_t> rates;   // supported rates IE content
  bool qos = false;
  bool ht = false;
  lmac::mac_htcapability htCap{};
  uint8_t uapsdQueues = 0, maxSp = 0;
};

class Wifi {
 public:
  using Logger = std::function<void(const std::string&)>;

  Wifi(std::unique_ptr<usb::WinUsbDevice> dev, Logger log);
  ~Wifi();
  Wifi(const Wifi&) = delete;
  Wifi& operator=(const Wifi&) = delete;

  // Starts the RX thread and runs the firmware init sequence.
  bool Start();
  void Stop();
  // Asks the running firmware to reset the chip (back to the ROM bootloader).
  // Used when a previous process left the firmware in an unknown state.
  bool Reboot();

  const MacAddr& mac() const { return mac_; }
  const std::string& firmwareVersion() const { return fwVersion_; }
  bool has5GHz() const { return has5g_; }

  // Generic request/confirm. cfmId == 0: no confirmation expected.
  bool Request(uint16_t id, uint16_t task, const void* param, size_t len, uint16_t cfmId,
               std::vector<uint8_t>* cfm = nullptr, uint32_t timeoutMs = 3000);
  template <class Req, class Cfm>
  bool Request(uint16_t id, uint16_t task, const Req& req, uint16_t cfmId, Cfm* cfm) {
    std::vector<uint8_t> buf;
    if (!Request(id, task, &req, sizeof(req), cfmId, &buf)) return false;
    if (cfm) {
      *cfm = {};
      memcpy(cfm, buf.data(), std::min(buf.size(), sizeof(Cfm)));
    }
    return true;
  }

  // Interfaces / AP
  bool AddInterface(uint8_t type, const MacAddr& addr, uint8_t* vifIdx);
  bool RemoveInterface(uint8_t vifIdx);
  bool StartAp(uint8_t vifIdx, const ApConfig& cfg, lmac::apm_start_cfm* cfm);
  bool UpdateBeacon(uint8_t vifIdx, const std::vector<uint8_t>& beacon);
  bool StopAp(uint8_t vifIdx);

  // Stations / keys
  bool AddStation(uint8_t vifIdx, const StationParams& p, uint8_t* staIdx);
  bool DelStation(uint8_t staIdx);
  bool AddKey(uint8_t vifIdx, uint8_t staIdx, bool pairwise, const uint8_t* key, uint8_t keyLen,
              uint8_t keyIdx, uint8_t cipher, uint8_t* hwKeyIdx);
  bool DelKey(uint8_t hwKeyIdx);
  bool SetControlPort(uint8_t staIdx, bool open);

  // TX. Management frames are complete 802.11 frames. Data frames are given as
  // an Ethernet-like payload (no 802.11/LLC header): the firmware encapsulates.
  bool SendMgmt(uint8_t vifIdx, uint8_t staIdx, const uint8_t* frame, size_t len, bool wantStatus = false);
  bool SendData(uint8_t vifIdx, uint8_t staIdx, uint8_t tid, const MacAddr& dst, const MacAddr& src,
                uint16_t ethertype, const uint8_t* payload, size_t len, bool wantStatus = false);

  // Callbacks (called from the RX thread).
  std::function<void(const RxFrame&)> onFrame;
  std::function<void(uint16_t id, const uint8_t* param, size_t len)> onIndication;
  std::function<void(uint32_t hostIdx, uint32_t status)> onTxStatus;
  // The dongle stopped answering (unplugged, or reset and back in storage
  // mode): the RX thread has ended. Set before Start.
  std::function<void()> onDeviceLost;

  // Diagnostics: ask a TX status for every data frame and count the statuses.
  std::atomic<bool> statusAllData{false};
  // Diagnostics: ask a TX status for one data frame out of N (0 = off) and
  // measure the time from the USB write to the firmware's confirmation (air
  // transmission done or given up).
  std::atomic<int> statusSampleEvery{0};
  struct TxLatency {
    uint64_t count = 0, sumUs = 0, maxUs = 0, notAcked = 0;
  };
  TxLatency TakeTxLatency() {
    std::lock_guard l(statMutex_);
    TxLatency r = txLat_;
    txLat_ = {};
    return r;
  }
  TxLatency TxLatencyTotal() {  // cumulative, never reset
    std::lock_guard l(statMutex_);
    return txLatAll_;
  }
  std::atomic<uint64_t> usbTxBytes{0}, usbRxBytes{0};  // bulk data, cumulative
  // Unicast data frames handed to the firmware since the last pairwise key
  // install (each one takes a CCMP packet number), for the stall diagnosis.
  std::atomic<uint64_t> dataSinceKey{0};
  // Data frames handed to the firmware with a status requested and not
  // confirmed yet (transmission backlog), and the recent per-frame TX delay
  // (EWMA, µs, from USB write to confirmation).
  std::atomic<int> txInFlight{0};
  std::atomic<int> txDelayUs{500};
  // Diagnostics: TX latency per 100 ms for the first 8 s after a key install.
  int64_t traceStartUs_ = 0;
  int traceBucket_ = -1;
  uint64_t traceN_ = 0, traceSum_ = 0, traceMax_ = 0, traceNack_ = 0;
  // Rate control statistics of a station: current rate (text) and success
  // probability of that rate (0-100). False if the firmware did not answer.
  bool RateInfo(uint8_t staIdx, std::string* rate, int* successPct);
  // ME_RC_SET_RATE_REQ: fixed TX rate for a station (rwnx rate_ctrl_info low
  // 16 bits: mcs:7, bw:2, gi:2, format:3), 0xFFFF = back to rate control.
  bool SetFixedRate(uint8_t staIdx, uint16_t rateCfg);

  std::map<uint32_t, uint64_t> TxStatusHistogram() {
    std::lock_guard l(statMutex_);
    return txStatusHist_;
  }

 private:
  bool SetupPipes();
  bool InitSequence();
  void RxThread();
  void ParseTransfer(const uint8_t* p, size_t n);
  void HandleMessage(const uint8_t* m, size_t n);
  void HandleData(const uint8_t* p, size_t n);
  bool WriteData(const std::vector<uint8_t>& buf);
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  std::mutex statMutex_;
  std::map<uint32_t, uint64_t> txStatusHist_;
  TxLatency txLat_, txLatAll_;
  std::array<int64_t, 256> txSentUs_{};
  std::atomic<uint32_t> dataFrames_{0};
  std::unique_ptr<usb::WinUsbDevice> usb_;
  Logger log_;
  uint8_t epData_ = 0, epMsg_ = 0, epIn_ = 0;

  std::thread rxThread_;
  HANDLE stopEvent_ = nullptr;
  std::vector<uint8_t> carry_;  // partial packet spanning two USB transfers

  std::mutex cmdMutex_;  // serializes requests
  std::mutex cfmMutex_;
  std::condition_variable cfmCv_;
  uint16_t waitingCfm_ = 0;
  bool cfmArrived_ = false;
  std::vector<uint8_t> cfmData_;

  std::mutex txMutex_;
  // Data writes are queued (up to kTxSlots in flight) instead of waiting for
  // each one: a synchronous write took ~0.5 ms, which capped the video at
  // ~30 KB per frame period (2026-11-22). Two in flight: 16 sent bursts the
  // dongle could not keep up with.
  static constexpr int kTxSlots = 2;
  struct TxSlot {
    OVERLAPPED ov{};
    std::vector<uint8_t> buf;
    bool busy = false;
  };
  std::array<TxSlot, kTxSlots> txSlots_{};
  int txHead_ = 0;
  void CompleteTx(TxSlot& s, DWORD waitMs);  // txMutex_ held
  void DrainTx();
  std::atomic<uint32_t> txStatusIdx_{0};

  MacAddr mac_{};
  std::string fwVersion_;
  bool has5g_ = false;
};

std::string MacToString(const MacAddr& m);

}  // namespace aic
