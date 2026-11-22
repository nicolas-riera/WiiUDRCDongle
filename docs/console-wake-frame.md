# Console → GamePad wake frame ("turn on the GamePad")

Captured on 2026-11-22 with `drcctl sniff 44 240 --pcap …` while a PAL Wii U
(WUP-101) was powered on. The GamePad was paired with the PC at the time, so it
did not answer. Raw capture: `ref/captures/console-boot-wake-ch44.pcap` (not in
the repository).

The console sends it **once**, at boot, on its GamePad channel (44 / 5220 MHz
here), right as it starts beaconing:

| Field | Value |
|---|---|
| Frame control | `88 42`: QoS data, From-DS, Protected |
| Addresses | A1 = GamePad MAC, A2 = A3 = console (BSSID) |
| QoS control | `07 00`: TID 7 (voice access category) |
| CCMP header | `01 00 00 20 00 00 00 00`: PN = 1, key id 0 |
| Length | 67 bytes total, so 25 bytes of plaintext (header 26 + CCMP 8 + MIC 8) |

Example body after the QoS field (encrypted):
`01 00 20 00 00 00 00 00 2c 77 e1 79 9a 00 a9 51 14 b2 27 42 6c 3b c1 ec bd 24 e2 a4 da 2e d7 7b eb 98 f4 6b 9d 6c 6b 8b 05`

## Open questions

- Which key it is encrypted with. PN = 1 right after boot means the key was
  fresh. It could be the last session's PTK, kept by both sides, or a key
  derived from the pairing PSK. To find out, decrypt the frame with the PSK
  once it is known, by pairing a fake GamePad with the console.
- The 25-byte plaintext. 25 bytes is too short for LLC/SNAP + IPv4 + UDP, so
  it is probably a raw ethertype or a non-IP payload.
- Whether the console sends anything when it shuts down.

Once the key and the plaintext are known, the PC can send the same frame to
turn the GamePad on (start-up option, "turn on GamePad" button, back on after
a PC restart).
