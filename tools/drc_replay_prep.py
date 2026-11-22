#!/usr/bin/env python3
"""Extracts the console's video stream (vstrm packets and video format
packets) from a decrypted session (drc_decrypt.py output) into a replay file
the app can send to the GamePad as is (diagnostics: is our transport or our
encoder the problem?).

Starts at the first IDR frame after `skip_s` seconds; keeps `dur_s` seconds.
Record format (little endian): u32 time_us (from the first record, capture
radio time), u16 dst_port, u16 length, payload.

usage: drc_replay_prep.py decrypted.pcap out.bin [skip_s=0] [dur_s=60]
"""
import struct
import sys


def main():
    src, dst = sys.argv[1], sys.argv[2]
    skip = float(sys.argv[3]) if len(sys.argv) > 3 else 0
    dur = float(sys.argv[4]) if len(sys.argv) > 4 else 60
    d = open(src, 'rb').read()
    o = 24
    recs = []
    t_first = None
    t0 = None
    while o + 16 <= len(d):
        s, us, il, _ = struct.unpack_from('<IIII', d, o)
        o += 16
        ip = d[o:o + il]
        o += il
        if len(ip) < 28 or ip[9] != 17:
            continue
        ihl = (ip[0] & 15) * 4
        sp, dp = struct.unpack_from('>HH', ip, ihl)
        pl = ip[ihl + 8:]
        t = s * 1000000 + us
        if t_first is None:
            t_first = t
        is_v = dp == 50120 and len(pl) >= 16
        is_f = dp == 50121 and len(pl) >= 8 and (pl[0] >> 2) & 1
        if not (is_v or is_f):
            continue
        if t0 is None:
            # first packet of an IDR frame after the skip
            if not (is_v and (pl[2] & 0x40) and 0x80 in pl[8:16] and t - t_first >= skip * 1e6):
                continue
            t0 = t
        if t - t0 > dur * 1e6:
            break
        if t < t0:
            continue
        recs.append((t - t0, dp, pl))
    with open(dst, 'wb') as f:
        for rel, dp, pl in recs:
            f.write(struct.pack('<IHH', rel, dp, len(pl)))
            f.write(pl)
    nv = sum(1 for r in recs if r[1] == 50120)
    print(f'{len(recs)} records ({nv} vstrm), {recs[-1][0] / 1e6:.1f} s' if recs else 'nothing found')


if __name__ == '__main__':
    main()
