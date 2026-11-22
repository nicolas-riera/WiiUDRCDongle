#!/usr/bin/env python3
"""Timing of a Wii U -> GamePad session against the console's own clock.

Maps the capture's receive TSF to the console TSF using the console's beacons
(timestamp field), then reports, in console-TSF microseconds, how far ahead of
its transmission each video frame, video-format packet and audio packet is
stamped.

usage: drc_timing.py raw_capture.pcap decrypted.pcap console_mac
"""
import bisect
import struct
import sys


def raw_frames(path):
    d = open(path, 'rb').read()
    o = 24
    while o + 16 <= len(d):
        _, _, il, _ = struct.unpack_from('<IIII', d, o)
        o += 16
        rec = d[o:o + il]
        o += il
        rl = struct.unpack_from('<H', rec, 2)[0]
        yield struct.unpack_from('<Q', rec, 8)[0], rec[rl:]


def ip_packets(path):
    d = open(path, 'rb').read()
    o = 24
    while o + 16 <= len(d):
        s, us, il, _ = struct.unpack_from('<IIII', d, o)
        o += 16
        ip = d[o:o + il]
        o += il
        if len(ip) < 28 or ip[9] != 17:
            continue
        ihl = (ip[0] & 15) * 4
        sp, dp = struct.unpack_from('>HH', ip, ihl)
        yield s * 1000000 + us, sp, dp, ip[ihl + 8:]


def stats(name, xs):
    if not xs:
        return
    xs = sorted(xs)
    q = lambda p: xs[min(len(xs) - 1, int(p * len(xs)))]
    print(f'{name}: n={len(xs)} min {xs[0]} p10 {q(.1)} median {q(.5)} p90 {q(.9)} max {xs[-1]}')


def main():
    raw, dec, mac = sys.argv[1], sys.argv[2], bytes.fromhex(sys.argv[3].replace(':', ''))
    # (rx_tsf, console_tsf) from beacons
    pts = []
    for rx, f in raw_frames(raw):
        if len(f) >= 32 and f[0] == 0x80 and f[10:16] == mac:
            pts.append((rx, struct.unpack_from('<Q', f, 24)[0]))
    pts.sort()
    rxs = [p[0] for p in pts]
    print(f'{len(pts)} console beacons')

    def console_tsf(rx):
        i = bisect.bisect_right(rxs, rx) - 1
        if i < 0:
            return None
        r0, c0 = pts[i]
        if rx - r0 > 2_000_000:
            return None
        return c0 + (rx - r0)

    def lead(ts, rx):
        c = console_tsf(rx)
        if c is None:
            return None
        d = (ts - c) & 0xffffffff
        return d - (1 << 32) if d >= 1 << 31 else d

    vid, vfmt, aud = [], [], []
    last_vid_ts = None
    vf_vs_vid = []
    aud_vs_vid = []
    for rx, sp, dp, pl in ip_packets(dec):
        if dp == 50120 and len(pl) >= 16 and pl[2] & 0x40:  # first packet of a frame
            ts = struct.unpack_from('>I', pl, 4)[0]
            last_vid_ts = ts
            v = lead(ts, rx)
            if v is not None:
                vid.append(v)
        elif dp == 50121 and len(pl) >= 12:
            ts = struct.unpack_from('<I', pl, 4)[0]
            if (pl[0] >> 2) & 1:
                body_ts = struct.unpack_from('<I', pl, 8)[0]
                v = lead(body_ts, rx)
                if v is not None:
                    vfmt.append(v)
                if last_vid_ts is not None:
                    vf_vs_vid.append(((body_ts - last_vid_ts + (1 << 31)) & 0xffffffff) - (1 << 31))
            else:
                v = lead(ts, rx)
                if v is not None:
                    aud.append(v)
                if last_vid_ts is not None:
                    aud_vs_vid.append(((ts - last_vid_ts + (1 << 31)) & 0xffffffff) - (1 << 31))
    print('(lead = stamped timestamp - console TSF at reception, us)')
    stats('video frame ts lead', vid)
    stats('video-format ts lead', vfmt)
    stats('audio ts lead', aud)
    stats('video-format ts - last video frame ts', vf_vs_vid)
    stats('audio ts - last video frame ts', aud_vs_vid)


if __name__ == '__main__':
    main()
