# HANDOFF — Wii U GamePad → PC (Windows) through a USB Wi-Fi dongle

> Handoff document for the Claude Code session that will write the code.
> Written on 2026-11-21 from a research session (no code was written).
> The user speaks French: reply in French.

---

## 1. Goal

Use a **Wii U GamePad** as a controller (and screen) on a **Windows 11 PC**, **without a Wii U**, **without a virtual machine, WSL, Linux or an extra board** (ESP32, Raspberry Pi…).

Chosen architecture:

```
GamePad  ⇄ (5 GHz 802.11n "Nintendo" Wi-Fi) ⇄  USB Wi-Fi dongle  ⇄ (WinUSB / libusb) ⇄  Windows app
```

**The dongle is driven directly by the Windows app** (user-space driver through libusb, the dongle being switched to WinUSB with Zadig). The app does everything: access point, pairing, WPA2, DHCP, the GamePad's protocols, then the Windows side outputs (virtual controller, audio, video…).

Features aimed at, eventually: buttons and sticks, touch, gyroscope/accelerometer/magnetometer, rumble, sound to the GamePad, microphone, screen (duplicated, as a secondary screen or with Cemu's GamePad window), camera, brightness and battery, then NFC and the IR blaster (much later). A "controller without screen" mode as well.

## 2. Hardware

- **Dongle: UGREEN AX900 Wi-Fi 6 (nano, USB-A)**, delivery expected on 2026-11-22.
  - Chip **assumed to be an AICSemi AIC8800D80**, according to forums and GitHub repositories. **This is NOT confirmed.**
  - ➜ **First thing to do:** read the VID/PID (Device Manager → Details → Hardware IDs, or a libusb enumeration) and confirm the chip.
- **A Wii U GamePad**, owned by the user.
- The user also owns a TP-Link Archer TX10UB Nano (**RTL8851BU** chip, not supported by devourer, see §7).
- **The user has a Wii U.** It can serve as a reference:
  - capture the real console ↔ GamePad exchanges (beacons, IEs, WPS, rates, video timing) and compare them with ours;
  - check that the GamePad still works when in doubt.
  - ⚠️ The GamePad probably keeps **a single console pairing**. Syncing it with the PC may unpair it from the Wii U, and it will then have to be synced again with the console to play there. **Warn the user before the first pairing.**

## 3. Decisions already made (not to be reopened)

| Option | Status | Reason |
|---|---|---|
| Virtual machine or WSL2 with the dongle passed through | ❌ Rejected by the user | He wants a plain USB dongle |
| Raspberry Pi, Radxa Zero 3E, Luckfox (Linux dongle in USB device mode) | ❌ Rejected | Too expensive or too bulky for him |
| ESP32-C5 alone | ❌ | USB limited to 12 Mbit/s, closed Wi-Fi core, 1800 MTU uncertain |
| ESP32-P4 + C5 | ❌ | Too expensive or ill-suited (on the Waveshare board, high-speed USB is on a USB-A socket) |
| **USB Wi-Fi dongle driven in user space by the app** | ✅ **Chosen** | No extra hardware. Precedent: devourer (OpenIPC) |
| Realtek dongle (devourer, already ~80 % there) | Fallback | The user chose the €8 UGREEN |
| Chocolate (commercial dongle by Famidawg / Bit-Axis Labs) | ❌ | Production **cancelled** according to the user. No published source |

**User preference:** he finds estimates "in weeks" exaggerated ("when you say several weeks, it's usually 30 min"). No estimates in human time: move forward, and report the real blockers.

## 4. The GamePad protocol (DRC) — established facts

Sources: libdrc's reverse-engineering documentation (links in §8). The GamePad = "DRC", the console = "DRH". Its Wi-Fi chip is a Broadcom BCM4319. It uses 802.11n at 5 GHz.

### 4.1 Wi-Fi: how it differs from the standard
1. **Pairing = modified WPS.**
   - During pairing the console exposes an open access point named `WiiU<mac2><mac>_STA1`. We must **play the console**: we are the access point and the WPS registrar, the GamePad is the enrollee.
   - PIN: the first half matches the symbols shown on screen (♠=0, ♥=1, ♦=2, ♣=3), the second half is fixed at `5678`. Example: ♠♠♦♣ → `00235678`. Here **we** choose and show the symbols, and the user taps them on the GamePad.
   - AuthKey: instead of `KDF(KDK)`, Nintendo uses **the KDK shifted left by 3 bytes**. A standard WPS fails at message M2.
   - At the end of WPS, the GamePad receives an SSID and a PSK that it stores.
2. **Normal mode = modified WPA2-PSK.**
   - **The PTK is shifted left by 3 bytes** after it is derived. That is the only difference from standard CCMP.
   - The beacons announce **cipher suites under the Nintendo OUI `a4:c0:e1`** (pairwise and group AES-CCM, PSK authentication) in the RSN IE. Without them the Wii U returns error 0x000c, and the GamePad most likely expects them too.
   - The documentation mentions an empty SSID in normal mode: to be checked in drc-hostap.
3. **IP:** console at `192.168.1.10`, GamePad at `192.168.1.11` **through DHCP**, so a small DHCP server is needed.
4. **MTU of 1800.** Frames exceed 1500 bytes.
5. **TSF required.** The host must read the TSF (the Wi-Fi chip's 64-bit timer): it is used to synchronize the video. On Linux, libdrc needed a patched mac80211 exposing it in `/sys/class/net/<if>/tsf`. Chips tested by libdrc: rt2800usb; ath9k/carl9170 "with caveats" because of a TSF drift.

The reference implementation is **drc-hostap** (memahaxx, and rolandoislas's fork with its README.DRC), a patched hostapd/wpa_supplicant containing the WPS and PTK changes. Vanilla implements the same protocol **on the client side**, which helps to compare the crypto.

### 4.2 The services (UDP). Console port / GamePad port
| Service | Ports | Direction | Content |
|---|---|---|---|
| **vstrm** (video) | 50020 / 50120 | PC → GamePad (and GamePad camera → PC) | H.264 with a **custom header around the VCL instead of NALs**. Packet: 8-byte header + 8-byte extended header. A **854×480** picture split into **5 slices of 854×96** (6 macroblock rows). Rates: 59.94 / 50 / 29.97 / 25 Hz. The exact H.264 configuration is not documented: take drc-x264 / libdrc's |
| **astrm** (audio) | 50021 / 50121 | Both ways (the microphone comes back through it) | PCM, A-law or µ-law, at 24 or 48 kHz. The header holds the mono and **rumble** flags. Also carries video format info packets |
| **input** | 50022 / 50122 | GamePad → PC | 128-byte block sent **180 times a second**: sequence number, buttons (16 bits), power, battery, 2 sticks (16-bit x/y), volume, accelerometer (s16 ×3), gyroscope (s24 ×3), magnetometer, 10-point touch (averaged, with a raw pressure), extended buttons (NFC status, TV, TV menu, L3, R3), microphone status, IRC status, firmware version |
| **cmd** | 50023 / 50123 | RPC | Types: generic (0), UVC/UAC (1), time (2). Generic, service 5: `0x01` sensor bar (GPIO), `0x10` **NFC** (ICTAG, undocumented), `0x11` **IR** (IRCOM: connect, send, receive, disconnect; undocumented), `0x14`/`0x15` screen brightness (1 to 5). Service 1, method `0x05`: SSID/PSK. ⚠️ **The UVC/UAC command must be sent about every second**: recent GamePad firmwares only show the video once they have received it |
| **msg** | — | — | See sc-msg in the libdrc documentation (not read yet) |

GamePad hardware: the "LVC" SoC (ARM926, hardware H.264 decoder, eForce µITRON RTOS) and the UIC (STM8: buttons, sensors, touch, power management, 2 KB calibration EEPROM, see the uic-eeprom page).

## 5. The UGREEN / AIC8800D80 dongle — what is known and what is not

- There is a **vendor Linux driver, published as source under the GPL** (see §8). It is the reference to translate to libusb. It comes from the RivieraWaves architecture: messages between the host and the firmware, plus a firmware to load at boot.
- **What is favorable:** on Linux, access point mode goes through hostapd. **The host derives the PTK and installs it in the firmware, and the host provides the beacon IEs.** The PTK shift and the Nintendo RSN IE should therefore be feasible. The chip is ticked ✅ in Vanilla's compatibility list, but in client mode.
- **Blocking unknowns, to clear first:**
  1. **The TSF**: can it be read through a firmware command or a receive descriptor?
  2. **A 5 GHz 802.11n access point**, with customizable beacon IEs (RSN IE with the Nintendo OUI, HT).
  3. **1800-byte frames** in transmit and receive.
  4. **The GamePad's sleep or power saving** handled by the firmware.
- The firmware files (.bin) come with the vendor's driver package. For personal use, the app loads them at boot.

## 6. Proposed work plan (with checkpoints)

Each **checkpoint** is a go/no-go. If a blocking unknown fails, switch to the fallback in §7.

0. **Identification.** Read the VID/PID, install WinUSB on the dongle with Zadig (the dongle will no longer work as normal Wi-Fi), and check that the app enumerates the dongle and its endpoints through libusb.
1. **Chip boot.** Translate the vendor driver's USB initialization and firmware loading, then exchange a first message with the firmware (version, MAC address).
2. **🚦 Checkpoint A.** Start an access point on a 5 GHz channel. A phone must see the network.
3. **🚦 Checkpoint B.** Read the TSF (two successive reads must advance by about 1 µs per µs), then check that the beacon IEs are customizable (RSN IE with the Nintendo OUI).
4. **WPS pairing**, Nintendo style, starting from drc-hostap: show 4 symbols, the user presses SYNC on the GamePad, then store the SSID and the PSK.
5. **WPA2 connection** with the shifted PTK, DHCP handing out 192.168.1.11 → **input packets received at 180 Hz** = the first real success.
6. **Windows outputs:**
   - virtual controller (ViGEmBus: archived but working; or vJoy);
   - **DSU/cemuhook server** for the gyroscope (Cemu supports it directly);
   - touch as an absolute mouse or through Windows touch injection;
   - rumble.
7. **Audio to the GamePad** (Windows sound capture → 48 kHz PCM), then **the periodic UVC/UAC command**.
8. **Video:**
   - capture: Desktop Duplication or Windows.Graphics.Capture, or a specific window for Cemu;
   - H.264 encoding in the GamePad's format, starting from the drc-x264 / libdrc configuration (x264 first; NVENC, AMF or QSV later if the slicing works);
   - secondary screen: an open-source IddCx virtual display driver, then capture of that screen;
   - synchronization on the TSF.
9. **Microphone** (virtual audio device) and **camera** (Windows 11 virtual camera through `MFCreateVirtualCamera`).
10. **NFC and IR**: reverse engineering of the cmd commands `0x10` and `0x11`.

**The user's constraints on the app** (he imposes neither language nor tools):
- **Lightweight**, and it must **run in the background** (notification area) **without costing performance while the GamePad is not in use**:
  - everything is event-driven: asynchronous libusb transfers, blocking sockets or IOCP, **no busy waiting** and no tight polling;
  - while the GamePad is off, only the chip sends its beacons on its own, and the PC's CPU must stay close to 0 %;
  - screen capture, the video encoder and audio capture start **only** when a screen or sound mode is active and the GamePad is connected, and stop as soon as it no longer is;
  - no heavy framework (no Electron nor giant runtime). A minimal interface is enough: a notification area icon with a menu, and a small window for pairing and settings.

**Technical recommendations:**
- **C/C++ with CMake, libusb through vcpkg.** That allows reusing C code directly: hostapd, drc-hostap, libdrc, devourer and the AIC driver. It also gives the lightest binary.
- A clear split: `driver/` (dongle backend), `net80211/` (access point, WPS, WPA2, CCMP if done in software), `drc/` (UDP services), `win/` (Windows outputs), `app/` (interface and notification area). An abstract backend interface, so that the Realtek fallback (devourer) can be plugged in without rewriting everything.

**Licenses:** the vendor's AIC driver and devourer are under GPL-2.0, hostapd under BSD. If GPL code is reused, the project must be under the GPL.

**Way of working:** the session runs on the user's PC, where the dongle will be plugged in, so it can run and test steps 0 to 3 itself. For anything involving the GamePad (pressing SYNC, tapping the symbols, looking at the screen), the user must be asked.

## 7. Fallback if the AIC8800 blocks (TSF, IEs, MTU…)

Realtek dongles supported by **devourer**, which already does an access point, WPA2 with software CCMP, beacons carrying the real TSF, TSF reading and hardware ACK:
- **RTL8811CU / 8821CU**: COMFAST CF-811AC `0bda:c811`, ~€5–10. ~28 Mbit/s measured at 5 GHz.
- **RTL8822BU / 8812BU**: TP-Link Archer T3U `2357:012d`, ~€15–20. ~50 Mbit/s.
- RTL8821AU: Archer T2U Plus `2357:0120`.
- RTL8812AU: CHANEVE CHW50L `0bda:8812` (fpv4win's reference).
- RTL8852BU: Archer TX20U Nano `35bc:0108`.

What devourer lacks for the GamePad: announcing HT (802.11n) in the beacons (only legacy rates are announced today), the Nintendo RSN IE, the PTK shift, Nintendo WPS, DHCP and the 1800 MTU. Moreover, its access point mode was only validated on Linux. Documented pitfalls: `DEVOURER_BCN_TU=25`, `send_packet` to be called outside the receive thread (otherwise libusb returns BUSY), a locally administered unicast BSSID (`02:…`), and unstable behaviour after many cycles without cutting the USB power.

The **TX10UB (RTL8851BU)** is not in devourer. It is close to the 8852BU (rtw89), so a port is conceivable, but it is a project of its own.

## 8. References

**Protocol**
- libdrc, network documentation: https://garyodernichts.github.io/libdrc/docs/network.html
- libdrc, reverse engineering (index): https://garyodernichts.github.io/libdrc/docs/re/index.html
  - Wi-Fi: `re/wifi.html`
  - Overview: `re/overview.html`
  - Video: `re/sc-vstrm.html`
  - Audio: `re/sc-astrm.html`
  - Input: `re/sc-input.html`
  - Commands: `re/sc-cmd.html`
  - Messages: `re/sc-msg.html`
  - Calibration EEPROM: `re/uic-eeprom.html`
- libdrc (source): https://github.com/rolandoislas/libdrc, and for streaming: https://github.com/ywh233/libdrc-streaming
- drc-hostap: memahaxx/drc-hostap and the rolandoislas/drc-hostap fork (README.DRC)
- Wireshark patched for the protocol: bitbucket memahaxx/drc-wireshark
- Proposed Linux HID driver for the GamePad (input report format): https://lore.kernel.org/lkml/20210511201604.23204-1-linkmauve@linkmauve.fr/T/
- Discussion about Wii U support in hostap: https://lists.infradead.org/pipermail/hostap/2025-January/043262.html
- FIX94/libwiidrc: https://github.com/FIX94/libwiidrc

**Existing projects**
- **Vanilla** (Linux plays the GamePad against a Wii U, the reverse of our case): https://github.com/vanilla-wiiu/vanilla. Useful for its `lib/` and `pipe/` code, and for its [Wi-Fi compatibility list](https://github.com/vanilla-wiiu/vanilla/wiki/Wireless-Compatibility).
- **pc2drc** (archived in April 2026; Linux, RT5572 and a patched kernel, Wii U required for pairing, x264 artefacts): https://github.com/thefloppydriver/pc2drc

**User-space USB driver**
- **devourer** (OpenIPC): https://github.com/OpenIPC/devourer, with `docs/ap-mode.md` and `docs/aggregation.md`
- **fpv4win**, which uses devourer on Windows with Zadig: https://github.com/OpenIPC/fpv4win

**AIC8800D80 (UGREEN AX900)**
- https://github.com/saarp/CM762_Driver
- https://github.com/davidcawork/ugreen-AX900-USB-WiFi6
- The official UGREEN Linux driver package (contains the source and the firmware files)

## 9. Open questions
- [ ] The dongle's VID/PID, and confirmation that it is indeed an AIC8800D80
- [ ] The GamePad's firmware version (visible in the input packets)
- [x] Wii U: **yes**, the user has one (see §2)
- [x] The app's language and interface: free choice, the only constraints being a lightweight app, in the background and without impact when not in use (see §6)
