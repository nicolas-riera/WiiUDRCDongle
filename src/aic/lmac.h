#pragma once
// RivieraWaves / AIC8800 fullmac firmware API (subset), mirrored from the
// vendor's GPL Linux driver (aic8800_fdrv/lmac_msg.h, lmac_mac.h,
// ipc_shared.h). Layouts use natural C alignment exactly like the original
// (little-endian, u32 aligned on 4); sizes are checked with static_assert.
#include <cstddef>
#include <cstdint>

namespace aic::lmac {

// ---------------------------------------------------------------- tasks / ids
enum Task : uint16_t {
  TASK_MM = 0, TASK_DBG, TASK_SCAN, TASK_TDLS, TASK_SCANU, TASK_ME, TASK_SM, TASK_APM,
  TASK_BAM, TASK_MESH, TASK_RXU, TASK_RM,
  DRV_TASK_ID = 100,
};

enum MsgId : uint16_t {
  MM_RESET_REQ = 0x0000, MM_RESET_CFM = 0x0001,
  MM_START_REQ = 0x0002, MM_START_CFM = 0x0003,
  MM_VERSION_REQ = 0x0004, MM_VERSION_CFM = 0x0005,
  MM_ADD_IF_REQ = 0x0006, MM_ADD_IF_CFM = 0x0007,
  MM_REMOVE_IF_REQ = 0x0008, MM_REMOVE_IF_CFM = 0x0009,
  MM_KEY_ADD_REQ = 0x0024, MM_KEY_ADD_CFM = 0x0025,
  MM_KEY_DEL_REQ = 0x0026, MM_KEY_DEL_CFM = 0x0027,
  MM_CHANNEL_SWITCH_IND = 0x0044,
  MM_PS_CHANGE_IND = 0x0049, MM_TRAFFIC_REQ_IND = 0x004A,
  MM_SET_RF_CALIB_REQ = 0x0069, MM_SET_RF_CALIB_CFM = 0x006A,
  MM_GET_MAC_ADDR_REQ = 0x0073, MM_GET_MAC_ADDR_CFM = 0x0074,
  MM_SET_TXPWR_IDX_LVL_REQ = 0x0077, MM_SET_TXPWR_IDX_LVL_CFM = 0x0078,
  MM_SET_STACK_START_REQ = 0x007B, MM_SET_STACK_START_CFM = 0x007C,
  MM_SET_VENDOR_HWCONFIG_REQ = 0x007E,
  MM_GET_FW_VERSION_REQ = 0x0080, MM_GET_FW_VERSION_CFM = 0x0081,

  DBG_MEM_READ_REQ = 0x0400, DBG_MEM_READ_CFM = 0x0401,
  DBG_MEM_WRITE_REQ = 0x0402, DBG_MEM_WRITE_CFM = 0x0403,
  DBG_ERROR_IND = 0x0408,

  ME_CONFIG_REQ = 0x1400, ME_CONFIG_CFM = 0x1401,
  ME_CHAN_CONFIG_REQ = 0x1402, ME_CHAN_CONFIG_CFM = 0x1403,
  ME_SET_CONTROL_PORT_REQ = 0x1404, ME_SET_CONTROL_PORT_CFM = 0x1405,
  ME_STA_ADD_REQ = 0x1407, ME_STA_ADD_CFM = 0x1408,
  ME_STA_DEL_REQ = 0x1409, ME_STA_DEL_CFM = 0x140A,
  ME_TX_CREDITS_UPDATE_IND = 0x140B,

  APM_START_REQ = 0x1C00, APM_START_CFM = 0x1C01,
  APM_STOP_REQ = 0x1C02, APM_STOP_CFM = 0x1C03,
  APM_SET_BEACON_IE_REQ = 0x1C08, APM_SET_BEACON_IE_CFM = 0x1C09,
};

// USB framing "type" byte
enum : uint8_t { USB_TYPE_DATA = 0x00, USB_TYPE_CFG = 0x10, USB_TYPE_CFG_CMD_RSP = 0x11,
                 USB_TYPE_CFG_DATA_CFM = 0x12, USB_TYPE_CFG_PRINT = 0x13 };

inline constexpr uint32_t kRxHeaderLen = 60;  // RX_HWHRD_LEN

// ---------------------------------------------------------------- enums
enum : uint8_t { MM_STA = 0, MM_IBSS, MM_AP, MM_MESH_POINT, MM_MONITOR };
enum : uint8_t { PHY_BAND_2G4 = 0, PHY_BAND_5G = 1 };
enum : uint8_t { PHY_CHNL_BW_20 = 0, PHY_CHNL_BW_40, PHY_CHNL_BW_80, PHY_CHNL_BW_160, PHY_CHNL_BW_80P80 };
enum : uint8_t { CHAN_NO_IR = 1 << 0, CHAN_DISABLED = 1 << 1, CHAN_RADAR = 1 << 2 };
enum : uint8_t { MAC_CIPHER_WEP40 = 0, MAC_CIPHER_TKIP = 1, MAC_CIPHER_CCMP = 2, MAC_CIPHER_WEP104 = 3 };
enum : uint32_t { STA_QOS_CAPA = 1 << 0, STA_HT_CAPA = 1 << 1, STA_VHT_CAPA = 1 << 2, STA_MFP_CAPA = 1 << 3,
                  STA_OPMOD_NOTIF = 1 << 4, STA_HE_CAPA = 1 << 5 };
enum : uint32_t { CONTROL_PORT_HOST = 1 << 0, CONTROL_PORT_NO_ENC = 1 << 1, WPA_WPA2_IN_USE = 1 << 3 };
enum : uint16_t { TXU_CNTRL_RETRY = 1 << 0, TXU_CNTRL_MORE_DATA = 1 << 2, TXU_CNTRL_MGMT = 1 << 3,
                  TXU_CNTRL_MGMT_NO_CCK = 1 << 4, TXU_CNTRL_AMSDU = 1 << 6, TXU_CNTRL_MGMT_ROBUST = 1 << 7 };
// rx decr_status
enum : uint8_t { RX_DECR_UNENC = 0, RX_DECR_WEP = 1, RX_DECR_TKIP = 2, RX_DECR_CCMP128 = 3 };

// ---------------------------------------------------------------- MAC structs
struct mac_addr { uint16_t array[3]; };
struct mac_rateset { uint8_t length; uint8_t array[12]; };
struct mac_chan_def { uint16_t freq; uint8_t band; uint8_t flags; int8_t tx_power; };
struct mac_htcapability {
  uint16_t ht_capa_info; uint8_t a_mpdu_param; uint8_t mcs_rate[16];
  uint16_t ht_extended_capa; uint32_t tx_beamforming_capa; uint8_t asel_capa;
};
struct mac_vhtcapability { uint32_t vht_capa_info; uint16_t rx_mcs_map, rx_highest, tx_mcs_map, tx_highest; };
struct mac_he_mcs_nss_supp { uint16_t rx_mcs_80, tx_mcs_80, rx_mcs_160, tx_mcs_160, rx_mcs_80p80, tx_mcs_80p80; };
struct mac_hecapability {
  uint8_t mac_cap_info[6]; uint8_t phy_cap_info[11]; mac_he_mcs_nss_supp mcs_supp; uint8_t ppe_thres[25];
};
struct mac_sec_key { uint8_t length; uint32_t array[8]; };
static_assert(sizeof(mac_chan_def) == 6 && sizeof(mac_htcapability) == 32 && sizeof(mac_vhtcapability) == 12);
static_assert(sizeof(mac_hecapability) == 56 && sizeof(mac_sec_key) == 36 && sizeof(mac_rateset) == 13);

// ---------------------------------------------------------------- messages
struct mm_set_stack_start_req { uint8_t is_stack_start, efuse_valid, set_vendor_info, fwtrace_redir; };
struct mm_set_stack_start_cfm { uint8_t is_5g_support, vendor_info; };
struct mm_get_fw_version_cfm { uint8_t fw_version_len; char fw_version[63]; };
struct mm_get_mac_addr_req { uint32_t get; };
struct mm_get_mac_addr_cfm { uint8_t mac_addr[6]; };
struct mm_version_cfm {
  uint32_t version_lmac, version_machw_1, version_machw_2, version_phy_1, version_phy_2, features;
  uint16_t max_sta_nb; uint8_t max_vif_nb;
};
struct mm_start_req { uint32_t phy_cfg[16]; uint32_t uapsd_timeout; uint16_t lp_clk_accuracy; };
struct mm_add_if_req { uint8_t type; mac_addr addr; bool p2p; };
struct mm_add_if_cfm { uint8_t status, inst_nbr; };
struct mm_remove_if_req { uint8_t inst_nbr; };
struct me_config_req {
  mac_htcapability ht_cap; mac_vhtcapability vht_cap; mac_hecapability he_cap;
  uint16_t tx_lft; uint8_t phy_bw_max;
  bool ht_supp, vht_supp, he_supp, he_ul_on, ps_on, ant_div_on, dpsm;
};
struct me_chan_config_req { mac_chan_def chan2G4[14]; mac_chan_def chan5G[28]; uint8_t chan2G4_cnt, chan5G_cnt; };
struct apm_set_bcn_ie_req { uint8_t vif_idx; uint16_t bcn_ie_len; uint8_t bcn_ie[512]; };
struct apm_start_req {
  mac_rateset basic_rates; mac_chan_def chan; uint32_t center_freq1, center_freq2; uint8_t ch_width;
  uint32_t bcn_addr; uint16_t bcn_len, tim_oft, bcn_int; uint32_t flags; uint16_t ctrl_port_ethertype;
  uint8_t tim_len, vif_idx;
};
struct apm_start_cfm { uint8_t status, vif_idx, ch_idx, bcmc_idx; };
struct apm_stop_req { uint8_t vif_idx; };
struct me_sta_add_req {
  mac_addr mac_addr_; mac_rateset rate_set; mac_htcapability ht_cap; mac_vhtcapability vht_cap;
  mac_hecapability he_cap; uint32_t flags; uint16_t aid; uint8_t uapsd_queues, max_sp_len, opmode, vif_idx;
  bool tdls_sta, tdls_sta_initiator, tdls_chsw_allowed;
};
struct me_sta_add_cfm { uint8_t sta_idx, status, pm_state; };
struct me_sta_del_req { uint8_t sta_idx; bool tdls_sta; };
struct mm_key_add_req {
  uint8_t key_idx, sta_idx; mac_sec_key key; uint8_t cipher_suite, inst_nbr, spp; bool pairwise;
};
struct mm_key_add_cfm { uint8_t status, hw_key_idx; };
struct mm_key_del_req { uint8_t hw_key_idx; };
struct me_set_control_port_req { uint8_t sta_idx; bool control_port_open; };
struct txpwr_lvl_conf_v3_t {
  uint8_t enable; int8_t pwrlvl_11b_11ag_2g4[12]; int8_t pwrlvl_11n_11ac_2g4[10]; int8_t pwrlvl_11ax_2g4[12];
  int8_t pwrlvl_11a_5g[12]; int8_t pwrlvl_11n_11ac_5g[10]; int8_t pwrlvl_11ax_5g[12];
};
struct mm_set_rf_calib_req {
  uint32_t cal_cfg_24g, cal_cfg_5g, param_alpha, bt_calib_en, bt_calib_param; uint8_t xtal_cap, xtal_cap_fine;
};
struct mm_set_rf_calib_cfm { uint32_t rxgain_24g_addr, rxgain_5g_addr, txgain_24g_addr, txgain_5g_addr; };
struct me_tx_credits_update_ind { uint8_t sta_idx, tid; int8_t credits; };

static_assert(sizeof(me_config_req) == 112);
static_assert(sizeof(me_chan_config_req) == 254);
static_assert(sizeof(mm_start_req) == 72);
static_assert(sizeof(mm_add_if_req) == 10);
static_assert(sizeof(apm_start_req) == 52);
static_assert(sizeof(apm_set_bcn_ie_req) == 516);
static_assert(sizeof(me_sta_add_req) == 136);
static_assert(sizeof(mm_key_add_req) == 44);
static_assert(sizeof(txpwr_lvl_conf_v3_t) == 69);
static_assert(sizeof(mm_set_rf_calib_req) == 24);

// ---------------------------------------------------------------- data path
// TX: [u16 len|type:0x01 hdr (4 bytes)] [hostdesc] [payload], padded to 4.
struct hostdesc {
  uint16_t packet_len;
  uint16_t flags_ext;
  uint32_t status_desc_addr;  // bit31: confirm requested (low bits = host index); bit30: fixed rate
  mac_addr eth_dest_addr;
  mac_addr eth_src_addr;
  uint16_t ethertype;
  uint8_t ac;
  uint8_t tid;      // 0xFF for management frames
  uint8_t vif_idx;
  uint8_t staid;    // 0xFF if unknown
  uint16_t flags;   // TXU_CNTRL_*
};
static_assert(sizeof(hostdesc) == 28);

// RX: hw_rxhdr (60 bytes on the wire) followed by the 802.11 frame.
inline constexpr size_t kRxOffLen = 0;        // u16 frame length
inline constexpr size_t kRxOffType = 2;       // u8 USB type
inline constexpr size_t kRxOffTsfLo = 4;
inline constexpr size_t kRxOffTsfHi = 8;
inline constexpr size_t kRxOffVect1 = 12;     // rx_vector_1, 16 bytes packed (rssi_leg at +2)
inline constexpr size_t kRxOffStatus = 36;    // hw_vect status word (decr_status bits 2..4)
inline constexpr size_t kRxOffPhyInfo = 40;   // band, chan type, prim20 freq; center1/center2
inline constexpr size_t kRxOffFlags = 48;     // amsdu, 80211_mpdu, 4addr, new_peer, ..., vif, sta, dst
// sizeof(hw_rxhdr) = 56; the 802.11 frame starts at kRxHeaderLen (60).

}  // namespace aic::lmac
