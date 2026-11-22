#pragma once
// AICSemi AIC8800D80 over USB: host <-> firmware message transport and the
// firmware boot sequence. Ported from the vendor's GPL Linux driver
// (aic_load_fw: aicwf_usb.c, aicbluetooth_cmds.c, aic_compat_8800d80.c).
//
// Wire format (bulk OUT), all little-endian:
//   u16 len_and_flags  (total length - 4, low 12 bits)
//   u8  type           (0x11 = config/command)
//   u8  0
//   u32 dummy
//   u16 msg_id, u16 dest_task, u16 src_task, u16 param_len, param[param_len]
// Replies (bulk IN) may be aggregated; each starts with u16 len, u8 type.
// Type 0x11 ("CFG_CMD_RSP") carries an E2A message:
//   u16 msg_id, u16 dest, u16 src, u16 param_len, u32 pattern, param[]
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace usb {
class WinUsbDevice;
}

namespace aic {

inline constexpr uint16_t kVid = 0xA69C;
inline constexpr uint16_t kPidStorage = 0x5723;  // ZeroCD mass-storage mode (UGREEN/Tenda variant)
inline constexpr uint16_t kPidStorageAlt = 0x5721;
inline constexpr uint16_t kPidD80 = 0x8D80;      // Wi-Fi, ROM bootloader
// Once the firmware runs, the chip re-enumerates under AIC's other vendor ID.
inline constexpr uint16_t kVidRuntime = 0x368B;
inline constexpr uint16_t kPidRuntimeD80 = 0x8D85;

// RivieraWaves message IDs: (task << 10) | index.
enum : uint16_t {
  TASK_MM = 0,
  TASK_DBG = 1,
  DRV_TASK_ID = 100,

  DBG_MEM_READ_REQ = (TASK_DBG << 10) | 0,
  DBG_MEM_READ_CFM,
  DBG_MEM_WRITE_REQ,
  DBG_MEM_WRITE_CFM,
  DBG_SET_MOD_FILTER_REQ,
  DBG_SET_MOD_FILTER_CFM,
  DBG_SET_SEV_FILTER_REQ,
  DBG_SET_SEV_FILTER_CFM,
  DBG_ERROR_IND,
  DBG_GET_SYS_STAT_REQ,
  DBG_GET_SYS_STAT_CFM,
  DBG_MEM_BLOCK_WRITE_REQ,
  DBG_MEM_BLOCK_WRITE_CFM,
  DBG_START_APP_REQ,
  DBG_START_APP_CFM,
  DBG_START_NPC_REQ,
  DBG_START_NPC_CFM,
  DBG_MEM_MASK_WRITE_REQ,
  DBG_MEM_MASK_WRITE_CFM,
};

enum : uint32_t { HOST_START_APP_AUTO = 1, HOST_START_APP_CUSTOM = 2, HOST_START_APP_REBOOT = 3 };

class Device {
 public:
  using Logger = std::function<void(const std::string&)>;
  Device(usb::WinUsbDevice& usb, Logger log);

  bool Open();  // locate bulk pipes, set pipe policies

  // Generic request/confirm. cfmId == 0: fire and forget.
  bool Send(uint16_t id, uint16_t destTask, const void* param, uint16_t paramLen, uint16_t cfmId,
            std::vector<uint8_t>* cfmParam = nullptr, uint32_t timeoutMs = 2000);

  bool MemRead(uint32_t addr, uint32_t* value);
  bool MemWrite(uint32_t addr, uint32_t value);
  bool MemMaskWrite(uint32_t addr, uint32_t mask, uint32_t value);
  bool BlockWrite(uint32_t addr, const void* data, uint32_t len);  // len <= 1024
  bool StartApp(uint32_t bootAddr, uint32_t bootType);
  bool Upload(uint32_t addr, const std::filesystem::path& file);

  // Full D80 bring-up from the ROM bootloader: chip id, firmware upload,
  // patch table, start. After this the device re-enumerates.
  bool BootFirmware(const std::filesystem::path& fwDir);

  uint8_t chipId() const { return chipId_; }
  uint32_t fwVersion() const { return fwVersion_; }

  // Unsolicited messages received while waiting for a confirm.
  std::function<void(uint16_t id, const uint8_t* param, uint16_t len)> onIndication;

 private:
  bool WaitConfirm(uint16_t cfmId, std::vector<uint8_t>* cfmParam, uint32_t timeoutMs);
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  usb::WinUsbDevice& usb_;
  Logger log_;
  uint8_t epOut_ = 0, epIn_ = 0;
  uint8_t chipId_ = 0;
  bool chipMcu_ = false;
  uint32_t fwVersion_ = 0;
  std::vector<uint8_t> rx_;
};

}  // namespace aic
