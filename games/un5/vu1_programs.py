#!/usr/bin/env python3
"""vu1_programs.py -- rebuild the static VU1/VU0 recompiler's input from the user's own disc files.

The microprograms are game code, so nothing derived from them is committed. vu1_programs.json lists, per
microcode image the runtime saw, the (source file, offset, length) segments it is made of; this script
cuts them out of SLES_556.05 and PRG/{ADV,BTL,ETC}.BIN, verifies the image hash, writes the images to
--work and runs ps2xRuntime/tools/gen_vu1.py, which writes ps2xRuntime/src/lib/vu/vu1_jit_gen*.{inc,cpp}
(git-ignored). Without them the runtime builds with an empty program table and uses the VU1 interpreter.

Usage: vu1_programs.py --elf SLES_556.05 --prg <dir with ADV.BIN BTL.BIN ETC.BIN> [--runtime ps2xRuntime] [--work dir]
"""
import argparse, hashlib, json, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
MASK64 = 0xFFFFFFFFFFFFFFFF


def image_hash(img: bytes) -> int:  # same as gen_vu1.py / vu1JitHash in the runtime
    import struct
    h = 0xCBF29CE484222325
    for (w,) in struct.iter_unpack('<Q', img):
        h ^= w
        h = (h * 0x100000001B3) & MASK64
    h ^= h >> 32
    return h


def generate(elf: Path, prg: Path, runtime: Path, work: Path, manifest: Path) -> None:
    spec = json.loads(manifest.read_text())
    paths = {'elf': elf, 'ADV': prg / 'ADV.BIN', 'BTL': prg / 'BTL.BIN', 'ETC': prg / 'ETC.BIN'}
    srcs = {}
    for n, meta in spec['sources'].items():
        data = paths[n].read_bytes()
        if hashlib.sha256(data).hexdigest() != meta['sha256']:
            raise SystemExit(f"{paths[n]}: sha256 differs from the manifest (wrong region/version of the game?)")
        srcs[n] = data
    work.mkdir(parents=True, exist_ok=True)
    for old in work.glob('vu*micro_*'):
        old.unlink()
    for im in spec['images']:
        buf = bytearray(0x4000 if im['unit'] == 'vumicro' else 0x1000)
        buf = bytearray(max(len(buf), max([s[0] + s[3] for s in im['seg']] + [p[0] + 8 for p in im['patch']])))
        for at, sn, off, ln in im['seg']:
            buf[at:at + ln] = srcs[sn][off:off + ln]
        for at, hx in im['patch']:
            buf[at:at + 8] = bytes.fromhex(hx)
        h = f"{image_hash(bytes(buf)):016x}"
        if h != im['hash']:
            raise SystemExit(f"image {im['unit']}_{im['hash']}: rebuilt hash {h} differs -- wrong game files?")
        (work / f"{im['unit']}_{h}.bin").write_bytes(bytes(buf))
        (work / f"{im['unit']}_{h}.txt").write_text(''.join(e + '\n' for e in im['entries']))
    out = runtime / 'src' / 'lib' / 'vu' / 'vu1_jit_gen.inc'
    subprocess.run([sys.executable, str(runtime / 'tools' / 'gen_vu1.py'), str(work), str(out), '--parts', '40'], check=True)
    print(f"== VU images: {len(spec['images'])} rebuilt from the disc files -> {out}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument('--elf', required=True, type=Path)
    ap.add_argument('--prg', required=True, type=Path)
    ap.add_argument('--runtime', type=Path, default=ROOT / 'ps2xRuntime')
    ap.add_argument('--work', type=Path, default=HERE / 'work' / 'vumicro')
    ap.add_argument('--manifest', type=Path, default=HERE / 'vu1_programs.json')
    a = ap.parse_args()
    generate(a.elf.resolve(), a.prg.resolve(), a.runtime.resolve(), a.work.resolve(), a.manifest.resolve())


if __name__ == '__main__':
    main()
