"""Transforma um .pnach (patches do PCSX2) num modulo do runtime.

Um .pnach escreve na RAM do EE. No recomp o codigo ja virou C++, entao:
  - escritas em DADOS viram uma tabela que o runtime aplica antes do jogo comecar e a cada vsync (patch=1,
    como o PCSX2) ou so na partida (patch=0); dentro da faixa de um overlay so valem com ele carregado;
  - escritas em CODIGO (dentro de uma funcao recompilada do ELF principal) recompilam essas funcoes a partir de
    uma copia do ELF com as instrucoes trocadas; o runtime troca as funcoes na tabela quando o modulo e ativado.

O modulo entra como override do jogo (PS2_REGISTER_GAME_OVERRIDE) e so liga na condicao dada (--when):
  ntsc   = com PS2_VIDEO_MODE=NTSC (o modo forcado);  pal = com PS2_VIDEO_MODE=PAL;  always = sempre.

Uso (na raiz do repo):
  python tools/overlays/build_pnach.py C:/caminho/NTSCMode.pnach --name NTSC --when ntsc
Gera ps2xRuntime/src/overlays/PNACH_<NOME> (ignorado pelo git, entra no build pelo glob dos overlays).
"""
import argparse
import csv
import os
import re
import shutil
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_overlay as bo  # noqa: E402

PATCH_RE = re.compile(r"^\s*patch\s*=\s*(\d+)\s*,\s*EE\s*,\s*([0-9A-Fa-f]{1,8})\s*,\s*(\w+)\s*,\s*([0-9A-Fa-f]{1,8})")
ADDR_RE = re.compile(r"// Address: 0x([0-9a-f]+) - 0x([0-9a-f]+)")
WHEN = {"ntsc": "ps2ForcedVideoMode() == 2u", "pal": "ps2ForcedVideoMode() == 3u", "always": "true"}


def parse_pnach(path):
    """[(once, addr, value, size)] dos codigos 0/1/2 (escrita de 8/16/32 bits)."""
    out, skipped = [], 0
    for ln in open(path, encoding="utf-8", errors="replace"):
        m = PATCH_RE.match(ln)
        if not m:
            continue
        place, code, kind, val = int(m.group(1)), int(m.group(2), 16), m.group(3).lower(), int(m.group(4), 16)
        ctype, addr = code >> 28, code & 0x0FFFFFFF
        if kind == "word":
            ctype = 2
        elif kind == "short":
            ctype = 1
        elif kind == "byte":
            ctype = 0
        if ctype not in (0, 1, 2):
            skipped += 1
            continue
        size = (1, 2, 4)[ctype]
        out.append((place == 0, addr, val & ((1 << (8 * size)) - 1), size))
    return out, skipped


def function_ranges(src_dirs):
    """(inicio, fim, nome do arquivo sem .cpp) das funcoes recompiladas, pelo comentario 'Address:'."""
    ranges = []
    for d in src_dirs:
        if not os.path.isdir(d):
            continue
        for f in os.listdir(d):
            if not f.endswith(".cpp"):
                continue
            with open(os.path.join(d, f), encoding="utf-8", errors="replace") as fh:
                head = fh.read(4000)
            m = ADDR_RE.search(head)
            if m:
                ranges.append((int(m.group(1), 16), int(m.group(2), 16), f[:-4]))
    ranges.sort()
    return ranges


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pnach")
    ap.add_argument("--name", required=True, help="nome do modulo (pasta PNACH_<NOME>)")
    ap.add_argument("--when", choices=sorted(WHEN), default="always")
    ap.add_argument("--elf", default=os.path.join(bo.DEFAULT_GAME_DIR, "SLES_556.05"))
    ap.add_argument("--elf-name", default="SLES_556.05", help="nome do ELF para o override do jogo")
    ap.add_argument("--entry", default="0x00100008", help="entrada do ELF para o override do jogo")
    args = ap.parse_args()

    name = args.name.upper()
    ns = "ps2pnach_" + name
    pnach_name = os.path.basename(args.pnach)
    patches, skipped = parse_pnach(args.pnach)
    print("%s: %d escritas (%d de tipo nao suportado ignoradas)" % (pnach_name, len(patches), skipped))

    img = open(args.elf, "rb").read()
    phoff = struct.unpack_from("<I", img, 0x1C)[0]
    phentsize, phnum = struct.unpack_from("<HH", img, 0x2A)
    segs = [struct.unpack_from("<8I", img, phoff + i * phentsize) for i in range(phnum)]
    main_seg = next(p for p in segs if p[0] == 1 and p[4] > 0)
    _, off, vaddr, _, filesz, _, _, _ = main_seg
    seg = bytearray(img[off:off + filesz])
    # faixas reservadas para overlays (segmentos sem conteudo no arquivo): escrita la so com o overlay carregado
    ovl_bases = sorted({p[2] for p in segs if p[0] == 1 and p[4] == 0 and p[5] > 0})

    def ovl_base_of(a):
        best = 0
        for b in ovl_bases:
            ends = [p[2] + p[5] for p in segs if p[2] == b]
            if b <= a < max(ends):
                best = b
        return best

    src = os.path.join(bo.REPO, "ps2xRuntime", "src")
    main_fns = function_ranges([os.path.join(src, "runner"), os.path.join(src, "overlays", "MAIN_EXTRAS")])
    starts = [r[0] for r in main_fns]
    import bisect

    def func_of(a):
        i = bisect.bisect_right(starts, a) - 1
        return main_fns[i] if i >= 0 and main_fns[i][0] <= a < main_fns[i][1] else None

    code_patches, writes = [], []
    affected = {}
    for once, a, v, size in patches:
        f = func_of(a) if vaddr <= a < vaddr + filesz else None
        if f:
            code_patches.append((a, v, size))
            affected[f[0]] = f
        writes.append((a, v, size, once, ovl_base_of(a) if not (vaddr <= a < vaddr + filesz) else 0))
    print("codigo: %d escritas em %d funcoes; dados: %d" % (len(code_patches), len(affected), len(writes) - len(code_patches)))

    work = os.path.join(bo.REPO, "out", "overlays", "PNACH_" + name)
    stage = os.path.join(work, "recomp_stage")
    dest = os.path.join(bo.REPO, "ps2xRuntime", "src", "overlays", "PNACH_" + name)
    shutil.rmtree(stage, ignore_errors=True)
    os.makedirs(stage)
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest)
    header = ns + "_functions.h"
    entries = []
    if affected:
        for a, v, size in code_patches:
            seg[a - vaddr:a - vaddr + size] = v.to_bytes(size, "little")
        elf = os.path.join(work, "PNACH_%s.elf" % name)
        bo.build_elf(elf, vaddr, bytes(seg))
        csv_path = os.path.join(work, "PNACH_%s.csv" % name)
        with open(csv_path, "w", newline="") as f:
            cw = csv.writer(f)
            cw.writerow(["Name", "Start", "End", "Size"])
            for s, e, fname in sorted(affected.values()):
                cw.writerow([fname.rsplit("_0x", 1)[0], "0x%08X" % s, "0x%08X" % e, e - s])
        toml = os.path.join(work, "config.toml")
        bo.write_toml(toml, elf, stage, csv_path)
        r = subprocess.run([bo.find_recomp_exe(), toml], cwd=work)
        if r.returncode != 0:
            sys.exit("ps2_recomp falhou (%d)" % r.returncode)
        with open(os.path.join(stage, "ps2_recompiled_functions.h")) as f:
            decls = [l.rstrip() for l in f if l.startswith("void ") and l.rstrip().endswith(";")]
        with open(os.path.join(stage, "register_functions.cpp")) as f:
            for line in f:
                m = bo.TABLE_RE.search(line)
                if m:
                    entries.append((int(m.group(2), 16), m.group(1)))
        with open(os.path.join(dest, header), "w") as f:
            f.write("// Gerado por tools/overlays/build_pnach.py - %s\n#pragma once\n#include <cstdint>\n"
                    "struct R5900Context;\nclass PS2Runtime;\nnamespace %s {\n%s\n}\n" % (pnach_name, ns, "\n".join(decls)))
        for fn in os.listdir(stage):
            if not fn.endswith(".cpp") or fn == "register_functions.cpp":
                continue
            out, opened = [], False
            for line in open(os.path.join(stage, fn)).read().split("\n"):
                if line.strip() == "#include <ps2_recompiled_functions.h>":
                    out.append('#include "%s"' % header)
                    continue
                if not opened and (line.startswith("// Function:") or line.startswith("void ")):
                    out.append("namespace %s {" % ns)
                    opened = True
                out.append(line)
            if opened:
                out.append("} // namespace " + ns)
                with open(os.path.join(dest, fn), "w") as f:
                    f.write("\n".join(out) + "\n")

    t = ["// Gerado por tools/overlays/build_pnach.py a partir de %s\n" % pnach_name,
         '#include "ps2_runtime.h"\n#include "game_overrides.h"\n#include <cstdio>\n']
    if entries:
        t.append('#include "%s"\n' % header)
    t.append("\nuint32_t ps2ForcedVideoMode(); // EeScheduler.cpp: 2 = NTSC, 3 = PAL, 0 = o que o jogo pedir\n\nnamespace\n{\n")
    t.append("    // endereco, valor, bytes, so na partida, base do overlay (0 = sempre)\n")
    t.append("    const ps2_game_overrides::PnachWrite kWrites[] = {\n")
    for a, v, size, once, ob in writes:
        t.append("        {0x%08Xu, 0x%08Xu, %d, %s, 0x%08Xu},\n" % (a, v, size, "true" if once else "false", ob))
    t.append("    };\n")
    if entries:
        t.append("    struct Fn\n    {\n        uint32_t addr;\n        PS2Runtime::RecompiledFunction fn;\n    };\n")
        t.append("    // funcoes recompiladas com as instrucoes do patch (inicio e pontos de retomada)\n")
        t.append("    const Fn kFns[] = {\n")
        for addr, fn in sorted(entries):
            t.append("        {0x%08Xu, %s::%s},\n" % (addr, ns, fn))
        t.append("    };\n")
    t.append("\n    void applyPnach(PS2Runtime &runtime)\n    {\n        if (!(%s))\n            return;\n" % WHEN[args.when])
    if entries:
        t.append("        for (const Fn &f : kFns)\n            runtime.replaceFunction(f.addr, f.fn);\n")
    t.append('        ps2_game_overrides::addPnachWrites(runtime, kWrites, sizeof(kWrites) / sizeof(kWrites[0]), "%s");\n' % pnach_name)
    t.append('        std::fprintf(stderr, "[pnach] %s ativo: %%zu escritas, %d funcoes recompiladas com o patch\\n",\n'
             '                     sizeof(kWrites) / sizeof(kWrites[0]));\n' % (pnach_name, len(affected)))
    t.append("    }\n}\n\n")
    t.append('PS2_REGISTER_GAME_OVERRIDE("pnach %s", "%s", %s, 0u, applyPnach);\n' % (pnach_name, args.elf_name, args.entry))
    with open(os.path.join(dest, ns + "_table.cpp"), "w") as f:
        f.write("".join(t))
    print("instalado em %s: %d funcoes, %d entradas, %d escritas" % (dest, len(affected), len(entries), len(writes)))


if __name__ == "__main__":
    main()
