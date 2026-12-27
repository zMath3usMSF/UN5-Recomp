"""The Ultimate Jutsus in 16:9, second pass (after ccs_widen.py): what a walk of every scene showed to be still short.

usage: ccs_ujshots.py DATA_DIR [--table uj_shots.json] [NAME ...]

Reads uj_shots.json, {scene: {"stretch": [[model, mesh, axis, anchor, factor], ...], "zoom": [[first, last, share], ...],
"hide": [[object, first, last], ...], "large": [model, ...]}}, and writes DATA/ROFS_WIDE/STR (read first with the widescreen on):
  stretch  the background grows along one of its axes, from its origin ("0") or from one of its ends ("lo", "hi")
  zoom     the camera of those frames shows only that share of the picture (the field of view of its records)
  boards   (every scene, no table) the squares that fade the picture to white or black cover the wider one too
  large    the squares of the scene that are big enough already: larger, the game drops them (see boards)
  sheets   (every scene, no table) the speed lines go on past the edge of 4:3
  filters  (every scene, no table) the tints, glows and lenses held before the camera too
  hide     an object left in sight of the wider picture is moved away in those frames
Every change is made in place, on top of what ccs_widen.py wrote; running it again starts from there (DATA/ROFS_WIDE_uj1
keeps those files)."""
import argparse
import gzip
import json
import math
import os
import shutil
import struct

import ccslib
from ccs_stream import object_frames

TABLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'uj_shots.json')
FAR = 100000.0


def models(ccs):
    """Every model chunk by its marker: the sizes in a few files are too large and ccslib steps over some of them."""
    out, mark, p = [], struct.pack('<HH', ccslib.T_MODEL, 0xCCCC), 0
    known = {c.off: c for c in ccs.models()}
    end = getattr(ccs, 'stream_off', len(ccs.data))
    data = bytes(ccs.data[:end])
    while (p := data.find(mark, p)) >= 0:
        c = known.get(p + 8)
        index = struct.unpack_from('<I', data, p + 8)[0] if p + 12 <= end else 0
        if c is None and p % 4 == 0 and 0 < index < len(ccs.names) and ccs.names[index][0].startswith('MDL_'):
            c = ccslib.Chunk(ccslib.T_MODEL, p + 8, 0)
            c.index, (c.name, c.path) = index, ccs.names[index]
        if c is not None:
            out.append(c)
        p += 4
    return out


def stretch(ccs, name, mesh, axis, anchor, factor):
    c = next((c for c in models(ccs) if c.name == name), None)
    if c is None:
        raise ValueError(f'{name}: not in this file')
    model = ccslib.parse_model(ccs, c)
    me, d = model['meshes'][mesh], ccs.data
    v = [list(struct.unpack_from('<hhh', d, me.pos_off + 6 * k)) for k in range(me.count)]
    values = [p[axis] for p in v]
    at = {'0': 0, 'lo': min(values), 'hi': max(values)}[anchor]
    for p in v:
        p[axis] = at + (p[axis] - at) * factor
    peak = max(abs(x) for p in v for x in p)
    if peak > 32767:    # the whole model in a coarser unit
        k = 32767 / peak
        struct.pack_into('<f', d, c.off + 4, model['scale'] / k)
        for other in model['meshes']:
            if other is not me:
                for i in range(other.count * 3):
                    o = other.pos_off + 2 * i
                    struct.pack_into('<h', d, o, round(struct.unpack_from('<h', d, o)[0] * k))
        v = [[x * k for x in p] for p in v]
    for k, p in enumerate(v):
        struct.pack_into('<hhh', d, me.pos_off + 6 * k, *(max(-32768, min(32767, round(x))) for x in p))


def boards(ccs, large=()):
    """The white, black or coloured squares held before the camera to fade a scene: they covered little more than 4:3.
    large: those that already cover far more. The game drops a triangle whose three corners are more than 2048 points
    from the middle of the screen, so a square that grows too much is not seen at all."""
    n = 0
    for c in models(ccs):
        if 'board' not in c.name.lower() or c.name in large:
            continue
        try:
            model = ccslib.parse_model(ccs, c)
        except Exception:       # (a box or a doll of that name: not a plain square)
            continue
        for me in model['meshes']:
            v = [struct.unpack_from('<hhh', ccs.data, me.pos_off + 6 * k) for k in range(me.count)]
            size = [(max(p[a] for p in v) - min(p[a] for p in v)) * model['scale'] / 256 for a in range(3)]
            if size[2] < 1 and 1200 < size[0] < 5000:
                for axis in (0, 1) if c.name.endswith('_w') else (0,):     # (white ones are held rolled too; the black
                                                                           # ones are also the bars of a wide picture)
                    stretch(ccs, c.name, model['meshes'].index(me), axis, '0', 1.5)
                n += 1
    return n


def sheets(ccs):
    """The sheets of speed lines: 800 long, from the inside of the picture to its edge, where their origin is. Only that
    end is taken further out: the lines go on and what 4:3 shows of them stays. Those as wide as the 4:3 picture itself
    (-800 to 800) grow to the wider one."""
    n = 0
    for c in models(ccs):
        if 'line' not in c.name.lower():
            continue
        try:
            model = ccslib.parse_model(ccs, c)
        except Exception:
            continue
        k = model['scale'] / 256
        for me in model['meshes']:
            v = [struct.unpack_from('<hhh', ccs.data, me.pos_off + 6 * i) for i in range(me.count)]
            box = [(min(p[a] for p in v) * k, max(p[a] for p in v) * k) for a in range(3)]
            flat = box[2][1] - box[2][0] < 1
            if flat and abs(box[0][0] + 800) < 8 and abs(box[0][1] - 800) < 8 and box[1][1] - box[1][0] < 700:
                # as wide as the 4:3 picture, held over its middle: both ends go out
                stretch(ccs, c.name, model['meshes'].index(me), 0, '0', 4 / 3)
                n += 1
                continue
            if not (min(abs(box[0][0] + w) for w in (800, 1067)) < 8 and abs(box[0][1]) < 8 and box[1][1] - box[1][0] > 300 and box[2][1] - box[2][0] < 1):
                continue
            end = min(32767, round(800 / k))
            for i, p in enumerate(v):
                if abs(p[0] * k) < 8:
                    struct.pack_into('<h', ccs.data, me.pos_off + 6 * i, end)
            n += 1
    return n


# tints, glows and lenses held before the camera, a little wider than the 4:3 picture, in every scene that has them
FILTERS = {'MDL_ca_kasan_bord': 1.5, 'MDL_e07fil02': 1.5, 'MDL_e15_back13': 1.5, 'MDL_e35hik01': 1.5, 'MDL_e35syua01': 1.5,
           'MDL_e36_flt00': 1.5, 'MDL_e36_flt01': 1.5, 'MDL_e36zua01': 1.4, 'MDL_e58air5a': 1.4,
           'MDL_e58air5b': 1.4, 'MDL_e38img3': 1.5, 'MDL_e57zair01': 1.5, 'MDL_e58img01b': 1.5, 'MDL_e58img02g': 1.65,
           'MDL_e58img02k': 1.3, 'MDL_e64bl00': 1.5, 'MDL_e66img03': 1.4, 'MDL_e66img04': 1.4, 'MDL_e35hik02': 1.4,
           'MDL_e43_kaze': 1.6,
           # their origin is on the edge that shows: (axis, end that stays, factor)
           'MDL_e07fil01': (0, 'lo', 1.35), 'MDL_e64hili00': (1, 'hi', 1.35)}


def filters(ccs):
    n = 0
    for name in {c.name for c in models(ccs)} & set(FILTERS):
        f = FILTERS[name]
        stretch(ccs, name, 0, *(f if isinstance(f, tuple) else (0, '0', f)))
        n += 1
    return n


def zoom(ccs, first, last, share):
    d, frame, n = ccs.data, 0, 0
    for c in ccs.chunks:
        if c.type == 0xFF01:
            frame = struct.unpack_from('<i', d, c.off)[0]
        elif c.type == 0x0502 and first <= frame <= last:
            o = c.off + c.size - 4
            fov = struct.unpack_from('<f', d, o)[0]
            struct.pack_into('<f', d, o, 2 * math.degrees(math.atan(math.tan(math.radians(fov) / 2) * share)))
            n += 1
    if not n:
        raise ValueError(f'no camera in frames {first}-{last}')


def hide(ccs, name, first, last):
    n = 0
    for frame, index, values in object_frames(ccs):
        if first <= frame <= last and 0 < index < len(ccs.names) and ccs.names[index][0] == name and 'pz' in values:
            struct.pack_into('<f', ccs.data, values['pz'][0], -FAR)
            n += 1
    if not n:
        raise ValueError(f'{name}: not moved by the scene in frames {first}-{last}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('data')
    ap.add_argument('--table', default=TABLE)
    ap.add_argument('names', nargs='*')
    a = ap.parse_args()
    rofs, wide, before = (os.path.join(a.data, x) for x in ('ROFS', 'ROFS_WIDE', 'ROFS_WIDE_uj1'))
    os.makedirs(os.path.join(before, 'STR'), exist_ok=True)
    table = json.load(open(a.table)) if os.path.exists(a.table) else {}
    todo = {}
    lost = set()
    for scene, fixes in table.items():
        if scene.startswith('PL/'):         # a character's jutsu scene (DATA/ROFS/PL)
            for x in fixes['stretch']:
                todo.setdefault(scene + '.CCS', []).append(('stretch', x[:5]))
            continue
        both = ['STR/' + scene[:6] + 'E' + scene[6:] + '.CCS', 'STR/' + scene + '.CCS']     # D69_20_F: D69_20E_F
        for kind in ('stretch', 'zoom', 'hide'):
            for x in fixes.get(kind, ()):
                for name in both if kind == 'stretch' else both[1:]:    # (a few scenes have models of their own)
                    todo.setdefault(name, []).append((kind, x[:5]))
                if kind == 'stretch' and len(x) > 5:                    # (the scene borrows another one's models)
                    todo.setdefault('STR/' + x[5] + '.CCS', []).append((kind, x[:5]))
                elif kind == 'stretch':
                    lost.add((scene, x[0]))
    done = 0
    names = ['STRMCMN.CCS'] + sorted('STR/' + n.upper() for n in os.listdir(os.path.join(rofs, 'STR')) if n.upper().endswith('.CCS'))
    names += sorted(n for n in todo if n.startswith('PL/'))
    for d in ('STR', 'PL'):
        os.makedirs(os.path.join(before, d), exist_ok=True)
        os.makedirs(os.path.join(wide, d), exist_ok=True)
    for name in names:       # (STRMCMN: what the scenes share)
        if a.names and not any(name.split('/')[-1].startswith(n.upper()) for n in a.names):
            continue
        dst, kept, none = os.path.join(wide, name), os.path.join(before, name), os.path.join(before, name + '.none')
        if not os.path.exists(kept) and not os.path.exists(none):   # the first pass's file, or that there was none
            new = os.path.exists(dst)
        else:
            new = False
        data, gz = ccslib.load(kept if os.path.exists(kept) else dst if new else os.path.join(rofs, name))
        ccs = ccslib.CCS(data)
        n = boards(ccs, table.get(name[4:10], {}).get('large', ())) + sheets(ccs) + filters(ccs)
        for kind, x in todo.get(name, ()):
            if kind == 'stretch' and not any(c.name == x[0] for c in models(ccs)):
                continue
            {'stretch': stretch, 'zoom': zoom, 'hide': hide}[kind](ccs, *x)
            lost.discard((name[4:-4].replace('E', ''), x[0]))
            n += 1
        if not n:
            if os.path.exists(kept):        # (nothing asked of it any more)
                shutil.copy2(kept, dst)
            elif os.path.exists(none) and os.path.exists(dst):
                os.remove(dst)
            continue
        if new:
            shutil.copy2(dst, kept)
        elif not os.path.exists(kept) and not os.path.exists(none):
            open(none, 'w').close()
        with open(dst + '.new', 'wb') as fp:
            fp.write(gzip.compress(bytes(data), 6, mtime=0) if gz else bytes(data))
        os.replace(dst + '.new', dst)
        done += 1
    if lost and not a.names:
        print('models not found:', sorted(lost))
    print(done, 'files ->', wide)


if __name__ == '__main__':
    main()
