"""Descobre inicios de funcao de um overlay sem CSV do Ghidra.

Fontes: alvos de JAL dentro do overlay, prologues (addiu sp,sp,-N) logo apos um 'jr ra' ou
zeros, ponteiros alinhados para esses prologues em dados (tabelas de funcoes/vtables) e o
descritor do modulo (header +0x18). Escreve um CSV no formato do Ghidra (Name,Start,End,Size),
com End = inicio da proxima funcao.

Uso: python tools/overlays/discover_functions.py ADV [--compare C:/.../config.csv]
"""
import argparse
import csv
import os
import struct
import sys

DEFAULT_GAME_DIR = "C:/Users/zMath3usMSF/Desktop/UN5Decomp"
JR_RA = 0x03E00008


def discover(data):
    base = struct.unpack_from("<I", data, 8)[0]
    hi = base + len(data)
    n = len(data) // 4
    words = struct.unpack_from("<%dI" % n, data, 0)

    def w(a):
        return words[(a - base) >> 2]

    def inside(a):
        return base + 0x40 <= a < hi and (a & 3) == 0

    def is_prologue(a):
        x = w(a)
        return (x >> 16) == 0x27BD and (x & 0x8000) != 0 and x != 0x27BDFFFF

    def after_return(a):
        if a - 8 < base:
            return True
        return w(a - 8) == JR_RA or w(a - 4) == 0 or w(a - 8) == 0

    starts = set()
    # descritor do modulo
    desc = words[6]
    if base <= desc < hi - 16:
        for i in range(4):
            p = w(desc + 4 * i)
            if inside(p):
                starts.add(p)
    prologues = {base + 4 * i for i in range(n)
                 if (base + 4 * i) & 7 == 0 and is_prologue(base + 4 * i) and after_return(base + 4 * i)}
    starts |= prologues
    for i, x in enumerate(words):
        if (x >> 26) == 3:  # jal
            t = ((base + 4 * i + 4) & 0xF0000000) | ((x & 0x3FFFFFF) << 2)
            if inside(t) and w(t) != 0:
                starts.add(t)
        elif inside(x) and x in prologues:  # ponteiro de funcao em dados
            starts.add(x)
    return sorted(starts), base, hi


def write_csv(path, starts, hi, prefix="FUN"):
    with open(path, "w", newline="") as f:
        cw = csv.writer(f)
        cw.writerow(["Name", "Start", "End", "Size"])
        for i, s in enumerate(starts):
            e = starts[i + 1] if i + 1 < len(starts) else hi
            cw.writerow(["%s_%08x" % (prefix, s), "0x%08X" % s, "0x%08X" % e, e - s])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("name")
    ap.add_argument("--out")
    ap.add_argument("--compare", help="CSV do Ghidra para medir acerto (so para validar)")
    ap.add_argument("--game", default=DEFAULT_GAME_DIR)
    args = ap.parse_args()
    data = open(os.path.join(args.game, "PRG", args.name.upper() + ".BIN"), "rb").read()
    starts, base, hi = discover(data)
    print("%d funcoes descobertas em [0x%x, 0x%x)" % (len(starts), base, hi), file=sys.stderr)
    if args.compare:
        ref = set()
        for r in csv.reader(open(args.compare, newline="")):
            if len(r) >= 3 and r[1].lower().startswith("0x"):
                s = int(r[1], 16)
                if base <= s < hi:
                    ref.add(s)
        got = set(starts)
        print("ghidra=%d acertos=%d faltando=%d a_mais=%d" %
              (len(ref), len(ref & got), len(ref - got), len(got - ref)), file=sys.stderr)
        miss = sorted(ref - got)[:10]
        print("faltando (10 primeiros):", " ".join("0x%x" % m for m in miss), file=sys.stderr)
    if args.out:
        write_csv(args.out, starts, hi)


if __name__ == "__main__":
    main()
