#include "aic/aic_usb.h"

#include "usb/winusb_device.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>

namespace aic {

namespace {
void Put16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}
void Put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}
uint16_t Get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t Get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

constexpr uint8_t kTypeCfgCmdRsp = 0x11;
constexpr uint32_t kRxHwHeaderLen = 60;  // RX_HWHRD_LEN, data frames only
constexpr uint32_t kRxBufSize = 32 * 1024;

// D80 U02/U03 memory map (aic_compat_8800d80.h).
constexpr uint32_t kChipIdReg = 0x40500000;
constexpr uint32_t kFmacFwAddrU01 = 0x100000;
constexpr uint32_t kFmacFwAddrU02 = 0x120000;
constexpr uint8_t kChipRevU01 = 0x1, kChipRevU02 = 0x3, kChipRevU03 = 0x7;

// Patch table applied to the firmware config block (patch_tbl_d80, USE_5G).
constexpr uint32_t kPatchTblD80[][2] = {
    {0x00b4, 0xf3010001},  // band config, 5 GHz enabled
    {0x0170, 0x0001000A},  // rx aggregation counter
};
constexpr uint32_t kPatchMagic1 = 0x48435450;  // "PTCH"
constexpr uint32_t kPatchMagic2 = 0x50544348;  // "HCTP"
// aic_patch_t field offsets
constexpr uint32_t kOffMagic1 = 0, kOffPairStart = 4, kOffMagic2 = 8, kOffPairCount = 12, kOffBlockSize = 48;
}  // namespace

Device::Device(usb::WinUsbDevice& usb, Logger log) : usb_(usb), log_(std::move(log)), rx_(kRxBufSize) {}

bool Device::Open() {
  epOut_ = usb_.FindPipe(false, UsbdPipeTypeBulk);
  epIn_ = usb_.FindPipe(true, UsbdPipeTypeBulk);
  if (!epOut_ || !epIn_) {
    Log("endpoints bulk introuvables");
    return false;
  }
  // Linux sets URB_ZERO_PACKET on command URBs.
  usb_.SetPipePolicyBool(epOut_, SHORT_PACKET_TERMINATE, true);
  usb_.SetPipePolicyBool(epIn_, ALLOW_PARTIAL_READS, true);
  usb_.FlushPipe(epIn_);
  return true;
}

bool Device::Send(uint16_t id, uint16_t destTask, const void* param, uint16_t paramLen, uint16_t cfmId,
                  std::vector<uint8_t>* cfmParam, uint32_t timeoutMs) {
  const uint32_t msgLen = 8 + paramLen;  // lmac_msg header + params
  std::vector<uint8_t> buf(msgLen + 8, 0);
  Put16(&buf[0], (uint16_t)((msgLen + 4) & 0x0fff));
  buf[2] = kTypeCfgCmdRsp;
  // buf[4..7]: dummy word
  Put16(&buf[8], id);
  Put16(&buf[10], destTask);
  Put16(&buf[12], DRV_TASK_ID);
  Put16(&buf[14], paramLen);
  if (paramLen) std::memcpy(&buf[16], param, paramLen);

  if (DWORD e = usb_.Write(epOut_, buf.data(), (uint32_t)buf.size(), 5000)) {
    Log(std::format("envoi msg 0x{:04X} : erreur USB {}", id, e));
    return false;
  }
  if (!cfmId) return true;
  return WaitConfirm(cfmId, cfmParam, timeoutMs);
}

bool Device::WaitConfirm(uint16_t cfmId, std::vector<uint8_t>* cfmParam, uint32_t timeoutMs) {
  using clock = std::chrono::steady_clock;
  const auto deadline = clock::now() + std::chrono::milliseconds(timeoutMs);
  for (;;) {
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
    if (left <= 0) break;
    uint32_t got = 0;
    DWORD e = usb_.Read(epIn_, rx_.data(), (uint32_t)rx_.size(), &got, (uint32_t)left);
    if (e == ERROR_TIMEOUT) break;
    if (e) {
      Log(std::format("lecture USB : erreur {}", e));
      return false;
    }
    // Walk the (possibly aggregated) transfer.
    uint32_t off = 0;
    bool found = false;
    while (off + 4 <= got) {
      const uint8_t* p = &rx_[off];
      uint16_t pktLen = Get16(p);
      if (!pktLen) break;
      uint8_t type = p[2];
      if ((type & 0x10) == 0x10) {  // config frame
        if ((type & 0x7f) == kTypeCfgCmdRsp && off + 4 + 12 <= got) {
          const uint8_t* m = p + 4;
          uint16_t id = Get16(m), plen = Get16(m + 6);
          const uint8_t* prm = m + 12;
          plen = (uint16_t)std::min<uint32_t>(plen, got - (uint32_t)(prm - rx_.data()));
          if (id == cfmId && !found) {
            found = true;
            if (cfmParam) cfmParam->assign(prm, prm + plen);
          } else if (onIndication) {
            onIndication(id, prm, plen);
          } else {
            Log(std::format("message non attendu 0x{:04X} ({} octets)", id, plen));
          }
        }
        off += ((pktLen + 3) & ~3u) + 4;
      } else {  // data frame: skip
        off += (pktLen + kRxHwHeaderLen + 3) & ~3u;
      }
    }
    if (found) return true;
  }
  Log(std::format("pas de confirmation 0x{:04X}", cfmId));
  return false;
}

bool Device::MemRead(uint32_t addr, uint32_t* value) {
  uint8_t prm[4];
  Put32(prm, addr);
  std::vector<uint8_t> cfm;
  if (!Send(DBG_MEM_READ_REQ, TASK_DBG, prm, sizeof(prm), DBG_MEM_READ_CFM, &cfm)) return false;
  if (cfm.size() < 8) return false;
  *value = Get32(&cfm[4]);
  return true;
}

bool Device::MemWrite(uint32_t addr, uint32_t value) {
  uint8_t prm[8];
  Put32(prm, addr);
  Put32(prm + 4, value);
  return Send(DBG_MEM_WRITE_REQ, TASK_DBG, prm, sizeof(prm), DBG_MEM_WRITE_CFM);
}

bool Device::MemMaskWrite(uint32_t addr, uint32_t mask, uint32_t value) {
  uint8_t prm[12];
  Put32(prm, addr);
  Put32(prm + 4, mask);
  Put32(prm + 8, value);
  return Send(DBG_MEM_MASK_WRITE_REQ, TASK_DBG, prm, sizeof(prm), DBG_MEM_MASK_WRITE_CFM);
}

bool Device::BlockWrite(uint32_t addr, const void* data, uint32_t len) {
  if (len > 1024) return false;
  // struct dbg_mem_block_write_req is always sent whole (8 + 1024 bytes).
  uint8_t prm[8 + 1024]{};
  Put32(prm, addr);
  Put32(prm + 4, len);
  std::memcpy(prm + 8, data, len);
  return Send(DBG_MEM_BLOCK_WRITE_REQ, TASK_DBG, prm, sizeof(prm), DBG_MEM_BLOCK_WRITE_CFM);
}

bool Device::StartApp(uint32_t bootAddr, uint32_t bootType) {
  uint8_t prm[8];
  Put32(prm, bootAddr);
  Put32(prm + 4, bootType);
  return Send(DBG_START_APP_REQ, TASK_DBG, prm, sizeof(prm), 0);
}

bool Device::Upload(uint32_t addr, const std::filesystem::path& file) {
  std::ifstream f(file, std::ios::binary);
  if (!f) {
    Log("firmware introuvable : " + file.string());
    return false;
  }
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), {});
  Log(std::format("envoi de {} ({} octets) à 0x{:08X}", file.filename().string(), data.size(), addr));
  for (size_t i = 0; i < data.size(); i += 1024) {
    uint32_t n = (uint32_t)std::min<size_t>(1024, data.size() - i);
    if (!BlockWrite(addr + (uint32_t)i, &data[i], n)) {
      Log(std::format("échec de l'écriture à 0x{:08X}", addr + i));
      return false;
    }
  }
  return true;
}

bool Device::BootFirmware(const std::filesystem::path& fwDir) {
  // system_config_8800d80
  uint32_t v = 0;
  if (!MemRead(kChipIdReg, &v)) return false;
  chipId_ = (uint8_t)(v >> 16);
  chipMcu_ = ((v >> 25) & 1) == 0;
  Log(std::format("chip_id=0x{:02X} mcu={} (reg 0x{:08X})", chipId_, chipMcu_, v));

  if ((chipId_ & 0xC0) == 0xC0) {
    Log("variante « H » de la puce : il faut fmacfw_8800d80_h_u02.bin, absent");
    return false;
  }
  const bool u01 = chipId_ == kChipRevU01;
  if (!u01 && chipId_ != kChipRevU02 && chipId_ != kChipRevU03) Log("révision de puce inattendue, on tente U02");
  const uint32_t fwAddr = u01 ? kFmacFwAddrU01 : kFmacFwAddrU02;
  const char* fwName = u01 ? "fmacfw_8800d80.bin" : "fmacfw_8800d80_u02.bin";

  if (!Upload(fwAddr, fwDir / fwName)) return false;

  // aicwf_patch_config_8800d80
  const uint32_t rdPatchAddr = fwAddr + 0x0198;
  uint32_t configBase = 0, patchStrBase = 0;
  if (!MemRead(rdPatchAddr, &configBase) || !MemRead(rdPatchAddr + 8, &patchStrBase)) return false;
  if (!MemRead(fwAddr + 0x01C, &fwVersion_)) return false;
  Log(std::format("config_base=0x{:08X} patch_str_base=0x{:08X} version fw=0x{:08X}", configBase, patchStrBase,
                  fwVersion_));
  uint32_t start = 0x001D7000;
  if (fwVersion_ > 0x06090100 && !MemRead(rdPatchAddr + 12, &start)) return false;

  constexpr uint32_t n = (uint32_t)std::size(kPatchTblD80);
  if (!MemWrite(patchStrBase + kOffMagic1, kPatchMagic1) || !MemWrite(patchStrBase + kOffMagic2, kPatchMagic2) ||
      !MemWrite(patchStrBase + kOffPairStart, start) || !MemWrite(patchStrBase + kOffPairCount, n))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    if (!MemWrite(start + 8 * i, kPatchTblD80[i][0] + configBase) || !MemWrite(start + 8 * i + 4, kPatchTblD80[i][1]))
      return false;
  }
  for (uint32_t k = 0; k < 4; ++k)
    if (!MemWrite(patchStrBase + kOffBlockSize + 4 * k, 0)) return false;

  Log(std::format("démarrage du firmware à 0x{:08X}", fwAddr));
  return StartApp(fwAddr, HOST_START_APP_AUTO);
}

}  // namespace aic
