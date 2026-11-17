"""Per-frame stream of a CCS animation file (ObjectFrame 0x101 / CameraFrame 0x502).

usage: ccs_stream.py FILE.CCS REGEX  -> parents + per-object value ranges
"""
import re
import struct
import sys
import ccslib

BITS = [(0x2, 'px'), (0x4, 'py'), (0x8, 'pz'), (0x10, 'rx'), (0x20, 'ry'), (0x40, 'rz'),
        (0x80, 'sx'), (0x100, 'sy'), (0x200, 'sz'), (0x400, 'op')]


def object_frames(ccs):
    """Yield (frame, object index, {field: (offset, value)}) for every ObjectFrame."""
    d = ccs.data
    frame = 0
    for c in ccs.chunks:
        if c.type == 0xFF01:
            frame = struct.unpack_from('<i', d, c.off)[0]
        elif c.type == 0x0101:
            idx, flags = struct.unpack_from('<II', d, c.off)
            r, vals = c.off + 8, {}
            for bit, f in BITS:
                if not flags & bit:
                    vals[f] = (r, struct.unpack_from('<f', d, r)[0])
                    r += 4
            yield frame, idx, vals


def anm_objects(ccs):
    """AnimationObject (0x2000) chunks: index -> (parent, model)."""
    d = ccs.data
    return {c.index: struct.unpack_from('<II', d, c.off + 4) for c in ccs.chunks if c.type == 0x2000}


if __name__ == '__main__':
    data, _ = ccslib.load(sys.argv[1])
    ccs = ccslib.CCS(data)
    pat = re.compile(sys.argv[2], re.I)
    nm = lambda i: ccs.names[i][0] if 0 < i < len(ccs.names) else '-'
    objs = anm_objects(ccs)
    rng = {}
    for frame, idx, vals in object_frames(ccs):
        if not pat.search(nm(idx)):
            continue
        r = rng.setdefault(idx, {'frames': [frame, frame]})
        r['frames'][1] = frame
        for f, (_, v) in vals.items():
            lo, hi = r.get(f, (v, v))
            r[f] = (min(lo, v), max(hi, v))
    for idx, r in rng.items():
        par = objs.get(idx, (0, 0))[0]
        print(f'{nm(idx):24s} parent={nm(par):20s} frames {r.pop("frames")} ' +
              ' '.join(f'{f}={lo:.2f}' + (f'..{hi:.2f}' if hi != lo else '') for f, (lo, hi) in r.items()))
