"""List flat, few-vertex rigid models (background candidates) of CCS files."""
import sys
import ccslib

for path in sys.argv[1:]:
    data, _ = ccslib.load(path)
    ccs = ccslib.CCS(data)
    print(f'== {path}')
    for c in ccs.models():
        m = ccslib.parse_model(ccs, c)
        for i, me in enumerate(m['meshes']):
            v = ccslib.verts(ccs, me)
            ext = [(min(p[k] for p in v), max(p[k] for p in v)) for k in range(3)]
            w = (ext[0][1] - ext[0][0]) * m['scale'] / 4096
            h = (ext[2][1] - ext[2][0]) * m['scale'] / 4096
            flat = ext[1][0] == ext[1][1]
            if me.count > 64 or w < 50:
                continue
            asp = w / h if h else 0
            print(f'  {c.name:28s} m{i} {me.count:3d}v flat={int(flat)} w={w:7.1f} h={h:7.1f} asp={asp:5.2f} cx={(ext[0][0]+ext[0][1])/2:6.0f} y={ext[1]} cz={(ext[2][0]+ext[2][1])/2:6.0f}')
