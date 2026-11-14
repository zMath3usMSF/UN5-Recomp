#!/usr/bin/env python3
"""vu1_manifest_build.py -- (dev tool) decompose the VU1 microcode images dumped by the runtime
(PS2X_VUMICRO=1) into segments that live in the game's own files, so the images can be rebuilt from the
user's disc without committing any game code. Output: games/un5/vu1_programs.json (offsets + hashes only).

Usage: vu1_manifest_build.py --dumps vumicro --src elf=SLES_556.05 --src ADV=ADV.BIN ... --out vu1_programs.json
"""
import argparse, glob, hashlib, json, sys
from pathlib import Path

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dumps', required=True)
    ap.add_argument('--src', action='append', required=True, help='name=path')
    ap.add_argument('--out', required=True)
    ap.add_argument('--seed', type=int, default=32)
    a = ap.parse_args()
    srcs = {}
    for s in a.src:
        n, p = s.split('=', 1)
        srcs[n] = Path(p).read_bytes()
    prefix = {'vumicro': 'vu1', 'vu0micro': 'vu0'}
    images = []
    unresolved = 0
    for f in sorted(glob.glob(a.dumps + '/vu*micro_*.bin')):
        name = Path(f).stem
        unit, h = name.split('_')
        d = Path(f).read_bytes()
        segs = []
        o = 0
        while o < len(d):
            if not any(d[o:o + 8]):
                o += 8
                continue
            best = None
            for sn, sd in srcs.items():
                seed = d[o:o + a.seed]
                pos = sd.find(seed)
                while pos >= 0:
                    n = a.seed
                    while o + n < len(d) and pos + n < len(sd) and d[o + n] == sd[pos + n]:
                        n += 1
                    n &= ~7
                    if best is None or n > best[2]:
                        best = (sn, pos, n)
                    pos = sd.find(seed, pos + 1)
            if best is None:
                unresolved += 1
                segs.append({'at': o, 'src': None, 'bytes': 8})
                o += 8
                continue
            segs.append({'at': o, 'src': best[0], 'off': best[1], 'len': best[2]})
            o += best[2]
        images.append((unit, h, segs, d))
    out = {
        '_comment': 'VU1/VU0 microcode images of the game as (source file, offset, length) segments. games/un5/vu1_programs.py rebuilds them from the own disc files of the user; nothing here is game content. "patch" = words the game writes at run time (not on the disc).',
        'sources': {n: {'size': len(v), 'sha256': hashlib.sha256(v).hexdigest()} for n, v in srcs.items()},
        'images': [],
    }
    for unit, h, segs, d in images:
        entries = []
        t = Path(a.dumps) / f'{unit}_{h}.txt'
        if t.exists():
            entries = [l.strip() for l in t.read_text().split() if l.strip()]
        img = {'unit': unit, 'hash': h, 'entries': entries, 'seg': [], 'patch': []}
        for s in segs:
            if s['src'] is None:
                img['patch'].append([s['at'], d[s['at']:s['at'] + 8].hex()])
            else:
                img['seg'].append([s['at'], s['src'], s['off'], s['len']])
        out['images'].append(img)
    Path(a.out).write_text(json.dumps(out, separators=(',', ':')))
    print('images', len(images), 'patched words', unresolved, 'bytes', Path(a.out).stat().st_size)

if __name__ == '__main__':
    main()
