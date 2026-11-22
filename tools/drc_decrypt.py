#!/usr/bin/env python3
"""Decrypts a monitor-mode capture (drcctl sniff --pcap) of a Wii U <-> GamePad
session, given the console's GamePad network PSK (64 hex chars, from
`drcctl wiiu-pair`).

It finds the WPA2 4-way handshake (Nintendo variant: PTK rotated 3 bytes to
the left), derives the temporal key and CCMP-decrypts every data frame between
the console and the pad. Output: a pcap of the decrypted IPv4 packets
(LINKTYPE_RAW). Each packet timestamp is the radio TSF in microseconds.

usage: drc_decrypt.py capture.pcap PSK_HEX out.pcap [earlier_capture.pcap]
(the optional earlier capture supplies the handshake when the session started before `capture`)
Requires pycryptodome.
"""
import hashlib
import hmac
import struct
import sys

from Crypto.Cipher import AES


def frames(path):
    d = open(path, 'rb').read()
    o = 24
    while o + 16 <= len(d):
        _, _, il, _ = struct.unpack_from('<IIII', d, o)
        o += 16
        rec = d[o:o + il]
        o += il
        rl = struct.unpack_from('<H', rec, 2)[0]
        tsf = struct.unpack_from('<Q', rec, 8)[0]
        yield tsf, rec[rl:]


def prf_sha1(key, label, data, n):
    out = b''
    i = 0
    while len(out) < n:
        out += hmac.new(key, label + b'\0' + data + bytes([i]), hashlib.sha1).digest()
        i += 1
    return out[:n]


def hdr_len(f):
    fc0, fc1 = f[0], f[1]
    n = 24
    if (fc1 & 3) == 3:
        n += 6
    if fc0 & 0x80:  # QoS
        n += 2
        if fc1 & 0x80:
            n += 4
    return n


def main():
    src, psk_hex, dst = sys.argv[1:4]
    pmk = bytes.fromhex(psk_hex)
    anonce = {}  # (ap, sta) -> nonce
    keys = {}    # (ap, sta) -> tk
    out = open(dst, 'wb')
    out.write(struct.pack('<IHHiIII', 0xa1b2c3d4, 2, 4, 0, 0, 65535, 101))
    stats = {'dec': 0, 'bad': 0, 'nokey': 0}
    last_sc = {}
    sources = ([(p, False) for p in sys.argv[4:5]]) + [(src, True)]
    for path, emit in sources:
      for tsf, f in frames(path):
          if len(f) < 24 or ((f[0] >> 2) & 3) != 2:
              continue
          fc1 = f[1]
          a1, a2, a3 = f[4:10], f[10:16], f[16:22]
          if fc1 & 2:      # FromDS: AP -> STA
              ap, sta = a2, a1
          elif fc1 & 1:    # ToDS: STA -> AP
              ap, sta = a1, a2
          else:
              continue
          h = hdr_len(f)
          body = f[h:]
          if not (fc1 & 0x40):
              # Clear frame: EAPOL-Key nonces.
              if len(body) > 8 + 4 + 49 and body[6:8] == b'\x88\x8e' and body[9] == 3:
                  k = body[8:]
                  info = struct.unpack_from('>H', k, 5)[0]
                  nonce = k[17:49]
                  if fc1 & 2 and (info & 0x0100) == 0 and (info & 0x0080):  # M1 (ACK, no MIC)
                      anonce[(ap, sta)] = nonce
                  elif (fc1 & 1) and (info & 0x0100) and not (info & 0x0200) and nonce != bytes(32):  # M2
                      an = anonce.get((ap, sta))
                      if an:
                          lo, hi = sorted([ap, sta])
                          n1, n2 = sorted([an, nonce])
                          ptk = prf_sha1(pmk, b'Pairwise key expansion', lo + hi + n1 + n2, 48)
                          ptk = ptk[3:] + ptk[:3]  # Nintendo: rotate 3 bytes left
                          keys[(ap, sta)] = ptk[32:48]
                          print(f'handshake {ap.hex(":")} <-> {sta.hex(":")} at TSF {tsf}: key derived')
              continue
          # Retransmissions (retry bit) carry the same sequence control: keep one copy.
          sc_key = (bytes(a2), bytes(a1), (f[24] & 0x0f) if f[0] & 0x80 else 16)
          sc_val = struct.unpack_from('<H', f, 22)[0]
          if fc1 & 0x08 and last_sc.get(sc_key) == sc_val:
              stats['dup'] = stats.get('dup', 0) + 1
              continue
          last_sc[sc_key] = sc_val
          tk = keys.get((ap, sta))
          if not tk or len(body) < 16:
              stats['nokey'] += 1
              continue
          pn = bytes([body[7], body[6], body[5], body[4], body[1], body[0]])
          prio = (f[24] & 0x0f) if f[0] & 0x80 else 0
          nonce = bytes([prio]) + a2 + pn
          fc = bytes([f[0] & 0x8f, (fc1 & 0xc7) | 0x40])
          sc = struct.pack('<H', struct.unpack_from('<H', f, 22)[0] & 0x000f)
          aad = fc + a1 + a2 + a3 + sc
          if (fc1 & 3) == 3:
              aad += f[24:30]
          if f[0] & 0x80:
              aad += bytes([prio, 0])
          c = AES.new(tk, AES.MODE_CCM, nonce=nonce, mac_len=8)
          c.update(aad)
          try:
              plain = c.decrypt_and_verify(body[8:-8], body[-8:])
          except ValueError:
              stats['bad'] += 1
              continue
          if not emit:
              continue
          stats['dec'] += 1
          if plain[:3] == b'\xaa\xaa\x03' and plain[6:8] == b'\x08\x00':
              ip = plain[8:]
              out.write(struct.pack('<IIII', tsf // 1000000, tsf % 1000000, len(ip), len(ip)))
              out.write(ip)
          else:
              print(f'non-IP frame {ap.hex(":")}->{sta.hex(":")} TSF {tsf}: {plain.hex()}')
    print(stats)


if __name__ == '__main__':
    main()
