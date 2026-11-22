#!/usr/bin/env python3
"""Analyzes a decrypted Wii U <-> GamePad session (output of drc_decrypt.py):
video (vstrm) frame structure, sizes, flags, timestamps vs. radio TSF, audio
(astrm) headers and pacing, commands. Also writes the console's H.264 stream
with SPS/PPS/slice headers rebuilt the way the GamePad (and Vanilla) does, so
ffmpeg can decode it.

usage: drc_analyze.py decrypted.pcap [out_prefix]
"""
import collections
import struct
import sys

CONSOLE_PORTS = {50120: 'vstrm', 50121: 'astrm', 50123: 'cmd', 50110: 'msg'}
PAD_PORTS = {50020: 'vstrm(cam)', 50021: 'astrm(mic)', 50022: 'input', 50023: 'cmd', 50010: 'msg'}

# Vanilla's SPS/PPS for the GamePad stream (lib/gamepad/video.c).
PPS = bytes.fromhex('0000000168ee060ce8')


def packets(path):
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
        sport, dport = struct.unpack_from('>HH', ip, ihl)
        yield s * 1000000 + us, ip[12:16], ip[16:20], sport, dport, ip[ihl + 8:]


class BitWriter:
    def __init__(self):
        self.bits = []

    def u(self, v, n):
        self.bits += [(v >> (n - 1 - i)) & 1 for i in range(n)]

    def ue(self, v):
        v += 1
        n = v.bit_length()
        self.u(0, n - 1)
        self.u(v, n)

    def se(self, v):
        self.ue(2 * v - 1 if v > 0 else -2 * v)

    def bytes(self, trailing=True):
        b = list(self.bits)
        if trailing:
            b.append(1)
        while len(b) % 8:
            b.append(0)
        return bytes(int(''.join(map(str, b[i:i + 8])), 2) for i in range(0, len(b), 8))


def sps():
    w = BitWriter()
    w.u(0, 1); w.u(3, 2); w.u(7, 5)
    w.u(100, 8); w.u(0, 8); w.u(0x20, 8)
    w.ue(0); w.ue(1); w.ue(0); w.ue(0); w.u(0, 1); w.u(0, 1)
    w.ue(4); w.ue(2); w.ue(1); w.u(1, 1)
    w.ue(53); w.ue(29); w.u(1, 1); w.u(1, 1)
    w.u(1, 1); w.ue(0); w.ue(5); w.ue(0); w.ue(0)
    w.u(0, 1)  # no VUI
    return b'\0\0\0\1' + w.bytes()


def slice_header(idr, frame_num):
    # Same constants as Vanilla: 0x25b804ff (IDR) / 0x21e003ff | frame_num << 13.
    v = 0x25b804ff if idr else (0x21e003ff | ((frame_num & 0xff) << 13))
    return struct.pack('>I', v)


def escape(data):
    out = bytearray()
    z = 0
    for b in data:
        if z >= 2 and b <= 3:
            out.append(3)
            z = 0
        out.append(b)
        z = z + 1 if b == 0 else 0
    return bytes(out)


def main():
    src = sys.argv[1]
    prefix = sys.argv[2] if len(sys.argv) > 2 else src.rsplit('.', 1)[0]
    flows = collections.Counter()
    frames = []        # dicts per video frame
    cur = None
    ext_seen = collections.Counter()
    audio = []
    vfmt = []
    cmds = []
    h264 = open(prefix + '.h264', 'wb')
    frame_num = 0
    prev_seq = None
    lost = 0
    for t, sip, dip, sp, dp, pl in packets(src):
        flows[(sp, dp)] += 1
        if dp == 50120 and len(pl) >= 16:
            seq = ((pl[0] & 3) << 8) | pl[1]
            init, begin, cend, fend, hasts = [(pl[2] >> b) & 1 for b in (7, 6, 5, 4, 3)]
            size = ((pl[2] & 7) << 8) | pl[3]
            ts = struct.unpack_from('>I', pl, 4)[0]
            ext = pl[8:16]
            ext_seen[ext.hex()] += 1
            if prev_seq is not None and seq != (prev_seq + 1) % 1024:
                lost += 1
            prev_seq = seq
            if begin:
                if cur:
                    frames.append(cur)
                cur = {'t': t, 'ts': ts, 'init': init, 'idr': 0x80 in ext, 'ext': ext.hex(), 'bytes': 0, 'pkts': 0,
                       'chunks': [], 'data': bytearray(), 'tlast': t, 'seq0': seq}
            if cur is None:
                continue
            cur['bytes'] += size
            cur['pkts'] += 1
            cur['tlast'] = t
            cur['data'] += pl[16:16 + size]
            if cend:
                cur['chunks'].append(cur['bytes'])
            if fend:
                f = cur
                frames.append(f)
                cur = None
                if f['idr']:
                    frame_num = 0
                    h264.write(sps() + PPS)
                else:
                    frame_num += 1
                h264.write(b'\0\0\0\1' + slice_header(f['idr'], frame_num) + escape(bytes(f['data'])))
        elif dp == 50121 and len(pl) >= 8:
            fmt = pl[0] >> 5
            mono, vib, typ = (pl[0] >> 4) & 1, (pl[0] >> 3) & 1, (pl[0] >> 2) & 1
            seq = ((pl[0] & 3) << 8) | pl[1]
            size = struct.unpack_from('>H', pl, 2)[0]
            ts = struct.unpack_from('<I', pl, 4)[0]
            if typ:
                vfmt.append((t, seq, pl[8:8 + size].hex()))
            else:
                audio.append((t, seq, fmt, mono, vib, size, ts, pl[8:8 + size]))
        elif dp == 50123 or sp == 50123:
            cmds.append((t, sp, dp, pl.hex()))
    print('== UDP flows (src port -> dst port: packets)')
    for (sp, dp), n in sorted(flows.items(), key=lambda x: -x[1]):
        print(f'  {sp} -> {dp}: {n}')
    print(f'\n== video: {len(frames)} frames, vstrm seq gaps {lost}')
    if frames:
        sizes = sorted(f['bytes'] for f in frames)
        q = lambda p: sizes[min(len(sizes) - 1, int(p * len(sizes)))]
        dur = (frames[-1]['t'] - frames[0]['t']) / 1e6
        print(f'  duration {dur:.1f} s, {len(frames) / max(dur, 1e-9):.2f} fps, total {sum(sizes) * 8 / max(dur, 1e-9) / 1e6:.2f} Mbit/s')
        print(f'  frame bytes: min {sizes[0]} p10 {q(.1)} median {q(.5)} p90 {q(.9)} p99 {q(.99)} max {sizes[-1]}')
        print(f'  IDR frames: {sum(f["idr"] for f in frames)}, init flag: {sum(f["init"] for f in frames)}')
        print('  extended headers seen:', dict(ext_seen.most_common(10)))
        dts = [b['ts'] - a['ts'] for a, b in zip(frames, frames[1:])]
        print('  ts deltas (us):', collections.Counter(dts).most_common(8))
        # timestamp vs arrival (TSF) of the first packet
        lead = [((f['ts'] - f['t']) & 0xffffffff) for f in frames]
        lead = [x - (1 << 32) if x > (1 << 31) else x for x in lead]
        lead.sort()
        print(f'  ts - arrival TSF (us): min {lead[0]} median {lead[len(lead) // 2]} max {lead[-1]}')
        spans = sorted(f['tlast'] - f['t'] for f in frames)
        print(f'  first->last packet span (us): median {spans[len(spans) // 2]} max {spans[-1]}')
        chunk_counts = collections.Counter(len(f['chunks']) for f in frames)
        print('  chunks per frame:', dict(chunk_counts))
        with open(prefix + '_frames.csv', 'w') as o:
            o.write('arrival_tsf,ts,idr,init,bytes,packets,span_us,chunk_ends,ext\n')
            for f in frames:
                o.write(f"{f['t']},{f['ts']},{int(f['idr'])},{f['init']},{f['bytes']},{f['pkts']},{f['tlast'] - f['t']},"
                        f"{'/'.join(map(str, f['chunks']))},{f['ext']}\n")
    print(f'\n== audio: {len(audio)} packets, video-format packets {len(vfmt)}')
    if audio:
        print('  formats/mono/vib/size:', collections.Counter((a[2], a[3], a[4], a[5]) for a in audio).most_common(5))
        dt = [b[0] - a[0] for a, b in zip(audio, audio[1:])]
        dts = [(b[6] - a[6]) & 0xffffffff for a, b in zip(audio, audio[1:])]
        print('  arrival deltas (us):', collections.Counter(round(x, -2) for x in dt).most_common(6))
        print('  ts deltas (us):', collections.Counter(dts).most_common(6))
        lead = sorted((((a[6] - a[0]) & 0xffffffff) + (1 << 31)) % (1 << 32) - (1 << 31) for a in audio)
        print(f'  ts - arrival TSF (us): min {lead[0]} median {lead[len(lead) // 2]} max {lead[-1]}')
        seqs = [a[1] for a in audio]
        print('  seq steps:', collections.Counter((b - a) % 1024 for a, b in zip(seqs, seqs[1:])).most_common(4))
        with open(prefix + '_audio.raw', 'wb') as o:
            for a in audio:
                o.write(a[7])
    if vfmt:
        print('  first video-format packets:', vfmt[:3])
        vs = [v[1] for v in vfmt]
        print('  video-format seq steps:', collections.Counter((b - a) % 1024 for a, b in zip(vs, vs[1:])).most_common(4))
    print(f'\n== cmd: {len(cmds)} packets')
    for c in cmds[:40]:
        print(f'  {c[0]} {c[1]}->{c[2]} {c[3][:120]}')
    print(f'\nwrote {prefix}.h264, {prefix}_frames.csv, {prefix}_audio.raw')


if __name__ == '__main__':
    main()
