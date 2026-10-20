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
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest)
    header = NS + "_functions.h"
    decls, entries = [], []
    with open(os.path.join(stage, "ps2_recompiled_functions.h")) as f:
        decls = [l.rstrip() for l in f if l.startswith("void ") and l.rstrip().endswith(";")]
    with open(os.path.join(stage, "register_functions.cpp")) as f:
        for line in f:
            m = bo.TABLE_RE.search(line)
            if m:
                entries.append((int(m.group(2), 16), m.group(1)))
    with open(os.path.join(dest, header), "w") as f:
        f.write("// Gerado por tools/overlays/build_main_extras.py\n#pragma once\n#include <cstdint>\n"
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
            with open(os.path.join(dest, fn), "w") as f:
                f.write("\n".join(out) + "\n")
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
    with open(os.path.join(dest, NS + "_table.cpp"), "w") as f:
        f.write("".join(t))
    print("instalado em %s: %d funcoes" % (dest, count))


if __name__ == "__main__":
    main()
