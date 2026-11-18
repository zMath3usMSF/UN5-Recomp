"""Find the screen overlays of the Ultimate Jutsu scenes (speed lines, frames, rings...)
that were sized for a 4:3 screen and leave the sides empty in 16:9.

Unlike ccs_ujbg.py (planes that cover the whole 4:3 screen), an overlay can have any
shape: a ring, a fan of lines.  An overlay is a flat model facing the camera (FACING) whose
projection reaches both side edges of the 4:3 screen (|x| >= EDGE in NDC) in at least
MIN_FRAMES frames.  It is stretched by 4/3 along the in-plane axis that maps to the
screen horizontal, around the model origin: the overlay then spans 16:9 the way it
spanned 4:3 (like a 4:3 picture stretched to 16:9).

usage: ccs_ujoverlay.py ROFS_DIR [NAME ...] [--json OUT]
"""
import json
import sys

import ccs_ujbg as U

U.MAX_VERTS = 2000
EDGE = 0.95
MIN_FRAMES = 2
FACTOR = 4 / 3


def screen_axis(sc, cam, fn, verts, flat):
    """In-plane local axis (0/1/2) whose direction projects most horizontally."""
    best, ax = -1.0, None
    o = fn([0.0, 0.0, 0.0])
    po = sc.project(cam, o)
    if po is None:
        return None
    for j in range(3):
        if j == flat:
            continue
        span = max(abs(v[j]) for v in verts) or 1.0
        e = [0.0, 0.0, 0.0]
        e[j] = span * 0.5
        p = sc.project(cam, fn(e))
        if p is None:
            continue
        dx, dy = abs(p[0] - po[0]), abs(p[1] - po[1]) * 0.75
        h = dx / (dx + dy + 1e-9)
        if h > best:
            best, ax = h, j
    return ax if best > 0.7 else 'both'


FACING = 0.85  # |cos| entre a normal do plano e o eixo da camera (~30 graus)


def facing(sc, cam, fn, flat):
    """The plane faces the camera (normal close to the view axis), so it is a screen
    overlay and not a floor/wall of the scene seen at an angle."""
    o = fn([0.0, 0.0, 0.0])
    e = [0.0, 0.0, 0.0]
    e[flat] = 1.0
    w = fn(e)
    n = [w[i] - o[i] for i in range(3)]
    ln = sum(c * c for c in n) ** 0.5
    if ln < 1e-9:
        return False
    R = U.euler_xyz(*cam['r'])
    view = [-R[0][2], -R[1][2], -R[2][2]]  # camera looks down its local -Z
    return abs(sum(n[i] * view[i] for i in range(3))) / ln >= FACING


def overlays(sc):
    out = {}
    for obj, (par, mdl) in sc.objects.items():
        if mdl not in sc.flat:
            continue
        for mi, (me, verts, flat) in enumerate(sc.flat[mdl]):
            hits, axes = 0, {}
            for frame, cam, objs in sc.frames:
                o = objs.get(obj)
                if not o or o.get('seen') != frame or o['op'] <= 0.01:
                    continue
                fn = sc.world(obj, objs)
                pts = [sc.project(cam, fn(v)) for v in verts]
                if None in pts:
                    continue
                xs = [p[0] for p in pts]
                if min(xs) <= -EDGE and max(xs) >= EDGE and facing(sc, cam, fn, flat):
                    hits += 1
                    ax = screen_axis(sc, cam, fn, verts, flat)
                    if ax is not None:
                        axes[ax] = axes.get(ax, 0) + 1
            if hits >= MIN_FRAMES and axes:
                ax = max(axes, key=axes.get)
                rec = out.setdefault((mdl, mi), {'frames': 0, 'axes': {}, 'objects': set(), 'verts': len(verts)})
                rec['frames'] += hits
                rec['objects'].add(obj)
                for k, n in axes.items():
                    rec['axes'][k] = rec['axes'].get(k, 0) + n
    return out


def main():
    args = sys.argv[1:]
    out_json = None
    if '--json' in args:
        i = args.index('--json')
        out_json = args[i + 1]
        del args[i:i + 2]
    root = args[0]
    table = {}
    for base, anim, asset in U.scenes(root, set(args[1:])):
        try:
            sc = U.Scene(anim, asset)
            ov = overlays(sc)
        except Exception as e:  # noqa: BLE001
            print(f'{base}: ERROR {e!r}')
            continue
        for (mdl, mi), r in sorted(ov.items()):
            ax = max(r['axes'], key=r['axes'].get)
            print(f'{base:8s} {mdl:24s} m{mi} {r["verts"]:4d}v frames={r["frames"]:4d} axis={ax} {r["axes"]} {sorted(r["objects"])}')
            table.setdefault(base + 'E', {}).setdefault(mdl, {})[str(mi)] = [ax, round(FACTOR, 4)]
    if out_json:
        with open(out_json, 'w') as fp:
            json.dump(table, fp, indent=1, sort_keys=True)


if __name__ == '__main__':
    main()
