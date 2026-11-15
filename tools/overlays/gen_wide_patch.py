#!/usr/bin/env python3
"""gen_wide_patch.py -- gera o bloco de widescreen do un5_fps.cpppatch a partir do linker.asm do mod do usuario (UN6).

O mod chama funcoes novas (fixScrenFx / fixGlobalScrenFx, em C) em ~150 lugares do ELF e do overlay BTL. Aqui cada
lugar vira um patch em C++ ligado por un5WideOn() (F1 > Video), sem code caves:
  fixScrenFx: o bloco de 3 instrucoes (mtc1 zero,f12 / lui rX,0x4400 / mtc1 rX,f14) carrega o retangulo do efeito de tela
              (x=0, largura=512); com widescreen vira x=-128, largura=768 (todos os fades/flashes/overlays de tela cheia).
  fixGlobalScrenFx: chamadas de 0x10bd20 (efeito global) cujo raio X (+0x10) ganha +0.3418 (bloom, ~4/3 do 0.75).
Uso: python tools/overlays/gen_wide_patch.py <linker.asm> --elf SLES_556.05 --btl BTL.BIN
"""
import argparse
import re
import struct
import sys

BEGIN = "# ==== WIDESCREEN (gerado por tools/overlays/gen_wide_patch.py) ===="
END = "# ==== /WIDESCREEN ===="


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("linker")
    ap.add_argument("--elf", required=True)
    ap.add_argument("--btl", required=True)
    ap.add_argument("--patch", default="tools/overlays/un5_fps.cpppatch")
    a = ap.parse_args()

    lines = open(a.linker, encoding="utf-8", errors="replace").read().split("\n")
    sites = {"fixScrenFx": {"ELF": [], "BTL": []}, "fixGlobalScrenFx": {"ELF": [], "BTL": []}}
    for i, l in enumerate(lines):
        m = re.match(r"\.org\s+([^;]+?)\s*(;.*)?$", l)
        if not m or i + 1 >= len(lines):
            continue
        mm = re.match(r"jal (fixScrenFx|fixGlobalScrenFx)$", lines[i + 1].strip())
        if not mm:
            continue
        ov = "BTL" if (m.group(2) and "@BTL" in m.group(2)) else "ELF"
        sites[mm.group(1)][ov] += [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", m.group(1))]

    elf = open(a.elf, "rb").read()
    ph = struct.unpack_from("<I", elf, 0x1C)[0]
    _, off, va, _, _, _, _, _ = struct.unpack_from("<8I", elf, ph)
    btl = open(a.btl, "rb").read()
    base = struct.unpack_from("<I", btl, 8)[0]

    def word(ov, x):
        return struct.unpack_from("<I", elf, off + x - va)[0] if ov == "ELF" else struct.unpack_from("<I", btl, x - base)[0]

    out = [BEGIN,
           "# O widescreen do mod do usuario: a escala X da tela (0.75) fica em un5_overrides.cpp; aqui o resto do motor.",
           "# Constantes do motor (so com o widescreen ligado): 0x10deb0 largura 512 -> 688, 0x10e110 2.0 -> 2.3125,",
           "# 0x10f08c 512 -> 672 (projecao); o blur do passe de 0x1a4374 fica desligado.",
           "@replace 0x10deb0",
           "    SET_GPR_S32(ctx, 2, (int32_t)((un5WideOn() ? 0x442Cu : 0x4400u) << 16));",
           "@replace 0x10e110",
           "    SET_GPR_S32(ctx, 2, (int32_t)((un5WideOn() ? 0x4014u : 0x4000u) << 16));",
           "@replace 0x10f08c",
           "    SET_GPR_S32(ctx, 2, (int32_t)((un5WideOn() ? 0x4428u : 0x4400u) << 16));",
           "@before 0x10a6b0",
           "    if (un5WideOn() && GPR_U32(ctx, 31) == 0x1A437Cu) { ctx->pc = GPR_U32(ctx, 31); return; }",
           "",
           "# Bloom: so as chamadas de 0x10bd20 do mod (nao todas) somam 0.3418 ao raio X (+0x10).",
           "@replace 0x10bd6c",
           "    { float v = ctx->f[0] + (g_un5BloomFix ? 0.341796875f : 0.0f); g_un5BloomFix = 0; uint32_t bits; std::memcpy(&bits, &v, sizeof(bits)); WRITE32(ADD32(GPR_U32(ctx, 2), 16), bits); }"]
    nglobal = 0
    for ov in ("ELF", "BTL"):
        for x in sites["fixGlobalScrenFx"][ov]:
            if word(ov, x) != 0x0C042F48:  # jal 0x10bd20
                sys.exit("fixGlobalScrenFx em %s 0x%x nao e 'jal 0x10bd20'" % (ov, x))
            out += ["@before %s0x%x" % ("BTL:" if ov == "BTL" else "", x), "    g_un5BloomFix = un5WideOn();"]
            nglobal += 1
    out += ["", "# Retangulo dos efeitos de tela cheia: depois de cada 'mtc1 rX,f14' do bloco de 3 instrucoes."]
    nscr = 0
    for ov in ("ELF", "BTL"):
        for x in sorted(set(sites["fixScrenFx"][ov])):
            w0, w1, w2 = word(ov, x), word(ov, x + 4), word(ov, x + 8)
            ok = ((w0 >> 26) == 0x11 and ((w0 >> 21) & 31) == 4 and ((w0 >> 11) & 31) == 12 and ((w0 >> 16) & 31) == 0
                  and (w1 >> 26) == 0x0F and (w1 & 0xFFFF) == 0x4400
                  and (w2 >> 26) == 0x11 and ((w2 >> 21) & 31) == 4 and ((w2 >> 11) & 31) == 14 and ((w2 >> 16) & 31) == ((w1 >> 16) & 31))
            if not ok:
                sys.exit("fixScrenFx em %s 0x%x: bloco inesperado %08x %08x %08x" % (ov, x, w0, w1, w2))
            out += ["@after %s0x%x" % ("BTL:" if ov == "BTL" else "", x + 8),
                    "    if (un5WideOn()) { ctx->f[12] = -128.0f; ctx->f[14] = 768.0f; }"]
            nscr += 1
    out.append(END)

    text = open(a.patch, encoding="utf-8", newline="").read()
    nl = "\r\n" if "\r\n" in text else "\n"
    text = text.replace("\r\n", "\n")
    if BEGIN in text:
        text = text[:text.index(BEGIN)].rstrip("\n") + "\n"
    else:
        text = text.rstrip("\n") + "\n"
    # prelude: declaracoes
    decl = "int un5WideOn();                                                                // src/runner/un5_overrides.cpp: widescreen ligado (F1 > Video)\nextern int g_un5BloomFix;                                                       // src/runner/un5_overrides.cpp\n"
    if "g_un5BloomFix;" not in text:
        text = text.replace("%prelude\n", "%prelude\n" + decl, 1)
    elif "int un5WideOn();" not in text:
        text = text.replace("%prelude\n", "%prelude\nint un5WideOn();\n", 1)
    text += "\n" + "\n".join(out) + "\n"
    open(a.patch, "w", encoding="utf-8", newline="").write(text.replace("\n", nl))
    print("fixScrenFx: %d pontos, bloom: %d, no %s" % (nscr, nglobal, a.patch))


if __name__ == "__main__":
    main()
