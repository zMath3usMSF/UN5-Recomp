"""Make 16:9 copies of UN5 menu CCS files (read only while widescreen is on).

Background = flat rigid mesh (y constant, drawn in the XZ plane), few
vertices, about a full screen wide, roughly 4:3.  Its X coordinates are
multiplied by FACTOR around the model origin, like the UN6 mod did by hand
(MDL_mode_back, MDL_xb_back, MDL_back_panel, MDL_char_back01: x * 1.5).

Animated pieces that frame a 4:3 screen (BATTLEGAUGE start-battle gears and
pipes) are moved to the 16:9 edges instead: X of their root objects (bind pose
and every position key) is scaled by 4/3, the inverse of the 0.75 HUD scale.

Every language variant (NAME_F/_G/_I/_S/...) is processed too.  The results go
to <ROFS>/../ROFS_WIDE/<rel path>; the runtime (ps2_vfs.cpp) reads that copy
only while widescreen is on, so DATA/ROFS keeps the original files.  Older
versions of this tool patched ROFS in place and kept the originals in
ROFS_widescreen_backup: they are put back into ROFS.

usage: ccs_widen.py ROFS_DIR [--dry-run] [--factor 1.5]
"""
import argparse
import gzip
import json
import os
import shutil
import struct
import sys

import ccslib

FILES = ['OPTION', 'OUGI', 'BATTLEGAUGE', 'CMN/GAUGE', 'CHARSEL1', 'ADV/ADVGAUGE', 'VS', 'MODESEL1', 'TITLE', 'SHOP', 'HOME', '3EYE/ENDDEMO', 'XNINKA',
         'MODENAME/MODE1CMN', 'MODENAME/MODE2CMN', 'CONTINUE']
# telas de loading (animacao do canto inferior direito, ANM_xloada): o grupo inteiro vai para a borda do 16:9
LOADING_FILES = [f'LOADING/LOADING{i:02d}' for i in range(14)]
FILES += LOADING_FILES
FILES.append('MAPSEL1')
FILES.append('ADV/ADVMAP')

# model name -> factor (None = default), applied even when the heuristic misses
FORCE = {
    'MDL_back00': None,       # CHARSEL1: 4-vertex quad + 509 decoration vertices
    'MDL_charline1': None,    # VS (mod)
    'MDL_charline2': None,
    'MDL_title_char': 1.357,  # TITLE (mod used 1.357)
    'MDL_x_flash01': None,    # BATTLEGAUGE (mod): flash + full-width bands
    'MDL_xc_line1': None,
    'MDL_xc_line2': None,
    'MDL_xc_line3': None,
    # OUGI (cut-in do Ultimate Jutsu, planos XY de 512): faixas, fundos e flashes; o retrato (MDL_ougi_char01/02),
    # o texto (MDL_ougi_text_a1) e as faiscas ficam como estao
    'MDL_obi01': None, 'MDL_obi01b1': None, 'MDL_obi01b2': None, 'MDL_obi01b3': None,
    'MDL_obi02': None, 'MDL_obi02b1': None, 'MDL_obi02b2': None, 'MDL_obi02b3': None,
    'MDL_obi_b01': None, 'MDL_obi_b02': None,
    'MDL_ougi_back': None, 'MDL_back_pt01': None, 'MDL_back_pt02': None, 'MDL_back_pt03': None,
    'MDL_ougi_white': None, 'MDL_ougi_fl_b01': None, 'MDL_ougi_flash': None,
    # ADV/ADVGAUGE (troca de mapa no RPG): tiras pretas/coloridas, rastro e linha do titulo, feitas para +-256:
    # largura x4/3 (e as posicoes nas animacoes, ANIM_ROOTS)
    'MDL_black01': 4 / 3, 'MDL_black02': 4 / 3, 'MDL_black03': 4 / 3, 'MDL_black04': 4 / 3,
    'MDL_bf_02': 4 / 3, 'MDL_bf_03': 4 / 3, 'MDL_bf_04': 4 / 3, 'MDL_bf_05': 4 / 3,
    'MDL_bf_01': 4 / 3, 'MDL_flash01': 4 / 3, 'MDL_line01': 4 / 3,
    # 3EYE/ENDDEMO (tela de vitoria): fundo +-258 (x4/3 cobre o 16:9 sem cortar a arte), painel preto e efeitos de
    # tela cheia
    'MDL_haikei': 4 / 3, 'MDL_back_ef01': None, 'MDL_back_ef02': None,
}
# only the vertices at this |x| (world units) are stretched by the factor: the rectangle corners of a background
# that also carries a shape (HOME MDL_haikei, collection screens: 4:3 cream rectangle +-265 with the orange circle)
CORNERS_AT = {'MDL_haikei': 265.0}

# models scaled on both screen axes (x and y): round shapes stay round (OUGI smoke ring / light behind the portrait)
FORCE_BOTH = {'MDL_ougismk_a01', 'MDL_ougismk_b01', 'MDL_ougismk_light'}

# only the vertices on this plane (y) are stretched: the rest of the mesh are
# decorations sharing the model (CHARSEL1 MDL_back00: quad at y=0, gears below)
PLANE_ONLY = {'MDL_back00': 0}
# never touch (matched by the heuristic but kept 4:3 in the mod)
SKIP = {'MDL_vschar_cover1', 'MDL_vschar_cover2'}

# models whose outer edge stops short of 16:9 but whose middle must keep its
# shape (VS: background with circular cut-outs, character panels): only the
# vertices with |world x| >= EDGE_MIN are pushed out, world x * EDGE_FACTOR
EDGE = {'MDL_vs_back3', 'MDL_char1_back1', 'MDL_char2_back1'}
EDGE_MIN, EDGE_FACTOR = 300.0, 1.4

# root objects of animated pieces: X position * ANIM_FACTOR (children follow)
ANIM_ROOTS = {f'OBJ_xc_{n}{side}' for n in ('oya1', 'oya2', 'oya3', 'gear1', 'gear2', 'parts2')
              for side in ('', 'r')}
# OUGI (cut-in do UJ): texto, rastro branco e retrato voltam a ficar perto das bordas como no 4:3
ANIM_ROOTS |= {'OBJ_ougi_text_a1', 'OBJ_ougi_white01', 'OBJ_ougi_char', 'OBJ_ougi_char02'}
# ADVGAUGE: transicao de mapa do RPG (tiras, rastro, linha do titulo)
ADV_TRANSITION_OBJS = {'OBJ_black01', 'OBJ_black02', 'OBJ_black03', 'OBJ_black04', 'OBJ_bf_01', 'OBJ_bf_02',
                       'OBJ_bf_03', 'OBJ_bf_04', 'OBJ_bf_05', 'OBJ_flash01', 'OBJ_line01', 'OBJ_logo'}
# copias do rastro presas as tiras (deslocamento fixo): mesma proporcao que OBJ_flash01
ADV_TRANSITION_OBJS |= {f'OBJ_flash{i:02d}' for i in range(2, 25)}
ANIM_ROOTS |= ADV_TRANSITION_OBJS
# names that also exist in other files (TITLE_T2 has MDL_black01/02...): rule only for that file
SCOPE = {n: 'ADV/ADVGAUGE' for n in ADV_TRANSITION_OBJS | {'MDL_black01', 'MDL_black02', 'MDL_black03',
         'MDL_black04', 'MDL_bf_01', 'MDL_bf_02', 'MDL_bf_03', 'MDL_bf_04', 'MDL_bf_05', 'MDL_flash01', 'MDL_line01'}}
SCOPE.update({n: '3EYE/ENDDEMO' for n in ('MDL_haikei', 'MDL_black_panel', 'MDL_back_ef01', 'MDL_back_ef02')})
# ENDDEMO: folhas que cruzam a tela da esquerda para a direita saem do 16:9 (posicoes x4/3)
ENDDEMO_LEAVES = {f'OBJ_leaf{i:02d}' for i in range(1, 7)}
ANIM_ROOTS |= ENDDEMO_LEAVES
SCOPE.update({n: '3EYE/ENDDEMO' for n in ENDDEMO_LEAVES})
# ADVGAUGE, resultado da luta do RPG: as folhas que cruzam a tela (OBJ_xleaf01..16, de ~-300..-460 a ~260..445)
# paravam logo depois da borda do 4:3 (256), visiveis no 16:9 (341): posicoes x4/3
ADV_RESULT_LEAVES = {f'OBJ_xleaf{i:02d}' for i in range(1, 17)}
ANIM_ROOTS |= ADV_RESULT_LEAVES
SCOPE.update({n: 'ADV/ADVGAUGE' for n in ADV_RESULT_LEAVES})
# HOME (Collection): pincel da troca de tela (ANM_home_flash_a/b), 4 faixas (retangulo -2088..2088 + rabo ate ~2585)
# que andam de x=783 a -30 e no fim cobriam so ate ~+293 (faixa sem pincel na borda direita do 16:9). So a ponta de
# tras (x >= 2088) vai EDGE_SHIFT para a direita: escalar a faixa inteira mostrava a ponta reta da frente no 16:9.
TAIL_SHIFT = {f'MDL_hf_{i:02d}': 2088 for i in range(1, 5)}
SCOPE.update({n: 'HOME' for n in TAIL_SHIFT})
# ENDDEMO: o painel preto que sai da tela de vitoria (ANM_end_haikei01, desliza para a direita) leva as manchas de pincel
# (OBJ_black..black07) na borda esquerda; esticado x1.5 a borda reta passava das manchas (retangulos em vez do pincel).
# As manchas ja cobrem a margem esquerda do 16:9: so a borda direita vai EDGE_SHIFT para fora.
TAIL_SHIFT['MDL_black_panel'] = 1
# vertices with x <= value go EDGE_SHIFT to the left (wipe panels whose brush edge is on the right)
HEAD_SHIFT = {}
# per-file rules (model -> factor), win over FORCE/SCOPE (names like MDL_back_ef01 also exist in ENDDEMO)
FILE_FORCE = {}
# MODENAME/MODE2CMN (nome do modo de despertar: 'Fourth Awakened Mode'): fundo vermelho e faixas do nome x4/3; camadas
# de fumaca MDL_back_* (+-261, texturas pequenas; o desenho do personagem e o MODE2xxV no MDL_mode2char) x1.5.
# Cortina preta da abertura (OBJ_black_efb01 / efb03 espelhado, saem para os lados com o pincel na borda de dentro):
# so a borda de fora vai EDGE_SHIFT
FILE_FORCE['MODENAME/MODE2CMN'] = {
    'MDL_mode2back03': 4 / 3,
    'MDL_mode2obi1a': 4 / 3, 'MDL_mode2obi2a': 4 / 3, 'MDL_mode2obi1b': 4 / 3, 'MDL_mode2obi2b': 4 / 3,
    # faixa do nome (fita + texto na mesma textura, pontas em ~+-878 de 960 px): so o bastante para as pontas sairem
    'MDL_mode2char': 1.12,
    'MDL_back_a01': 1.5, 'MDL_back_b01': 1.5, 'MDL_back_c01': 1.5, 'MDL_back_ef01': 1.5, 'MDL_back_ef02': 1.5,
}
# CONTINUE ('Retry?' depois de perder a luta): fundo (MDL_back, 4 vertices +-2682, o sol laranja e da textura: so o bastante
# para cobrir o 16:9) e faixas pretas (MDL_obi01, +-2280, 4/3 cobre o 16:9)
FILE_FORCE['CONTINUE'] = {'MDL_back': 1.1, 'MDL_obi01': 4 / 3}
# MAPSEL1 (Stage Select), como no mod do usuario (UN6 MAPSEL1.CCS): fundo MDL_back01 x1.5 e as setas da roda
# (OBJ_arrow01/OBJ_uzu01, so nas animacoes ANM_map_arrow1/2) x - 24; a roda em si e o float 0x8B4DA0 do BTL (un5_fps.cpppatch)
FILE_FORCE['MAPSEL1'] = {'MDL_back01': 1.5}
# per-file X offsets of animation keys only (the clump bind pose stays)
ANIM_OFFSET = {'MAPSEL1': {'OBJ_arrow01': -24.0, 'OBJ_uzu01': -24.0}}
# per-file X offsets of the waiting position of an animation only: (object, y of that key) -> offset. TITLE (ANM_mt01): the scroll that
# later flies over the title waits beside the 4:3 picture, 9 pixels inside the 16:9 one, and the zoom blur of the entry
# repeated that strip as a row of vertical bars. The brush waits below the left corner the same way.
FIRST_KEY_OFFSET = {'TITLE': {('OBJ_maki_a_bbox', -544.13): -12.0, ('OBJ_hude', -274.6): -32.0}}
HEAD_SHIFT['MDL_black_efb01'] = -1
SCOPE['MDL_black_efb01'] = 'MODENAME/MODE2CMN'


# CHARSEL1: os bracos mecanicos (Linked Character = MDL_gimikbox01, Battle! = MDL_k_boardbox) comecam com um cubo
# laranja de pivo na origem do modelo (24 vertices, todos no mesmo texel), escondido fora do 4:3 e visivel no 16:9:
# os vertices vao todos para a origem (triangulos de area zero)
DROP_PIVOT_CUBE = {'CHARSEL1': {'MDL_gimikbox01': 24, 'MDL_k_boardbox': 24}}


def drop_pivot_cubes(ccs, base, log):
    rules = DROP_PIVOT_CUBE.get(base, {})
    n = 0
    for c in ccs.models():
        if c.name not in rules:
            continue
        cnt = rules[c.name]
        me = ccslib.parse_model(ccs, c)['meshes'][0]
        v = ccslib.verts(ccs, me)[:cnt]
        uvs = {bytes(ccs.data[me.uv_off + k * 4:me.uv_off + k * 4 + 4]) for k in range(cnt)}
        if me.count < cnt or len(uvs) != 1 or max(abs(x) for p in v for x in p) > 200:
            raise ValueError(f'{c.name}: the first {cnt} vertices are not the pivot cube')
        for k in range(cnt):
            struct.pack_into('<hhh', ccs.data, me.pos_off + k * 6, 0, 0, 0)
        log(f'    {c.name}: pivot cube removed ({cnt} vertices)')
        n += 1
    return n


def in_scope(name, base):
    return SCOPE.get(name, base) == base
ANIM_FACTOR = 4 / 3
# pieces anchored to a side of the screen (same size): X position moved by the difference between the 16:9 and
# 4:3 half widths (256 -> 341.3 units), away from the center. OPTION: Hokage monument picture (bottom right).
EDGE_SHIFT = 256 * 4 / 3 - 256
# telas de loading: centro do grupo do canto (x ~160) levado a x 4/3
LOADING_SHIFT = 160 * (4 / 3 - 1)
# object -> extra shift: the 4:3 layout left a small gap (the monument picture stopped 6 units short of the edge)
ANIM_EDGE = {'OBJ_op_face': 10.0, 'OBJ_thunder': 0.0, 'OBJ_wind': 0.0}
# MODENAME/MODE1CMN: os dois paineis (+-156, encostados nas bordas do 4:3) vao para as bordas do 16:9; um pouco menos
# que EDGE_SHIFT porque no pulso de escala 1.2 o painel passaria da borda
ANIM_EDGE['OBJ_mn_panel'] = -7.0
SCOPE['OBJ_mn_panel'] = 'MODENAME/MODE1CMN'
# ENDDEMO: estatuas do fundo (verde a esquerda, laranja a direita) vao para as bordas do 16:9
SCOPE.update({'OBJ_thunder': '3EYE/ENDDEMO', 'OBJ_wind': '3EYE/ENDDEMO'})
# ADVGAUGE, resultado da luta do RPG (ANM_adv_resulta, TEX_adv_result): nuvens de canto (kaze01 em cima a direita,
# kaze02 embaixo a esquerda) com a borda reta na borda do 4:3 vao para as bordas do 16:9
ANIM_EDGE.update({'OBJ_kaze01': 0.0, 'OBJ_kaze02': 0.0})
SCOPE.update({'OBJ_kaze01': 'ADV/ADVGAUGE', 'OBJ_kaze02': 'ADV/ADVGAUGE'})


# CMN/GAUGE ANM_xback01 (fundo das telas Clear Conditions / Retry? do RPG: creme + sol + pedra dos Hokage): a pedra
# (OBJ_xb_face, embaixo a direita) termina reta na borda do 4:3; vai para a borda do 16:9
ANIM_EDGE['OBJ_xb_face'] = 0.0
SCOPE['OBJ_xb_face'] = 'CMN/GAUGE'


def loading_shift_offsets(ccs):
    """X offsets of the loading animation roots: the first object of each clump (the hierarchy is in the clumps; the
    object chunk parse skips some after a resync) and animated names outside every clump (loose copies like fire02..11).
    Roots at x 0 with no position in the animation stay where they are."""
    d = ccs.data
    u32 = lambda o: struct.unpack_from('<I', d, o)[0]
    nm = lambda i: ccs.names[i][0] if i < len(ccs.names) else ''
    roots, in_clump, animated = set(), set(), set()
    for c in ccs.chunks:
        if c.type == ccslib.T_CLUMP:
            n = u32(c.off + 4)
            names = [nm(u32(c.off + 8 + 4 * j)) for j in range(n)]
            if names:
                roots.add(names[0])
            in_clump |= set(names)
        elif c.type == 0x0700:
            for t, q, _ in ccslib.anim_subchunks(ccs, c):
                if t == 0x0102 and u32(q + 4) & 7 in (1, 2) or t == 0x0101:
                    animated.add(nm(u32(q)))
    roots |= animated - in_clump
    out = []
    for name in sorted(roots - {''}):
        offs = ccslib.object_position_x_offsets(ccs, {name})
        if name not in animated and all(struct.unpack_from('<f', d, o)[0] == 0.0 for o in offs):
            continue
        out += offs
    return out


MAX_VERTS, MIN_WIDTH, MIN_ASPECT, MAX_ASPECT = 8, 480, 1.15, 1.7


def is_background(model, verts):
    if len(verts) > MAX_VERTS:
        return False
    ys = {p[1] for p in verts}
    if len(ys) != 1:
        return False
    xs = [p[0] for p in verts]
    zs = [p[2] for p in verts]
    w = (max(xs) - min(xs)) * model['scale'] / 4096
    h = (max(zs) - min(zs)) * model['scale'] / 4096
    return h > 0 and w >= MIN_WIDTH and MIN_ASPECT <= w / h <= MAX_ASPECT


def widen_edge(ccs, c, m, log):
    unit = m['scale'] / 4096           # raw vertex -> world units
    base = ccslib.model_world_x(ccs, c)
    moved = 0
    for me in m['meshes']:
        for k, (x, y, z) in enumerate(ccslib.verts(ccs, me)):
            wx = base + x * unit
            if abs(wx) >= EDGE_MIN:
                nx = round((wx * EDGE_FACTOR - base) / unit)
                struct.pack_into('<h', ccs.data, me.pos_off + k * 6, nx)
                moved += 1
    log(f'    {c.name} edge: {moved} vertices at |x| >= {EDGE_MIN} (world x0 {base:.1f}) * {EDGE_FACTOR}')
    return 1 if moved else 0


# ADV/ADVMAP (Entire Map): the paper is one quad that ends at the 4:3 edge, without an outline there.  In 16:9 the map
# stays as it is, centred (the scene's camera moves), and a black line closes its right end.  The file must keep its size
# (make_wide_patch.py): the room comes from one quad of the caps of the roll, which are above and below the screen.
PAPER, OUTLINE, ROLL, ROLL_CAP = 'MDL_maki_02', 2.5, 'MDL_maki_01', 215.0
MAP_CAMERA, MAP_CAMERA_X = 'ANM_advmap_ca', -28.3      # half of what the left margin has more than the right one
VERTEX = (6, 4, 4, 4)           # position, normal + strip flag, colour, uv


def mesh_arrays(data, me):
    out, p = [], me.pos_off
    for size in VERTEX:
        out.append([bytes(data[p + size * i:p + size * (i + 1)]) for i in range(me.count)])
        p += size * me.count
    return out, p


def centre_map(data, log):
    ccs = ccslib.CCS(data)
    models = {c.name: c for c in ccs.models()}
    size = len(data)

    def rebuild(c, change):
        m = ccslib.parse_model(ccs, c)
        me = m['meshes'][0]
        assert len(m['meshes']) == 1 and me.count % 4 == 0, c.name
        arrays, end = mesh_arrays(data, me)
        assert end == m['end'] == c.off + c.size, c.name
        change(arrays, m['scale'] / 4096)
        assert len(arrays[0]) % 4 == 0
        new = b''.join(b''.join(a) for a in arrays)
        struct.pack_into('<I', data, me.pos_off - 4, len(arrays[0]))
        struct.pack_into('<I', data, c.off - 4, (me.pos_off - c.off + len(new)) // 4)
        data[me.pos_off:end] = new

    def add_outline(arrays, unit):
        pos, uv = ([struct.unpack(f, v) for v in arrays[i]] for i, f in ((0, '<hhh'), (3, '<hh')))
        assert len(pos) == 4 and pos[0][0] == pos[1][0] < pos[2][0] == pos[3][0]
        dx, black = round(OUTLINE / unit), max(v for u, v in uv)        # the texture's last rows are the black outline
        # corners in the order of the first quad: its right side, then the new end
        arrays[0] += [arrays[0][2], arrays[0][3]] + [struct.pack('<hhh', pos[i][0] + dx, *pos[i][1:]) for i in (2, 3)]
        arrays[1] += arrays[1][:4]
        arrays[2] += [arrays[2][i] for i in (2, 3, 2, 3)]
        arrays[3] += [struct.pack('<hh', 128, black)] * 4
        log(f'    {PAPER}: outline {dx} wide at the right end {pos[2][0]}')

    def drop_cap(arrays, unit):
        for i in range(len(arrays[0]) - 3):
            flags = [v[3] for v in arrays[1][i:i + 4]]
            after = arrays[1][i + 4][3] if i + 4 < len(arrays[1]) else 1
            z = [struct.unpack('<hhh', v)[2] * unit for v in arrays[0][i:i + 4]]
            if flags[0] and flags[1] and not flags[2] and not flags[3] and after and (min(z) > ROLL_CAP or max(z) < -ROLL_CAP):
                for a in arrays:
                    del a[i:i + 4]
                log(f'    {ROLL}: quad {i} at z {z[0]:.0f} taken out')
                return
        raise ValueError('no quad off the screen')

    cam = next(c for c in ccs.chunks if c.name == MAP_CAMERA)
    keys = [q for kind, q, _ in ccslib.anim_subchunks(ccs, cam) if kind == 0x0503]
    for q in keys:
        assert struct.unpack_from('<f', data, q + 8)[0] == 0.0, MAP_CAMERA
        struct.pack_into('<f', data, q + 8, MAP_CAMERA_X)
    log(f'    {MAP_CAMERA}: x {MAP_CAMERA_X} in {len(keys)} keys')

    order = sorted(((models[PAPER], add_outline), (models[ROLL], drop_cap)), key=lambda e: -e[0].off)
    for c, change in order:     # the last one in the file first: the offsets of the other stay good
        rebuild(c, change)
    assert len(data) == size
    ccslib.CCS(data)
    return 1


def widen(data, factor, log, base=''):
    if base == 'ADV/ADVMAP':
        return centre_map(data, log)
    ccs = ccslib.CCS(data)
    changed = drop_pivot_cubes(ccs, base, log)
    for c in ccs.models():
        if c.name in SKIP:
            continue
        m = ccslib.parse_model(ccs, c)
        if c.name in EDGE:
            changed += widen_edge(ccs, c, m, log)
            continue
        for shifts, sign in ((TAIL_SHIFT, 1), (HEAD_SHIFT, -1)):
            if c.name in shifts and in_scope(c.name, base):
                d = round(EDGE_SHIFT * 4096 / m['scale'])
                lim = shifts[c.name]
                for i, me in enumerate(m['meshes']):
                    v = ccslib.verts(ccs, me)
                    n = 0
                    for k, (x, y, z) in enumerate(v):
                        if x * sign >= lim * sign:
                            struct.pack_into('<h', data, me.pos_off + k * 6, x + d * sign)
                            n += 1
                    log(f'    {c.name} mesh{i} {n}/{len(v)}v x {">=" if sign > 0 else "<="} {lim} {"+" if sign > 0 else "-"} {d}')
                changed += 1
                break
        if (c.name in TAIL_SHIFT or c.name in HEAD_SHIFT) and in_scope(c.name, base):
            continue
        for i, me in enumerate(m['meshes']):
            v = ccslib.verts(ccs, me)
            if c.name in CORNERS_AT:
                unit = m['scale'] / 4096
                n = 0
                for k, (x, y, z) in enumerate(v):
                    if abs(abs(x * unit) - CORNERS_AT[c.name]) < 1.0:
                        struct.pack_into('<h', data, me.pos_off + k * 6, round(x * factor))
                        n += 1
                if n:  # sem cantos nessa medida (ENDDEMO tem outro MDL_haikei): segue as outras regras
                    log(f'    {c.name} mesh{i} {n} corner vertices at |x|={CORNERS_AT[c.name]} * {factor}')
                    changed += 1
                    continue
            if c.name in FORCE_BOTH:
                for k, (x, y, z) in enumerate(v):
                    struct.pack_into('<hh', data, me.pos_off + k * 6, round(x * factor), round(y * factor))
                log(f'    {c.name} mesh{i} {len(v)}v x,y * {factor}')
                changed += 1
                continue
            if c.name in FILE_FORCE.get(base, {}):
                f = FILE_FORCE[base][c.name]
            elif c.name in FORCE and in_scope(c.name, base):
                f = FORCE[c.name] or factor
            elif is_background(m, v):
                f = factor
            else:
                continue
            plane = PLANE_ONLY.get(c.name)
            for k, (x, y, z) in enumerate(v):
                if plane is not None and y != plane:
                    continue
                nx = round(x * f)
                if not -32768 <= nx <= 32767:
                    raise ValueError(f'{c.name}: x {x}*{f} overflows int16')
                struct.pack_into('<h', data, me.pos_off + k * 6, nx)
            sel = [p for p in v if plane is None or p[1] == plane]
            xs = [p[0] for p in sel]
            log(f'    {c.name} mesh{i} {len(sel)}/{len(v)}v x {min(xs)}..{max(xs)} * {f}')
            changed += 1
    es = []
    for name, extra in ANIM_EDGE.items():
        if not in_scope(name, base):
            continue
        for o in ccslib.object_position_x_offsets(ccs, {name}):
            x = struct.unpack_from('<f', data, o)[0]
            d = EDGE_SHIFT + extra
            struct.pack_into('<f', data, o, x + (d if x >= 0 else -d))
            es.append(o)
    if es:
        log(f'    {len(es)} X positions moved to the 16:9 edge (+-{EDGE_SHIFT:.1f})')
        changed += 1
    if base in LOADING_FILES:
        # todos os objetos raiz (pose do clump e chaves) andam o mesmo: a composicao fica e o grupo (centro em x ~160)
        # vai para a mesma fracao da largura do 4:3 (x 4/3). A margem fisica do 4:3 (+85.3) deixava tudo colado na
        # borda (o sino do LOADING01 balancando, pecas que ja nascem na borda)
        ls = loading_shift_offsets(ccs)
        for o in ls:
            struct.pack_into('<f', data, o, struct.unpack_from('<f', data, o)[0] + LOADING_SHIFT)
        if ls:
            log(f'    {len(ls)} X positions of the loading animation + {LOADING_SHIFT:.1f}')
            changed += 1
    for name, dx in ANIM_OFFSET.get(base, {}).items():
        bind = set(ccslib.clump_position_x_offsets(ccs, {name}))
        ao = [o for o in ccslib.object_position_x_offsets(ccs, {name}) if o not in bind]
        for o in ao:
            struct.pack_into('<f', data, o, struct.unpack_from('<f', data, o)[0] + dx)
        if ao:
            log(f'    {name}: {len(ao)} animation X positions {dx:+.1f}')
            changed += 1
    for (name, y), dx in FIRST_KEY_OFFSET.get(base, {}).items():
        for o in ccslib.object_position_x_offsets(ccs, {name}):
            kx, ky = struct.unpack_from('<2f', data, o)
            if abs(ky - y) < .01:
                struct.pack_into('<f', data, o, kx + dx)
                log(f'    {name}: waiting position {kx:.1f} -> {kx + dx:.1f}')
                changed += 1
    xs = ccslib.object_position_x_offsets(ccs, {n for n in ANIM_ROOTS if in_scope(n, base)})
    for o in xs:
        struct.pack_into('<f', data, o, struct.unpack_from('<f', data, o)[0] * ANIM_FACTOR)
    if xs:
        log(f'    {len(xs)} X positions of animated pieces * {ANIM_FACTOR:.4f}')
        changed += 1
    return changed


# Ultimate Jutsu scenes: STR/<scene>E.CCS backgrounds found by ccs_ujbg.py
# (projection of every frame with the scene camera)
UJ_TABLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'uj_backgrounds.json')
# screen overlays (speed lines, rings, frames, flashes: planes facing the camera that reach both sides of the 4:3
# screen) found by ccs_ujoverlay.py: 4/3 along the screen-horizontal axis; they win over uj_backgrounds.json
UJ_OVERLAYS = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'uj_overlays.json')


def stretch_axis(ccs, c, mesh_index, axis, f, log):
    """Scale one in-plane axis ('both' = every non-flat axis) of a mesh around the
    model origin; the model scale is raised when int16 would overflow."""
    m = ccslib.parse_model(ccs, c)
    me = m['meshes'][mesh_index]
    v = ccslib.verts(ccs, me)
    flat = [j for j in range(3) if len({p[j] for p in v}) == 1]
    axes = [j for j in range(3) if j not in flat] if axis == 'both' else [axis]
    new = [[round(p[j] * (f if j in axes else 1)) for j in range(3)] for p in v]
    peak = max(abs(x) for p in new for x in p)
    if peak > 32767:
        raise ValueError(f'{c.name}: stretch {f} overflows int16 ({peak})')
    for k, p in enumerate(new):
        struct.pack_into('<hhh', ccs.data, me.pos_off + k * 6, *p)
    log(f'    {c.name} mesh{mesh_index} axis {"xyz"[axis] if axis != "both" else "both"} * {f}')


def widen_uj(data, entries, log):
    ccs = ccslib.CCS(data)
    models = {c.name: c for c in ccs.models()}
    n = 0
    for name, meshes in entries.items():
        if name not in models:
            log(f'    {name}: not in this file')
            continue
        for mi, (axis, f) in meshes.items():
            stretch_axis(ccs, models[name], int(mi), axis, f, log)
            n += 1
    return n


def variants(root, base):
    d, name = os.path.split(base)
    folder = os.path.join(root, d)
    out = []
    for fn in sorted(os.listdir(folder)):
        stem, ext = os.path.splitext(fn)
        if ext.upper() == '.CCS' and (stem.upper() == name or stem.upper().startswith(name + '_')):
            out.append(os.path.join(d, fn))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('rofs')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--factor', type=float, default=1.5)
    a = ap.parse_args()
    root = os.path.abspath(a.rofs)
    backup = os.path.join(os.path.dirname(root), 'ROFS_widescreen_backup')
    wide = os.path.join(os.path.dirname(root), 'ROFS_WIDE')
    total = 0
    for base in FILES:
        for rel in variants(root, base):
            src = os.path.join(root, rel)
            bak = os.path.join(backup, rel)
            if os.path.exists(bak) and not a.dry_run:
                shutil.copy2(bak, src)  # undo the old in-place patch
            data, gz = ccslib.load(bak if os.path.exists(bak) else src)
            print(f'{rel}{" (gz)" if gz else ""}')
            n = widen(data, a.factor, print, base)
            total += n
            dst = os.path.join(wide, rel)
            if a.dry_run:
                continue
            if not n:
                if os.path.exists(dst):
                    os.remove(dst)
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, 'wb') as fp:
                fp.write(gzip.compress(bytes(data)) if gz else bytes(data))
    uj = json.load(open(UJ_TABLE)) if os.path.exists(UJ_TABLE) else {}
    if os.path.exists(UJ_OVERLAYS):
        for scene, models in json.load(open(UJ_OVERLAYS)).items():
            for name, meshes in models.items():
                uj.setdefault(scene, {}).setdefault(name, {}).update(meshes)
    for scene, entries in sorted(uj.items()):
        for rel in variants(root, 'STR/' + scene):
            data, gz = ccslib.load(os.path.join(root, rel))
            print(rel)
            n = widen_uj(data, entries, print)
            total += n
            dst = os.path.join(wide, rel)
            if a.dry_run or not n:
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, 'wb') as fp:
                fp.write(gzip.compress(bytes(data)) if gz else bytes(data))
    print(f'{total} models {"would be " if a.dry_run else ""}changed -> {wide}')


if __name__ == '__main__':
    sys.exit(main())
