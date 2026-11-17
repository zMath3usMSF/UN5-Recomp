"""Stretch 4:3 menu backgrounds of UN5 CCS files horizontally for widescreen.

Background = flat rigid mesh (y constant, drawn in the XZ plane), few
vertices, about a full screen wide, roughly 4:3.  Its X coordinates are
multiplied by FACTOR around the model origin, like the UN6 mod did by hand
(MDL_mode_back, MDL_xb_back, MDL_back_panel, MDL_char_back01: x * 1.5).

Every language variant (NAME_F/_G/_I/_S/...) is processed too.  Originals
are copied once to <ROFS>/../ROFS_widescreen_backup/<rel path> and the patch
is always applied from that backup, so re-running is idempotent and
--restore puts the originals back.

usage: ccs_widen.py ROFS_DIR [--dry-run] [--restore] [--factor 1.5]
"""
import argparse
import gzip
import os
import shutil
import struct
import sys

import ccslib

FILES = ['BATTLEGAUGE', 'CMN/GAUGE', 'CHARSEL1', 'ADV/ADVGAUGE', 'VS', 'MODESEL1', 'TITLE', 'SHOP', 'HOME']

# model name -> factor (None = default), applied even when the heuristic misses
FORCE = {
    'MDL_back00': None,       # CHARSEL1: 4-vertex quad + 509 decoration vertices
    'MDL_charline1': None,    # VS (mod)
    'MDL_charline2': None,
    'MDL_title_char': 1.357,  # TITLE (mod used 1.357)
    'MDL_x_flash01': None,    # BATTLEGAUGE (mod): flash + full-width bands
    'MDL_xc_line1': None,
    'MDL_xc_line2': None,
    'MDL_xc_line3': None,
}
# only the vertices on this plane (y) are stretched: the rest of the mesh are
# decorations sharing the model (CHARSEL1 MDL_back00: quad at y=0, gears below)
PLANE_ONLY = {'MDL_back00': 0}
# never touch (matched by the heuristic but kept 4:3 in the mod)
SKIP = {'MDL_vschar_cover1', 'MDL_vschar_cover2'}

MAX_VERTS, MIN_WIDTH, MIN_ASPECT, MAX_ASPECT = 8, 480, 1.15, 1.7


def is_background(model, verts):
    if len(verts) > MAX_VERTS:
        return False
    ys = {p[1] for p in verts}
    if len(ys) != 1:
        return False
    xs = [p[0] for p in verts]
    zs = [p[2] for p in verts]
    w = (max(xs) - min(xs)) * model['scale'] / 4096
    h = (max(zs) - min(zs)) * model['scale'] / 4096
    return h > 0 and w >= MIN_WIDTH and MIN_ASPECT <= w / h <= MAX_ASPECT


def widen(data, factor, log):
    ccs = ccslib.CCS(data)
    changed = 0
    for c in ccs.models():
        if c.name in SKIP:
            continue
        m = ccslib.parse_model(ccs, c)
        for i, me in enumerate(m['meshes']):
            v = ccslib.verts(ccs, me)
            if c.name in FORCE:
                f = FORCE[c.name] or factor
            elif is_background(m, v):
                f = factor
            else:
                continue
            plane = PLANE_ONLY.get(c.name)
            for k, (x, y, z) in enumerate(v):
                if plane is not None and y != plane:
                    continue
                nx = round(x * f)
                if not -32768 <= nx <= 32767:
                    raise ValueError(f'{c.name}: x {x}*{f} overflows int16')
                struct.pack_into('<h', data, me.pos_off + k * 6, nx)
            sel = [p for p in v if plane is None or p[1] == plane]
            xs = [p[0] for p in sel]
            log(f'    {c.name} mesh{i} {len(sel)}/{len(v)}v x {min(xs)}..{max(xs)} * {f}')
            changed += 1
    return changed


def variants(root, base):
    d, name = os.path.split(base)
    folder = os.path.join(root, d)
    out = []
    for fn in sorted(os.listdir(folder)):
        stem, ext = os.path.splitext(fn)
        if ext.upper() == '.CCS' and (stem.upper() == name or stem.upper().startswith(name + '_')):
            out.append(os.path.join(d, fn))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('rofs')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--restore', action='store_true')
    ap.add_argument('--factor', type=float, default=1.5)
    a = ap.parse_args()
    root = os.path.abspath(a.rofs)
    backup = os.path.join(os.path.dirname(root), 'ROFS_widescreen_backup')
    total = 0
    for base in FILES:
        for rel in variants(root, base):
            src = os.path.join(root, rel)
            bak = os.path.join(backup, rel)
            if a.restore:
                if os.path.exists(bak):
                    shutil.copy2(bak, src)
                    print(f'restored {rel}')
                continue
            orig = bak if os.path.exists(bak) else src
            data, gz = ccslib.load(orig)
            print(f'{rel}{" (gz)" if gz else ""}')
            n = widen(data, a.factor, print)
            total += n
            if a.dry_run or not n:
                continue
            if not os.path.exists(bak):
                os.makedirs(os.path.dirname(bak), exist_ok=True)
                shutil.copy2(src, bak)
            out = gzip.compress(bytes(data)) if gz else bytes(data)
            with open(src, 'wb') as fp:
                fp.write(out)
    if not a.restore:
        print(f'{total} meshes {"would be " if a.dry_run else ""}stretched; backup: {backup}')


if __name__ == '__main__':
    sys.exit(main())
