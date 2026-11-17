"""Compare rigid model vertices of two CCS files by model name."""
import sys
import ccslib


def meshes(path):
    data, _ = ccslib.load(path)
    ccs = ccslib.CCS(data)
    out = {}
    for c in ccs.models():
        m = ccslib.parse_model(ccs, c)
        out[c.name] = (m, [ccslib.verts(ccs, me) for me in m['meshes']])
    return out


a, b = meshes(sys.argv[1]), meshes(sys.argv[2])
print(f'models: {len(a)} vs {len(b)}; only in A: {sorted(set(a)-set(b))[:20]} only in B: {sorted(set(b)-set(a))[:20]}')
for name in a:
    if name not in b:
        continue
    (ma, va), (mb, vb) = a[name], b[name]
    if va == vb and ma['scale'] == mb['scale']:
        continue
    print(f'{name}: scale {ma["scale"]} -> {mb["scale"]}')
    for i, (x, y) in enumerate(zip(va, vb)):
        if x != y:
            ratios = sorted({round(q[0] / p[0], 3) for p, q in zip(x, y) if p[0]})
            print(f'  mesh{i} {len(x)}v A x{min(p[0] for p in x)}..{max(p[0] for p in x)} y{min(p[1] for p in x)}..{max(p[1] for p in x)} z{min(p[2] for p in x)}..{max(p[2] for p in x)}'
                  f' -> B x{min(p[0] for p in y)}..{max(p[0] for p in y)} y{min(p[1] for p in y)}..{max(p[1] for p in y)} z{min(p[2] for p in y)}..{max(p[2] for p in y)} xratio={ratios[:6]}')
