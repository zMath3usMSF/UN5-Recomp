"""Dump models of a CCS: name, mesh vertex counts and XY bounds."""
import sys
from collections import Counter
import ccslib

for path in sys.argv[1:]:
    data, gz = ccslib.load(path)
    ccs = ccslib.CCS(data)
    print(f'== {path} ver={ccs.version:#x} gz={gz} chunks={len(ccs.chunks)} '
          + ' '.join(f'{t:04x}:{n}' for t, n in sorted(Counter(c.type for c in ccs.chunks).items()))
          + ' resync:' + ','.join(f'{c.type:04x}@{c.off:x}' for c in ccs.resyncs))
    for c in ccs.models():
        m = ccslib.parse_model(ccs, c)
        line = f'  {c.index:4d} {c.name:30s} t={m["type"]} f={m["flags"]} s={m["scale"]:g}'
        ok = 'end' in m and m['end'] == c.off + c.size
        for me in m['meshes']:
            v = ccslib.verts(ccs, me)
            xs = [a[0] for a in v]; ys = [a[1] for a in v]; zs = [a[2] for a in v]
            line += f' [{me.count}v x{min(xs)}..{max(xs)} y{min(ys)}..{max(ys)} z{min(zs)}..{max(zs)}]'
        print(line + ('' if ok or not m['meshes'] else '  !size'))
