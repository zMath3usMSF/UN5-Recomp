#!/usr/bin/env python3
"""gen_wide_patch.py -- gera o bloco de widescreen do un5_fps.cpppatch a partir do mod do usuario (UN6).

O widescreen do mod mexe no ELF e nos overlays BTL (luta) e ADV (modo aventura/RPG) de tres jeitos:
  1. o linker.asm atual (fonte em C): fixScrenFx / fixGlobalScrenFx chamados em ~150 lugares do ELF e do BTL;
  2. codigo antigo (era hex) que ficava na RAM extra do mod (0x928900-0xa28900: TextBra.bin/DLC.bin + pnach); o ELF,
     o BTL e o ADV do mod ainda chamam esse codigo (ex. 0x9417f0 = fixScrenFx antigo, 0x941820 = bloom, 0x9499xx =
     faixas do ADV). Os corpos foram lidos da RAM de um savestate do mod (UN5 Netplay\\saves\\UN6-partida.p2s) e estao
     transcritos abaixo em C++;
  3. trocas diretas de constantes (lui de float, addiu, mov.s, dados).
No recomp nao ha memoria extra: tudo vira patch em C++ ligado por un5WideOn() (F1 > Video). Cada ponto e conferido
contra o ELF/BTL/ADV original (pasta do jogo) e o do mod (a instrucao do mod tem que ser a esperada).

Fica de fora (de proposito): conversao PAL -> NTSC (3.6 -> 3.0, tabela de resolucao 0x10674c, blur 0x10b54c; ja
vem do NTSCMode.pnach), gameplay/personagens/skins, distancias de desenho do ADV (lui 0x453b/0x457a/0x459c/0x73f820).

Uso (na raiz do repo):
  python tools/overlays/gen_wide_patch.py [--mod "C:/Users/zMath3usMSF/UN6 Source Code"] [--game <pasta do jogo>]
"""
import argparse
import os
import re
import struct
import sys

BEGIN = "# ==== WIDESCREEN (gerado por tools/overlays/gen_wide_patch.py) ===="
END = "# ==== /WIDESCREEN ===="
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

WIDE_X, WIDE_W = 0xC3000000, 0x44400000      # -128.0, 768.0: retangulo de tela cheia 4:3 (0..512) -> 16:9
MTC1_ZERO_F12 = 0x44806000
MOVS_F13_F12, MOVS_F13_F31 = 0x46006346, 0x4600FB46
JAL_OLD_FIXSCRENFX = 0x0C2505FC              # jal 0x9417f0 (fixScrenFx da era hex)


def f2u(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


def u2f(u):
    return struct.unpack("<f", struct.pack("<I", u))[0]


def flit(f):
    """literal C++ de float."""
    s = repr(float(f))
    return s + "f"


class Img:
    def __init__(self, path, ov):
        self.data = open(path, "rb").read()
        self.ov = ov
        if ov == "ELF":
            ph = struct.unpack_from("<I", self.data, 0x1C)[0]
            _, off, va, _, fs, _, _, _ = struct.unpack_from("<8I", self.data, ph)
            self.base, self.lo, self.hi = va - off, va, va + fs
        else:
            self.base = struct.unpack_from("<I", self.data, 8)[0]
            self.lo, self.hi = self.base, self.base + len(self.data)

    def w(self, a):
        return struct.unpack_from("<I", self.data, a - self.base)[0]


def is_lui(w):
    return w >> 26 == 0x0F


def is_branch(w):
    op = w >> 26
    if op in (2, 3, 4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17):
        return True
    if op == 0 and (w & 0x3F) in (8, 9):
        return True
    if op == 1 and ((w >> 16) & 31) in (0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13):
        return True
    if op == 0x11 and ((w >> 21) & 31) == 8:     # bc1x
        return True
    return False


class Gen:
    def __init__(self, orig, mod):
        self.o, self.m = orig, mod
        self.out = []
        self.used = set()

    def pfx(self, ov):
        return "" if ov == "ELF" else ov + ":"

    def emit(self, kind, ov, a, code, comment=None):
        if (ov, a, kind) in self.used:
            sys.exit("ponto repetido %s 0x%x (%s)" % (ov, a, kind))
        self.used.add((ov, a, kind))
        if kind in ("replace", "after") and is_branch(self.o[ov].w(a - 4)):
            sys.exit("%s 0x%x esta num delay slot (%s)" % (ov, a, kind))
        line = "@%s %s0x%x" % (kind, self.pfx(ov), a)
        hit = "un5WideHit(%d, 0x%Xu); " % (len(self.used) - 1, ({"ELF": 0, "BTL": 1, "ADV": 2, "ETC": 3}[ov] << 28) | a)
        self.out.append(line)
        self.out.append("    " + hit + code + ((" // " + comment) if comment else ""))

    def check(self, ov, a, orig=None, mod=None):
        wo, wm = self.o[ov].w(a), self.m[ov].w(a)
        if orig is not None and wo != orig:
            sys.exit("%s 0x%x: original %08x, esperado %08x" % (ov, a, wo, orig))
        if mod is not None and wm != mod:
            sys.exit("%s 0x%x: mod %08x, esperado %08x" % (ov, a, wm, mod))
        return wo, wm

    def text(self, *lines):
        self.out.extend(lines)

    # --- trocas de lui (constante float): o mod so muda o imediato
    def lui(self, ov, a, comment=None):
        wo, wm = self.o[ov].w(a), self.m[ov].w(a)
        if not (is_lui(wo) and is_lui(wm) and (wo >> 16) == (wm >> 16) and wo != wm):
            sys.exit("%s 0x%x: nao e troca de lui (%08x -> %08x)" % (ov, a, wo, wm))
        rt = (wo >> 16) & 31
        c = comment or "%g -> %g" % (u2f((wo & 0xFFFF) << 16), u2f((wm & 0xFFFF) << 16))
        self.emit("replace", ov, a, "SET_GPR_S32(ctx, %d, (int32_t)((un5WideOn() ? 0x%04Xu : 0x%04Xu) << 16));"
                  % (rt, wm & 0xFFFF, wo & 0xFFFF), c)

    # --- bloco de 3 instrucoes do retangulo de tela cheia: mtc1 zero,f12 / lui rX,0x4400 / mtc1 rX,f14
    def scren_block(self, ov, x):
        w0, w1, w2 = self.o[ov].w(x), self.o[ov].w(x + 4), self.o[ov].w(x + 8)
        ok = (w0 == MTC1_ZERO_F12 and is_lui(w1) and (w1 & 0xFFFF) == 0x4400
              and (w2 >> 21) == 0x224 and ((w2 >> 11) & 31) == 14 and ((w2 >> 16) & 31) == ((w1 >> 16) & 31))
        if not ok:
            sys.exit("fixScrenFx em %s 0x%x: bloco inesperado %08x %08x %08x" % (ov, x, w0, w1, w2))
        return (w1 >> 16) & 31

    def diff_words(self, ov, cond):
        o, m = self.o[ov], self.m[ov]
        n = min(len(o.data), len(m.data))
        for a in range(o.lo, o.hi, 4):
            if a - o.base + 4 > n:
                break
            wo, wm = o.w(a), m.w(a)
            if wo != wm and cond(a, wo, wm):
                yield a, wo, wm


def parse_linker(path):
    """{nome: {ELF: [...], BTL: [...]}} das chamadas 'jal nome' em .org do linker.asm."""
    lines = open(path, encoding="utf-8", errors="replace").read().split("\n")
    sites = {}
    for i, l in enumerate(lines):
        m = re.match(r"\.org\s+([^;]+?)\s*(;.*)?$", l)
        if not m or i + 1 >= len(lines):
            continue
        mm = re.match(r"jal (fixScrenFx|fixGlobalScrenFx)$", lines[i + 1].strip())
        if not mm:
            continue
        ov = "BTL" if (m.group(2) and "@BTL" in m.group(2)) else "ELF"
        sites.setdefault(mm.group(1), {"ELF": [], "BTL": []})[ov] += [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", m.group(1))]
    return sites


# Posicoes X da HUD de luta (BTL). Comentario quando se sabe o que e.
BTL_HUD = [
    (0x73e458, "nome do golpe"), (0x73e9e0, "nome do golpe"), (0x73e8b8, "nome do golpe"), (0x73e944, "nome do golpe"),
    (0x6ca244, "contador de hits P1"), (0x6ca26c, "contador de hits P2"),
    (0x724f90, None), (0x724fa0, None), (0x72cb88, None), (0x72cbd4, None), (0x72cc94, None), (0x72cd98, None),
    (0x72cfec, None), (0x72d07c, None), (0x730858, None), (0x730868, None), (0x732bd0, None), (0x732c28, None),
    (0x834494, None), (0x8344d4, None), (0x834584, None), (0x847b98, None), (0x89ebbc, None), (0x89ec70, None),
    (0x89ee64, None),
]

# lui do ADV que nao sao de widescreen: velocidade PAL (3.6 -> 3.0) e distancias de desenho/culling
ADV_LUI_SKIP_IMM = {0x4066, 0x453B, 0x457A, 0x459C}
ADV_LUI_SKIP_ADDR = {0x73F820}

# Faixas de janela do ADV (largura 512 -> 2048): o mod troca 'sw zero,0x50(base)' (x = 0) por um j para o codigo
# antigo, que poe em f28 o x novo e grava; os 'sw zero' seguintes da mesma janela viram 'swc1 f28'. Aqui o f28 do
# mod vira a variavel g_un5AdvBandX (un5_overrides.cpp), sem sujar registrador.
#   site: (destino do j, reg. base, expressao do x)
ADV_BAND_HOOKS = {
    0x759F58: (0x949910, 21, "ctx->f[1] - 160.0f"),
    0x721660: (0x9499B0, 20, "ctx->f[21] - 224.0f"),
    0x75B948: (0x9499E0, 20, "ctx->f[20] - 224.0f"),
    0x75A8A4: (0x949A10, 20, "ctx->f[20] - 224.0f"),
    0x7B5FC8: (0x949A40, 20, "ctx->f[20] - 224.0f"),
}
# sw zero,0xe0(v0) -> j 0x9499x0 (sw 0xc5000000 = -2048.0)
ADV_E0_HOOKS = {0x7B61E0: 0x949950, 0x7B62A0: 0x949960, 0x7B62F4: 0x949970, 0x7B63B4: 0x949980, 0x7B6408: 0x949990}

# dados do ADV lidos por lwc1 (o mod troca o valor na tabela): endereco do dado -> valor novo
ADV_DATA = {0x855A60: None, 0x862310: None, 0x862320: None, 0x862330: None, 0x862334: None, 0x862340: None}


FADE_FUNCS = {0x184E60, 0x184D20, 0x184DC0, 0x314620, 0x35F410}


def writes_f12(w):
    op = w >> 26
    if op == 0x31 and ((w >> 16) & 31) == 12:          # lwc1 f12
        return True
    if op == 0x11:
        fmt = (w >> 21) & 31
        if fmt == 4 and ((w >> 11) & 31) == 12:        # mtc1 f12
            return True
        if fmt in (16, 20) and ((w >> 6) & 31) == 12:  # aritmetica com fd = f12
            return True
    return False


def j_to(w, target):
    return (w >> 26) in (2, 3) and ((w & 0x3FFFFFF) << 2) == target


def find_lwc1(img, target):
    """lwc1 fN, lo(rX) logo depois de lui rX, hi com endereco == target."""
    hits = []
    for a in range(img.lo + 0x40, img.hi - 8, 4):
        w = img.w(a)
        if not is_lui(w):
            continue
        rt = (w >> 16) & 31
        x = img.w(a + 4)
        if x >> 26 == 0x31 and ((x >> 21) & 31) == rt:
            ea = (((w & 0xFFFF) << 16) + ((x & 0xFFFF) ^ 0x8000) - 0x8000) & 0xFFFFFFFF
            if ea == target:
                hits.append((a + 4, (x >> 16) & 31))
    return hits


def build(g, linker):
    o, m = g.o, g.m
    g.text(BEGIN,
           "# Widescreen do mod do usuario (UN6) sem a memoria extra dele: a escala X da HUD (0.75) fica em 0x10ee48 acima e",
           "# no objeto de tela (un5_overrides.cpp); aqui o resto, do ELF e dos overlays BTL (luta) e ADV (aventura).",
           "",
           "# Motor: 0x10deb0 largura 512 -> 688, 0x10f08c 512 -> 672 (projecao), 0x10f5f8 escala X 0.75",
           "# do primeiro objeto de tela; o blur do passe de 0x1a4374 (jal 0x10a6b0 -> nop no mod) fica desligado.",
           "# Matriz de tela da camera (cam+0x100, usada por 0x10e480/0x3837b0 para por icones/barras sobre objetos 3D): o",
           "# 688 do mod vale para X e Y, e o mod empurrava o centro Y para cima (0x10e110 2.0 -> 2.3125) para compensar;",
           "# isso so acerta numa distancia (longe = icone alto demais). Aqui so o X usa 688: o Y volta a 512 (0x10e0a0) e o",
           "# centro Y fica 2.0, como no 4:3 -- os icones ficam presos ao objeto em qualquer angulo.")
    g.lui("ELF", 0x10DEB0)
    g.check("ELF", 0x10E110, orig=0x3C024000, mod=0x3C024014)   # lui 2.0 -> 2.3125 do mod: nao aplicado
    g.check("ELF", 0x10E0A0, orig=0xE60000D4)   # swc1 f0, 0xd4(s0)
    g.emit("after", "ELF", 0x10E0A0, "un5WideIconScaleY(rdram, ctx);", "escala Y da matriz de tela: 688 -> 512 (un5_overrides.cpp)")
    g.text("@after 0x10e120", "    un5WideIconCenterY(rdram, ctx); // centro Y da matriz de tela (un5_overrides.cpp)",
           "@before 0x10e3dc", "    un5WideIconDiag(rdram, ctx); // [diag] PS2_UN5_ICONLOG")
    for a in (0x10F08C, 0x10F5F8):
        g.lui("ELF", a)
    g.check("ELF", 0x1A4374, orig=0x0C0429AC, mod=0)
    g.emit("before", "ELF", 0x10A6B0, "if (un5WideOn() && GPR_U32(ctx, 31) == 0x1A437Cu) { ctx->pc = GPR_U32(ctx, 31); return; }")
    g.text("# Cam_ScreenSetup (0x10eee0) monta a matriz 2D da tela so na criacao: cada chamada fica guardada e o flip a refaz",
           "# quando o widescreen muda (un5_overrides.cpp), para valer em tempo real.")
    g.emit("before", "ELF", 0x10EEE0, "un5WideScreenSetupBegin(ctx);")
    g.check("ELF", 0x10F190, orig=0xDFBF0010)
    g.emit("before", "ELF", 0x10F190, "un5WideScreenSetupEnd(rdram);")
    g.text("# A escala X 0.75 de 0x10f5f8 vai para obj+0x274 da camera criada por 0x10f4f0 -> 0x10f640 -> setter 0x10eed0;",
           "# essas cameras ficam guardadas para a troca 0.75 <-> 1.0 em tempo real.")
    g.text("# Faixa de descricao dos menus (sprite 512x48 em 0x38ea7c, achada pelo diag abaixo): so durante o MakePacket vira",
           "# x = -128, largura 768 (un5_overrides.cpp). O 0x1f1a9c (sprite generico) fica: e o fundo com foto da tela de idioma.")
    for call, after in ((0x38EA7C, 0x38EA84),):
        g.check("ELF", call, orig=0x0C074520)   # jal 0x1d1480
        g.emit("before", "ELF", call, "un5WideSpriteFull(rdram, GPR_U32(ctx, 4));")
        g.emit("before", "ELF", after, "un5WideSpriteRestore(rdram);")
    g.text("# [diag] PS2_WIDE_LOG: sprites largos e efeitos de tela ainda com largura 512 -> un5_wide_rects.txt")
    for f in (0x1D14D0, 0x184E60, 0x184D20, 0x184DC0, 0x314620, 0x35F410):
        g.emit("before", "ELF", f, "un5WideDiag(0x%Xu, rdram, ctx);" % f)
    g.check("ELF", 0x10F60C, orig=0x0C043D90)   # jal 0x10f640
    g.emit("before", "ELF", 0x10F60C, "g_un5CamWideScale = 1;")
    g.emit("before", "ELF", 0x10F614, "g_un5CamWideScale = 0;")
    g.check("ELF", 0x10EED4, orig=0xE48D0278)
    g.emit("after", "ELF", 0x10EED4, "un5WideCamScaleSet(GPR_U32(ctx, 4));")

    g.text("", "# Bloom/efeito global (0x10bd20): no mod o fim da funcao pula para 0x941820 (f0 += 0.3418 antes de gravar o raio X",
           "# em +0x10), em TODAS as chamadas; o fixGlobalScrenFx do linker.asm e a mesma conta para os chamadores dele.")
    g.check("ELF", 0x10BD6C, orig=0xE4400010, mod=0x08250608)
    g.emit("replace", "ELF", 0x10BD6C, "{ float v = ctx->f[0] + (un5WideOn() ? 0.341796875f : 0.0f); uint32_t bits; std::memcpy(&bits, &v, sizeof(bits)); WRITE32(ADD32(GPR_U32(ctx, 2), 16), bits); }")
    for ov in ("ELF", "BTL"):
        for x in linker.get("fixGlobalScrenFx", {}).get(ov, []):
            g.check(ov, x, orig=0x0C042F48)   # jal 0x10bd20 (o hook acima ja cobre)

    # --- retangulos de tela cheia
    g.text("", "# Retangulo dos fades/efeitos de tela cheia: depois do 'mtc1 rX,f14' do bloco mtc1 zero,f12 / lui rX,0x4400 / mtc1 rX,f14",
           "# vira x = -128, largura = 768 (fixScrenFx; no ADV o mod chama a versao antiga 0x9417f0, mesma conta).")
    blocks = {"ELF": set(), "BTL": set(), "ADV": set()}
    for ov in ("ELF", "BTL"):
        for x in linker.get("fixScrenFx", {}).get(ov, []):
            blocks[ov].add(x)
    for ov in ("ELF", "BTL", "ADV"):
        for a, wo, wm in g.diff_words(ov, lambda a, wo, wm: wm == JAL_OLD_FIXSCRENFX):
            if wo != MTC1_ZERO_F12:
                sys.exit("%s 0x%x: jal 0x9417f0 sobre %08x" % (ov, a, wo))
            blocks[ov].add(a)
    for ov in ("ELF", "BTL", "ADV"):
        g.text("# %s: %d pontos" % (ov, len(blocks[ov])))
        for x in sorted(blocks[ov]):
            reg = g.scren_block(ov, x)
            if ov == "ADV" and reg != 2:
                sys.exit("ADV 0x%x: o fixScrenFx antigo devolve v0, aqui o lui e em r%d" % (x, reg))
            g.emit("after", ov, x + 8, "if (un5WideOn()) { ctx->f[12] = -128.0f; ctx->f[14] = 768.0f; }")

    g.text("", "# O 'mov.s f13,f12' seguinte (y = x = 0) herdaria o -128: o mod troca por mov.s f13,f31 (f31 = 0); aqui y = 0.")
    for ov in ("ELF", "BTL", "ADV"):
        sites = [a for a, wo, wm in g.diff_words(ov, lambda a, wo, wm: wo == MOVS_F13_F12 and wm == MOVS_F13_F31)]
        g.text("# %s: %d pontos" % (ov, len(sites)))
        for a in sites:
            g.emit("replace", ov, a, "ctx->f[13] = un5WideOn() ? 0.0f : ctx->f[12];")
    g.text("# Os mesmos mov.s depois de blocos em funcoes que o mod substituiu por C (seletor de mapa do BTL 0x72a1xx..0x72a6xx):",
           "# no recomp roda a funcao original, entao o y tambem precisa ser 0.")
    for ov in ("ELF", "BTL", "ADV"):
        for x in sorted(blocks[ov]):
            for k in range(3, 40):
                b = x + 4 * k
                w = g.o[ov].w(b)
                if w == MOVS_F13_F12:
                    if (ov, b, "replace") not in g.used:
                        g.emit("replace", ov, b, "ctx->f[13] = un5WideOn() ? 0.0f : ctx->f[12];")
                    break
                if w >> 26 == 3 or (w >> 26 == 0 and (w & 0x3F) in (8, 9)) or writes_f12(w):
                    break

    # --- fades que o mod nao corrigiu: todo bloco de tela cheia cuja proxima chamada e uma funcao de fade
    g.text("", "# Fades que o mod nao corrigiu (ADV e ETC): mesmo bloco, seguido de chamada a uma funcao de fade",
           "# (0x184e60/0x184d20/0x184dc0/0x314620/0x35f410); os blocos que vao para 0x10e670 sao viewports e ficam.")
    for ov in ("ELF", "BTL", "ADV", "ETC"):
        im = g.o[ov]
        n = 0
        for x in range(im.lo + 0x40, im.hi - 12, 4):
            if x in blocks.get(ov, ()):
                continue
            w1 = im.w(x + 4)
            if not (im.w(x) == MTC1_ZERO_F12 and is_lui(w1) and (w1 & 0xFFFF) == 0x4400):
                continue
            g.scren_block(ov, x)
            call, movs = None, None
            for k in range(3, 40):
                b = x + 4 * k
                w = im.w(b)
                if w == MOVS_F13_F12 and movs is None:
                    movs = b
                if w >> 26 == 3 or (w >> 26 == 0 and (w & 0x3F) == 9):
                    call = ((w & 0x3FFFFFF) << 2) if w >> 26 == 3 else None
                    break
                if movs is None and writes_f12(w):
                    break
            if call not in FADE_FUNCS:
                continue
            g.emit("after", ov, x + 8, "if (un5WideOn()) { ctx->f[12] = -128.0f; ctx->f[14] = 768.0f; }")
            if movs is not None:
                g.emit("replace", ov, movs, "ctx->f[13] = un5WideOn() ? 0.0f : ctx->f[12];")
            n += 1
        g.text("# %s: %d fades" % (ov, n))
    g.text("# Fades de tela cheia com o x vindo de antes (largura 512 no f14): troca no mov.s f13,f12 antes da chamada.")
    for ov, a in (("ADV", 0x772C08), ("ADV", 0x78F078), ("ETC", 0x6D41BC)):
        g.check(ov, a, orig=MOVS_F13_F12)
        g.emit("replace", ov, a, "if (un5WideOn() && ctx->f[12] == 0.0f && ctx->f[14] == 512.0f) { ctx->f[13] = 0.0f; ctx->f[12] = -128.0f; ctx->f[14] = 768.0f; } else ctx->f[13] = ctx->f[12];")

    # --- ELF: outros retangulos
    # ELF 0x37acf0 (cortina do strfilter dos UJ): a correcao do mod (cantos x < 512 -> x - 128, senao x + 768) nao entra;
    # as formas do strfilter (0x37acf0 e 0x37ae00) sao alargadas por vertice em src/runner/un5_fps.cpp (ujShapeVertexHook).
    g.text("", "# ELF 0x3cf3f0: retangulo escuro de tela cheia (x 0 -> -256, largura 512 -> 1024).")
    for a in (0x3CF41C, 0x3CF5A4):
        g.check("ELF", a, orig=0x0000202D, mod=0x2404FF00)
        g.emit("replace", "ELF", a, "SET_GPR_S32(ctx, 4, un5WideOn() ? -256 : 0);")
        g.check("ELF", a + 8, orig=0x24060200, mod=0x24060400)
        g.emit("replace", "ELF", a + 8, "SET_GPR_S32(ctx, 6, un5WideOn() ? 0x400 : 0x200);")

    # --- BTL
    g.text("", "# BTL: posicoes X da HUD de luta (lui de float).")
    for a, c in BTL_HUD:
        g.lui("BTL", a, None if c is None else c)
    g.text("# BTL 0x6ca7f0: x inteiro do contador de hits (lado 0: float de 0x8d8920 -1 -> -96; lado 1: 0x201 -> 0x266).")
    g.check("BTL", 0x6CA808, orig=0xC4608920)  # lwc1 f0,-0x76e0(v1)
    if u2f(m["BTL"].w(0x8D8920)) != -96.0 or u2f(o["BTL"].w(0x8D8920)) != -1.0:
        sys.exit("BTL 0x8d8920: valor inesperado")
    g.emit("after", "BTL", 0x6CA808, "if (un5WideOn()) ctx->f[0] = -96.0f;")
    g.check("BTL", 0x6CA824, orig=0x24030201, mod=0x24030266)
    g.emit("replace", "BTL", 0x6CA824, "SET_GPR_S32(ctx, 3, un5WideOn() ? 0x266 : 0x201);")
    g.text("# BTL 0x899d24: lq do retangulo de 0x8d7c80 (cor, x, y, largura) para a pilha; o mod troca x 0 -> -128 e largura 512 -> 768.")
    g.check("BTL", 0x899D30, orig=0x7FA30060)
    if (m["BTL"].w(0x8D7C84), m["BTL"].w(0x8D7C8C)) != (WIDE_X, WIDE_W) or (o["BTL"].w(0x8D7C84), o["BTL"].w(0x8D7C8C)) != (0, 0x44000000):
        sys.exit("BTL 0x8d7c84: valores inesperados")
    g.emit("after", "BTL", 0x899D30, "if (un5WideOn()) { WRITE32(ADD32(GPR_U32(ctx, 29), 0x64), 0xC3000000u); WRITE32(ADD32(GPR_U32(ctx, 29), 0x6C), 0x44400000u); }")

    # --- ADV
    g.text("", "# ADV: constantes (lui de float) do mod; fora as de velocidade PAL e de distancia de desenho.")
    skipped = []
    for a, wo, wm in g.diff_words("ADV", lambda a, wo, wm: is_lui(wo) and is_lui(wm) and (wo >> 16) == (wm >> 16)):
        if ((wo >> 16) & 31) == 0:
            continue
        if (wo & 0xFFFF) in ADV_LUI_SKIP_IMM or a in ADV_LUI_SKIP_ADDR:
            skipped.append(a)
            continue
        g.lui("ADV", a)
    g.text("# (fora: %s)" % " ".join("0x%x" % a for a in skipped))

    g.text("# ADV 0x7b9af0: x = -100 + f24 (lui/ori 0.01 -> -100); o mod devolve f1 = 0.01 antes da soma do y (j 0x949ac0).")
    g.check("ADV", 0x7B9BAC, orig=0x3442D70A, mod=0x34420000)
    g.emit("replace", "ADV", 0x7B9BAC, "SET_GPR_U64(ctx, 2, GPR_U64(ctx, 2) | (un5WideOn() ? 0x0u : 0xD70Au));")
    g.check("ADV", 0x7B9BC0, orig=0x46170800)
    if not j_to(m["ADV"].w(0x7B9BC0), 0x949AC0):
        sys.exit("ADV 0x7b9bc0: hook inesperado")
    g.emit("before", "ADV", 0x7B9BC0, "if (un5WideOn()) { uint32_t bits = 0x3C23D70Au; std::memcpy(&ctx->f[1], &bits, sizeof(bits)); }")
    g.text("# ADV 0x7b9d20: x = -80 (lui acima); o y continua 20 (j 0x949aa0).")
    g.check("ADV", 0x7B9E18, orig=0xAE220054)
    if not j_to(m["ADV"].w(0x7B9E18), 0x949AA0):
        sys.exit("ADV 0x7b9e18: hook inesperado")
    g.emit("replace", "ADV", 0x7B9E18, "if (un5WideOn()) SET_GPR_S32(ctx, 2, (int32_t)0x41A00000u); WRITE32(ADD32(GPR_U32(ctx, 17), 0x54), GPR_U32(ctx, 2));")
    g.text("# ADV 0x7ba270: f1 = 0 -> -100 (j 0x949af0).")
    g.check("ADV", 0x7BA344, orig=0x44800800)
    if not j_to(m["ADV"].w(0x7BA344), 0x949AF0):
        sys.exit("ADV 0x7ba344: hook inesperado")
    g.emit("replace", "ADV", 0x7BA344, "ctx->f[1] = un5WideOn() ? -100.0f : 0.0f;")
    g.text("# ADV 0x721770: x inteiro + 0x110 -> + 0x90.")
    g.check("ADV", 0x721A7C, orig=0x24420110, mod=0x24420090)
    g.emit("replace", "ADV", 0x721A7C, "SET_GPR_S32(ctx, 2, (int32_t)(GPR_U32(ctx, 2) + (un5WideOn() ? 0x90u : 0x110u)));")
    g.text("# ADV 0x80b8c0: o valor gravado em 0x50(sp) vira 1.3359 (0x3fab0000) com o widescreen.")
    g.check("ADV", 0x80B90C, orig=0xE7A00050, mod=0x3C193FAB)
    g.check("ADV", 0x80B918, orig=0, mod=0xAFB90050)
    g.emit("replace", "ADV", 0x80B90C, "{ uint32_t bits; std::memcpy(&bits, &ctx->f[0], sizeof(bits)); WRITE32(ADD32(GPR_U32(ctx, 29), 0x50), un5WideOn() ? 0x3FAB0000u : bits); }")
    g.text("# ADV 0x817bc0: cantos da cortina, como o ELF 0x37acf0 (o mod troca a ordem dos dois cantos aqui; mantida a original).")
    for a, ld, ld0 in ((0x817C30, 0xC4410004, 0xC4400000), (0x817C68, 0xC441000C, 0xC4400008)):
        g.check("ADV", a, orig=ld)
        g.check("ADV", a + 4, orig=ld0, mod=0)
        g.emit("after", "ADV", a + 4, "if (un5WideOn()) ctx->f[0] += (ctx->f[0] < 512.0f) ? -128.0f : 768.0f;")

    g.text("# ADV: dados trocados na tabela do overlay, lidos por lwc1.")
    for d in sorted(ADV_DATA):
        vo, vm = o["ADV"].w(d), m["ADV"].w(d)
        if vo == vm:
            sys.exit("ADV 0x%x: dado igual no mod" % d)
        hits = find_lwc1(o["ADV"], d)
        if len(hits) != 1:
            sys.exit("ADV 0x%x: %d leituras" % (d, len(hits)))
        a, ft = hits[0]
        g.emit("after", "ADV", a, "if (un5WideOn()) ctx->f[%d] = %s;" % (ft, flit(u2f(vm))), "0x%x: %g -> %g" % (d, u2f(vo), u2f(vm)))

    g.text("# ADV: faixas das janelas (largura 512 -> 2048 nos lui acima); x = g_un5AdvBandX (o f28 do mod).")
    for a, (tgt, base, expr) in sorted(ADV_BAND_HOOKS.items()):
        wo, wm = o["ADV"].w(a), m["ADV"].w(a)
        if wo != ((0x2B << 26) | (base << 21) | 0x50) or not j_to(wm, tgt):
            sys.exit("ADV 0x%x: faixa inesperada %08x -> %08x" % (a, wo, wm))
        g.emit("replace", "ADV", a, "{ float x = un5WideOn() ? (%s) : 0.0f; g_un5AdvBandX = x; uint32_t bits; std::memcpy(&bits, &x, sizeof(bits)); WRITE32(ADD32(GPR_U32(ctx, %d), 0x50), bits); }" % (expr, base),
               "j 0x%x" % tgt)
    g.check("ADV", 0x7CE598, orig=0x3C05008B)
    if not j_to(m["ADV"].w(0x7CE598), 0x949A70):
        sys.exit("ADV 0x7ce598: hook inesperado")
    g.emit("before", "ADV", 0x7CE598, "g_un5AdvBandX = -2048.0f;", "j 0x949a70: f28 = -2048")
    for a, wo, wm in g.diff_words("ADV", lambda a, wo, wm: (wm >> 16) in (0xE69C, 0xE6BC, 0xE45C) and (wo >> 16) in (0xAE80, 0xAEA0, 0xAC40)):
        base, off = (wo >> 21) & 31, wo & 0xFFFF
        if wm != (0x39 << 26 | base << 21 | 28 << 16 | off) or wo != (0x2B << 26 | base << 21 | off):
            sys.exit("ADV 0x%x: swc1 f28 inesperado %08x -> %08x" % (a, wo, wm))
        g.emit("replace", "ADV", a, "{ float x = un5WideOn() ? g_un5AdvBandX : 0.0f; uint32_t bits; std::memcpy(&bits, &x, sizeof(bits)); WRITE32(ADD32(GPR_U32(ctx, %d), 0x%X), bits); }" % (base, off))
    for a, tgt in sorted(ADV_E0_HOOKS.items()):
        g.check("ADV", a, orig=0xAC4000E0)
        if not j_to(m["ADV"].w(a), tgt):
            sys.exit("ADV 0x%x: hook inesperado" % a)
        g.emit("replace", "ADV", a, "WRITE32(ADD32(GPR_U32(ctx, 2), 0xE0), un5WideOn() ? 0xC5000000u : 0u);", "j 0x%x: -2048" % tgt)
    g.text("",
           "# Itens da luta (icones de drop etc.): 0x3837b0 projeta na tela 4:3 e o objeto so e desenhado com x em -40..552;",
           "# no widescreen a tela vai de -85.33 a 597.33 nesse espaco, entao o limite X cresce 85.33 de cada lado (o Y,",
           "# que divide o mesmo f1 = -40, fica igual). Nao e do mod: la o item sumia na borda tambem.")
    for lo, hi, ylo in ((0x71FF0C, 0x71FF18, 0x71FF30), (0x721D4C, 0x721D58, 0x721D70),
                        (0x721F20, 0x721F2C, 0x721F44), (0x722148, 0x722154, 0x72216C)):
        g.check("BTL", lo, orig=0x46011834)      # c.olt.s f3, f1  (x < -40)
        g.check("BTL", hi, orig=0x3C03440A)      # lui v1, 552
        g.check("BTL", ylo, orig=0x46011034)     # c.olt.s f2, f1  (y < -40)
        g.emit("before", "BTL", lo, "if (un5WideOn()) ctx->f[1] = -40.0f - 256.0f / 3.0f;", "x min -40 -> -125.33")
        g.emit("replace", "BTL", hi, "{ float v = un5WideOn() ? 552.0f + 256.0f / 3.0f : 552.0f; uint32_t bits; std::memcpy(&bits, &v, sizeof(bits)); SET_GPR_S32(ctx, 3, (int32_t)bits); }",
               "x max 552 -> 637.33")
        g.emit("before", "BTL", ylo, "ctx->f[1] = -40.0f;", "y min continua -40")
    g.text(END)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mod", default="C:/Users/zMath3usMSF/UN6 Source Code")
    ap.add_argument("--game", default=os.path.join(REPO, "out", "build", "x64-Release", "ps2xRuntime", "game"))
    ap.add_argument("--patch", default=os.path.join(REPO, "tools", "overlays", "un5_fps.cpppatch"))
    a = ap.parse_args()

    orig = {"ELF": Img(os.path.join(a.game, "SLES_556.05"), "ELF"),
            "BTL": Img(os.path.join(a.game, "PRG", "BTL.BIN"), "BTL"),
            "ADV": Img(os.path.join(a.game, "PRG", "ADV.BIN"), "ADV"),
            "ETC": Img(os.path.join(a.game, "PRG", "ETC.BIN"), "ETC")}
    mod = {"ETC": orig["ETC"],   # o mod nao mexe no ETC
           "ELF": Img(os.path.join(a.mod, "data", "SLUS_556.06.ELF"), "ELF"),
           "BTL": Img(os.path.join(a.mod, "data", "PRG", "BTL.bin"), "BTL"),
           "ADV": Img(os.path.join(a.mod, "data", "PRG", "ADV.bin"), "ADV")}
    g = Gen(orig, mod)
    build(g, parse_linker(os.path.join(a.mod, "linker.asm")))

    text = open(a.patch, encoding="utf-8", newline="").read()
    nl = "\r\n" if "\r\n" in text else "\n"
    text = text.replace("\r\n", "\n")
    if BEGIN in text:   # o bloco vai ate o fim do arquivo
        text = text[:text.index(BEGIN)]
    text = text.rstrip("\n") + "\n"
    decl = ("int un5WideOn();                                                                // src/runner/un5_overrides.cpp: widescreen ligado (F1 > Video)\n"
            "extern float g_un5AdvBandX;                                                     // src/runner/un5_overrides.cpp: x das faixas do ADV (o f28 do mod)\n"
            "void un5WideScreenSetupBegin(R5900Context *ctx);                                // src/runner/un5_overrides.cpp: guarda as chamadas de Cam_ScreenSetup\n"
            "void un5WideScreenSetupEnd(const uint8_t *rdram);\n"
            "void un5WideIconScaleY(uint8_t *rdram, R5900Context *ctx);                       // src/runner/un5_overrides.cpp: matriz de tela dos icones\n"
            "void un5WideIconCenterY(uint8_t *rdram, R5900Context *ctx);\n"
            "void un5WideIconDiag(const uint8_t *rdram, R5900Context *ctx);\n"
            "extern int g_un5CamWideScale;                                                   // src/runner/un5_overrides.cpp: cameras com a escala 0.75\n"
            "void un5WideCamScaleSet(uint32_t obj);\n"
            "void un5WideDiag(uint32_t func, const uint8_t *rdram, R5900Context *ctx);       // [diag] PS2_WIDE_LOG: un5_wide_rects.txt\n"
            "void un5WideSpriteFull(uint8_t *rdram, uint32_t obj);                          // src/runner/un5_overrides.cpp: sprites de tela cheia\n"
            "void un5WideSpriteRestore(uint8_t *rdram);\n"
            "extern unsigned g_un5WideHits[];                                                // [diag] PS2_WIDE_LOG: execucoes por ponto\n"
            "extern uint32_t g_un5WideHitAddr[];\n"
            "#define un5WideHit(n, a) (++g_un5WideHits[n], g_un5WideHitAddr[n] = (a))\n")
    pre = text.index("%prelude\n") + len("%prelude\n")
    body = text[pre:]
    body = re.sub(r"^(int un5WideOn\(\);|extern int g_un5BloomFix;|extern float g_un5AdvBandX;|void un5WideScreenSetup(?:Begin|End)\(|extern int g_un5CamWideScale;|void un5WideCamScaleSet\(|void un5WideDiag\(|void un5WideSprite(?:Full|Restore)\(|extern unsigned g_un5WideHits|extern uint32_t g_un5WideHitAddr|static inline void un5WideHit\(|#define un5WideHit\().*\n", "", body, flags=re.M)
    text = text[:pre] + decl + body
    text += "\n" + "\n".join(g.out) + "\n"
    open(a.patch, "w", encoding="utf-8", newline="").write(text.replace("\n", nl))
    n = sum(1 for l in g.out if l.startswith("@"))
    print("widescreen: %d patches em %s" % (n, a.patch))


if __name__ == "__main__":
    main()
