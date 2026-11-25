# WiiUDRCDongle

Use a **Wii U GamePad** on a Windows PC with a plain USB Wi-Fi dongle, driven directly by the app: no Wii U, no VM and no extra board. The full background and plan are in [docs/HANDOFF.md](docs/HANDOFF.md).

## Hardware

**UGREEN AX900** dongle, **AICSemi AIC8800D80** chip (revision U03). It goes through three USB identities:

| Mode | VID:PID | Role |
|---|---|---|
| Storage (ZeroCD) | `a69c:5723` | Virtual disk holding the Windows installer. Left with a SCSI eject. |
| ROM bootloader | `a69c:8d80` | Waits for the firmware (2 bulk endpoints) |
| Firmware running | `368b:8d85` | "Fullmac" Wi-Fi (3 bulk endpoints: data OUT, IN, messages OUT) |

## Driver

No Zadig, no custom INF, no self-signed certificate: the app binds the device to the **WinUSB driver shipped with Windows** (`winusb.inf`, signed by Microsoft), as Device Manager does with "Let me pick from a list". Uninstalling hands the dongle back to the default Windows drivers.

## Building

Visual Studio 2022 (MSVC) and CMake are required. No other dependency.

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

## `drcctl` (debugging tool)

```
drcctl status      state of the AIC devices and their drivers
drcctl install     installs WinUSB on the dongle (asks for UAC)
drcctl uninstall   hands the dongle back to the Windows drivers (asks for UAC)
drcctl switch      switches from storage mode to Wi-Fi mode
drcctl info        USB descriptors and endpoints
drcctl boot        loads the firmware into RAM and starts it
```

## Layout

- `src/usb/`: enumeration, driver installation, WinUSB access, mode switch
- `src/aic/`: AIC8800 host ↔ firmware protocol and boot
- `tools/`: `drcctl`
- `firmware/aic8800d80/`: the vendor's firmware files (from the Linux driver package)

## References

The vendor's Linux driver (GPL-2.0), used as the reference for the port, is not versioned here:

```
git clone --depth 1 https://github.com/saarp/CM762_Driver ref/CM762_Driver
```

## License

This code follows the logic of the AIC driver, published under GPL-2.0. The project is therefore under **GPL-2.0**.
