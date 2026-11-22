# HANDOFF — Wii U GamePad → PC (Windows) via une clé Wi-Fi USB

> Document de passation pour la session Claude Code qui va écrire le code.
> Rédigé le 2026-11-21 à partir d'une session de recherche (aucun code n'a été écrit).
> L'utilisateur parle français : répondre en français.

---

## 1. Objectif

Utiliser un **Wii U GamePad** comme manette (et écran) sur un **PC Windows 11**, **sans Wii U**, **sans machine virtuelle, sans WSL, sans Linux, sans carte annexe** (ESP32, Raspberry Pi…).

Architecture retenue :

```
GamePad  ⇄ (Wi-Fi 5 GHz 802.11n « Nintendo ») ⇄  clé Wi-Fi USB  ⇄ (WinUSB / libusb) ⇄  appli Windows
```

**La clé est pilotée directement depuis l'appli Windows** (pilote en espace utilisateur via libusb, la clé étant passée sous WinUSB avec Zadig). L'appli fait tout : point d'accès, appairage, WPA2, DHCP, protocoles du GamePad, puis les sorties côté Windows (manette virtuelle, audio, vidéo…).

Fonctions visées, à terme : boutons et sticks, tactile, gyro/accéléromètre/magnétomètre, vibrations, son vers le GamePad, micro, écran (en dupliqué, en écran secondaire ou avec la fenêtre GamePad de Cemu), caméra, luminosité et batterie, puis NFC et IR blaster (beaucoup plus tard). Mode « manette sans écran » également.

## 2. Matériel

- **Clé : UGREEN AX900 Wi-Fi 6 (nano, USB-A)**, livraison prévue le 2026-11-22.
  - Puce **supposée AICSemi AIC8800D80**, d'après des forums et des dépôts GitHub. **Ce n'est PAS confirmé.**
  - ➜ **Première chose à faire :** lire le VID/PID (Gestionnaire de périphériques → Détails → ID du matériel, ou énumération libusb) et confirmer la puce.
- **Un Wii U GamePad**, que possède l'utilisateur.
- L'utilisateur possède aussi une TP-Link Archer TX10UB Nano (puce **RTL8851BU**, non prise en charge par devourer, voir le §7).
- **L'utilisateur a une Wii U.** On peut s'en servir comme référence :
  - capturer les vrais échanges console ↔ GamePad (balises, IE, WPS, débits, timing vidéo) et les comparer aux nôtres ;
  - vérifier que le GamePad marche toujours en cas de doute.
  - ⚠️ Le GamePad ne garde probablement qu'**un seul appairage** de console. Le synchroniser avec le PC risque de le désappairer de la Wii U, et il faudra alors le resynchroniser sur la console pour y rejouer. **Prévenir l'utilisateur avant le premier appairage.**

## 3. Décisions déjà prises (ne pas les rediscuter)

| Option | Statut | Raison |
|---|---|---|
| Machine virtuelle ou WSL2 avec la clé en passthrough | ❌ Refusée par l'utilisateur | Il veut une simple clé USB |
| Raspberry Pi, Radxa Zero 3E, Luckfox (dongle Linux en mode périphérique USB) | ❌ Refusée | Trop cher ou trop encombrant pour lui |
| ESP32-C5 seul | ❌ | USB limité à 12 Mbit/s, cœur Wi-Fi fermé, MTU 1800 incertaine |
| ESP32-P4 + C5 | ❌ | Trop cher ou mal adapté (sur la carte Waveshare, l'USB haute vitesse est sur une prise USB-A) |
| **Clé Wi-Fi USB pilotée en espace utilisateur depuis l'appli** | ✅ **Retenue** | Pas de matériel supplémentaire. Précédent : devourer (OpenIPC) |
| Clé Realtek (devourer, déjà ~80 % prêt) | Solution de repli | L'utilisateur a choisi la UGREEN à 8 € |
| Chocolate (dongle du commerce de Famidawg / Bit-Axis Labs) | ❌ | Production **annulée** selon l'utilisateur. Aucune source publiée |

**Préférence de l'utilisateur :** il trouve les estimations « en semaines » exagérées (« quand tu dis plusieurs semaines, c'est généralement 30 min »). Pas de chiffrage en temps humain : avancer, et signaler les vrais blocages.

## 4. Le protocole du GamePad (DRC) — faits établis

Sources : la doc de rétro-ingénierie de libdrc (liens au §8). Le GamePad = « DRC », la console = « DRH ». Sa puce Wi-Fi est une Broadcom BCM4319. Il est en 802.11n 5 GHz.

### 4.1 Wi-Fi : en quoi il diffère du standard
1. **Appairage = WPS modifié.**
   - La console expose un point d'accès ouvert nommé `WiiU<mac2><mac>_STA1` pendant l'appairage. Nous devons **jouer la console** : nous sommes le point d'accès et le registrar WPS, le GamePad est l'enrollee.
   - PIN : la 1re moitié correspond aux symboles affichés à l'écran (♠=0, ♥=1, ♦=2, ♣=3), la 2e moitié est fixe et vaut `5678`. Exemple : ♠♠♦♣ → `00235678`. Ici, c'est **nous** qui choisissons et affichons les symboles, et l'utilisateur les tape sur le GamePad.
   - AuthKey : au lieu de `KDF(KDK)`, Nintendo utilise **la KDK décalée de 3 octets vers la gauche**. Un WPS standard échoue au message M2.
   - À l'issue du WPS, le GamePad reçoit un SSID et une PSK qu'il mémorise.
2. **Mode normal = WPA2-PSK modifié.**
   - **La PTK est décalée de 3 octets vers la gauche** après son calcul. C'est la seule différence avec du CCMP standard.
   - Les balises annoncent des **suites de chiffrement sous l'OUI Nintendo `a4:c0:e1`** (pairwise et group AES-CCM, authentification PSK) dans le RSN IE. Sans elles, la Wii U renvoie l'erreur 0x000c, et le GamePad les attend vraisemblablement aussi.
   - La doc mentionne un SSID vide en mode normal : à vérifier dans drc-hostap.
3. **IP :** console en `192.168.1.10`, GamePad en `192.168.1.11` **via DHCP**, donc il faut un mini serveur DHCP.
4. **MTU de 1800.** Les trames dépassent 1500 octets.
5. **TSF obligatoire.** L'hôte doit lire le TSF (le compteur temporel 64 bits de la puce Wi-Fi) : il sert à synchroniser la vidéo. Sous Linux, libdrc demandait un mac80211 patché qui l'expose dans `/sys/class/net/<if>/tsf`. Puces testées par libdrc : rt2800usb ; ath9k/carl9170 « avec des réserves » à cause d'une dérive du TSF.

La référence d'implémentation est **drc-hostap** (memahaxx, et le fork de rolandoislas avec son README.DRC), un hostapd/wpa_supplicant patché qui contient les modifications WPS et PTK. Vanilla implémente le même protocole **côté client**, ce qui est utile pour comparer la crypto.

### 4.2 Les services (UDP). Port console / port GamePad
| Service | Ports | Sens | Contenu |
|---|---|---|---|
| **vstrm** (vidéo) | 50020 / 50120 | PC → GamePad (et caméra GamePad → PC) | H.264 avec un **en-tête maison autour de la VCL au lieu des NAL**. Paquet : en-tête de 8 octets + en-tête étendu de 8 octets. Image de **854×480** découpée en **5 tranches de 854×96** (6 rangées de macroblocs). Fréquences : 59,94 / 50 / 29,97 / 25 Hz. La configuration H.264 exacte n'est pas documentée : prendre celle de drc-x264 / libdrc |
| **astrm** (audio) | 50021 / 50121 | Dans les deux sens (le micro remonte par là) | PCM, A-law ou µ-law, en 24 ou 48 kHz. L'en-tête contient les drapeaux mono et **vibration**. Transporte aussi des paquets d'info sur le format vidéo |
| **input** | 50022 / 50122 | GamePad → PC | Bloc de 128 octets envoyé **180 fois par seconde** : numéro de séquence, boutons (16 bits), alimentation, batterie, 2 sticks (16 bits x/y), volume, accéléromètre (s16 ×3), gyro (s24 ×3), magnétomètre, tactile 10 points (moyenné, avec une pression brute), boutons étendus (statut NFC, TV, menu TV, L3, R3), statut micro, statut IRC, version firmware |
| **cmd** | 50023 / 50123 | RPC | Types : générique (0), UVC/UAC (1), heure (2). Générique, service 5 : `0x01` barre de capteurs (GPIO), `0x10` **NFC** (ICTAG, non documenté), `0x11` **IR** (IRCOM : connecter, envoyer, recevoir, déconnecter ; non documenté), `0x14`/`0x15` luminosité de l'écran (1 à 5). Service 1, méthode `0x05` : SSID/PSK. ⚠️ **La commande UVC/UAC doit être envoyée environ toutes les secondes** : les firmwares récents du GamePad n'affichent la vidéo qu'après l'avoir reçue |
| **msg** | — | — | Voir sc-msg dans la doc libdrc (pas encore lu) |

Matériel du GamePad : le SoC « LVC » (ARM926, décodeur H.264 matériel, RTOS eForce µITRON) et l'UIC (STM8 : boutons, capteurs, tactile, gestion de l'alimentation, EEPROM de calibration de 2 Ko, voir la page uic-eeprom).

## 5. La clé UGREEN / AIC8800D80 — ce qu'on sait et ce qu'on ne sait pas

- Il existe un **pilote Linux du fabricant, publié en source et sous GPL** (voir le §8). C'est la référence à traduire en libusb. Il est issu de l'architecture RivieraWaves : messages entre l'hôte et le firmware, plus un firmware à charger au démarrage.
- **Ce qui est favorable :** sous Linux, le mode point d'accès passe par hostapd. **C'est l'hôte qui calcule la PTK et l'installe dans le firmware, et c'est l'hôte qui fournit les IE des balises.** Le décalage de la PTK et le RSN IE Nintendo devraient donc être faisables. La puce est cochée ✅ dans la liste de compatibilité de Vanilla, mais en mode client.
- **Inconnues bloquantes, à lever en premier :**
  1. **Le TSF** : peut-on le lire via une commande du firmware ou un descripteur de réception ?
  2. **Point d'accès 5 GHz en 802.11n**, avec les IE des balises personnalisables (RSN IE à OUI Nintendo, HT).
  3. **Des trames de 1800 octets** en émission et en réception.
  4. **La mise en veille ou l'économie d'énergie** du GamePad gérée par le firmware.
- Les fichiers firmware (.bin) sont fournis avec le paquet du pilote du fabricant. Pour un usage perso, l'appli les charge au démarrage.

## 6. Plan de travail proposé (avec des points d'arrêt)

Chaque **point d'arrêt** est un go/no-go. Si une inconnue bloquante échoue, passer au repli du §7.

0. **Identification.** Relever le VID/PID, installer WinUSB sur la clé avec Zadig (la clé ne servira plus de Wi-Fi normal), et vérifier que l'appli énumère la clé et ses endpoints via libusb.
1. **Démarrage de la puce.** Traduire l'initialisation USB et le chargement du firmware du pilote du fabricant, puis échanger un premier message avec le firmware (version, adresse MAC).
2. **🚦 Point d'arrêt A.** Démarrer un point d'accès sur un canal 5 GHz. Un téléphone doit voir le réseau.
3. **🚦 Point d'arrêt B.** Lire le TSF (deux lectures successives doivent avancer d'environ 1 µs par µs), puis vérifier que les IE des balises sont personnalisables (RSN IE à OUI Nintendo).
4. **Appairage WPS** façon Nintendo, en partant de drc-hostap : afficher 4 symboles, l'utilisateur appuie sur SYNC sur le GamePad, puis mémoriser le SSID et la PSK.
5. **Connexion WPA2** avec la PTK décalée, DHCP qui donne 192.168.1.11 → **réception des paquets input à 180 Hz** = premier vrai succès.
6. **Sorties Windows :**
   - manette virtuelle (ViGEmBus : archivé mais fonctionnel ; ou vJoy) ;
   - **serveur DSU/cemuhook** pour le gyro (Cemu le gère directement) ;
   - tactile en souris absolue ou via l'injection tactile Windows ;
   - vibrations.
7. **Audio vers le GamePad** (capture du son Windows → PCM 48 kHz), puis **la commande UVC/UAC périodique**.
8. **Vidéo :**
   - capture : Desktop Duplication ou Windows.Graphics.Capture, ou une fenêtre précise pour Cemu ;
   - encodage H.264 au format du GamePad, en partant de la configuration drc-x264 / libdrc (x264 d'abord ; NVENC, AMF ou QSV ensuite si la découpe en tranches passe) ;
   - écran secondaire : un pilote d'affichage virtuel IddCx open source, puis capture de cet écran ;
   - synchronisation sur le TSF.
9. **Micro** (périphérique audio virtuel) et **caméra** (caméra virtuelle de Windows 11 via `MFCreateVirtualCamera`).
10. **NFC et IR** : rétro-ingénierie des commandes cmd `0x10` et `0x11`.

**Contraintes de l'utilisateur sur l'appli** (il n'impose ni langage ni outils) :
- **Légère**, et elle doit **tourner en arrière-plan** (zone de notification) **sans coûter de performance quand le GamePad n'est pas utilisé** :
  - tout fonctionne sur événements : transferts libusb asynchrones, sockets bloquantes ou IOCP, **aucune boucle d'attente active** ni de sondage serré ;
  - quand le GamePad est éteint, seule la puce émet ses balises toute seule, et le CPU du PC doit rester proche de 0 % ;
  - la capture d'écran, l'encodeur vidéo et la capture audio ne démarrent **que** quand un mode écran ou son est actif et que le GamePad est connecté, et s'arrêtent dès qu'il ne l'est plus ;
  - pas de framework lourd (pas d'Electron ni de runtime géant). Une interface minimale suffit : icône dans la zone de notification avec un menu, et une petite fenêtre pour l'appairage et les réglages.

**Recommandations techniques :**
- **C/C++ avec CMake, libusb via vcpkg.** Ça permet de reprendre directement du code C : hostapd, drc-hostap, libdrc, devourer et le pilote AIC. C'est aussi ce qui donne le binaire le plus léger.
- Un découpage clair : `driver/` (backend de la clé), `net80211/` (point d'accès, WPS, WPA2, CCMP si c'est fait en logiciel), `drc/` (services UDP), `win/` (sorties Windows), `app/` (interface et zone de notification). Une interface de backend abstraite, pour pouvoir brancher le repli Realtek (devourer) sans tout réécrire.

**Licences :** le pilote AIC du fabricant et devourer sont sous GPL-2.0, hostapd sous BSD. Si on reprend du code GPL, le projet doit être sous GPL.

**Méthode de travail :** la session tourne sur le PC de l'utilisateur, où la clé sera branchée, donc elle peut exécuter et tester les étapes 0 à 3 elle-même. Pour tout ce qui touche au GamePad (appuyer sur SYNC, taper les symboles, regarder l'écran), il faut demander à l'utilisateur.

## 7. Repli si l'AIC8800 bloque (TSF, IE, MTU…)

Clés Realtek prises en charge par **devourer**, qui sait déjà faire un point d'accès, du WPA2 avec CCMP en logiciel, des balises contenant le vrai TSF, la lecture du TSF et l'ACK matériel :
- **RTL8811CU / 8821CU** : COMFAST CF-811AC `0bda:c811`, ~5–10 €. ~28 Mbit/s mesurés en 5 GHz.
- **RTL8822BU / 8812BU** : TP-Link Archer T3U `2357:012d`, ~15–20 €. ~50 Mbit/s.
- RTL8821AU : Archer T2U Plus `2357:0120`.
- RTL8812AU : CHANEVE CHW50L `0bda:8812` (la référence de fpv4win).
- RTL8852BU : Archer TX20U Nano `35bc:0108`.

Ce qui manque à devourer pour le GamePad : annoncer le HT (802.11n) dans les balises (aujourd'hui seuls les débits anciens sont annoncés), le RSN IE Nintendo, le décalage de la PTK, le WPS Nintendo, le DHCP et la MTU de 1800. De plus, son mode point d'accès n'a été validé que sous Linux. Pièges documentés : `DEVOURER_BCN_TU=25`, `send_packet` à appeler hors du thread de réception (sinon libusb renvoie BUSY), un BSSID unicast administré localement (`02:…`), et un comportement instable après de nombreux cycles sans coupure de l'alimentation USB.

La **TX10UB (RTL8851BU)** n'est pas dans devourer. Elle est proche de la 8852BU (rtw89), donc un portage est envisageable, mais c'est un projet à part entière.

## 8. Références

**Protocole**
- libdrc, doc réseau : https://garyodernichts.github.io/libdrc/docs/network.html
- libdrc, rétro-ingénierie (index) : https://garyodernichts.github.io/libdrc/docs/re/index.html
  - Wi-Fi : `re/wifi.html`
  - Vue d'ensemble : `re/overview.html`
  - Vidéo : `re/sc-vstrm.html`
  - Audio : `re/sc-astrm.html`
  - Entrées : `re/sc-input.html`
  - Commandes : `re/sc-cmd.html`
  - Messages : `re/sc-msg.html`
  - EEPROM de calibration : `re/uic-eeprom.html`
- libdrc (source) : https://github.com/rolandoislas/libdrc, et pour le streaming : https://github.com/ywh233/libdrc-streaming
- drc-hostap : memahaxx/drc-hostap et le fork rolandoislas/drc-hostap (README.DRC)
- Wireshark patché pour le protocole : bitbucket memahaxx/drc-wireshark
- Proposition de pilote HID Linux pour le GamePad (format du rapport d'entrée) : https://lore.kernel.org/lkml/20210511201604.23204-1-linkmauve@linkmauve.fr/T/
- Discussion sur le support Wii U dans hostap : https://lists.infradead.org/pipermail/hostap/2025-January/043262.html
- FIX94/libwiidrc : https://github.com/FIX94/libwiidrc

**Projets existants**
- **Vanilla** (Linux joue le GamePad face à une Wii U, donc l'inverse de notre cas) : https://github.com/vanilla-wiiu/vanilla. Utile pour son code `lib/` et `pipe/`, et pour sa [liste de compatibilité Wi-Fi](https://github.com/vanilla-wiiu/vanilla/wiki/Wireless-Compatibility).
- **pc2drc** (archivé en avril 2026 ; Linux, RT5572 et noyau patché, Wii U requise pour l'appairage, artefacts x264) : https://github.com/thefloppydriver/pc2drc

**Pilote USB en espace utilisateur**
- **devourer** (OpenIPC) : https://github.com/OpenIPC/devourer, avec `docs/ap-mode.md` et `docs/aggregation.md`
- **fpv4win**, qui utilise devourer sous Windows avec Zadig : https://github.com/OpenIPC/fpv4win

**AIC8800D80 (UGREEN AX900)**
- https://github.com/saarp/CM762_Driver
- https://github.com/davidcawork/ugreen-AX900-USB-WiFi6
- Le paquet pilote Linux officiel UGREEN (contient la source et les firmwares)

## 9. Questions ouvertes
- [ ] Le VID/PID de la clé, et la confirmation que c'est bien une AIC8800D80
- [ ] La version du firmware du GamePad (visible dans les paquets input)
- [x] Wii U : **oui**, l'utilisateur en a une (voir le §2)
- [x] Le langage et l'interface de l'appli : au choix, avec pour seules contraintes une appli légère, en arrière-plan et sans impact quand elle n'est pas utilisée (voir le §6)
