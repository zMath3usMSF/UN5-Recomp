"""make_wide_patch.py <game>/DATA [out] -- the 16:9 changes of DATA/ROFS_WIDE as a table of differences.

ccs_widen.py and ccs_ujshots.py make the widescreen copies from the player's own files. The launcher carries only this
table (ps2xRuntime/res/un5_wide.bin) and makes the same copies when it installs the game (src/launcher/wide_patch.h).
The table holds, for each file, its path, its size, the CRC32 before and after, and for each changed 32-bit word the
difference to the one of the disc: without the disc's file it is of no use.

gzip of: "UN5WIDE1", u32 files, then per file: u16 length + path, u32 size, crc before, crc after, runs;
per run: u32 words skipped, u32 words changed, i32 difference per word.
"""
import gzip, os, struct, sys, zlib
import numpy as np

AGAIN = 'STR/D07_20.CCS',       # changed by the table of version 1.1 and not any more: the player's copy has to go back


def main():
    data = sys.argv[1]
    here = os.path.dirname(os.path.abspath(__file__))
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, '..', '..', 'ps2xRuntime', 'res', 'un5_wide.bin')
    wide, rofs = os.path.join(data, 'ROFS_WIDE'), os.path.join(data, 'ROFS')
    names = sorted(os.path.relpath(os.path.join(d, f), wide).replace('\\', '/') for d, _, fs in os.walk(wide) for f in fs if not f.startswith('.'))
    names = sorted({*names, *AGAIN})
    blob, n = [], 0
    for name in names:
        a, b = (open(os.path.join(r, name), 'rb').read() for r in (rofs, rofs if name in AGAIN else wide))
        if a == b and name not in AGAIN:
            continue
        whole = len(a) & ~3
        if len(a) != len(b) or a[whole:] != b[whole:]:
            sys.exit('%s: not a change in place' % name)
        x, y = np.frombuffer(a[:whole], '<u4'), np.frombuffer(b[:whole], '<u4')
        at = np.flatnonzero(x != y)
        runs = np.split(at, np.flatnonzero(np.diff(at) > 1) + 1) if len(at) else []
        p = name.encode()
        blob.append(struct.pack('<H', len(p)) + p + struct.pack('<4I', len(a), zlib.crc32(a), zlib.crc32(b), len(runs)))
        pos = 0
        for r in runs:
            blob.append(struct.pack('<2I', r[0] - pos, len(r)) + (y[r] - x[r]).tobytes())
            pos = int(r[-1]) + 1
        n += 1
    raw = b'UN5WIDE1' + struct.pack('<I', n) + b''.join(blob)
    with open(out, 'wb') as f:
        f.write(gzip.compress(raw, 9, mtime=0))
    print(n, 'files,', len(raw), 'bytes,', os.path.getsize(out), 'compressed')


main()
