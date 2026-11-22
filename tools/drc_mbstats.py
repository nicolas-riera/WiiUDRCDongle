#!/usr/bin/env python3
"""Per-frame macroblock statistics of a GamePad H.264 stream, from
`ffmpeg -threads 1 -debug qp+mb_type` output (stderr).

usage: ffmpeg -hide_banner -threads 1 -debug qp+mb_type -i x.h264 -f null - 2> dbg.txt
       drc_mbstats.py dbg.txt
Legend (ffmpeg): S skip, > forward P, I intra16x16, i intra4x4, A intra8x8;
partition suffix: - 16x8, | 8x16, + 8x8.
"""
import collections
import re
import sys

MB_W, MB_H = 54, 30
tok = re.compile(r'(\d+)([A-Za-z>< ])([-|+ =]?)')


def main():
    frames = []
    cur = None
    for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
        if 'New frame, type:' in line:
            if cur:
                frames.append(cur)
            cur = {'type': line.strip().split()[-1], 'mbs': []}
            continue
        if cur is None or '] ' not in line:
            continue
        body = line.split('] ', 1)[1].rstrip('\n')
        # ffmpeg prints a QP map then a type map; with qp+mb_type each token is "<qp><type><part>"
        for m in re.finditer(r'\s*(\d+)([SI>i<XAdD ])([-|+ ]?)', body):
            cur['mbs'].append((int(m.group(1)), m.group(2), m.group(3)))
    if cur:
        frames.append(cur)
    frames = [f for f in frames if len(f['mbs']) >= MB_W * MB_H]
    print(f'{len(frames)} frames with a full map')
    tot = collections.Counter()
    qps = collections.Counter()
    qp_ranges = []
    per_frame = []
    for f in frames:
        mbs = f['mbs'][:MB_W * MB_H]
        c = collections.Counter(t for _, t, _ in mbs)
        tot.update(c)
        qs = [q for q, t, _ in mbs if t != 'S']
        qps.update(qs)
        if qs:
            qp_ranges.append(max(qs) - min(qs))
        intra = c['I'] + c['i'] + c['A']
        per_frame.append((f['type'], c['S'], intra, c['>'], min(qs) if qs else 0, max(qs) if qs else 0))
    n = sum(tot.values())
    print('MB types:', {k: f'{v / n:.1%}' for k, v in tot.most_common()})
    print('QP (non-skip) distribution:', sorted(qps.items()))
    if qp_ranges:
        qp_ranges.sort()
        print(f'QP range inside a frame: median {qp_ranges[len(qp_ranges) // 2]} max {qp_ranges[-1]}')
    print('frames with no skip:', sum(1 for p in per_frame if p[1] == 0), '/', len(per_frame))
    # intra refresh pattern: where are intra MBs in mostly-static frames?
    print('\nfirst 60 frames: type skip intra inter qpmin qpmax')
    for p in per_frame[:60]:
        print('  ', p)


if __name__ == '__main__':
    main()
