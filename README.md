# WiiUDRCDongle

Utiliser un **Wii U GamePad** sur un PC Windows avec une simple clé Wi-Fi USB, pilotée directement depuis l'appli, sans Wii U, sans VM et sans carte annexe. Le contexte complet et le plan sont dans [docs/HANDOFF.md](docs/HANDOFF.md).

## Matériel

Clé **UGREEN AX900**, puce **AICSemi AIC8800D80** (révision U03). Elle passe par trois identités USB :

| Mode | VID:PID | Rôle |
|---|---|---|
| Stockage (ZeroCD) | `a69c:5723` | Disque virtuel contenant l'installeur Windows. Se quitte avec une éjection SCSI. |
| Bootloader ROM | `a69c:8d80` | Attend le firmware (2 endpoints bulk) |
| Firmware lancé | `368b:8d85` | Wi-Fi « fullmac » (3 endpoints bulk : données OUT, IN, messages OUT) |

## Pilote

Pas de Zadig, pas d'INF maison, pas de certificat auto-signé : l'appli associe au périphérique le pilote **WinUSB fourni par Windows** (`winusb.inf`, signé Microsoft), comme le ferait le Gestionnaire de périphériques avec « Choisir dans une liste ». La désinstallation rend la clé aux pilotes Windows par défaut.

## Compilation

Il faut Visual Studio 2022 (MSVC) et CMake. Aucune autre dépendance.

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

## `drcctl` (outil de mise au point)

```
drcctl status      état des périphériques AIC et de leurs pilotes
drcctl install     installe WinUSB sur la clé (demande l'UAC)
drcctl uninstall   rend la clé aux pilotes Windows (demande l'UAC)
drcctl switch      passe du mode stockage au mode Wi-Fi
drcctl info        descripteurs USB et endpoints
drcctl boot        charge le firmware en RAM et le démarre
```

## Arborescence

- `src/usb/` : énumération, installation du pilote, accès WinUSB, changement de mode
- `src/aic/` : protocole hôte ↔ firmware de l'AIC8800 et démarrage
- `tools/` : `drcctl`
- `firmware/aic8800d80/` : firmwares du fabricant (issus du paquet pilote Linux)

## Références

Le pilote Linux du fabricant (GPL-2.0), qui sert de référence pour le portage, n'est pas versionné ici :

```
git clone --depth 1 https://github.com/saarp/CM762_Driver ref/CM762_Driver
```

## Licence

Ce code reprend la logique du pilote AIC, publié sous GPL-2.0. Le projet est donc sous **GPL-2.0**.
