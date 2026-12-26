#!/usr/bin/env python3
"""gen_vu1.py -- recompilador estatico da VU1 (estilo do gen_vu1.py do BT3-Recomp).

Entrada: diretorio com os dumps do runtime (PS2X_VUMICRO=1):
    vumicro_<hash>.bin   imagem de 16 KB da memoria de microcodigo
    vumicro_<hash>.txt   PCs de entrada vistos (um hex por linha)
Saida:  src/lib/vu/vu1_jit_gen.inc -- uma funcao C++ por imagem, um label por par de instrucoes,
        branches como goto (delay slot inline), JR/JALR por switch, E-bit = delay slot e retorno.
        Instrucoes sem helper rodam pelo interpretador (vu.jitSlowPair). Ver vu1_jit_ops.h.

Uso: python gen_vu1.py <dir_dumps> <saida.inc> [--parts N]
  --parts N: as funcoes vao para N arquivos vu1_jit_gen_<k>.cpp ao lado do .inc (compilam em paralelo; o
             .inc fica so com as declaracoes e as tabelas). Sem --parts, apaga os vu1_jit_gen_*.cpp velhos.
"""
import hashlib
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu1_blocks

MASK64 = (1 << 64) - 1
PC_MASK = 0x3FFF  # VU1: 16 KB de microcodigo; VU0 (vu0micro_*): 4 KB, 0xFFF
UNIT = 'vu1'


def image_hash(img):
    # mesmo hash do runtime (vu1JitHash em ps2_vu1_jit.cpp)
    h = 0xCBF29CE484222325
    for (w,) in struct.iter_unpack('<Q', img):
        h ^= w
        h = (h * 0x100000001B3) & MASK64
    h ^= h >> 32
    return h


def sext(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def imm11(i): return sext(i & 0x7FF, 11)


def DEST(i): return (i >> 21) & 0xF
def FT(i): return (i >> 16) & 0x1F
def FS(i): return (i >> 11) & 0x1F
def FD(i): return (i >> 6) & 0x1F
def VIT(i): return (i >> 16) & 0xF
def VIS(i): return (i >> 11) & 0xF
def VID(i): return (i >> 6) & 0xF


def jsop(i): return (i & 3) | ((i >> 4) & 0x7C)


BRANCHES = {0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F}
FLAG_READERS = {0x14, 0x16, 0x17}  # FSEQ FSAND FSOR: o programa passa a calcular as flags de todas as FMAC
STATUS_MODE = False  # ligado por gen_program para o programa que le o status
MAC_READERS = {0x18, 0x1A, 0x1B}  # FMEQ FMAND FMOR
LANE = 'xyzw'


def is_branch(lower, ibit):
    return (not ibit) and ((lower >> 25) & 0x7F) in BRANCHES


def float_lit(bits):
    # I-bit: o lower e o valor do registrador I (normalizeOperand: denormal -> 0, inf/nan -> max)
    exp = (bits >> 23) & 0xFF
    if exp == 0:
        bits &= 0x80000000
    elif exp == 0xFF:
        bits = (bits & 0x80000000) | 0x7F7FFFFF
    return 'f32bits(0x%08Xu)' % bits


# ---------------------------------------------------------------------------- upper
FMAC = 1   # escreve flags MAC (applyFmacDest no interpretador)
PLAIN = 0  # MAX/MINI/ITOF/FTOI/ABS: sem flags


PRODUCT_SUM_OPS = set(range(0x08, 0x10)) | {0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E}
PRODUCT_SUM_SPECIAL = set(range(0x08, 0x10)) | {0x21, 0x23, 0x25, 0x27, 0x29, 0x2D}


def split_call(e):
    """'f(a, g(b, c))' -> ('f', ['a', 'g(b, c)'])"""
    i = e.find('(')
    if i < 0 or not e.endswith(')'):
        return None, []
    name, body = e[:i], e[i + 1:-1]
    args, depth, cur = [], 0, ''
    for ch in body:
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        if ch == ',' and depth == 0:
            args.append(cur.strip())
            cur = ''
        else:
            cur += ch
    if cur.strip():
        args.append(cur.strip())
    return name, args


def exact_flags_expr(ucode, d):
    """Flags MAC do resultado exato (exactMac/exactOpMsub) a partir da expressao da FMAC, ou None."""
    m = re.search(r'const __m128 [ua]_ = (.*);\s*$', ucode)
    if not m:
        return None
    name, args = split_call(m.group(1))
    if name == 'zeroW' and len(args) == 1:
        n2, a2 = split_call(args[0])
        if n2 == 'opProduct' and len(a2) == 2:
            return 'exactOpMul<%d>(%s, %s)' % (d, a2[0], a2[1])
        if n2 == '_mm_sub_ps' and len(a2) == 2 and a2[0] == 'ACC(J)':
            n3, a3 = split_call(a2[1])
            if n3 == 'opProduct' and len(a3) == 2:
                return 'exactOpMsub<%d>(%s, %s, ACC(J))' % (d, a3[0], a3[1])
        return None
    if name in ('_mm_add_ps', '_mm_sub_ps') and len(args) == 2 and args[0] == 'ACC(J)':
        n2, a2 = split_call(args[1])
        if n2 != '_mm_mul_ps' or len(a2) != 2:
            return None
        return 'exactMac<%d, %s>(%s, %s, ACC(J))' % (d, 'EX_MADD' if name == '_mm_add_ps' else 'EX_MSUB', a2[0], a2[1])
    kind = {'_mm_add_ps': 'EX_ADD', '_mm_sub_ps': 'EX_SUB', '_mm_mul_ps': 'EX_MUL'}.get(name)
    if kind and len(args) == 2:
        return 'exactMac<%d, %s>(%s, %s, ACC(J))' % (d, kind, args[0], args[1])
    return None


def fix_exact(out, ind, ucode, ucommit, d):
    """Com as flags exatas (xm_): o valor gravado passa por fixExact (estouro -> +-MAX, zero -> +-0, sinal exato)."""
    m = re.search(r'const __m128 ([ua])_ =', ucode)
    if not m or not ucommit:
        return ucommit
    v = m.group(1)
    out.append(ind + 'const __m128 %sx_ = fixExact<%d>(%s_, xm_);' % (v, d, v))
    return re.sub(r'\b%s_\b' % v, '%sx_' % v, ucommit)


def clamp_ucode(ucode, uflag):
    """FMAC aritmetica (escreve MAC): resultado saturado em +-MAX (clampF), como na VU."""
    if not uflag or not ucode:
        return ucode
    if UNIT == 'vu0':
        # VU0: operandos normalizados (Inf/NaN do modo macro do EE viram +-MAX), como o interpretador
        ucode = ucode.replace('V(J,', 'NV(J,').replace('ACC(J)', 'NACC(J)')
    return re.sub(r'const __m128 ([ua])_ = (.*);(\s*)$', lambda m: 'const __m128 %s_ = clampF(%s);%s' % (m.group(1), m.group(2), m.group(3)), ucode)


def product_expr(up, ucode):
    """Produto de uma instrucao produto-soma (para as flags acumuladas do status), ou None."""
    op = up & 0x3F
    if op < 0x3C:
        if op not in PRODUCT_SUM_OPS:
            return None
    elif jsop(up) not in PRODUCT_SUM_SPECIAL:
        return None
    for name in ('_mm_mul_ps(', 'opProduct('):
        i = ucode.find(name)
        if i < 0:
            continue
        depth = 0
        for j in range(i + len(name) - 1, len(ucode)):
            if ucode[j] == '(':
                depth += 1
            elif ucode[j] == ')':
                depth -= 1
                if depth == 0:
                    return ucode[i:j + 1]
    return None


def emit_upper(up):
    """Retorna (codigo, commit, varFlags) ou None (sem helper).
    codigo calcula o resultado (u_/a_), commit grava, varFlags = variavel das flags MAC (FMAC) ou None."""
    op = up & 0x3F
    d, fs, ft, fd = DEST(up), FS(up), FT(up), FD(up)
    vs = 'V(J,%d)' % fs
    vt = 'V(J,%d)' % ft

    def bcast(l): return 'bc<%d>(V(J,%d))' % (l, ft)
    Q = '_mm_set1_ps(J.st.q)'
    I = '_mm_set1_ps(J.st.i)'

    def fm(expr, toacc=False, reg=fd, kind=FMAC, pre=''):
        if d == 0:
            return ('', '', None)  # dest 0: sem resultado e sem flags
        var = 'a_' if toacc else 'u_'
        code = (pre + ' ' if pre else '') + 'const __m128 %s = %s;' % (var, expr)
        if toacc:
            commit = 'storeACC<%d>(J, a_);' % d
        elif reg == 0:
            if kind == PLAIN:
                return ('', '', None)
            commit = ''  # vf0 nao muda, mas as flags sim (SUB vf0, a, b como comparacao)
        else:
            commit = 'storeVF<%d>(J, %d, u_);' % (d, reg)
        return (code, commit, var if kind == FMAC else None)

    if op < 0x3C:
        if op <= 0x1B and (op >> 2) in (0, 1, 2, 3, 6):
            t = bcast(op & 3)
            e = {0: '_mm_add_ps(%s, %s)', 1: '_mm_sub_ps(%s, %s)', 2: '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))',
                 3: '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))', 6: '_mm_mul_ps(%s, %s)'}[op >> 2] % (vs, t)
            return fm(e)
        if 0x10 <= op <= 0x13:
            return fm('vmax(%s, _mm_set1_ps(vfLane(J,%d,%d)))' % (vs, ft, op & 3), kind=PLAIN)
        if 0x14 <= op <= 0x17:
            return fm('vmin(%s, _mm_set1_ps(vfLane(J,%d,%d)))' % (vs, ft, op & 3), kind=PLAIN)
        table = {
            0x1C: ('resolveQ(J);', '_mm_mul_ps(%s, %s)' % (vs, Q), FMAC),
            0x1D: ('', 'vmax(%s, %s)' % (vs, I), PLAIN),
            0x1E: ('', '_mm_mul_ps(%s, %s)' % (vs, I), FMAC),
            0x1F: ('', 'vmin(%s, %s)' % (vs, I), PLAIN),
            0x20: ('resolveQ(J);', '_mm_add_ps(%s, %s)' % (vs, Q), FMAC),
            0x21: ('resolveQ(J);', '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, Q), FMAC),
            0x22: ('', '_mm_add_ps(%s, %s)' % (vs, I), FMAC),
            0x23: ('', '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, I), FMAC),
            0x24: ('resolveQ(J);', '_mm_sub_ps(%s, %s)' % (vs, Q), FMAC),
            0x25: ('resolveQ(J);', '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, Q), FMAC),
            0x26: ('', '_mm_sub_ps(%s, %s)' % (vs, I), FMAC),
            0x27: ('', '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, I), FMAC),
            0x28: ('', '_mm_add_ps(%s, %s)' % (vs, vt), FMAC),
            0x29: ('', '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, vt), FMAC),
            0x2A: ('', '_mm_mul_ps(%s, %s)' % (vs, vt), FMAC),
            0x2B: ('', 'vmax(%s, %s)' % (vs, vt), PLAIN),
            0x2C: ('', '_mm_sub_ps(%s, %s)' % (vs, vt), FMAC),
            0x2D: ('', '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, vt), FMAC),
            0x2E: ('', 'zeroW(_mm_sub_ps(ACC(J), opProduct(%s, %s)))' % (vs, vt), FMAC),
            0x2F: ('', 'vmin(%s, %s)' % (vs, vt), PLAIN),
        }
        if op in table:
            p, e, k = table[op]
            return fm(e, kind=k, pre=p)
        return None
    s = jsop(up)
    if s <= 0x0F or 0x18 <= s <= 0x1B:
        t = bcast(s & 3)
        e = {0: '_mm_add_ps(%s, %s)', 1: '_mm_sub_ps(%s, %s)', 2: '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))',
             3: '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))', 6: '_mm_mul_ps(%s, %s)'}[s >> 2] % (vs, t)
        return fm(e, toacc=True)
    if 0x10 <= s <= 0x13:
        sc = {0x10: '1.0f', 0x11: '0.0625f', 0x12: '(1.0f/4096.0f)', 0x13: '(1.0f/32768.0f)'}[s]
        return fm('itof(%s, %s)' % (vs, sc), reg=ft, kind=PLAIN)
    if 0x14 <= s <= 0x17:
        sc = {0x14: '1.0f', 0x15: '16.0f', 0x16: '4096.0f', 0x17: '32768.0f'}[s]
        return fm('ftoi(%s, %s)' % (vs, sc), reg=ft, kind=PLAIN)
    if s == 0x1D:
        return fm('vabs(%s)' % vs, reg=ft, kind=PLAIN)
    if s == 0x1F:  # CLIP
        return ('const uint32_t clip_ = clipFlags(J, %d, %d);' % (fs, ft),
                'issueClip(J, (J.workClip << 6) | clip_);', None)
    tab = {
        0x1C: ('resolveQ(J);', '_mm_mul_ps(%s, %s)' % (vs, Q)),
        0x1E: ('', '_mm_mul_ps(%s, %s)' % (vs, I)),
        0x20: ('resolveQ(J);', '_mm_add_ps(%s, %s)' % (vs, Q)),
        0x21: ('resolveQ(J);', '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, Q)),
        0x22: ('', '_mm_add_ps(%s, %s)' % (vs, I)),
        0x23: ('', '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, I)),
        0x24: ('resolveQ(J);', '_mm_sub_ps(%s, %s)' % (vs, Q)),
        0x25: ('resolveQ(J);', '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, Q)),
        0x26: ('', '_mm_sub_ps(%s, %s)' % (vs, I)),
        0x27: ('', '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, I)),
        0x28: ('', '_mm_add_ps(%s, %s)' % (vs, vt)),
        0x29: ('', '_mm_add_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, vt)),
        0x2A: ('', '_mm_mul_ps(%s, %s)' % (vs, vt)),
        0x2C: ('', '_mm_sub_ps(%s, %s)' % (vs, vt)),
        0x2D: ('', '_mm_sub_ps(ACC(J), _mm_mul_ps(%s, %s))' % (vs, vt)),
        0x2E: ('', 'zeroW(opProduct(%s, %s))' % (vs, vt)),
    }
    if s in tab:
        p, e = tab[s]
        return fm(e, toacc=True, pre=p)
    if s in (0x2F, 0x30):
        return ('', '', None)
    return None


# ---------------------------------------------------------------------------- lower
def vi_set(r, expr):
    if r == 0:
        return '(void)(%s);' % expr
    return 'J.st.vi[%d] = (int16_t)(%s);' % (r, expr)


def first_lane(d):
    for c, bit in enumerate((8, 4, 2, 1)):
        if d & bit:
            return c
    return 3


def emit_lower(lo):
    """Retorna (codigo, viEscrito, atrasaBranch) ou None (sem helper). Sem branches aqui."""
    if lo == 0 or lo == 0x8000033C:
        return ('', None, False)
    opHi = (lo >> 25) & 0x7F
    d = DEST(lo)
    if opHi == 0x00:  # LQ
        t, s = FT(lo), VIS(lo)
        if t == 0 or d == 0:
            return ('', None, False)
        return ('storeVF<%d>(J, %d, _mm_loadu_ps((const float*)qw(J, J.st.vi[%d] + (%d))));' % (d, t, s, imm11(lo)), None, False)
    if opHi == 0x01:  # SQ
        s, t = FS(lo), VIT(lo)
        return ('storeMem<%d>(J, J.cyc, qw(J, J.st.vi[%d] + (%d)), V(J,%d));' % (d, t, imm11(lo), s), None, False)
    if opHi == 0x04:  # ILW
        t, s = VIT(lo), VIS(lo)
        c = first_lane(d)
        return ('{ uint32_t w_; std::memcpy(&w_, qw(J, J.st.vi[%d] + (%d)) + %d, 4); %s }' % (s, imm11(lo), c * 4, vi_set(t, '(int16_t)(w_ & 0xFFFF)')), t or None, False)
    if opHi == 0x05:  # ISW
        t, s = VIT(lo), VIS(lo)
        return ('storeMem<%d>(J, J.cyc, qw(J, J.st.vi[%d] + (%d)), _mm_castsi128_ps(_mm_set1_epi32((int)(uint16_t)J.st.vi[%d])));' % (d, s, imm11(lo), t), None, False)
    if opHi in (0x08, 0x09):  # IADDIU / ISUBIU
        t, s = VIT(lo), VIS(lo)
        imm = sext((lo & 0x7FF) | ((lo >> 10) & 0x7800), 16)
        sign = '+' if opHi == 0x08 else '-'
        return (vi_set(t, 'J.st.vi[%d] %s (%d)' % (s, sign, imm)), t or None, True)
    if opHi == 0x10:  # FCEQ
        return ('resolveClip(J); J.st.vi[1] = ((J.st.clip & 0xFFFFFF) == 0x%Xu) ? 1 : 0;' % (lo & 0xFFFFFF), 1, False)
    if opHi == 0x11:  # FCSET
        return ('issueClip(J, 0x%Xu);' % (lo & 0xFFFFFF), None, False)
    if opHi == 0x12:  # FCAND
        return ('resolveClip(J); J.st.vi[1] = ((J.st.clip & 0x%Xu) != 0) ? 1 : 0;' % (lo & 0xFFFFFF), 1, False)
    if opHi == 0x13:  # FCOR
        return ('resolveClip(J); J.st.vi[1] = ((J.st.clip | 0x%Xu) == 0xFFFFFF) ? 1 : 0;' % (lo & 0xFFFFFF), 1, False)
    if opHi == 0x15:  # FSSET: so importa em programas que leem o status
        if not STATUS_MODE:
            return ('', None, False)
        return ('pushFsset(J, 0x%Xu);' % (((((lo >> 21) & 1) << 11) | (lo & 0x7FF)) & 0xFC0), None, False)
    if opHi in FLAG_READERS:  # FSEQ / FSAND / FSOR
        t = VIT(lo)
        imm = (((lo >> 21) & 1) << 11) | (lo & 0x7FF)
        if t == 0:
            return ('', None, False)
        e = {0x14: '((J.st.status & 0xFFFu) == 0x%Xu) ? 1 : 0',
             0x16: '(int32_t)((J.st.status & 0xFFFu) & 0x%Xu)',
             0x17: '(int32_t)((J.st.status & 0xFFFu) | 0x%Xu)'}[opHi] % imm
        return ('resolveMac(J); J.st.vi[%d] = %s;' % (t, e), t, False)
    if opHi in MAC_READERS:  # FMEQ / FMAND / FMOR
        t, s = VIT(lo), VIS(lo)
        e = {0x18: '((J.st.mac & 0xFFFF) == (uint32_t)(uint16_t)J.st.vi[%d]) ? 1 : 0',
             0x1A: '(int32_t)(J.st.mac & (uint32_t)(uint16_t)J.st.vi[%d])',
             0x1B: '(int32_t)(J.st.mac | (uint32_t)(uint16_t)J.st.vi[%d])'}[opHi] % s
        if t == 0:
            return ('', None, False)
        return ('resolveMac(J); J.st.vi[%d] = %s;' % (t, e), t, False)
    if opHi == 0x1C:  # FCGET
        t = VIT(lo)
        return ('resolveClip(J); ' + vi_set(t, 'J.st.clip & 0x0FFF'), t or None, False)
    if opHi != 0x40:
        return None
    funct = lo & 0x3F
    vt, vs = VIT(lo), VIS(lo)
    vd = VID(lo)
    if funct == 0x30: return (vi_set(vd, 'J.st.vi[%d] + J.st.vi[%d]' % (vs, vt)), vd or None, True)
    if funct == 0x31: return (vi_set(vd, 'J.st.vi[%d] - J.st.vi[%d]' % (vs, vt)), vd or None, True)
    if funct == 0x32: return (vi_set(vt, 'J.st.vi[%d] + (%d)' % (vs, sext((lo >> 6) & 0x1F, 5))), vt or None, True)
    if funct == 0x34: return (vi_set(vd, 'J.st.vi[%d] & J.st.vi[%d]' % (vs, vt)), vd or None, True)
    if funct == 0x35: return (vi_set(vd, 'J.st.vi[%d] | J.st.vi[%d]' % (vs, vt)), vd or None, True)
    if funct < 0x3C:
        return None
    f2 = jsop(lo)
    fT, fS = FT(lo), FS(lo)
    fsf = (lo >> 21) & 3
    ftf = (lo >> 23) & 3
    if f2 == 0x30:  # MOVE
        return ('storeVF<%d>(J, %d, V(J,%d));' % (d, fT, fS), None, False)
    if f2 == 0x31:  # MR32
        return ('{ const __m128 m_ = V(J,%d); storeVF<%d>(J, %d, _mm_shuffle_ps(m_, m_, _MM_SHUFFLE(0,3,2,1))); }' % (fS, d, fT), None, False)
    if f2 in (0x34, 0x36):  # LQI / LQD
        inc = f2 == 0x34
        code = ''
        if not inc and vs != 0:
            code += 'J.st.vi[%d] = (int16_t)(J.st.vi[%d] - 1); ' % (vs, vs)
        code += 'storeVF<%d>(J, %d, _mm_loadu_ps((const float*)qw(J, (uint16_t)J.st.vi[%d])));' % (d, fT, vs)
        if inc and vs != 0:
            code += ' J.st.vi[%d] = (int16_t)(J.st.vi[%d] + 1);' % (vs, vs)
        return (code, vs or None, True)
    if f2 in (0x35, 0x37):  # SQI / SQD
        inc = f2 == 0x35
        code = ''
        if not inc and vt != 0:
            code += 'J.st.vi[%d] = (int16_t)(J.st.vi[%d] - 1); ' % (vt, vt)
        code += 'storeMem<%d>(J, J.cyc, qw(J, (uint16_t)J.st.vi[%d]), V(J,%d));' % (d, vt, fS)
        if inc and vt != 0:
            code += ' J.st.vi[%d] = (int16_t)(J.st.vi[%d] + 1);' % (vt, vt)
        return (code, vt or None, True)
    if f2 == 0x38: return ('opDIV(J, vfLane(J,%d,%d), vfLane(J,%d,%d));' % (fS, fsf, fT, ftf), None, False)
    if f2 == 0x39: return ('opSQRT(J, vfLane(J,%d,%d));' % (fT, ftf), None, False)
    if f2 == 0x3A: return ('opRSQRT(J, vfLane(J,%d,%d), vfLane(J,%d,%d));' % (fS, fsf, fT, ftf), None, False)
    if f2 == 0x3B: return ('waitQ(J);', None, False)
    if f2 == 0x3C:  # MTIR
        return ('{ uint32_t w_; std::memcpy(&w_, &J.st.vf[%d][%d], 4); %s }' % (fS, fsf, vi_set(vt, '(int16_t)(w_ & 0xFFFF)')), vt or None, True)
    if f2 == 0x3D:  # MFIR
        return ('storeVF<%d>(J, %d, _mm_castsi128_ps(_mm_set1_epi32((int32_t)(int16_t)J.st.vi[%d])));' % (d, fT, vs), None, False)
    if f2 == 0x3E:  # ILWR
        c = first_lane(d)
        return ('{ uint32_t w_; std::memcpy(&w_, qw(J, (uint16_t)J.st.vi[%d]) + %d, 4); %s }' % (vs, c * 4, vi_set(vt, '(int16_t)(w_ & 0xFFFF)')), vt or None, False)
    if f2 == 0x3F:  # ISWR
        return ('storeMem<%d>(J, J.cyc, qw(J, (uint16_t)J.st.vi[%d]), _mm_castsi128_ps(_mm_set1_epi32((int)(uint16_t)J.st.vi[%d])));' % (d, vs, vt), None, False)
    if f2 == 0x64: return ('resolveP(J); storeVF<%d>(J, %d, _mm_set1_ps(J.st.p));' % (d, fT), None, False)
    if f2 == 0x68: return (vi_set(vt, 'J.st.top & 0x3FF'), vt or None, False)
    if f2 == 0x69: return (vi_set(vt, 'J.st.itop & 0x3FF'), vt or None, False)
    if f2 == 0x6C: return ('xgkick(J, J.cyc, (uint32_t)(uint16_t)J.st.vi[%d]);' % vs, None, False)
    if f2 == 0x70: return ('opESADD(J, %d);' % fS, None, False)
    if f2 == 0x71: return ('opERSADD(J, %d);' % fS, None, False)
    if f2 == 0x72: return ('opELENG(J, %d);' % fS, None, False)
    if f2 == 0x73: return ('opERLENG(J, %d);' % fS, None, False)
    if f2 == 0x76: return ('opESUM(J, %d);' % fS, None, False)
    if f2 == 0x79: return ('opERSQRT(J, vfLane(J,%d,%d));' % (fS, fsf), None, False)
    if f2 == 0x78: return ('opESQRT(J, vfLane(J,%d,%d));' % (fS, fsf), None, False)
    if f2 == 0x7A: return ('opERCPR(J, vfLane(J,%d,%d));' % (fS, fsf), None, False)
    if f2 == 0x7B: return ('waitP(J);', None, False)
    return None


def branch_reads(lo):
    op = (lo >> 25) & 0x7F
    if op in (0x24, 0x25):
        return {VIS(lo)}
    if op in (0x28, 0x29):
        return {VIS(lo), VIT(lo)}
    if op in (0x2C, 0x2D, 0x2E, 0x2F):
        return {VIS(lo)}
    return set()


class Prog:
    def __init__(self, img, entries):
        self.img = img
        self.entries = sorted(set(e & PC_MASK & ~7 for e in entries))
        self.n = len(img) // 8

    def pair(self, pc):
        lo, up = struct.unpack_from('<II', self.img, pc)
        return lo, up

    def flags(self, up):
        return {'I': bool(up >> 31 & 1), 'E': bool(up >> 30 & 1), 'D': bool(up >> 28 & 1), 'T': bool(up >> 27 & 1)}

    def target(self, pc, lo):
        return (pc + 8 + imm11(lo) * 8) & PC_MASK

    def reach(self):
        seen = set()
        work = list(self.entries)
        while work:
            pc = work.pop()
            if pc in seen or pc + 8 > len(self.img):
                continue
            seen.add(pc)
            lo, up = self.pair(pc)
            f = self.flags(up)
            if f['E']:
                work.append(pc + 8)  # delay slot (fim depois dele)
                continue
            if is_branch(lo, f['I']):
                op = (lo >> 25) & 0x7F
                work.append(pc + 8)
                if op in (0x20, 0x21, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F):
                    work.append(self.target(pc, lo))
                if op != 0x20:  # condicional: segue em pc+16; BAL/JALR: volta em pc+16
                    work.append(pc + 16)
                continue
            work.append(pc + 8)
        return seen

    def succs(self, pc, pcs):
        lo, up = self.pair(pc)
        f = self.flags(up)
        out = []
        if f['E']:
            out = [pc + 8]
        elif is_branch(lo, f['I']):
            out = [pc + 8]  # o delay slot vem antes do destino
        else:
            out = [pc + 8]
        return [x for x in out if x in pcs]

    def branch_after_delay(self, pc, pcs):
        # sucessores do delay slot de um branch em pc
        lo, up = self.pair(pc)
        op = (lo >> 25) & 0x7F
        out = []
        if op in (0x20, 0x21, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F):
            out.append(self.target(pc, lo))
        if op != 0x20:
            out.append(pc + 16)
        return [x for x in out if x in pcs]

    def compute_mac_writers(self, pcs):
        # Para cada leitor de MAC, anda para tras: as FMAC ate a primeira que fica >= 4 pares antes
        # do leitor (essa e a que ele ve; as do meio ainda podem estar na fila) precisam de flags.
        preds = {pc: set() for pc in pcs}
        for pc in pcs:
            lo, up = self.pair(pc)
            f = self.flags(up)
            for n in self.succs(pc, pcs):
                preds[n].add(pc)
            if is_branch(lo, f['I']) and not f['E'] and pc + 8 in pcs:
                for n in self.branch_after_delay(pc, pcs):
                    preds[n].add(pc + 8)
        writers = set()
        for r in pcs:
            lo, up = self.pair(r)
            if self.flags(up)['I'] or ((lo >> 25) & 0x7F) not in MAC_READERS:
                continue
            seen = set()
            stack = [(p, 1) for p in preds[r]]
            while stack:
                p, dist = stack.pop()
                if (p, dist) in seen or dist > 64:
                    continue
                seen.add((p, dist))
                plo, pup = self.pair(p)
                u = emit_upper(pup)
                if u is not None and u[2]:
                    writers.add(p)
                    if dist >= 4:
                        continue
                for q in preds[p]:
                    stack.append((q, dist + 1))
        return writers

    def reads_flags(self, pcs):
        for pc in pcs:
            lo, up = self.pair(pc)
            if not self.flags(up)['I'] and ((lo >> 25) & 0x7F) in FLAG_READERS:
                return True
        return False


# ---------------------------------------------------------------------------- stalls
# Contagem estatica de stalls dentro de um bloco linear, como o calculatePairReadyCycle do
# interpretador: um par espera ate os VF/VI/ACC que le estarem prontos. Entre blocos (destino de
# branch, entrada) o estado zera. Mantem J.cyc perto do interpretador, que e o que decide quando o
# Q de um DIV (e P, clip, MAC) fica visivel.
def lane_bit(c): return 8 >> c


def upper_usage(up):
    """(leVF[(reg,lanes)], escreveVF(reg,lanes), leACC, escreveACC)"""
    op = up & 0x3F
    d, fs, ft, fd = DEST(up), FS(up), FT(up), FD(up)
    reads, write, accr, accw = [], None, 0, 0
    if op <= 0x2F:
        reads.append((fs, d))
        write = (fd, d)
        if op <= 0x1B:
            reads.append((ft, lane_bit(op & 3)))
        elif op >= 0x28:
            reads.append((ft, 0xE if op == 0x2E else d))
        if op in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E):
            accr = d
        return reads, write, accr, accw
    if op >= 0x3C:
        s = jsop(up)
        writes_acc = s <= 0x0F or 0x18 <= s <= 0x1C or s == 0x1E or 0x20 <= s <= 0x2A or 0x2C <= s <= 0x2E
        if writes_acc:
            reads.append((fs, d))
            if s <= 0x1B:
                reads.append((ft, lane_bit(s & 3)))
            elif 0x28 <= s <= 0x2E:
                reads.append((ft, 0xE if s == 0x2E else d))
            accw = d
            if 0x08 <= s <= 0x0F or s in (0x21, 0x23, 0x25, 0x27, 0x29, 0x2D):
                accr = d
        elif 0x10 <= s <= 0x17 or s == 0x1D:
            reads.append((fs, d))
            write = (ft, d)
        elif s == 0x1F:
            reads.append((fs, 0xE))
            reads.append((ft, 0x1))
    return reads, write, accr, accw


def lower_usage(lo):
    """(leVF, escreveVF, leVI, escreveVI, latencia, latenciaVI)"""
    rv, wv, ri, wi, lat, vlat = [], None, set(), set(), 1, 0
    if lo == 0 or lo == 0x8000033C:
        return rv, wv, ri, wi, lat, vlat
    op = (lo >> 25) & 0x7F
    d, vT, vS, iT, iS, iD = DEST(lo), FT(lo), FS(lo), VIT(lo), VIS(lo), VID(lo)
    fsl = lane_bit((lo >> 21) & 3)
    ftl = lane_bit((lo >> 23) & 3)
    if op == 0x00: lat = 4; ri = {iS}; wv = (vT, d)
    elif op == 0x01: ri = {iT}; rv = [(vS, d)]
    elif op == 0x04: lat = 4; ri = {iS}; wi = {iT}
    elif op == 0x05: ri = {iS, iT}
    elif op in (0x08, 0x09): ri = {iS}; wi = {iT}
    elif op in (0x10, 0x12, 0x13): wi = {1}
    elif op in (0x14, 0x16, 0x17, 0x1C): wi = {iT}
    elif op in (0x18, 0x1A, 0x1B): ri = {iS}; wi = {iT}
    elif op == 0x21: wi = {iT}
    elif op == 0x24: ri = {iS}
    elif op == 0x25: ri = {iS}; wi = {iT}
    elif op in (0x28, 0x29): ri = {iS, iT}
    elif op in (0x2C, 0x2D, 0x2E, 0x2F): ri = {iS}
    elif op == 0x40:
        f = lo & 0x3F
        if f in (0x30, 0x31, 0x34, 0x35): ri = {iS, iT}; wi = {iD}
        elif f == 0x32: ri = {iS}; wi = {iT}
        elif f >= 0x3C:
            s = jsop(lo)
            if s in (0x30, 0x31): lat = 4; rv = [(vS, 0xF if s == 0x31 else d)]; wv = (vT, d)
            elif s in (0x34, 0x36): lat = 4; vlat = 1; ri = {iS}; wi = {iS}; wv = (vT, d)
            elif s in (0x35, 0x37): ri = {iT}; wi = {iT}; rv = [(vS, d)]
            elif s in (0x38, 0x3A): rv = [(vS, fsl), (vT, ftl)]
            elif s == 0x39: rv = [(vT, ftl)]
            elif s == 0x3C: rv = [(vS, fsl)]; wi = {iT}
            elif s == 0x3D: lat = 4; ri = {iS}; wv = (vT, d)
            elif s == 0x3E: lat = 4; ri = {iS}; wi = {iT}
            elif s == 0x3F: ri = {iS, iT}
            elif s in (0x40, 0x41, 0x64): lat = 4; wv = (vT, d)
            elif s in (0x42, 0x43): rv = [(vS, fsl)]
            elif s in (0x68, 0x69): wi = {iT}
            elif s == 0x6C: ri = {iS}
            # EFU: so os componentes que a operacao usa (como o decodeLowerUsage do interpretador)
            elif 0x70 <= s <= 0x73: rv = [(vS, 0xE)]
            elif s == 0x74: rv = [(vS, 0xC)]
            elif s == 0x75: rv = [(vS, 0xA)]
            elif s == 0x76: rv = [(vS, 0xF)]
            elif 0x78 <= s <= 0x7E and s != 0x7B: rv = [(vS, fsl)]
    ri.discard(0)
    wi.discard(0)
    return rv, wv, ri, wi, lat, vlat


class StallSim:
    def __init__(self, P):
        self.P = P
        self.reset()

    def reset(self):
        self.t = 0
        self.vf = {}
        self.vi = {}
        self.acc = [0, 0, 0, 0]

    def snapshot(self):
        """Estado relativo: ciclos que ainda faltam para cada registrador ficar pronto."""
        t = self.t
        vf = {k: v - t for k, v in self.vf.items() if v > t}
        vi = {k: v - t for k, v in self.vi.items() if v > t}
        acc = [max(0, a - t) for a in self.acc]
        return (vf, vi, acc)

    def restore_merged(self, states):
        """Junta estados relativos (o pior caso de cada registrador) e recomeca em t = 0."""
        self.t = 0
        self.vf, self.vi, self.acc = {}, {}, [0, 0, 0, 0]
        for vf, vi, acc in states:
            for k, v in vf.items():
                self.vf[k] = max(self.vf.get(k, 0), v)
            for k, v in vi.items():
                self.vi[k] = max(self.vi.get(k, 0), v)
            self.acc = [max(a, b) for a, b in zip(self.acc, acc)]

    def step(self, pc):
        """Simula o par em pc; retorna os ciclos de stall antes dele."""
        lo, up = self.P.pair(pc)
        ibit = bool(up >> 31 & 1)
        ur, uw, uaccr, uaccw = upper_usage(up)
        if ibit:
            lr, lw, lri, lwi, lat, vlat = [], None, set(), set(), 1, 0
        else:
            lr, lw, lri, lwi, lat, vlat = lower_usage(lo)
        ready = self.t
        for reg, lanes in ur + lr:
            if reg == 0:
                continue
            for c in range(4):
                if lanes & lane_bit(c):
                    ready = max(ready, self.vf.get((reg, c), 0))
        for r in lri:
            ready = max(ready, self.vi.get(r, 0))
        for c in range(4):
            if uaccr & lane_bit(c):
                ready = max(ready, self.acc[c])
        stall = ready - self.t
        self.t = ready
        if uw and uw[0] != 0:
            for c in range(4):
                if uw[1] & lane_bit(c):
                    self.vf[(uw[0], c)] = self.t + 4
        if lw and lw[0] != 0 and not (uw and uw[0] == lw[0]):
            for c in range(4):
                if lw[1] & lane_bit(c):
                    self.vf[(lw[0], c)] = self.t + lat
        for r in lwi:
            self.vi[r] = self.t + (vlat or lat)
        for c in range(4):
            if uaccw & lane_bit(c):
                self.acc[c] = self.t + 1
        self.t += 1
        return stall


# Stalls em tempo de execucao (padrao): cada par espera os registradores que le, pelo ciclo em que ficam
# prontos (J.vfr/J.vir/J.accr), como o interpretador. A contagem estatica (VU1_STATIC_STALLS=1) nao sabe
# o caminho tomado nas juncoes de blocos e errava o ciclo, e com ele qual FMAC as flags MAC/status mostram.
DYN_STALLS = os.environ.get('VU1_STATIC_STALLS') is None


# Eliminacao de stalls dinamicos que nao podem acontecer (VU1_FULL_STALLS=1 desliga). Dentro de um bloco linear
# (sem outra entrada), uma leitura so precisa do stallTo se o registrador foi escrito no bloco ha menos pares que a
# latencia da escrita, ou, se nao foi escrito no bloco, nos primeiros (latencia maxima - 1) pares: uma escrita de
# antes do bloco aconteceu no maximo no ciclo anterior ao bloco, e cada par avanca pelo menos 1 ciclo. Para isso o
# switch de despacho so aceita entradas reais (inicio de programa, retorno de JAL, retomada de laco); o resto volta
# ao interpretador (kNoEntry) e o PC vai para o .txt da imagem.
ELIDE_STALLS = os.environ.get('VU1_FULL_STALLS') is None


class Elide:
    def __init__(self, lmax):
        self.lmax = lmax
        self.reset()

    def reset(self):
        self.i = 0
        self.last = {}

    def need(self, key):
        if key in self.last:
            j, lat = self.last[key]
            return self.i - j < lat
        return self.i < self.lmax.get(key[0], 4) - 1

    def step(self, writes):
        for key, lat in writes:
            self.last[key] = (self.i, lat)
        self.i += 1


ELIDE = None


def _key_expr(k):
    if k[0] == 'f':
        return 'J.vfr[%d][%d]' % (k[1], k[2])
    if k[0] == 'i':
        return 'J.vir[%d]' % k[1]
    return 'J.accr[%d]' % k[1]


def dyn_stall_code(P, pc):
    """(espera antes do par, marcacoes de pronto depois do par) para os stalls em tempo de execucao."""
    reads, writes = dyn_usage(P, pc)
    if ELIDE is not None:
        reads = [k for k in reads if ELIDE.need(k)]
        ELIDE.step(writes)
    if STALL_TREE and len(reads) > 1:
        stall = 'stallTo(J, %s);' % _max_tree([_key_expr(k) for k in reads])
    else:
        stall = ' '.join('stallTo(J, %s);' % _key_expr(k) for k in reads)
    marks = ' '.join('%s = J.cyc + %d;' % (_key_expr(k), lat) for k, lat in writes)
    return stall, marks


# Um stallTo com o maximo em arvore das leituras, em vez de um stallTo por leitura (cada um dependia do anterior pelo
# ciclo). Mesmo resultado: cyc = max(cyc, a, b, ...). VU1_STALL_CHAIN=1 volta a cadeia.
STALL_TREE = os.environ.get('VU1_STALL_CHAIN') is None


def _max_tree(xs):
    while len(xs) > 1:
        nxt = ['umax(%s, %s)' % (xs[i], xs[i + 1]) for i in range(0, len(xs) - 1, 2)]
        if len(xs) % 2:
            nxt.append(xs[-1])
        xs = nxt
    return xs[0]


def dyn_usage(P, pc):
    """(chaves lidas, [(chave escrita, latencia)]): 'f' VF por componente, 'i' VI, 'a' ACC por componente."""
    lo, up = P.pair(pc)
    ibit = bool(up >> 31 & 1)
    ur, uw, uaccr, uaccw = upper_usage(up)
    if ibit:
        lr, lw, lri, lwi, lat, vlat = [], None, set(), set(), 1, 0
    else:
        lr, lw, lri, lwi, lat, vlat = lower_usage(lo)
    reads = []
    for reg, lanes in ur + lr:
        if reg == 0:
            continue
        for c in range(4):
            if lanes & lane_bit(c):
                k = ('f', reg, c)
                if k not in reads:
                    reads.append(k)
    for r in sorted(lri):
        if r:
            reads.append(('i', r))
    for c in range(4):
        if uaccr & lane_bit(c):
            reads.append(('a', c))
    writes = []
    if uw and uw[0] != 0:
        for c in range(4):
            if uw[1] & lane_bit(c):
                writes.append((('f', uw[0], c), 4))
    if lw and lw[0] != 0 and not (uw and uw[0] == lw[0]):
        for c in range(4):
            if lw[1] & lane_bit(c):
                writes.append((('f', lw[0], c), lat))
    for r in sorted(lwi):
        if r:
            writes.append((('i', r), vlat or lat))
    for c in range(4):
        if uaccw & lane_bit(c):
            writes.append((('a', c), 1))
    return reads, writes


_SLOW = os.environ.get('VU1_FORCE_SLOW')  # depuracao: "lo-hi" (hex) roda esses pares no interpretador


_DBG_BAIL = os.environ.get('VU1_DBG_BAIL')  # depuracao: gera "if (g_vu1DbgBail == pc) bail" em todo par


def _force_slow(pc):
    if not _SLOW:
        return False
    a, b = (int(x, 16) for x in _SLOW.split('-'))
    return a <= pc <= b


def emit_pair_body(P, pc, out, ind, next_branch_reads, sim):
    """Corpo de um par sem branch. Retorna False se nao da para compilar (bail)."""
    lo, up = P.pair(pc)
    f = P.flags(up)
    stall = sim.step(pc)
    dstall, dmarks = dyn_stall_code(P, pc) if DYN_STALLS else ('', '')
    if DYN_STALLS:
        if dstall:
            out.append(ind + dstall)
    elif stall:
        out.append(ind + 'J.cyc += %d;' % stall)
    u = emit_upper(up)
    l = ('', None, False) if f['I'] else emit_lower(lo)
    if _force_slow(pc) or u is None or l is None:
        out.append(ind + 'syncAll(J); J.vu.jitSlowPair(0x%08Xu, 0x%08Xu, 0x%X, J.workClip);' % (up, lo, pc))
        return True
    out.append(ind + '{')
    body_start = len(out)
    ucode, ucommit, uflag = u
    lcode, viw, delays = l
    # WAITQ para o par inteiro antes de executar: o upper do mesmo par (MULq/ADDq... no
    # idioma "mulq / waitq") ja le o Q novo, como no interpretador.
    waitq_first = (not f['I']) and lcode == 'waitQ(J);'
    if waitq_first:
        out.append(ind + lcode)
        lcode = ''
    # DIV/SQRT/RSQRT com outro em andamento e EFU ocupada: o par inteiro espera antes de executar (o
    # MULq/ADDq do upper no mesmo par ja le o Q novo), como o calculatePairReadyCycle do interpretador.
    elif not f['I'] and any(op in lcode for op in ('opDIV(', 'opSQRT(', 'opRSQRT(')):
        out.append(ind + 'waitQ(J);')
    elif not f['I'] and re.search(r'\bopE[A-Z]+\(', lcode):
        out.append(ind + 'waitEfu(J);')
    if ucode:
        out.append(ind + clamp_ucode(ucode, uflag))
    prod = product_expr(up, ucode) if (STATUS_MODE and uflag and pc in P.macWriters) else None
    if prod:
        out.append(ind + 'const uint32_t ps_ = macOf<%d>(%s);' % (DEST(up), prod))
    xm = exact_flags_expr(ucode, DEST(up)) if (uflag and pc in P.macWriters) else None
    if xm:
        out.append(ind + 'const uint32_t xm_ = %s;' % xm)
        ucommit = fix_exact(out, ind, ucode, ucommit, DEST(up))
    if f['I']:
        out.append(ind + 'J.st.i = %s;' % float_lit(lo))
    else:
        if viw and delays and viw in next_branch_reads:
            out.append(ind + 'J.bkReg = %d; J.bkVal = J.st.vi[%d];' % (viw, viw))
        if lcode:
            out.append(ind + lcode)
    if ucommit:
        out.append(ind + ucommit)
    if uflag and pc in P.macWriters:
        macx = 'xm_' if xm else 'macOf<%d>(%s)' % (DEST(up), uflag)
        if prod:
            out.append(ind + 'pushMacProd(J, %s, ps_);' % macx)
        else:
            out.append(ind + 'pushMac(J, %s);' % macx)
    if dmarks:
        out.append(ind + dmarks)
    for k in range(body_start, len(out)):
        out[k] = '    ' + out[k]
    out.append(ind + '}')
    return True


def gen_program(P, h):
    pcs = P.reach()
    if not pcs:
        return None, 'sem PCs'
    global STATUS_MODE
    # VU0: o status/MAC do fim do programa e visivel ao EE (CFC2): todas as FMAC calculam as flags (stickies exatas)
    STATUS_MODE = P.reads_flags(pcs) or UNIT == 'vu0'
    if STATUS_MODE:
        # o status (Z/S) vem da ultima FMAC: todas calculam as flags
        P.macWriters = set()
        for pc in pcs:
            lo, up = P.pair(pc)
            u = emit_upper(up)
            if u is not None and u[2]:
                P.macWriters.add(pc)
    else:
        P.macWriters = P.compute_mac_writers(pcs)
    order = sorted(pcs)
    name = '%sp_%016x' % (UNIT, h)
    out = []
    out.append('static int %s(VU1JitCtx &J, uint32_t pc)' % name)
    out.append('{')
    out.append('    using namespace vu1jit;')
    out.append('dispatch:')
    out.append('    J.bkReg = -1;')
    # Entradas reais do despacho: inicio de programa (.txt), retorno de JAL/JALR, alvo de branch para tras (retomada
    # depois de estourar o budget). Lideres de bloco: essas mais os alvos de branch e a continuacao depois de branch.
    global ELIDE
    dispatch = set(P.entries)
    leaders = set(P.entries)
    lmax = {}
    for q in order:
        qlo, qup = P.pair(q)
        for k, lat in dyn_usage(P, q)[1]:
            lmax[k[0]] = max(lmax.get(k[0], 1), lat)
        if P.flags(qup)['E'] and q + 16 in pcs:
            # continuacao depois do E-bit (MSCNT)
            dispatch.add(q + 16)
            leaders.add(q + 16)
        if is_branch(qlo, P.flags(qup)['I']):
            qop = (qlo >> 25) & 0x7F
            leaders.add(q + 16)
            if qop in (0x21, 0x25):
                dispatch.add(q + 16)
            if qop not in (0x24, 0x25):
                tgt = P.target(q, qlo)
                leaders.add(tgt)
                if tgt <= q:
                    dispatch.add(tgt)
    if not ELIDE_STALLS:
        dispatch = set(order)
    ELIDE = Elide(lmax) if (ELIDE_STALLS and DYN_STALLS) else None
    out.append('    switch (pc)')
    out.append('    {')
    for pc in order:
        if pc in dispatch:
            out.append('    case 0x%X: goto L_%04X;' % (pc, pc))
    out.append('    default: syncAll(J); J.st.pc = pc; return kNoEntry;')
    out.append('    }')

    def bail(pc, ind='    '):
        return ind + 'syncAll(J); J.st.pc = 0x%X; return kBail;' % pc

    def nbr(pc):
        if pc + 16 > len(P.img):
            return set()
        lo, up = P.pair(pc + 8)
        return branch_reads(lo) if is_branch(lo, P.flags(up)['I']) else set()

    def special(pc):
        lo, up = P.pair(pc)
        f = P.flags(up)
        return f['D'] or f['T']

    def dt_guard(pc, ind):
        lo, up = P.pair(pc)
        f = P.flags(up)
        conds = []
        if f['D']:
            conds.append('J.st.dBitEnabled')
        if f['T']:
            conds.append('J.st.tBitEnabled')
        if conds:
            out.append(ind + 'if (%s) { %s }' % (' || '.join(conds), bail(pc, '').strip()))

    sim = StallSim(P)
    # Stalls entre blocos: em cada rotulo o simulador junta os estados dos predecessores ja vistos (par
    # anterior em linha reta, branches para frente com o delay slot, continuacao de branch condicional),
    # pegando o pior caso de cada registrador. Antes zerava em todo inicio de bloco: o JIT contava menos
    # ciclos que o interpretador e as flags MAC lidas adiante pegavam outra FMAC (outro caminho no programa).
    # Sem predecessor conhecido (entrada, retorno de JR, alvo de branch para tras) comeca zerado.
    incoming = {}
    prev_pc = -1
    for idx, pc in enumerate(order):
        lo, up = P.pair(pc)
        f = P.flags(up)
        out.append('L_%04X:' % pc)
        if _DBG_BAIL:
            out.append('    if (g_vu1DbgBail == 0x%X) { syncAll(J); J.st.pc = 0x%X; return kBail; }' % (pc, pc))
        states = list(incoming.get(pc, []))
        if ELIDE is not None and (pc in leaders or prev_pc != pc - 8):
            ELIDE.reset()
        if prev_pc == pc - 8:
            states.append(sim.snapshot())
        if pc in P.entries:
            states.append(({}, {}, [0, 0, 0, 0]))
        sim.restore_merged(states)
        # depois de branch/E-bit o par seguinte ja foi simulado inline (delay slot): recomeca
        prev_pc = -1 if (f['E'] or is_branch(lo, f['I'])) else pc
        dt_guard(pc, '    ')
        br = is_branch(lo, f['I'])
        if f['E']:
            if br:
                out.append(bail(pc))
                continue
            emit_pair_body(P, pc, out, '    ', set(), sim)
            out.append('    ++J.cyc;')
            ds = pc + 8
            if ds + 8 > len(P.img):
                out.append('    drainCycles(J); syncAll(J); J.st.pc = 0x%X; return kEnded;' % ((pc + 8) & PC_MASK))
                continue
            dlo, dup = P.pair(ds)
            df = P.flags(dup)
            if is_branch(dlo, df['I']) or df['E'] or df['D'] or df['T']:
                # o interpretador roda o delay slot e termina (ebit ligado)
                out.append('    syncAll(J); J.st.ebit = true; J.st.pc = 0x%X; return kBail;' % ds)
                continue
            emit_pair_body(P, ds, out, '    ', set(), sim)
            out.append('    ++J.cyc;')
            out.append('    drainCycles(J); syncAll(J); J.st.pc = 0x%X; return kEnded;' % ((ds + 8) & PC_MASK))
            continue
        if not br:
            emit_pair_body(P, pc, out, '    ', nbr(pc), sim)
            out.append('    ++J.cyc;')
            nxt = pc + 8
            if nxt not in pcs:
                out.append(bail(nxt & PC_MASK))
            elif idx + 1 >= len(order) or order[idx + 1] != nxt:
                out.append('    goto L_%04X;' % nxt)
            continue
        # par com branch
        op = (lo >> 25) & 0x7F
        u = emit_upper(up)
        ds = pc + 8
        if u is None or ds + 8 > len(P.img):
            out.append(bail(pc))
            continue
        dlo, dup = P.pair(ds)
        df = P.flags(dup)
        if is_branch(dlo, df['I']) or df['E'] or df['D'] or df['T']:
            out.append(bail(pc))
            continue
        ucode, ucommit, uflag = u
        out.append('    {')
        bstall = sim.step(pc)
        bdstall, bdmarks = dyn_stall_code(P, pc) if DYN_STALLS else ('', '')
        if DYN_STALLS:
            if bdstall:
                out.append('        ' + bdstall)
        elif bstall:
            out.append('        J.cyc += %d;' % bstall)
        if ucode:
            out.append('        ' + clamp_ucode(ucode, uflag))
        bprod = product_expr(up, ucode) if (STATUS_MODE and uflag and pc in P.macWriters) else None
        if bprod:
            out.append('        const uint32_t ps_ = macOf<%d>(%s);' % (DEST(up), bprod))
        bxm = exact_flags_expr(ucode, DEST(up)) if (uflag and pc in P.macWriters) else None
        if bxm:
            out.append('        const uint32_t xm_ = %s;' % bxm)
            ucommit = fix_exact(out, '        ', ucode, ucommit, DEST(up))
        s, t = VIS(lo), VIT(lo)
        cond = {
            0x20: 'true', 0x21: 'true', 0x24: 'true', 0x25: 'true',
            0x28: '(int16_t)rb(J,%d) == (int16_t)rb(J,%d)' % (s, t),
            0x29: '(int16_t)rb(J,%d) != (int16_t)rb(J,%d)' % (s, t),
            0x2C: '(int16_t)rb(J,%d) < 0' % s, 0x2D: '(int16_t)rb(J,%d) > 0' % s,
            0x2E: '(int16_t)rb(J,%d) <= 0' % s, 0x2F: '(int16_t)rb(J,%d) >= 0' % s,
        }[op]
        out.append('        const bool taken_ = %s;' % cond)
        dyn = op in (0x24, 0x25)
        if dyn:
            out.append('        const uint32_t tgt_ = ((uint32_t)(uint16_t)rb(J,%d) * 8u) & 0x%XU;' % (s, PC_MASK))
        if op == 0x21 and t != 0:
            out.append('        J.st.vi[%d] = %d;' % (t, (pc + 16) // 8))
        if op == 0x25 and t != 0:
            out.append('        J.st.vi[%d] = %d;' % (t, (pc + 16) // 8))
        if ucommit:
            out.append('        ' + ucommit)
        if uflag and pc in P.macWriters:
            bmacx = 'xm_' if bxm else 'macOf<%d>(%s)' % (DEST(up), uflag)
            if bprod:
                out.append('        pushMacProd(J, %s, ps_);' % bmacx)
            else:
                out.append('        pushMac(J, %s);' % bmacx)
        if bdmarks:
            out.append('        ' + bdmarks)
        out.append('        ++J.cyc; J.bkReg = -1;')
        # delay slot
        emit_pair_body(P, ds, out, '        ', set(), sim)
        out.append('        ++J.cyc;')
        after = sim.snapshot()
        if op not in (0x24, 0x25):
            incoming.setdefault(P.target(pc, lo), []).append(after)
        if op not in (0x20, 0x21, 0x24, 0x25):
            incoming.setdefault(pc + 16, []).append(after)
        if dyn:
            out.append('        if (J.cyc >= J.budget) { syncAll(J); J.st.pc = tgt_; return kBudget; }')
            out.append('        pc = tgt_; goto dispatch;')
        else:
            tgt = P.target(pc, lo)
            jump = ('goto L_%04X;' % tgt) if tgt in pcs else bail(tgt, '').strip()
            if tgt <= pc:
                out.append('        if (taken_) { if (J.cyc >= J.budget) { syncAll(J); J.st.pc = 0x%X; return kBudget; } %s }' % (tgt, jump))
            else:
                out.append('        if (taken_) { %s }' % jump)
            if op != 0x20:
                nxt = pc + 16
                if nxt in pcs:
                    out.append('        goto L_%04X;' % nxt)
                else:
                    out.append(bail(nxt & PC_MASK, '        '))
            else:
                out.append('        J.st.pc = 0; return kBail; // inalcancavel')
        out.append('    }')
    out.append('}')
    return '\n'.join(out), name


# Ciclo da VU numa variavel local (cyc) em vez de J.cyc: o MSVC nao prova que as escritas de float em J.st nao mudam
# J.cyc, entao cada ++J.cyc / stallTo / marcacao ia e voltava pela memoria em cadeia (~26 ns por ciclo da VU na luta
# do UN5). Os auxiliares que usam o ciclo recebem cyc por referencia (sao __forceinline, fica em registrador) e J.cyc
# so e gravado nos returns. VU1_JCYC=1 gera como antes.
CYC_HELPERS = ('resolveQ', 'waitQ', 'issueQ', 'resolveP', 'waitP', 'waitEfu', 'issueP', 'resolveClip', 'issueClip',
               'resolveMac', 'pushFlagEntry', 'pushMac', 'pushMacProd', 'pushFsset', 'stallTo', 'drainCycles',
               'opDIV', 'opSQRT', 'opRSQRT', 'opESADD', 'opERSADD', 'opELENG', 'opERLENG', 'opESUM', 'opERSQRT',
               'opESQRT', 'opERCPR')
LOCAL_CYC = os.environ.get('VU1_JCYC') is None


def localize_cyc(code):
    if not LOCAL_CYC:
        return code
    code = code.replace('J.cyc', 'cyc')
    code = re.sub(r'\b(%s)\(J\b' % '|'.join(CYC_HELPERS), r'\1(J, cyc', code)
    code = re.sub(r'\breturn (k\w+);', r'{ J.cyc = cyc; return \1; }', code)
    head = '    using namespace vu1jit;\n'
    assert code.count(head) == 1
    return code.replace(head, head + '    uint64_t cyc = J.cyc;\n', 1)


# Pedacos: o MSVC desliga a otimizacao de funcoes grandes demais (aviso C4883, desligado por padrao) e o programa
# inteiro numa funcao (2048 pares) rodava como codigo de debug: ~20 ns por ciclo da VU contra ~4.6 ns otimizado. Cada
# programa vira funcoes de ~CHUNK pares cortadas em inicios de bloco fora de lacos (o laco fica inteiro num pedaco) e
# uma funcao de despacho. Um goto para fora do pedaco devolve o PC ao despacho (kNext); o JR passa pelo switch do
# proprio pedaco. VU1_CHUNK=0 gera uma funcao so.
CHUNK = int(os.environ.get('VU1_CHUNK', '160'))
CHUNK_MAX = 4 * CHUNK


def chunkify(code, name):
    if CHUNK <= 0:
        return code
    lines = code.split('\n')
    sig = 'static int %s(VU1JitCtx &J, uint32_t pc)' % name
    assert lines[0] == sig and lines[-1] == '}', (lines[0], lines[-1])
    i = lines.index('    switch (pc)')
    head = lines[1:i]
    assert head == ['{', '    using namespace vu1jit;', '    uint64_t cyc = J.cyc;', 'dispatch:', '    J.bkReg = -1;'], head
    j = lines.index('    }', i)
    entries = [int(m.group(1), 16) for m in (re.match(r'    case 0x([0-9A-F]+): goto L_[0-9A-F]+;$', ln) for ln in lines[i + 2:j]) if m]
    default = lines[j - 1]
    assert default.startswith('    default: syncAll(J); J.st.pc = pc;'), default
    body = lines[j + 1:-1]
    # segmentos: um por rotulo
    segs = []
    for ln in body:
        m = re.match(r'L_([0-9A-F]{4}):$', ln)
        if m:
            segs.append([int(m.group(1), 16), [ln]])
        else:
            assert segs, ln
            segs[-1][1].append(ln)
    index = {pc: k for k, (pc, _) in enumerate(segs)}
    targets = set()
    loops = []
    for k, (pc, seg) in enumerate(segs):
        for ln in seg:
            for t in re.findall(r'goto L_([0-9A-F]{4});', ln):
                t = int(t, 16)
                targets.add(t)
                if index[t] <= k:
                    loops.append((index[t], k))
    inloop = [0] * (len(segs) + 1)
    for a, b in loops:
        for k in range(a + 1, b + 1):
            inloop[k] = 1
    cand = set(targets) | set(entries)
    cuts = [0]
    size = 0
    for k in range(len(segs)):
        if k > cuts[-1] and size >= CHUNK and segs[k][0] in cand and (not inloop[k] or size >= CHUNK_MAX):
            cuts.append(k)
            size = 0
        size += 1
    cuts.append(len(segs))
    chunk_of = {}
    for c in range(len(cuts) - 1):
        for k in range(cuts[c], cuts[c + 1]):
            chunk_of[segs[k][0]] = c
    # entradas de cada pedaco: primeiro rotulo, entradas reais e alvos de goto vindos de outro pedaco
    cross = set()
    for k, (pc, seg) in enumerate(segs):
        for ln in seg:
            for t in re.findall(r'goto L_([0-9A-F]{4});', ln):
                t = int(t, 16)
                if chunk_of[t] != chunk_of[pc]:
                    cross.add(t)
    out = []
    main_cases = {}
    entry_set = set(entries)
    for c in range(len(cuts) - 1):
        seg_list = segs[cuts[c]:cuts[c + 1]]
        mine = {pc for pc, _ in seg_list}
        ent = [pc for pc, _ in seg_list if pc == seg_list[0][0] or pc in entry_set or pc in cross]
        for pc in ent:
            main_cases[pc] = c
        cname = '%s_c%d' % (name, c)
        out.append('static int %s(VU1JitCtx &J, uint64_t &cycIO, uint32_t &pcIO)' % cname)
        out.append('{')
        out.append('    using namespace vu1jit;')
        out.append('    uint64_t cyc = cycIO;')
        out.append('    uint32_t pc = pcIO;')
        out.append('    goto cdispatch;')
        out.append('cdispatch_reset:')
        out.append('    J.bkReg = -1;')
        out.append('cdispatch:')
        out.append('    switch (pc)')
        out.append('    {')
        for pc in ent:
            out.append('    case 0x%X: goto L_%04X;' % (pc, pc))
        out.append('    default: cycIO = cyc; pcIO = pc; return kNext;')
        out.append('    }')

        def fix(ln):
            ln = ln.replace('goto dispatch;', 'goto cdispatch_reset;')
            return re.sub(r'goto L_([0-9A-F]{4});',
                          lambda m: m.group(0) if int(m.group(1), 16) in mine else
                          '{ cycIO = cyc; pcIO = 0x%X; return kNext; }' % int(m.group(1), 16), ln)
        for pc, seg in seg_list:
            for ln in seg:
                out.append(fix(ln))
        if cuts[c + 1] < len(segs):
            # continua no proximo pedaco (se o ultimo par caiu adiante)
            out.append('    cycIO = cyc; pcIO = 0x%X; return kNext;' % segs[cuts[c + 1]][0])
        else:
            out.append('    cycIO = cyc; pcIO = 0x%X; return kNext;' % ((seg_list[-1][0] + 8) & PC_MASK))
        out.append('}')
        out.append('')
    out.append(sig)
    out.append('{')
    out.append('    using namespace vu1jit;')
    out.append('    uint64_t cyc = J.cyc;')
    out.append('    J.bkReg = -1;')
    out.append('    for (;;)')
    out.append('    {')
    out.append('        int r_;')
    out.append('        switch (pc)')
    out.append('        {')
    by_chunk = {}
    for pc, c in sorted(main_cases.items()):
        by_chunk.setdefault(c, []).append(pc)
    for c in sorted(by_chunk):
        for pc in by_chunk[c]:
            out.append('        case 0x%X:' % pc)
        out.append('            r_ = %s_c%d(J, cyc, pc);' % (name, c))
        out.append('            break;')
    out.append('        ' + default.strip())
    out.append('        }')
    out.append('        if (r_ != kNext)')
    out.append('            return r_;')
    out.append('    }')
    out.append('}')
    code = '\n'.join(out)
    return code if os.environ.get('VU1_REGMEM') else vu1_blocks.rewrite(code)


CHUNK_FN = re.compile(r'^static int (vu\dp_\w+_c\d+)\(VU1JitCtx &J, uint64_t &cycIO.*?^}\n', re.M | re.S)


def main():
    args = sys.argv[1:]
    parts = 0
    if '--parts' in args:
        i = args.index('--parts')
        parts = int(args[i + 1])
        del args[i:i + 2]
    if len(args) != 2:
        print(__doc__)
        sys.exit(1)
    src, dst = args
    global PC_MASK, UNIT
    progs = []
    progs0 = []
    for fn in sorted(os.listdir(src)):
        if fn.startswith('vumicro_') and fn.endswith('.bin'):
            UNIT, PC_MASK, size, lst = 'vu1', 0x3FFF, 0x4000, progs
        elif fn.startswith('vu0micro_') and fn.endswith('.bin'):
            UNIT, PC_MASK, size, lst = 'vu0', 0xFFF, 0x1000, progs0
        else:
            continue
        img = open(os.path.join(src, fn), 'rb').read()
        if len(img) != size:
            print('ignorado (tamanho):', fn)
            continue
        h = image_hash(img)
        txt = os.path.join(src, fn[:-4] + '.txt')
        entries = []
        if os.path.exists(txt):
            for line in open(txt):
                line = line.strip()
                if line:
                    entries.append(int(line, 16))
        if not entries:
            print('ignorado (sem PCs de entrada):', fn)
            continue
        code, name = gen_program(Prog(img, entries), h)
        if code is None:
            print('nao compilado %016x: %s' % (h, name))
            continue
        lst.append((h, name, chunkify(localize_cyc(code), name)))
        print('compilado %s %016x (%d entradas)' % (UNIT, h, len(entries)))
    dbg_bail = ('static const int g_vu1DbgBail = [] { const char *e = std::getenv("VU1_BAIL"); '
                'return e ? (int)std::strtol(e, nullptr, 16) : -1; }();\n')
    out_dir = os.path.dirname(os.path.abspath(dst))
    for fn in os.listdir(out_dir):
        if re.fullmatch(r'vu1_jit_gen_\d+\.cpp', fn) and (parts == 0 or int(fn[12:-4]) >= parts):
            os.remove(os.path.join(out_dir, fn))
    if parts:
        # Each program goes to the same part every time (by its hash), so new programs only change the parts they fall in.
        # Most images are the same program with a few patched instructions: a chunk with the same text is written once,
        # in the part of its own hash, and shared (4401 chunks -> 897 in UN5).
        bins = [[] for _ in range(parts)]
        shared = [{} for _ in range(parts)]
        for h, name, code in progs + progs0:
            used = []
            for m in reversed(list(CHUNK_FN.finditer(code))):
                body = m.group(0).replace(m.group(1), '@')
                ch = hashlib.md5(body.encode()).hexdigest()[:16]
                cname = 'vuc_' + ch
                shared[int(ch, 16) % parts][cname] = body.replace('static int @(', 'int %s(' % cname, 1)
                code = code[:m.start()] + code[m.end():]
                code = re.sub(r'\b%s\(' % m.group(1), cname + '(', code)
                used.append(cname)
            bins[h % parts].append((h, name, code.strip('\n'), used))
        for k in range(parts):
            path = os.path.join(out_dir, 'vu1_jit_gen_%d.cpp' % k)
            text = ['// GERADO por tools/gen_vu1.py -- nao editar. Parte %d de %d dos microprogramas compilados da VU.\n'
                    % (k, parts),
                    '#include "runtime/ps2_vu1.h"\n#include <cstdint>\n#include <cstdlib>\n#include <cstring>\n'
                    '#include <xmmintrin.h>\n\n#include "vu1_jit_ops.h"\n\n',
                    'namespace vu1jitgen\n{\n']
            if _DBG_BAIL:
                text.append(dbg_bail)
            for cname in sorted({c for it in bins[k] for c in it[3]} | set(shared[k])):
                text.append('int %s(VU1JitCtx &J, uint64_t &cycIO, uint32_t &pcIO);\n' % cname)
            text.append('\n')
            for cname in sorted(shared[k]):
                text.append(shared[k][cname] + '\n\n')
            for h, name, code, _ in sorted(bins[k], key=lambda it: it[1]):
                sig = 'static int %s(VU1JitCtx &J, uint32_t pc)' % name
                assert code.count(sig) == 1
                text.append(code.replace(sig, sig[len('static '):]) + '\n\n')
            text.append('} // namespace vu1jitgen\n')
            body = ''.join(text)
            old = open(path, encoding='utf-8').read() if os.path.exists(path) else None
            if old != body:  # so reescreve o que mudou (o resto nao recompila)
                with open(path, 'w', newline='\n') as f:
                    f.write(body)
    with open(dst, 'w', newline='\n') as f:
        f.write('// GERADO por tools/gen_vu1.py -- nao editar. %d programa(s) da VU1, %d da VU0.\n' % (len(progs), len(progs0)))
        if parts:
            # incluido dentro do namespace anonimo do ps2_vu1_jit.cpp: as funcoes ficam nos vu1_jit_gen_<k>.cpp
            f.write('} // namespace\nnamespace vu1jitgen\n{\n')
            for h, name, code in progs + progs0:
                f.write('int %s(VU1JitCtx &J, uint32_t pc);\n' % name)
            f.write('} // namespace vu1jitgen\nnamespace\n{\n')
            prefix = 'vu1jitgen::'
        else:
            if _DBG_BAIL:
                f.write(dbg_bail)
            for h, name, code in progs + progs0:
                f.write(code + '\n\n')
            prefix = ''
        for table, lst in (('kVu1JitPrograms', progs), ('kVu0JitPrograms', progs0)):
            f.write('static const VU1JitProgram %s[] = {\n' % table)
            for h, name, code in lst:
                f.write('    {0x%016XULL, &%s%s},\n' % (h, prefix, name))
            f.write('    {0, nullptr}};\n')
    print('%d programa(s) da VU1 e %d da VU0 em %s' % (len(progs), len(progs0), dst))


if __name__ == '__main__':
    main()
