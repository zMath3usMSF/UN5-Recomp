"""Dump object/camera controllers of the animations of a CCS (objects matching a regex)."""
import re
import struct
import sys
import ccslib

path, pat = sys.argv[1], re.compile(sys.argv[2] if len(sys.argv) > 2 else '.', re.I)
data, _ = ccslib.load(path)
ccs = ccslib.CCS(data)
nm = lambda i: ccs.names[i][0] if i < len(ccs.names) else f'#{i}'
rng = lambda keys: ' '.join(f'{min(v[j] for v in keys.values()):.2f}..{max(v[j] for v in keys.values()):.2f}' for j in range(len(next(iter(keys.values()))))) if keys else '-'
for c in ccs.chunks:
    if c.type != 0x0700:
        continue
    print(f'ANIM {c.name} frames={struct.unpack_from("<I", data, c.off + 4)[0]}')
    for t, q, f in ccslib.anim_subchunks(ccs, c):
        if t == 0x0102:
            o = ccslib.object_controller(data, q)
            if pat.search(nm(o['obj'])):
                print(f'  {nm(o["obj"]):26s} pos[{rng(o["pos"])}] rot[{rng(o["rot"])}] q{len(o["quat"])} scale[{rng(o["scale"])}] keys p{len(o["pos"])} s{len(o["scale"])}')
        elif t == 0x0503:
            print(f'  CAMERA ctrl {nm(struct.unpack_from("<I", data, q)[0])}')
