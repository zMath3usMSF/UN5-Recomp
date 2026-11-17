"""Find the backgrounds of the Ultimate Jutsu scenes (DATA/ROFS/STR) and how much
they must be stretched for 16:9.

STR/xxxE.CCS holds the assets (models), STR/xxx.CCS the animation stream:
CameraFrame 0x502 (pos, Euler XYZ degrees, unk, fov) and ObjectFrame 0x101
(pos, Euler ZYX degrees, scale, opacity) per frame.  Every flat model of the asset file is
projected with the camera of every frame; a background is a plane that covers
the whole 4:3 screen.  For each one the smallest stretch of one of its in-plane
axes (or of both) that also covers the 16:9 screen in all those frames is
searched.

usage: ccs_ujbg.py ROFS_DIR [NAME ...] [--json OUT]  (NAME = D01_10 ...; default all)
--json writes {asset base: {model: {mesh: [axis or 'both', factor]}}} for ccs_widen.py
"""
import glob
import json
import math
import os
import re
import struct
import sys

import ccslib
from ccs_stream import BITS

WIDE = 4 / 3          # 16:9 half width in 4:3 NDC units
MAX_VERTS = 64
MIN_FRAMES = 2        # a plane covering the screen for a single frame is a flash, not a background
MARGIN = 0.05
FOV_HORIZONTAL = True


def euler_xyz(rx, ry, rz):
    """Blender XYZ Euler (degrees) -> 3x3 matrix R = Rz @ Ry @ Rx."""
    cx, sx = math.cos(math.radians(rx)), math.sin(math.radians(rx))
    cy, sy = math.cos(math.radians(ry)), math.sin(math.radians(ry))
    cz, sz = math.cos(math.radians(rz)), math.sin(math.radians(rz))
    return [[cz * cy, cz * sy * sx - sz * cx, cz * sy * cx + sz * sx],
            [sz * cy, sz * sy * sx + cz * cx, sz * sy * cx - cz * sx],
            [-sy, cy * sx, cy * cx]]


def euler_zyx(rx, ry, rz):
    """Object rotation (Blender 'ZYX' order, like the importer's bones): R = Rx @ Ry @ Rz."""
    a = euler_xyz(rx, 0, 0)
    b = euler_xyz(0, ry, 0)
    c = euler_xyz(0, 0, rz)
    mm = lambda p, q: [[sum(p[i][k] * q[k][j] for k in range(3)) for j in range(3)] for i in range(3)]
    return mm(mm(a, b), c)


def mul(a, v):
    return [a[0][0] * v[0] + a[0][1] * v[1] + a[0][2] * v[2],
            a[1][0] * v[0] + a[1][1] * v[1] + a[1][2] * v[2],
            a[2][0] * v[0] + a[2][1] * v[1] + a[2][2] * v[2]]


def mulT(a, v):
    return [a[0][0] * v[0] + a[1][0] * v[1] + a[2][0] * v[2],
            a[0][1] * v[0] + a[1][1] * v[1] + a[2][1] * v[2],
            a[0][2] * v[0] + a[1][2] * v[1] + a[2][2] * v[2]]


def hull(pts):
    pts = sorted(set(pts))
    if len(pts) < 3:
        return pts
    cross = lambda o, a, b: (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])
    lo, hi = [], []
    for p in pts:
        while len(lo) >= 2 and cross(lo[-2], lo[-1], p) <= 0:
            lo.pop()
        lo.append(p)
    for p in reversed(pts):
        while len(hi) >= 2 and cross(hi[-2], hi[-1], p) <= 0:
            hi.pop()
        hi.append(p)
    return lo[:-1] + hi[:-1]


def inside(poly, p):
    n = len(poly)
    if n < 3:
        return False
    for i in range(n):
        a, b = poly[i], poly[(i + 1) % n]
        if (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]) < 0:
            return False
    return True


GRID43 = [(x / 4, y / 3) for x in range(-4, 5) for y in range(-3, 4)]
GRID169 = [(s * (1 + k / 6 * (WIDE - 1)), y / 3) for s in (-1, 1) for k in range(1, 7) for y in range(-3, 4)]


class Scene:
    def __init__(self, anim_path, asset_path):
        self.adata, _ = ccslib.load(anim_path)
        self.anim = ccslib.CCS(self.adata)
        self.edata, _ = ccslib.load(asset_path)
        self.asset = ccslib.CCS(self.edata)
        an = self.anim.names
        self.aname = lambda i: an[i][0] if 0 < i < len(an) else ''
        # object name -> [parent name, model name]: the parent comes from the
        # ExternalObject (0x0A00) of the animation file, the model from the
        # Object (0x0100) of the asset file
        en = self.asset.names
        ename = lambda i: en[i][0] if 0 < i < len(en) else ''
        self.objects = {}
        for c in self.asset.chunks:
            if c.type == 0x0100:
                par, mdl = struct.unpack_from('<II', self.edata, c.off + 4)
                self.objects[c.name] = [ename(par), ename(mdl)]
        for c in self.anim.chunks:
            if c.type == 0x0A00:
                par = self.aname(struct.unpack_from('<I', self.adata, c.off + 4)[0])
                if par:
                    self.objects.setdefault(c.name, ['', ''])[0] = par
            elif c.type == 0x2000:
                self.objects.setdefault(c.name, ['', ''])
        # flat models of the asset file: name -> list of (mesh, verts in units)
        self.flat = {}
        for c in self.asset.models():
            m = ccslib.parse_model(self.asset, c)
            u = m['scale'] / 4096
            for me in m['meshes']:
                if me.count > MAX_VERTS:
                    continue
                v = ccslib.verts(self.asset, me)
                axes = [j for j in range(3) if len({p[j] for p in v}) == 1]
                if len(axes) == 1 and len(v) >= 3:
                    self.flat.setdefault(c.name, []).append((me, [[p[0] * u, p[1] * u, p[2] * u] for p in v], axes[0]))
        self.frames = self._frames()

    def _frames(self):
        d = self.adata
        frames, frame = [], None
        objs, cam = {}, None
        for c in self.anim.chunks:
            if c.type == 0xFF01:
                if frame is not None and cam:
                    frames.append((frame, dict(cam), {k: dict(v) for k, v in objs.items()}))
                frame = struct.unpack_from('<i', d, c.off)[0]
                if frame < 0:
                    break
            elif c.type == 0x0502:
                flags = struct.unpack_from('<I', d, c.off + 4)[0]
                r = c.off + 8
                cam = dict(cam or {'p': [0, 0, 0], 'r': [0, 0, 0], 'fov': 45.0})
                cam['p'], cam['r'] = list(cam['p']), list(cam['r'])
                for bit, (key, i) in [(0x2, ('p', 0)), (0x4, ('p', 1)), (0x8, ('p', 2)), (0x10, ('r', 0)),
                                      (0x20, ('r', 1)), (0x40, ('r', 2)), (0x80, ('u', 0)), (0x100, ('fov', 0))]:
                    if not flags & bit:
                        val = struct.unpack_from('<f', d, r)[0]
                        r += 4
                        if key in ('p', 'r'):
                            cam[key][i] = val
                        else:
                            cam[key] = val
            elif c.type == 0x0101:
                idx, flags = struct.unpack_from('<II', d, c.off)
                o = objs.setdefault(self.aname(idx), {'px': 0, 'py': 0, 'pz': 0, 'rx': 0, 'ry': 0, 'rz': 0,
                                                      'sx': 1, 'sy': 1, 'sz': 1, 'op': 1})
                r = c.off + 8
                for bit, f in BITS:
                    if not flags & bit:
                        o[f] = struct.unpack_from('<f', d, r)[0]
                        r += 4
                o['seen'] = frame
        return frames

    def world(self, name, objs, depth=0):
        o = objs.get(name)
        if o is None or depth > 16:
            return None
        R = euler_zyx(o['rx'], o['ry'], o['rz'])
        S = (o['sx'], o['sy'], o['sz'])
        T = [o['px'], o['py'], o['pz']]
        local = lambda v: [a + b for a, b in zip(mul(R, [v[0] * S[0], v[1] * S[1], v[2] * S[2]]), T)]
        par = self.objects.get(name, ('', ''))[0]
        parent = self.world(par, objs, depth + 1) if par and par in objs else None
        return (lambda v: parent(local(v))) if parent else local

    @staticmethod
    def project(cam, p):
        R = euler_xyz(*cam['r'])
        q = mulT(R, [p[0] - cam['p'][0], p[1] - cam['p'][1], p[2] - cam['p'][2]])
        if q[2] > -1e-3:
            return None
        t = math.tan(math.radians(cam['fov']) / 2)
        tx, ty = (t, t * 3 / 4) if FOV_HORIZONTAL else (t * 4 / 3, t)
        return (q[0] / -q[2] / tx, q[1] / -q[2] / ty)

    def coverage(self, cam, fn, verts):
        pts = []
        for v in verts:
            p = self.project(cam, fn(v))
            if p is None:
                return None
            pts.append(p)
        poly = hull(pts)
        c43 = sum(inside(poly, g) for g in GRID43) / len(GRID43)
        c169 = sum(inside(poly, g) for g in GRID169) / len(GRID169)
        return c43, c169

    def backgrounds(self):
        """{model: {'frames': n, 'objects': set, 'need': factor per stretch mode}}"""
        out = {}
        for obj, (par, mdl) in self.objects.items():
            if mdl not in self.flat:
                continue
            for mi, (me, verts, flat) in enumerate(self.flat[mdl]):
                inplane = [j for j in range(3) if j != flat]
                hits = []
                for frame, cam, objs in self.frames:
                    o = objs.get(obj)
                    if not o or o.get('seen') != frame or o['op'] <= 0.01:
                        continue
                    fn = self.world(obj, objs)
                    cov = self.coverage(cam, fn, verts)
                    if cov and cov[0] >= 0.999:
                        hits.append((frame, cam, fn, cov[1]))
                if not hits:
                    continue
                rec = out.setdefault((mdl, mi), {'frames': 0, 'objects': set(), 'min169': 1.0, 'need': {}})
                rec['frames'] += len(hits)
                rec['objects'].add(obj)
                rec['min169'] = min(rec['min169'], min(h[3] for h in hits))
                if rec['min169'] >= 0.999:
                    continue
                for mode in (inplane[0], inplane[1], 'both'):
                    f = self.min_factor(hits, verts, mode)
                    rec['need'][mode] = max(rec['need'].get(mode, 0), f) if f else None
        return out

    def min_factor(self, hits, verts, mode):
        for i in range(1, 41):
            f = 1 + i * 0.05
            sv = [[v[j] * (f if mode == 'both' or mode == j else 1) for j in range(3)] for v in verts]
            if all((cov := self.coverage(cam, fn, sv)) and cov[1] >= 0.999 for _, cam, fn, _ in hits):
                return round(f, 2)
        return None


def scenes(root, only):
    for asset in sorted(glob.glob(os.path.join(root, 'STR', '*E.CCS'))):
        base = os.path.basename(asset)[:-5]
        anim = os.path.join(root, 'STR', base + '.CCS')
        if os.path.exists(anim) and (not only or base in only):
            yield base, anim, asset


def choose(need):
    """Prefer stretching one in-plane axis; both when no single axis is enough."""
    single = [(f, ax) for ax, f in need.items() if ax != 'both' and f]
    if single:
        f, ax = min(single)
        return ax, round(f + MARGIN, 2)
    if need.get('both'):
        return 'both', round(need['both'] + MARGIN, 2)
    return None


def main():
    args = sys.argv[1:]
    out_json = None
    if '--json' in args:
        i = args.index('--json')
        out_json = args[i + 1]
        del args[i:i + 2]
    root = args[0]
    table = {}
    for base, anim, asset in scenes(root, set(args[1:])):
        try:
            sc = Scene(anim, asset)
            bgs = sc.backgrounds()
        except Exception as e:  # noqa: BLE001
            print(f'{base}: ERROR {e!r}')
            continue
        for (mdl, mi), r in sorted(bgs.items()):
            need = ' '.join(f'{"xyz"[k] if k != "both" else "both"}={v}' for k, v in r['need'].items())
            pick = choose(r['need']) if r['min169'] < 0.999 and r['frames'] >= MIN_FRAMES else None
            print(f'{base:8s} {mdl:24s} m{mi} frames={r["frames"]:4d} 16:9cov={r["min169"]:.2f} {need} -> {pick}  {sorted(r["objects"])}')
            if pick:
                table.setdefault(base + 'E', {}).setdefault(mdl, {})[str(mi)] = list(pick)
    if out_json:
        with open(out_json, 'w') as fp:
            json.dump(table, fp, indent=1, sort_keys=True)


if __name__ == '__main__':
    main()
