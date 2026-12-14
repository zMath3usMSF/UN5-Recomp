"""Transforma um .pnach (patches do PCSX2) num modulo do runtime.

Um .pnach escreve na RAM do EE. No recomp o codigo ja virou C++, entao:
  - escritas em DADOS viram uma tabela que o runtime aplica antes do jogo comecar e a cada vsync (patch=1,
    como o PCSX2) ou so na partida (patch=0); dentro da faixa de um overlay so valem com ele carregado;
  - escritas em CODIGO (dentro de uma funcao recompilada do ELF principal) recompilam essas funcoes a partir de
    uma copia do ELF com as instrucoes trocadas; o runtime troca as funcoes na tabela quando o modulo e ativado.

--cpp-patches ARQ: trocas de instrucao em C++ nas funcoes recompiladas (do ELF ou de um overlay), para patches que
dependem de um valor do runtime (ex. o ritmo de quadros do UN5, tools/overlays/un5_fps.cpppatch). Formato no arquivo.

O modulo entra como override do jogo (PS2_REGISTER_GAME_OVERRIDE) e so liga na condicao dada (--when):
  ntsc   = com PS2_VIDEO_MODE=NTSC (o modo forcado);  pal = com PS2_VIDEO_MODE=PAL;  always = sempre;
  hostfs = quando a pasta do jogo tem DATA\ROFS (instalacao em arquivos soltos).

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
WHEN = {"ntsc": "ps2ForcedVideoMode() == 2u", "pal": "ps2ForcedVideoMode() == 3u", "always": "true",
        "hostfs": "ps2HostFsLayout()"}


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


def parse_cpp_patches(path):
    """(prelude, [(tipo, overlay ou None, endereco, [linhas C++])])."""
    prelude, entries, cur, in_prelude = [], [], None, False
    for raw in open(path, encoding="utf-8"):
        line = raw.rstrip("\n").rstrip("\r")
        st = line.strip()
        if in_prelude:
            if st == "%end":
                in_prelude = False
            else:
                prelude.append(line)
            continue
        if st == "%prelude":
            in_prelude = True
            continue
        if st.startswith("#") and not line.startswith(" "):
            continue
        if st.startswith("@"):
            m = re.match(r"@(replace|before|after|cond)\s+(?:(\w+):)?0x([0-9A-Fa-f]+)\s*$", st)
            if not m:
                sys.exit("cpp-patches: linha invalida: %s" % line)
            cur = (m.group(1), m.group(2), int(m.group(3), 16), [])
            entries.append(cur)
            continue
        if st and cur is not None:
            cur[3].append(line)
    return prelude, entries


def apply_cpp_patch(lines, kind, addr, body, fname):
    """Aplica uma troca no texto de uma funcao gerada (lista de linhas); erro se nao achar o lugar."""
    hexa = "%x" % addr
    if kind == "cond":
        pat = "const bool branch_taken_0x%s = (" % hexa
        idx = [i for i, l in enumerate(lines) if pat in l]
        if len(idx) != 1:
            sys.exit("cpp-patches: desvio 0x%s nao encontrado em %s" % (hexa, fname))
        i = idx[0]
        head = lines[i][:lines[i].index(pat) + len(pat)]
        lines[i] = head + " ".join(b.strip() for b in body) + ");"
        return
    com = re.compile(r"^\s*// 0x%s: " % hexa)
    idx = [i for i, l in enumerate(lines) if com.match(l)]
    if len(idx) != 1:
        sys.exit("cpp-patches: instrucao 0x%s nao encontrada em %s" % (hexa, fname))
    i = idx[0]
    j = i + 1
    if j < len(lines) and lines[j].strip().lower() == ("ctx->pc = 0x%su;" % hexa):
        j += 1
    k = j
    delim = re.compile(r"^\s*(// 0x[0-9a-f]+: |ctx->in_delay_slot = false;|ctx->pc = 0x)|^label_")
    while k < len(lines) and not delim.match(lines[k]):
        k += 1
    stmt = lines[j:k]
    body = ["    " + b.strip() if not b.startswith("    ") else b for b in body]
    if kind == "before":
        lines[j:j] = body
    elif kind == "after":
        if any("branch_taken_" in l or "dispatchGuestBranch" in l for l in stmt):
            sys.exit("cpp-patches: @after num desvio (0x%s)" % hexa)
        lines[k:k] = body
    else:
        if any("branch_taken_" in l or "dispatchGuestBranch" in l or "jumpTarget" in l for l in stmt):
            sys.exit("cpp-patches: @replace num desvio (0x%s); use @cond/@before" % hexa)
        lines[j:k] = body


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


def install_functions(stage, dest, header, ns, prelude, patches, prefix=""):
    """Copia as funcoes geradas para dest (no namespace), com o prelude e as trocas em C++ das que tem patch."""
    done = set()
    for fn in os.listdir(stage):
        if not fn.endswith(".cpp") or fn == "register_functions.cpp":
            continue
        text = open(os.path.join(stage, fn)).read()
        m = ADDR_RE.search(text)
        start = int(m.group(1), 16) if m else None
        out, opened = [], False
        for line in text.split("\n"):
            if line.strip() == "#include <ps2_recompiled_functions.h>":
                out.append('#include "%s"' % header)
                out.append("#include <cstring>")
                if start in patches:
                    out.extend(prelude)
                continue
            if not opened and (line.startswith("// Function:") or line.startswith("void ")):
                out.append("namespace %s {" % ns)
                opened = True
            out.append(line)
        if not opened:
            continue
        out.append("} // namespace " + ns)
        for kind, a, body in patches.get(start, []):
            apply_cpp_patch(out, kind, a, body, fn)
            done.add((start, a))
        with open(os.path.join(dest, prefix + fn), "w") as f:
            f.write("\n".join(out) + "\n")
    missing = [(s0, a) for s0, lst in patches.items() for _, a, _ in lst if (s0, a) not in done]
    if missing:
        sys.exit("cpp-patches: funcoes nao geradas: %s" % ", ".join("0x%x" % a for _, a in missing))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pnach", help='arquivo .pnach, ou "-" para so o --cpp-patches')
    ap.add_argument("--name", required=True, help="nome do modulo (pasta PNACH_<NOME>)")
    ap.add_argument("--when", choices=sorted(WHEN), default="always")
    ap.add_argument("--elf", default=os.path.join(bo.DEFAULT_GAME_DIR, "SLES_556.05"))
    ap.add_argument("--elf-name", default="SLES_556.05", help="nome do ELF para o override do jogo")
    ap.add_argument("--entry", default="0x00100008", help="entrada do ELF para o override do jogo")
    ap.add_argument("--cpp-patches", help="trocas de instrucao em C++ (ver o comeco deste arquivo)")
    ap.add_argument("--skip", help="arquivo com faixas 'inicio-fim' (hex) cujas escritas do .pnach sao ignoradas")
    args = ap.parse_args()

    name = args.name.upper()
    ns = "ps2pnach_" + name
    # "-" = sem .pnach (so as trocas do --cpp-patches, ex. tools/overlays/un5_cheats.cpppatch)
    if args.pnach == "-":
        if not args.cpp_patches:
            sys.exit("sem .pnach e sem --cpp-patches: nada a fazer")
        pnach_name = os.path.basename(args.cpp_patches)
        patches, skipped = [], 0
    else:
        pnach_name = os.path.basename(args.pnach)
        patches, skipped = parse_pnach(args.pnach)
    print("%s: %d escritas (%d de tipo nao suportado ignoradas)" % (pnach_name, len(patches), skipped))
    if args.skip:
        ranges = []
        for ln in open(args.skip, encoding="utf-8"):
            ln = ln.split("#")[0].strip()
            if ln:
                lo, _, hi = ln.partition("-")
                ranges.append((int(lo, 16), int(hi or lo, 16)))
        keep = [p for p in patches if not any(lo <= p[1] <= hi for lo, hi in ranges)]
        print("--skip: %d escritas ignoradas" % (len(patches) - len(keep)))
        patches = keep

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
    prelude, cpp = parse_cpp_patches(args.cpp_patches) if args.cpp_patches else ([], [])
    cpp_main = {}  # inicio da funcao -> [(tipo, endereco, corpo)]
    cpp_ovl = {}   # overlay -> {inicio -> (inicio, fim, nome)}, e os patches por funcao
    cpp_ovl_patches = {}
    ovl_ranges = {}
    for kind, ovl, a, body in cpp:
        if ovl is None:
            f = func_of(a)
            if not f:
                sys.exit("cpp-patches: 0x%x fora das funcoes do ELF principal" % a)
            affected[f[0]] = f
            cpp_main.setdefault(f[0], []).append((kind, a, body))
        else:
            if ovl not in ovl_ranges:
                ovl_ranges[ovl] = function_ranges([os.path.join(src, "overlays", ovl)])
            f = next((r for r in ovl_ranges[ovl] if r[0] <= a < r[1]), None)
            if not f:
                sys.exit("cpp-patches: 0x%x fora das funcoes do overlay %s" % (a, ovl))
            cpp_ovl.setdefault(ovl, {})[f[0]] = f
            cpp_ovl_patches.setdefault((ovl, f[0]), []).append((kind, a, body))
    if cpp:
        print("patches em C++: %d (%d funcoes do ELF, %d de overlays)" % (len(cpp), len(cpp_main), sum(len(v) for v in cpp_ovl.values())))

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
        install_functions(stage, dest, header, ns, prelude, cpp_main)

    # funcoes de overlays com patches em C++: recompiladas do .BIN do overlay, trocadas na tabela dele
    ovl_entries = []
    for ovl, funcs in sorted(cpp_ovl.items()):
        # Funcoes do overlay que desviam para o MEIO de uma funcao com patch (ex. 0x709820 termina com "b 0x70996c",
        # dentro de 0x709900): sem elas na recompilacao a funcao trocada nao ganha o rotulo nem a entrada na tabela, e o
        # despacho por esse endereco caia na copia sem patch. Entram junto (sem patch, mesmo codigo).
        funcs = dict(funcs)
        odir = os.path.join(bo.REPO, "ps2xRuntime", "src", "overlays", ovl)
        spans = sorted(funcs.values())
        added = 0
        # Mesmo caso com tabela de saltos (switch: sltiu n / lui+addiu tabela / jr): o executor de eventos 0x7f5ff0 salta
        # para 0x7f62ac, no meio de 0x7f6288. Sem a funcao do switch a recompilacao nao ve a tabela e a funcao com patch
        # fica sem a entrada 0x7f62ac (o Wait dos scripts caia na copia sem patch).
        jt_data = open(os.path.join(bo.DEFAULT_GAME_DIR, "PRG", ovl + ".BIN"), "rb").read()
        jt_base = struct.unpack_from("<I", jt_data, 8)[0]
        asm_re = re.compile(r"// 0x([0-9a-f]+): 0x[0-9a-f]+\s+(\w+(?:\.\w+)?)\s+(.*)")

        def jump_table_targets(src):
            out, n, hi, tbl = [], None, {}, None
            for am2 in asm_re.finditer(src):
                op, args = am2.group(2), [a.strip() for a in am2.group(3).split(",")]
                try:
                    if op == "sltiu" and len(args) == 3:
                        n = int(args[2], 16)
                    elif op == "lui" and len(args) == 2:
                        hi[args[0]] = int(args[1], 16) << 16
                    elif op == "addiu" and len(args) == 3 and args[1] in hi:
                        tbl = (hi[args[1]] + int(args[2], 16)) & 0xFFFFFFFF
                    elif op == "jr" and args[0] != "$ra" and n and tbl:
                        o = tbl - jt_base
                        if 0 <= o and o + 4 * n <= len(jt_data):
                            out.extend(struct.unpack_from("<%dI" % n, jt_data, o))
                        n, tbl = None, None
                except ValueError:
                    pass
            return out

        if os.path.isdir(odir):
            for fn in os.listdir(odir):
                fm = re.match(r"(FUN_[0-9a-f]+)_0x([0-9a-f]+)\.cpp$", fn)
                if not fm or int(fm.group(2), 16) in funcs:
                    continue
                src = open(os.path.join(odir, fn), encoding="utf-8", errors="replace").read()
                am = re.search(r"// Address: 0x([0-9a-fA-F]+) - 0x([0-9a-fA-F]+)", src)
                if not am:
                    continue
                targets = [int(tm.group(1), 16) for tm in re.finditer(r"ctx->pc = 0x([0-9A-Fa-f]+)u;\s*return;", src)]
                targets += jump_table_targets(src)
                for t in targets:
                    if any(s0 < t < e0 for s0, e0, _ in spans):
                        s1, e1 = int(am.group(1), 16), int(am.group(2), 16)
                        funcs[s1] = (s1, e1, "%s_0x%x" % (fm.group(1), s1))
                        added += 1
                        break
        if added:
            print("%s: %d funcoes que desviam para dentro das com patch entram junto" % (ovl, added))
        data = open(os.path.join(bo.DEFAULT_GAME_DIR, "PRG", ovl + ".BIN"), "rb").read()
        obase = struct.unpack_from("<I", data, 8)[0]
        ostage = os.path.join(work, "recomp_stage_" + ovl)
        shutil.rmtree(ostage, ignore_errors=True)
        os.makedirs(ostage)
        oelf = os.path.join(work, "PNACH_%s_%s.elf" % (name, ovl))
        bo.build_elf(oelf, obase, data)
        ocsv = os.path.join(work, "PNACH_%s_%s.csv" % (name, ovl))
        with open(ocsv, "w", newline="") as f:
            cw = csv.writer(f)
            cw.writerow(["Name", "Start", "End", "Size"])
            for s0, e0, fname in sorted(funcs.values()):
                cw.writerow([fname.rsplit("_0x", 1)[0], "0x%08X" % s0, "0x%08X" % e0, e0 - s0])
        otoml = os.path.join(work, "config_%s.toml" % ovl)
        bo.write_toml(otoml, oelf, ostage, ocsv)
        r = subprocess.run([bo.find_recomp_exe(), otoml], cwd=work)
        if r.returncode != 0:
            sys.exit("ps2_recomp falhou no overlay %s (%d)" % (ovl, r.returncode))
        ons = "%s_%s" % (ns, ovl)
        oheader = ons + "_functions.h"
        with open(os.path.join(ostage, "ps2_recompiled_functions.h")) as f:
            odecls = [l.rstrip() for l in f if l.startswith("void ") and l.rstrip().endswith(";")]
        with open(os.path.join(dest, oheader), "w") as f:
            f.write("// Gerado por tools/overlays/build_pnach.py - overlay %s\n#pragma once\n#include <cstdint>\n"
                    "struct R5900Context;\nclass PS2Runtime;\nnamespace %s {\n%s\n}\n" % (ovl, ons, "\n".join(odecls)))
        with open(os.path.join(ostage, "register_functions.cpp")) as f:
            for line in f:
                m = bo.TABLE_RE.search(line)
                if m:
                    ovl_entries.append((ovl, int(m.group(2), 16), "%s::%s" % (ons, m.group(1)), oheader))
        install_functions(ostage, dest, oheader, ons, prelude, {k[1]: v for k, v in cpp_ovl_patches.items() if k[0] == ovl},
                          prefix=ovl + "_")

    t = ["// Gerado por tools/overlays/build_pnach.py a partir de %s\n" % pnach_name,
         '#include "ps2_runtime.h"\n#include "game_overrides.h"\n#include <cstdio>\n']
    if entries:
        t.append('#include "%s"\n' % header)
    for oh in sorted({e[3] for e in ovl_entries}):
        t.append('#include "%s"\n' % oh)
    t.append("\nuint32_t ps2ForcedVideoMode(); // EeScheduler.cpp: 2 = NTSC, 3 = PAL, 0 = o que o jogo pedir\nbool ps2HostFsLayout();       // ps2_runtime.cpp: DATA\\ROFS existe (arquivos soltos)\n\nnamespace %s_tbl\n{\n" % ns)
    t.append("    // endereco, valor, bytes, so na partida, base do overlay (0 = sempre)\n")
    if writes:
        t.append("    const ps2_game_overrides::PnachWrite kWrites[] = {\n")
        for a, v, size, once, ob in writes:
            t.append("        {0x%08Xu, 0x%08Xu, %d, %s, 0x%08Xu},\n" % (a, v, size, "true" if once else "false", ob))
        t.append("    };\n    const size_t kWriteCount = sizeof(kWrites) / sizeof(kWrites[0]);\n")
    else:
        t.append("    const ps2_game_overrides::PnachWrite *const kWrites = nullptr;\n    const size_t kWriteCount = 0;\n")
    if entries:
        t.append("    struct Fn\n    {\n        uint32_t addr;\n        PS2Runtime::RecompiledFunction fn;\n    };\n")
        t.append("    // funcoes recompiladas com as instrucoes do patch (inicio e pontos de retomada)\n")
        t.append("    const Fn kFns[] = {\n")
        for addr, fn in sorted(entries):
            t.append("        {0x%08Xu, %s::%s},\n" % (addr, ns, fn))
        t.append("    };\n")
    if ovl_entries:
        t.append("    struct OvlFn\n    {\n        const char *overlay;\n        uint32_t addr;\n        ps2_game_overrides::RecompiledFn fn;\n    };\n")
        t.append("    // funcoes de overlays com os patches em C++ (inicio e pontos de retomada)\n")
        t.append("    const OvlFn kOvlFns[] = {\n")
        for ovl, addr, fn, _ in sorted(ovl_entries):
            t.append('        {"%s", 0x%08Xu, %s},\n' % (ovl, addr, fn))
        t.append("    };\n")
    t.append("\n    void applyPnach(PS2Runtime &runtime)\n    {\n        if (!(%s))\n            return;\n" % WHEN[args.when])
    if entries:
        t.append("        for (const Fn &f : kFns)\n            runtime.replaceFunction(f.addr, f.fn);\n")
    if ovl_entries:
        t.append("        for (const OvlFn &f : kOvlFns)\n            if (!ps2_game_overrides::replaceOverlayFunction(f.overlay, f.addr, f.fn))\n"
                 '                std::fprintf(stderr, "[pnach] overlay %s sem 0x%x\\n", f.overlay, f.addr);\n')
    t.append('        ps2_game_overrides::addPnachWrites(runtime, kWrites, kWriteCount, "%s");\n' % pnach_name)
    t.append('        std::fprintf(stderr, "[pnach] %s ativo: %%zu escritas, %d funcoes recompiladas com o patch\\n",\n'
             '                     kWriteCount);\n' % (pnach_name, len(affected)))
    t.append("    }\n}\n\n")
    t.append('PS2_REGISTER_GAME_OVERRIDE("pnach %s", "%s", %s, 0u, %s_tbl::applyPnach);\n' % (pnach_name, args.elf_name, args.entry, ns))
    with open(os.path.join(dest, ns + "_table.cpp"), "w") as f:
        f.write("".join(t))
    print("instalado em %s: %d funcoes, %d entradas (+%d de overlays), %d escritas" % (dest, len(affected), len(entries), len(ovl_entries), len(writes)))


if __name__ == "__main__":
    main()
