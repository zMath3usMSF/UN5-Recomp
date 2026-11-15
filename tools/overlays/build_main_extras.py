"""Recompila funcoes que o Ghidra nao listou no CSV do ELF principal (vaos com codigo real).

Mesmo problema dos overlays: o CSV tem vaos (ex.: 0x3bfcf0, um construtor chamado pelo BTL
-> "[guest-branch:missing-target]"). Aqui o vao e varrido com find_gap_functions.split_gap, as
funcoes achadas sao recompiladas num ELF minimo e registradas por cima da tabela principal
(g_ps2RecompiledFunctionTable) por um inicializador estatico, sem regerar o codigo principal.

Uso (na raiz do repo):
  python tools/overlays/build_main_extras.py
Gera ps2xRuntime/src/overlays/MAIN_EXTRAS (ignorado pelo git, entra no build pelo glob dos overlays).
"""
import argparse
import csv
import os
import shutil
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_overlay as bo  # noqa: E402
import find_gap_functions as fg  # noqa: E402

TEXT_LO = 0x00100000
# o ELF principal reserva 0x6c6d00 em diante para overlays; a varredura para antes dos dados
TEXT_HI = 0x00410CE8
MAX_GAP = 0x4000
NS = "ps2main_extra"


def is_terminator(x):
    """jr (qualquer registrador) ou j: o delay slot vem logo depois e a funcao acaba ali."""
    return (x & 0xFC1FFFFF) == 0x00000008 or (x >> 26) == 2


def follows_terminator(w, t):
    """Antes de t (pulando nops de alinhamento) ha um jr/j com o delay slot."""
    k = t - 4
    while k > TEXT_LO and w(k) == 0:
        k -= 4
    return k - 4 >= TEXT_LO and is_terminator(w(k - 4))


def crossed_by_branch(w, s0, e0, t):
    """Algum branch do bloco liga o lado de antes de t ao lado de depois (a divisao quebraria a funcao)."""
    for a in range(s0, e0, 4):
        tg = fg.branch_target(a, w(a))
        if tg is not None and s0 <= tg < e0 and (a < t) != (tg < t):
            return True
    return False


def split_at_entry_points(w, found, vaddr, filesz):
    """Um bloco dos vaos pode ter varias funcoes coladas (a varredura so corta num 'jr ra' sem branches
    pendentes). Alvos de 'jal' e ponteiros no segmento de dados que caem dentro de um bloco, logo depois de um
    terminador + delay slot, sao inicios de funcao (ex.: 0x1448c0, chamado por ponteiro: missing-target)."""
    targets = set()
    for a in range(TEXT_LO, TEXT_HI, 4):
        x = w(a)
        if (x >> 26) == 3:
            t = (x & 0x03FFFFFF) << 2
            if TEXT_LO <= t < TEXT_HI:
                targets.add(t)
    for a in range(TEXT_HI, vaddr + filesz - 3, 4):
        x = w(a)
        if TEXT_LO <= x < TEXT_HI and not x & 7:
            targets.add(x)
    # enderecos montados com lui + addiu/ori (ponteiros de funcao em constantes, ex.: lista de construtores)
    for a in range(TEXT_LO, TEXT_HI, 4):
        x = w(a)
        if (x >> 26) != 0x0F:
            continue
        rt, hi16 = (x >> 16) & 31, x & 0xFFFF
        if hi16 not in range(TEXT_LO >> 16, ((TEXT_HI - 1) >> 16) + 1):
            continue
        for k in range(1, 8):
            y = w(a + 4 * k)
            if (y >> 26) in (0x09, 0x0D) and ((y >> 21) & 31) == rt:
                lo = y & 0xFFFF
                if (y >> 26) == 0x09 and lo & 0x8000:
                    lo -= 0x10000
                v = ((hi16 << 16) + lo) & 0xFFFFFFFF
                if TEXT_LO <= v < TEXT_HI and not v & 7:
                    targets.add(v)
                break
    out = []
    for s0, e0 in found:
        cuts = [s0]
        cands = set(t for t in targets if s0 < t < e0)
        for t in range(s0 + 8, e0, 8):  # prologo (addiu sp,sp,-N) logo apos um terminador: inicio de funcao
            x = w(t)
            if (x >> 16) == 0x27BD and x & 0x8000:
                cands.add(t)
        for t in sorted(cands):
            if not t & 7 and follows_terminator(w, t) and t - cuts[-1] >= 8 and not crossed_by_branch(w, s0, e0, t):
                cuts.append(t)
        cuts.append(e0)
        out += list(zip(cuts, cuts[1:]))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", default=os.path.join(bo.DEFAULT_GAME_DIR, "SLES_556.05"))
    ap.add_argument("--csv", default=bo.DEFAULT_MAIN_CSV)
    args = ap.parse_args()

    img = open(args.elf, "rb").read()
    ph = struct.unpack_from("<I", img, 0x1C)[0]
    _, off, vaddr, _, filesz, _, _, _ = struct.unpack_from("<8I", img, ph)
    seg = img[off:off + filesz]

    def w(a):
        return struct.unpack_from("<I", seg, a - vaddr)[0]

    rows = []
    for r in csv.reader(open(args.csv, newline="")):
        if len(r) >= 3 and r[1].lower().startswith("0x"):
            s, e = int(r[1], 16), int(r[2], 16)
            if TEXT_LO <= s < TEXT_HI:
                rows.append((s, e if e - s >= 8 and not e & 3 else s))
    rows.sort()
    found = []
    for (_, e0), (s1, _) in zip(rows, rows[1:]):
        if 0 < s1 - e0 <= MAX_GAP:
            found += fg.split_gap(w, e0, s1, TEXT_LO, TEXT_HI)
    found = split_at_entry_points(w, found, vaddr, filesz)
    for s, e in found:
        print("  0x%x - 0x%x (%d bytes)" % (s, e, e - s))
    print("%d funcoes nos vaos" % len(found))
    if not found:
        return

    work = os.path.join(bo.REPO, "out", "overlays", "MAIN_EXTRAS")
    stage = os.path.join(work, "recomp_stage")
    if os.path.isdir(stage):
        shutil.rmtree(stage)
    os.makedirs(stage)
    lo, hi = TEXT_LO, vaddr + filesz
    elf = os.path.join(work, "MAIN_EXTRAS.elf")
    bo.build_elf(elf, vaddr, seg)
    csv_path = os.path.join(work, "MAIN_EXTRAS.csv")
    with open(csv_path, "w", newline="") as f:
        cw = csv.writer(f)
        cw.writerow(["Name", "Start", "End", "Size"])
        for s, e in found:
            cw.writerow(["FUN_%08x" % s, "0x%08X" % s, "0x%08X" % e, e - s])
    toml = os.path.join(work, "config.toml")
    bo.write_toml(toml, elf, stage, csv_path)
    r = subprocess.run([bo.find_recomp_exe(), toml], cwd=work)
    if r.returncode != 0:
        sys.exit("ps2_recomp falhou (%d)" % r.returncode)

    dest = os.path.join(bo.REPO, "ps2xRuntime", "src", "overlays", "MAIN_EXTRAS")
    os.makedirs(dest, exist_ok=True)
    keep = set()

    def put(name, text):
        """so reescreve o que mudou (o build nao recompila o resto)."""
        keep.add(name)
        path = os.path.join(dest, name)
        if os.path.exists(path) and open(path).read() == text:
            return
        with open(path, "w") as f:
            f.write(text)

    header = NS + "_functions.h"
    decls, entries = [], []
    with open(os.path.join(stage, "ps2_recompiled_functions.h")) as f:
        decls = [l.rstrip() for l in f if l.startswith("void ") and l.rstrip().endswith(";")]
    with open(os.path.join(stage, "register_functions.cpp")) as f:
        for line in f:
            m = bo.TABLE_RE.search(line)
            if m:
                entries.append((int(m.group(2), 16), m.group(1)))
    put(header, "// Gerado por tools/overlays/build_main_extras.py\n#pragma once\n#include <cstdint>\n"
        "struct R5900Context;\nclass PS2Runtime;\nnamespace %s {\n%s\n}\n" % (NS, "\n".join(decls)))
    count = 0
    for fn in os.listdir(stage):
        if not fn.endswith(".cpp") or fn == "register_functions.cpp":
            continue
        out, opened = [], False
        for line in open(os.path.join(stage, fn)).read().split("\n"):
            if line.strip() == "#include <ps2_recompiled_functions.h>":
                out.append('#include "%s"' % header)
                continue
            if not opened and (line.startswith("// Function:") or line.startswith("void ")):
                out.append("namespace %s {" % NS)
                opened = True
            out.append(line)
        if opened:
            out.append("} // namespace " + NS)
            put(fn, "\n".join(out) + "\n")
            count += 1
    base, end = 0x100008, 0x5e6814  # g_ps2RecompiledFunctionTableBase/End
    t = ['// Gerado por tools/overlays/build_main_extras.py\n#include "ps2_runtime.h"\n#include "%s"\n\n' % header,
         "extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[];\n\n",
         "namespace {\nstruct MainExtrasInitializer {\n    MainExtrasInitializer() {\n"]
    for addr, fn in sorted(entries):
        if base <= addr < end:
            t.append("        if (!g_ps2RecompiledFunctionTable[%d]) g_ps2RecompiledFunctionTable[%d] = %s::%s; // 0x%x\n"
                     % ((addr - base) >> 2, (addr - base) >> 2, NS, fn, addr))
    t.append("    }\n};\nstatic const MainExtrasInitializer s_initializer;\n}\n")
    put(NS + "_table.cpp", "".join(t))
    for fn in os.listdir(dest):
        if fn not in keep:
            os.remove(os.path.join(dest, fn))
    print("instalado em %s: %d funcoes" % (dest, count))


if __name__ == "__main__":
    main()
