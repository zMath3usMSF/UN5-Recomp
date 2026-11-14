"""Recompila um overlay do UN5 (PRG/*.BIN) para ps2xRuntime/src/overlays/<NOME>.

Os overlays (BTL.BIN, ADV.BIN, ETC.BIN, ...) sao carregados pelo jogo em tempo de
execucao sempre no mesmo endereco (0x6c6d00). O ELF principal so reserva o espaco
(segmentos com filesz 0), entao o ps2_recomp nunca viu esse codigo.

Passos:
  1. monta um ELF minimo com uma unica secao .text = conteudo do .BIN na base do overlay
     (o endereco base vem do proprio header 'MWo3' do arquivo);
  2. monta o CSV de funcoes do overlay (o CSV do Ghidra do overlay, ou o CSV principal
     filtrado pela faixa do overlay) e um config.toml sem stubs;
  3. roda o ps2_recomp;
  4. copia o resultado para ps2xRuntime/src/overlays/<NOME>/, dentro do namespace
     ps2ovl_<NOME>, com uma tabela de funcoes propria que se registra no runtime.
     O runtime so usa essa tabela quando o header em memoria (base+0 = 'MWo3',
     base+4 = id) diz que esse overlay e o que esta carregado.

Uso (na raiz do repo):
  python tools/overlays/build_overlay.py BTL
  python tools/overlays/build_overlay.py ADV --csv C:/caminho/ADV.csv
As funcoes nos vaos do CSV (find_gap_functions.py) e as do descritor do modulo
(header +0x18) entram sozinhas; --extra so para casos que escaparem disso.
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
import discover_functions  # noqa: E402
import find_gap_functions  # noqa: E402

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
DEFAULT_GAME_DIR = os.environ.get("UN5_GAME_DIR", "game")
DEFAULT_MAIN_CSV = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "games", "un5", "functions.csv")
OVERLAY_MAGIC = 0x336F574D  # 'MWo3'


def find_recomp_exe():
    candidates = [
        os.path.join(REPO, "out", "build", "x64-Release", "ps2xRecomp", "ps2_recomp.exe"),
        os.path.join(REPO, "out", "build", "ps2xRecomp", "Debug", "ps2_recomp.exe"),
    ]
    found = [c for c in candidates if os.path.exists(c)]
    if not found:
        sys.exit("ps2_recomp.exe nao encontrado")
    return max(found, key=os.path.getmtime)


def build_elf(path, base, data):
    """ELF32 MIPS LE com .text (PROGBITS, AX) em 'base' e e_entry = 0 (sem bootstrap)."""
    shstr = b"\0.text\0.shstrtab\0"
    ehsize, phentsize, shentsize = 52, 32, 40
    ph_off = ehsize
    text_off = 0x1000
    shstr_off = text_off + len(data)
    sh_off = (shstr_off + len(shstr) + 3) & ~3

    eh = bytearray(b"\x7fELF\x01\x01\x01" + b"\0" * 9)
    eh += struct.pack("<HHIIIIIHHHHHH",
                      2, 8, 1, 0, ph_off, sh_off, 0x20924000,
                      ehsize, phentsize, 1, shentsize, 3, 2)
    ph = struct.pack("<8I", 1, text_off, base, base, len(data), len(data), 7, 0x10)
    sh = struct.pack("<10I", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    sh += struct.pack("<10I", 1, 1, 6, base, text_off, len(data), 0, 0, 0x10, 0)
    sh += struct.pack("<10I", 7, 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0)

    out = bytearray(eh)
    out += ph
    out += b"\0" * (text_off - len(out))
    out += data
    out += shstr
    out += b"\0" * (sh_off - len(out))
    out += sh
    with open(path, "wb") as f:
        f.write(out)


def write_csv(path, src_csv, lo, hi, extra_starts):
    rows = []
    seen = set()
    with open(src_csv, newline="") as f:
        for r in csv.reader(f):
            if len(r) < 3 or not r[1].lower().startswith("0x"):
                continue
            start = int(r[1], 16)
            if lo <= start < hi and start not in seen:
                end = min(int(r[2], 16), hi)
                if end - start < 8 or (end & 3):
                    # o Ghidra grava Fim = Inicio+1 em funcoes que nao analisou;
                    # sem fim valido, a funcao vai ate o inicio da proxima
                    end = 0
                rows.append((r[0], start, end))
                seen.add(start)
    for start in extra_starts:
        if start not in seen:
            rows.append(("FUN_%08x" % start, start, 0))
            seen.add(start)
    rows.sort(key=lambda x: x[1])
    # funcoes sem End (extras) terminam onde comeca a proxima
    fixed = []
    # e as do Ghidra tambem vao ate a proxima: o Ghidra as vezes corta a funcao no meio
    # (BTL 0x6d99f0 terminava em 0x6d9be0, antes do delay slot do proprio b), e o resto
    # ficava fora de qualquer funcao -> missing-target no meio da luta.
    for i, (name, start, end) in enumerate(rows):
        nxt = rows[i + 1][1] if i + 1 < len(rows) else hi
        # buracos grandes costumam ser dados (0x8ac800 virava um .cpp de 16 MB): so estende
        # quando o resto ate a proxima funcao e curto
        if end == 0 or (end < nxt and nxt - end <= 0x1000):
            end = nxt
        fixed.append((name, start, end))
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["Name", "Start", "End", "Size"])
        for name, start, end in fixed:
            w.writerow([name, "0x%08X" % start, "0x%08X" % end, end - start])
    return len(fixed)


def write_toml(path, elf, out_dir, csv_path):
    def q(p):
        return p.replace("\\", "/")
    with open(path, "w") as f:
        f.write("[general]\n")
        f.write('input = "%s"\n' % q(elf))
        f.write('output = "%s"\n' % q(out_dir))
        f.write('ghidra_output = "%s"\n' % q(csv_path))
        f.write("single_file_output = false\n")
        f.write("patch_syscalls = false\npatch_cop0 = true\npatch_cache = true\n")
        f.write("stubs = []\nskip = []\n")


TABLE_RE = re.compile(r"g_ps2RecompiledFunctionTable\[\d+\] = (\w+); // 0x([0-9a-fA-F]+)")
CALL_RE = re.compile(r"dispatchGuestBranch\(rdram, ctx, [^,]+, 0x([0-9A-Fa-f]+)u, 0x([0-9A-Fa-f]+)u, "
                     r"PS2Runtime::GuestBranchKind::(?:DirectCall|IndirectCall)")


def orphan_returns(stage):
    """Enderecos de volta de chamadas que nao tem entrada na tabela gerada.

    O Ghidra as vezes corta a funcao entre o jal e o delay slot (BTL: jal em 0x6d9d1c, a funcao seguinte comeca no
    nop 0x6d9d20): a volta (0x6d9d24) cai na outra funcao sem rotulo, e a thread que troca dentro da chamada nao tem
    onde retomar (missing-target na entrada da luta). Esses enderecos viram inicio de funcao.
    """
    entries = set()
    with open(os.path.join(stage, "register_functions.cpp")) as f:
        for line in f:
            m = TABLE_RE.search(line)
            if m:
                entries.add(int(m.group(2), 16))
    orphans = set()
    for fn in os.listdir(stage):
        if not fn.endswith(".cpp") or fn == "register_functions.cpp":
            continue
        with open(os.path.join(stage, fn)) as f:
            for m in CALL_RE.finditer(f.read()):
                ret = int(m.group(2), 16)
                if ret not in entries:
                    orphans.add(ret)
    return sorted(orphans)


def has_rows_in_range(csv_path, lo, hi):
    """True se o CSV tem funcoes suficientes dentro da faixa do overlay."""
    count = 0
    with open(csv_path, newline="") as f:
        for r in csv.reader(f):
            if len(r) >= 3 and r[1].lower().startswith("0x") and lo <= int(r[1], 16) < hi:
                count += 1
    return count >= 50


def install(name, base, overlay_id, stage, dest):
    ns = "ps2ovl_" + name
    header_name = ns + "_functions.h"
    guard = (ns + "_FUNCTIONS_H").upper()

    os.makedirs(dest, exist_ok=True)
    written = set()

    def put(fname, text):
        """Grava so se mudou, para o VS nao recompilar o overlay inteiro a cada geracao."""
        written.add(fname)
        path = os.path.join(dest, fname)
        if os.path.exists(path):
            with open(path) as f:
                if f.read() == text:
                    return
        with open(path, "w") as f:
            f.write(text)

    # header com as declaracoes, dentro do namespace
    decls = []
    with open(os.path.join(stage, "ps2_recompiled_functions.h")) as f:
        for line in f:
            if line.startswith("void ") and line.rstrip().endswith(";"):
                decls.append(line.rstrip())
    put(header_name,
        "// Gerado por tools/overlays/build_overlay.py - overlay %s\n" % name
        + "#ifndef %s\n#define %s\n\n#include <cstdint>\n\n" % (guard, guard)
        + "struct R5900Context;\nclass PS2Runtime;\n\nnamespace %s {\n" % ns
        + "\n".join(decls) + "\n}\n\n#endif\n")

    # tabela de funcoes do overlay
    entries = []
    with open(os.path.join(stage, "register_functions.cpp")) as f:
        for line in f:
            m = TABLE_RE.search(line)
            if m:
                entries.append((int(m.group(2), 16), m.group(1)))
    entries.sort()
    if not entries:
        sys.exit("nenhuma funcao na tabela gerada")
    tbase = entries[0][0] & ~3
    tend = (entries[-1][0] + 4 + 3) & ~3
    slots = (tend - tbase) >> 2
    t = ["// Gerado por tools/overlays/build_overlay.py - overlay %s\n" % name,
         '#include "ps2_runtime.h"\n#include "%s"\n\n' % header_name,
         "namespace %s {\n" % ns,
         "static PS2Runtime::RecompiledFunction s_table[%du] = {};\n\n" % slots,
         "namespace {\nstruct OverlayTableInitializer {\n    OverlayTableInitializer() {\n"]
    for addr, fn in entries:
        t.append("        s_table[%d] = %s; // 0x%x\n" % ((addr - tbase) >> 2, fn, addr))
    t += ["        PS2OverlayTable t{};\n",
          '        t.name = "%s";\n' % name,
          "        t.loadBase = 0x%xu;\n" % base,
          "        t.overlayId = %du;\n" % overlay_id,
          "        t.tableBase = 0x%xu;\n" % tbase,
          "        t.tableEnd = 0x%xu;\n" % tend,
          "        t.slotCount = %du;\n" % slots,
          "        t.table = s_table;\n",
          "        ps2RegisterOverlayTable(t);\n",
          "    }\n};\nstatic const OverlayTableInitializer s_initializer;\n}\n}\n"]
    put(ns + "_table.cpp", "".join(t))

    # funcoes: .cpp com o corpo dentro do namespace e o header do overlay
    count = 0
    for fn in os.listdir(stage):
        if not fn.endswith(".cpp") or fn == "register_functions.cpp":
            continue
        with open(os.path.join(stage, fn)) as f:
            lines = f.read().split("\n")
        out = []
        opened = False
        for line in lines:
            if line.strip() == "#include <ps2_recompiled_functions.h>":
                out.append('#include "%s"' % header_name)
                continue
            if not opened and (line.startswith("// Function:") or line.startswith("void ")):
                out.append("namespace %s {" % ns)
                opened = True
            out.append(line)
        if not opened:
            continue
        out.append("} // namespace %s" % ns)
        put(fn, "\n".join(out) + "\n")
        count += 1

    # funcoes que sumiram nesta geracao
    for fn in os.listdir(dest):
        if fn not in written:
            os.remove(os.path.join(dest, fn))
    return count, len(entries), tbase, tend


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("name", help="nome do overlay (BTL, ADV, ETC, ...)")
    ap.add_argument("--bin", help="arquivo do overlay (padrao: <jogo>/PRG/<NOME>.BIN)")
    ap.add_argument("--csv", help="CSV de funcoes do Ghidra para este overlay "
                                  "(padrao: CSV principal filtrado pela faixa do overlay)")
    ap.add_argument("--game", default=DEFAULT_GAME_DIR)
    ap.add_argument("--extra", default="", help="inicios extras de funcao, ex: 0x8ea080,0x8eb000")
    args = ap.parse_args()

    name = args.name.upper()
    bin_path = args.bin or os.path.join(args.game, "PRG", name + ".BIN")
    data = open(bin_path, "rb").read()
    magic, overlay_id, base = struct.unpack_from("<III", data, 0)
    if magic != OVERLAY_MAGIC:
        sys.exit("%s nao tem header MWo3" % bin_path)
    hi = base + len(data)
    print("overlay %s: id=%d base=0x%x fim=0x%x (%d bytes)" % (name, overlay_id, base, hi, len(data)))

    work = os.path.join(REPO, "out", "overlays", name)
    stage = os.path.join(work, "recomp_stage")
    if os.path.isdir(stage):
        shutil.rmtree(stage)
    os.makedirs(stage)
    elf = os.path.join(work, name + ".elf")
    build_elf(elf, base, data)

    src_csv = args.csv or DEFAULT_MAIN_CSV
    # o CSV principal traz as funcoes do BTL (carregado quando o Ghidra exportou): so vale para ele
    if not args.csv and name != "BTL" or not has_rows_in_range(src_csv, base, hi):
        # sem CSV do Ghidra para este overlay: descobre as funcoes pelo proprio codigo
        starts, _, _ = discover_functions.discover(data)
        src_csv = os.path.join(work, name + ".discovered.csv")
        discover_functions.write_csv(
            src_csv, starts, hi, ends=discover_functions.function_ends(data, starts, base, hi))
        print("sem CSV do Ghidra na faixa: %d funcoes descobertas pelo codigo" % len(starts))
    extra = [int(x, 0) for x in args.extra.split(",") if x.strip()]
    # descritor do modulo (header +0x18): ponteiros para init/funcoes do overlay
    desc = struct.unpack_from("<I", data, 0x18)[0]
    if base <= desc < hi - 16:
        for i in range(4):
            p = struct.unpack_from("<I", data, desc - base + 4 * i)[0]
            if base <= p < hi and (p & 3) == 0:
                extra.append(p)
    gaps = find_gap_functions.find_functions(data, src_csv)
    print("vaos do CSV: %d funcoes novas" % len(gaps))
    extra += [s for s, _ in gaps]
    csv_path = os.path.join(work, name + ".csv")
    n = write_csv(csv_path, src_csv, base, hi, extra)
    print("CSV: %d funcoes" % n)
    toml_path = os.path.join(work, "config.toml")
    write_toml(toml_path, elf, stage, csv_path)

    exe = find_recomp_exe()
    for attempt in range(3):
        print("rodando", exe)
        r = subprocess.run([exe, toml_path], cwd=work)
        if r.returncode != 0:
            sys.exit("ps2_recomp falhou (%d)" % r.returncode)
        orphans = [a for a in orphan_returns(stage) if base <= a < hi and a not in extra]
        if not orphans:
            break
        print("voltas de chamada sem entrada: %s -> inicio de funcao" % ", ".join("0x%x" % a for a in orphans))
        extra += orphans
        shutil.rmtree(stage)
        os.makedirs(stage)
        n = write_csv(csv_path, src_csv, base, hi, extra)
        print("CSV: %d funcoes" % n)

    dest = os.path.join(REPO, "ps2xRuntime", "src", "overlays", name)
    files, entries, tbase, tend = install(name, base, overlay_id, stage, dest)
    print("instalado em %s: %d arquivos, %d entradas na tabela [0x%x, 0x%x)"
          % (dest, files, entries, tbase, tend))


if __name__ == "__main__":
    main()
