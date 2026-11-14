"""Acha funcoes que o Ghidra deixou de fora num overlay (codigo nos vaos do CSV).

Cada vao entre funcoes do CSV e dividido em blocos: o bloco comeca na primeira palavra
nao-zero, vai ate um 'jr ra' (mais o delay slot) depois do qual nenhum branch do proprio
bloco aponta, e o resto do vao (padding de zeros) e pulado. Blocos com cara de dado
(ponteiros para dentro do overlay, branch para fora do bloco, sem 'jr ra') sao descartados.

Uso: python tools/overlays/find_gap_functions.py BTL [--csv <CSV do Ghidra do overlay>]
O build_overlay.py ja chama find_functions(); rodar sozinho so lista o que achou.
"""
import argparse
import csv
import os
import struct
import sys

DEFAULT_GAME_DIR = os.environ.get("UN5_GAME_DIR", "game")
DEFAULT_MAIN_CSV = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "games", "un5", "functions.csv")
JR_RA = 0x03E00008


def branch_target(addr, x):
    """Alvo de branch relativo (beq/bne/blez/bgtz/regimm/beql/... e cop1), ou None."""
    op = x >> 26
    off = x & 0xFFFF
    if off & 0x8000:
        off -= 0x10000
    tgt = addr + 4 + (off << 2)
    if op in (0x04, 0x05, 0x06, 0x07, 0x14, 0x15, 0x16, 0x17):
        return tgt
    if op == 0x01 and ((x >> 16) & 0x1F) in (0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13):
        return tgt
    if op == 0x11 and ((x >> 21) & 0x1F) == 0x08:  # bc1f/bc1t
        return tgt
    return None


def is_jr_jalr(x):
    """'jr rs' / 'jalr rd, rs': numericamente parecem ponteiros (jr v0 = 0x00400008), mas sao o
    salto de um switch ou uma chamada por ponteiro."""
    return (x & 0xFC1FFFFF) == 0x00000008 or (x & 0xFC1F07FF) == 0x00000009


def split_gap(w, g0, g1, lo, hi):
    found = []
    a = g0
    while a < g1:
        while a < g1 and w(a) == 0:
            a += 4
        if a >= g1:
            break
        s = a
        if s & 7:  # funcoes sao alinhadas; inicio desalinhado = dado
            a += 4
            continue
        max_tgt = s
        end = None
        ok = True
        while a < g1:
            x = w(a)
            if lo <= x < hi and (x & 3) == 0 and x >= 0x00100000 and not is_jr_jalr(x):
                ok = False  # ponteiro para o overlay: tabela de dados
                break
            t = branch_target(a, x)
            if t is not None:
                if t < s or t >= g1:
                    ok = False
                    break
                max_tgt = max(max_tgt, t)
            if x == JR_RA and max_tgt <= a + 4:
                end = a + 8
                break
            a += 4
        if not ok or end is None:
            # pula ate o proximo bloco de zeros
            while a < g1 and w(a) != 0:
                a += 4
            continue
        found.append((s, end))
        a = end
    return found


def find_functions(data, csv_path):
    """[(inicio, fim)] das funcoes nos vaos do CSV, dentro da faixa do overlay."""
    base = struct.unpack_from("<I", data, 8)[0]
    hi = base + len(data)

    def w(a):
        return struct.unpack_from("<I", data, a - base)[0]

    rows = []
    for r in csv.reader(open(csv_path)):
        if len(r) < 3 or not r[1].lower().startswith("0x"):
            continue
        s, e = int(r[1], 16), min(int(r[2], 16), hi)
        if not base <= s < hi:
            continue
        if e - s < 8 or (e & 3):
            e = s  # Fim invalido do Ghidra (Inicio+1): o corpo entra na varredura
        rows.append((s, e))
    rows.sort()
    found = []
    if not rows:
        return found
    first_code = rows[0][0]
    for (s0, e0), (s1, _) in zip(rows, rows[1:]):
        if s1 > e0:
            found += split_gap(w, e0, s1, first_code, hi)
    return found


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("name")
    ap.add_argument("--csv")
    ap.add_argument("--bin")
    ap.add_argument("--game", default=DEFAULT_GAME_DIR)
    args = ap.parse_args()
    name = args.name.upper()
    # o CSV de origem do Ghidra (nao o out/overlays/<NOME>/<NOME>.csv, que ja traz os extras)
    csv_path = args.csv or DEFAULT_MAIN_CSV
    data = open(args.bin or os.path.join(args.game, "PRG", name + ".BIN"), "rb").read()
    found = find_functions(data, csv_path)
    for s, e in found:
        print("  0x%x - 0x%x (%d bytes)" % (s, e, e - s), file=sys.stderr)
    print("%d funcoes novas" % len(found), file=sys.stderr)
    print(",".join("0x%x" % s for s, _ in found))


if __name__ == "__main__":
    main()
