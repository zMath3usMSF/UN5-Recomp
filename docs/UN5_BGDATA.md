# BgData (`BIN_bgdata*`) - script de montagem dos mapas do UN5 / UN6

Levantado do executavel `SLES_556.05` (ELF principal + overlays `PRG/BTL.BIN` e
`PRG/ADV.BIN`, ambos carregados em `0x6C6D00`). Os nomes abaixo sao **propostos**:
o ELF nao tem simbolos. Enderecos `0x1xxxxx-0x5xxxxx` = ELF, `0x6Dxxxx-0x6Exxxx` =
overlay BTL (luta), `0x7Cxxxx-0x7Exxxx` = overlay ADV (aventura).

A tabela de opcodes deste arquivo e gerada de `ccs_lib/bgdataOps.py` do addon
(`python tools/gen_bgdata_doc.py`). "Confirmado" = o handler foi lido instrucao a
instrucao; o resto tem os campos tipados automaticamente (pelas chamadas de
`atoi`/`atof`/busca de chunk do criador e pelos valores dos 168 scripts do jogo).

## 1. Formato do chunk

O chunk e um `Binary` do CCS cujo nome contem `bgdata` (`BIN_bgdatas000`,
`BIN_pbgdatas000`...). Payload:

| Parte | Conteudo |
|---|---|
| `takaCreateBackGround\|<versao>\|<N>\|` | cabecalho ASCII. O jogo **nao confere** a assinatura: corta nos 3 primeiros `\|` e faz `atoi` do 3o campo |
| `N * 6` bytes | N descritores de 3 x `int16` LE: `a`, `b`, `c` |
| 2 bytes (`\|\|`) | pulados (`ptr + N*6 + 2`) |
| N campos terminados por `\|` | argumentos do comando, separados por `,` (Shift-JIS) |
| NULs | alinhamento em 4 bytes |

Descritor:

| Campo | Significado |
|---|---|
| `a` | **lista de atualizacao** (0..4): o objeto entra em `bg+0x74 + a*0x10`; `BgData_Update` percorre as 5 listas em ordem. Nos dados: 0 fundo, 1 chao, 2 objetos, 3 ambiente, 4 especiais |
| `b` | **opcode**: indice em `g_bgOpcodeTable` (`0x5B9BB0`, 129 ponteiros) |
| `c` | **camada de desenho** (0..11): `bg+0x44 + c*4`. Cada camada tem prioridade propria e um `BLT_` associado (opcode 31) |

Prioridade das camadas (tabela `0x5DD2E0`): `-5120, -2560, -2250, -1280, 5, 10, -5100, -2500, -2200, -1200, 8, 15`.

Cada campo de texto e copiado e as `,` viram NUL; o i-esimo argumento e lido por
`BgArg_Get(args, i)` (`0x185970`). Em argumentos de chunk, `"0"` significa "nenhum"
(comparado com a string em `0x611B20`). Dummies numerados usam
`sprintf("%s_a%d", base, i)` (`0x611B18`).

Unidades: posicoes e distancias em centimetros (o addon usa x0.01), angulos dos
dummies ja em radianos na memoria, velocidades **por quadro de logica**.

## 2. Carga e execucao

| Endereco | Nome proposto | O que faz |
|---|---|---|
| `0x6D4F50` (BTL) | `BtlStage_Create` | aloca o `BgData` (0x150 bytes) e chama `BgData_Load(bg, ccs, "BIN_bgdata")` |
| `0x6CE300` (ADV) | `AdvStage_Create` | idem no modo aventura; cita `"BIN_bgdatas600"` |
| `0x3BEE40` | `BgData_Load(bg, ccs, nome)` | `ccsFile_FindChunk(ccs, nome, 0)` e chama `BgData_Init` |
| `0x3BEEA0` | `BgData_Init(bg, ccs, chunk)` | guarda `ccs` em `+0x38` e o chunk em `+0x3C`; cria os gerentes de `+0xCC`, `+0xD0`, `+0x108`; `InitLayers` -> grava o global `g_bgData` (`0x617EDC`) -> `ParseScript` -> `RunCommands` -> `FreeCommands` |
| `0x3C01E0` | `BgData_InitLayers` | cria as 12 camadas (`+0x44`) e os 12 buffers de pacote (`+0x10C`) com as prioridades de `0x5DD2E0` |
| `0x3C06C0` | `BgData_ParseScript` | le o payload descrito acima e monta `bg+0xC4` = `BgCommand[N]`, `bg+0xC8` = N |
| `0x3C0AC0` | `BgData_RunCommands` | `for (i < N) g_bgOpcodeTable[cmd[i].opcode](bg, &cmd[i])` |
| `0x3C0A10` | `BgData_FreeCommands` | libera os textos e o vetor de comandos |
| `0x3BF210` | `BgData_Update` | para cada lista `a` (0..4): `obj->Update()`; depois os gerentes de `+0x108`, `+0xCC`, `+0xD0` (bits 1/2/4/8 de `bg+0` pausam cada grupo) |
| `0x3BF360` | `BgData_Draw` | aplica nevoa/luz do cenario, `renderer+0x138 = bg+0x30` (distancia de desenho); para cada camada `c` (0..11): liga o `BLT_`, `obj->Draw()` de quem tem `+0x18 != 0` |
| `0x3BFDC0` | `BgData_Destroy` | destroi os objetos das 5 listas e os gerentes |
| `0x3BF7B0` | `BgData_SetFog(bg, params)` | copia `{near, far, min, max, cor}` para `bg+0xD4..0xE4` |
| `0x3C0BA0` | `BgData_SetLens(bg, chunk)` | opcode 64 (`BIN_bglen*`) |
| `0x3C0B40` | `BgData_SetParts(bg, chunk)` | opcode 65 (`BIN_bgpart*`) |
| `0x3C0B70` | `BgData_AddLeafEmitter(bg, params)` | opcodes 26 / 108 (estrutura de 0x1F0 bytes) |
| `0x3C0BD0` | `BgData_AddBird(bg, bird)` | opcode 74 |

Estruturas:

```c
struct BgCommand {      /* 0x10, vetor em bg+0xC4 */
    int   updatePass;   /* a */
    int   opcode;       /* b */
    int   layer;        /* c */
    char *args;         /* texto com ',' trocadas por NUL (NULL se vazio) */
};

struct BgObject {       /* base de todos os objetos criados pelos opcodes */
    void **vtable;      /* +0x00 */
    BgData *bg;         /* +0x04 */
    int   updatePass;   /* +0x08 */
    int   opcode;       /* +0x0C */
    int   layer;        /* +0x10 */
    char *args;         /* +0x14 */
    int   drawEnabled;  /* +0x18 (1) */
    int   updateEnabled;/* +0x1C (1) */
    BgObject *next;     /* +0x20 lista de atualizacao */
    BgObject *prev;     /* +0x24 */
    /* +0x28: normalmente o ccModel* (0xB0 bytes) */
};
```

Metodos virtuais (a vtable base e `0x5EAA10`; a de aventura `0x609A10`):

| Offset | Nome proposto | Uso |
|---|---|---|
| `+0x08` | `Update()` | por quadro, pelas listas `a` |
| `+0x0C` | `Draw()` | por camada `c`; quase todos testam o frustum antes |
| `+0x14` | `Create()` | chamado pelo handler logo apos `BgObject_Init`; e quem le os argumentos |
| `+0x18` / `+0x1C` | `ShadowOff()` / `ShadowOn()` | mexem em `model->obj+0x3C` |
| `+0x20` | `UpdateMatrix()` | recalcula a matriz local->mundo |
| `+0x24` | `Destroy(flag)` | destrutor (`flag > 0` libera a memoria) |

Um handler tipico (`opcode 0`, `0x3A7D80`):

```c
void BgOp_Object(BgData *bg, BgCommand *cmd) {
    BgObjModel *o = new(0x2C);          /* 0x1176C0 */
    o->vtable = &BgObject_vtbl;  BgObject_ctor(o);   /* 0x3BECA0 */
    o->vtable = &BgObjModel_vtbl;       /* 0x5EAA40 */
    BgObject_Init(o, bg, cmd, 1);       /* 0x3BEBA0: copia a,b,c,args; 1 = entra na camada c */
    o->Create();                        /* 0x3A7930 */
}
```

Funcoes de apoio usadas pelos criadores:

| Endereco | Nome proposto | O que faz |
|---|---|---|
| `0x185970` | `BgArg_Get(args, n)` | n-esimo texto do campo |
| `0x177F78` / `0x177F90` / `0x172CC0` | `atof` / `atoi` / `dptofp` | conversoes |
| `0x1AC950` | `ccsFile_FindChunk(ccs, nome, quiet)` | chunk pelo nome (dummy: pos em `+0x10`, rot em `+0x20`) |
| `0x1ADED0` | `ccsFile_FindLoaded(arquivo)` | acha um `.ccs` ja carregado (`"stcmn.ccs"`, `"adveffect.ccs"`...) |
| `0x1176C0` / `0x1175A0` | `operator new` / `new[]` | |
| `0x1A0480` + `0x199F80` | `ccModel::ccModel` + `ccModel_SetObject(model, chunk, 0, 0)` | modelo de um `OBJ_` |
| `0x1BBB50` + `0x1BE060` | `ccAnmModel` (0x120 bytes) + `ccAnmModel_SetAnime(model, chunk, 0)` | modelo animado de um `ANM_` |
| `0x1A0320` | `ccCoord_Set(coord, pos, rot, scale)` | |
| `0x19FFD0` / `0x1A0070` | `ccCoord_SetPosRot(coord, pos, rot)` | |
| `0x194390` | `ccModel_Draw(model, 1.0f)` | |
| `0x195AA0` | `ccBbox_IsVisible(bbox, planes, camera, matrix)` | teste de frustum |
| `0x181020` / `0x1810D0` | `rand(n)` / `randf(x)` | fases iniciais aleatorias |
| `0x3BEBA0` | `BgObject_Init(obj, bg, cmd, addToLayer)` | |
| `0x3BECC0` | `BgObject_RemoveFromLayer(obj)` | |
| `0x7425A0` (ADV) | `Adv_MapFromBgName(nome)` | `"BIN_bgdatas006"` -> mapa de destino |
| `0x74C9B0` (ADV) | `Adv_GetPlayer()` | posicao em `+0x10` |

`BgData` (0x150 bytes), campos identificados: `+0x00` flags de pausa, `+0x30`
distancia de desenho (opcode 22), `+0x38` arquivo CCS, `+0x3C` chunk do script,
`+0x44` camadas[12], `+0x74` listas de atualizacao[5] `{primeiro, ultimo, total, -}`,
`+0xC4` comandos, `+0xC8` N, `+0xD4..0xE4` nevoa `{near, far, min, max, cor}`,
`+0x10C` buffers de pacote[12].

## 3. Tabela de opcodes

`uso` = quantas vezes aparece nos 168 scripts do jogo; `obj` = tamanho do objeto criado; `Create` e o metodo `+0x14` da classe (quem le os argumentos).

| b | Nome | Comportamento | Campos | Modulo | Handler | Create | obj | uso | OK |
|---|---|---|---|---|---|---|---|---|---|
| 0 | Object | PLACE | `model:obj, dummy:dmy, alpha:float, scale:float` | ELF | `0x3A7D80` | `0x3A7930` | 0x2C | 3764 | sim |
| 1 | ObjectB | PLACE | `model:obj, dummy:dmy, alpha:float, scale:float` | ELF | `0x3A8250` | `0x3A7F60` | 0x2C | 0 |  |
| 2 | AnimObject | ANIM | `anim:anm, dummy:dmy, alpha:float, scale:float, speed:float, start_frame:int` | ELF | `0x3A8840` | `0x3A8410` | 0x34 | 688 |  |
| 3 | Effect | PLACE | `model:eff, dummy:dmy, alpha:float, scale:float` | ELF | `0x3A8BC0` | `0x3A8990` | 0x2C | 128 |  |
| 4 | EffectB | PLACE | `model:eff, dummy:dmy, alpha:float, scale:float` | ELF | `0x3A8FD0` | `0x3A8DA0` | 0x30 | 76 |  |
| 5 | TreeClump | PLACE | `model:cmp, dummy:dmy, branch:obj, count:int, a4:str, a5:str, a6:float` | ELF | `0x3A94F0` | `0x3A9150` | 0x2C | 48 |  |
| 6 | Flag | FLAG | `texture:tex, dummy:dmy, mode:int, width:float, height:float, wind_a:float, wind_b:float, wind_c:int, wind_d:float, wind_e:float, segs_x:int, segs_y:int` | ELF | `0x3A9BD0` | `0x3A97B0` | 0xB0 | 67 | sim |
| 7 | Grass | INSTANCES | `model:obj, dummies:dmyN, count:int, a3:float, a4:int, a5:int, a6:float, a7:int, a8:int` | ELF | `0x3AA5C0` | `0x3AA230` | 0x60 | 215 |  |
| 8 | RotatingObject | ROTATE | `model:obj, dummy:dmy, alpha:float, start_deg:int, speed:float` | ELF | `0x3AAB30` | `0x3AA860` | 0x60 | 161 | sim |
| 9 | Nop9 | NOP | `-` | ELF | `0x3AAC00` | - | - | 0 | sim |
| 10 | Fog | FOG | `r:int, g:int, b:int, min:float, max:int, near:int, far:int` | ELF | `0x3AAC10` | - | - | 166 | sim |
| 11 | Bloom | LIGHT | `alpha:int, r:int, g:int, b:int, threshold:float, src_r:int, src_g:int, src_b:int, enable:int, blend:float` | ELF | `0x3AB090` | `0x3AADD0` | 0x30 | 167 | sim |
| 12 | Unk12 | GENERIC | `a0:float, a1:float, a2:float, a3:float, a4:float, a5:float, a6:float, a7:float, a8:float` | ELF | `0x3AB420` | `0x3AB190` | 0x54 | 1 |  |
| 13 | Nop13 | NOP | `-` | ELF | `0x3AB4E0` | - | - | 0 |  |
| 14 | Nop14 | NOP | `-` | ELF | `0x3AB4F0` | - | - | 0 |  |
| 15 | Nop15 | NOP | `-` | ELF | `0x3AB500` | - | - | 0 |  |
| 16 | Nop16 | NOP | `-` | ELF | `0x3AB510` | - | - | 0 |  |
| 17 | Unk17 | GENERIC | `a0:float, a1:float` | ELF | `0x3AB520` | - | - | 38 |  |
| 18 | LightAnim | LIGHT_ANIM | `anim:anm, r:int, g:int, b:int, light:lgt` | ELF | `0x3AB880` | `0x3AB5B0` | 0x40 | 167 | sim |
| 19 | Nop19 | NOP | `-` | ELF | `0x3AB940` | - | - | 0 |  |
| 20 | Nop20 | NOP | `-` | ELF | `0x3AB950` | - | - | 0 |  |
| 21 | Nop21 | NOP | `-` | ELF | `0x3AB960` | - | - | 0 |  |
| 22 | DrawDistance | FAR_CLIP | `distance:float` | ELF | `0x3AB970` | - | - | 102 | sim |
| 23 | SwayObject | SWAY | `model:obj, dummy:dmy, alpha:float, scale:float, speed_deg:float, amp_x:float, amp_z:float` | ELF | `0x3ABF80` | `0x3ABC50` | 0xC0 | 135 | sim |
| 24 | Op24 | GENERIC | `a0:str, a1:float, a2:float, a3:float, a4:float` | ELF | `0x3AC290` | `0x3AC080` | 0x30 | 0 |  |
| 25 | Op25 | GENERIC | `a0:str, a1:float, a2:float, a3:float, a4:float` | ELF | `0x3AC5A0` | `0x3AC390` | 0x30 | 0 |  |
| 26 | LeafEmitter | EMITTER | `model:cmp, dummy:dmy, range:float, scale:float, count_mul:float` | ELF | `0x3AC660` | - | - | 127 | sim |
| 27 | Op27 | GENERIC | `a0:str, a1:str, a2:float, a3:int, a4:int, a5:int, a6:int, a7:int, a8:float` | ELF | `0x3AD2E0` | `0x3ACE30` | 0x3C | 0 |  |
| 28 | Op28 | GENERIC | `a0:str, a1:str, a2:str, a3:str, a4:float, a5:float, a6:float, a7:int, a8:float, a9:float, a10:int, a11:int, a12:int, a13:int, a14:int` | ELF | `0x3ADB00` | `0x3AD500` | 0x70 | 0 |  |
| 29 | ScrollObject | UVSCROLL | `model:obj, dummy:dmy, alpha:float, scale:float, p4:float, p5:float, scroll_u:float, scroll_v:float` | ELF | `0x3AE3A0` | `0x3ADE80` | 0x40 | 176 |  |
| 30 | HangingPair | HANG | `model:obj, model_b:obj, dummy:dmy, offset_z:float, wind_mul:float, weight_a:float, weight_b:float, gust_speed:float` | ELF | `0x3AF4F0` | `0x3AEE30` | 0x150 | 18 | sim |
| 31 | LayerBlit | BLIT | `blit:blt` | ELF | `0x3AF5D0` | - | - | 419 | sim |
| 32 | Unk32 | GENERIC | `a0:int, a1:int` | ELF | `0x3AF750` | - | - | 10 |  |
| 33 | Op33 | GENERIC | `a0:int` | BTL | `0x6D7A60` | - | - | 37 |  |
| 34 | Op34 | GENERIC | `a0:int` | BTL | `0x6D7AD0` | - | - | 37 |  |
| 35 | Op35 | GENERIC | `a0:int, a1:str, a2:str, a3:str` | BTL | `0x6D7B40` | - | - | 37 |  |
| 36 | Op36 | GENERIC | `a0:int` | BTL | `0x6D7BB0` | - | - | 37 |  |
| 37 | Op37 | GENERIC | `a0:int` | BTL | `0x6D7C20` | - | - | 37 |  |
| 38 | Op38 | GENERIC | `a0:int` | BTL | `0x6D7C90` | - | - | 37 |  |
| 39 | Nop39 | NOP | `-` | BTL | `0x6DD300` | - | - | 0 |  |
| 40 | Op40 | GENERIC | `a0:obj, a1:dmy, a2:float, a3:dmy, a4:float` | BTL | `0x6DB350` | `0x6DAC20` | 0x60 | 11 |  |
| 41 | Op41 | GENERIC | `a0:anm, a1:int, a2:int, a3:dmy, a4:dmy, a5:int, a6:int, a7:obj, a8:int` | BTL | `0x6DA8C0` | `0x6DA860` | 0x1A0 | 96 |  |
| 42 | Nop42 | NOP | `-` | BTL | `0x6DABF0` | - | - | 0 |  |
| 43 | Op43 | GENERIC | `a0:dmy, a1:dmy, a2:tex` | BTL | `0x6DD240` | `0x6DBC60` | 0x100 | 7 |  |
| 44 | Nop44 | NOP | `-` | BTL | `0x6DD330` | - | - | 0 |  |
| 45 | SwingObject | SWING | `model:obj, dummy:dmy, speed:float, amp:float` | ELF | `0x3B4460` | `0x3B3CE0` | 0xA0 | 79 | sim |
| 46 | Nop46 | NOP | `-` | ELF | `0x3B4560` | - | - | 0 |  |
| 47 | Nop47 | NOP | `-` | BTL | `0x6D7A40` | - | - | 0 |  |
| 48 | Op48 | GENERIC | `a0:obj, a1:int, a2:dmy, a3:float, a4:float, a5:float, a6:float` | BTL | `0x6DDFA0` | `0x6DD360` | 0x80 | 11 |  |
| 49 | Nop49 | NOP | `-` | BTL | `0x6D7A50` | - | - | 0 |  |
| 50 | Op50 | GENERIC | `a0:anm, a1:int, a2:int, a3:dmy, a4:dmy, a5:float, a6:float, a7:obj, a8:int` | BTL | `0x6D8C00` | `0x6D87E0` | 0x190 | 100 |  |
| 51 | TransitionSphereLine | TRANS_SPHERE | `trigger:dmy, radius:float, dest:bin, stand:dmy, camera:dmy, line:dmyN` | ADV | `0x7C6800` | `0x7C6490` | 0x120 | 1 |  |
| 52 | TransitionQuad | TRANS_QUAD | `corner0:dmy, corner1:dmy, corner2:dmy, corner3:dmy, dest:bin, stand:dmy, camera:dmy, line:dmyN` | ADV | `0x7C6D70` | `0x7C69D0` | 0x150 | 71 | sim |
| 53 | TransitionSphere | TRANS_SPHERE | `trigger:dmy, radius:float, dest:bin, stand:dmy, camera:dmy, door:dmy, door_anim:anm, door_stand:dmy` | ADV | `0x7C7740` | `0x7C7370` | 0xC0 | 24 | sim |
| 54 | TransitionQuadDoor | TRANS_QUAD | `corner0:dmy, corner1:dmy, corner2:dmy, corner3:dmy, dest:bin, stand:dmy, camera:dmy, door:dmy, door_anim:anm, door_stand:dmy` | ADV | `0x7C7CB0` | `0x7C78F0` | 0xF0 | 1 |  |
| 55 | Op55 | GENERIC | `a0:anm, a1:int, a2:int, a3:int, a4:dmy, a5:dmy, a6:float, a7:float, a8:float, a9:obj, a10:int` | BTL | `0x6DEA50` | `0x6DE670` | 0x1A0 | 4 |  |
| 56 | Op56 | GENERIC | `a0:eff, a1:int, a2:float, a3:float, a4:float, a5:float, a6:float, a7:float, a8:int` | ELF | `0x3B0910` | `0x3B0210` | 0x50 | 1 |  |
| 57 | InstancedObject | INSTANCES | `model:obj, dummies:dmyN, count:int, hit:obj` | ELF | `0x3B10B0` | `0x3B0BA0` | 0x34 | 90 | sim |
| 58 | InstancedObjectB | INSTANCES | `model:obj, dummies:dmyN, count:int, hit:obj` | ELF | `0x3B1830` | `0x3B1320` | 0x34 | 0 |  |
| 59 | InstancedAnim | INSTANCES | `model:anm, dummies:dmyN, count:int, hit:obj, a4:int` | ELF | `0x3B2100` | `0x3B1B50` | 0x3C | 1 |  |
| 60 | InstancedObjectC | INSTANCES | `model:obj, dummies:dmyN, count:int, a3:str, a4:int, hit:obj` | ELF | `0x3B2960` | `0x3B23F0` | 0x38 | 0 |  |
| 61 | InstancedGrass | INSTANCES | `model:obj, dummies:dmyN, count:int, a3:int, a4:float, a5:int, a6:int, a7:float, a8:int, a9:int` | ELF | `0x3B31E0` | `0x3B2DC0` | 0x70 | 12 |  |
| 62 | LeafSway | PLACE | `model:obj, dummy:dmy, amp_x:float, amp_y:float, amp_z:float, speed_x:float, speed_y:float, speed_z:float, distance:float` | ELF | `0x3B3C20` | `0x3B3850` | 0x54 | 147 |  |
| 63 | Breakable | BREAKABLE | `model:obj, dummy:dmy, hit_dummy:dmy, radius:float, broken:obj, a5:int, a6:int, a7:int, a8:int` | ADV | `0x7C9750` | `0x7C9250` | 0x70 | 483 |  |
| 64 | LensRef | REF | `data:bin` | ELF | `0x3B4570` | - | - | 53 | sim |
| 65 | PartsRef | REF | `data:bin` | ELF | `0x3B45E0` | - | - | 19 |  |
| 66 | Op66 | GENERIC | `a0:obj, a1:dmy, a2:float, a3:float, a4:float, a5:float, a6:float, a7:float, a8:float, a9:float, a10:float, a11:float, a12:float` | ELF | `0x3B4E80` | `0x3B4650` | 0x70 | 10 |  |
| 67 | Op67 | GENERIC | `-` | ADV | `0x7CA120` | `0x7C9FD0` | 0x50 | 0 |  |
| 68 | Op68 | GENERIC | `a0:obj, a1:int, a2:int, a3:dmy, a4:tex, a5:dmy, a6:dmy, a7:float, a8:float` | BTL | `0x6E0930` | `0x6DF230` | 0xA0 | 1 |  |
| 69 | Op69 | GENERIC | `a0:str, a1:str, a2:float` | ADV | `0x7CAA00` | `0x7CA1E0` | 0xA0 | 0 |  |
| 70 | Op70 | GENERIC | `a0:str, a1:str, a2:str, a3:str, a4:str, a5:float, a6:float, a7:float, a8:str` | ADV | `0x7CC7C0` | `0x7CBF10` | 0x3C | 0 |  |
| 71 | Op71 | GENERIC | `a0:str, a1:str, a2:str, a3:str, a4:float, a5:int` | ADV | `0x7CCE70` | `0x7CC880` | 0x60 | 0 |  |
| 72 | Op72 | GENERIC | `a0:str, a1:str, a2:str, a3:str, a4:float, a5:str` | ADV | `0x7CD730` | `0x7CCF40` | 0x50 | 0 |  |
| 73 | BirdBtl | BIRD | `spawn:dmy, trigger:float, speed:float, ccs:ccs, anim_idle:anm, anim_fly:anm` | ELF | `0x3B4F50` | `0x3C27F0` | 0xA0 | 2 |  |
| 74 | Bird | BIRD | `spawn:dmy, trigger:float, speed:float, dest:dmy, ccs:ccs, anim_idle:anm, anim_fly:anm` | ADV | `0x7CDBC0` | `0x7CD7F0` | 0x40 | 10 | sim |
| 75 | BirdB | BIRD | `spawn:dmy, trigger:float, speed:float, dest:dmy, ccs:ccs, anim_idle:anm, anim_fly:anm` | BTL | `0x6E0DC0` | `0x6E09F0` | 0x50 | 56 |  |
| 76 | Nop76 | NOP | `-` | ADV | `0x7CDC80` | - | - | 0 |  |
| 77 | Op77 | GENERIC | `a0:obj, a1:dmy, a2:int, a3:int` | BTL | `0x6E1500` | `0x6E0EE0` | 0x34 | 1 |  |
| 78 | Op78 | GENERIC | `a0:anm, a1:int, a2:int, a3:dmy, a4:dmy, a5:float, a6:int, a7:obj, a8:str, a9:int` | BTL | `0x6E1920` | `0x6E18D0` | 0x1A0 | 19 |  |
| 79 | Op79 | GENERIC | `a0:obj, a1:dmy, a2:int, a3:dmy, a4:int, a5:float` | BTL | `0x6E1CB0` | `0x6E1AD0` | 0x70 | 4 |  |
| 80 | Op80 | GENERIC | `a0:anm, a1:int, a2:int, a3:dmy, a4:dmy, a5:int, a6:int, a7:obj, a8:int` | BTL | `0x6E22E0` | `0x6E2270` | 0x1B0 | 33 |  |
| 81 | Op81 | GENERIC | `a0:str, a1:int, a2:int, a3:str, a4:float, a5:str, a6:int, a7:float, a8:float` | BTL | `0x6E2D20` | `0x6E2610` | 0x240 | 0 |  |
| 82 | Op82 | GENERIC | `a0:obj, a1:obj, a2:dmy` | BTL | `0x6E3620` | `0x6E2DD0` | 0x70 | 1 |  |
| 83 | Op83 | GENERIC | `a0:int` | BTL | `0x6E3E20` | `0x6E36F0` | 0x3C | 1 |  |
| 84 | Op84 | GENERIC | `a0:int` | BTL | `0x6E5BA0` | `0x6E3F00` | 0x250 | 1 |  |
| 85 | Op85 | GENERIC | `a0:obj, a1:float, a2:float, a3:float, a4:float, a5:float, a6:float` | ELF | `0x3B5920` | `0x3B55B0` | 0x90 | 1 |  |
| 86 | Op86 | GENERIC | `a0:str, a1:float, a2:float, a3:float, a4:float, a5:float, a6:float` | ELF | `0x3B5DB0` | `0x3B5A80` | 0x90 | 0 |  |
| 87 | Op87 | GENERIC | `a0:str, a1:float, a2:float, a3:float, a4:float, a5:float, a6:float` | ELF | `0x3B6240` | `0x3B5E90` | 0x90 | 0 |  |
| 88 | Op88 | GENERIC | `a0:str, a1:float, a2:float, a3:float, a4:float, a5:float, a6:float` | ELF | `0x3B6D50` | `0x3B6A20` | 0x90 | 0 |  |
| 89 | ExtObject | PLACE | `model:obj, dummy:dmy, alpha:float, scale:float, ccs:ccs` | ELF | `0x3B7360` | `0x3B6F40` | 0x2C | 53 |  |
| 90 | ExtObjectB | PLACE | `model:obj, dummy:dmy, alpha:float, scale:float, ccs:ccs` | ELF | `0x3B7810` | `0x3B74F0` | 0x2C | 0 |  |
| 91 | ExtAnimObject | ANIM | `anim:anm, dummy:dmy, alpha:float, scale:float, speed:float, start_frame:int, ccs:ccs` | ELF | `0x3B8000` | `0x3B7B40` | 0x44 | 896 | sim |
| 92 | ExtEffect | PLACE | `model:eff, dummy:dmy, alpha:float, scale:float, ccs:ccs` | ELF | `0x3B84D0` | `0x3B8260` | 0x30 | 395 |  |
| 93 | Op93 | GENERIC | `a0:ccs, a1:obj, a2:int` | BTL | `0x6E7600` | `0x6E73F0` | 0x400 | 3 |  |
| 94 | Op94 | GENERIC | `a0:ccs, a1:obj, a2:int` | ADV | `0x7CE110` | `0x7CDC90` | 0x3F0 | 9 |  |
| 95 | Op95 | GENERIC | `a0:obj, a1:int, a2:dmy, a3:float, a4:float, a5:float, a6:float, a7:obj, a8:dmy` | BTL | `0x6E7CD0` | `0x6DD360` | 0xA0 | 1 |  |
| 96 | Op96 | GENERIC | `a0:int` | ELF | `0x3B9920` | `0x3B94C0` | 0x300 | 2 |  |
| 97 | SavePoint | SAVE | `dummy:dmy` | ADV | `0x7D0950` | `0x7CFF80` | 0x4B0 | 13 | sim |
| 98 | Op98 | GENERIC | `a0:str, a1:str, a2:str, a3:float, a4:str, a5:int` | ADV | `0x7D1A90` | `0x7D1690` | 0x90 | 0 |  |
| 99 | Op99 | GENERIC | `a0:str, a1:str, a2:float, a3:float, a4:float, a5:float` | ADV | `0x7D2260` | `0x7D1DC0` | 0x38 | 0 |  |
| 100 | InstancedLod | INSTANCES | `model:obj, dummies:dmyN, count:int, hit:obj, far:float, near:float` | ADV | `0x7D2C40` | `0x7D2660` | 0x34 | 5 |  |
| 101 | Nop101 | NOP | `-` | ADV | `0x7D2D10` | - | - | 0 |  |
| 102 | Op102 | GENERIC | `a0:anm, a1:int, a2:int, a3:dmy, a4:dmy, a5:int, a6:int, a7:obj, a8:int, a9:int` | BTL | `0x6D9E70` | `0x6D99F0` | 0x1A0 | 22 |  |
| 103 | Op103 | GENERIC | `a0:anm, a1:int, a2:int, a3:dmy, a4:dmy, a5:int, a6:float, a7:obj, a8:int` | BTL | `0x6E7220` | `0x6E6D00` | 0x350 | 6 |  |
| 104 | ExtBreakable | BREAKABLE | `model:obj, dummy:dmy, hit_dummy:dmy, radius:float, broken:obj, a5:int, a6:int, a7:int, a8:int, ccs:ccs` | ADV | `0x7C9D00` | `0x7C9890` | 0x70 | 116 |  |
| 105 | TransitionSphereDoor | TRANS_SPHERE | `trigger:dmy, radius:float, dest:bin, stand:dmy, camera:dmy, ccs:ccs, door:dmy, door_anim:anm, door_stand:dmy` | ADV | `0x7C81B0` | `0x7C7DC0` | 0xC0 | 39 |  |
| 106 | Op106 | GENERIC | `a0:str, a1:str, a2:str, a3:str, a4:str, a5:str, a6:str, a7:str, a8:str, a9:str, a10:str` | ADV | `0x7C8680` | `0x7C82A0` | 0xF0 | 0 |  |
| 107 | Op107 | GENERIC | `a0:anm, a1:dmy, a2:float, a3:dmy, a4:float, a5:float, a6:int` | BTL | `0x6DBB90` | `0x6DB420` | 0x70 | 3 |  |
| 108 | GlobalLeaves | EMITTER | `model:cmp, range:float, scale:float, count_mul:float, gravity_mul:float, wind_deg:float, wind_force:float, height:float` | ELF | `0x3ACBF0` | `0x3AC7F0` | 0x50 | 12 | sim |
| 109 | Op109 | GENERIC | `a0:obj, a1:int, a2:dmy, a3:float, a4:float, a5:float, a6:float` | ADV | `0x7D5DF0` | `0x7D5480` | 0x80 | 5 |  |
| 110 | Op110 | GENERIC | `a0:anm, a1:ccs, a2:anm, a3:anm, a4:dmy, a5:dmy, a6:float, a7:float, a8:float, a9:dmy, a10:anm, a11:tex, a12:float, a13:float, a14:float, a15:tex, a16:float, a17:float, a18:float` | ADV | `0x7D53C0` | `0x7D4010` | 0x70 | 3 |  |
| 111 | Op111 | GENERIC | `a0:obj, a1:dmy, a2:float, a3:float, a4:int, a5:int` | ELF | `0x3B9FD0` | `0x3B9B40` | 0x38 | 22 |  |
| 112 | Op112 | GENERIC | `a0:str, a1:str, a2:float, a3:float, a4:int, a5:int` | ELF | `0x3BA470` | `0x3BA140` | 0x38 | 0 |  |
| 113 | Op113 | GENERIC | `a0:str, a1:str, a2:float, a3:float, a4:int, a5:int` | ELF | `0x3BA950` | `0x3BA5E0` | 0x38 | 0 |  |
| 114 | Op114 | GENERIC | `a0:obj, a1:float, a2:float, a3:float, a4:float, a5:float, a6:float, a7:float, a8:float, a9:float, a10:float` | ELF | `0x3B6940` | `0x3B6320` | 0xA0 | 18 |  |
| 115 | ExtObjectLod | PLACE | `model:obj, dummy:dmy, alpha:float, scale:float, far:float, player_z_min:float, ccs:ccs` | ADV | `0x7D66A0` | `0x7D61D0` | 0x50 | 960 | sim |
| 116 | ExtInstancedLod | INSTANCES | `model:obj, dummies:dmyN, count:int, hit:obj, far:float, near:float, ccs:ccs` | ADV | `0x7D7170` | `0x7D6B80` | 0x34 | 45 |  |
| 117 | Op117 | GENERIC | `a0:anm, a1:anm, a2:anm, a3:anm, a4:dmy, a5:ccs, a6:dmy, a7:int, a8:int, a9:dmy, a10:dmy, a11:dmy` | ADV | `0x7D8290` | `0x7D7DC0` | 0x80 | 32 |  |
| 118 | Op118 | GENERIC | `a0:cmp, a1:float, a2:float, a3:float, a4:float, a5:float, a6:float, a7:int, a8:float, a9:float, a10:float` | ADV | `0x7D8820` | `0x7D8370` | 0x60 | 2 |  |
| 119 | Op119 | GENERIC | `a0:obj, a1:dmy, a2:float, a3:float` | ADV | `0x7D8E80` | `0x7D88D0` | 0x50 | 32 |  |
| 120 | Op120 | GENERIC | `a0:anm, a1:dmy, a2:float, a3:float, a4:float, a5:int` | ADV | `0x7D9560` | `0x7D8F40` | 0x60 | 8 |  |
| 121 | Op121 | GENERIC | `a0:ccs, a1:anm, a2:anm, a3:anm, a4:anm, a5:dmy, a6:dmy, a7:anm, a8:tex, a9:float, a10:float, a11:float, a12:tex, a13:float, a14:float, a15:float, a16:int` | ADV | `0x7DB6B0` | `0x7D9810` | 0xB0 | 26 |  |
| 122 | Op122 | GENERIC | `a0:anm, a1:ccs, a2:dmy, a3:obj, a4:dmy, a5:float, a6:float, a7:float, a8:float, a9:dmy, a10:float, a11:float, a12:float, a13:float, a14:anm` | ADV | `0x7DD4A0` | `0x7DBB00` | 0xF0 | 3 |  |
| 123 | Op123 | GENERIC | `a0:ccs, a1:obj, a2:dmy, a3:tex, a4:float, a5:float, a6:float` | ADV | `0x7DE350` | `0x7DD560` | 0x90 | 8 |  |
| 124 | Op124 | GENERIC | `a0:ccs, a1:obj, a2:dmy, a3:dmy, a4:float, a5:float` | ADV | `0x7DEF90` | `0x7DE5F0` | 0xF0 | 21 |  |
| 125 | Op125 | GENERIC | `a0:ccs, a1:anm, a2:int, a3:dmy, a4:int, a5:obj` | ADV | `0x7DFF40` | `0x7DF3A0` | 0xA0 | 9 |  |
| 126 | Op126 | GENERIC | `a0:ccs, a1:anm, a2:anm, a3:anm, a4:anm, a5:dmy, a6:dmy, a7:anm, a8:int, a9:tex, a10:float, a11:float, a12:float, a13:tex, a14:float, a15:float, a16:float, a17:int, a18:int` | ADV | `0x7E2330` | `0x7E01F0` | 0xB0 | 10 |  |
| 127 | ExtLayerBlit | BLIT | `ccs:ccs, blit:blt` | ELF | `0x3AF680` | - | - | 57 |  |
| 128 | Op128 | GENERIC | `a0:ccs, a1:anm, a2:anm, a3:dmy, a4:int, a5:float` | ADV | `0x7E2BD0` | `0x7E2420` | 0x60 | 1 |  |

Tipos de campo: `obj anm cmp eff tex blt bin lgt` = nome de chunk com esse prefixo; `dmy` = dummy; `dmyN` = base de dummies numerados (`_a0`, `_a1`...); `ccs` = nome de arquivo; `int`, `float`, `str`.

### Notas e exemplos

- **0 Object** - Modelo estatico. dummy='0' = origem. alpha -> ccModel+0x88, scale uniforme. Ex.: `OBJ_b000bac_000_,0,1,1`
- **1 ObjectB** - Igual ao 0 com outra classe (vtable 0x5EA9E0); diferenca de desenho ainda nao lida.
- **2 AnimObject** - Clump animado do proprio CCS. start_frame=-1 sorteia. Ex.: `ANM_e400efe00,DMY_efe_dmy01_a0,1,1.2,1,-1`
- **3 Effect** - EFF_ no dummy. Ex.: `EFF_efe_020_,DMY_efe_dmy00_a0,0.3,1`
- **4 EffectB** - Variante do 3. Ex.: `EFF_efe_020_,DMY_efe_dmy00_a0,0.3,1`
- **5 TreeClump** - Arvore em clump (CMP_ki) com galhos OBJ_eda. Ex.: `CMP_ki_000_,DMY_dummy_ki00,OBJ_eda_000,26,0,0,1`
- **6 Flag** - Pano simulado (0x3C4460 / 0x3C29E0) texturizado com TEX_: grade de segs_x x segs_y pontos no plano XZ do dummy, centrada nele, com width x height cm (simulada 4x maior e desenhada a 1/4). mode = bordas presas: 1 esquerda, 2 direita, 4 topo, 8 base. Ex.: `TEX_s000art96,DMY_hata_dmy00,5,65,170,400,-100,0.0015,1000,50,6,4`
- **7 Grass** - Capim: instancias em '<dummy>_a<i>' com balanco. Ex.: `OBJ_kusa_002,DMY_ku02_dmy,3,90,50,160,0.60,80,2`
- **8 RotatingObject** - Gira em Z: angulo inicial em graus (-1 = aleatorio), speed em rad/quadro. So atualiza quando esta na tela. Ex.: `OBJ_cld_000_,0,1.0,-1.0,0.0005`
- **9 Nop9** - Funcao vazia.
- **10 Fog** - Nevoa: cor 0-255, near/far em cm; min/max = limites da intensidade. Grava em bg+0xD4..0xE4 (0x3BF7B0). Ex.: `158,175,190,5,23,4300,11000`
- **11 Bloom** - Filtro de brilho (bloom) da tela, NAO e luz: cria o objeto 0xA0 (0x1CD7B0) desenhado por 0x1CDAC0 - reduz a tela (256/128/64), soma 255*threshold ao brilho (negativo = so o que e claro passa) e compoe de volta. alpha/r/g/b = cor e forca da composicao (+0x84), src_* = segunda cor (+0x8C, papel exato nao tracado), enable -> +0x81, blend != 0 troca o modo de mistura final (+0x90). Padrao do objeto: 0xA0808080, threshold -0.1. Ex.: `15,210,230,180,0.20,140,108,110,1,0`
- **12 Unk12** - 9 floats (0,0,0,1,1,1,0,0,0). Ex.: `0,0,0,1,1,1,0,0,0`
- **17 Unk17** - So nos estagios de luta (2 floats, ex. 0.30,0.30). Ex.: `0.30,0.30`
- **18 LightAnim** - Animacao de luz: cor/255 vira a ambiente do grupo de luz; LGT_ e a luz dentro do ANM (tipo 6). Ex.: `ANM_b000stalig,255,255,255,LGT_dis_b000`
- **22 DrawDistance** - bg+0x30 -> renderer+0x138 durante o desenho do cenario (corte por distancia, cm). Ex.: `3000`
- **23 SwayObject** - Balanco (noren/cortina): fase em graus += speed por quadro (fase inicial aleatoria); rot.x = amp_x*sin, rot.z = amp_z*sin (rad). Ex.: `OBJ_nor_000_,DMY_nor_dmy00,1.0,1.0,5.0,0.1,0.0`
- **26 LeafEmitter** - Emissor de folhas no dummy: molde 0x5DC950 (0x1F0 bytes) com range -> +0x08 (raio, cm), scale -> +0xF4 (escala uniforme do gerador, 0x3561C0), count_mul multiplica +0x18 (taxa 0.5). 2 forcas no molde (gravidade -7). Ex.: `CMP_efe_000,DMY_ha_dmy_00,350,3.0,4`
- **29 ScrollObject** - Objeto com UV rolando (rio). Ex.: `OBJ_riv_000_,0,0.4,1,1,1,0.010,-0.006`
- **30 HangingPair** - Duas pecas penduradas (a no dummy, b deslocada offset_z cm). Inclinacao = direcao do vento * max(vento, 0.2) * wind_mul * (100 / weight) * |sin(fase)|: weight_a/weight_b sao os 'pesos' de cada peca (maior = balanca menos). Rajadas: 6% de chance por quadro de comecar uma de 5..29 quadros, em que a fase sobe gust_speed rad/quadro ate pi/2; fora dela a fase cai 4% por quadro. Ex.: `OBJ_gim_002_a,OBJ_gim_002_b,DMY_gim02_dmy00,-40,0.5,500,200,1`
- **31 LayerBlit** - Associa o BLT_ (grupo de texturas) a camada c: layer[c]+8. Ex.: `BLT_b000bac`
- **32 Unk32** Ex.: `2,65280`
- **33 Op33** Ex.: `-1`
- **34 Op34** Ex.: `-1`
- **35 Op35** Ex.: `2`
- **36 Op36** Ex.: `2`
- **37 Op37** Ex.: `1`
- **38 Op38** Ex.: `1`
- **40 Op40** Ex.: `OBJ_obj_040_,DMY_s01has01,1,DMY_s01has00,200`
- **41 Op41** Ex.: `ANM_anm_doll,3,1,DMY_dd_010,DMY_s02doll00_hit,1,100,OBJ_doll_bre_000,4`
- **43 Op43** Ex.: `DMY_dummy_010,DMY_dummy_020,TEX_s19obj40`
- **45 SwingObject** - Pendulo: fase += speed (rad/quadro, fase inicial aleatoria); rotY local = amp*sin(fase). Ex.: `OBJ_art_050_,DMY_art_dmy00,0.1,0.05`
- **48 Op48** Ex.: `OBJ_obj_170,3,DMY_bnc_000,1,1,250,100`
- **50 Op50** Ex.: `ANM_s01gim070,2,1,DMY_pg_170,DMY_s01gim170_hit,1,100,OBJ_bre_040,4`
- **51 TransitionSphereLine** - Troca de mapa por esfera, com caminho '<line>_a<i>'. Ex.: `DMY_change20,380,BIN_bgdatas007,DMY_stand_s007,DMY_camera_s007,DMY_lin20`
- **52 TransitionQuad** - Troca de mapa: jogador dentro do quadrilatero dos 4 dummies. dest = BIN_bgdata do destino; stand/camera = rotacao do jogador/camera; line = ate 8 pontos '<line>_a<i>'. Ex.: `DMY_change10,DMY_change11,DMY_change12,DMY_change13,BIN_bgdatas006,DMY_stand_s006,DMY_camera_s006,DMY_lin01`
- **53 TransitionSphere** - Troca de mapa por distancia ao dummy (raio em cm). door != '0' cria a porta animada. Ex.: `DMY_change00,380,BIN_bgdatas001,DMY_stand_s001,DMY_camera_s001,0`
- **54 TransitionQuadDoor** - Quadrilatero com porta opcional. Ex.: `DMY_change00,DMY_change01,DMY_change02,DMY_change03,BIN_bgdatas000,DMY_stand_s000,DMY_camera_s000,0`
- **55 Op55** Ex.: `ANM_s04gim11,4,3,1,DMY_pg_110,DMY_s04gim11_hit,1,200,400,OBJ_bre_000,4`
- **56 Op56** Ex.: `EFF_efe_150_,0,50,2500,200,2.5,0.05,0,1`
- **57 InstancedObject** - Clona o modelo em count dummies '<dummy>_a<i>' (sprintf '%s_a%d'). hit != '0' cria um modelo de colisao por instancia. Ex.: `OBJ_ki_100_,DMY_ki100_dmy,2,0`
- **58 InstancedObjectB** - Variante do 57.
- **59 InstancedAnim** - Como o 57 com ANM_. Ex.: `ANM_s16efe02,DMY_dammy_000,16,0`
- **61 InstancedGrass** - Capim instanciado. Ex.: `OBJ_kusa_000,DMY_ku00_dmy,6,3,90,50,160,0.60,80,2`
- **62 LeafSway** - Copa de arvore balancando. Ex.: `OBJ_ha_100_,DMY_ki100_dmy_a0,30,30,20,0.005,0.004,0.003,1000`
- **63 Breakable** - Objeto quebravel do modo aventura. Ex.: `OBJ_gim_000_,DMY_bre00_dmy00,DMY_bre00_dmy00,150,OBJ_bre_000,4,1,4,0`
- **64 LensRef** - BIN_bglen* (lens flare): 0x3C0BA0(bg, chunk). Ex.: `BIN_bglene100`
- **65 PartsRef** - BIN_bgpart*: 0x3C0B40(bg, chunk). Ex.: `BIN_bgparts001`
- **66 Op66** Ex.: `OBJ_moo_001_,0,1,0.08,0.2,0,0,0,0,25,0.004,30,150`
- **68 Op68** Ex.: `OBJ_gim02,17,0,DMY_hasi,TEX_s10obj22,DMY_hasira_a,DMY_hasira_b,120,180`
- **73 BirdBtl** - Passaros (luta), sem dummy de destino. Ex.: `DMY_bird00,3000,30,s02.ccs,ANM_s02bird00_a0,ANM_s02bird00_a1`
- **74 Bird** - Passaro parado em spawn (idle); voa ate dest (fly). Classe 0x5EAAD0 (0x3C1EA0). Ex.: `DMY_bird_dmy00,300,15,DMY_bird_dmy100,stcmn.ccs,ANM_stbird20_n0,ANM_stbird20_n1`
- **75 BirdB** - Variante do 74 no overlay de luta. Ex.: `DMY_tori00_0,300,20,DMY_tori00_1,s01.ccs,ANM_s01efe00_a0,ANM_s01efe00_a1`
- **77 Op77** Ex.: `OBJ_kusa_000,DMY_kusa_010,5,80`
- **78 Op78** Ex.: `ANM_s01gim050,3,3,DMY_pg_130,DMY_s01gim130_hit,1,100,OBJ_bre_050,4,-1`
- **79 Op79** Ex.: `OBJ_efe_040_,DMY_has2_000,1,DMY_has2_000,700,0.8`
- **80 Op80** Ex.: `ANM_s02gim02,3,2,DMY_pg_020,DMY_s02gim20_hit,1,100,OBJ_bre_020,4`
- **82 Op82** Ex.: `OBJ_obj_010_,OBJ_obj_011_,DMY_fune_dummy`
- **83 Op83** Ex.: `-1`
- **84 Op84** Ex.: `-1`
- **85 Op85** Ex.: `OBJ_efe_100_,1,0.1,1,0,0,0.0025`
- **89 ExtObject** - Objeto de outro CCS ja carregado. Ex.: `OBJ_maptip_002_,DMY_tip002_dmy00,1,1,maptip.ccs`
- **91 ExtAnimObject** - ANM_ de outro CCS (0x1ADED0 procura o arquivo carregado). start_frame=-1 sorteia. Sem o arquivo o objeto se destroi. Ex.: `ANM_stadvline_n0,DMY_dolin00_a0,1,1,1,1,adveffect.ccs`
- **92 ExtEffect** Ex.: `EFF_efe_011_,DMY_efe_dmy00_a0,0.4,1,maptip.ccs`
- **93 Op93** Ex.: `s12.ccs,OBJ_s12efe05,2`
- **94 Op94** Ex.: `stcmn.ccs,OBJ_stfootprint00_,2`
- **95 Op95** Ex.: `OBJ_obj_120,3,DMY_dummy_010,1,1,300,200,OBJ_obj_121,DMY_ki_dummy`
- **96 Op96** Ex.: `-1`
- **97 SavePoint** - Ponto de save: 4 animacoes de 'advgauge' (ANM_advsave_dodai/a_ef/b_ef/c_ef) no dummy. Ex.: `DMY_save00`
- **100 InstancedLod** - 57 com distancias de corte. Ex.: `OBJ_ki_010_,DMY_ki10_dmy,5,0,20000,-500`
- **102 Op102** Ex.: `ANM_s01gim030,2,1,DMY_pg_020,DMY_s01gim020_hit,1,150,OBJ_bre_030,4,-1`
- **103 Op103** Ex.: `ANM_s21gim41,2,1,DMY_pg_040,DMY_s21gim04_hit,5,150,OBJ_bre_010,4`
- **104 ExtBreakable** Ex.: `OBJ_gim_010_,DMY_bre10_dmy00,DMY_bre10_dmy00,150,OBJ_bre_010,4,1,4,0,maptip.ccs`
- **105 TransitionSphereDoor** Ex.: `DMY_change00,300,BIN_bgdatas700,DMY_stand_s700,DMY_camera_s700,maptip.ccs,DMY_do_dmy000,ANM_maptipgim000,DMY_char_dmy000`
- **107 Op107** Ex.: `ANM_s04efe10,DMY_s04has00a,1,DMY_s04has00b,0,0.9,1`
- **108 GlobalLeaves** - Folhas caindo em volta da CAMERA (o emissor segue a posicao da camera + height cm no eixo Z do jogo a cada quadro, 0x3ACB60). Molde 0x5DCB40: range -> +0x08, scale -> +0xF4 (escala uniforme), count_mul multiplica +0x18, gravity_mul multiplica a gravidade (+0x78 = -7), vento = RotZ(wind_deg) * (0,-1,0) * wind_force em +0x90 (3a forca). Ex.: `CMP_efe_000,350,1,25,0.2,100,0,200`
- **109 Op109** Ex.: `OBJ_ha_000,3,DMY_ha_dmy00,1,1,220,150`
- **110 Op110** Ex.: `ANM_maptipgim080_n1,maptip.ccs,ANM_maptipgim070_a0,ANM_maptipgim070_a1,DMY_gon00_dmy,DMY_gon00_dmy,30,500,150,DMY_lever070_dmy00,ANM_s806camera01,TEX_stmap02,0.4,-52.5,-11,TEX_0,0.4,-52.5,-11`
- **111 Op111** Ex.: `OBJ_flo_100_,0,0.7,1,11,16`
- **114 Op114** Ex.: `OBJ_riv_100_,0,0.5,1,0,0,0,-1,-1,0.003,-0.005`
- **115 ExtObjectLod** - Objeto de outro .ccs (carregado por 0x1ADF30) com corte: aparece quando o jogador esta a ate `far` cm e com Z >= player_z_min; alpha sobe/desce 0.1 por quadro. A colisao do objeto liga a menos de 2000 cm. Ex.: `OBJ_maptip_004_,DMY_tip004_dmy00,1,1,12000,-1000,maptip.ccs`
- **116 ExtInstancedLod** Ex.: `OBJ_gim_100_,DMY_gim100_dmy00,6,OBJ_gim_100_,8000,-1000,maptip.ccs`
- **117 Op117** Ex.: `ANM_maptipgim050_n1,ANM_maptipgim050_n2,ANM_maptipgim050_n3,ANM_maptipgim050_n4,DMY_gim05_dmy00,maptip.ccs,DMY_gim05_dmy00,700,7,DMY_gim_cam00,DMY_gim_dmy00,DMY_gim_com00`
- **118 Op118** Ex.: `CMP_efe_001,1000,7,9,5,2,1,1,350,500,100`
- **119 Op119** Ex.: `OBJ_obj_020_,DMY_geta_dmy20,1,10`
- **120 Op120** Ex.: `ANM_e400efe00,DMY_efe_dmy00_a0,1,1,1,-1`
- **121 Op121** Ex.: `maptip.ccs,ANM_maptipgim500_n1,ANM_maptipgim500_n2,ANM_maptipgim070_a0,ANM_maptipgim070_a1,DMY_gim500_dmy00,DMY_lever070_dmy00,ANM_s803camera01,TEX_stmap02,0.45,-42,-41,TEX_,0.45,-42,-41,2`
- **122 Op122** Ex.: `ANM_maptipgim070,maptip.ccs,DMY_lever070_dmy00,OBJ_gim_091_,DMY_lft90_dmu,-0.08,0,0.08,0,DMY_gim_dmy90,40,40,0,180,ANM_s814camera10`
- **123 Op123** Ex.: `maptip.ccs,OBJ_gim_200_,DMY_gim200_dmy00,TEX_maptipgim201,850,1,4`
- **124 Op124** Ex.: `maptip.ccs,OBJ_gim_400_,DMY_gim401_dmy00,DMY_gim400_dmy00,40,2`
- **125 Op125** Ex.: `maptip.ccs,ANM_maptipgim300_n2,9,DMY_gim300_dmy00,100,OBJ_hit_box02_`
- **126 Op126** Ex.: `maptip.ccs,ANM_maptipgim060_n2,ANM_maptipgim060_n1,ANM_maptipgim700_n2,ANM_maptipgim700_n1,DMY_gim060_dmy00,DMY_lever700_dmy00,ANM_s809camera01,7,TEX_stmap02,0.5,0.5,-6.5,TEX_,0.5,0.5,-6.5,1`
- **127 ExtLayerBlit** - BLT_ de outro CCS para a camada c. Ex.: `maptip.ccs,BLT_maptip`
- **128 Op128** Ex.: `s710.ccs,ANM_s710gim100_n1,ANM_s710gim100_n2,DMY_do_dmy701,0,150`

## 4. Opcodes confirmados, em detalhe

Posicoes e rotacoes saem do dummy (`pos = chunk+0x10`, `rot = chunk+0x20`). O
modelo e desenhado em coordenadas locais nessa matriz: a posicao do osso do `OBJ_`
no clump (onde o artista o deixou no Max) **nao** entra. Em
todos os objetos com modelo, `Draw()` so desenha se a caixa do modelo estiver no
frustum, e varios `Update()` so avancam a animacao nesse caso.

- **0 Object** `OBJ, DMY|0, alpha, scale` - `ccModel` do `OBJ_`; `alpha` vai para
  `model+0x88`; `ccCoord_Set(model, pos, rot, (scale, scale, scale))`. Com `"0"` fica
  na origem.
- **8 RotatingObject** `OBJ, DMY|0, alpha, start_deg, speed` - `rot.z` inicial =
  `start_deg` em graus (`-1` = aleatorio em [-pi, pi]); a cada quadro
  `rot.z += speed` (radianos, com volta em +-pi). Ceu/nuvens.
- **23 SwayObject** `OBJ, DMY|0, alpha, scale, speed_deg, amp_x, amp_z` - fase em
  graus (inicial aleatoria em 0..360) `+= speed_deg` por quadro; `rot.x = amp_x *
  sin(fase)`, `rot.z = amp_z * sin(fase)` aplicados sobre a matriz do dummy. Noren.
- **45 SwingObject** `OBJ, DMY, speed, amp` - `fase += speed` (rad/quadro, inicial
  `rand(360)`); `M = RotY(amp * sin(fase)) * Rot(dummy)`, transladada para o dummy.
  Placas e lanternas.
- **30 HangingPair** `OBJ_a, OBJ_b, DMY|0, offset_z, wind_mul, weight_a, weight_b,
  gust_speed` - a peca `a` fica no dummy e a `b` em `pos + (0, 0, offset_z)`; as
  duas inclinam com o vetor de vento do cenario (`bg+0x20`, intensidade `bg+0x10`,
  minimo 0.2): `angulo = vento * wind_mul * (100 / weight) * |sin(fase)|`, com um
  `weight` por peca (`+0x138`/`+0x13C`, guardados como `100/weight` em `+0x140`/
  `+0x144`). Rajadas: `rand(100) < 6` comeca uma de `rand(25)+5` quadros em que
  `fase += gust_speed` ate `pi/2`; fora dela `fase *= 0.96`.
- **57 InstancedObject** `OBJ, DMY_base, count, OBJ_hit|0` - um unico `ccModel`
  desenhado `count` vezes, em `DMY_base_a0 .. DMY_base_a<count-1>`. Com `hit`, cada
  instancia ganha um modelo de colisao proprio. E o opcode das arvores.
- **6 Flag** `TEX, DMY, mode, width, height, wind..., segs_x, segs_y` - pano
  simulado de `segs_x` x `segs_y` **pontos** texturizado com `TEX_`, no plano XZ da
  matriz do dummy e **centrado** nele: `x = -W/2 + i*W/(segs_x-1)`,
  `z = +H/2 - j*H/(segs_y-1)` com `W = 4*width`, `H = 4*height` (`0x3C29E0`); o
  desenho usa 1/4 disso, entao o pano tem `width` x `height` cm. `mode` e a mascara
  das bordas presas: 1 = coluna 0, 2 = ultima coluna, 4 = linha 0 (topo), 8 = ultima
  linha. `Update` usa o vento do cenario (`bg+0x10`, `bg+0x20`).
- **26 LeafEmitter** `CMP, DMY, range, scale, count_mul` e **108 GlobalLeaves**
  `CMP, range, scale, count_mul, gravity_mul, wind_deg, wind_force, height` -
  preenchem uma estrutura de 0x1F0 bytes a partir de moldes fixos (`0x5DC950` /
  `0x5DCB40`) e chamam `BgData_AddLeafEmitter` (`0x3BD9C0` -> `0x3BD2B0`). No molde:
  `+0x08` raio (300), `+0x18` taxa (0.5, vezes `count_mul`), `+0x78` gravidade (-7,
  vezes `gravity_mul`), `+0x90` vento, `+0xC0` numero de forcas (2 / 3), `+0xF4`
  escala uniforme do gerador (`scale`, via `0x3561C0` -> `gen+0x150`). No 108 o
  vento e `RotZ(wind_deg) * (0,-1,0) * wind_force` e o `Update` (`0x3ACB60`) poe o
  emissor na posicao da camera + `height` cm a cada quadro: as folhas caem em volta
  de quem olha, nao num ponto do mapa.
- **74 Bird** `DMY_spawn, trigger, speed, DMY_dest, arquivo.ccs, ANM_idle, ANM_fly`
  - passaro parado em `spawn` tocando `idle`; quando o jogador chega perto voa ate
  `dest` tocando `fly`. O `.ccs` e procurado entre os ja carregados.
- **91 ExtAnimObject** `ANM, DMY|0, alpha, scale, speed, start_frame, arquivo.ccs` -
  `ccAnmModel` de outro CCS; `start_frame = -1` sorteia o quadro inicial; toca em
  ciclo. No S000 sao as linhas `ANM_stadvline_n0` de `adveffect.ccs` que marcam as
  saidas do mapa.
- **52 TransitionQuad** `DMY x4, BIN_dest, DMY_stand, DMY_camera, DMY_line` - o
  jogador troca de mapa ao entrar no quadrilatero dos 4 dummies (`0x7C6120`).
  `dest` e o `BIN_bgdata` do mapa de destino, `stand`/`camera` dao a rotacao do
  jogador e da camera na chegada, e `line_a0..a7` (os que existirem) sao os pontos
  do caminho de saida.
- **53 TransitionSphere** `DMY, radius, BIN_dest, DMY_stand, DMY_camera, DMY_door|0,
  ANM_door, DMY_door_stand` - troca quando a distancia do jogador ao dummy e menor
  que `radius` (cm). Com `door` cria a porta animada.
- **97 SavePoint** `DMY` - carrega de `advgauge` as 4 animacoes
  `ANM_advsave_dodai`, `_a_ef`, `_b_ef`, `_c_ef` e as poe no dummy.
- **10 Fog** `r, g, b, min, max, near, far`; **11 Bloom** `alpha, r, g, b, threshold,
  src_r, src_g, src_b, enable, blend` (filtro de brilho da tela, nao e luz: objeto
  de `0x1CD7B0` desenhado por `0x1CDAC0`); **18 LightAnim** `ANM, r, g, b, LGT`; **22 DrawDistance**
  `dist`; **31 LayerBlit** `BLT`; **64 LensRef** `BIN` - ver as notas na tabela.

## 5. Como o addon do Blender simula o script

Arquivos: `ccs_lib/ccsBgdata.py` (parser/serializador exato), `ccs_lib/bgdataOps.py`
(esta tabela), `bgdata.py` (painel "Map (BgData)" no CCS Scene Manager),
`bgdataBuild.py` (montador), `importerBgdata.py` (gancho do importer).

| No jogo | No Blender |
|---|---|
| objeto posicionado num `DMY_` | constraint *Copy Transforms* (Before Original) apontando para o empty do dummy; escala/deslocamento do script nos *delta transforms*. Mexer no dummy move o que o script poe nele. Se o osso do modelo nao esta na origem, o objeto recebe a inversa do osso e segue um pivo (`BgNNN_pivot`) no dummy |
| um modelo desenhado em varios dummies (57, 7, 61, 100, 116) | 1o uso = objeto importado; os demais = copias ligadas (mesma malha) na colecao `<script> Map` |
| giro / balanco / pendulo (8, 23, 45, 30) | drivers em `delta_rotation_euler` com a formula do jogo, em quadros de 30/s convertidos para o fps da cena |
| `ANM_` (2, 91, portas, passaros, save) | a action em ciclo; uma animacao move varios objetos (um *slot* por objeto), todos copiados juntos por instancia |
| pano (6) | grade centrada no dummy com o tamanho real e a `TEX_`; modificador *Wave* pesado por um grupo de vertices que vale 0 nas bordas presas (previa, nao e a simulacao do jogo) |
| transicao de mapa (51-54, 105) | esfera com o raio real ou quadrilatero dos 4 dummies, setas de chegada (`stand`, `camera`), linha de saida (`line_a0..a7`) e botao *Open Destination Map* |
| passaro (73-75), quebravel (63, 104) | gatilho com o raio real + botoes *Preview Fly* / *Preview Break* |
| nevoa, luz, distancia (10, 11, 18, 22) | propriedades do CCS Scene Manager |
| `.ccs` externos (`stcmn.ccs`, `adveffect.ccs`, `advgauge`) | procurados na pasta `ROFS` do arquivo e importados antes da montagem |

O painel lista os comandos (filtro por comportamento, campos nomeados), deixa
editar/duplicar/reordenar, troca entre os scripts do arquivo (`bgdatas000` /
`pbgdatas000`) e grava de volta no `.ccs` (*Save Script to CCS* troca so os chunks
editados; sem edicao o arquivo sai identico). *Clear Map* desfaz tudo, e o
exporter suspende a montagem para nao deslocar a geometria.

Testes sem interface: `python tests/test_bgdata_roundtrip.py` (168 scripts
byte a byte) e `blender -b --factory-startup --python tests/headless_map.py`.
