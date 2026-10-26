"""Descobre inicios de funcao de um overlay sem CSV do Ghidra.

Fontes: alvos de JAL dentro do overlay, prologues (addiu sp,sp,-N) logo apos um 'jr ra' ou
zeros, ponteiros alinhados para esses prologues em dados (tabelas de funcoes/vtables) e o
descritor do modulo (header +0x18). Escreve um CSV no formato do Ghidra (Name,Start,End,Size),
com End = inicio da proxima funcao.

Uso: python tools/overlays/discover_functions.py ADV [--compare C:/.../config.csv]
"""
import argparse
import find_gap_functions as fg
import csv
import os
import struct
import sys

DEFAULT_GAME_DIR = "C:/Users/zMath3usMSF/Desktop/UN5Decomp"
JR_RA = 0x03E00008


is_jr_jalr = fg.is_jr_jalr


def looks_like_function(w, s, hi, limit=0x10000):
    """Bloco que termina num 'jr ra' sem desvios para antes do inicio nem alem do fim e sem
    ponteiros para o proprio overlay (dados nao passam disso). O 'jr v0' de um switch nao conta
    como ponteiro: antes ele derrubava folhas como a 0x6d5f70 do ADV (o jogo travava no modo RPG
    ao chama-la por ponteiro)."""
    max_tgt = s
    a = s
    end = min(hi, s + limit)
    while a < end:
        x = w(a)
        if 0x00100000 <= x < hi and (x & 3) == 0 and not is_jr_jalr(x):
            return False
        t = fg.branch_target(a, x)
        if t is not None:
            if t < s:
                return False
            max_tgt = max(max_tgt, t)
        if x == JR_RA and max_tgt <= a + 4:
            return True
        a += 4
    return False


def follows_return_padding(words, i):
    """Os zeros antes de words[i] vem logo apos um 'jr ra' (com ou sem instrucao no slot)."""
    j = i - 1
    while j >= 0 and words[j] == 0:
        j -= 1
    return j >= 1 and (words[j] == JR_RA or words[j - 1] == JR_RA)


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
    # folhas sem frame que so sao alcancadas por ponteiro montado em tempo de execucao
    # (ex.: construtores): comecam logo apos o preenchimento de zeros que segue um 'jr ra'
    for i in range(1, n):
        a = base + 4 * i
        if (a & 7) == 0 and words[i] != 0 and words[i - 1] == 0 and a not in starts                 and follows_return_padding(words, i) and looks_like_function(w, a, hi):
            starts.add(a)
    for i, x in enumerate(words):
        if (x >> 26) == 3:  # jal
            t = ((base + 4 * i + 4) & 0xF0000000) | ((x & 0x3FFFFFF) << 2)
            if inside(t) and w(t) != 0:
                starts.add(t)
        elif inside(x) and (x in prologues or (x & 7) == 0 and w(x) != 0 and after_return(x)
                            and looks_like_function(w, x, hi)):
            starts.add(x)  # ponteiro de funcao em dados (inclui folhas sem frame de pilha)
    starts = sorted(starts)
    return starts, base, hi


MAX_PLAIN_LEN = 0x2000


def function_ends(data, starts, base, hi):
    """Fim de cada funcao: o proximo inicio, mas se a distancia for absurda (dados depois do
    codigo, ex.: 34 MB num unico .cpp), corta no primeiro 'jr ra' que nenhum desvio salta por cima."""
    n = len(data) // 4
    words = struct.unpack_from("<%dI" % n, data, 0)

    def w(a):
        return words[(a - base) >> 2]

    ends = []
    for i, s in enumerate(starts):
        limit = starts[i + 1] if i + 1 < len(starts) else hi
        e = limit
        if limit - s > MAX_PLAIN_LEN:
            max_tgt = s
            a = s
            while a < limit:
                x = w(a)
                op = x >> 26
                if op in (4, 5, 6, 7, 20, 21, 22, 23) or (op == 1 and ((x >> 16) & 31) < 4):
                    t = a + 4 + (((x & 0xFFFF) ^ 0x8000) - 0x8000) * 4
                    max_tgt = max(max_tgt, t)
                if x == JR_RA and max_tgt <= a + 4:
                    e = a + 8
                    break
                a += 4
            else:
                e = min(limit, s + MAX_PLAIN_LEN)
        ends.append(min(e, limit))
    return ends


def write_csv(path, starts, hi, prefix="FUN", ends=None):
    with open(path, "w", newline="") as f:
        cw = csv.writer(f)
        cw.writerow(["Name", "Start", "End", "Size"])
        for i, s in enumerate(starts):
            e = ends[i] if ends else (starts[i + 1] if i + 1 < len(starts) else hi)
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
