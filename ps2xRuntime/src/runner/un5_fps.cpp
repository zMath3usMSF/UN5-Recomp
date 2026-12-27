// UN5: ritmo de quadros (30, 60 ou 120 fps) escolhido na janela do F1, so no modo NTSC (PS2_VIDEO_MODE=NTSC, com o
// NTSCMode.pnach). O jogo trava o quadro em Disp_WaitVSync: espera n vsyncs (Disp+1; 1 nos menus e filmes, 2 no jogo).
//   - 60 fps: n = 1 no jogo, vsync de 60 Hz;  120 fps: n = 1 e vsync de 120 Hz;  30: como o jogo.
//   - a logica por quadro e dividida pelo fator nas funcoes trocadas por tools/overlays/un5_fps.cpppatch, que leem
//     g_un5FpsShift (0 = 30, 1 = 60, 2 = 120);
//   - nos Ultimate Jutsu (animacao em stream, quadro a quadro, com o audio junto) volta para 25 fps como no PAL:
//     vsync de 50 Hz, n = 2 e shift 0, ate o UJ acabar.
// Vale no jogo todo (o jogo pede n = 2 tambem nos menus e no modo aventura). PS2_UN5_FPS_BATTLE_ONLY=1: so com a luta
// em andamento (overlay BTL e o estado da luta, sysGetBattleStatus do usuario), como na primeira versao.

#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "ps2_runtime.h"
#include "../lib/ps2_video_settings.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey); // [diag] F10 do PS2_UN5_MOTLOG
#include <utility>
#include <atomic>
#include <unordered_map>
#include <vector>
#include <numeric>
#include <string>

extern int g_ps2EeNoPreempt; // EeScheduler.cpp
// The game's code called from the middle of a hook: the EE scheduler must not unwind out of it, because the part of the
// hook that was already done would be lost (the scheduler resumes the game's function, not the hook).
struct GuestNoPreempt
{
    GuestNoPreempt() { ++g_ps2EeNoPreempt; }
    ~GuestNoPreempt() { --g_ps2EeNoPreempt; }
    GuestNoPreempt(const GuestNoPreempt &) = delete;
    GuestNoPreempt &operator=(const GuestNoPreempt &) = delete;
};
// The same, and the registers come back as they were
struct GuestCallScope
{
    explicit GuestCallScope(R5900Context *ctx) : m_ctx(ctx), m_saved(*ctx) {}
    ~GuestCallScope() { *m_ctx = m_saved; }
    GuestNoPreempt m_hold;
    R5900Context *m_ctx;
    R5900Context m_saved;
};

void sceVu0RotMatrix_0x153368(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sceVu0TransMatrix_0x153028(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sceVu0RotMatrixX_0x153218(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sceVu0RotMatrixY_0x1532c0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sceVu0RotMatrixZ_0x153170(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sceVu0InversMatrix_0x152ef0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace GsTrace
{
    void armCapture(); // gs_trace.cpp
}

uint32_t ps2ForcedVideoMode();            // EeScheduler.cpp: 2 = NTSC forcado
void ps2SetVBlankOverrideUs(uint32_t us); // EeScheduler.cpp: periodo do vsync por cima do modo (0 = o do modo)

// Lido pelas funcoes com o patch de fps (gerado em src/overlays/PNACH_NTSC).
int g_un5FpsShift = 0;
// 1: os atores da luta (clones, suportes, itens) usam o dt 1/k nas escalas dos lados; PS2_UN5_FPS_ACTOR=0 desliga.
int g_un5FpsActorDt = 1;

// dt de ator (bits de float) dividido pelo fator, se a correcao dos atores estiver ligada (patches dos suportes)
uint32_t un5FpsActorDtBits(uint32_t bits)
{
    if (!g_un5FpsActorDt || !g_un5FpsShift)
        return bits;
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    f /= static_cast<float>(1 << g_un5FpsShift);
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// Modo aventura (patches ADV do un5_fps.cpppatch): dt 1/k na fisica do personagem do RPG. PS2_UN5_FPS_ADV=0 desliga.
int g_un5FpsAdvDt = 1;
float un5FpsAdvScale()
{
    return g_un5FpsAdvDt && g_un5FpsShift ? 1.0f / static_cast<float>(1 << g_un5FpsShift) : 1.0f;
}
// Combate do RPG: a chave de movimento 0x709690 que DEFINE vz (+0x29C) num quadro da animacao conta com o passo de
// gravidade de 30 fps logo depois (0x709900: vz -= g * 3.6 * escala * dt). Ex. carregando o Rasengan no ar a chave poe
// vz = 3.6 a cada quadro e a gravidade tira 3.67: fica parado. Com o passo 1/k sobrava vz > 0 e subia. Equivalente em k
// passos: v - G * (1 - 1/k), G = passo de 30 (g = *(+0x50)+0x48, escala nova da chave +0x10, dt = +0x40 * +0x220).
float un5FpsAdvVzSet(const uint8_t *rdram, uint32_t obj, uint32_t key, float v)
{
    if (!g_un5FpsAdvDt || !g_un5FpsShift)
        return v;
    auto rf = [rdram](uint32_t a) {
        a &= 0x01FFFFFFu;
        float f = 0.0f;
        if (a + 4u <= PS2_RAM_SIZE)
            std::memcpy(&f, rdram + a, 4);
        return f;
    };
    uint32_t prm = 0;
    std::memcpy(&prm, rdram + ((obj + 0x50u) & 0x01FFFFFCu), 4);
    const float g = rf(prm + 0x48u) * 3.6f * rf(key + 0x10u) * rf(obj + 0x40u) * rf(obj + 0x220u);
    return v - g * (1.0f - un5FpsAdvScale());
}
// O mesmo para os jutsus do RPG que poem vz = 3.6 no dono a cada quadro (flutuar no ar carregando: anula um passo de
// gravidade de 30), com a escala de gravidade atual do dono (+0x2A0). Devolve os bits do float.
uint32_t un5FpsAdvVzOwnerBits(const uint8_t *rdram, uint32_t owner, uint32_t bits)
{
    float v;
    std::memcpy(&v, &bits, 4);
    if (g_un5FpsAdvDt && g_un5FpsShift)
    {
        auto rf = [rdram](uint32_t a) {
            a &= 0x01FFFFFFu;
            float f = 0.0f;
            if (a + 4u <= PS2_RAM_SIZE)
                std::memcpy(&f, rdram + a, 4);
            return f;
        };
        uint32_t prm = 0;
        std::memcpy(&prm, rdram + ((owner + 0x50u) & 0x01FFFFFCu), 4);
        v -= rf(prm + 0x48u) * 3.6f * rf(owner + 0x2A0u) * rf(owner + 0x40u) * rf(owner + 0x220u) * (1.0f - un5FpsAdvScale());
    }
    std::memcpy(&bits, &v, 4);
    return bits;
}
// fator de interpolacao por quadro (v += (alvo - v) * f) equivalente em k quadros
float un5FpsLerpK(float f)
{
    if (!g_un5FpsAdvDt || !g_un5FpsShift || f <= 0.0f || f >= 1.0f)
        return f;
    return 1.0f - std::pow(1.0f - f, un5FpsAdvScale());
}
// fracao mantida por quadro (ex. 1 - atrito) equivalente em k quadros
float un5FpsRetainK(float r)
{
    if (!g_un5FpsAdvDt || !g_un5FpsShift || r <= 0.0f)
        return r;
    return std::pow(r, un5FpsAdvScale());
}

// Script das cutscenes (ADV; comandos em texto, tabela {nome, funcao} em 0x861c00, executor 0x81b750): todo argumento
// em quadros passa pela conversao PAL v - v/6 (arredondada, magica 0x2AAAAAAB) quando o comando e lido, e o resto conta
// por quadro do jogo (WaitTime = contador +0xC do executor, lerps/splines/eixo da camera, movimento e cabeca do cast,
// fila de motions, glare, sprites, vibracao, textos). No NTSC o valor fica o do script (o tempo do original a 30) e,
// quando conta quadros do jogo, x k em 60/120: mesma duracao em segundos e passos menores (suave). Os quadros que vao
// para o sistema de animacao (ja 1/k no 0x1bf9a0) ficam sem o k. PS2_UN5_FPS_EV=0 desliga; =pal mantem os 5/6.
int g_un5FpsEv = 1;
int g_un5FpsEvPal = 0;
// valor do "subu rd, v0(v), div" da conversao; a instrucao seguinte soma o rem (0 ou -1) de volta
int32_t un5EvFrames(int32_t v, int32_t div, int32_t rem, int perFrame)
{
    if (!g_un5FpsEv)
        return v - div;
    const int32_t k = perFrame ? (1 << g_un5FpsShift) : 1;
    if (g_un5FpsEvPal)
        return (v - div + rem) * k - rem;
    return v * k - rem;
}
// fator de velocidade do cast (1.2 no PAL; o do movimento e por quadro e leva 1/k)
uint32_t un5EvSpeedBits(int perFrame)
{
    float f = g_un5FpsEv && !g_un5FpsEvPal ? 1.0f : 1.2f;
    if (g_un5FpsEv && perFrame)
        f /= static_cast<float>(1 << g_un5FpsShift);
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// Widget 2D da luta (vtable 0x5e8e70, update 0x335460: o botao do Extra Hit): tudo nele anda por quadro. Os passos em
// float levam 1/k (un5FpsWidgetScale) e os inteiros (particulas, contagem) so andam numa de cada k chamadas do update
// de cada objeto (g_un5FpsWidgetNow, posto por un5FpsWidgetTick no inicio do update). PS2_UN5_FPS_WIDGET=0 desliga.
int g_un5FpsWidget = 1;
int g_un5FpsWidgetNow = 1;
uint32_t g_un5WidgetCalls = 0, g_un5WidgetLast = 0; // para o log de atores
void un5FpsWidgetTick(uint32_t obj)
{
    ++g_un5WidgetCalls;
    g_un5WidgetLast = obj;
    if (!g_un5FpsWidget || !g_un5FpsShift)
    {
        g_un5FpsWidgetNow = 1;
        return;
    }
    static uint32_t s_obj[32] = {}, s_count[32] = {};
    static uint32_t s_next = 0;
    uint32_t i = 0;
    while (i < 32u && s_obj[i] != obj)
        ++i;
    if (i == 32u)
    {
        i = s_next++ & 31u;
        s_obj[i] = obj;
        s_count[i] = 0;
    }
    g_un5FpsWidgetNow = (s_count[i]++ & ((1u << g_un5FpsShift) - 1u)) == 0u ? 1 : 0;
}
float un5FpsWidgetScale()
{
    return g_un5FpsWidget && g_un5FpsShift ? 1.0f / static_cast<float>(1 << g_un5FpsShift) : 1.0f;
}

int un5FpsFrameStep();
// Objects of the effect manager (0x316600) whose whole update goes by calls, by class (vtable). PS2_UN5_FPS_EFFGRID=0:
// every vsync, as before.
int un5FpsWidgetHeld(const uint8_t *rdram, uint32_t obj)
{
    static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_FPS_EFFGRID"); return !(e && *e == '0'); }();
    if (!g_un5FpsShift || !s_on || un5FpsFrameStep())
        return 0;
    uint32_t vt;
    std::memcpy(&vt, rdram + (obj & 0x01FFFFFFu), 4);
    switch (vt)
    {
    case 0x5ED4C0u: // balls of smoke (Kankuro's poison, bombs)
    case 0x60FBB0u: // the same in the RPG
    case 0x5ED420u: // BTL 0x75d9e0: a leaf that sways and falls
    case 0x5FAC70u: // BTL 0x809980: spinning piece that fades
    case 0x5F8D80u: // BTL 0x821f30: flash over the screen
    case 0x5E9E10u: // 0x3184b0: bouncing piece
    case 0x5E9DE0u: // 0x318620: fade of a shape
    case 0x5E9BF0u: // 0x31e6c0: piece thrown up, spinning
    case 0x5E9B70u: // 0x31f580
    case 0x5E8CE0u: // 0x339390: a beat every 60 frames
        return 1;
    default:
        return 0;
    }
}

// JanKenPon (choque dos dashes, comeca em 0x24db70): a linha do tempo e toda por quadro, sem dt. No objeto do efeito
// (*(gp-0x19C)+8 -> +0x30, update 0x20db10): fases de 8/16/6 quadros em 0x20e040, contadores +0x40 dos rastros em
// 0x20c500/0x20c780 e +2 em 0x20e8b0. No personagem (0x24fb00, pela fase +0xB10): +0xB12 em 0x24f6d0, +0xB14 e a camara
// lenta 1B0 -= 0.032 em 0x24f960, +0xB14 na fase 5, com acoes em valores exatos (B12 == 0, == 76). As animacoes de
// dentro (0x1bf9a0) ja andavam 1/k pelo avanco central, entao o resultado chegava antes dos rastros acabarem. Em 60/120
// as duas funcoes rodam num de cada k quadros do jogo, com as animacoes delas andando o quadro inteiro
// (g_un5FpsAnimFull). Nos quadros pulados o personagem ainda le o botao da escolha (0x24e360). PS2_UN5_FPS_JKP=0 desliga.
// O quadro que anda e o mesmo para os dois personagens e o objeto (paridade do contador de quadros do jogo): com um
// contador por objeto o P2 podia andar um quadro depois do P1, e o P1 (que decide no B12 == 76, 0x24e490) via o P2 sem
// escolha (B16 = 0) e ganhava sempre.
int g_un5FpsJkp = 1;
int un5FpsFrameStep();
// What an item leaves where it bursts (Kankuro's poison cloud, bombs, smoke): a thing that stands still and
// whose whole life is counted in calls of its update (+0x200: on at 1, off at 0x12, gone at 0x13; grows by +0x278 a call).
// At 60 / 120 fps it ended 2 / 4 times sooner: the cloud was gone before it touched the victim. It runs on 30 fps frames.
PS2Runtime::RecompiledFunction g_burstOrig[5];
constexpr uint32_t kBurstEntry[5] = {0x007777B0u, 0x007775A0u, 0x007724B0u, 0x0075C5D0u, 0x00758400u};
template <int N> void burstHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (g_un5FpsShift && ctx->pc == kBurstEntry[N] && !un5FpsFrameStep())
    {
        SET_GPR_S32(ctx, 2, 1);                        // still there
        ctx->pc = GPR_U32(ctx, 31);
        return;
    }
    g_burstOrig[N](rdram, ctx, runtime);
}

void un5ItemBurstInstall();                    // below: the bursts of thrown items
uint64_t g_un5FpsVsyncTick = 0;               // vsync atual (onVsync)
uint64_t g_un5PanelTick = 0;                   // [diag] ultimo vsync com o painel do Clear Conditions (0x390834)
extern std::atomic<uint64_t> g_ps2GameFrames; // ps2_runtime.cpp: quadros do jogo (flip)
extern bool g_ps2GuestUnwinding;              // ps2_runtime.cpp: a chamada recompilada voltou por preempcao
int g_un5FpsNest = 0; // inside a callback of an animation's frame (0x1af6e0) or the gated effect tick (0x355730)
int g_un5FpsAnimFull = 0; // 0x1bf9dc/0x1bfd88 sem o fator (funcao que roda numa de cada k chamadas)

// Empurrao dos golpes (0x221b30, modo reserva $s0 = 1): aceita o quadro N quando anterior <= N < atual no bloco de
// animacao (o bloco no meio quadro em 60/120). PS2_UN5_FPS_MOVE=0 desliga.
int g_un5FpsMove = 1;
// Hits em 60/120 (PS2_UN5_FPS_HIT=0 desliga): o pipeline de hit da luta foi feito para um passo por quadro de 30 fps. A
// cada quadro 0x258690 atualiza os personagens (0x254c70: hit stop +0x200 e trava de re-hit +0x224) e depois le a colisao
// (0x225c70 monta os contatos em +0xE3C) e resolve os hits (0x2262b0, 0x227c50/0x227f80, 0x228c10); os hitboxes sao
// postos no update e a colisao do quadro e lida no seguinte. Rodando tudo a cada vsync o contato virava hit 1 vsync depois
// (nao 1 quadro), os intervalos entre hits encolhiam e o fim da trava da vitima caia em vsyncs sem contato de quem bate (o
// hit saia so na vitima: sem hit stop nem contagem no combo). Em 60/120 a leitura e a resolucao (un5FpsHitStep, cpppatch
// em 0x258690) e os timers +0x200/+0x224 (1 quadro inteiro, troca do pendente -N) andam so nos quadros de 30 fps; os
// hitboxes e a animacao continuam a cada vsync.
int g_un5FpsHit = 1;
void ps2WatchArm(uint8_t *rdram, uint32_t guestAddr); // lib/Kernel/ee_watchpoint.cpp
int un5WideOn(); // un5_overrides.cpp
int un5FpsFrameStep(); // abaixo: anda neste quadro do jogo (paridade do contador do flip)

// Friction and gravity of the fighters' speeds +0x994 (along) and +0x998 (up). At 30 fps a frame changes the
// speed and then moves by it: v *= 1 - c, x += v, v -= g. In 1/k steps (v *= 1 - c/k, x += v/k, k times) the fighter went farther:
// a blow with c = 0.35 threw its victim 27 % farther at 60 fps, and combos and jutsus lost their next hits. So the speed
// changes once per 30 fps frame by the whole step, the friction on its first vsync and the gravity on its last; the moves
// stay one per vsync. The frictions are calls of 0x181b30 on the field (v += (target - v) * c * dt).
extern std::atomic<uint32_t> g_ps2PauseWaits; // EeScheduler.cpp
namespace
{
    struct { uint32_t c; uint64_t frame; } g_velFighter[8] = {};
    const bool g_velGrid = [] { const char *e = std::getenv("PS2_UN5_FPS_VELGRID"); return !(e && *e == '0'); }();
    void velFighterNote(uint32_t c)
    {
        const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
        auto *old = &g_velFighter[0];
        for (auto &x : g_velFighter)
        {
            if (x.c == c) { x.frame = f; return; }
            if (x.frame < old->frame) old = &x;
        }
        *old = {c, f};
    }
}
void un5FpsVelFighter(uint32_t fighter) { velFighterNote(fighter & 0x01FFFFFFu); }
static bool velField(uint32_t field)
{
    if (!g_un5FpsShift || !g_velGrid)
        return false;
    field &= 0x01FFFFFFu;
    for (const auto &x : g_velFighter)
        if (x.c && (field == x.c + 0x994u || field == x.c + 0x998u || field == x.c + 0x9B0u))
            return true;
    return false;
}
static bool velLastVsync()
{
    const uint64_t k = 1ull << g_un5FpsShift;
    return g_ps2GameFrames.load(std::memory_order_relaxed) % k == k - 1u;
}
// ra: the calls of the move itself (0x252e90) come after it
float un5FpsVelLerp(uint32_t field, float c, uint32_t ra)
{
    if (!(c > 0.0f && c < 1.0f) || !velField(field))
        return c;
    const bool step = ra >= 0x252E90u && ra < 0x253EF0u ? velLastVsync() : un5FpsFrameStep() != 0;
    return step ? std::min(1.0f, c * static_cast<float>(1 << g_un5FpsShift)) : 0.0f;
}
// Gravity (0x21f790: v -= g * dt after the move): 0 = not in this vsync, else the times its dt is taken
int un5FpsVelGravity(uint32_t field)
{
    return !velField(field) ? 1 : velLastVsync() ? 1 << g_un5FpsShift : 0;
}
// Speed changed by a whole step in every call (0x215c00, the flying fighters)
float un5FpsVelRaw(const uint8_t *rdram, uint32_t field, float v)
{
    if (!g_un5FpsShift || !g_velGrid || un5FpsFrameStep())
        return v;
    std::memcpy(&v, rdram + (field & 0x01FFFFFFu), 4);
    return v;
}
// The advance of a blow (0x222140, at its frame N: +0x994 / +0x998 take the command's speeds) moves the fighter for the
// whole 30 fps frame. When N comes on a later vsync of the frame, the vsyncs before it were moved with the old speed: the
// first move with the new one makes up for them, and the frame ends where it does at 30 fps. Without it a blow at 60 fps
// advanced half a frame less (12 units for the red Naruto) and the next one of the combo missed.
namespace
{
    struct AdvanceSet { uint64_t frame; float along, up; };
    std::unordered_map<uint32_t, AdvanceSet> g_advanceSet;
    const bool g_advanceOn = [] { const char *e = std::getenv("PS2_UN5_FPS_ADVANCE"); return !(e && *e == '0'); }();
}
void un5FpsAdvanceSet(const uint8_t *rdram, uint32_t c)
{
    c &= PS2_RAM_MASK;
    if (!g_un5FpsShift || !g_velGrid || !g_advanceOn || c >= 0x2000000u - 0x1000u)
        return;
    AdvanceSet s = {g_ps2GameFrames.load(std::memory_order_relaxed), 0.0f, 0.0f};
    std::memcpy(&s.along, rdram + c + 0x994u, 4);
    std::memcpy(&s.up, rdram + c + 0x998u, 4);
    if (g_advanceSet.size() > 64)
        g_advanceSet.clear();
    g_advanceSet[c] = s;
}
// the speed this vsync's move is made with (up = 0: along)
float un5FpsAdvanceMove(uint32_t c, float v, int up)
{
    if (!g_un5FpsShift || g_advanceSet.empty())
        return v;
    const auto it = g_advanceSet.find(c & PS2_RAM_MASK);
    const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
    if (it == g_advanceSet.end() || it->second.frame != f)
        return v;
    const float old = up ? it->second.up : it->second.along;
    return v + static_cast<float>(f % (1ull << g_un5FpsShift)) * (v - old);
}
// Bodies pushing each other apart (0x228c10 adds the push to +0x4E0 of both fighters, the update that follows in the
// same frame moves them by it and clears it): the push is that of a whole frame, taken from where the frame before left them. So
// once per 30 fps frame, on its first vsync, with the contacts of the hit test. On the last vsync the attacker was already half
// a step ahead: its victim was pushed too far and the next blow of a combo missed. Of its cases, those of an attack (0x228e84,
// 0x229298) multiply it by the fighter's +0x1AC, 1/k here: taken back in the patches (Itachi's forward + circle left its victim
// near, and its second hit missed).
int un5FpsBodyPush()
{
    static const int off = [] { const char *e = std::getenv("PS2_UN5_FPS_BODYPUSH"); return e ? atoi(e) : 0; }();
    const uint64_t k = 1ull << g_un5FpsShift;
    return !g_un5FpsShift || !g_un5FpsHit || g_ps2GameFrames.load(std::memory_order_relaxed) % k == (off ? k - 1u : 0u);
}

// The hitbox of a blow (0x227240: fighter +0xC90 + 0x50 * index, center +0x10) and the body it is tested against are placed before
// the two move in that frame. The one tested is that of the last vsync, when both have already done a part of the step: it goes
// where it would be at the start of the 30 fps frame, seen from the opponent. A blow at the end of its reach missed at 60 / 120
// (by 0.2 in one case). PS2_UN5_FPS_HBPLACE=0: as before.
namespace
{
    struct FrameFrom
    {
        uint32_t c = 0;
        uint64_t frame = 0, group = ~0ull;
        float start[3] = {}, now[3] = {}; // before its move, in the first vsync of the 30 fps frame and in this one
    };
    FrameFrom g_frameFrom[8];
}
void un5FpsFrameFrom(const uint8_t *rdram, uint32_t fighter) // 0x254c70, every vsync
{
    fighter &= PS2_RAM_MASK;
    if (!g_un5FpsShift || !fighter || fighter >= 0x2000000u - 0x1000u)
        return;
    const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed), k = 1ull << g_un5FpsShift;
    FrameFrom *e = &g_frameFrom[0];
    for (FrameFrom &x : g_frameFrom)
    {
        if (x.c == fighter) { e = &x; break; }
        if (x.frame < e->frame) e = &x;
    }
    if (e->c != fighter)
        *e = FrameFrom{fighter};
    std::memcpy(e->now, rdram + fighter + 0x30u, 12);
    e->frame = f;
    if (f % k == 0)
    {
        e->group = f / k;
        std::memcpy(e->start, e->now, 12);
    }
}
void un5FpsBlowPlace(uint8_t *rdram, uint32_t fighter, uint32_t index)
{
    static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_FPS_HBPLACE"); return !(e && *e == '0'); }();
    fighter &= PS2_RAM_MASK;
    if (!s_on || !g_un5FpsShift || !g_un5FpsHit || !velLastVsync() || index > 15u || !fighter || fighter >= 0x2000000u - 0x1400u)
        return;
    uint32_t other = 0;
    std::memcpy(&other, rdram + fighter + 0x20u, 4);
    other &= PS2_RAM_MASK;
    const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
    float d[3] = {};
    for (const FrameFrom &x : g_frameFrom)
    {
        if (!x.c || (x.c != fighter && x.c != other) || x.frame != f || x.group != f >> g_un5FpsShift)
            continue;
        for (int i = 0; i < 3; ++i)
        {
            const float m = x.now[i] - x.start[i];
            if (!(std::fabs(m) < 200.0f)) // put somewhere else, not moved
                return;
            d[i] += x.c == fighter ? -m : m;
        }
    }
    const uint32_t center = fighter + 0xCA0u + index * 0x50u;
    float p[3];
    std::memcpy(p, rdram + center, 12);
    for (int i = 0; i < 3; ++i)
        p[i] += d[i];
    std::memcpy(rdram + center, p, 12);
}
// The push of a jutsu on its owner and its victim (skill slot 0x140, 0x7aad20, every vsync): it gives them the
// speeds +0x364/+0x374/+0x514/+0x524, adds the accelerations (only two of the six sums use the owner's dt) and moves the
// owner. The accelerations and the push on the victim (whose friction comes in the next frame) are those of one call per
// 30 fps frame: done on its last vsync, a whole step; the other vsyncs push and move only the owner.
// The contacts of a jutsu (its own spheres, slot 0x104, the owner's body, 0x227030, and the hitbox 0x227880) are placed
// where the body or its bones were before that move. On the last vsync, whose hitbox is the one
// tested, the part of the step already done is taken off (young Naruto's dash hit one step too early).
namespace
{
    const uint32_t kPushField[] = {0x364, 0x368, 0x36C, 0x370, 0x374, 0x378, 0x37C,
                                   0x514, 0x518, 0x51C, 0x520, 0x524, 0x528, 0x52C};
    constexpr int kPushFields = 14;
    struct PushLatch
    {
        uint64_t group = ~0ull;
        uint32_t v[kPushFields] = {};
    };
    std::unordered_map<uint32_t, PushLatch> g_pushLatch; // skill -> its fields at the start of the 30 fps frame
    uint32_t g_pushSaved[kPushFields];
    int g_pushHeld = 0;
    uint32_t g_pushOwner = 0;
    std::unordered_map<uint32_t, std::array<float, 3>> g_pushSphere; // sphere -> the place given to it here
    float g_pushFrom[3];
    struct PushMove
    {
        uint32_t skill = 0;
        int calls = 0; // vsyncs since the last whole step (a pause can leave the frame in two pieces)
        float d[3] = {};
    };
    int g_pushTimes = 1;      // the vsyncs of the frame done by this call: more than one when the jutsu began inside it
    uint32_t g_pushDt = 0;    // the owner's +0x1AC while it is that many times larger
    std::unordered_map<uint32_t, PushMove> g_pushMove; // fighter -> moved by its jutsu in this frame, before its last vsync
    const bool g_pushGrid = [] { const char *e = std::getenv("PS2_UN5_FPS_PUSHGRID"); return !(e && *e == '0'); }();
}
bool un5FpsPushOn() { return g_un5FpsShift && g_pushGrid; }
// the owner's dt (1/k, or what the call stands for) to the whole step of the accelerations
float un5FpsPushScale() { return un5FpsPushOn() ? static_cast<float>(1 << g_un5FpsShift) / static_cast<float>(g_pushTimes) : 1.0f; }
void un5FpsPushBegin(uint8_t *rdram, uint32_t skill)
{
    g_pushHeld = 0;
    g_pushOwner = 0;
    skill &= 0x01FFFFFFu;
    if (!un5FpsPushOn() || skill >= 0x2000000u - 0x600u)
        return;
    uint32_t owner;
    std::memcpy(&owner, rdram + skill + 0x31Cu, 4);
    owner &= 0x01FFFFFFu;
    if (owner && owner < 0x2000000u - 0x1000u)
    {
        g_pushOwner = owner;
        std::memcpy(g_pushFrom, rdram + owner + 0x30u, 12);
    }
    for (int i = 0; i < kPushFields; ++i)
        std::memcpy(&g_pushSaved[i], rdram + skill + kPushField[i], 4);
    PushLatch &l = g_pushLatch[skill];
    const uint64_t group = g_ps2GameFrames.load(std::memory_order_relaxed) >> g_un5FpsShift;
    if (l.group != group || un5FpsFrameStep())
    {
        l.group = group;
        std::memcpy(l.v, g_pushSaved, sizeof l.v);
    }
    // the jutsu gave itself new speeds inside the frame: they start in the next one
    const bool changed = std::memcmp(l.v, g_pushSaved, sizeof l.v) != 0;
    if (changed)
        for (int i = 0; i < kPushFields; ++i)
            std::memcpy(rdram + skill + kPushField[i], &l.v[i], 4);
    if (velLastVsync())
    {
        g_pushHeld = changed;
        PushMove &m = g_pushMove[g_pushOwner];
        const int k = 1 << g_un5FpsShift;
        g_pushTimes = m.skill == skill ? std::max(1, k - m.calls) : k;
        if (g_pushOwner && g_pushTimes > 1)
        {
            float dt;
            std::memcpy(&g_pushDt, rdram + g_pushOwner + 0x1ACu, 4);
            std::memcpy(&dt, &g_pushDt, 4);
            dt *= static_cast<float>(g_pushTimes);
            std::memcpy(rdram + g_pushOwner + 0x1ACu, &dt, 4);
        }
        return;
    }
    const uint32_t none = 2u, off = 1u;
    std::memcpy(rdram + skill + 0x520u, &none, 4);
    std::memcpy(rdram + skill + 0x52Cu, &off, 4);
    g_pushHeld = 1;
}
void un5FpsPushEnd(uint8_t *rdram, uint32_t skill)
{
    if (g_pushOwner)
    {
        PushMove &m = g_pushMove[g_pushOwner];
        if (velLastVsync())
        {
            if (g_pushTimes > 1)
                std::memcpy(rdram + g_pushOwner + 0x1ACu, &g_pushDt, 4);
            g_pushTimes = 1;
            m = PushMove{skill & 0x01FFFFFFu, 0, {}};
        }
        else
        {
            if (m.skill != (skill & 0x01FFFFFFu))
                m = PushMove{skill & 0x01FFFFFFu, 0, {}};
            float to[3];
            std::memcpy(to, rdram + g_pushOwner + 0x30u, 12);
            for (int i = 0; i < 3; ++i)
                m.d[i] += to[i] - g_pushFrom[i];
            ++m.calls;
        }
    }
    g_pushOwner = 0;
    if (!g_pushHeld)
        return;
    g_pushHeld = 0;
    skill &= 0x01FFFFFFu;
    for (int i = 0; i < kPushFields; ++i)
        std::memcpy(rdram + skill + kPushField[i], &g_pushSaved[i], 4);
}
void un5FpsHitboxPlace(uint8_t *rdram, uint32_t fighter, uint32_t center)
{
    if (!un5FpsPushOn() || !velLastVsync())
        return;
    auto it = g_pushMove.find(fighter & 0x01FFFFFFu);
    if (it == g_pushMove.end() || !it->second.calls)
        return;
    center &= 0x01FFFFFFu;
    std::array<float, 3> p;
    std::memcpy(p.data(), rdram + center, 12);
    auto was = g_pushSphere.find(center);
    if (was != g_pushSphere.end() && was->second == p)
        return; // not placed again since the last time
    for (int i = 0; i < 3; ++i)
        p[i] -= it->second.d[i];
    std::memcpy(rdram + center, p.data(), 12);
    g_pushSphere[center] = p;
}
// The spheres of the jutsu itself: colliders skill +0xF30 (five of 0x24: active, .., +0x18 first node; node: +0x20
// next, +0x24 the sphere, its center at +0x20). Those far from the owner are something it threw.
void un5FpsSkillSpheres(uint8_t *rdram, uint32_t skill)
{
    skill &= 0x01FFFFFFu;
    if (!un5FpsPushOn() || !velLastVsync() || skill >= 0x2000000u - 0x1100u)
        return;
    const auto word = [&](uint32_t a) {
        uint32_t v = 0;
        if (a < 0x2000000u - 4u)
            std::memcpy(&v, rdram + a, 4);
        return v & 0x01FFFFFFu;
    };
    const uint32_t owner = word(skill + 0x31Cu);
    if (!owner || owner >= 0x2000000u - 0x1000u || !g_pushMove.count(owner))
        return;
    float o[3];
    std::memcpy(o, rdram + owner + 0x30u, 12);
    for (uint32_t c = skill + 0xF30u; c < skill + 0xF30u + 5u * 0x24u; c += 0x24u)
    {
        if (word(c) != 1u)
            continue;
        uint32_t n = word(c + 0x18u);
        for (int i = 0; n && i < 8; ++i, n = word(n + 0x20u))
        {
            const uint32_t sph = word(n + 0x24u);
            if (!sph || (sph & 15u) || sph >= 0x2000000u - 0x30u)
                continue;
            float p[3];
            std::memcpy(p, rdram + sph + 0x20u, 12);
            if (std::fabs(p[0] - o[0]) < 200.0f && std::fabs(p[1] - o[1]) < 200.0f)
                un5FpsHitboxPlace(rdram, owner, sph + 0x20u);
        }
    }
}
// Jutsus (ccSkill, update 0x7ada90 no BTL): a logica do skill so roda quando o acumulador +0x1E4 (+= 1AC do dono) passa
// de 1.0; em 60/120 o 1AC e 1/k, entao ela fica na grade de 30 fps (contador da fase skill+4 e eventos "quadro == N" no
// tempo certo). g_un5FpsSkill: 2 (padrao) = os avancos de animacao (0x1bf9a0) feitos no tick andam 1/k e sao repetidos
// em cada quadro parcial ate o proximo tick (animacao a 60/120, eventos de chave da animacao cruzados uma vez so);
// 1 = animacao do tick com o quadro inteiro (g_un5FpsAnimFull, fica a 30); 0 (PS2_UN5_FPS_SKILL=0) = o 1.0 do codigo do
// usuario (logica todo quadro, k vezes rapida). [diag] PS2_UN5_SKILLLOG=1: un5_skill.log.
int g_un5FpsSkill = 2;
// Modo 3: logica do jutsu todo quadro (1AC 1.0 em 0x7adc30, como o codigo do usuario) e so o relogio +0x1DC na grade de
// 30 fps: sobe num de cada k quadros do jogo (0x7ae9d8) e, nos outros, fica escondido durante as comparacoes
// "+0x1DC == N" dos eventos (voz, efeito, SE) para disparar uma vez so.
void un5FpsSkillClock(uint8_t *rdram, uint32_t skill, int hide);
int un5FpsSkillClockHold()
{
    return g_un5FpsSkill == 3 && g_un5FpsShift && !un5FpsFrameStep();
}
void un5FpsSkillClock(uint8_t *rdram, uint32_t skill, int hide)
{
    static uint32_t s_skill = 0;
    static int32_t s_saved = 0;
    if (s_skill && rdram) // restaura (tambem se a anterior ficou aberta por preempcao)
    {
        std::memcpy(rdram + s_skill + 0x1DCu, &s_saved, 4);
        s_skill = 0;
    }
    if (!hide || skill >= 0x2000000u - 0x600u || !un5FpsSkillClockHold())
        return;
    std::memcpy(&s_saved, rdram + skill + 0x1DCu, 4);
    const int32_t off = -0x40000000;
    std::memcpy(rdram + skill + 0x1DCu, &off, 4);
    s_skill = skill;
}
int g_un5FpsSkillRec = 0;
namespace
{
    struct SkillAnim
    {
        uint32_t motion, delta, a2, anim, ra;
        bool again; // o mesmo avanco (motion, ra, anim) tambem veio no tick anterior: so esses sao adiantados
    };
    struct SkillAnims
    {
        std::vector<SkillAnim> list; // avancos do ultimo tick
        std::vector<SkillAnim> prev; // do tick anterior
        size_t next = 0;             // repeticao em andamento: proximo avanco (uma troca de thread volta no meio)
        bool replaying = false;
    };
    std::unordered_map<uint32_t, SkillAnims> g_skillAnims; // por skill
    struct SkillPre
    {
        uint32_t anim;
        int32_t pre; // quanto os quadros parciais adiantaram (8.8) desde o ultimo tick
    };
    std::unordered_map<uint32_t, SkillPre> g_skillPre; // por motion
    uint32_t g_skillCur = 0;
    FILE *skillLog()
    {
        static FILE *s_log = [] {
            const char *e = std::getenv("PS2_UN5_SKILLLOG");
            return (e && e[0] == '1') ? std::fopen("un5_skill.log", "w") : nullptr;
        }();
        return s_log;
    }
}
// [diag] 0x1bfd70 (posiciona o motion no quadro a1, 8.8) chamado do BTL com um jutsu ativo (update nos ultimos 4 vsyncs)
uint64_t g_skillLastVsync = 0;
void un5FpsSkillSeekNote(uint8_t *rdram, uint32_t motion, uint32_t target, uint32_t flags, uint32_t ra)
{
    FILE *f = skillLog();
    if (!f || ra < 0x6C6D00u || ra >= 0x8F3D00u || g_un5FpsVsyncTick - g_skillLastVsync > 4u ||
        motion >= 0x2000000u - 0x200u)
        return;
    uint32_t cur;
    std::memcpy(&cur, rdram + motion + 0xF0u, 4);
    std::fprintf(f, "    seek motion=%06x alvo=%u atual=%u flags=%u ra=%06x tick=%d\n", motion, target, cur, flags, ra,
                 g_un5FpsSkillRec);
}
int32_t un5FpsSkillAnimNote(uint8_t *rdram, uint32_t motion, uint32_t delta, uint32_t a2, uint32_t ra)
{
    const int32_t normal = static_cast<int32_t>(delta >> (g_un5FpsAnimFull ? 0 : g_un5FpsShift));
    // so os chamados do codigo do jutsu (BTL); os internos do motor (0x1bfd70 etc.) ja vem dentro deles
    if (!g_skillCur || motion >= 0x2000000u - 0x200u || ra < 0x6C6D00u || ra >= 0x8F3D00u)
        return normal;
    uint32_t anim;
    std::memcpy(&anim, rdram + motion + 0x90u, 4);
    SkillAnims &cur = g_skillAnims[g_skillCur];
    bool again = false; // avanco unico (ex.: o da troca de animacao 0x866450) nao e adiantado: so os que se repetem
    for (const SkillAnim &p : cur.prev)
        if (p.motion == motion && p.ra == ra && p.anim == anim)
            again = true;
    cur.list.push_back({motion, delta, a2, anim, ra, again});
    // o tick anda o passo inteiro menos o que os quadros parciais ja adiantaram neste motion (com o mesmo anim)
    int32_t step = static_cast<int32_t>(delta);
    if (auto it = g_skillPre.find(motion); it != g_skillPre.end())
    {
        if (it->second.anim == anim && it->second.pre > 0 && it->second.pre < step)
            step -= it->second.pre;
        g_skillPre.erase(it);
    }
    if (FILE *f = skillLog())
        std::fprintf(f, "    anim motion=%06x delta=%u a2=%u ra=%06x passo=%d\n", motion, delta, a2, ra, step);
    return step;
}
// update completo forcado (uma vez) depois de um tick com hit do skill ou golpe final da ComboBase
uint32_t g_skillForce = 0;
void un5FpsSkillForceNow(uint32_t skill)
{
    g_skillForce = skill;
}
// a motion request of the skill (0x7abd30: which 0 = its own motion, 1 = the other's) is being applied: a full update
// when what is asked for is new, since the last vsync (`held` is what the trigger has now)
void un5FpsSkillTrigger(uint32_t skill, int which, uint32_t held, uint32_t asked)
{
    static std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> s_last;
    if (s_last.size() > 64)
        s_last.clear();
    auto &l = s_last[skill * 2u + static_cast<uint32_t>(which)];
    const bool same = l.second == asked && l.first && g_un5FpsVsyncTick - l.first <= 1u;
    l = {g_un5FpsVsyncTick, asked};
    if (held != asked && !same)
        un5FpsSkillForceNow(skill);
}
// Objetos de jutsu que rodam inteiros na grade de 30 fps (furacao da Temari TS): cada funcao (site) roda no maximo uma
// vez a cada k quadros do jogo, contados da ultima vez que rodou; no update a animacao anda o passo inteiro
// (g_un5FpsAnimFull).
void un5FpsObjEnd();
namespace
{
    struct ObjOwner
    {
        uint32_t skill;
        uint64_t last[4] = {~0ull, ~0ull, ~0ull, ~0ull}; // ultimo quadro do jogo em que cada site rodou
        int32_t pend = 0;   // hit delay pendente (-N, flag 4) visto no alvo (+0x9D4) fora do passo do objeto
        int32_t hold = 0;   // -N gravado pelo proprio passo (0x22bea0 em 0x798958): esse o jogo troca antes do passo seguinte
        int32_t holdN = 0;  // N do ultimo segurar e passos desde ele
        int32_t runs = 0;
    };
    std::unordered_map<uint32_t, ObjOwner> g_objBorn; // objeto -> dono e sites
    int g_objOpen = 0;
}
void un5FpsObjTrack(uint32_t obj, uint32_t skill)
{
    if (g_objBorn.size() > 256)
        g_objBorn.clear();
    g_objBorn[obj & 0x01FFFFFFu] = ObjOwner{skill & 0x01FFFFFFu};
}
int un5FpsObjTracked(uint32_t obj)
{
    return g_objBorn.count(obj & 0x01FFFFFFu) ? 1 : 0;
}
// acompanhado pelo jutsu que o criou (furacao da Temari, 0x8662e4); os do 0x7986d0 entram com dono 0
int un5FpsObjOwned(uint32_t obj)
{
    auto it = g_objBorn.find(obj & 0x01FFFFFFu);
    return it != g_objBorn.end() && it->second.skill ? 1 : 0;
}
// [diag] PS2_UN5_ACTLOG=1
void un5FpsActLog(const uint8_t *rdram, uint32_t obj, uint32_t fn)
{
    static const bool s_on = std::getenv("PS2_UN5_ACTLOG") != nullptr;
    if (!s_on)
        return;
    obj &= 0x01FFFFFFu;
    uint32_t vt, st;
    int16_t wait, age, n294, n298;
    float dt, pos[4];
    std::memcpy(&vt, rdram + obj + 0x50u, 4);
    std::memcpy(&st, rdram + obj + 0x80u, 4);
    std::memcpy(&wait, rdram + obj + 0x84u, 2);
    std::memcpy(&age, rdram + obj + 0x200u, 2);
    std::memcpy(&n294, rdram + obj + 0x294u, 2);
    std::memcpy(&n298, rdram + obj + 0x298u, 2);
    std::memcpy(&dt, rdram + obj + 0x278u, 4);
    std::memcpy(pos, rdram + obj + 0x30u, 16);
    std::fprintf(stderr, "[act] f %llu %06x vt %06x fn %06x +80 %x wait %d age %d %d %d dt %.3f pos %.1f %.1f %.1f\n",
                 (unsigned long long)g_ps2GameFrames.load(std::memory_order_relaxed), obj, vt, fn, st, wait, age, n294, n298, dt, pos[0], pos[1], pos[2]);
}
// What a jutsu or one of its objects adds to its accumulator (they step when it reaches 1.0) with its owner in
// real time (1AC = 1/k): exactly what makes the step fall on the last vsync of each 30 fps frame. With another
// time scale (slow motion) the game's own sum.
int un5FpsFrameStep();
float un5FpsGridAcc(const uint8_t *rdram, uint32_t accAddr, float dt, bool first)
{
    static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_FPS_SKGRID"); return !(e && e[0] == '0'); }();
    if (!s_on || !g_un5FpsShift || g_un5FpsSkill != 2 || dt != 1.0f / static_cast<float>(1 << g_un5FpsShift))
        return dt;
    float acc;
    std::memcpy(&acc, rdram + (accAddr & 0x01FFFFFFu), 4);
    if (!(acc >= 0.0f && acc < 1.0f))
        return dt;
    // in a 30 fps frame the fighters' hits are resolved, then they move and are animated, then the jutsus step: the last
    // vsync of the frame (on the first the owner's animation is between two frames, and it ended before the 4th blow of
    // GAV001). `first`: the objects that look at their contacts themselves, which last one vsync (Shikamaru's paper bombs): with the hits.
    const uint64_t k = 1ull << g_un5FpsShift;
    if (g_ps2GameFrames.load(std::memory_order_relaxed) % k == (first ? 0u : k - 1u))
        return 1.0f - acc;
    return acc + dt < 1.0f ? dt : 0.0f;
}
static const bool g_objGrid = [] { const char *e = std::getenv("PS2_UN5_FPS_OBJGRID"); return !(e && e[0] == '0'); }();
int un5FpsObjRun(uint32_t obj, int site)
{
    if (!g_un5FpsShift || site < 0 || site > 3)
        return 1;
    auto it = g_objBorn.find(obj & 0x01FFFFFFu);
    if (it == g_objBorn.end())
        return 1;
    const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
    uint64_t &last = it->second.last[site];
    int r = 1;
    if (last == f)
        r = 1; // mais de uma chamada no mesmo quadro
    else if (site == 2 && g_objGrid)
    {
        // on the grid of the hit pipeline (hit stop, reactions), not on one of its own from the object's first
        // frame: half of the objects stepped between two grid frames, saw the victim's pending stop already started, and
        // the second blow was lost (JRB001's rock, GAV001)
        r = un5FpsFrameStep();
        if (r)
            last = f;
    }
    else if (last != ~0ull && f - last < (1ull << g_un5FpsShift) && f >= last)
        r = 0;
    else
        last = f;
    return r;
}
int un5FpsObjRanNow(uint32_t obj, int site)
{
    if (!g_un5FpsShift || site < 0 || site > 3)
        return 1;
    auto it = g_objBorn.find(obj & 0x01FFFFFFu);
    if (it == g_objBorn.end())
        return 1;
    return it->second.last[site] == g_ps2GameFrames.load(std::memory_order_relaxed) ? 1 : 0;
}
int un5FpsObjBegin(uint32_t obj)
{
    un5FpsObjEnd();
    if (!un5FpsObjRun(obj, 0))
        return 0;
    if (g_un5FpsShift && un5FpsObjTracked(obj))
    {
        g_objOpen = 1;
        ++g_un5FpsAnimFull;
    }
    return 1;
}
// Objetos de jutsu com o update proprio (slot 21) sem o acumulador da base 0x7992a0 (+0xADC += 1AC do dono +0x944,
// a logica so roda ao passar de 1.0): o atraso +0xAD8 desconta por chamada e o update (slot 2) e os contadores
// (slot 4, pela flag +0xAE4 bit 0) rodavam a todo vsync. 1 = roda a logica neste quadro; 0 = pula (flag de pulo ligada).
int un5FpsObjStep(uint8_t *rdram, uint32_t obj, int first)
{
    obj &= 0x01FFFFFFu;
    if (!g_un5FpsShift || !obj || obj >= 0x2000000u - 0xB00u)
        return 1;
    uint32_t owner;
    std::memcpy(&owner, rdram + obj + 0x944u, 4);
    owner &= 0x01FFFFFFu;
    if (!owner || owner >= 0x2000000u - 0x200u)
        return 1;
    float acc, dt;
    std::memcpy(&acc, rdram + obj + 0xADCu, 4);
    std::memcpy(&dt, rdram + owner + 0x1ACu, 4);
    if (!(acc >= 0.0f && acc < 4.0f))
        acc = 0.0f;
    acc += un5FpsGridAcc(rdram, obj + 0xADCu, dt, first != 0);
    const int run = acc >= 0.999f;
    if (run)
        acc -= 1.0f;
    if (acc < 0.0f)
        acc = 0.0f;
    std::memcpy(rdram + obj + 0xADCu, &acc, 4);
    if (!run)
        rdram[obj + 0xAE4u] |= 1u;
    return run;
}
// [diag] PS2_UN5_SKILLLOG=1: chamada de uma funcao de objeto de jutsu (vtables ccSkillObj*) com quem chamou
void un5FpsObjDiag(uint8_t *rdram, uint32_t fn, uint32_t obj, uint32_t ra)
{
    FILE *f = skillLog();
    obj &= 0x01FFFFFFu;
    if (!f || !obj || obj >= 0x2000000u - 0xC60u)
        return;
    int32_t life, st, t930;
    uint32_t vt;
    float q[3];
    std::memcpy(&vt, rdram + obj + 0x110u, 4);
    std::memcpy(&life, rdram + obj + 0x60u, 4);
    std::memcpy(&st, rdram + obj + 0x64u, 4);
    std::memcpy(&t930, rdram + obj + 0x930u, 4);
    std::memcpy(q, rdram + obj + 0x30u, 12);
    int32_t ch[2][2] = {}; // dono (+0x944) e alvo (+0x9d4): +0x230 (inteiro do hit delay) e flags +0x226
    for (int i = 0; i < 2; ++i)
    {
        uint32_t c;
        std::memcpy(&c, rdram + obj + (i ? 0x9D4u : 0x944u), 4);
        c &= 0x01FFFFFFu;
        if (c && c < 0x2000000u - 0x300u)
        {
            std::memcpy(&ch[i][0], rdram + c + 0x230u, 4);
            uint16_t fl;
            std::memcpy(&fl, rdram + c + 0x226u, 2);
            ch[i][1] = fl;
        }
    }
    int32_t ad8;
    std::memcpy(&ad8, rdram + obj + 0xAD8u, 4);
    std::fprintf(f, "  objfn v%llu f%llu fn=%06x o=%06x vt=%06x ra=%06x vida %d est %d t930 %d pos %.1f %.1f %.1f | dono 230 %d fl %x alvo 230 %d fl %x ad8 %d ae4 %x a20 %x\n",
                 static_cast<unsigned long long>(g_un5FpsVsyncTick),
                 static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), fn, obj, vt & 0x01FFFFFFu,
                 ra & 0x01FFFFFFu, life, st, t930, q[0], q[1], q[2], ch[0][0], ch[0][1], ch[1][0], ch[1][1], ad8,
                 rdram[obj + 0xAE4u], rdram[obj + 0xA20u]);
}
void un5FpsObjEnd()
{
    if (g_objOpen)
    {
        g_objOpen = 0;
        --g_un5FpsAnimFull;
    }
}
// Hit de objeto de jutsu (buffer 0x8f1c50) na vitima: o timer +0x224 gravado no passo anterior como -N pendente (flag 4
// em +0x226: o segurar de 1 quadro 0x22bea0 ou o hit delay -4 da reacao) e ja trocado para +N pelo update do personagem
// num quadro intermediario volta ao -N pendente, como o proximo passo o ve em 30 fps (com +N a resolucao 0x2262b0 nao
// chamava a reacao: so 1 hit, depois 1 de cada 2, e dano menor).
void un5FpsSkillObjHitPre(uint8_t *rdram, uint32_t victim)
{
    victim &= 0x01FFFFFFu;
    if (!g_un5FpsShift || !g_un5FpsSkill || victim >= 0x2000000u - 0x400u)
        return;
    int32_t t;
    uint16_t fl;
    std::memcpy(&t, rdram + victim + 0x230u, 4);
    std::memcpy(&fl, rdram + victim + 0x226u, 2);
    if (t <= 0 || (fl & 4u))
        return;
    const int32_t m1 = -t; // o -N do segurar (1) ou do hit delay da reacao (4) antes da troca
    const float f = static_cast<float>(m1), z = 0.0f;
    fl = static_cast<uint16_t>(((fl | 3u) & 0xFFF3u) | 4u);
    std::memcpy(rdram + victim + 0x226u, &fl, 2);
    std::memcpy(rdram + victim + 0x230u, &m1, 4);
    std::memcpy(rdram + victim + 0x22Cu, &m1, 4);
    std::memcpy(rdram + victim + 0x228u, &m1, 4);
    std::memcpy(rdram + victim + 0x23Cu, &f, 4);
    std::memcpy(rdram + victim + 0x238u, &f, 4);
    std::memcpy(rdram + victim + 0x234u, &f, 4);
    std::memcpy(rdram + victim + 0x240u, &z, 4);
}
// Alvo dos objetos de jutsu na grade de 30 fps (os do 0x7986d0, dono 0): em 30 fps o hit delay que a reacao deixa
// pendente na vitima (-4 da cobra do Orochimaru, -99 da bola de fogo do Itachi) continua -N ate o passo seguinte do
// objeto e o teste 0x22be70 (+0x230 > 0) nao bloqueia; so o segurar -1 do proprio passo (0x22bea0) vira +1 e bloqueia um
// passo (hit a cada 2 passos). Em 60/120 o update da vitima no vsync intermediario trocava o pendente para +N e
// bloqueava N quadros (16 hits em vez de 20 e sem o lancamento; bola de fogo parava de bater). Chamada a todo vsync na
// entrada do 0x7986d0 (run = o passo roda agora): fora do passo guarda o pendente visto; no passo, se ele foi trocado,
// volta ao -N pendente.
void un5FpsObjTargetSync(uint8_t *rdram, uint32_t obj, int run)
{
    obj &= 0x01FFFFFFu;
    if (!g_un5FpsShift || obj >= 0x2000000u - 0xA00u)
        return;
    auto it = g_objBorn.find(obj);
    if (it == g_objBorn.end() || it->second.skill)
        return;
    uint32_t c;
    std::memcpy(&c, rdram + obj + 0x9D4u, 4);
    c &= 0x01FFFFFFu;
    if (!c || c >= 0x2000000u - 0x400u)
        return;
    int32_t t;
    uint16_t fl;
    std::memcpy(&t, rdram + c + 0x230u, 4);
    std::memcpy(&fl, rdram + c + 0x226u, 2);
    ObjOwner &o = it->second;
    if (!run)
    {
        if ((fl & 4u) && t < 0 && t != o.hold)
            o.pend = t;
        if (o.hold && !((fl & 4u) && t == o.hold))
            o.hold = 0; // o segurar ja foi trocado (ou sobrescrito): o proximo pendente e da reacao
        return;
    }
    // the count of the hold waits for the end of the victim's hit stop (+0x200 block): let go before it, the second blow of
    // Kabuto's dead soldier came inside the pause of the first and was lost
    int32_t stop;
    std::memcpy(&stop, rdram + c + 0x20Cu, 4);
    if (stop == 0)
        ++o.runs;
    if (o.pend < 0 && !(fl & 4u) && t > 0 && t <= -o.pend && t >= -o.pend - (1 << g_un5FpsShift))
    {
        t = -o.pend;
        std::memcpy(rdram + c + 0x230u, &t, 4);
        un5FpsSkillObjHitPre(rdram, c); // grava -N pendente (flag 4)
    }
    else if (stop == 0 && o.pend == 0 && o.holdN > 0 && o.runs >= o.holdN + 2 && !(fl & 4u) && t > 0 && t <= o.holdN)
    {
        // so o segurar do passo: em 30 fps ele (-N, trocado para +N e contado 1.0 por quadro) chega a 0 no passo N + 2
        // (areia do Gaara: hit a cada 3 quadros); em 60/120 a troca e a contagem 1/k acabavam um quadro depois (4)
        const int32_t z = 0;
        const float zf = 0.0f;
        std::memcpy(rdram + c + 0x230u, &z, 4);
        std::memcpy(rdram + c + 0x22Cu, &z, 4);
        std::memcpy(rdram + c + 0x228u, &z, 4);
        std::memcpy(rdram + c + 0x234u, &zf, 4);
        std::memcpy(rdram + c + 0x238u, &zf, 4);
        std::memcpy(rdram + c + 0x23Cu, &zf, 4);
        std::memcpy(rdram + c + 0x240u, &zf, 4);
        o.holdN = 0;
    }
    o.pend = 0;
}
void un5FpsObjHold(uint32_t obj, int32_t n) // 0x798958: 0x22bea0(alvo, n, 1) do passo
{
    auto it = g_objBorn.find(obj & 0x01FFFFFFu);
    if (it != g_objBorn.end())
    {
        it->second.hold = n > 0 ? -n : 0;
        it->second.holdN = n > 0 ? n : 0;
        it->second.runs = 0;
    }
}
// Animacao dos objetos de jutsu (update slot 5/slot 2 chamado no passo de 30 fps pelo acumulador de 1AC): no passo os
// avancos 0x1bf9a0 andam o quadro inteiro (sem isso, meio passo a 30 Hz: tsunami de areia do Gaara e cobras do
// Orochimaru na metade da velocidade). Fechado por un5FpsObjEnd.
void un5FpsObjAnimOpen(uint8_t *rdram, uint32_t obj, int base)
{
    un5FpsObjEnd();
    obj &= 0x01FFFFFFu;
    if (!g_un5FpsShift || obj >= 0x2000000u - 0xB00u)
        return;
    // base com +0x948 != 0: sem o acumulador, roda a todo vsync (meio passo e o certo)
    if (base && (rdram[obj + 0x948u] | rdram[obj + 0x949u] | rdram[obj + 0x94Au] | rdram[obj + 0x94Bu]))
        return;
    g_objOpen = 1;
    ++g_un5FpsAnimFull;
}
// 1AC (+0x1AC) do personagem do jutsu (o dono, skill+0x31C); 1.0 sem personagem
float un5FpsCharDt(uint8_t *rdram, uint32_t ch)
{
    ch &= 0x01FFFFFFu;
    if (!ch || ch >= 0x2000000u - 0x200u)
        return 1.0f;
    float f;
    std::memcpy(&f, rdram + ch + 0x1ACu, 4);
    return f;
}
std::vector<uint32_t> g_skillNew; // criados e ainda sem update (primeiro update completo)
void un5FpsSkillNew(uint32_t skill)
{
    if (g_skillNew.size() >= 16) // criados sem nunca rodar o update
        g_skillNew.erase(g_skillNew.begin());
    g_skillNew.push_back(skill);
    g_skillAnims.erase(skill); // endereco reaproveitado de um skill antigo
}
int un5FpsSkillForceFull(uint32_t skill)
{
    if (auto it = std::find(g_skillNew.begin(), g_skillNew.end(), skill); it != g_skillNew.end())
    {
        g_skillNew.erase(it);
        return 1;
    }
    if (!skill || g_skillForce != skill)
        return 0;
    g_skillForce = 0;
    return 1;
}
void un5FpsSkillDiag(uint8_t *rdram, int tag, uint32_t skill, uint32_t a1, uint32_t a2, uint32_t a3)
{
    if (tag == 5 && a1 == 10u) // golpe final da ComboBase (0x7b45a0, $s2 = this)
        g_skillForce = skill;
    FILE *f = skillLog();
    if (!f || !rdram)
        return;
    if (tag >= 4)
    {
        std::fprintf(f, "  v%llu f%llu %s skill=%06x %08x %08x %08x\n", static_cast<unsigned long long>(g_un5FpsVsyncTick),
                     static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)),
                     tag == 4 ? "combo-valida(aceito,idx,val)" : tag == 5 ? "combo-evento(tipo)" : "msg(ra=skill,id,codigo,obj)", skill, a1, a2, a3);
        std::fflush(f);
        return;
    }
    if (skill >= 0x2000000u - 0x600u)
        return;
    int32_t id, fr, ph;
    std::memcpy(&id, rdram + skill + 0x56Cu, 4);
    std::memcpy(&fr, rdram + skill + 4u, 4);
    std::memcpy(&ph, rdram + skill + 8u, 4);
    std::fprintf(f, "  v%llu hit%s skill=%06x id=%d fase=%d q=%d a1=%06x a2=%06x hit=%06x\n",
                 static_cast<unsigned long long>(g_un5FpsVsyncTick), tag == 1 ? "Combo" : "Skill", skill, id, ph, fr,
                 a1, a2, a3);
    std::fflush(f);
}
int un5FpsSkillTick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t skill, int full)
{
    static int s_open = 0;
    if (full < 0)
    {
        un5FpsSkillClock(rdram, 0, 0);
        if (s_open == 1)
            --g_un5FpsAnimFull;
        s_open = 0;
        g_skillCur = 0;
        g_un5FpsSkillRec = 0;
        return 0;
    }
    const bool on = g_un5FpsSkill && g_un5FpsShift;
    g_skillLastVsync = g_un5FpsVsyncTick;
    auto it = g_skillAnims.find(skill);
    const bool resuming = !full && it != g_skillAnims.end() && it->second.replaying;
    if (FILE *f = skillLog(); f && !resuming && rdram && skill && skill < 0x2000000u - 0x600u)
    {
        int32_t id, fr, ph;
        float acc;
        std::memcpy(&id, rdram + skill + 0x56Cu, 4);
        std::memcpy(&acc, rdram + skill + 0x1E4u, 4);
        std::memcpy(&fr, rdram + skill + 4u, 4);
        std::memcpy(&ph, rdram + skill + 8u, 4);
        float p[6] = {}; // posicao (+0x30) do dono (+0x31C) e do outro (+0x4CC)
        for (int c = 0; c < 2; ++c)
        {
            uint32_t ch;
            std::memcpy(&ch, rdram + skill + (c ? 0x4CCu : 0x31Cu), 4);
            ch &= 0x01FFFFFFu;
            if (ch && ch < 0x2000000u - 0x40u)
                std::memcpy(&p[c * 3], rdram + ch + 0x30u, 12);
        }
        std::fprintf(f, "v%llu f%llu skill=%06x id=%d acc=%.3f %s fase=%d q=%d shift=%d modo=%d | dono %.1f %.1f %.1f | outro %.1f %.1f %.1f\n",
                     static_cast<unsigned long long>(g_un5FpsVsyncTick),
                     static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), skill, id, acc,
                     full ? "TICK" : "parcial", ph, fr, g_un5FpsShift, g_un5FpsSkill, p[0], p[1], p[2], p[3], p[4], p[5]);
        if (uint32_t vc; std::memcpy(&vc, rdram + skill + 0x4CCu, 4), vc &= 0x01FFFFFFu, vc && vc < 0x2000000u - 0x1000u) // [diag] vitima
        {
            int16_t s18e, s190;
            int32_t t20c, t230, e5c;
            float vx, vy, f1ac;
            std::memcpy(&s18e, rdram + vc + 0x18Eu, 2);
            std::memcpy(&s190, rdram + vc + 0x190u, 2);
            std::memcpy(&t20c, rdram + vc + 0x20Cu, 4);
            std::memcpy(&t230, rdram + vc + 0x230u, 4);
            std::memcpy(&e5c, rdram + vc + 0xE5Cu, 4);
            std::memcpy(&vx, rdram + vc + 0x994u, 4);
            std::memcpy(&vy, rdram + vc + 0x998u, 4);
            std::memcpy(&f1ac, rdram + vc + 0x1ACu, 4);
            std::fprintf(f, "    vitima %06x st %d/%x t200 %d t224 %d e5c %d v %.2f %.2f 1AC %.3f\n", vc, s18e, static_cast<uint16_t>(s190), t20c,
                         t230, e5c, vx, vy, f1ac);
        }
        { // motion do skill (+0x320), gatilho +0x358, pedido +0x16C, flag +0xF06
            uint32_t m, tr, fr = 0, nf = 0;
            uint16_t sp = 0;
            std::memcpy(&m, rdram + skill + 0x320u, 4);
            std::memcpy(&tr, rdram + skill + 0x358u, 4);
            m &= 0x01FFFFFFu;
            if (m && m < 0x2000000u - 0x100u)
            {
                std::memcpy(&fr, rdram + m + 0xF0u, 4);
                std::memcpy(&sp, rdram + m + 0x94u, 2);
                uint32_t an;
                std::memcpy(&an, rdram + m + 0x90u, 4);
                an &= 0x01FFFFFFu;
                if (an && an < 0x2000000u - 0x10u)
                    std::memcpy(&nf, rdram + an + 0xCu, 4);
            }
            std::fprintf(f, "    skmo %06x quadro %.2f/%u vel %u gat %08x ped %02x f06 %u\n", m, fr / 256.0f, nf, sp, tr,
                         rdram[skill + 0x16Cu], rdram[skill + 0xF06u]);
        }
        for (const auto &ob : g_objBorn) // objetos do jutsu na grade de 30 fps: vida +0x60, estado +0x64, +0x90C, timer +0x930
        {
            const uint32_t o = ob.first;
            if (ob.second.skill != (skill & 0x01FFFFFFu) || o >= 0x2000000u - 0xC60u)
                continue;
            int32_t life, st, t930;
            float q[3];
            std::memcpy(&life, rdram + o + 0x60u, 4);
            std::memcpy(&st, rdram + o + 0x64u, 4);
            std::memcpy(&t930, rdram + o + 0x930u, 4);
            std::memcpy(q, rdram + o + 0x30u, 12);
            std::fprintf(f, "    obj %06x vida %d est %d 90c %02x c50 %u t930 %d pos %.1f %.1f %.1f\n", o, life, st,
                         rdram[o + 0x90Cu], rdram[o + 0xC50u], t930, q[0], q[1], q[2]);
        }
        std::fflush(f);
    }
    if (full)
    {
        if (on && !s_open)
        {
            if (g_un5FpsSkill == 1)
            {
                s_open = 1;
                ++g_un5FpsAnimFull;
            }
            else
            {
                s_open = 2;
                g_skillCur = skill;
                SkillAnims &sa = g_skillAnims[skill];
                sa.prev.swap(sa.list);
                sa.list.clear();
                sa.next = 0;
                sa.replaying = false;
                g_un5FpsSkillRec = 1;
            }
        }
        return 0;
    }
    // quadro parcial: repete os avancos do ultimo tick deste skill (cada um anda 1/k pelo avanco central). A chamada vai
    // pelo despacho do runtime com retorno em 0x7aded8 (este ponto): numa troca de thread no meio, a funcao sai (1) e,
    // na volta, este ponto roda de novo e segue do avanco seguinte. O codigo depois daqui so usa $s2 (preservado).
    if (!on || g_un5FpsSkill != 2 || !ctx || !runtime || g_un5FpsAnimFull || it == g_skillAnims.end())
        return 0;
    SkillAnims &sa = it->second;
    if (!sa.replaying)
    {
        sa.next = 0;
        sa.replaying = true;
    }
    while (sa.next < sa.list.size())
    {
        const SkillAnim e = sa.list[sa.next++];
        if (!e.again)
            continue;
        uint32_t anim;
        std::memcpy(&anim, rdram + e.motion + 0x90u, 4);
        if (anim != e.anim || !anim) // motion trocado ou liberado depois do tick
            continue;
        SkillPre &pr = g_skillPre[e.motion];
        if (pr.anim != anim)
            pr = {anim, 0};
        const int32_t half = static_cast<int32_t>(e.delta >> g_un5FpsShift);
        uint32_t cur; // quadro atual (8.8): o adiantado nao pode cruzar um quadro inteiro (eventos e fim ficam no tick)
        std::memcpy(&cur, rdram + e.motion + 0xF0u, 4);
        if (pr.pre + half >= static_cast<int32_t>(e.delta) || half <= 0 ||
            ((cur + static_cast<uint32_t>(half)) >> 8) != (cur >> 8))
            continue;
        pr.pre += half;
        ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(e.motion));
        ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(e.delta));
        ctx->r[6] = _mm_set_epi64x(0, static_cast<int64_t>(e.a2));
        ctx->r[31] = _mm_set_epi64x(0, static_cast<int64_t>(0x7ADED8u));
        ctx->pc = 0x001BF9A0u;
        // A jutsu hides a piece of its model by zeroing the axes of its root bone after each step (matrix at
        // +0x40, +0x8D = to be recomputed): Crimson Splash folds the body's own four tails away and draws another four. The
        // advance writes the bone again, so the piece was back on every vsync between two steps, flickering: it is folded again.
        const uint32_t parts = READ32(e.motion + 0x100u), count = parts ? READ32(anim + 0x1Cu) : 0u;
        std::vector<uint32_t> folded;
        for (uint32_t i = 0; i < count && i < 1024u; ++i)
        {
            const uint32_t bone = READ32(parts + i * 0x10u) & 0x01FFFFFFu;
            if ((READ32(parts + i * 0x10u + 8u) & 0xFFFFu) != 0x100u || bone < 0x100000u || bone > 0x1FFFF00u)
                continue;
            static const uint8_t kZero[0x30] = {};
            if (std::memcmp(rdram + bone + 0x40u, kZero, sizeof kZero) == 0)
                folded.push_back(bone);
        }
        if (!runtime->dispatchGuestBranch(rdram, ctx, 0x001BF9A0u, 0x7ADED4u, 0x7ADED8u,
                                          PS2Runtime::GuestBranchKind::IndirectCall, "JAL"))
            return 1;
        for (const uint32_t bone : folded)
        {
            std::memset(rdram + bone + 0x40u, 0, 0x30u);
            rdram[bone + 0x8Du] = 1;
        }
    }
    sa.replaying = false;
    ctx->pc = 0x7ADED8u;
    return 0;
}
// Jutsu cut-in 0x88c070 on a vsync between two 30 fps frames: only the portraits' animation advances
// (bands at +0x450, 0x1C0 apart: +0 the animation object, +0x110 playing; the object's +0xF0 = still playing).
void un5FpsCutInAnim(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    GuestCallScope keep(ctx);
    const uint32_t self = GPR_U32(ctx, 4);
    for (uint32_t band = 0; band < 2; ++band)
    {
        const uint32_t b = self + 0x450u + band * 0x1C0u;
        const uint32_t obj = READ32(b);
        if (!obj || static_cast<int32_t>(READ32(b + 0x170u)) < 0 || READ8(b + 0x110u) == 0)
            continue;
        ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(obj));
        ctx->r[31] = _mm_set_epi64x(0, static_cast<int64_t>(0x88C420u));
        ctx->pc = 0x00888940u;
        runtime->dispatchGuestBranch(rdram, ctx, 0x00888940u, 0x88C418u, 0x88C420u, PS2Runtime::GuestBranchKind::IndirectCall, "JAL");
        WRITE8(b + 0x110u, READ8(obj + 0xF0u));
    }
}
// Update of a thing thrown in a fight, called by the list's tick (0x74b4c4, jalr $t9; the thing in $s2). The 99
// classes made on 0x743030 steer to their target, add forces, count and play sounds per call. At 60 / 120 fps the whole
// update runs on the first vsync of each 30 fps frame with a whole step (its +0x278 and the time of its side, 1/k, are 1
// meanwhile); on each vsync the picture (matrix, model, effect) is made at a place between the last step's and this one's.
namespace
{
    struct Thrown
    {
        uint32_t obj;
        uint64_t at;                  // frame of its last step
        float from[9], to[9];         // +0x30..38, angles +0xE0..E8, +0x1E8, +0x1EC, spare
        float shown[9];               // what is in the object now, between two steps
        bool held = false;
    };
    std::unordered_map<uint32_t, Thrown> g_thrown;
    int g_actorAnimHold = 0;
    constexpr uint32_t kThrownFld[8] = {0x30u, 0x34u, 0x38u, 0xE0u, 0xE4u, 0xE8u, 0x1E8u, 0x1ECu};
    void thrownRead(const uint8_t *rdram, uint32_t o, float *v)
    {
        for (int i = 0; i < 8; ++i)
            std::memcpy(&v[i], rdram + o + kThrownFld[i], 4);
    }
    void thrownWrite(uint8_t *rdram, uint32_t o, const float *v)
    {
        for (int i = 0; i < 8; ++i)
            std::memcpy(rdram + o + kThrownFld[i], &v[i], 4);
    }
    void scaleF(uint8_t *rdram, uint32_t a, float k)
    {
        float f;
        std::memcpy(&f, rdram + a, 4);
        f *= k;
        std::memcpy(rdram + a, &f, 4);
    }
    void guestCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t fn, uint32_t a0)
    {
        ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(a0)));
        ctx->r[31] = _mm_set_epi64x(0, static_cast<int64_t>(0x74B4CCu));
        ctx->pc = fn;
        runtime->dispatchGuestBranch(rdram, ctx, fn, 0x74B4C4u, 0x74B4CCu, PS2Runtime::GuestBranchKind::IndirectCall, "JALR");
    }
}
int un5FpsActorAnimHeld() { return g_actorAnimHold; }
void un5FpsActLog(const uint8_t *rdram, uint32_t obj, uint32_t fn);
static int actorUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0 = over
{
    static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_FPS_THROWN"); return !(e && e[0] == '0'); }();
    const uint32_t self = GPR_U32(ctx, 18), fn = GPR_U32(ctx, 25), o = self & 0x01FFFFFFu;
    const uint32_t vt = READ32(self + 0x50u);
    if (!s_on || !g_un5FpsShift || !g_un5FpsActorDt || READ32(vt + 0x10u) != 0x71EBB0u || fn < 0x740000u || fn >= 0x790000u)
    {
        un5FpsActLog(rdram, self, fn);
        guestCall(rdram, ctx, runtime, fn, self);
        return GPR_U32(ctx, 2) != 0u;
    }
    const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed), k = 1ull << g_un5FpsShift;
    const float kf = static_cast<float>(k);
    // The place in between stays in the object until its next update: what follows it (the glow around a thrown shuriken)
    // reads it later in the frame, and with the end of the step back there at once it flew ahead of the shuriken. The step
    // itself starts from the real place (fields somebody else changed meanwhile are left as they are).
    if (auto h = g_thrown.find(o); h != g_thrown.end() && h->second.held)
    {
        for (int i = 0; i < 8; ++i)
        {
            float now;
            std::memcpy(&now, rdram + o + kThrownFld[i], 4);
            if (std::memcmp(&now, &h->second.shown[i], 4) == 0)
                std::memcpy(rdram + o + kThrownFld[i], &h->second.to[i], 4);
        }
        h->second.held = false;
    }
    if (un5FpsFrameStep())
    {
        un5FpsActLog(rdram, self, fn);
        Thrown t{};
        t.obj = o;
        t.at = f;
        thrownRead(rdram, o, t.from);
        const uint32_t side = READ32(GPR_U32(ctx, 28) + 0x50u) & 0x01FFFFFFu;
        scaleF(rdram, o + 0x278u, kf);
        scaleF(rdram, side + 0xC8u, kf);
        scaleF(rdram, side + 0xCCu, kf);
        g_un5FpsActorDt = 0;
        guestCall(rdram, ctx, runtime, fn, self);
        g_un5FpsActorDt = 1;
        scaleF(rdram, side + 0xC8u, 1.0f / kf);
        scaleF(rdram, side + 0xCCu, 1.0f / kf);
        scaleF(rdram, o + 0x278u, 1.0f / kf);
        if (GPR_U32(ctx, 2) == 0u)
        {
            g_thrown.erase(o);        // the caller deletes it
            return 0;
        }
        thrownRead(rdram, o, t.to);
        g_thrown[o] = t;
    }
    const int16_t state = static_cast<int16_t>(READ16(self + 0x7Eu));
    auto it = g_thrown.find(o);
    if (it != g_thrown.end() && f - it->second.at < k && static_cast<int16_t>(READ16(self + 0x84u)) <= 0 && READ8(self + 0x89u) && state != 6 && state != 7)
    {
        GuestCallScope keep(ctx);
        Thrown &t = it->second;
        const float u = static_cast<float>(f - t.at + 1u) / kf;
        float v[9];
        for (int i = 0; i < 8; ++i)
        {
            float d = t.to[i] - t.from[i];
            if (i >= 3 && i <= 5)     // angles: the short way
                d = std::remainder(d, 6.2831853f);
            v[i] = std::fabs(d) < 400.0f ? t.to[i] - d * (1.0f - u) : t.to[i];
        }
        thrownRead(rdram, o, t.to);
        thrownWrite(rdram, o, v);
        std::memcpy(t.shown, v, sizeof v);
        t.held = true;
        guestCall(rdram, ctx, runtime, READ32(vt + 0x4Cu), self);
        g_actorAnimHold = f == t.at;  // the update itself moved the model's animation on
        guestCall(rdram, ctx, runtime, 0x742E90u, self);
        g_actorAnimHold = 0;
        if (state == 2)
            guestCall(rdram, ctx, runtime, READ32(vt + 0x2Cu), self);
    }
    return 1;
}
static int g_actorGone = 0;
int un5FpsActorGone() { return g_actorGone; }
void un5FpsActorUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    GuestNoPreempt hold;
    g_actorGone = !actorUpdate(rdram, ctx, runtime);
    SET_GPR_S32(ctx, 25, 0x71EBB0);
}
int un5FpsObjTracked(uint32_t obj); // acima: objeto de jutsu na grade de 30 fps
int un5FpsHitStep(); // abaixo: 1 = o pipeline de hit anda neste vsync
int un5FpsMoveLate(uint8_t *rdram, uint32_t fallback, uint32_t block, int32_t n)
{
    if (!g_un5FpsMove || !g_un5FpsShift || !fallback || !rdram)
        return 0;
    block &= 0x01FFFFFFu;
    float prev, cur;
    std::memcpy(&prev, rdram + block + 0x10u, sizeof(prev));
    std::memcpy(&cur, rdram + block + 0x14u, sizeof(cur));
    const float fn = static_cast<float>(n);
    return prev <= fn && fn < cur ? 1 : 0;
}

namespace
{
    constexpr uint32_t kBtlModeAddr = 0x6C6D20u; // "BTL" no cabecalho do overlay da luta carregado
    constexpr uint32_t kUjManagerAddr = 0x617E2Cu; // gerenciador do Ultimate Jutsu (!= 0 durante o UJ)
    constexpr uint32_t kBattleStatusPtr = 0x617D20u; // ponteiro para o estado da luta (0 fora dela)
    constexpr uint32_t kTimerRateAddr = 0x6C532Cu; // desconto do relogio da luta por quadro
    constexpr uint32_t kTimerRateBase = 0x44444u;

    uint32_t g_disp = 0;      // objeto Disp (endereco do EE) da ultima chamada de Disp_SetVsyncsPerFrame
    uint32_t g_requested = 1; // vsyncs por quadro que o jogo pediu
    uint32_t g_written = 0;   // o que o controle deixou em Disp+1 (0 = nada ainda)
    bool g_uj = false;
    // UJ no ritmo escolhido com o stream a 25 quadros por segundo e interpolado (ujPlayHook): F1 > "Ultimate Jutsu
    // interpolado" (ps2VideoSettings().ujInterp), lido no comeco de cada UJ; desligado = 25 fps como no PAL.
    // PS2_UN5_UJ60=0 nem instala os hooks.
    bool g_uj60 = false;
    bool g_ujHooks = false;
    bool g_battle = false;
    uint32_t g_battleStatus = ~0u;
    int g_appliedUs = -1;
    uint8_t *g_rdram = nullptr;

    bool rd32(const uint8_t *ram, uint32_t addr, uint32_t &v)
    {
        if (!ram || addr < 0x1000u || addr + 4u > PS2_RAM_SIZE)
            return false;
        std::memcpy(&v, ram + addr, 4u);
        return true;
    }

    bool btlLoaded(const uint8_t *ram)
    {
        uint32_t mode = 0;
        return rd32(ram, kBtlModeAddr, mode) && (mode & 0xFFFFFFu) == ('B' | ('T' << 8) | ('L' << 16));
    }

    // overlay ETC carregado (Collection: o UJ do personagem toca com o ETC, usando a sobra do BTL na memoria)
    bool etcLoaded(const uint8_t *ram)
    {
        uint32_t magic = 0, id = 0;
        return rd32(ram, 0x6C6D00u, magic) && magic == 0x336F574Du && rd32(ram, 0x6C6D04u, id) && id == 3u;
    }

    bool inUltimateJutsu(const uint8_t *ram)
    {
        uint32_t mgr = 0;
        return (btlLoaded(ram) || etcLoaded(ram)) && rd32(ram, kUjManagerAddr, mgr) && mgr != 0u;
    }

    // sysGetBattleStatus: 0 fora da luta
    uint32_t battleStatus(const uint8_t *ram)
    {
        uint32_t p = 0, v = 0;
        if (!btlLoaded(ram) || !rd32(ram, kBattleStatusPtr, p) || p == 0u || !rd32(ram, p & 0x01FFFFFFu, v))
            return 0u;
        return v;
    }

    int wantedFps()
    {
        // PS2_UN5_FPS=30|60|120 manda (testes automaticos)
        static const int s_env = []
        {
            const char *e = std::getenv("PS2_UN5_FPS");
            return e ? std::atoi(e) : 0;
        }();
        // PS2_UN5_FPS_AT=segundos: ate esse tempo desde o boot fica em 30 (o tutorial do autoteste dessincroniza a 60)
        static const double s_at = []
        {
            const char *e = std::getenv("PS2_UN5_FPS_AT");
            return e ? std::atof(e) : 0.0;
        }();
        static const auto s_t0 = std::chrono::steady_clock::now();
        if (s_at > 0.0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count() < s_at)
            return 30;
        const int f = s_env > 0 ? s_env : ps2VideoSettings().fps.load(std::memory_order_relaxed);
        return f >= 120 ? 120 : (f >= 60 ? 60 : 30);
    }

    struct State
    {
        int shift;
        uint32_t vsyncs;
        uint32_t periodUs; // 0 = o do modo de video
        int fps;           // para a janela do F1
    };

    State current()
    {
        // [diag] PS2_UN5_UJ_KEEP=1: o UJ fica no ritmo escolhido (sem voltar a 25 fps)
        static const bool s_ujKeep = std::getenv("PS2_UN5_UJ_KEEP") != nullptr;
        if (g_requested == 2u && g_uj && !s_ujKeep && !g_uj60)
            return {0, 2u, 20000u, 25};
        static const bool s_battleOnly = []
        {
            const char *e = std::getenv("PS2_UN5_FPS_BATTLE_ONLY");
            return e && e[0] == '1';
        }();
        if (g_requested == 2u && (g_battle || !s_battleOnly))
        {
            switch (wantedFps())
            {
            case 120:
                return {2, 1u, 8333u, 120};
            case 60:
                return {1, 1u, 0u, 60};
            default:
                return {0, 2u, 0u, 30};
            }
        }
        return {0, g_requested, 0u, g_requested ? static_cast<int>(60u / g_requested) : 60};
    }

    int g_ujVsyncHz = 60;      // vsyncs por segundo agora (fps * vsyncs por quadro): o relogio do stream do UJ
    double g_ujStreamT = 0.0;  // tempo do stream do UJ pelo relogio, em quadros (com a fracao)

    void apply(const State &s)
    {
        g_ujVsyncHz = std::max(1, s.fps * static_cast<int>(s.vsyncs ? s.vsyncs : 1u));
        // o relogio da luta e iniciado com o desconto do fator daquela hora: acompanha a troca no meio da luta, no UJ e
        // quando o jogo pede os vsyncs por quadro depois de iniciar o relogio
        uint32_t rate = 0;
        if (g_rdram && rd32(g_rdram, kTimerRateAddr, rate) && rate != (kTimerRateBase >> s.shift) &&
            (rate == kTimerRateBase || rate == (kTimerRateBase >> 1) || rate == (kTimerRateBase >> 2)))
        {
            const uint32_t v = kTimerRateBase >> s.shift;
            std::memcpy(g_rdram + kTimerRateAddr, &v, 4u);
        }
        g_un5FpsShift = s.shift;
        if (g_disp && g_rdram && g_disp + 2u <= PS2_RAM_SIZE)
        {
            g_rdram[g_disp + 1u] = static_cast<uint8_t>(s.vsyncs);
            g_written = s.vsyncs;
        }
        if (static_cast<int>(s.periodUs) != g_appliedUs)
        {
            ps2SetVBlankOverrideUs(s.periodUs);
            g_appliedUs = static_cast<int>(s.periodUs);
        }
        ps2VideoSettings().activeFps.store(s.fps, std::memory_order_relaxed);
    }

    // [diag] PS2_UN5_UJLOG=1: un5_uj.log com as chamadas do avanco de animacao (0x1bf9a0) e do leitor de stream
    // (0x1b92c0) durante o Ultimate Jutsu (instalado no primeiro UJ, por cima da variante do modulo NTSC)
    PS2Runtime::RecompiledFunction g_ujAnimOrig = nullptr, g_ujStreamOrig = nullptr;
    FILE *g_ujLog = nullptr;
    uint32_t g_ujLogLines = 0;
    // UJ a 60/120 (g_uj60): no PAL o UJ inteiro (efeitos 0x368848/0x3689f4, personagens 0x733b44/0x781xxx, gerenciador
    // de efeitos) avanca o delta cheio por quadro de 25 fps; o ritmo normal do mod de fps (delta >> shift, 30 por
    // segundo) deixava efeitos e animacoes 20% fora do tempo do stream. Durante o UJ o delta efetivo vira delta * 25/fps,
    // com a sobra guardada por animacao; 0x1bf9dc ainda faz >> shift, entao o valor passado e o desejado << shift.
    std::unordered_map<uint32_t, uint32_t> g_ujAnimCarry; // sobra em 1/fps de unidade, por animacao
    int ujActiveFps(); // abaixo
    // [diag] PS2_UN5_MOTLOG=1: apertando F10, os proximos 120 quadros do jogo gravam em un5_mot.log cada desenho de
    // modelo (0x1bff50) e cada avanco/seek de animacao (0x1bf9a0 / 0x1bfd70) com o tempo +0xF0 antes/depois e o ra.
    PS2Runtime::RecompiledFunction g_motDrawOrig = nullptr, g_motAdvOrig = nullptr, g_motSeekOrig = nullptr;
    std::FILE *g_motLog = nullptr;
    uint64_t g_motUntil = 0;
    bool motOn()
    {
        static bool s_was = false;
        const bool down = (GetAsyncKeyState(0x79 /* VK_F10 */) & 0x8000) != 0;
        const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
        if (down && !s_was && g_motLog)
        {
            g_motUntil = f + 120u;
            std::fprintf(g_motLog, "==== F10 em f%llu\n", (unsigned long long)f);
        }
        s_was = down;
        return g_motLog && f < g_motUntil;
    }
    void motCall(PS2Runtime::RecompiledFunction orig, const char *tag, uint32_t entry, uint8_t *rdram, R5900Context *ctx,
                 PS2Runtime *runtime)
    {
        const uint32_t a = getRegU32(ctx, 4) & 0x01FFFFFFu, a1 = getRegU32(ctx, 5), ra = getRegU32(ctx, 31);
        const bool log = ctx->pc == entry && a && a < 0x02000000u && motOn();
        uint32_t t0 = 0, t1 = 0, clip = 0;
        if (log)
        {
            std::memcpy(&t0, rdram + a + 0xF0u, 4);
            std::memcpy(&clip, rdram + a + 0x90u, 4);
        }
        orig(rdram, ctx, runtime);
        if (log)
        {
            std::memcpy(&t1, rdram + a + 0xF0u, 4);
            std::fprintf(g_motLog, "f%llu %s obj=%06x a1=%x ra=%06x clip=%06x t=%u->%u\n",
                         (unsigned long long)g_ps2GameFrames.load(std::memory_order_relaxed), tag, a, a1, ra, clip, t0, t1);
        }
    }
    // [diag] PS2_UN5_BLURLOG=1: cada chamada de 0x10d430(camera, cor, forca) diferente da anterior vai para o stderr
    PS2Runtime::RecompiledFunction g_blurOrig = nullptr;
    void blurLogHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == 0x0010D430u)
        {
            static uint32_t s_last = 0xFFFFFFFFu, s_lastRa = 0;
            uint32_t bits; std::memcpy(&bits, &ctx->f[12], 4);
            const uint32_t ra = getRegU32(ctx, 31);
            if (bits != s_last || ra != s_lastRa)
                std::fprintf(stderr, "[UN5 blur] f%llu cam=%06x cor=%06x forca=%.2f ra=%06x\n",
                             (unsigned long long)g_ps2GameFrames.load(std::memory_order_relaxed), getRegU32(ctx, 4) & 0x01FFFFFFu,
                             getRegU32(ctx, 5) & 0xFFFFFFu, ctx->f[12], ra);
            s_last = bits; s_lastRa = ra;
        }
        g_blurOrig(rdram, ctx, runtime);
    }
    // [diag] PS2_UN5_LOADING=N: a tela de loading sempre com o desenho N da tabela 0x5C8920 (0 = loading00, 1 = loading01,
    // 2 = 02, 3 = 04, 4 = 05, 5 = 08, 6 = 09, 7 = 03, 8 = 06, 9 = 10, 10 = 11, 11 = 12, 12 = 13), para conferir um loading
    PS2Runtime::RecompiledFunction g_loadPickOrig = nullptr;
    int g_loadPickForce = -1;
    void loadPickHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x206980(indice ou -1, a1)
    {
        if (ctx->pc == 0x00206980u)
            ctx->r[4] = _mm_set_epi64x(0, g_loadPickForce);
        g_loadPickOrig(rdram, ctx, runtime);
    }
    void motDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { motCall(g_motDrawOrig, "draw", 0x001BFF50u, rdram, ctx, runtime); }
    void motAdvHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { motCall(g_motAdvOrig, "adv ", 0x001BF9A0u, rdram, ctx, runtime); }
    void motSeekHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { motCall(g_motSeekOrig, "seek", 0x001BFD70u, rdram, ctx, runtime); }

    void ujAnimLog(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1bf9a0(anim, delta, a2)
    {
        const uint32_t a = getRegU32(ctx, 4) & 0x01FFFFFFu, d = getRegU32(ctx, 5), ra = getRegU32(ctx, 31);
        // a ANM_strbreak do bloqueio de UJ (0x37fe20 -> 0x37ff58, anim em gp-0x68) e da luta, nao do stream: no ritmo do
        // UJ ela parava a imagem em 2,5 quadros (0.83 por chamada ate passar de 1) em vez de 2,0, ja com os cacos
        // separados, e quebrava a 25 quadros por segundo
        uint32_t breakAnim = 0;
        std::memcpy(&breakAnim, rdram + 0x617E88u, 4);
        if (const int fps = ujActiveFps(); fps > 25 && a && !g_un5FpsAnimFull && a != (breakAnim & 0x01FFFFFFu))
        {
            uint32_t &carry = g_ujAnimCarry[a];
            const uint64_t num = static_cast<uint64_t>(d) * 25u + carry;
            const uint32_t emit = static_cast<uint32_t>(num / static_cast<uint64_t>(fps));
            carry = static_cast<uint32_t>(num % static_cast<uint64_t>(fps));
            ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(emit << g_un5FpsShift));
        }
        uint32_t t0 = 0, t1 = 0;
        if (a)
            std::memcpy(&t0, rdram + a + 0xF0u, 4);
        g_ujAnimOrig(rdram, ctx, runtime);
        if (a)
            std::memcpy(&t1, rdram + a + 0xF0u, 4);
        if (g_uj && g_ujLog && g_ujLogLines < 200000u)
        {
            ++g_ujLogLines;
            std::fprintf(g_ujLog, "A v%llu f%llu anim=%06x d=%u ra=%06x t=%u->%u\n", (unsigned long long)g_un5FpsVsyncTick,
                         (unsigned long long)g_ps2GameFrames.load(std::memory_order_relaxed), a, d, ra, t0, t1);
        }
    }
    // Bloom/blur do UJ (strfilter): 0x37cab0(filtro, quadro do stream) so usa o quadro na primeira chamada; depois avanca
    // a linha do tempo (0x37c270, que move os keyframes do bloom e do blur, 0x37ec50/0x37edf0) um passo fixo +0x8B4 por
    // quadro do jogo: no PAL um passo por quadro do stream, 60/120 aqui (o bloom adiantava). No UJ o passo vira passo *
    // tempo do stream que passou desde a chamada anterior: preso ao stream como no PAL (sem se separar dele quando um
    // quadro do jogo se perde: o reposicionamento absoluto do script, +0x54 < 0, saltava), mas pelo tempo continuo do
    // relogio (g_ujStreamT, com a fracao) e um quadro atras como a imagem dos objetos interpolados: bloom/blur suaves.
    PS2Runtime::RecompiledFunction g_ujBloomOrig = nullptr, g_ujTimelineOrig = nullptr;
    struct UjBloomTime
    {
        double t;     // tempo do stream (quadros) ja passado para a linha do tempo
        double carry; // sobra do delta (unidades da linha do tempo)
    };
    std::unordered_map<uint32_t, UjBloomTime> g_ujBloomFrame; // filtro -> tempo
    uint32_t g_ujBloomCur = 0, g_ujBloomCurFrame = 0;      // filtro e quadro da chamada de 0x37cab0 em andamento
    void ujBloomHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x37cab0(filtro, quadro)
    {
        const uint32_t f = getRegU32(ctx, 4) & 0x01FFFFFFu, frame = getRegU32(ctx, 5);
        int32_t started = -1;
        if (f)
            std::memcpy(&started, rdram + f + 0x54u, 4);
        if (f && started < 0)
            g_ujBloomFrame[f] = UjBloomTime{static_cast<double>(frame), 0.0}; // reposicionado: recomeca do quadro
        else if (f && !g_ujBloomFrame.count(f))
            g_ujBloomFrame[f] = UjBloomTime{frame > 0u ? frame - 1.0 : 0.0, 0.0};
        g_ujBloomCur = f;
        g_ujBloomCurFrame = frame;
        g_ujBloomOrig(rdram, ctx, runtime);
        g_ujBloomCur = 0;
    }
    // 0x37c270(linha do tempo, delta): so o passo fixo de 0x37cab0 (volta em 0x37cb54) muda; a memoria do jogo (+0x8B4)
    // nao e tocada, entao uma troca de thread no meio nao deixa nada para tras
    void ujTimelineHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == 0x37CB54u && g_ujBloomCur && ujActiveFps() > 25)
        {
            UjBloomTime &b = g_ujBloomFrame[g_ujBloomCur];
            const double frame = static_cast<double>(g_ujBloomCurFrame);
            // um quadro atras (como os objetos), dentro do quadro do stream aplicado
            const double now = std::clamp(g_ujStreamT - 1.0, frame - 1.0, frame);
            double dt = now - b.t;
            if (dt < -1.5)
            {
                // o stream voltou (outro stream do UJ no mesmo filtro, ou recomecou): recomeca daqui. Esperar o relogio
                // alcancar o tempo antigo deixava o passo em 0 ate o fim do UJ, e a linha do tempo parada = tela preta
                static uint32_t s_logs = 0;
                if (s_logs < 40u)
                {
                    ++s_logs;
                    std::fprintf(stderr, "[UN5 fps] bloom do UJ: stream voltou (filtro 0x%x, %.2f -> %.2f), linha do tempo recomeca\n",
                                 g_ujBloomCur, b.t, now);
                }
                b.t = now;
                b.carry = 0.0;
                dt = 0.0;
            }
            else if (dt < 0.0)
                dt = 0.0; // reposicionado um pouco a frente do relogio: espera
            else if (dt > 16.0)
            {
                dt = 0.0;
                b.t = now;
            }
            const double want = static_cast<double>(getRegU32(ctx, 5)) * dt + b.carry;
            const double emit = std::floor(want);
            b.carry = want - emit;
            if (dt > 0.0)
                b.t = now;
            ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(emit));
        }
        g_ujTimelineOrig(rdram, ctx, runtime);
    }

    // Widescreen: formas de tela do script dos UJ (BIN_strfilter): 0x37ae00 (leque central + aneis de 16 pontos, a
    // "moldura") e 0x37acf0 (cortina) desenham pela API 2D (0x183fc0 abre, x/y do vertice em *(gp-0x394)+0xE0/+0xE4,
    // 0x1831c0 emite). As coordenadas sao da tela logica de 512 e o widescreen comprime o 2D em 0.75; as formas foram
    // feitas para encher o 4:3, entao cada vertice delas tem o x descomprimido em volta do centro (256), qualquer que
    // seja o formato. Muda so o vertice em preparo (regravado antes de cada emissao): nada fica para tras.
    PS2Runtime::RecompiledFunction g_ujVertOrig = nullptr;
    // [diag] PS2_UN5_UJSHAPE=1: por chamador de 0x1831c0 durante o UJ, vertices e faixa de x (un5_uj_shapes.txt no fim)
    struct UjShapeStat
    {
        uint64_t n = 0;
        float lo = 1e30f, hi = -1e30f;
        bool widened = false;
    };
    std::unordered_map<uint32_t, UjShapeStat> g_ujShapeStats;
    void ujShapeDump()
    {
        if (g_ujShapeStats.empty())
            return;
        if (FILE *f = std::fopen("un5_uj_shapes.txt", "a"))
        {
            std::fprintf(f, "== UJ (widescreen %d)\n", un5WideOn());
            for (const auto &[ra, st] : g_ujShapeStats)
                std::fprintf(f, "ra=%06x vertices=%llu x=%.1f..%.1f %s\n", ra, (unsigned long long)st.n, st.lo, st.hi,
                             st.widened ? "alargado" : "");
            std::fclose(f);
        }
        g_ujShapeStats.clear();
    }
    // o vertice em preparo fica na scratchpad do EE (0x70000000), fora da RAM principal: lido/escrito pelo runtime
    uint32_t ujLoad32(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t a)
    {
        if (PS2Runtime::isSpecialAddress(a))
            return runtime->Load32(rdram, ctx, a);
        uint32_t v;
        std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4);
        return v;
    }
    void ujStore32(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t a, uint32_t v)
    {
        if (PS2Runtime::isSpecialAddress(a))
            runtime->Store32(rdram, ctx, a, v);
        else
            std::memcpy(rdram + (a & 0x01FFFFFFu), &v, 4);
    }
    bool hudLogOn();
    void hudLog(const char *kind, uint32_t site, uint32_t via, float x, float y, float w, float h);
    void ujShapeVertexHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1831c0
    {
        const uint32_t ra = getRegU32(ctx, 31);
        static const bool s_stats = std::getenv("PS2_UN5_UJSHAPE") != nullptr;
        const bool shape = (ra >= 0x37ACF0u && ra < 0x37ADF8u) || (ra >= 0x37AE00u && ra < 0x37B188u);
        // HUD da luta do RPG: arco azul do awakening em volta do retrato (ADV 0x6d1500, API 2D) acompanha o medidor do
        // jogador (sprites em wideBgSpriteHook): 85.3 para a esquerda
        const bool advArc = ra >= 0x6D1500u && ra < 0x6D1E40u && rdram[0x6C6D04u] == 2u &&
                            *reinterpret_cast<const uint32_t *>(rdram + 0x6C6D00u) == 0x336F574Du;
        const uint32_t v = (s_stats && g_uj) || ((shape || advArc) && un5WideOn()) ? ujLoad32(rdram, ctx, runtime, getRegU32(ctx, 28) - 0x394u) : 0u;
        if (s_stats && g_uj && v)
        {
            const uint32_t bits = ujLoad32(rdram, ctx, runtime, v + 0xE0u);
            float x;
            std::memcpy(&x, &bits, 4);
            UjShapeStat &st = g_ujShapeStats[ra];
            ++st.n;
            st.lo = std::min(st.lo, x);
            st.hi = std::max(st.hi, x);
        }
        // [diag] PS2_WIDE_HUDLOG: vertice 2D em x 0 ou 512 (retangulo de tela cheia), com os enderecos de codigo da pilha
        if (hudLogOn())
            if (const uint32_t vv = ujLoad32(rdram, ctx, runtime, getRegU32(ctx, 28) - 0x394u))
            {
                const uint32_t xb = ujLoad32(rdram, ctx, runtime, vv + 0xE0u);
                float x;
                std::memcpy(&x, &xb, 4);
                if (x == 0.0f || x == 512.0f)
                {
                    uint32_t site = 0;
                    const uint32_t sp = getRegU32(ctx, 29) & 0x01FFFFFFu;
                    for (uint32_t o = 0; o < 0x100u && !site; o += 8u)
                    {
                        uint32_t w;
                        std::memcpy(&w, rdram + sp + o, 4);
                        if (w >= 0x100000u && w < 0x900000u && (w & 3u) == 0 && w != ra)
                            site = w;
                    }
                    hudLog("V2D", ra, site, x, 0.0f, 0.0f, 0.0f);
                }
            }
        uint32_t rawBits = 0;
        bool widen = false;
        if ((shape || advArc) && un5WideOn() && v)
        {
            if (s_stats && g_uj)
                g_ujShapeStats[ra].widened = true;
            // a troca de thread do EE pode retomar o vertice do comeco do 0x1831c0 (passa de novo por aqui com o x ja
            // alargado): o x alargado e reconhecido e nao e alargado de novo
            static uint32_t s_lastV = 0, s_lastWide = 0, s_lastRaw = 0;
            rawBits = ujLoad32(rdram, ctx, runtime, v + 0xE0u);
            if (v == s_lastV && rawBits == s_lastWide)
                rawBits = s_lastRaw;
            float x;
            std::memcpy(&x, &rawBits, 4);
            x = advArc ? x - (256.0f * 4.0f / 3.0f - 256.0f) : 256.0f + (x - 256.0f) * (4.0f / 3.0f);
            uint32_t wide;
            std::memcpy(&wide, &x, 4);
            ujStore32(rdram, ctx, runtime, v + 0xE0u, wide);
            s_lastV = v;
            s_lastWide = wide;
            s_lastRaw = rawBits;
            widen = true;
        }
        g_ujVertOrig(rdram, ctx, runtime);
        if (widen)
            ujStore32(rdram, ctx, runtime, v + 0xE0u, rawBits); // o jogo volta a ver o x dele
    }

    // Widescreen: sprites de fundo de tela cheia (x ~0, largura 511/512, altura >= 380) do desenhista generico 0x38ab40
    // (fundo da loja TEX_buybg) e da SpriteDrawBackground 0x1f1a00 (fundo da tela de idioma e outros). MakePacketStr
    // (0x1d14d0) projeta x = dx + cx (+0x50, +0x44) e largura +0x58 pela matriz 2D da tela (escala 0.75 no widescreen) e
    // descarta o que sai de 0x7000..0x9000: o fundo vai para x 256 + (x - 256) * 4/3 e largura x4/3 (x -85.3, largura
    // 682.7: exatamente a tela 16:9). So os campos do proprio sprite mudam, antes do desenho (alterar a matriz, que e de
    // todo o HUD, piscava quando uma troca de thread deixava a matriz alterada); voltam depois. Se a troca de thread pular
    // a volta, a proxima chamada reconhece os valores gravados (g_wideSpr, tambem ja avancados) e parte dos originais.
    PS2Runtime::RecompiledFunction g_wideSprDrawOrig = nullptr;
    struct WideSpr
    {
        float orig[2];  // dx, largura do jogo
        float wrote[2]; // dx, largura gravados
    };
    std::unordered_map<uint32_t, WideSpr> g_wideSpr;
    // Tela de idioma (0x3d0c60): o fundo (logo e Naruto, 0x3d0d94) e esticado acima, mas as opcoes (destacada 0x3d0e0c,
    // demais 0x3d0e74) e o pincel (0x3d0ed4) ficavam nas posicoes do 4:3. Os sprites delas (anotados aqui, a cada chamada)
    // tem o centro levado x4/3 em volta de 256 (mesmo tamanho), acompanhando o fundo. Sem uso por 2 vsyncs, esquecidos.
    PS2Runtime::RecompiledFunction g_wideLangOrig = nullptr;
    uint32_t g_wideLangSpr[3] = {};
    uint64_t g_wideLangTick = 0;
    void wideLangDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1f1a00(sprite, quadro, x, y, ...)
    {
        const uint32_t ra = getRegU32(ctx, 31), spr = getRegU32(ctx, 4) & 0x01FFFFFFu;
        // retomada no meio (depois de preempcao): registradores nao sao mais os argumentos
        const int slot = ctx->pc != 0x001F1A00u ? -1 : ra == 0x3D0E14u ? 0 : ra == 0x3D0E7Cu ? 1 : ra == 0x3D0EDCu ? 2 : -1;
        if (slot >= 0)
        {
            g_wideLangSpr[slot] = spr;
            g_wideLangTick = g_un5FpsVsyncTick;
        }
        g_wideLangOrig(rdram, ctx, runtime);
    }
    bool wideLangSprite(uint32_t obj)
    {
        if (!obj || g_un5FpsVsyncTick - g_wideLangTick > 2u)
            return false;
        return obj == g_wideLangSpr[0] || obj == g_wideLangSpr[1] || obj == g_wideLangSpr[2];
    }

    // [diag] PS2_WIDE_HUDLOG: cada ponto de chamada de sprite (0x1d1480, direto ou pelos desenhistas 0x38ab40/0x38ad00)
    // e de retangulo (0x184e60) vindo de um overlay (>= 0x6c6d00), uma linha por ponto, com o retangulo -> un5_hud.txt
    PS2Runtime::RecompiledFunction g_hudDrawAOrig = nullptr, g_hudDrawBOrig = nullptr, g_hudDrawCOrig = nullptr, g_hudDrawDOrig = nullptr;
    uint32_t g_hudCaller = 0;
    bool hudLogOn()
    {
        static const bool on = std::getenv("PS2_WIDE_HUDLOG") != nullptr;
        return on;
    }
    // PS2_WIDE_HUDLOG=all tambem registra os pontos de chamada do executavel principal (telas fora dos overlays)
    uint32_t hudSiteMin()
    {
        static const char *v = std::getenv("PS2_WIDE_HUDLOG");
        return (v && std::strcmp(v, "all") == 0) ? 0x200000u : 0x6C6D00u;
    }
    void hudLog(const char *kind, uint32_t site, uint32_t via, float x, float y, float w, float h)
    {
        // [diag] PS2_UN5_LOADLOG=1: sem filtro, FX (fade 0x184e60) e a dica de botao entram na linha do tempo de un5_load.txt
        static const bool s_evt = std::getenv("PS2_UN5_LOADLOG") != nullptr;
        if (s_evt && (kind[0] == 'F' || kind[0] == 'B' || site == 0x390834u))
            if (FILE *ef = std::fopen("un5_load.txt", "a"))
            {
                std::fprintf(ef, "v%llu EVT %s site=%06x x=%g y=%g w=%g h=%g%c", (unsigned long long)g_un5FpsVsyncTick, kind, site, x, y, w, h, 10);
                std::fclose(ef);
            }
        static std::unordered_map<uint64_t, int> seen;
        int &n = seen[(static_cast<uint64_t>(site) << 32) | via | (static_cast<uint64_t>(g_un5FpsVsyncTick / 300u) << 56)];
        if (n++ >= 2)
            return;
        if (FILE *lf = std::fopen("un5_hud.txt", "a"))
        {
            std::fprintf(lf, "v%llu %s site=%06x via=%06x x=%g y=%g w=%g h=%g\n", (unsigned long long)g_un5FpsVsyncTick, kind,
                         site, via, x, y, w, h);
            std::fclose(lf);
        }
    }
    void hudDrawAHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x38ab40
    {
        const uint32_t prev = g_hudCaller;
        if (ctx->pc == 0x0038AB40u)
            g_hudCaller = getRegU32(ctx, 31);
        g_hudDrawAOrig(rdram, ctx, runtime);
        g_hudCaller = prev;
    }
    void hudDrawBHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x38ad00
    {
        const uint32_t prev = g_hudCaller;
        if (ctx->pc == 0x0038AD00u)
            g_hudCaller = getRegU32(ctx, 31);
        g_hudDrawBOrig(rdram, ctx, runtime);
        g_hudCaller = prev;
    }

    void hudDrawCHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x38bb10 (dica de botao: icone + texto)
    {
        const uint32_t prev = g_hudCaller;
        if (ctx->pc == 0x0038BB10u && getRegU32(ctx, 31) != 0x00386104u)
            g_hudCaller = getRegU32(ctx, 31);
        g_hudDrawCOrig(rdram, ctx, runtime);
        g_hudCaller = prev;
    }

    // 0x3860e0(tipo, ?, ?, ?, f12 = x, f13 = y): envoltorio da dica de botao. A dica "Next" das caixas de texto (tipo 2,
    // chamada em 0x1ff6e4, x = 410 do global gp-0x...) fica no canto de baixo a direita do 4:3: no widescreen vai
    // 85.33 para a direita, junto com a borda do 16:9.
    void hudDrawDHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t prev = g_hudCaller;
        if (ctx->pc == 0x003860E0u)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            if (ra == 0x001FF6ECu && getRegU32(ctx, 4) == 2u && un5WideOn())
                ctx->f[12] += 85.333333f;
            g_hudCaller = ra;
            // [diag] PS2_UN5_LOADLOG: primeira dica "Next" depois de uma pausa >300 vsyncs: palavras do quadro do guest que parecem
            // enderecos de codigo (a cadeia de chamadas que abriu a caixa)
            static uint64_t s_lastBtn = 0;
            static const bool s_stk = std::getenv("PS2_UN5_LOADLOG") != nullptr;
            if (s_stk && ra == 0x001FF6ECu && g_un5FpsVsyncTick > s_lastBtn + 300u)
                if (FILE *ef = std::fopen("un5_load.txt", "a"))
                {
                    std::fprintf(ef, "v%llu STACK", (unsigned long long)g_un5FpsVsyncTick);
                    const uint32_t sp = getRegU32(ctx, 29) & PS2_RAM_MASK;
                    for (uint32_t o = 0; o < 0x1800u; o += 4u)
                    {
                        uint32_t w;
                        std::memcpy(&w, rdram + sp + o, 4);
                        if ((w & 3u) == 0 && ((w >= 0x100000u && w < 0x5C0000u) || (w >= 0x6C6D00u && w < 0x8F3D00u)))
                            std::fprintf(ef, " %x", w);
                    }
                    std::fputc(10, ef);
                    std::fclose(ef);
                }
            if (s_stk && ra == 0x001FF6ECu)
                s_lastBtn = g_un5FpsVsyncTick;
            if (hudLogOn())
                hudLog("BTN", g_hudCaller, 0u, ctx->f[12], ctx->f[13], static_cast<float>(getRegU32(ctx, 4)), static_cast<float>(getRegU32(ctx, 5)));
        }
        g_hudDrawDOrig(rdram, ctx, runtime);
        g_hudCaller = prev;
    }

    void wideBgSpriteHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1d1480(sprite, a1)
    {
        if (hudLogOn() && ctx->pc == 0x001D1480u)
        {
            const uint32_t o = getRegU32(ctx, 4) & 0x01FFFFFFu, r = getRegU32(ctx, 31);
            const uint32_t site = ((r >= 0x38AB40u && r < 0x38AF00u) || (r >= 0x38BB10u && r < 0x38C090u)) ? g_hudCaller : r;
            if (r == 0x390834u || site == 0x390834u)
                g_un5PanelTick = g_un5FpsVsyncTick;
            if (o && site >= hudSiteMin() && site < 0x900000u)
            {
                float g[4];
                std::memcpy(g, rdram + o + 0x50u, sizeof(g));
                hudLog("SPR", site, r, g[0], g[1], g[2], g[3]);
            }
        }
        static const bool s_off = [] { const char *e = std::getenv("PS2_WIDE_BGSPR"); return e && e[0] == '0'; }();
        const uint32_t obj = getRegU32(ctx, 4) & 0x01FFFFFFu;
        const uint32_t ra = getRegU32(ctx, 31);
        // [diag] PS2_WIDE_LOG: todo sprite grande (largura >= 300) ou da tela de idioma, de qualquer chamador, antes da regra
        static const bool s_log = std::getenv("PS2_WIDE_LOG") != nullptr;
        static int s_logged = 0;
        if (s_log && obj && s_logged < 20000)
        {
            float g[4], gcx;
            std::memcpy(g, rdram + obj + 0x50u, sizeof(g));
            std::memcpy(&gcx, rdram + obj + 0x44u, 4);
            if (g[2] >= 300.0f || wideLangSprite(obj))
                if (FILE *lf = std::fopen("un5_wide_bg.txt", "a"))
                {
                    ++s_logged;
                    std::fprintf(lf, "v%llu ra=%06x obj=%06x x=%g cx=%g y=%g w=%g h=%g pend=%d\n",
                                 (unsigned long long)g_un5FpsVsyncTick, ra, obj, g[0], gcx, g[1], g[2], g[3],
                                 g_wideSpr.count(obj) ? 1 : 0);
                    std::fclose(lf);
                }
        }
        // 0x38abb4: desenhista generico 0x38ab40; 0x1f1aa4: SpriteDrawBackground 0x1f1a00. Retomada no meio (depois de
        // preempcao, ctx->pc fora da entrada): segue com os campos ja gravados.
        // HUD da luta no modo RPG (overlay ADV carregado: 'MWo3', overlay 2): medidor do jogador (0x6d09d0..0x6d1160,
        // pontos 0x6d0a7c..0x6d14b0) e do parceiro (0x6d1f00..0x6d26e0, pontos 0x6d1fe0..0x6d2ac0), feitos para a borda
        // esquerda do 4:3 (x 10): vao 85.3 para a esquerda (borda do 16:9), como a HUD do free roam do mod.
        const bool advHud = ra >= 0x6D0A00u && ra < 0x6D2B00u && rdram[0x6C6D04u] == 2u &&
                            *reinterpret_cast<const uint32_t *>(rdram + 0x6C6D00u) == 0x336F574Du;
        // Tela de resultados depois da luta (BTL 0x72cc5c): as barras de cada linha comecam em x 0 (borda esquerda do 4:3) com
        // larguras 478..514; no 16:9 a borda esquerda vai para -85.3, a ponta direita (com o simbolo) fica onde esta.
        const bool resBar = ra == 0x72CC5Cu && rdram[0x6C6D04u] == 1u &&
                            *reinterpret_cast<const uint32_t *>(rdram + 0x6C6D00u) == 0x336F574Du;
        if (ctx->pc != 0x001D1480u || s_off || !obj || (ra != 0x38ABB4u && ra != 0x1F1AA4u && !advHud && !resBar) || !un5WideOn())
        {
            g_wideSprDrawOrig(rdram, ctx, runtime);
            return;
        }
        float f[4]; // dx, dy, largura, altura
        std::memcpy(f, rdram + obj + 0x50u, sizeof(f));
        float cx;
        std::memcpy(&cx, rdram + obj + 0x44u, 4);
        auto it = g_wideSpr.find(obj);
        if (it != g_wideSpr.end())
        {
            const WideSpr &o = it->second;
            if (f[2] == o.wrote[1] && (f[0] == o.wrote[0] || f[0] == o.wrote[0] + o.wrote[1]))
            {
                f[0] = o.orig[0]; // volta pulada por uma troca de thread
                f[2] = it->second.orig[1];
            }
            g_wideSpr.erase(it);
        }
        const bool full = !advHud && std::fabs(f[0]) <= 0.5f && f[2] >= 510.0f && f[2] <= 513.0f && f[3] >= 380.0f;
        const bool lang = !full && ra == 0x1F1AA4u && wideLangSprite(obj);
        if (!full && !lang && !advHud && !(resBar && std::fabs(f[0]) <= 0.5f))
        {
            g_wideSprDrawOrig(rdram, ctx, runtime);
            return;
        }
        WideSpr w;
        w.orig[0] = f[0];
        w.orig[1] = f[2];
        if (full) // tela cheia: posicao e largura x4/3 em volta de 256
        {
            w.wrote[0] = 256.0f + (f[0] + cx - 256.0f) * (4.0f / 3.0f) - cx;
            w.wrote[1] = f[2] * (4.0f / 3.0f);
        }
        else if (resBar) // barra da tela de resultados: estica para a borda esquerda do 16:9
        {
            // o patch widescreen do mod (BTL 0x72ca40: comprimento 374 -> 512, simbolo em largura - 2.5 -> - 132) deixa a
            // barra 129.5 alem do simbolo da folha; no 4:3 ela acaba 2.5 depois do inicio do simbolo
            const float edge = 256.0f * 4.0f / 3.0f - 256.0f;
            w.wrote[0] = f[0] - edge;
            w.wrote[1] = std::max(f[2] - 129.5f, 0.0f) + edge;
        }
        else if (advHud) // HUD da luta do RPG: borda esquerda do 16:9
        {
            // o segundo parceiro (R1) usa as mesmas funcoes com o grupo comecando no meio da tela (x >= 256, grupo de
            // 266 a 420): vai para o canto direito do 16:9 com a mesma margem do L1 (10): fim em 597.3 - 10
            const float edge = 256.0f * 4.0f / 3.0f - 256.0f;
            const bool r1 = ra >= 0x6D1F00u && f[0] >= 256.0f;
            w.wrote[0] = r1 ? f[0] + (512.0f + edge - 10.0f - 420.0f) : f[0] - edge;
            w.wrote[1] = f[2];
        }
        else // opcao da tela de idioma: so o centro vai x4/3
        {
            w.wrote[0] = f[0] + (f[0] + cx + f[2] * 0.5f - 256.0f) / 3.0f;
            w.wrote[1] = f[2];
        }
        g_wideSpr[obj] = w;
        std::memcpy(rdram + obj + 0x50u, &w.wrote[0], 4);
        std::memcpy(rdram + obj + 0x58u, &w.wrote[1], 4);
        g_wideSprDrawOrig(rdram, ctx, runtime);
        // preemptado no meio do MakePacketStr: a retomada ainda vai ler dx/largura, entao nao volta agora (a proxima
        // chamada reconhece os valores gravados em g_wideSpr). Voltar aqui fazia o resto do desenho sair em 4:3 (piscada).
        if (g_ps2GuestUnwinding)
            return;
        // volta aos valores do jogo (so se ninguem mudou no meio); o MakePacketStr avanca dx pela largura no fim
        float now[2];
        std::memcpy(&now[0], rdram + obj + 0x50u, 4);
        std::memcpy(&now[1], rdram + obj + 0x58u, 4);
        if (now[1] == w.wrote[1] && (now[0] == w.wrote[0] || now[0] == w.wrote[0] + w.wrote[1]))
        {
            const float dx = now[0] == w.wrote[0] ? w.orig[0] : w.orig[0] + w.orig[1];
            std::memcpy(rdram + obj + 0x50u, &dx, 4);
            std::memcpy(rdram + obj + 0x58u, &w.orig[1], 4);
        }
        g_wideSpr.erase(obj);
    }

    // [diag] PS2_UN5_LOADLOG: inicio dos outros fades globais (0x184d20, 0x184dc0, 0x184ef0 = continua) na linha do tempo
    PS2Runtime::RecompiledFunction g_fadeLogOrig[3] = {nullptr, nullptr, nullptr};
    template <int I>
    void fadeLogHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const uint32_t entry[3] = {0x00184D20u, 0x00184DC0u, 0x00184EF0u};
        if (ctx->pc == entry[I])
            if (FILE *ef = std::fopen("un5_load.txt", "a"))
            {
                std::fprintf(ef, "v%llu EVT FADE %06x ra=%06x a1=%d%c", (unsigned long long)g_un5FpsVsyncTick, entry[I],
                             getRegU32(ctx, 31), (int)getRegU32(ctx, 5), 10);
                std::fclose(ef);
            }
        g_fadeLogOrig[I](rdram, ctx, runtime);
    }

    // [diag] PS2_UN5_LOADLOG: maquina de inicio de cena do ADV (0x3a0ac0: estado +0x1237A, contador +0x12368, +0x12378/9)
    PS2Runtime::RecompiledFunction g_sceneSmOrig = nullptr;
    void sceneSmHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == 0x003A0AC0u)
        {
            const uint32_t o = getRegU32(ctx, 4) & PS2_RAM_MASK;
            const uint8_t st = rdram[o + 0x1237Au], cnt = rdram[o + 0x12368u], b8 = rdram[o + 0x12378u], b9 = rdram[o + 0x12379u];
            static uint32_t s_key = ~0u;
            const uint32_t key = st | (uint32_t(b8) << 8) | (uint32_t(b9) << 16) | (uint32_t(cnt) << 24);
            if (key != s_key)
            {
                s_key = key;
                if (FILE *ef = std::fopen("un5_load.txt", "a"))
                {
                    std::fprintf(ef, "v%llu EVT SCENE st=%u cnt=%u b78=%u b79=%u%c", (unsigned long long)g_un5FpsVsyncTick, st, cnt, b8, b9, 10);
                    std::fclose(ef);
                }
            }
        }
        g_sceneSmOrig(rdram, ctx, runtime);
    }

    // Caixa "Clear Conditions" do RPG (0x2057a0, chamada pelo 0x205c70: devolve 0 enquanto nao abriu): a 60/120 fps ela abria
    // ~20 vsyncs antes de a tela de loading terminar de sair (o carregamento da cena e o fade do loading andam em ritmos
    // diferentes), mostrando as duas telas juntas. A 30 fps a caixa sempre abre depois do loading: com o loading ainda
    // ativo (estado de gp-0x138 != 0) a abertura espera.
    PS2Runtime::RecompiledFunction g_dialogOpenOrig = nullptr;
    void dialogOpenHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x2057a0
    {
        if (ctx->pc == 0x002057A0u && g_un5FpsShift)
        {
            uint32_t lo = 0, st = 0;
            rd32(rdram, 0x617EF0u - 0x138u, lo);
            lo &= 0x01FFFFFFu;
            if (lo && rd32(rdram, lo, st) && st != 0u)
            {
                SET_GPR_U32(ctx, 2, 0u);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
        }
        g_dialogOpenOrig(rdram, ctx, runtime);
    }

    // Widescreen: efeitos de tela cheia (fade/flash, 0x184e60, retangulo x/y/largura/altura em f12..f15) que chegam com
    // x 0 e largura 512 viram x -128 e largura 768 (o fixScrenFx do mod, mas para qualquer chamador: ex. o flash do menu
    // da loja em ETC:0x6ec6c4, que piscava em 4:3). Instalado no primeiro vsync (por cima da variante do modulo NTSC).
    PS2Runtime::RecompiledFunction g_wideFxOrig = nullptr;
    void wideScreenFxHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x184e60
    {
        if (hudLogOn() && ctx->pc == 0x00184E60u && getRegU32(ctx, 31) >= hudSiteMin() && getRegU32(ctx, 31) < 0x900000u)
            hudLog("FX", getRegU32(ctx, 31), 0, ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15]);
        // [diag] PS2_WIDE_LOG: retangulos largos (largura >= 300)
        static const bool s_log = std::getenv("PS2_WIDE_LOG") != nullptr;
        static int s_logged = 0;
        if (s_log && ctx->pc == 0x00184E60u && ctx->f[14] >= 300.0f && s_logged < 5000)
            if (FILE *lf = std::fopen("un5_wide_bg.txt", "a"))
            {
                ++s_logged;
                std::fprintf(lf, "v%llu FX ra=%06x x=%g y=%g w=%g h=%g\n", (unsigned long long)g_un5FpsVsyncTick,
                             getRegU32(ctx, 31), ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15]);
                std::fclose(lf);
            }
        if (ctx->pc == 0x00184E60u && un5WideOn() && ctx->f[12] == 0.0f && ctx->f[14] == 512.0f)
        {
            ctx->f[12] = -128.0f;
            ctx->f[14] = 768.0f;
        }
        g_wideFxOrig(rdram, ctx, runtime);
    }

    // Widescreen: retangulo 2D de tela cheia (0x35f410: cor em a0, x/y/largura/altura em f12..f15), o mesmo caso do
    // 0x184e60: x 0 e largura 512 -> -128 e 768. Ex.: escurecimento do fundo dos menus do Hot-Blooded Versus (BTL 0x6f2520,
    // popup de regras do Customized Battle), que ficava so na faixa 4:3.
    PS2Runtime::RecompiledFunction g_wideRectOrig = nullptr;
    void wideScreenRectHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x35f410
    {
        if (hudLogOn() && ctx->pc == 0x0035F410u && getRegU32(ctx, 31) >= hudSiteMin() && getRegU32(ctx, 31) < 0x900000u)
            hudLog("RECT", getRegU32(ctx, 31), getRegU32(ctx, 4), ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15]);
        if (ctx->pc == 0x0035F410u && un5WideOn() && ctx->f[12] == 0.0f && ctx->f[14] == 512.0f)
        {
            ctx->f[12] = -128.0f;
            ctx->f[14] = 768.0f;
        }
        g_wideRectOrig(rdram, ctx, runtime);
    }

    // 0x35fb00: a mesma coisa com inteiros (x/y/largura/altura em a0..a3, cor em t0). Ex.: escurecimento do fundo do
    // popup de regras do Customized Battle (BTL 0x6fb334: 0, 0, 512, 448).
    PS2Runtime::RecompiledFunction g_wideRectIOrig = nullptr;
    void wideScreenRectIHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x35fb00
    {
        if (ctx->pc == 0x0035FB00u && un5WideOn() && getRegU32(ctx, 4) == 0u && getRegU32(ctx, 6) == 512u)
        {
            ctx->r[4] = _mm_set_epi64x(0, -128);
            ctx->r[6] = _mm_set_epi64x(0, 768);
        }
        g_wideRectIOrig(rdram, ctx, runtime);
    }

    // Animacao de material (CCS 0x202: UV/cor dos olhos, boca, texturas trocadas) a 60/120: a trilha com chaves (0x1aa130
    // modo 2, registro {base, decorrido, chave}) acumula o dt e troca de chave quando passa da duracao. A 30 o dt e sempre
    // um quadro inteiro (256); a 60/120 chega em fracoes e trilhas que a 30 trocam no mesmo quadro trocavam em quadros de
    // 120 diferentes. O Naruto do menu (MODESEL1) tem duas camadas de olho com materiais proprios: por 1 quadro uma
    // mostrava o olho aberto e a outra o fechado (UV "bugada" no meio da piscada). Nas trilhas de material do 0x1bca50 o
    // dt so passa em quadros inteiros (a fracao fica guardada por registro, zerada quando a trilha reinicia).
    PS2Runtime::RecompiledFunction g_matTrackOrig = nullptr;
    void matTrackHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1aa130(saida, cursor, dt, modo)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        const bool mat = ctx->pc == 0x001AA130u && g_un5FpsShift && getRegU32(ctx, 7) == 2u &&
                         (ra == 0x1BD0A4u || ra == 0x1BD0C4u || ra == 0x1BD0E4u || ra == 0x1BD104u || ra == 0x1BD124u ||
                          ra == 0x1BD148u);
        // registro -> {fracao guardada, decorrido deixado na ultima chamada}; decorrido diferente = trilha reiniciada
        static std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> s_frac;
        uint32_t rec = 0;
        if (mat)
        {
            std::memcpy(&rec, rdram + (getRegU32(ctx, 5) & 0x01FFFFFCu), 4);
            rec &= 0x01FFFFFFu;
            if (rec && rec <= 0x01FFFFF0u)
            {
                uint32_t elapsed = 0;
                std::memcpy(&elapsed, rdram + rec + 4u, 4);
                auto &st = s_frac[rec];
                if (elapsed != st.second)
                    st.first = 0;
                const uint32_t total = st.first + getRegU32(ctx, 6);
                st.first = total & 0xFFu;
                SET_GPR_U32(ctx, 6, total & ~0xFFu);
            }
            else
                rec = 0;
        }
        g_matTrackOrig(rdram, ctx, runtime);
        if (rec)
            std::memcpy(&s_frac[rec].second, rdram + rec + 4u, 4);
    }

    // Widescreen: cenas 3D dentro de molduras do Collection (Music, Characters > Figure/Ultimate Jutsu/Voice): o ETC monta
    // a camera com 0x10e670(cam, x, y, largura, altura, centro x/y, escala x/y) num retangulo menor que a tela, em
    // coordenadas 4:3 (512x384), enquanto a moldura (HUD) e escalada 0,75 em torno do centro: o modelo vazava da
    // moldura. O retangulo vai para o espaco da HUD e a escala X fica 0,75 (proporcao certa depois do 16:9).
    PS2Runtime::RecompiledFunction g_wideInsetOrig = nullptr, g_camLogScrOrig = nullptr;
    // [diag] PS2_UN5_CAMLOG=1: cada 0x10e670 (camera: x y w h cx cy sx sy) e 0x10eee0 (tela: sx sy rot cx cy ox oy) com
    // ra e argumentos diferentes da ultima vez em un5_cam.log
    void camLogLine(const char *tag, uint32_t ra, uint32_t cam, const float *v, int n)
    {
        static std::FILE *s_f = std::fopen("un5_cam.log", "w");
        static std::unordered_map<uint64_t, std::array<float, 8>> s_last;
        std::array<float, 8> cur{};
        for (int i = 0; i < n; ++i) cur[i] = v[i];
        auto &l = s_last[(uint64_t)ra << 32 | cam];
        if (!s_f || l == cur) return;
        l = cur;
        std::fprintf(s_f, "v%llu %s ra=%06x cam=%06x", (unsigned long long)g_un5FpsVsyncTick, tag, ra, cam);
        for (int i = 0; i < n; ++i) std::fprintf(s_f, " %g", v[i]);
        std::fputc('\n', s_f);
        std::fflush(s_f);
    }
    int g_cutInSide = 0; // cutin do Shippuden: 1 = esquerda, 2 = direita (ultima camera do retrato montada)
    void camLogScrHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x10eee0(cam, sx, sy, rot, cx, cy, ox, oy)
    {
        static const bool s_log = std::getenv("PS2_UN5_CAMLOG") != nullptr;
        const uint32_t ra = getRegU32(ctx, 31);
        // Cutin: a tela 2D das cameras do cutin volta a escala 1.0 todo quadro; X = (x - cx) * sx + cx + ox. Escala 0,75
        // presa na borda do lado do cutin, como as cameras (wideInsetCamHook). As de tela cheia (moldura 0x889aac, borrao
        // 0x88a500): ox -64 na esquerda, +64 na direita. As do retrato/faixas (0x889638, 0x889964, 0x889b60): -64 na
        // esquerda, 0 na direita (achado no jogo; com +64 ou -64 a ponta das faixas saia do borrao na direita).
        if (ctx->pc == 0x0010EEE0u && g_cutInSide && ctx->f[12] == 1.0f && un5WideOn() && rdram[0x6C6D04u] == 1u)
        {
            const bool full = ra == 0x889AACu || ra == 0x88A500u;
            if (full || ra == 0x889638u || ra == 0x889964u || ra == 0x889B60u)
            {
                const float sign = g_cutInSide == 2 ? (full ? 1.0f : 0.0f) : -1.0f;
                ctx->f[12] = 0.75f;
                ctx->f[17] += sign * (ctx->f[15] * 0.25f);
            }
        }
        if (s_log && ctx->pc == 0x0010EEE0u)
        {
            const float v[7] = {ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15], ctx->f[16], ctx->f[17], ctx->f[18]};
            camLogLine("SCR", ra, getRegU32(ctx, 4) & 0x01FFFFFFu, v, 7);
        }
        g_camLogScrOrig(rdram, ctx, runtime);
    }
    void wideInsetCamHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x10e670
    {
        const uint32_t ra = getRegU32(ctx, 31);
        // [diag] PS2_WIDE_LOG: cameras montadas pelo ETC (mudancas) em un5_wide_bg.txt
        static const bool s_log = std::getenv("PS2_WIDE_LOG") != nullptr;
        static const bool s_camLog = std::getenv("PS2_UN5_CAMLOG") != nullptr;
        if (s_camLog && ctx->pc == 0x0010E670u)
        {
            const float v[8] = {ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15], ctx->f[16], ctx->f[17], ctx->f[18], ctx->f[19]};
            camLogLine("CAM", ra, getRegU32(ctx, 4) & 0x01FFFFFFu, v, 8);
        }
        const bool cutIn = (ra == 0x889608u || ra == 0x889928u || ra == 0x889B24u) && rdram[0x6C6D04u] == 1u &&
                           *reinterpret_cast<const uint32_t *>(rdram + 0x6C6D00u) == 0x336F574Du;
        // Widescreen: cutin dos personagens do Shippuden (BTL 0x889460, todo quadro). As cameras do retrato e das faixas
        // (0x889608, 0x889928, 0x889b24: retangulo 328.5 x 240 que entra deslizando ate a borda do lado do golpe) vem com
        // escala 1.0 (esticadas no 16:9): recorte e conteudo vao x0,75 presos na borda do lado do cutin (como a HUD do
        // mod). As de tela cheia (borrao preto 0x88a060 -> 0x88a4cc, moldura diagonal 0x889a7c) so desenham formas 2D e
        // vao pela tela 2D (camLogScrHook), como a tela 2D destas.
        if (cutIn && ctx->pc == 0x0010E670u && un5WideOn() && ctx->f[18] == 1.0f)
        {
            constexpr float k = 0.75f;
            const float x = ctx->f[12], w = ctx->f[14];
            g_cutInSide = x + w * 0.5f > 256.0f ? 2 : 1;
            const bool right = g_cutInSide == 2;
            auto map = [&](float v) { return right ? 512.0f - (512.0f - v) * k : v * k; };
            const float c = map(x + ctx->f[16]); // centro do conteudo na tela
            const float l = map(x), r = map(x + w);
            ctx->f[12] = l;
            ctx->f[14] = r - l;
            ctx->f[16] = c - l;
            ctx->f[18] = k;
        }
        g_wideInsetOrig(rdram, ctx, runtime);
    }

    void ujStreamLog(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1b92c0(anim, frame, alvo)
    {
        const uint32_t a = getRegU32(ctx, 4) & 0x01FFFFFFu, f0 = getRegU32(ctx, 5), f1 = getRegU32(ctx, 6), ra = getRegU32(ctx, 31);
        g_ujStreamOrig(rdram, ctx, runtime);
        if (g_uj && g_ujLog && g_ujLogLines < 200000u)
        {
            ++g_ujLogLines;
            std::fprintf(g_ujLog, "S v%llu anim=%06x %u->%u ra=%06x\n", (unsigned long long)g_un5FpsVsyncTick, a, f0, f1, ra);
        }
    }

    // Ultimate Jutsu a 60/120 (PS2_UN5_UJ60=1): o UJ fica no ritmo escolhido e o stream (gravado a 25 quadros, um por
    // quadro do jogo no PAL) anda 25/fps quadro por quadro do jogo. 0x1b8f90(stream) soma a velocidade +0x9C (8.8) na
    // sobra +0x9E, mas guarda a sobra com sinal em 8 bits: abaixo de 0x100 nunca avanca. Entao cada chamada usa 0x100
    // quando o acumulador exato cruza um quadro e 0 nas outras (a chamada tem de acontecer: ela apaga as notas do quadro
    // anterior, ccAnmNote::DelAll, que senao disparariam de novo).
    // Interpolacao do stream do UJ (com o UJ a 60/120): a imagem fica um quadro do stream atras (40 ms) e anda entre o
    // quadro anterior e o atual pela fracao exata do tempo. Os handlers do stream aplicam as transformacoes por
    // 0x1a0270(objeto, pos, rot, escala) (ObjectFrame, 0x1b9ca0) e 0x19fb10(camera, pos, rot) (CameraFrame, 0x1ba140; FOV
    // em camera+0xC); ambas montam a matriz na hora. No quadro real guarda o alvo e aplica a mistura; nos quadros
    // parados chama de novo com a mistura. Saltos grandes (corte de camera, teletransporte) nao interpolam.
    struct UjTrs
    {
        float prev[9], target[9]; // pos, rot (rad), escala (camera: FOV no [6])
        bool cam;
        uint64_t frame;  // ultimo quadro real do stream em que o handler aplicou (so esses sao reaplicados)
        uint32_t scene;  // camera: *(stream+0x78), que guarda a copia de pos (+0x30) e rot (+0x20) da camera
    };
    std::unordered_map<uint32_t, UjTrs> g_ujTrs;
    bool g_ujInterp = true; // PS2_UN5_UJ_INTERP=0 desliga
    bool g_ujApplying = false;
    float g_ujFrac = 0.0f;
    uint64_t g_ujFrameSerial = 0; // quadros reais do stream aplicados (todas as streams)
    uint32_t g_ujScene = 0;       // *(stream+0x78) do stream sendo aplicado
    PS2Runtime::RecompiledFunction g_ujTrsOrig = nullptr, g_ujCamOrig = nullptr;

    // Rotations are blended as rotations: the three angles apart pass through turns that neither frame has (a ring that
    // spins near 90 degrees of the middle angle). Objects turn as Rx Ry Rz (sceVu0RotMatrix), cameras as Rz Ry Rx.
    void ujQuat(const float r[3], bool cam, double q[4])
    {
        const double sx = std::sin(r[0] * 0.5), cx = std::cos(r[0] * 0.5), sy = std::sin(r[1] * 0.5), cy = std::cos(r[1] * 0.5),
                     sz = std::sin(r[2] * 0.5), cz = std::cos(r[2] * 0.5), s = cam ? -1.0 : 1.0;
        q[0] = sx * cy * cz + s * cx * sy * sz;
        q[1] = cx * sy * cz - s * sx * cy * sz;
        q[2] = cx * cy * sz + s * sx * sy * cz;
        q[3] = cx * cy * cz - s * sx * sy * sz;
    }
    void ujAngles(const double q[4], bool cam, float r[3])
    {
        const double x = q[0], y = q[1], z = q[2], w = q[3];
        const double m00 = 1 - 2 * (y * y + z * z), m22 = 1 - 2 * (x * x + y * y);
        if (cam)
        {
            r[0] = static_cast<float>(std::atan2(2 * (y * z + x * w), m22));
            r[1] = static_cast<float>(std::asin(std::clamp(-2 * (x * z - y * w), -1.0, 1.0)));
            r[2] = static_cast<float>(std::atan2(2 * (x * y + z * w), m00));
        }
        else
        {
            r[0] = static_cast<float>(std::atan2(-2 * (y * z - x * w), m22));
            r[1] = static_cast<float>(std::asin(std::clamp(2 * (x * z + y * w), -1.0, 1.0)));
            r[2] = static_cast<float>(std::atan2(-2 * (x * y - z * w), m00));
        }
        if (std::fabs(cam ? x * z - y * w : x * z + y * w) > 0.4999999)
        {
            // a quarter turn of the middle angle: the other two turn about the same line, and one says it all
            const double m11 = 1 - 2 * (x * x + z * z);
            r[cam ? 2 : 0] = static_cast<float>(cam ? std::atan2(-2 * (x * y - z * w), m11) : std::atan2(2 * (y * z + x * w), m11));
            r[cam ? 0 : 2] = 0.0f;
        }
    }
    // is it too far for one frame of the scene: another place, not a movement. spin: only the angle is another one (sparks that
    // are drawn at any angle in each frame, on a hand that moves): the place is still between the two
    bool ujJump(const UjTrs &e, double a[4], double b[4], double &dot, bool &spin)
    {
        ujQuat(e.prev + 3, e.cam, a);
        ujQuat(e.target + 3, e.cam, b);
        dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
        const float x = e.target[0] - e.prev[0], y = e.target[1] - e.prev[1], z = e.target[2] - e.prev[2];
        spin = !(std::fabs(dot) >= 0.866); // (60 degrees)
        return (spin && e.cam) || !(x * x + y * y + z * z <= 200.0f * 200.0f);
    }
    void ujMix(const UjTrs &e, float t, float out[9])
    {
        double a[4], b[4], dot = 1.0;
        bool spin = false;
        std::memcpy(out, e.target, sizeof(e.target));
        if (t >= 1.0f || ujJump(e, a, b, dot, spin))
            return;
        for (int i = 0; i < 9; ++i)
            if (i < 3 || i >= 6)
                out[i] = e.prev[i] + (e.target[i] - e.prev[i]) * t;
        if (!spin && std::memcmp(e.prev + 3, e.target + 3, 12) != 0)
        {
            double q[4], n = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                q[i] = a[i] * (1.0 - t) + (dot < 0.0 ? -b[i] : b[i]) * t;
                n += q[i] * q[i];
            }
            n = std::sqrt(n);
            for (double &x : q)
                x /= n;
            ujAngles(q, e.cam, out + 3);
        }
        for (int i = 0; i < 9; ++i)
            if (!std::isfinite(out[i]))
                out[i] = e.target[i]; // nunca manda NaN/inf para a camera ou um objeto
    }

    void rdVec(const uint8_t *rdram, uint32_t a, float *v) { std::memcpy(v, rdram + (a & 0x01FFFFFFu), 12); }
    void wrVec(uint8_t *rdram, uint32_t a, const float *v) { std::memcpy(rdram + (a & 0x01FFFFFFu), v, 12); }

    UjTrs &ujEntry(uint32_t obj, const float v[9], bool cam)
    {
        auto it = g_ujTrs.find(obj);
        // novo, ou sem aplicacao no quadro anterior (escondido, recriado): comeca parado no valor novo
        if (it == g_ujTrs.end() || it->second.frame + 1u < g_ujFrameSerial)
        {
            UjTrs e{};
            std::memcpy(e.prev, v, sizeof(e.prev));
            std::memcpy(e.target, v, sizeof(e.target));
            e.cam = cam;
            e.frame = g_ujFrameSerial;
            e.scene = g_ujScene;
            return g_ujTrs.insert_or_assign(obj, e).first->second;
        }
        std::memcpy(it->second.target, v, sizeof(it->second.target));
        it->second.frame = g_ujFrameSerial;
        it->second.scene = g_ujScene;
        return it->second;
    }

    bool ujMoving(const UjTrs &e) { return std::memcmp(e.prev, e.target, sizeof(e.prev)) != 0; }

    // SetTRS 0x1a0270 e o setter de camera 0x19fb10 refeitos em C++ com as mesmas funcoes de matriz (stubs nativos
    // sceVu0*, sem desvio do guest). Chamar as originais de dentro dos hooks (e do ujReapply, com contexto falso e a
    // pilha movida) deixava uma troca de thread do EE no meio retomar o codigo original com esse contexto: pilha e ra
    // errados, a pilha de matrizes (*(gp-0x3F4)+0x1C0) sem devolver o espaco, e a tela ficava preta no meio de um UJ
    // depois de um tempo. As matrizes de trabalho ficam na mesma pilha de matrizes do jogo, acima do topo (nada e
    // chamado no meio, entao ninguem mais a usa).
    void ujVu0(void (*fn)(uint8_t *, R5900Context *, PS2Runtime *), uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t a0,
               uint32_t a1, uint32_t a2, float f12 = 0.0f)
    {
        R5900Context t = *ctx;
        t.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(a0));
        t.r[5] = _mm_set_epi64x(0, static_cast<int64_t>(a1));
        t.r[6] = _mm_set_epi64x(0, static_cast<int64_t>(a2));
        t.f[12] = f12;
        fn(rdram, &t, runtime);
    }
    uint32_t ujMatScratch(uint8_t *rdram, R5900Context *ctx)
    {
        uint32_t base = 0, top = 0;
        std::memcpy(&base, rdram + ((getRegU32(ctx, 28) - 0x3F4u) & 0x01FFFFFFu), 4);
        std::memcpy(&top, rdram + ((base + 0x1C0u) & 0x01FFFFFFu), 4);
        return ((top + 15u) & ~15u) & 0x01FFFFFFu;
    }
    void ujWr4(uint8_t *rdram, uint32_t a, float x, float y, float z, float w)
    {
        const float v[4] = {x, y, z, w};
        std::memcpy(rdram + (a & 0x01FFFFFFu), v, 16);
    }
    void ujSetTrsNative(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t obj, const float out[9])
    {
        const uint32_t m = ujMatScratch(rdram, ctx), pos = m + 0x40u, rot = m + 0x50u;
        ujWr4(rdram, m + 0x00u, out[6], 0.0f, 0.0f, 0.0f);
        ujWr4(rdram, m + 0x10u, 0.0f, out[7], 0.0f, 0.0f);
        ujWr4(rdram, m + 0x20u, 0.0f, 0.0f, out[8], 0.0f);
        ujWr4(rdram, m + 0x30u, 0.0f, 0.0f, 0.0f, 1.0f);
        ujWr4(rdram, pos, out[0], out[1], out[2], 0.0f);
        ujWr4(rdram, rot, out[3], out[4], out[5], 0.0f);
        ujVu0(sceVu0RotMatrix_0x153368, rdram, ctx, runtime, m, m, rot);
        ujVu0(sceVu0TransMatrix_0x153028, rdram, ctx, runtime, obj + 0x40u, m, pos);
        rdram[(obj + 0x8Du) & 0x01FFFFFFu] = 1u;
    }
    void ujSetCamNative(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam, const float out[9])
    {
        std::memcpy(rdram + ((cam + 0xCu) & 0x01FFFFFFu), &out[6], 4); // FOV
        const uint32_t s0 = ujMatScratch(rdram, ctx), m = s0 + 0x10u;
        ujWr4(rdram, m + 0x00u, 1.0f, 0.0f, 0.0f, 0.0f);
        ujWr4(rdram, m + 0x10u, 0.0f, 1.0f, 0.0f, 0.0f);
        ujWr4(rdram, m + 0x20u, 0.0f, 0.0f, 1.0f, 0.0f);
        ujWr4(rdram, m + 0x30u, 0.0f, 0.0f, 0.0f, 1.0f);
        float pi;
        const uint32_t piBits = 0x40490FDBu;
        std::memcpy(&pi, &piBits, 4);
        ujVu0(sceVu0RotMatrixX_0x153218, rdram, ctx, runtime, m, m, 0u, pi);
        ujVu0(sceVu0RotMatrixX_0x153218, rdram, ctx, runtime, m, m, 0u, out[3]);
        ujVu0(sceVu0RotMatrixY_0x1532c0, rdram, ctx, runtime, m, m, 0u, out[4]);
        ujVu0(sceVu0RotMatrixZ_0x153170, rdram, ctx, runtime, m, m, 0u, out[5]);
        ujWr4(rdram, s0, out[0], out[1], out[2], 1.0f);
        ujVu0(sceVu0TransMatrix_0x153028, rdram, ctx, runtime, m, m, s0);
        ujVu0(sceVu0InversMatrix_0x152ef0, rdram, ctx, runtime, m, m, 0u);
        std::memcpy(rdram + ((cam + 0x10u) & 0x01FFFFFFu), rdram + (m & 0x01FFFFFFu), 0x40);
    }

    void ujTrsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1a0270(objeto, pos, rot, escala)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        if (!g_ujApplying || ra < 0x1B9CA0u || ra >= 0x1BA074u)
        {
            g_ujTrsOrig(rdram, ctx, runtime);
            return;
        }
        const uint32_t obj = getRegU32(ctx, 4) & 0x01FFFFFFu, pa = getRegU32(ctx, 5), qa = getRegU32(ctx, 6), sa = getRegU32(ctx, 7);
        float v[9], out[9];
        rdVec(rdram, pa, v);
        rdVec(rdram, qa, v + 3);
        rdVec(rdram, sa, v + 6);
        ujMix(ujEntry(obj, v, false), g_ujFrac, out);
        ujSetTrsNative(rdram, ctx, runtime, obj, out);
        ctx->pc = ra;
    }

    // The camera went to another shot: what is in it is already in its new place too, not between the two (the camera comes
    // after the objects in each frame, so they are put again)
    void ujCut(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        for (auto &[obj, e] : g_ujTrs)
        {
            if (e.cam || e.frame != g_ujFrameSerial || !ujMoving(e))
                continue;
            std::memcpy(e.prev, e.target, sizeof(e.prev));
            ujSetTrsNative(rdram, ctx, runtime, obj, e.target);
        }
    }

    void ujCamHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x19fb10(camera, pos, rot)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        if (!g_ujApplying || ra != 0x1BA218u)
        {
            g_ujCamOrig(rdram, ctx, runtime);
            return;
        }
        const uint32_t cam = getRegU32(ctx, 4) & 0x01FFFFFFu, pa = getRegU32(ctx, 5), qa = getRegU32(ctx, 6);
        float v[9] = {}, out[9];
        rdVec(rdram, pa, v);
        rdVec(rdram, qa, v + 3);
        std::memcpy(&v[6], rdram + cam + 0xCu, 4);
        const UjTrs &view = ujEntry(cam, v, true);
        double q0[4], q1[4], dot;
        bool spin;
        if (ujMoving(view) && ujJump(view, q0, q1, dot, spin))
            ujCut(rdram, ctx, runtime);
        ujMix(view, g_ujFrac, out);
        wrVec(rdram, pa, out);
        wrVec(rdram, qa, out + 3);
        ujSetCamNative(rdram, ctx, runtime, cam, out); // o handler copia pa/qa (ja misturados) para a cena em seguida
        ctx->pc = ra;
    }

    // quadro parado: reaplica a mistura em todos os objetos/cameras do stream (vetores numa area livre abaixo da pilha)
    int ujReapply(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_ujTrs.empty())
            return 0;
        int n = 0;
        float out[9];
        for (const auto &[obj, e] : g_ujTrs)
        {
            if (e.frame != g_ujFrameSerial)
                continue;
            if (!ujMoving(e))
            {
                // it stays, but what holds it may move: the game works out the place of the first child of a thing and
                // forgets there that the thing changed, so each child has to say that it changed too (as it does in the
                // frames of the scene, where everything is put again). Words tied to the camera stayed behind for a picture
                if (!e.cam)
                    rdram[(obj + 0x8Du) & PS2_RAM_MASK] = 1u;
                continue;
            }
            ++n;
            ujMix(e, g_ujFrac, out);
            if (e.cam)
            {
                ujSetCamNative(rdram, ctx, runtime, obj, out);
                if (e.scene)
                {
                    wrVec(rdram, e.scene + 0x30u, out);
                    wrVec(rdram, e.scene + 0x20u, out + 3);
                }
            }
            else
                ujSetTrsNative(rdram, ctx, runtime, obj, out);
        }
        return n;
    }

    uint32_t g_ujTestWho[2] = {0, 0}; // [diag] PS2_UN5_UJTEST: the two fighters
    PS2Runtime::RecompiledFunction g_ujPlayOrig = nullptr;
    // vsync do comeco de cada stream (um UJ pode tocar mais de um): o tempo do stream e o tempo real, entao um quadro do
    // jogo perdido (cena pesada) avanca 2 quadros do stream de uma vez em vez de atrasar em relacao ao audio
    std::unordered_map<uint32_t, uint64_t> g_ujPlayCalls;
    void ujPlayHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1b8f90(stream)
    {
        const uint32_t st = getRegU32(ctx, 4) & 0x01FFFFFFu;
        const int fps = ps2VideoSettings().activeFps.load(std::memory_order_relaxed);
        int16_t speed = 0;
        if (st)
            std::memcpy(&speed, rdram + st + 0x9Cu, 2);
        if (!g_uj || !st || fps <= 25 || (speed != 0x100 && speed != 0))
        {
            g_ujPlayOrig(rdram, ctx, runtime);
            return;
        }
        const uint64_t tick = g_un5FpsVsyncTick;
        const auto found = g_ujPlayCalls.find(st);
        const uint64_t tick0 = found != g_ujPlayCalls.end() ? found->second : (g_ujPlayCalls[st] = tick);
        static std::unordered_map<uint32_t, uint64_t> s_lastTicks;
        uint64_t &lastTicks = s_lastTicks[st];
        if (found == g_ujPlayCalls.end())
            lastTicks = 0;
        // quadros do stream desde o comeco = quadros do jogo * 25/fps
        // vsyncs desde o comeco (o vsync roda no ritmo escolhido: 60 Hz, ou 120 Hz pelo override); ao menos 1 por chamada.
        // No maximo 1 quadro do stream por chamada: os golpes do UJ (0x367790) disparam quando o quadro do stream e
        // IGUAL ao da tabela e a fila e sequencial, entao um quadro pulado perderia o golpe e travaria os seguintes. Um
        // quadro do jogo perdido vira atraso que os quadros seguintes recuperam (a 60 sobra folga: 0,42 por quadro).
        // The sound plays in real time: a machine that does not reach the chosen rate makes the vsyncs late, and the scene and its
        // blows fell behind the voices. The scene follows the host's clock when that is ahead of the vsyncs (by more than
        // 25 ms: at full speed nothing changes). A stall counts up to one second, a pause not at all. PS2_UN5_UJ_REAL=0: vsyncs only.
        static const bool s_real = [] { const char *e = std::getenv("PS2_UN5_UJ_REAL"); return !(e && *e == '0'); }();
        struct RealClock
        {
            std::chrono::steady_clock::time_point last;
            uint64_t tick;
            double sum; // in vsyncs
            uint32_t waits;
        };
        static std::unordered_map<uint32_t, RealClock> s_clock;
        RealClock &rc = s_clock[st];
        const auto wall = std::chrono::steady_clock::now();
        const uint32_t waits = g_ps2PauseWaits.load(std::memory_order_relaxed);
        if (found == g_ujPlayCalls.end())
            rc = {wall, tick, 1.0, waits};
        const double ahead = std::chrono::duration<double>(wall - rc.last).count() * static_cast<double>(g_ujVsyncHz);
        rc.sum += waits == rc.waits ? std::min(ahead, static_cast<double>(g_ujVsyncHz)) : static_cast<double>(tick - rc.tick);
        rc.waits = waits;
        rc.last = wall;
        rc.tick = tick;
        const double real = s_real ? rc.sum - 0.025 * static_cast<double>(g_ujVsyncHz) : 0.0;
        const uint64_t ticks = std::max({tick - tick0 + 1u, lastTicks + 1u, static_cast<uint64_t>(std::max(real, 0.0))});
        lastTicks = ticks;
        // o quadro devido sai do relogio e e comparado com o quadro REAL do stream (+0x90): o jogo nao chama o player em
        // todo quadro (falha uma vez a cada ~12 vsyncs), e um contador proprio saia de sincronia (o stream andava ~21/s e
        // atrasava em relacao ao audio). +1: como no PAL, a primeira chamada ja mostra o quadro 1.
        uint32_t frame = 0;
        std::memcpy(&frame, rdram + st + 0x90u, 4);
        // [diag] PS2_UN5_UJTEST=2: the scene's frame against the host's clock, and the life of both at every change
        static const bool s_ujHit = [] { const char *e = std::getenv("PS2_UN5_UJTEST"); return e && *e == '2'; }();
        if (s_ujHit)
        {
            static std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> s_from;
            static float s_life[2];
            if (found == g_ujPlayCalls.end())
                s_from[st] = wall;
            const double sec = std::chrono::duration<double>(wall - s_from[st]).count();
            bool hit = false;
            for (int i = 0; i < 2; ++i)
            {
                float life = 0.0f;
                if (g_ujTestWho[i])
                    std::memcpy(&life, rdram + g_ujTestWho[i] + 0x6Cu, 4);
                hit = hit || life != s_life[i];
                s_life[i] = life;
            }
            if (hit || frame == 0u || (tick - tick0) % 120u == 0u)
                std::fprintf(stderr, "[ujhit] %06x frame %u scene %.3f clock %.3f life %.4f %.4f%s\n", st, frame, frame / 25.0, sec, s_life[0], s_life[1], hit ? " *" : "");
        }
        // [diag] PS2_UN5_UJWATCH=1: watchpoint no quadro do stream (+0x90), escritores em un5_uj_watch.txt
        if (static bool s_watched = false; !s_watched && std::getenv("PS2_UN5_UJWATCH"))
        {
            s_watched = true;
            std::freopen("un5_uj_watch.txt", "w", stderr);
            ps2WatchArm(rdram, st + 0x90u);
        }
        const uint64_t hz = static_cast<uint64_t>(g_ujVsyncHz);
        const uint64_t due = ticks * 25u / hz + 1u;
        // The picture runs from the frame before to this one and arrives when the next is due: what moves is then in its place
        // together with what only appears there (a light, a word, a cut), which has no way in between
        const uint64_t lead = std::gcd(static_cast<uint64_t>(25), hz);
        g_ujStreamT = static_cast<double>(ticks * 25u + lead) / static_cast<double>(hz) + 1.0;
        const uint64_t before = 0;
        const uint64_t after = frame < due ? 1u : 0u;
        const bool behind = static_cast<uint64_t>(frame) + 1u < due;
        const uint64_t calls = ticks;
        const int16_t step = static_cast<int16_t>((after - before) * 0x100u);
        std::memcpy(rdram + st + 0x9Cu, &step, 2);
        g_ujFrac = behind ? 1.0f : static_cast<float>(calls * 25u % hz + lead) / static_cast<float>(hz);
        uint32_t scene = 0;
        std::memcpy(&scene, rdram + st + 0x78u, 4);
        g_ujScene = scene & 0x01FFFFFFu;
        if (step)
        {
            ++g_ujFrameSerial;
            for (auto &[obj, e] : g_ujTrs)
                std::memcpy(e.prev, e.target, sizeof(e.prev));
        }
        // quadro parado: a mistura vai ANTES da chamada (que so apaga as notas): a thread do EE as vezes troca no meio do
        // player e o runtime retoma direto no codigo original, pulando o resto deste hook (~1 vez a cada 12 vsyncs)
        const auto t0 = std::chrono::steady_clock::now();
        int moved = 0;
        g_ujApplying = false;
        if (!step && g_ujInterp)
            moved = ujReapply(rdram, ctx, runtime);
        const auto t1 = std::chrono::steady_clock::now();
        g_ujApplying = g_ujInterp && step;
        g_ujPlayOrig(rdram, ctx, runtime);
        g_ujApplying = false;
        if (g_ujLog && g_ujLogLines < 200000u)
        {
            ++g_ujLogLines;
            const auto t2 = std::chrono::steady_clock::now();
            std::fprintf(g_ujLog, "P v%llu f%llu st=%06x step=%d frac=%.2f objs=%zu moved=%d play=%lldus reapply=%lldus\n",
                         (unsigned long long)tick, (unsigned long long)g_ps2GameFrames.load(std::memory_order_relaxed), st,
                         step / 0x100, g_ujFrac, g_ujTrs.size(), moved,
                         (long long)std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count(),
                         (long long)std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        }
        const int16_t normal = 0x100;
        std::memcpy(rdram + st + 0x9Cu, &normal, 2);
    }

    PS2Runtime::RecompiledFunction g_qteUpdOrig = nullptr, g_qteDrawOrig = nullptr;
    void qteUpdateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // abaixo
    void qteDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void qteDiagEnd();

    void onVsync(PS2Runtime &runtime, uint8_t *rdram, uint64_t tick)
    {
        // Bug do jogo: diorama 6 do Collection ("White Fang of the Leaf!?", DIO6) - a Chiyo (dio6cyb) so e desenhada se
        // o grupo de itens da loja do personagem dela foi comprado (0x6c6ea0), mas a tabela do ETC (0x6EE660, linha 4)
        // marca o grupo 9 (Choji) em vez do 19 (Chiyo, ifcyb). Corrige quando o ETC esta carregado.
        if (etcLoaded(rdram))
        {
            uint32_t chiyoGroup = 0;
            std::memcpy(&chiyoGroup, rdram + 0x6EE87Cu, 4);
            if (chiyoGroup == 9u && std::memcmp(rdram + 0x6EE880u, "\xD0\x39\x61\x00", 4) == 0)
            {
                chiyoGroup = 19u;
                std::memcpy(rdram + 0x6EE87Cu, &chiyoGroup, 4);
            }
        }
        if (!g_ujVertOrig) // vertices da API 2D (formas do UJ, arco do HUD do RPG); por cima da variante do modulo NTSC
        {
            g_ujVertOrig = runtime.lookupFunction(0x001831C0u);
            if (g_ujVertOrig)
                runtime.replaceFunction(0x001831C0u, &ujShapeVertexHook);
        }
        if (!g_wideFxOrig)
        {
            g_wideFxOrig = runtime.lookupFunction(0x00184E60u);
            if (g_wideFxOrig)
                runtime.replaceFunction(0x00184E60u, &wideScreenFxHook);
        }
        if (!g_wideRectOrig)
        {
            g_wideRectOrig = runtime.lookupFunction(0x0035F410u);
            if (g_wideRectOrig)
                runtime.replaceFunction(0x0035F410u, &wideScreenRectHook);
        }
        if (!g_wideRectIOrig)
        {
            g_wideRectIOrig = runtime.lookupFunction(0x0035FB00u);
            if (g_wideRectIOrig)
                runtime.replaceFunction(0x0035FB00u, &wideScreenRectIHook);
        }
        if (!g_matTrackOrig)
        {
            g_matTrackOrig = runtime.lookupFunction(0x001AA130u);
            if (g_matTrackOrig)
                runtime.replaceFunction(0x001AA130u, &matTrackHook);
        }
        if (!g_wideInsetOrig)
        {
            g_wideInsetOrig = runtime.lookupFunction(0x0010E670u);
            if (g_wideInsetOrig)
                runtime.replaceFunction(0x0010E670u, &wideInsetCamHook);
        }
        if (!g_camLogScrOrig)
        {
            g_camLogScrOrig = runtime.lookupFunction(0x0010EEE0u);
            if (g_camLogScrOrig)
                runtime.replaceFunction(0x0010EEE0u, &camLogScrHook);
        }
        // [diag] com PS2_GS_TRACE=1: captura da GS 3 s depois de cada UJ terminar (gs_trace/captura_N), para comparar o
        // quadro depois do ultimo UJ bom com o do primeiro bugado. PS2_UN5_UJ_SHOT=0 desliga.
        static uint64_t s_shotAt = 0;
        if (s_shotAt && tick >= s_shotAt)
        {
            s_shotAt = 0;
            static const bool s_shot = [] { const char *e = std::getenv("PS2_UN5_UJ_SHOT"); return !(e && e[0] == '0'); }();
            if (s_shot)
                GsTrace::armCapture();
        }
        // [diag] PS2_UN5_BREAK_SHOT=1 (com PS2_GS_TRACE=1): captura da GS quando o efeito de quebra do bloqueio de UJ e
        // montado (0x37fb10 cria a camera gp-0x7C), para ver de onde vem o print (StoreImage de 0x10f9a0)
        static const bool s_breakShot = std::getenv("PS2_UN5_BREAK_SHOT") != nullptr;
        if (s_breakShot)
        {
            static uint32_t s_breakCam = 0;
            uint32_t cam = 0;
            rd32(rdram, 0x617EF0u - 0x7Cu, cam);
            if (cam && !s_breakCam)
            {
                std::fprintf(stderr, "[UN5 break] efeito de quebra montado (camera 0x%x) v%llu: captura da GS\n", cam,
                             (unsigned long long)tick);
                GsTrace::armCapture();
            }
            s_breakCam = cam;
        }
        g_rdram = rdram;
        g_un5FpsVsyncTick = tick;
        // [diag] PS2_UN5_LOADLOG=1: estado da tela de loading (obj gp-0x138: +0 estado, +4 contador, +0x14/+0x15) e do fade
        // global (gp-0x38C) a cada vsync em que algo muda, mais o painel do Clear Conditions (0x390834) -> un5_load.txt
        static const bool s_loadLog = std::getenv("PS2_UN5_LOADLOG") != nullptr;
        if (s_loadLog)
        {
            uint32_t lo = 0, fade = 0;
            rd32(rdram, 0x617EF0u - 0x138u, lo);
            rd32(rdram, 0x617EF0u - 0x38Cu, fade);
            uint32_t st0 = 0, c4 = 0, f14 = 0, fa = 0, fb = 0;
            lo &= 0x01FFFFFFu;
            fade &= 0x01FFFFFFu;
            if (lo)
            {
                rd32(rdram, lo, st0);
                rd32(rdram, lo + 4u, c4);
                rd32(rdram, lo + 0x14u, f14);
            }
            if (fade)
            {
                rd32(rdram, fade + 4u, fa);
                rd32(rdram, fade + 8u, fb);
            }
            const bool panel = g_un5PanelTick + 3u >= g_un5FpsVsyncTick;
            static uint64_t s_key = ~0ull;
            const uint64_t key = (uint64_t(st0 & 0xFF) << 56) ^ (uint64_t(f14 & 0xFFFF) << 40) ^ (uint64_t(panel) << 39) ^
                                 (uint64_t(lo != 0) << 38) ^ (uint64_t(fa) << 16) ^ uint64_t(fb);
            if (key != s_key)
            {
                s_key = key;
                if (FILE *lf = std::fopen("un5_load.txt", "a"))
                {
                    std::fprintf(lf, "v%llu load=%x state=%u cnt=%u f14=%08x | fade=%x w4=%08x w8=%08x | panel=%d\n",
                                 (unsigned long long)tick, lo, st0, c4, f14, fade, fa, fb, panel ? 1 : 0);
                    std::fclose(lf);
                }
            }
        }
        const uint32_t st = battleStatus(rdram);
        if (st != g_battleStatus)
        {
            g_battleStatus = st;
            if (std::getenv("PS2_UN5_FPS_LOG"))
                std::fprintf(stderr, "[UN5 fps] estado da luta: %u\n", st);
        }
        g_battle = st != 0u;
        un5ItemBurstInstall();
        const bool uj = inUltimateJutsu(rdram);
        // instalados no primeiro UJ (por cima das variantes do modulo NTSC, que ja estao na tabela nessa hora)
        static const bool s_ujLogOn = std::getenv("PS2_UN5_UJLOG") != nullptr;
        if (!g_blurOrig && std::getenv("PS2_UN5_BLURLOG"))
        {
            g_blurOrig = runtime.lookupFunction(0x0010D430u);
            if (g_blurOrig)
                runtime.replaceFunction(0x0010D430u, &blurLogHook);
        }
        if (!g_loadPickOrig && std::getenv("PS2_UN5_LOADING"))
        {
            g_loadPickOrig = runtime.lookupFunction(0x00206980u);
            g_loadPickForce = std::clamp(std::atoi(std::getenv("PS2_UN5_LOADING")), 0, 12);
            if (g_loadPickOrig)
                runtime.replaceFunction(0x00206980u, &loadPickHook);
        }
        if (!g_motDrawOrig && std::getenv("PS2_UN5_MOTLOG"))
        {
            g_motDrawOrig = runtime.lookupFunction(0x001BFF50u);
            g_motAdvOrig = runtime.lookupFunction(0x001BF9A0u);
            g_motSeekOrig = runtime.lookupFunction(0x001BFD70u);
            if (g_motDrawOrig && g_motAdvOrig && g_motSeekOrig)
            {
                g_motLog = std::fopen("un5_mot.log", "w");
                runtime.replaceFunction(0x001BFF50u, &motDrawHook);
                runtime.replaceFunction(0x001BF9A0u, &motAdvHook);
                runtime.replaceFunction(0x001BFD70u, &motSeekHook);
                std::fprintf(stderr, "[UN5 mot] log de modelos/animacoes: F10 grava 120 quadros em un5_mot.log\n");
            }
        }
        if (uj && !g_ujVertOrig)
        {
            g_ujVertOrig = runtime.lookupFunction(0x001831C0u);
            if (g_ujVertOrig)
                runtime.replaceFunction(0x001831C0u, &ujShapeVertexHook);
        }
        if (uj && !g_qteUpdOrig && g_ujHooks)
        {
            g_qteUpdOrig = runtime.lookupFunction(0x00378780u);
            if (g_qteUpdOrig)
                runtime.replaceFunction(0x00378780u, &qteUpdateHook);
            g_qteDrawOrig = runtime.lookupFunction(0x00378870u);
            if (g_qteDrawOrig)
                runtime.replaceFunction(0x00378870u, &qteDrawHook);
        }
        if (uj && !g_ujAnimOrig && (s_ujLogOn || g_ujHooks))
        {
            if (s_ujLogOn)
                g_ujLog = std::fopen("un5_uj.log", "w");
            g_ujAnimOrig = runtime.lookupFunction(0x001BF9A0u);
            if (g_ujAnimOrig)
                runtime.replaceFunction(0x001BF9A0u, &ujAnimLog);
            // [diag] PS2_UN5_UJ_BLOOM=0: bloom/blur do UJ sem o hook (passo fixo por quadro do jogo, como sem interpolacao)
            static const bool s_bloomHook = [] { const char *e = std::getenv("PS2_UN5_UJ_BLOOM"); return !(e && e[0] == '0'); }();
            if (g_ujHooks && s_bloomHook)
            {
                g_ujBloomOrig = runtime.lookupFunction(0x0037CAB0u);
                g_ujTimelineOrig = runtime.lookupFunction(0x0037C270u);
                if (g_ujBloomOrig && g_ujTimelineOrig)
                {
                    runtime.replaceFunction(0x0037CAB0u, &ujBloomHook);
                    runtime.replaceFunction(0x0037C270u, &ujTimelineHook);
                }
            }
            if (s_ujLogOn)
            {
                g_ujStreamOrig = runtime.lookupFunction(0x001B92C0u);
                if (g_ujStreamOrig)
                    runtime.replaceFunction(0x001B92C0u, &ujStreamLog);
            }
        }
        if (g_ujLog && uj != g_uj)
        {
            std::fprintf(g_ujLog, "== UJ %s v%llu\n", uj ? "comecou" : "terminou", (unsigned long long)tick);
            std::fflush(g_ujLog);
        }
        if (uj != g_uj)
        {
            if (!uj)
                s_shotAt = tick + 180u;
            if (!uj)
                ujShapeDump();
            qteDiagEnd();
            g_uj = uj;
            g_ujTrs.clear();
            g_ujAnimCarry.clear();
            g_ujBloomFrame.clear();
            g_ujPlayCalls.clear();
            // a opcao do F1 vale do comeco ao fim de cada UJ (trocar no meio misturaria os dois ritmos)
            g_uj60 = uj && g_ujHooks && ps2VideoSettings().ujInterp.load(std::memory_order_relaxed);
            if (g_requested == 2u && wantedFps() != 30)
                std::fprintf(stderr, "[UN5 fps] Ultimate Jutsu %s: %s\n", uj ? "comecou" : "terminou",
                             uj ? (g_uj60 ? "interpolado no ritmo escolhido" : "25 fps (PAL)") : "volta ao escolhido");
        }
        apply(current());
    }

    // g_un5FpsAnimFull ligado durante a chamada (tambem se uma troca de thread do EE desenrolar a pilha)
    struct AnimFullScope
    {
        AnimFullScope() { ++g_un5FpsAnimFull; }
        ~AnimFullScope() { --g_un5FpsAnimFull; }
    };

    // QTE dos UJ (objeto em gp-0x88 = 0x617E68, criado por 0x377f20, tipos 1..6; update 0x378780 chamado uma vez por
    // quadro do jogo em 0x1f6fb4): o timer +0x64 (duracao +0x68, vinda do script por 0x3789f0), as fases e as animacoes
    // contam quadros do jogo. No UJ a 60/120 o update anda 30 vezes por segundo (qteStepNow), a mesma duracao dos 30
    // fps. Os apertos (gatilho do controle, *(gp-0x3F4)+0x1C + porta*0x78 +0x68) dos quadros pulados entram no proximo
    // que anda. [diag] PS2_UN5_QTE60=0 desliga.
    uint32_t g_qtePadAcc[2] = {};
    // [diag] resumo de cada QTE no stderr ("[UN5 qte]"); PS2_UN5_QTELOG=1: uma linha por chamada em un5_qte.log
    struct QteDiag
    {
        uint32_t obj = 0;
        uint64_t v0 = 0, vLast = 0, f0 = 0, calls = 0, runs = 0;
        int fps = 0;
        int16_t type = 0, state = 0;
        int32_t timer = 0, len = 0, timerMax = 0;
    } g_qteDiag;
    void qteDiagEnd()
    {
        QteDiag &d = g_qteDiag;
        if (!d.obj)
            return;
        const double secs = static_cast<double>(d.vLast - d.v0) / static_cast<double>(std::max(1, g_ujVsyncHz));
        std::fprintf(stderr, "[UN5 qte] tipo %d: %.2f s (%llu vsyncs, %llu quadros), chamadas %llu, updates %llu, "
                             "timer %d (max %d) / duracao %d, estado %d, fps %d\n",
                     d.type, secs, (unsigned long long)(d.vLast - d.v0),
                     (unsigned long long)(g_ps2GameFrames.load(std::memory_order_relaxed) - d.f0),
                     (unsigned long long)d.calls, (unsigned long long)d.runs, d.timer, d.timerMax, d.len, d.state, d.fps);
        d = QteDiag{};
    }
    void qteDiagCall(const uint8_t *rdram, uint32_t obj, bool run)
    {
        static FILE *s_log = std::getenv("PS2_UN5_QTELOG") ? std::fopen("un5_qte.log", "w") : nullptr;
        QteDiag &d = g_qteDiag;
        obj &= 0x01FFFFFFu;
        if (obj != d.obj)
        {
            qteDiagEnd();
            if (!obj || obj + 0x70u > PS2_RAM_SIZE)
                return;
            d.obj = obj;
            d.v0 = g_un5FpsVsyncTick;
            d.f0 = g_ps2GameFrames.load(std::memory_order_relaxed);
            std::memcpy(&d.type, rdram + obj + 4u, 2);
        }
        d.vLast = g_un5FpsVsyncTick;
        d.fps = ps2VideoSettings().activeFps.load(std::memory_order_relaxed);
        ++d.calls;
        d.runs += run ? 1u : 0u;
        std::memcpy(&d.state, rdram + obj + 0x62u, 2);
        std::memcpy(&d.timer, rdram + obj + 0x64u, 4);
        std::memcpy(&d.len, rdram + obj + 0x68u, 4);
        d.timerMax = std::max(d.timerMax, d.timer);
        if (s_log)
            std::fprintf(s_log, "v%llu f%llu obj=%06x tipo=%d run=%d estado=%d timer=%d dur=%d fps=%d\n",
                         (unsigned long long)g_un5FpsVsyncTick,
                         (unsigned long long)g_ps2GameFrames.load(std::memory_order_relaxed), obj, d.type, run ? 1 : 0,
                         d.state, d.timer, d.len, d.fps);
    }
    // o QTE anda neste quadro do jogo? 30 por segundo (o tempo do jogo a 30 fps): quadros * 30/fps passa de um inteiro
    bool qteStepNow(int fps)
    {
        if (fps <= 30)
            return true;
        const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
        return (f + 1u) * 30u / static_cast<uint64_t>(fps) != f * 30u / static_cast<uint64_t>(fps);
    }
    // O timer e os contadores da base (0x36af70 -> 0x36b080 timer, 0x36d910, 0x36b3e0, 0x36c520...) andam no DESENHO
    // (vtable +0xC, 0x378870), que roda todo quadro para o QTE nao piscar. Num quadro pulado o desenho roda e o que ele
    // mudou nos primeiros 0x100 bytes do objeto (o menor tipo tem 0x100) e desfeito na proxima entrada de um dos hooks:
    // so os bytes que ainda estao como o desenho deixou (o UJ do BTL escreve +0xD4 "comecar" entre um quadro e outro).
    // Nada e restaurado depois da chamada: se uma troca de thread do EE pular o fim do hook, o quadro so fica sem desfazer.
    constexpr uint32_t kQteSnap = 0x100u;
    struct QteSnap
    {
        uint32_t obj = 0;
        uint8_t before[kQteSnap], after[kQteSnap];
    } g_qteSnap;
    void qteUndoDraw(uint8_t *rdram)
    {
        QteSnap &sn = g_qteSnap;
        if (!sn.obj)
            return;
        uint32_t cur = 0;
        if (rd32(rdram, 0x617EF0u - 0x88u, cur) && (cur & 0x01FFFFFFu) == sn.obj)
        {
            uint8_t *p = rdram + sn.obj;
            for (uint32_t i = 0; i < kQteSnap; ++i)
                if (p[i] == sn.after[i])
                    p[i] = sn.before[i];
        }
        sn.obj = 0;
    }
    void qteDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x378870(qte)
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_QTE60"); return !(e && e[0] == '0'); }();
        if (ctx->pc != 0x00378870u)
        {
            g_qteDrawOrig(rdram, ctx, runtime);
            return;
        }
        qteUndoDraw(rdram);
        uint32_t q = getRegU32(ctx, 4);
        if (q == 0u)
            rd32(rdram, 0x617EF0u - 0x88u, q);
        q &= 0x01FFFFFFu;
        const int fps = ujActiveFps();
        if (!s_on || fps <= 30 || q == 0u || q + kQteSnap > PS2_RAM_SIZE || qteStepNow(fps))
        {
            g_qteDrawOrig(rdram, ctx, runtime);
            return;
        }
        static uint8_t s_before[kQteSnap];
        std::memcpy(s_before, rdram + q, kQteSnap);
        g_qteDrawOrig(rdram, ctx, runtime);
        if (g_ps2GuestUnwinding)
            return;
        std::memcpy(g_qteSnap.before, s_before, kQteSnap);
        std::memcpy(g_qteSnap.after, rdram + q, kQteSnap);
        g_qteSnap.obj = q;
    }
    void qteUpdateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x378780(qte)
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_QTE60"); return !(e && e[0] == '0'); }();
        // 0x1f6fb4 chama com a0 = 0: a funcao pega o QTE de gp-0x88 sozinha
        uint32_t q = getRegU32(ctx, 4);
        if (q == 0u)
            rd32(rdram, 0x617EF0u - 0x88u, q);
        if (ctx->pc == 0x00378780u)
        {
            qteUndoDraw(rdram);
            const int fps = ujActiveFps();
            qteDiagCall(rdram, q, !(s_on && q) || qteStepNow(fps));
        }
        uint32_t sys = 0;
        // retomada depois de preempcao (pc no meio da funcao): segue o original
        if (!s_on || ctx->pc != 0x00378780u || ujActiveFps() <= 30 || q == 0u ||
            !rd32(rdram, 0x617EF0u - 0x3F4u, sys) || (sys & 0x01FFFFFFu) == 0u)
        {
            g_qtePadAcc[0] = g_qtePadAcc[1] = 0u;
            g_qteUpdOrig(rdram, ctx, runtime);
            return;
        }
        constexpr uint32_t kQteButtons = 0xF0FFu; // direcoes, botoes e L/R; Select/Start/L3/R3 nao
        const uint32_t pad = (sys & 0x01FFFFFFu) + 0x1Cu;
        if (!qteStepNow(ujActiveFps()))
        {
            for (uint32_t port = 0; port < 2u; ++port)
            {
                uint32_t trg = 0;
                if (rd32(rdram, pad + port * 0x78u + 0x68u, trg))
                    g_qtePadAcc[port] |= trg & kQteButtons;
            }
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        for (uint32_t port = 0; port < 2u; ++port)
        {
            uint32_t trg = 0;
            const uint32_t a = pad + port * 0x78u + 0x68u;
            if (g_qtePadAcc[port] && rd32(rdram, a, trg))
            {
                trg |= g_qtePadAcc[port];
                std::memcpy(rdram + a, &trg, 4u);
            }
            g_qtePadAcc[port] = 0u;
        }
        // sem g_un5FpsAnimFull: o avanco de animacao do UJ (ujAnimLog, d*25/fps << shift) passado a 30 por segundo da o
        // mesmo d*25/30 por update dos 30 fps
        g_qteUpdOrig(rdram, ctx, runtime);
    }
    PS2Runtime::RecompiledFunction g_jkpCharOrig = nullptr, g_jkpObjOrig = nullptr, g_jkpPadFn = nullptr;

    // anda neste quadro do jogo? (contador do flip, ps2NoteGameFrame; parado por mais de 8 vsyncs: anda sempre)
    bool jkpStepNow()
    {
        static uint64_t s_frame = ~0ull, s_since = 0;
        const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
        if (f != s_frame)
        {
            s_frame = f;
            s_since = g_un5FpsVsyncTick;
        }
        else if (g_un5FpsVsyncTick - s_since > 8u)
            return true;
        return (f & ((1u << g_un5FpsShift) - 1u)) == 0u;
    }

    void jkpCharHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x24fb00(personagem)
    {
        if (!g_un5FpsShift || jkpStepNow())
        {
            AnimFullScope full;
            g_jkpCharOrig(rdram, ctx, runtime);
            return;
        }
        // quadro pulado: so o botao da escolha (0x24e360 confere a fase 2, a janela B12 >= 0 e se ja escolheu)
        ctx->r[5] = _mm_set_epi64x(0, -1);
        g_jkpPadFn(rdram, ctx, runtime); // volta com pc = ra
    }

    void jkpObjHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x20db10(objeto do JanKenPon)
    {
        if (!g_un5FpsShift || jkpStepNow())
        {
            AnimFullScope full;
            g_jkpObjOrig(rdram, ctx, runtime);
            return;
        }
        ctx->pc = getRegU32(ctx, 31);
    }

    // Disp_GetVsyncsPerFrame (0x105ee0, lbu v0, 1(a0)). Mov_Setup (0x1058f0) guarda por ela o Disp+1 antes de pedir 1
    // vsync para o filme e o fim do filme (0x105460) restaura o guardado. O Disp+1 e o que o controle escreveu (1 em
    // 60/120, 2 em 30): trocando o fps no F1 entre o guardar e o restaurar, a restauracao do valor velho deixava de
    // parecer restauracao e virava pedido do jogo (g_requested = 1 -> 1 vsync, shift 0, F1 sem efeito) ate a proxima
    // troca de cena pedir 2 de novo. A leitura do Mov_Setup (ra 0x105bb8) recebe o pedido do jogo, que volta certo.
    PS2Runtime::RecompiledFunction g_dispGetOrig = nullptr;
    void dispGetVsyncsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t disp = getRegU32(ctx, 4) & 0x01FFFFFFu, ra = getRegU32(ctx, 31);
        g_dispGetOrig(rdram, ctx, runtime);
        if (ra == 0x00105BB8u && g_disp && disp == g_disp && g_written != 0u && g_requested != 0u)
            SET_GPR_U32(ctx, 2, g_requested);
    }

    void applyUn5Fps(PS2Runtime &runtime)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        g_dispGetOrig = runtime.lookupFunction(0x00105EE0u);
        if (g_dispGetOrig)
            runtime.replaceFunction(0x00105EE0u, &dispGetVsyncsHook);
        g_rdram = runtime.memory().getRDRAM();
        if (const char *e = std::getenv("PS2_UN5_FPS_ACTOR"); e && e[0] == '0')
            g_un5FpsActorDt = 0;
        if (const char *e = std::getenv("PS2_UN5_FPS_ADV"); e && e[0] == '0')
            g_un5FpsAdvDt = 0;
        if (const char *e = std::getenv("PS2_UN5_FPS_WIDGET"); e && e[0] == '0')
            g_un5FpsWidget = 0;
        if (const char *e = std::getenv("PS2_UN5_FPS_JKP"); e && e[0] == '0')
            g_un5FpsJkp = 0;
        if (const char *e = std::getenv("PS2_UN5_FPS_SKILL"); e && e[0] >= '0' && e[0] <= '3')
            g_un5FpsSkill = e[0] - '0';
        if (const char *e = std::getenv("PS2_UN5_FPS_MOVE"); e && e[0] == '0')
            g_un5FpsMove = 0;
        if (const char *e = std::getenv("PS2_UN5_FPS_HIT"); e && e[0] == '0')
            g_un5FpsHit = 0;
        if (const char *e = std::getenv("PS2_UN5_FPS_EV"))
        {
            if (e[0] == '0')
                g_un5FpsEv = 0;
            else if (e[0] == 'p' || e[0] == 'P')
                g_un5FpsEvPal = 1;
        }
        if (const char *e = std::getenv("PS2_UN5_UJ60"); !e || e[0] != '0')
        {
            g_ujPlayOrig = runtime.lookupFunction(0x001B8F90u);
            if (g_ujPlayOrig)
            {
                runtime.replaceFunction(0x001B8F90u, &ujPlayHook);
                g_ujHooks = true;
            }
            if (const char *i = std::getenv("PS2_UN5_UJ_INTERP"); i && i[0] == '0')
                g_ujInterp = false;
            g_ujTrsOrig = runtime.lookupFunction(0x001A0270u);
            g_ujCamOrig = runtime.lookupFunction(0x0019FB10u);
            if (g_ujHooks && g_ujInterp && g_ujTrsOrig && g_ujCamOrig)
            {
                runtime.replaceFunction(0x001A0270u, &ujTrsHook);
                runtime.replaceFunction(0x0019FB10u, &ujCamHook);
            }
            else
                g_ujInterp = false;
        }
        if (hudLogOn())
        {
            g_hudDrawAOrig = runtime.lookupFunction(0x0038AB40u);
            g_hudDrawBOrig = runtime.lookupFunction(0x0038AD00u);
            if (g_hudDrawAOrig)
                runtime.replaceFunction(0x0038AB40u, &hudDrawAHook);
            if (g_hudDrawBOrig)
                runtime.replaceFunction(0x0038AD00u, &hudDrawBHook);
            g_hudDrawCOrig = runtime.lookupFunction(0x0038BB10u);
            if (g_hudDrawCOrig)
                runtime.replaceFunction(0x0038BB10u, &hudDrawCHook);
        }
        if (std::getenv("PS2_UN5_LOADLOG"))
        {
            g_sceneSmOrig = runtime.lookupFunction(0x003A0AC0u);
            if (g_sceneSmOrig)
                runtime.replaceFunction(0x003A0AC0u, &sceneSmHook);
            const uint32_t fa[3] = {0x00184D20u, 0x00184DC0u, 0x00184EF0u};
            for (int i = 0; i < 3; ++i)
            {
                g_fadeLogOrig[i] = runtime.lookupFunction(fa[i]);
                if (g_fadeLogOrig[i])
                    runtime.replaceFunction(fa[i], i == 0 ? &fadeLogHook<0> : i == 1 ? &fadeLogHook<1> : &fadeLogHook<2>);
            }
        }
        g_dialogOpenOrig = runtime.lookupFunction(0x002057A0u);
        if (g_dialogOpenOrig)
            runtime.replaceFunction(0x002057A0u, &dialogOpenHook);
        g_hudDrawDOrig = runtime.lookupFunction(0x003860E0u);
        if (g_hudDrawDOrig)
            runtime.replaceFunction(0x003860E0u, &hudDrawDHook);
        g_wideLangOrig = runtime.lookupFunction(0x001F1A00u);
        if (g_wideLangOrig)
            runtime.replaceFunction(0x001F1A00u, &wideLangDrawHook);
        g_wideSprDrawOrig = runtime.lookupFunction(0x001D1480u);
        if (g_wideSprDrawOrig)
            runtime.replaceFunction(0x001D1480u, &wideBgSpriteHook);

        if (g_un5FpsJkp)
        {
            g_jkpCharOrig = runtime.lookupFunction(0x0024FB00u);
            g_jkpObjOrig = runtime.lookupFunction(0x0020DB10u);
            g_jkpPadFn = runtime.lookupFunction(0x0024E360u);
            if (g_jkpCharOrig && g_jkpPadFn)
                runtime.replaceFunction(0x0024FB00u, &jkpCharHook);
            if (g_jkpObjOrig)
                runtime.replaceFunction(0x0020DB10u, &jkpObjHook);
            if (!g_jkpCharOrig || !g_jkpObjOrig || !g_jkpPadFn)
                std::fprintf(stderr, "[UN5 fps] JanKenPon: funcoes nao achadas (0x24fb00/0x20db10/0x24e360)\n");
        }
        ps2_game_overrides::addVsyncHook(&onVsync);
        std::fprintf(stderr, "[UN5 fps] ritmo de quadros pela janela do F1 (agora %d fps)\n", wantedFps());
    }
}

namespace
{
    // UJ a 60/120 (PS2_UN5_UJ60): o fps do momento, ou 0 fora do UJ
    int ujActiveFps()
    {
        if (!g_uj60 || !g_uj)
            return 0;
        return ps2VideoSettings().activeFps.load(std::memory_order_relaxed);
    }
}

void ps2WatchArmRW(uint8_t *rdram, uint32_t guestAddr); // lib/Kernel/ee_watchpoint.cpp
// [diag] PS2_UN5_LEELOG=1 (un5_lee.log): slot 2 do Lee TS (id 0x43, 0x2c7c20) no golpe de apertar (estado 8, +0xA3C 0x18):
// fase +0x192, nivel/intervalo +0x67F8, voltas +0xB97, velocidade +0xB90, relogio +0x1DC, motion e +0x338
void un5FpsLeeDiag(uint8_t *rdram, uint32_t c)
{
    static std::FILE *s_f = [] { return std::getenv("PS2_UN5_LEELOG") ? std::fopen("un5_lee.log", "w") : nullptr; }();
    static uint32_t s_lines = 0;
    if (!s_f || s_lines >= 400000u)
        return;
    c &= 0x01FFFFFFu;
    auto r32 = [&](uint32_t o) { uint32_t w = 0; rd32(rdram, c + o, w); return w; };
    auto h16 = [&](uint32_t o) { const uint32_t w = r32(o & ~3u); return static_cast<int16_t>((o & 2u) ? (w >> 16) : (w & 0xFFFFu)); };
    if (h16(0x18Eu) != 8 || h16(0xA3Cu) != 0x18)
        return;
    const uint32_t m = r32(0xE70u) & 0x01FFFFFFu;
    uint32_t m98 = 0;
    if (m)
        rd32(rdram, m + 0x98u, m98);
    float frac = 0.0f;
    const uint32_t fb = r32(0x1F8u);
    std::memcpy(&frac, &fb, 4);
    ++s_lines;
    std::fprintf(s_f, "vs %llu gf %llu sh %d 192 %d lvl %d cnt %d B97 %u B90 %d 1E8 %d+%.3f m98 %u 338 %x\n",
                 static_cast<unsigned long long>(g_un5FpsVsyncTick), static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)),
                 g_un5FpsShift, h16(0x192u), static_cast<int8_t>(r32(0x67F8u) & 0xFFu), static_cast<int8_t>((r32(0x67F8u) >> 8) & 0xFFu),
                 (r32(0xB94u) >> 24) & 0xFFu, h16(0xB90u), static_cast<int32_t>(r32(0x1E8u)), frac, m98, r32(0x338u));
    if ((s_lines & 255u) == 0u)
        std::fflush(s_f);
}
// A test "the animation is at frame N" of an update that runs every vsync: true once per 30 fps frame, on the
// first vsync it is seen (as many times as at 30 fps when the animation is slow, and for an update held to that grid).
bool un5FpsOnce(uint32_t site, uint32_t obj)
{
    if (!g_un5FpsShift)
        return true;
    static std::unordered_map<uint64_t, uint64_t> s_last;
    const uint64_t now = g_ps2GameFrames.load(std::memory_order_relaxed), key = uint64_t(site) << 32 | obj;
    auto it = s_last.find(key);
    if (it != s_last.end() && now >= it->second && now - it->second < (1ull << g_un5FpsShift))
        return false;
    if (s_last.size() > 512)
        s_last.clear();
    s_last[key] = now;
    return true;
}
int un5FpsFrameStep()
{
    // [diag] PS2_UN5_PADWATCH=1: na luta, watchpoint de leitura no gatilho do P1 (*(gp-0x3F4) + 0x84): imprime cada pc
    // novo que le os botoes apertados
    static const bool s_padWatch = std::getenv("PS2_UN5_PADWATCH") != nullptr;
    static bool s_padArmed = false;
    if (s_padWatch && !s_padArmed && g_rdram && g_battleStatus == 15u)
    {
        uint32_t sys = 0;
        if (rd32(g_rdram, 0x617EF0u - 0x3F4u, sys) && sys)
        {
            s_padArmed = true;
            ps2WatchArmRW(g_rdram, (sys & 0x01FFFFFFu) + 0x84u);
        }
    }
    // no UJ o que roda "um de cada k quadros" (gerenciador de efeitos 0x355730 etc.) roda 25 vezes por segundo, como no
    // PAL: anda nos quadros do jogo em que quadros * 25/fps passa de um inteiro
    if (const int fps = ujActiveFps(); fps > 25)
    {
        const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
        return (f + 1u) * 25u / static_cast<uint64_t>(fps) != f * 25u / static_cast<uint64_t>(fps) ? 1 : 0;
    }
    return g_un5FpsShift && !jkpStepNow() ? 0 : 1;
}

void un5ItemBurstInstall()
{
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    g_burstOrig[0] = ps2_game_overrides::lookupOverlayFunction("BTL", 0x007777B0u);
    ps2_game_overrides::replaceOverlayFunction("BTL", 0x007777B0u, &burstHook<0>);
    g_burstOrig[1] = ps2_game_overrides::lookupOverlayFunction("BTL", 0x007775A0u);
    ps2_game_overrides::replaceOverlayFunction("BTL", 0x007775A0u, &burstHook<1>);
    g_burstOrig[2] = ps2_game_overrides::lookupOverlayFunction("BTL", 0x007724B0u);
    ps2_game_overrides::replaceOverlayFunction("BTL", 0x007724B0u, &burstHook<2>);
    g_burstOrig[3] = ps2_game_overrides::lookupOverlayFunction("BTL", 0x0075C5D0u);
    ps2_game_overrides::replaceOverlayFunction("BTL", 0x0075C5D0u, &burstHook<3>);
    g_burstOrig[4] = ps2_game_overrides::lookupOverlayFunction("BTL", 0x00758400u);
    ps2_game_overrides::replaceOverlayFunction("BTL", 0x00758400u, &burstHook<4>);
    for (auto f : g_burstOrig)
        if (!f)
            std::fprintf(stderr, "[UN5 fps] an item burst was not found\n");
}

// a time scale (float bits) at the rate in use: / k
uint32_t un5FpsScaleBits(uint32_t f)
{
    return g_un5FpsShift && (f & 0x7F800000u) ? f - (static_cast<uint32_t>(g_un5FpsShift) << 23) : f;
}

// 0x30f5a0: the buttons pressed since the last 30 fps step, for the timer `block` they shorten
int32_t un5FpsMashBits(uint32_t block, uint32_t bits)
{
    static struct { uint32_t block, bits; uint64_t at; } s_m[32];
    static unsigned s_next = 0;
    if (!g_un5FpsShift)
        return static_cast<int32_t>(bits);
    auto *m = &s_m[0];
    int i = 0;
    while (i < 32 && s_m[i].block != block) ++i;
    m = &s_m[i < 32 ? i : s_next++ & 31u];
    if (i == 32 || g_un5FpsVsyncTick - m->at > 8u)
        *m = {block, 0u, 0u};
    m->at = g_un5FpsVsyncTick;
    m->bits |= bits;
    if (!un5FpsFrameStep())
        return 0;
    const uint32_t r = m->bits;
    m->bits = 0u;
    return static_cast<int32_t>(r);
}

// [diag] PS2_UN5_FPS_ETC=0: desliga as correcoes de ritmo do overlay ETC (Shop/Collection/...) do un5_fps.cpppatch
static bool un5FpsEtcOn()
{
    static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_FPS_ETC"); return !(e && e[0] == '0'); }();
    return s_on;
}
int un5FpsEtcShift() { return un5FpsEtcOn() ? g_un5FpsShift : 0; }
int un5FpsEtcStep() { return un5FpsEtcOn() ? un5FpsFrameStep() : 1; }

// Gate do gerenciador de efeitos 0x355730 (entrada da funcao, ra = quem chamou: 0x313b60 tick de interface ou o thunk
// 0x3bd960). [diag] PS2_UN5_FX_GATE=0 desliga (anda todo quadro, como antes de f370d52); a cada 20 s loga quantas
// chamadas foram puladas por chamador.
int un5FpsFxStep(uint32_t ra)
{
    static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_FX_GATE"); return !(e && e[0] == '0'); }();
    const int step = s_on ? un5FpsFrameStep() : 1;
    static uint32_t s_ra[4] = {}, s_run[4] = {}, s_skip[4] = {};
    static auto s_t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 4; ++i)
        if (s_ra[i] == ra || s_ra[i] == 0u)
        {
            s_ra[i] = ra;
            ++(step ? s_run : s_skip)[i];
            break;
        }
    const auto now = std::chrono::steady_clock::now();
    if (now - s_t0 >= std::chrono::seconds(20))
    {
        s_t0 = now;
        std::fprintf(stderr, "[UN5 fx] gate %s:", s_on ? "ligado" : "DESLIGADO");
        for (int i = 0; i < 4 && s_ra[i]; ++i)
        {
            std::fprintf(stderr, " ra=0x%x anda=%u pula=%u;", s_ra[i], s_run[i], s_skip[i]);
            s_run[i] = s_skip[i] = 0u;
        }
        std::fprintf(stderr, "\n");
    }
    return step;
}

// 1 = o pipeline de hit da luta (leitura da colisao, resolucao dos hits e timers +0x200/+0x224) anda neste vsync
int un5FpsHitStep()
{
    return !g_un5FpsShift || !g_un5FpsHit || un5FpsFrameStep() ? 1 : 0;
}

// Volta das animacoes dos personagens (0x255b40 -> 0x1bf9a0, volta em 0x255b80: +0x98 novo < +0xB92 antigo, +0xB97++).
// O avanco que passa do fim descarta o resto e o quadro mostra 0: em 30 fps esse 0 dura um quadro inteiro, em 60/120
// so um vsync. Os golpes que contam voltas (+0xB97, Bola Bola Bola do Lee TS) acabavam mais cedo. Volta num vsync do
// meio: a animacao fica em 0 ate o fim daquele quadro de 30 fps (o vsync do passo inclusive), como em 30 fps.
namespace
{
    struct Un5LoopHold
    {
        uint32_t c, motion;
    };
    Un5LoopHold g_loopHold[8] = {};
}
void un5FpsLoopWrap(uint8_t *rdram, uint32_t c, uint32_t newFrame, uint32_t oldFrame)
{
    if (!g_un5FpsShift || newFrame >= oldFrame || un5FpsFrameStep())
        return;
    c &= 0x01FFFFFFu;
    uint32_t mot = 0, m = 0;
    rd32(rdram, c + 0xE70u, m);
    rd32(rdram, (m & 0x01FFFFFFu) + 0x100u, mot);
    Un5LoopHold *freeSlot = nullptr;
    for (Un5LoopHold &h : g_loopHold)
    {
        if (h.c == c)
        {
            h.motion = mot;
            return;
        }
        if (!h.c && !freeSlot)
            freeSlot = &h;
    }
    if (freeSlot)
        *freeSlot = {c, mot};
}
// delta do avanco (8.8) deste vsync: 0 enquanto segura a volta
// An animation put after another that had ended (+0xB88) is held on its first frame for one update (0x255a40 gives it
// speed 0): a whole frame at 30 fps, 1/k of one here. Its clock then ran k-1/k of a frame ahead of the 30 fps grid, and a
// jutsu's animation ended before its last blow (GAV001). Changed by a jutsu's step (last vsync of the frame before): held
// for the whole frame. Not for the attacks (state 7), which have their own alignment.
namespace
{
    struct NewAnimHold
    {
        uint32_t c;
        uint64_t until; // last vsync held
    } g_newAnimHold[8] = {};
}
static bool newAnimHeld(const uint8_t *rdram, uint32_t c, bool ended = false)
{
    static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_FPS_ANIMHOLD"); return !(e && e[0] == '0'); }();
    if (!s_on || !g_un5FpsShift)
        return false;
    const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed), k = 1ull << g_un5FpsShift;
    int16_t cur, old, kind;
    std::memcpy(&cur, rdram + c + 0xB8Cu, 2);
    std::memcpy(&old, rdram + c + 0xB8Eu, 2);
    std::memcpy(&kind, rdram + c + 0x18Eu, 2);
    NewAnimHold *slot = &g_newAnimHold[0];
    for (NewAnimHold &x : g_newAnimHold)
    {
        if (x.c == c) { slot = &x; break; }
        if (x.until < slot->until) slot = &x;
    }
    if (ended && f % k == 0u && kind != 7)
        *slot = {c, f + k - 1u};
    static const bool s_log = std::getenv("PS2_UN5_STLOG") != nullptr;
    if (s_log && (cur != old || ended || f <= slot->until))
        std::fprintf(stderr, "[anim] f %llu %06x: %d <- %d end %d kind %d until %llu\n", (unsigned long long)f, c, cur, old, ended, kind, (unsigned long long)(slot->c == c ? slot->until : 0));
    return slot->c == c && f <= slot->until && f + k > slot->until;
}
// The same for the update that is skipped after the end of an animation (+0xB88), the one after a jutsu put another there.
void un5FpsAnimEnded(const uint8_t *rdram, uint32_t c)
{
    if (g_un5FpsShift)
        newAnimHeld(rdram, c & 0x01FFFFFFu, true);
}
uint32_t un5FpsLoopDelta(uint8_t *rdram, uint32_t c, uint32_t m, uint32_t delta) // m = motion (+0xE70)
{
    if (newAnimHeld(rdram, c))
        return 0u;
    for (Un5LoopHold &h : g_loopHold)
    {
        if (h.c != c)
            continue;
        uint32_t mot = 0, frame = 0;
        rd32(rdram, (m & 0x01FFFFFFu) + 0x100u, mot);
        rd32(rdram, (m & 0x01FFFFFFu) + 0x98u, frame);
        const bool hold = g_un5FpsShift && mot == h.motion && frame == 0u;
        if (!hold || un5FpsFrameStep())
            h.c = 0u; // o vsync do passo ainda fica em 0 (fim do quadro de 30 fps); o proximo anda
        return hold ? 0u : delta;
    }
    return delta;
}

// Janelas do hitbox (0x227240, $fp = ligado) no pipeline de hit de 30 fps. O contato do vsync do passo testa o hitbox
// calculado no vsync anterior (o ultimo do grupo de k). Em 30 fps cada quadro anda o quadro inteiro e a janela confere os
// quadros inteiros cruzados (0x218d30); em 60/120 uma janela curta (o 2o hit do bola bola do Lee TS desperto, 9..10 com
// 1.25 por quadro = 3 vsyncs) podia ligar e desligar dentro do grupo e o passo nao via nada. Ligado em qualquer vsync
// do grupo fica ligado ate o ultimo dele; se no ultimo vsync o golpe nem chama a janela (fim do golpe: o laco dos slots
// em 0x256700 nao roda), hbStateHook (fim de 0x256700) chama de novo com o slot guardado. PS2_UN5_FPS_HBLATCH=0 desliga.
namespace
{
    struct HbLatch
    {
        uint32_t c, slot, idx, state; // state = golpe (+0x18E << 16 | +0x190) em que ligou
        uint64_t group, lastF;        // group = grupo de k vsyncs em que ligou (borda de subida), lastF = ultima chamada
        bool on;                      // ligado na ultima chamada
    };
    HbLatch g_hbLatch[32] = {};
    bool hbLatchOn()
    {
        static const bool s_off = [] { const char *e = std::getenv("PS2_UN5_FPS_HBLATCH"); return e && e[0] == '0'; }();
        return g_un5FpsShift && g_un5FpsHit && !s_off;
    }
    uint32_t hbState(const uint8_t *rdram, uint32_t c)
    {
        uint32_t a = 0, b = 0;
        std::memcpy(&a, rdram + ((c + 0x18Cu) & 0x01FFFFFFu), 4);
        std::memcpy(&b, rdram + ((c + 0x190u) & 0x01FFFFFFu), 4);
        return (a & 0xFFFF0000u) | (b & 0xFFFFu);
    }
}
// At 30 fps the window is worked out once per frame, with the clock of that moment, and the contact is tested
// at the start of the next one. So here: worked out on the first vsync of the 30 fps frame, where the clock is the same as at
// 30 (un5FpsHbPrev gives it the frame the clock was in one 30 fps frame before), and that answer holds until the last vsync, whose
// hitbox is the one tested. Worked out again on every vsync, a window that ended inside the frame was off by then: Choji's
// down + circle went through its victim (5 hits out of 8 distances at 30 fps, 0 at 60, 1 at 120).
int un5FpsHbLatch(const uint8_t *rdram, uint32_t c, uint32_t slot, uint32_t idx, int on)
{
    if (!hbLatchOn())
        return on;
    const uint64_t k = 1ull << g_un5FpsShift, f = g_ps2GameFrames.load(std::memory_order_relaxed), g = f / k + 1u;
    const uint32_t st = hbState(rdram, c);
    int free = -1, old = 0;
    HbLatch *e = nullptr;
    for (int i = 0; i < 32 && !e; ++i)
    {
        if (g_hbLatch[i].c == c && g_hbLatch[i].slot == slot)
            e = &g_hbLatch[i];
        else if (g_hbLatch[i].group + 2u < g || !g_hbLatch[i].c)
            free = i;
        else if (g_hbLatch[i].group < g_hbLatch[old].group)
            old = i;
    }
    if (e && f % k != 0 && e->group == g && e->state == st)
    {
        e->lastF = f;
        return e->on;
    }
    if (f % k != 0) // first asked for inside the frame: as it is
        return on;
    if (!e)
        e = &g_hbLatch[free >= 0 ? free : old];
    *e = {c, slot, idx, st, g, f, on != 0};
    return on;
}
// Blows whose motion runs slower than a frame per 30 fps frame (0x227500) compare the motion's own frame (+0x98, fraction
// +0x96, step +0x94) with the window, after its step. On the first vsync only a part of that step is done: the frame it will be
// in at the end of the 30 fps frame. Without it those blows hit one 30 fps frame late, from farther away (the red Naruto's combo).
int un5FpsHbMotion(const uint8_t *rdram, uint32_t motion, int frame)
{
    motion &= PS2_RAM_MASK;
    if (!hbLatchOn() || !motion || motion >= 0x2000000u - 0x200u)
        return frame;
    const uint64_t k = 1ull << g_un5FpsShift, left = k - 1u - g_ps2GameFrames.load(std::memory_order_relaxed) % k;
    uint16_t step, part;
    uint32_t head = 0;
    int32_t frames = 0;
    std::memcpy(&step, rdram + motion + 0x94u, 2);
    std::memcpy(&part, rdram + motion + 0x96u, 2);
    std::memcpy(&head, rdram + motion + 0x90u, 4);
    head &= PS2_RAM_MASK;
    if (head && head < 0x2000000u - 0x20u)
        std::memcpy(&frames, rdram + head + 0xCu, 4);
    const int at = frame + static_cast<int>((part + step * left) >> 8);
    return frames > 0 ? std::max(frame, std::min(at, frames - 1)) : at;
}
// The clock block of a blow (+8 = the frame it was in at the last call, +0xC = now): for the window worked out on the first
// vsync, +8 is the frame of one 30 fps frame before, so a window the clock jumps over is seen as at 30. begin = 0 puts it back.
void un5FpsHbPrev(uint8_t *rdram, uint32_t block, int begin)
{
    struct Seen { uint64_t group; int32_t frame, before; };
    static std::unordered_map<uint32_t, Seen> s_seen;
    static uint32_t s_block = 0;
    static int32_t s_was = 0;
    block &= 0x01FFFFFFu;
    if (!begin)
    {
        if (s_block)
            std::memcpy(rdram + s_block + 8u, &s_was, 4);
        s_block = 0;
        return;
    }
    s_block = 0;
    const uint64_t k = 1ull << g_un5FpsShift, f = g_ps2GameFrames.load(std::memory_order_relaxed), g = f / k + 1u;
    if (!hbLatchOn() || f % k != 0 || !block || block >= 0x2000000u - 0x20u)
        return;
    int32_t now;
    std::memcpy(&now, rdram + block + 0xCu, 4);
    std::memcpy(&s_was, rdram + block + 8u, 4);
    if (s_seen.size() > 256)
        s_seen.clear();
    Seen &e = s_seen[block];
    if (e.group != g) // (several hitboxes ask for one block: the first one notes it)
        e = {g, now, e.group + 1u == g && e.frame <= s_was ? e.frame : s_was};
    if (e.before < s_was && s_was <= now) // (a blow that began again, or runs backwards, keeps its own)
    {
        std::memcpy(rdram + block + 8u, &e.before, 4);
        s_block = block;
    }
}

namespace
{
    PS2Runtime::RecompiledFunction g_hbStateOrig = nullptr, g_hbWindowFn = nullptr;
    // Entrada do golpe no quadro de 30 fps. Medido (PS2_UN5_ALIGNLOG): o estado do golpe (+0x18E 7/8) troca depois do
    // pipeline de hit do 0x258690 e antes do passo da animacao 0x256300 (chamado de BTL 0x71eb4c), que no mesmo vsync anda
    // a animacao (0x255a40), roda a funcao de estado e o hitbox (vtable+0x24 = 0x256700) e avanca os blocos (0x255e90).
    // Em 30 fps cada teste de hit ve entao o golpe com um numero inteiro de quadros. Em 60/120 o golpe entrava em
    // qualquer vsync do grupo de k e o teste (so nos vsyncs do passo) via o relogio com ate k-1 vsyncs de atraso: evento
    // de "quadro == N" do golpe caia depois do hit que em 30 fps vinha depois dele (baixo-bola no ar do Lee TS perdia
    // hits). Golpe que entra num vsync do meio espera o proximo vsync do passo para comecar (animacao e funcao de estado
    // paradas ate la, como em 30 fps, onde ele so comecaria no quadro seguinte). PS2_UN5_FPS_ALIGN=0 desliga.
    struct MoveAlign
    {
        uint32_t c, ran;
        uint64_t holdF;
    };
    MoveAlign g_moveAlign[4] = {};
    bool g_moveAlignOn = false;
    PS2Runtime::RecompiledFunction g_moveAdvOrig = nullptr;
    MoveAlign *moveAlignSlot(uint32_t c, bool make)
    {
        MoveAlign *free = nullptr;
        for (MoveAlign &a : g_moveAlign)
        {
            if (a.c == c)
                return &a;
            if (!a.c && !free)
                free = &a;
        }
        if (!make)
            return nullptr;
        if (!free)
            free = &g_moveAlign[0];
        *free = {c, 0xFFFFFFFFu, ~0ull};
        return free;
    }
    bool moveAlignHeld(uint32_t c)
    {
        const MoveAlign *a = g_moveAlignOn ? moveAlignSlot(c, false) : nullptr;
        return a && a->holdF == g_ps2GameFrames.load(std::memory_order_relaxed);
    }
    void moveAdvHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x255a40(personagem)
    {
        const uint32_t c = getRegU32(ctx, 4);
        if (g_moveAlignOn && g_un5FpsShift && g_un5FpsHit && c && ctx->pc == 0x255A40u && getRegU32(ctx, 31) == 0x002565C4u)
        {
            MoveAlign *a = moveAlignSlot(c, true);
            const uint32_t st = hbState(rdram, c), kind = st >> 16;
            const uint64_t k = 1ull << g_un5FpsShift, f = g_ps2GameFrames.load(std::memory_order_relaxed);
            static const bool s_log = std::getenv("PS2_UN5_STLOG") != nullptr;
            if (s_log && st != a->ran)
                std::fprintf(stderr, "[state] f %llu off %llu %06x: %08x -> %08x\n", (unsigned long long)f, (unsigned long long)(f % k), c, a->ran, st);
            if (st != a->ran && a->ran != 0xFFFFFFFFu && (kind == 7u || kind == 8u) && f % k != 0)
            {
                a->holdF = f;
                ctx->pc = 0x002565C4u;
                return;
            }
            a->ran = st;
        }
        g_moveAdvOrig(rdram, ctx, runtime);
    }

    // Maquina de estados do golpe no quadro de 30 fps. 0x250ca0 (laco do 0x258690 depois do pipeline de hit, so com
    // +0x20C <= 0) decide as trocas: 0x735330 anda a fase do golpe (+0x192) pela tabela de fases - fim da animacao
    // (+0xB88), chao, queda, quadro do bloco >= N, todas condicoes de nivel - e o switch troca/encerra o estado. Em
    // 30 fps roda uma vez por quadro, logo depois do teste de hit. Em 60/120 rodava em todo vsync e trocava a fase num
    // vsync do meio, ANTES do teste de hit do hitbox que tinha acabado de ligar: o agarre do Lee TS acertava ja na
    // fase 1 (a vitima era solta no vsync seguinte, sem o atordoamento) e o baixo-bola no ar ia para a fase de pouso e
    // acabava sem testar o hit. Nos golpes (+0x18E 7/8) so roda no vsync do passo. PS2_UN5_FPS_STSTEP=0 desliga.
    PS2Runtime::RecompiledFunction g_stStepOrig = nullptr;
    // [diag] PS2_UN5_UJTEST=1: every Ultimate Jutsu is blocked (0x378A80: 1 = it catches), =2: they catch; while both fighters
    // stand, the first one is put next to the other with full chakra. Logs the states and a JanKenPon (+0xB10).
    void ujTest(uint8_t *rdram, uint32_t c)
    {
        static uint32_t s_first = 0, s_last = 0;
        static uint64_t s_idle = 0;
        static bool s_jkp = false;
        uint32_t o = 0;
        rd32(rdram, (c + 0x20u) & 0x01FFFFFFu, o);
        c &= 0x01FFFFFFu;
        o &= 0x01FFFFFFu;
        if (o < 0x100000u)
            return;
        float me[3], he[3];
        std::memcpy(me, rdram + c + 0x30u, 12);
        std::memcpy(he, rdram + o + 0x30u, 12);
        if (!s_first && me[0] < he[0])
            s_first = c;
        if (c != s_first)
            return;
        g_ujTestWho[0] = c;
        g_ujTestWho[1] = o;
        const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
        const double t = static_cast<double>(f) / (30 << g_un5FpsShift);
        int16_t k[4], jkp;
        std::memcpy(k, rdram + c + 0x18Eu, 4);
        std::memcpy(k + 2, rdram + o + 0x18Eu, 4);
        std::memcpy(&jkp, rdram + c + 0xB10u, 2);
        const uint32_t now = (k[0] & 0xFFu) << 24 | (k[1] & 0xFFu) << 16 | (k[2] & 0xFFu) << 8 | (k[3] & 0xFFu);
        if (now != s_last)
            std::fprintf(stderr, "[ujtest] t %.3f me %d/%X other %d/%X\n", t, k[0], k[1] & 0xFFFF, k[2], k[3] & 0xFFFF);
        s_last = now;
        if ((jkp != 0) != s_jkp)
            std::fprintf(stderr, "[ujtest] t %.3f JanKenPon %d\n", t, jkp);
        s_jkp = jkp != 0;
        if (k[0] != 0 || k[2] != 0)
            s_idle = f;
        else if (f - s_idle == (15ull << g_un5FpsShift))
        {
            const float full = 15.0f, life = 1.0f;
            me[0] = he[0] - 110.0f;
            me[2] = he[2];
            std::memcpy(rdram + c + 0x30u, me, 12);
            std::memcpy(rdram + c + 0x70u, &full, 4);
            std::memcpy(rdram + c + 0x6Cu, &life, 4);
            std::memcpy(rdram + o + 0x6Cu, &life, 4);
        }
    }

    void ujBlocked(uint8_t *, R5900Context *ctx, PS2Runtime *) // 0x378A80()
    {
        SET_GPR_S32(ctx, 2, 0);
        ctx->pc = getRegU32(ctx, 31);
    }

    void stStepHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x250ca0(personagem)
    {
        const uint32_t c = getRegU32(ctx, 4);
        static const bool s_ujTest = std::getenv("PS2_UN5_UJTEST") != nullptr;
        if (s_ujTest && c && ctx->pc == 0x250CA0u)
            ujTest(rdram, c);
        if (g_un5FpsShift && g_un5FpsHit && c && ctx->pc == 0x250CA0u)
        {
            const uint32_t kind = hbState(rdram, c) >> 16;
            // A victim whose hit stop (+0x200) is still pending (-N, flag 4) waits as well: at 30 fps the next update has already
            // turned it into +N, and the state only goes on when the hit stop ends. On the vsyncs in between the victim went
            // from one reaction to the next at once, with the blow of that change, and lost its re-hit lock (+0x224): the last
            // hits of Kisame's circle, circle, up, circle came out all together.
            uint32_t stopFlags = 0, stop = 0;
            rd32(rdram, (c + 0x200u) & 0x01FFFFFFu, stopFlags);
            rd32(rdram, (c + 0x20Cu) & 0x01FFFFFFu, stop);
            const bool pending = ((stopFlags >> 16) & 4u) != 0u && static_cast<int32_t>(stop) < 0;
            // The reactions of a victim (5) change on the same frames: one that ended inside the 30 fps frame went on at once, and the
            // victim's pose was ahead of the next blow, that could miss. PS2_UN5_FPS_REACT=0: as before.
            static const bool s_react = [] { const char *e = std::getenv("PS2_UN5_FPS_REACT"); return !(e && *e == '0'); }();
            if ((kind == 7u || kind == 8u || (kind == 5u && s_react) || pending) && g_ps2GameFrames.load(std::memory_order_relaxed) % (1ull << g_un5FpsShift) != 0)
            {
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
        }
        g_stStepOrig(rdram, ctx, runtime);
    }

    void hbStateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x256700(personagem) = vtable+0x24
    {
        const uint32_t c = getRegU32(ctx, 4);
        const bool entry = ctx->pc == 0x256700u;
        if (entry && c && moveAlignHeld(c))
        {
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_hbStateOrig(rdram, ctx, runtime);
        if (!entry || g_ps2GuestUnwinding || !hbLatchOn() || !g_hbWindowFn || !c)
            return;
        const uint64_t k = 1ull << g_un5FpsShift, f = g_ps2GameFrames.load(std::memory_order_relaxed), g = f / k + 1u;
        if (f % k != k - 1u)
            return;
        auto set = [](R5900Context &x, int r, uint32_t v) { x.r[r] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(v))); };
        auto rd = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
        for (HbLatch &e : g_hbLatch)
        {
            if (e.c != c || !e.on || e.group != g || e.lastF == f || e.state != hbState(rdram, c))
                continue;
            GuestNoPreempt hold;
            R5900Context x = *ctx;
            set(x, 4, c);
            set(x, 5, e.slot);
            set(x, 6, e.idx);
            set(x, 7, rd(c + 0xE70u));
            set(x, 8, rd(c + 0xB88u));
            set(x, 9, c + 0x1DCu);
            set(x, 31, 0x0025683Cu);
            x.pc = 0x227240u;
            g_hbWindowFn(rdram, &x, runtime);
            if (g_ps2GuestUnwinding)
                return;
        }
    }

    // [diag] PS2_UN5_ALIGNLOG=1 (un5_align.log): por vsync, os relogios do personagem (bloco +0x1DC, motion +0xE70) e o
    // estado na entrada/saida do update 0x254c70, do passo da animacao 0x256300 e do avanco dos blocos 0x255e90 (com ra)
    std::FILE *g_alF = nullptr;
    uint32_t g_alN = 0;
    PS2Runtime::RecompiledFunction g_alUpd = nullptr, g_alMo = nullptr, g_alBlk = nullptr;
    void alLine(const uint8_t *rdram, uint32_t c, const char *tag, uint32_t ra)
    {
        if (!g_alF || g_alN > 600000u || !c)
            return;
        auto rd = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
        auto rf = [&](uint32_t a) { float v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
        const uint32_t st = hbState(rdram, c);
        static uint32_t s_keep[4] = {}, s_c[4] = {};
        int slot = 0;
        for (int i = 0; i < 4; ++i)
            if (s_c[i] == c || !s_c[i])
            {
                slot = i;
                break;
            }
        s_c[slot] = c;
        const uint32_t kind = st >> 16;
        if (kind >= 7u)
            s_keep[slot] = 12u; // segue alguns vsyncs depois do golpe
        else if (s_keep[slot])
            --s_keep[slot];
        else
            return;
        ++g_alN;
        const uint32_t m = rd(c + 0xE70u) & 0x01FFFFFFu;
        std::fprintf(g_alF, "gf %llu sh %d c 0x%x %-6s ra 0x%x st %x/%x f192 %d t %.3f t1b8 %.3f F0 0x%x mo98 %u b61 %02x b63 %02x b98 %u stop %d\n",
                     static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), g_un5FpsShift, c, tag, ra, st >> 16,
                     st & 0xFFFFu, static_cast<int16_t>(rd(c + 0x190u) >> 16), rf(c + 0x1F0u), rf(c + 0x1CCu), m ? rd(m + 0xF0u) : 0u,
                     m ? rd(m + 0x98u) : 0u, (rd(c + 0x60u) >> 8) & 0xFFu, (rd(c + 0x60u) >> 24) & 0xFFu, rd(c + 0xB98u) & 0xFFu,
                     static_cast<int32_t>(rd(c + 0x20Cu)));
    }
    // [diag] procura do contador de hits: campos de 16 bits (personagens, gerenciador gp-0x1F0, HUDs gp-0x120) que so
    // sobem de 1 em 1 enquanto um personagem esta num jutsu (+0x18E 8/3); no fim lista os que subiram 10+ vezes.
    struct CntScan
    {
        uint32_t base[6], size[6];
        int n;
        std::vector<uint16_t> last;
        std::vector<uint16_t> inc, bad;
        uint64_t f0, lastGf;
        bool on;
    };
    CntScan g_cs = {};
    void cntScan(const uint8_t *rdram, R5900Context *ctx, uint32_t c)
    {
        if (!g_alF || !c)
            return;
        auto rd = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
        const uint64_t gf = g_ps2GameFrames.load(std::memory_order_relaxed);
        const uint32_t st = hbState(rdram, c);
        const bool jutsu = (st >> 16) == 8u && (st & 0xFFFFu) == 3u;
        if (!g_cs.on)
        {
            if (!jutsu)
                return;
            const uint32_t gp = getRegU32(ctx, 28);
            const uint32_t cand[6] = {c, rd(c + 0x20u), rd(gp - 0x1F0u), rd(gp - 0x120u), rd(gp - 0x11Cu), 0};
            const uint32_t sz[6] = {0x1400u, 0x1400u, 0x1400u, 0x400u, 0x400u, 0};
            g_cs = {};
            for (int i = 0; i < 5; ++i)
                if (cand[i] >= 0x00100000u && cand[i] < 0x01F00000u)
                {
                    g_cs.base[g_cs.n] = cand[i];
                    g_cs.size[g_cs.n++] = sz[i];
                }
            size_t tot = 0;
            for (int i = 0; i < g_cs.n; ++i)
                tot += g_cs.size[i] / 2;
            g_cs.last.assign(tot, 0);
            g_cs.inc.assign(tot, 0);
            g_cs.bad.assign(tot, 0);
            size_t k = 0;
            for (int i = 0; i < g_cs.n; ++i)
                for (uint32_t o = 0; o < g_cs.size[i]; o += 2, ++k)
                    std::memcpy(&g_cs.last[k], rdram + ((g_cs.base[i] + o) & 0x01FFFFFFu), 2);
            g_cs.on = true;
            g_cs.f0 = g_cs.lastGf = gf;
            return;
        }
        if (c != g_cs.base[0])
            return;
        size_t k = 0;
        for (int i = 0; i < g_cs.n; ++i)
            for (uint32_t o = 0; o < g_cs.size[i]; o += 2, ++k)
            {
                uint16_t v;
                std::memcpy(&v, rdram + ((g_cs.base[i] + o) & 0x01FFFFFFu), 2);
                if (v == g_cs.last[k])
                    continue;
                if (v == static_cast<uint16_t>(g_cs.last[k] + 1u))
                    ++g_cs.inc[k];
                else
                    ++g_cs.bad[k];
                g_cs.last[k] = v;
            }
        if (jutsu)
            g_cs.lastGf = gf;
        else if (gf - g_cs.lastGf > 240u)
        {
            std::fprintf(g_alF, "gf %llu CNTSCAN jutsu gf %llu..%llu sh %d\n", static_cast<unsigned long long>(gf),
                         static_cast<unsigned long long>(g_cs.f0), static_cast<unsigned long long>(g_cs.lastGf), g_un5FpsShift);
            k = 0;
            for (int i = 0; i < g_cs.n; ++i)
                for (uint32_t o = 0; o < g_cs.size[i]; o += 2, ++k)
                    if (g_cs.inc[k] >= 10u && g_cs.bad[k] <= 3u)
                        std::fprintf(g_alF, "  CNT reg %d base 0x%x +0x%x inc %u outras %u final %u\n", i, g_cs.base[i], o, g_cs.inc[k], g_cs.bad[k],
                                     g_cs.last[k]);
            g_cs.on = false;
        }
    }
    void alUpdHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t c = getRegU32(ctx, 4);
        if (ctx->pc == 0x00254C70u)
            cntScan(rdram, ctx, c);
        alLine(rdram, c, "upd>", getRegU32(ctx, 31));
        g_alUpd(rdram, ctx, runtime);
        if (!g_ps2GuestUnwinding)
            alLine(rdram, c, "upd<", 0);
    }
    void alMoHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t c = getRegU32(ctx, 4);
        alLine(rdram, c, "mo>", getRegU32(ctx, 31));
        g_alMo(rdram, ctx, runtime);
        if (!g_ps2GuestUnwinding)
            alLine(rdram, c, "mo<", 0);
    }
    void alBlkHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t c = getRegU32(ctx, 4);
        alLine(rdram, c, "blk>", getRegU32(ctx, 31));
        g_alBlk(rdram, ctx, runtime);
        if (!g_ps2GuestUnwinding)
            alLine(rdram, c, "blk<", 0);
    }

    // [diag] quem troca a fase (+0x192) / o estado do golpe: funcoes do laco da luta 0x258690 e do passo do personagem
    constexpr uint32_t kPhFn[] = {0x0021DD30u, 0x0021E9C0u, 0x00225C70u, 0x002262B0u, 0x00227C50u, 0x00227F80u, 0x0021E660u,
                                  0x0021E710u, 0x00250CA0u, 0x00251620u, 0x00251DF0u, 0x00228C10u, 0x00215C00u, 0x00255840u,
                                  0x00227030u, 0x00215380u, 0x0024CEF0u, 0x002102B0u, 0x0020B300u};
    constexpr int kPhN = static_cast<int>(sizeof(kPhFn) / sizeof(kPhFn[0]));
    PS2Runtime::RecompiledFunction g_phOrig[kPhN] = {};
    template <int I> void phHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t c = getRegU32(ctx, 4);
        const bool entry = ctx->pc == kPhFn[I] && c >= 0x00100000u && c < 0x02000000u;
        uint32_t st0 = 0, ph0 = 0;
        if (entry)
        {
            st0 = hbState(rdram, c);
            std::memcpy(&ph0, rdram + ((c + 0x190u) & 0x01FFFFFFu), 4);
        }
        g_phOrig[I](rdram, ctx, runtime);
        if (!entry || !g_alF)
            return;
        uint32_t ph1 = 0;
        std::memcpy(&ph1, rdram + ((c + 0x190u) & 0x01FFFFFFu), 4);
        const uint32_t st1 = hbState(rdram, c);
        if ((st0 != st1 || ph0 != ph1) && ((st0 >> 16) >= 7u || (st1 >> 16) >= 7u))
            std::fprintf(g_alF, "gf %llu PH fn 0x%x c 0x%x st %x/%x p%d -> %x/%x p%d%s\n",
                         static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), kPhFn[I], c, st0 >> 16,
                         st0 & 0xFFFFu, static_cast<int16_t>(ph0 >> 16), st1 >> 16, st1 & 0xFFFFu, static_cast<int16_t>(ph1 >> 16),
                         g_ps2GuestUnwinding ? " (unw)" : "");
    }
    template <int I> void phInstall(PS2Runtime &runtime)
    {
        g_phOrig[I] = runtime.lookupFunction(kPhFn[I]);
        if (g_phOrig[I])
            runtime.replaceFunction(kPhFn[I], &phHook<I>);
        if constexpr (I + 1 < kPhN)
            phInstall<I + 1>(runtime);
    }

    // [diag] sombra do Lee TS (modelo extra +0x6830, ligado por +0x6870): update 0x2c6fe0 (vtable +0x2C, chamado do 0x256700)
    PS2Runtime::RecompiledFunction g_leeShOrig = nullptr;
    void leeShHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t c = getRegU32(ctx, 4);
        const bool entry = ctx->pc == 0x002C6FE0u && c >= 0x00100000u && c < 0x02000000u;
        auto r32 = [&](uint32_t a) { uint32_t v = 0; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
        uint32_t m = 0, f0 = 0, on0 = 0;
        if (entry)
        {
            m = r32(c + 0x6830u);
            on0 = rdram[(c + 0x6870u) & 0x01FFFFFFu];
            f0 = m ? r32(m + 0xF0u) : 0;
        }
        g_leeShOrig(rdram, ctx, runtime);
        if (!entry || !g_alF || !m || !(on0 || rdram[(c + 0x6870u) & 0x01FFFFFFu]))
            return;
        const uint32_t mo = r32(m + 0x90u);
        std::fprintf(g_alF, "gf %llu LEESH c 0x%x st %x/%x on %u -> %u F0 0x%x -> 0x%x v94 0x%x nf %u mot 0x%x%s\n",
                     static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), c, hbState(rdram, c) >> 16,
                     hbState(rdram, c) & 0xFFFFu, on0, static_cast<unsigned>(rdram[(c + 0x6870u) & 0x01FFFFFFu]), f0, r32(m + 0xF0u),
                     r32(m + 0x94u) & 0xFFFFu, mo ? r32(mo + 0xCu) : 0u, mo, g_ps2GuestUnwinding ? " (unw)" : "");
    }

    // [diag] soma no contador de hits: 0x2412f0(personagem, n) soma em +0xA45 (o combo 0x213460 passa para a HUD);
    // chamado por 0x23b330(vitima, flag) e 0x241280(personagem, tipo, flag) e por codigo do BTL
    constexpr uint32_t kCaFn[] = {0x002412F0u, 0x0023B330u, 0x00241280u};
    PS2Runtime::RecompiledFunction g_caOrig[3] = {};
    template <int I> void caHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_alF && ctx->pc == kCaFn[I])
        {
            const uint32_t c = getRegU32(ctx, 4);
            uint8_t pend = 0;
            if (c >= 0x00100000u && c < 0x01FFF000u)
                pend = rdram[(c + 0xA45u) & 0x01FFFFFFu];
            std::fprintf(g_alF, "gf %llu CADD fn 0x%x ra 0x%x c 0x%x a1 %d a2 %d pend %d sh %d\n",
                         static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), kCaFn[I], getRegU32(ctx, 31), c,
                         static_cast<int>(getRegU32(ctx, 5)), static_cast<int>(getRegU32(ctx, 6)), static_cast<int>(static_cast<int8_t>(pend)),
                         g_un5FpsShift);
        }
        g_caOrig[I](rdram, ctx, runtime);
    }
    template <int I> void caInstall(PS2Runtime &runtime)
    {
        g_caOrig[I] = runtime.lookupFunction(kCaFn[I]);
        if (g_caOrig[I])
            runtime.replaceFunction(kCaFn[I], &caHook<I>);
        if constexpr (I + 1 < 3)
            caInstall<I + 1>(runtime);
    }
    // [diag] apertos do controle: Pad_Update 0x113910 (um por quadro do jogo); porta 0 em *(gp-0x3F4): +0x80 segurado,
    // +0x84 gatilho. Grava cada gatilho e cada soltura.
    PS2Runtime::RecompiledFunction g_padLogOrig = nullptr;
    void padLogHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool entry = ctx->pc == 0x00113910u;
        const uint32_t gp = getRegU32(ctx, 28);
        g_padLogOrig(rdram, ctx, runtime);
        if (!entry || !g_alF || g_ps2GuestUnwinding)
            return;
        uint32_t pad = 0, held = 0, trg = 0;
        std::memcpy(&pad, rdram + ((gp - 0x3F4u) & 0x01FFFFFFu), 4);
        if (pad < 0x00100000u || pad >= 0x01FFF000u)
            return;
        std::memcpy(&held, rdram + ((pad + 0x80u) & 0x01FFFFFFu), 4);
        std::memcpy(&trg, rdram + ((pad + 0x84u) & 0x01FFFFFFu), 4);
        static uint32_t s_held = 0;
        if (trg || held != s_held)
            std::fprintf(g_alF, "gf %llu PAD seg 0x%x gat 0x%x sh %d\n", static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)),
                         held, trg, g_un5FpsShift);
        s_held = held;
    }
    // [diag] aviso do contador de hits da HUD 0x213b20(dados, tipo): quem chama e em que vsync
    PS2Runtime::RecompiledFunction g_hitCntOrig = nullptr;
    void hitCntHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_alF && ctx->pc == 0x00213B20u)
            std::fprintf(g_alF, "gf %llu HITCNT ra 0x%x a0 0x%x tipo %d sh %d\n",
                         static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), getRegU32(ctx, 31),
                         getRegU32(ctx, 4), static_cast<int>(getRegU32(ctx, 5)), g_un5FpsShift);
        g_hitCntOrig(rdram, ctx, runtime);
    }

    void applyUn5HbLatch(PS2Runtime &runtime)
    {
        if (std::getenv("PS2_UN5_ALIGNLOG") && (g_alF = std::fopen("un5_align.log", "w")) != nullptr)
        {
            phInstall<0>(runtime);
            g_padLogOrig = runtime.lookupFunction(0x00113910u);
            if (g_padLogOrig)
                runtime.replaceFunction(0x00113910u, &padLogHook);
            caInstall<0>(runtime);
            g_hitCntOrig = runtime.lookupFunction(0x00213B20u);
            if (g_hitCntOrig)
                runtime.replaceFunction(0x00213B20u, &hitCntHook);
            g_leeShOrig = runtime.lookupFunction(0x002C6FE0u);
            if (g_leeShOrig)
                runtime.replaceFunction(0x002C6FE0u, &leeShHook);
            g_alUpd = runtime.lookupFunction(0x00254C70u);
            g_alMo = runtime.lookupFunction(0x00256300u);
            g_alBlk = runtime.lookupFunction(0x00255E90u);
            if (g_alUpd && g_alMo && g_alBlk)
            {
                runtime.replaceFunction(0x00254C70u, &alUpdHook);
                runtime.replaceFunction(0x00256300u, &alMoHook);
                runtime.replaceFunction(0x00255E90u, &alBlkHook);
            }
        }
        g_hbStateOrig = runtime.lookupFunction(0x00256700u);
        g_hbWindowFn = runtime.lookupFunction(0x00227240u);
        if (g_hbStateOrig)
            runtime.replaceFunction(0x00256700u, &hbStateHook);
        if (const char *e = std::getenv("PS2_UN5_FPS_STSTEP"); !(e && e[0] == '0'))
        {
            if (const char *t = std::getenv("PS2_UN5_UJTEST"); t && *t != '2')
                runtime.replaceFunction(0x00378A80u, &ujBlocked);
            g_stStepOrig = runtime.lookupFunction(0x00250CA0u);
            if (g_stStepOrig)
                runtime.replaceFunction(0x00250CA0u, &stStepHook);
        }
        if (const char *e = std::getenv("PS2_UN5_FPS_ALIGN"); !(e && e[0] == '0'))
        {
            g_moveAdvOrig = runtime.lookupFunction(0x00255A40u);
            if (g_moveAdvOrig && g_hbStateOrig)
            {
                runtime.replaceFunction(0x00255A40u, &moveAdvHook);
                g_moveAlignOn = true;
            }
        }
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 hitbox latch", "SLES_556.05", 0x00100008u, 0u, applyUn5HbLatch);

// ---------------------------------------------------------------- [diag] ADX/AHX (audio que para de tocar)
void ADXB_EndDecode_0x127108(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // recompilado
// As chamadas do ADXT da CRI (inicio/parada de faixas e vozes) e, a cada vsync, as mudancas de estado de cada tocador
// (ADXT+1: 0 parado, 1 lendo cabecalho, 2 preparando, 3 tocando, 4 fim da decodificacao, 5 fim, 6 erro), com o vsync.
// Sempre ligado, ate 600 linhas; PS2_UN5_ADXLOG=0 desliga.
namespace
{
    struct AdxHook
    {
        uint32_t addr;
        const char *name;
        PS2Runtime::RecompiledFunction orig;
    };
    AdxHook g_adxHooks[] = {
        {0x001342A8u, "ADXT_Create", nullptr},     {0x00134708u, "ADXT_Destroy", nullptr},
        {0x00137908u, "ADXT_StartAfs", nullptr},   {0x00137C20u, "ADXT_StartMem2", nullptr},
        {0x00137D48u, "ADXT_StartMemIdx", nullptr}, {0x0012DD78u, "ADXT_StartSeamless", nullptr},
        {0x00134BC0u, "ADXT_StartSj", nullptr},    {0x00134D48u, "ADXT_Stop", nullptr},
        {0x00134C78u, "ADXT_StopWithoutLsc", nullptr},
        {0x00130C98u, "ADXSJD_TermSupply", nullptr}, {0x00127078u, "ADXB_CopyExtraBufSte", nullptr},
        {0x00141EC8u, "DTR_Exec", nullptr},        {0x0014DAD8u, "SJX_rcv", nullptr},
    };
    uint32_t g_adxSjd = 0; // [diag] decodificador (ADXSJD) com 2 canais visto em adxsjd_get_wr (gravado pela correcao L/R)
    uint32_t g_sjDumpA = 1, g_sjDumpB = 0;
    uint32_t g_adxLines = 0;
    uint64_t g_adxTick = 0;
    uint32_t g_adxHandles[16] = {};
    int8_t g_adxStat[16] = {};

    // Conserto do anel de saida do RNA do ADX (musica/voz que nao toca): ver adxHeal(). PS2_UN5_ADX_HEAL=0 desliga.
    bool adxHealOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_ADX_HEAL"); return !(e && e[0] == '0'); }();
        return s_on;
    }

    // Blocos que o DTR enviou ao IOP e ainda nao voltaram (granularidade 0x40): vsync do envio + 1; 0 = nao esta no IOP.
    uint32_t g_iopHeldTick[0x200000u / 0x40u] = {};
    void iopHeldMark(uint32_t addr, uint32_t len, uint64_t tick)
    {
        addr &= 0x1FFFFFu;
        for (uint32_t a = addr & ~0x3Fu; a < addr + len && a < 0x200000u; a += 0x40u)
            g_iopHeldTick[a / 0x40u] = static_cast<uint32_t>(tick) + 1u;
    }
    void iopHeldClear(uint32_t addr, uint32_t len)
    {
        addr &= 0x1FFFFFu;
        for (uint32_t a = addr & ~0x3Fu; a < addr + len && a < 0x200000u; a += 0x40u)
            g_iopHeldTick[a / 0x40u] = 0u;
    }

    bool adxLogOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_ADXLOG"); return !(e && e[0] == '0'); }();
        return s_on && g_adxLines < 600u;
    }

    void adxTrack(uint32_t h)
    {
        if (!h)
            return;
        for (uint32_t &x : g_adxHandles)
            if (x == h)
                return;
        for (uint32_t i = 0; i < 16u; ++i)
            if (!g_adxHandles[i])
            {
                g_adxHandles[i] = h;
                g_adxStat[i] = -1;
                return;
            }
    }

    template <int I>
    void adxHooked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), a2 = getRegU32(ctx, 6), a3 = getRegU32(ctx, 7);
        const uint32_t ra = getRegU32(ctx, 31);
        if constexpr (I == 11) // DTR_Exec: o que o servidor de transferencias do ADX acabou de enviar ao IOP (DMA em +0x1C: origem, destino, tamanho)
        {
            const uint32_t d = a0 & 0x01FFFFFFu;
            const bool ok = d + 0x40u <= PS2_RAM_SIZE;
            const uint32_t pre2 = ok ? rdram[d + 2u] : 0u, preDst = ok ? *reinterpret_cast<uint32_t *>(rdram + d + 0x20u) : 0u;
            g_adxHooks[I].orig(rdram, ctx, runtime);
            if (ok && rdram[d + 2u] == 1u)
            {
                const uint32_t dst = *reinterpret_cast<uint32_t *>(rdram + d + 0x20u);
                if (pre2 != 1u || dst != preDst)
                    iopHeldMark(dst, *reinterpret_cast<uint32_t *>(rdram + d + 0x24u), g_adxTick);
            }
            return;
        }
        if constexpr (I == 12) // SJX_rcv: o IOP devolve blocos consumidos; a1 = pacote (contagem, depois 0x10 bytes por bloco: +0 flag, +8 ptr, +0xC tam)
        {
            g_adxHooks[I].orig(rdram, ctx, runtime);
            const uint32_t pk = a1 & 0x01FFFFFFu;
            if (pk + 0x20u <= PS2_RAM_SIZE)
            {
                const uint32_t cnt = (std::min)(*reinterpret_cast<uint32_t *>(rdram + pk), 6u);
                for (uint32_t k = 0; k < cnt && pk + 0x10u * (k + 2u) <= PS2_RAM_SIZE; ++k)
                {
                    const uint8_t *en = rdram + pk + 0x10u * (k + 1u);
                    if (en[0] == 0u)
                        iopHeldClear(*reinterpret_cast<const uint32_t *>(en + 8), *reinterpret_cast<const uint32_t *>(en + 0xC));
                }
            }
            return;
        }
        g_adxHooks[I].orig(rdram, ctx, runtime);
        if (!adxLogOn() || I == 9 || I == 10) // TermSupply/CopyExtraBufSte chamam todo vsync: so enchem o limite de linhas
            return;
        ++g_adxLines;
        const uint32_t ret = getRegU32(ctx, 2);
        std::fprintf(stderr, "[UN5 adx] vsync %llu %s(0x%x, 0x%x, 0x%x, 0x%x) -> 0x%x (ra=0x%x)\n", static_cast<unsigned long long>(g_adxTick),
                     g_adxHooks[I].name, a0, a1, a2, a3, ret, ra);
        if (I == 0)
            adxTrack(ret);
        else if (I != 1)
            adxTrack(a0);
        if (I == 1)
            for (uint32_t i = 0; i < 16u; ++i)
                if (g_adxHandles[i] == a0)
                    g_adxHandles[i] = 0u;
    }

    // [diag] PS2_UN5_ADX_SJCALLS=a-b: nos vsyncs a..b, GetChunk/UngetChunk/PutChunk nos 2 aneis de saida do decodificador
    struct SjHook
    {
        uint32_t addr;
        const char *name;
        PS2Runtime::RecompiledFunction orig;
    };
    SjHook g_sjHooks[] = {{0x0014BDF8u, "Get", nullptr}, {0x0014C1C8u, "Unget", nullptr}, {0x0014BFF8u, "Put", nullptr}};
    uint32_t g_sjCallsA = 1, g_sjCallsB = 0;

    template <int I>
    void sjHooked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sj = getRegU32(ctx, 4), id = getRegU32(ctx, 5), a2 = getRegU32(ctx, 6), a3 = getRegU32(ctx, 7);
        const uint32_t ra = getRegU32(ctx, 31);
        g_sjHooks[I].orig(rdram, ctx, runtime);
        if (!g_adxSjd || g_adxTick < g_sjCallsA || g_adxTick > g_sjCallsB)
            return;
        const uint32_t sjL = *reinterpret_cast<uint32_t *>(rdram + g_adxSjd + 0xCu), sjR = *reinterpret_cast<uint32_t *>(rdram + g_adxSjd + 0x10u);
        if (sj != sjL && sj != sjR)
            return;
        const uint32_t ck = (I == 0 ? a3 : a2) & 0x01FFFFFFu;
        const uint32_t ckData = ck + 8u <= PS2_RAM_SIZE ? *reinterpret_cast<uint32_t *>(rdram + ck) : 0u;
        const uint32_t ckLen = ck + 8u <= PS2_RAM_SIZE ? *reinterpret_cast<uint32_t *>(rdram + ck + 4u) : 0u;
        std::fprintf(stderr, "[UN5 sjc] vs %llu %c %s id=%u %s chunk=0x%x len=0x%x ra=0x%x\n", static_cast<unsigned long long>(g_adxTick),
                     sj == sjL ? 'L' : 'R', g_sjHooks[I].name, id, I == 0 ? "pedido" : "", ckData, ckLen, ra);
        (void)a2;
    }

    template <size_t... Is>
    void installSjHooks(PS2Runtime &runtime, std::index_sequence<Is...>)
    {
        ((g_sjHooks[Is].orig = runtime.lookupFunction(g_sjHooks[Is].addr),
          g_sjHooks[Is].orig ? (void)runtime.replaceFunction(g_sjHooks[Is].addr, &sjHooked<Is>) : (void)0),
         ...);
    }

    template <size_t... Is>
    void installAdxHooks(PS2Runtime &runtime, std::index_sequence<Is...>)
    {
        ((g_adxHooks[Is].orig = runtime.lookupFunction(g_adxHooks[Is].addr),
          g_adxHooks[Is].orig ? (void)runtime.replaceFunction(g_adxHooks[Is].addr, &adxHooked<Is>) : (void)0),
         ...);
    }

    // O anel de saida de cada canal do RNA (SJUNI, 0x4000 bytes no IOP) perde as vezes um bloco (um unico bloco de 0x200..0x400 B que o
    // IOP nunca avisa ter consumido). O servidor do RNA (PS2RNA_ExecHndl) so dispara a transferencia (DTR) quando o espaco livre de
    // TODOS os canais e exatamente rna+0x2C (0x4000) e num UNICO no; com o bloco perdido o tocador fica em PREP para sempre (musica ou
    // voz muda e, se o jogo espera a voz acabar, o jogo trava). Aqui, com o RNA ligado, o DTR parado e a lista de dados vazia, se a soma
    // livre ficar abaixo do tamanho por ~30 vsyncs, o anel e refeito como um no [base, tamanho] (nos extras voltam ao pool em sj+0x14).
    // O pedaco perdido pode estar no meio (buraco entre os nos livres) ou nas pontas (achado pelas marcas g_iopHeldTick).
    void adxHeal(uint8_t *rdram, uint64_t tick)
    {
        static uint32_t s_bad[16][2] = {};
        const auto r32 = [&](uint32_t a) -> uint32_t
        {
            a &= 0x01FFFFFFu;
            return a + 4u <= PS2_RAM_SIZE ? *reinterpret_cast<uint32_t *>(rdram + a) : 0u;
        };
        const auto sumList = [&](uint32_t head)
        {
            uint32_t tot = 0, guard = 0;
            for (uint32_t n = head; n && guard < 64u; n = r32(n), ++guard)
                tot += r32(n + 0xCu);
            return tot;
        };
        for (uint32_t r = 0; r < 16u; ++r)
        {
            const uint32_t rna = 0x00408590u + 0x64u * r;
            if (rdram[rna] != 1u || rdram[rna + 0x52u] < 1u || rdram[rna + 0x52u] > 2u)
                continue;
            const uint32_t want = r32(rna + 0x2Cu);
            for (uint32_t c = 0; c < static_cast<uint32_t>(rdram[rna + 0x52u]); ++c)
            {
                const uint32_t dtr = r32(rna + 0x10u + 4u * c) & 0x01FFFFFFu, ch = r32(rna + 8u + 4u * c), sj = r32(ch + 8u);
                const bool idle = dtr && dtr + 0x40u <= PS2_RAM_SIZE && rdram[dtr + 2u] == 0u;
                const uint32_t freeSum = sumList(r32(sj + 0x18u)), dataSum = sumList(r32(sj + 0x1Cu));
                if (!idle || !want || want > 0x10000u || rdram[rna + 0x58u] != 1u || freeSum + dataSum == want)
                {
                    s_bad[r][c & 1u] = 0;
                    continue;
                }
                if (++s_bad[r][c & 1u] != 30u)
                    continue;
                struct Nd
                {
                    uint32_t addr, ptr, len;
                } nd[32];
                uint32_t nn = 0;
                for (uint32_t n = r32(sj + 0x18u), g = 0; n && g < 32u && nn < 32u; n = r32(n), ++g)
                    nd[nn++] = {n, r32(n + 8u), r32(n + 0xCu)};
                std::sort(nd, nd + nn, [](const Nd &x, const Nd &y) { return x.ptr < y.ptr; });
                const uint32_t missing = want - freeSum;
                uint32_t gapSum = 0;
                for (uint32_t k = 0; k + 1u < nn; ++k)
                    if (nd[k].ptr + nd[k].len < nd[k + 1u].ptr)
                        gapSum += nd[k + 1u].ptr - (nd[k].ptr + nd[k].len);
                uint32_t spanStart = nn ? nd[0].ptr : 0u;
                uint32_t spanEnd = nn ? nd[nn - 1u].ptr + nd[nn - 1u].len : 0u;
                uint32_t need = (nn && spanEnd - spanStart < want) ? want - (spanEnd - spanStart) : 0u;
                if (nn && need && dataSum == 0u && gapSum + need == missing)
                {
                    const auto heldOld = [&](uint32_t a)
                    {
                        a &= 0x1FFFFFu;
                        return g_iopHeldTick[a / 0x40u] && tick - (g_iopHeldTick[a / 0x40u] - 1u) >= 200u;
                    };
                    while (need && spanStart >= 0x40u && heldOld(spanStart - 0x40u))
                    {
                        spanStart -= 0x40u;
                        need -= 0x40u;
                    }
                    while (need && heldOld(spanEnd))
                    {
                        spanEnd += 0x40u;
                        need -= 0x40u;
                    }
                }
                bool fixed = false;
                if (dataSum == 0u && nn >= 1u && need == 0u && spanEnd - spanStart == want)
                {
                    const uint32_t head = r32(sj + 0x18u);
                    uint32_t pool = r32(sj + 0x14u);
                    const uint32_t tailField = r32(sj + 0xCu);
                    for (uint32_t k = 0; k < nn; ++k)
                    {
                        if (nd[k].addr == head)
                            continue;
                        uint8_t *np = rdram + (nd[k].addr & 0x01FFFFFFu);
                        *reinterpret_cast<uint32_t *>(np + 0x0u) = pool;
                        *reinterpret_cast<uint32_t *>(np + 0x8u) = 0u;
                        *reinterpret_cast<uint32_t *>(np + 0xCu) = 0u;
                        pool = nd[k].addr;
                        if (nd[k].addr == tailField)
                            *reinterpret_cast<uint32_t *>(rdram + (sj & 0x01FFFFFFu) + 0xCu) = head;
                    }
                    uint8_t *hp = rdram + (head & 0x01FFFFFFu);
                    *reinterpret_cast<uint32_t *>(hp + 0x8u) = spanStart;
                    *reinterpret_cast<uint32_t *>(hp + 0xCu) = want;
                    *reinterpret_cast<uint32_t *>(hp + 0x0u) = 0u;
                    *reinterpret_cast<uint32_t *>(rdram + (sj & 0x01FFFFFFu) + 0x14u) = pool;
                    fixed = true;
                }
                std::fprintf(stderr, "[UN5 adxheal] vsync %llu rna 0x%x canal %u: livre 0x%x de 0x%x -> %s\n", static_cast<unsigned long long>(tick), rna, c,
                             freeSum, want, fixed ? "anel refeito" : "NAO consertado");
            }
        }
    }

    // PS2RNA_ExecHndl (0x14A6F0) starts a track when the output rings are empty: it takes the first free piece of each ring
    // twice and, if that is not the whole ring, sits in an endless loop with the highest priority and the game freezes. The
    // free space is the whole ring by then, but blocks the IOP gave back out of order (or with an odd end: 0x202 bytes)
    // leave it in up to four neighbouring pieces, and two turns do not join them. Here the pieces of a ring that is all
    // free become the one piece they describe before the function looks. PS2_UN5_ADX_JOIN=0: not done.
    PS2Runtime::RecompiledFunction g_rnaExecOrig = nullptr;
    uint32_t g_rnaJoins = 0;

    void joinFreePieces(uint8_t *rdram, uint32_t sj, uint32_t want)
    {
        const auto at = [&](uint32_t a) -> uint32_t & { return *reinterpret_cast<uint32_t *>(rdram + (a & 0x01FFFFFCu)); };
        if (!sj || !want || want > 0x10000u || at(sj + 0x1Cu) != 0u)
            return;
        const uint32_t head = at(sj + 0x18u);
        uint32_t node[8], n = 0, sum = 0, lo = 0xFFFFFFFFu, hi = 0;
        for (uint32_t p = head; p; p = at(p))
        {
            if (n == 8u)
                return;
            node[n++] = p;
            sum += at(p + 0xCu);
            lo = std::min(lo, at(p + 8u));
            hi = std::max(hi, at(p + 8u) + at(p + 0xCu));
        }
        // pieces never overlap: as much space as the ring, within the ring's length, is the ring
        // (two pieces are common and the function joins them itself)
        if (n < 3u || sum != want || hi - lo != want)
            return;
        at(head) = 0u;
        at(head + 8u) = lo;
        at(head + 0xCu) = want;
        for (uint32_t i = 1; i < n; ++i)
        {
            at(node[i]) = at(sj + 0x14u);
            at(node[i] + 8u) = 0u;
            at(node[i] + 0xCu) = 0u;
            at(sj + 0x14u) = node[i];
        }
        if (++g_rnaJoins <= 20u)
            std::fprintf(stderr, "[UN5 adxheal] vsync %llu ring 0x%x: %u free pieces joined\n", static_cast<unsigned long long>(g_adxTick), sj, n);
    }

    void rnaExecHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t rna = getRegU32(ctx, 4) & 0x01FFFFFFu;
        if (ctx->pc == 0x0014A6F0u && rna && rna + 0x64u <= PS2_RAM_SIZE && rdram[rna + 0x58u] == 1u && rdram[rna + 0x52u] <= 2u)
        {
            const auto at = [&](uint32_t a) -> uint32_t { return *reinterpret_cast<uint32_t *>(rdram + (a & 0x01FFFFFCu)); };
            for (uint32_t c = 0; c < rdram[rna + 0x52u]; ++c)
                joinFreePieces(rdram, at(at(rna + 8u + 4u * c) + 8u), at(rna + 0x2Cu));
        }
        g_rnaExecOrig(rdram, ctx, runtime);
    }

    void adxVsync(PS2Runtime &runtime, uint8_t *rdram, uint64_t tick)
    {
        g_adxTick = tick;
        if (adxHealOn())
            adxHeal(rdram, tick);
        // [teste] PS2_UN5_ADX_NOFIX=1: volta o ADXB_EndDecode original (sem o espelho da area extra do un5_overrides)
        static bool s_nofixDone = false;
        if (!s_nofixDone)
        {
            s_nofixDone = true;
            if (const char *e = std::getenv("PS2_UN5_ADX_NOFIX"); e && e[0] == '1')
            {
                runtime.replaceFunction(0x00127108u, &ADXB_EndDecode_0x127108);
                std::fprintf(stderr, "[UN5 adx] ADXB_EndDecode original (sem o espelho)\n");
            }
        }
        // [diag] PS2_UN5_ADX_SJDUMP=a-b: nos vsyncs a..b, os 2 aneis de saida (L, R) do decodificador (16 palavras cada)
        static const bool s_sjParsed = []
        {
            if (const char *e = std::getenv("PS2_UN5_ADX_SJDUMP"))
                std::sscanf(e, "%u-%u", &g_sjDumpA, &g_sjDumpB);
            return true;
        }();
        (void)s_sjParsed;
        if (g_adxSjd && tick >= g_sjDumpA && tick <= g_sjDumpB)
        {
            std::fprintf(stderr, "[UN5 sj] vs %llu", static_cast<unsigned long long>(tick));
            for (uint32_t c = 0; c < 2u; ++c)
            {
                const uint32_t sj = *reinterpret_cast<uint32_t *>(rdram + g_adxSjd + 0xCu + 4u * c) & 0x01FFFFFFu;
                std::fprintf(stderr, " | %c:", c ? 'R' : 'L');
                for (uint32_t w = 0; sj && w < 16u && sj + 4u * w + 4u <= PS2_RAM_SIZE; ++w)
                    std::fprintf(stderr, " %x", *reinterpret_cast<uint32_t *>(rdram + sj + 4u * w));
            }
            std::fprintf(stderr, "\n");
        }
        if (!adxLogOn())
            return;
        for (uint32_t i = 0; i < 16u; ++i)
        {
            const uint32_t h = g_adxHandles[i] & 0x01FFFFFFu;
            if (!h || h + 2u > PS2_RAM_SIZE)
                continue;
            const int8_t st = static_cast<int8_t>(rdram[h + 1u]);
            if (st != g_adxStat[i])
            {
                if (g_adxStat[i] != -1 || st != 0)
                {
                    ++g_adxLines;
                    std::fprintf(stderr, "[UN5 adx] vsync %llu tocador 0x%x estado %d -> %d\n", static_cast<unsigned long long>(tick),
                                 g_adxHandles[i], g_adxStat[i], st);
                }
                g_adxStat[i] = st;
            }
        }
    }

    void applyUn5AdxLog(PS2Runtime &runtime)
    {
        if (!adxLogOn() && !adxHealOn())
            return;
        installAdxHooks(runtime, std::make_index_sequence<sizeof(g_adxHooks) / sizeof(g_adxHooks[0])>{});
        if (const char *e = std::getenv("PS2_UN5_ADX_JOIN"); adxHealOn() && !(e && e[0] == '0'))
        {
            g_rnaExecOrig = runtime.lookupFunction(0x0014A6F0u);
            if (g_rnaExecOrig)
                runtime.replaceFunction(0x0014A6F0u, &rnaExecHook);
        }
        if (const char *e = std::getenv("PS2_UN5_ADX_SJCALLS"))
        {
            std::sscanf(e, "%u-%u", &g_sjCallsA, &g_sjCallsB);
            installSjHooks(runtime, std::make_index_sequence<sizeof(g_sjHooks) / sizeof(g_sjHooks[0])>{});
        }
        ps2_game_overrides::addVsyncHook(&adxVsync);
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 adx log", "SLES_556.05", 0x00100008u, 0u, applyUn5AdxLog);

// ---------------------------------------------------------------- ADX estereo: L e R no mesmo passo
// adxsjd_get_wr (0x131030) pega o espaco livre de cada anel de saida (um por canal), mas calcula quantas amostras
// decodificar so pelo espaco do L (chunk[0]). O decodificador escreve essa quantidade nos dois aneis, na posicao do L, e
// entrega a cada anel min(espaco dele, decodificado). Quando o R tem menos espaco que o L, o R perde a diferenca e fica
// atrasado no anel ate a faixa acabar: L/R desencontrados, som engasgado (no fim do ADX da tela de titulo).
// Isso acontece porque o DTR de cada canal manda pro IOP o que cabe la, e no recomp o IOP libera L e R em momentos
// diferentes. Aqui a contagem vira o menor espaco entre os canais. PS2_UN5_ADX_LRFIX=0 desliga.
extern bool g_ps2GuestUnwinding; // ps2_runtime.cpp
void adxsjd_get_wr_0x131030(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // recompilado
namespace
{
    uint32_t g_adxLrFixes = 0;

    void adxsjdGetWrLr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // chamada nova: a0 = decodificador, a2 = &amostras; retomada no meio (depois de preempcao): s2 e s7 (do prologo)
        const bool fresh = ctx->pc == 0x00131030u;
        const uint32_t sjd = getRegU32(ctx, fresh ? 4 : 18) & 0x01FFFFFFu;
        const uint32_t out = getRegU32(ctx, fresh ? 6 : 23) & 0x01FFFFFFu;
        adxsjd_get_wr_0x131030(rdram, ctx, runtime);
        // parou antes de gravar *a2 (a retomada passa aqui de novo); em 0x126938 (j do fim) ja gravou
        if (g_ps2GuestUnwinding && ctx->pc != 0x00126938u)
            return;
        if (!sjd || sjd + 0x40u > PS2_RAM_SIZE || !out || out + 4u > PS2_RAM_SIZE)
            return;
        g_adxSjd = sjd;
        const uint32_t adxb = *reinterpret_cast<uint32_t *>(rdram + sjd + 4u) & 0x01FFFFFFu;
        if (!adxb || adxb + 0xECu > PS2_RAM_SIZE)
            return;
        // canais como FUN_00126950: mono com expansao para estereo (+0xE8) conta 2
        int32_t nch = static_cast<int8_t>(rdram[adxb + 0xEu]);
        if (nch == 1 && *reinterpret_cast<uint32_t *>(rdram + adxb + 0xE8u))
            nch = 2;
        if (nch != 2)
            return;
        const int32_t lenL = *reinterpret_cast<int32_t *>(rdram + sjd + 0x20u);
        const int32_t lenR = *reinterpret_cast<int32_t *>(rdram + sjd + 0x28u);
        int32_t &n = *reinterpret_cast<int32_t *>(rdram + out);
        const int32_t lim = (lenR < lenL ? lenR : lenL) / 2;
        if (lim >= n)
            return;
        if (g_adxLrFixes++ < 8u)
            std::fprintf(stderr, "[UN5 adx] L/R: espaco L 0x%x R 0x%x, decodifica %d em vez de %d amostras\n", lenL, lenR, lim, n);
        n = lim < 0 ? 0 : lim;
    }

    void applyUn5AdxLr(PS2Runtime &runtime)
    {
        if (const char *e = std::getenv("PS2_UN5_ADX_LRFIX"); e && e[0] == '0')
            return;
        // todas as entradas da tabela da funcao: a retomada depois de preempcao entra pelo endereco do meio
        uint32_t n = 0;
        for (uint32_t a = 0x00131030u; a <= 0x0013114Cu; a += 4u)
            n += runtime.replaceFunction(a, &adxsjdGetWrLr) ? 1u : 0u;
        std::fprintf(stderr, "[UN5 adx] L/R no mesmo passo no decodificador estereo (%u entradas)\n", n);
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 adx L/R", "SLES_556.05", 0x00100008u, 0u, applyUn5AdxLr);

// Disp_SetVsyncsPerFrame (0x1076a0) com o patch: guarda o pedido e devolve o que vale agora.
// O jogo as vezes guarda o Disp+1 e depois o restaura por aqui (eventos do modo aventura): o que ele leu era o valor do
// controle (1 em 60 fps), e virava o pedido; o jogo ficava em 1 vsync por quadro com shift 0 (tudo 2x) e o F1 nao
// mudava nada. Um pedido igual ao que o controle escreveu e diferente do ultimo pedido e essa restauracao: ignorado.
uint32_t un5FpsVsyncsPerFrame(uint32_t disp, uint32_t requested)
{
    g_disp = disp & 0x01FFFFFFu;
    static uint32_t s_restores = 0;
    if (g_written != 0u && requested == g_written && requested != g_requested)
    {
        if (++s_restores <= 5u)
            std::fprintf(stderr, "[UN5 fps] o jogo pediu %u vsyncs/quadro, o valor que o controle escreveu (restauracao): fica %u\n", requested,
                     g_requested);
    }
    else
    {
        if (requested != g_requested)
            std::fprintf(stderr, "[UN5 fps] o jogo pediu %u vsyncs/quadro (antes %u)\n", requested, g_requested);
        g_requested = requested;
    }
    const State s = current();
    g_un5FpsShift = s.shift;
    g_written = s.vsyncs;
    return s.vsyncs;
}

PS2_REGISTER_GAME_OVERRIDE("UN5 fps", "SLES_556.05", 0x00100008u, 0u, applyUn5Fps);

// Bloqueio de UJ (efeito de quebra, strmcmn.ccs): o print dos cacos e o alvo 256x256 em 15360, baixado pela tarefa do
// efeito (0x37ffb0 -> 0x10f9a0) depois que a lista do quadro do bloqueio copia o fb0 para la. Esse quadro (estado 5 de
// 0x782170) nao desenha a cena (so HUD + flash), entao a copia saia so com o HUD. Na entrada de 0x380440 (inicio do
// efeito) GS.cpp monta a mesma copia (reduzida, invertida) da ultima tela inteira e o proximo sceGsExecStoreImage dela
// recebe essa foto. PS2_UN5_BREAK_SNAP=0 desliga.
// Widescreen: a imagem e os cacos (BLT_strbreak, ANM_strbreak) sao modelos 3D feitos para cobrir o 4:3, projetados
// pela camera global (0x37fe20 monta a projecao dela com 0x10e430 a cada quadro do efeito), cuja escala x +0x274 e 0.75
// no widescreen: ficavam no meio. So essa montagem (ra 0x37feb8) sai com 1.0 e a escala volta a 0.75 logo depois, entao
// a camera da luta (montada por outros chamadores, tambem enquanto a tarefa do efeito ainda existe) nao muda. Se uma
// troca de thread pular a volta, o flip do widescreen (un5_overrides.cpp) regrava 0.75 no quadro seguinte.
// PS2_UN5_BREAK_WIDE=0 desliga.
int un5WideOn(); // un5_overrides.cpp
void ps2GsStoreImageSnapshot(uint8_t *rdram, PS2Runtime *runtime, uint32_t sbp, uint32_t fbw, uint32_t psm, uint32_t w,
                             uint32_t h); // lib/Kernel/Stubs/GS.cpp
void ps2GsDumpDisplay(uint8_t *rdram, PS2Runtime *runtime, const char *path); // lib/Kernel/Stubs/GS.cpp
void ps2GlUn5HiresRequest(int op, uint32_t tbp, uint32_t w, uint32_t h); // lib/gs/gs_gl_backend.cpp
namespace
{
    constexpr uint32_t kGlobalCamPtr = 0x61989Cu;
    constexpr uint32_t kBreakTask = 0x617EF0u - 0x5Cu;
    constexpr uint32_t kWideScale = 0x3F400000u, kFullScale = 0x3F800000u; // 0.75, 1.0
    PS2Runtime::RecompiledFunction g_breakStartOrig = nullptr;
    bool g_breakSnap = true, g_breakWide = true;
    uint32_t breakRd32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v = 0;
        a &= 0x01FFFFFFu;
        if (a >= 0x1000u && a + 4u <= PS2_RAM_SIZE)
            std::memcpy(&v, rdram + a, 4u);
        return v;
    }
    void breakWr32(uint8_t *rdram, uint32_t a, uint32_t v)
    {
        a &= 0x01FFFFFFu;
        if (a >= 0x1000u && a + 4u <= PS2_RAM_SIZE)
            std::memcpy(rdram + a, &v, 4u);
    }

    PS2Runtime::RecompiledFunction g_breakProjOrig = nullptr;
    uint32_t g_breakPendingCam = 0; // camera global em 1.0 esperando a montagem da camera do modelo
    void breakPendingRestore(uint8_t *rdram)
    {
        if (g_breakPendingCam && breakRd32(rdram, g_breakPendingCam + 0x274u) == kFullScale)
            breakWr32(rdram, g_breakPendingCam + 0x274u, kWideScale);
        g_breakPendingCam = 0;
    }
    void breakProjHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x10e430(camera, ...)
    {
        const uint32_t cam = getRegU32(ctx, 4) & 0x01FFFFFFu, ra = getRegU32(ctx, 31);
        const bool entry = ctx->pc == 0x0010E430u;
        // 0x37fe20 monta a camera global (ra 0x37feb8) e depois o desenho do modelo (0x1bff50) monta a camera dele
        // (ra 0x1c0188), que copia a escala da global (0x1c03f4): a global fica em 1.0 ate essa segunda montagem
        if (entry && g_breakPendingCam && ra != 0x001C0188u)
            breakPendingRestore(rdram);
        const bool global = entry && ra == 0x0037FEB8u && un5WideOn() && cam &&
                            breakRd32(rdram, cam + 0x274u) == kWideScale;
        const bool model = entry && ra == 0x001C0188u && g_breakPendingCam != 0u && cam;
        if (global)
            breakWr32(rdram, cam + 0x274u, kFullScale);
        if (model && breakRd32(rdram, cam + 0x274u) == kWideScale)
            breakWr32(rdram, cam + 0x274u, kFullScale);
        // [diag] PS2_UN5_BREAK_SHOT=1: montagens durante o efeito (camera, quem chamou)
        static const bool s_log = std::getenv("PS2_UN5_BREAK_SHOT") != nullptr;
        if (s_log && entry && breakRd32(rdram, kBreakTask) != 0u)
        {
            static unsigned s_n = 0;
            if (s_n++ < 60u)
                std::fprintf(stderr, "[UN5 break] 0x10e430 cam=0x%x ra=0x%x global=0x%x%s\n", cam, ra,
                             breakRd32(rdram, kGlobalCamPtr), global || model ? " (1.0)" : "");
        }
        g_breakProjOrig(rdram, ctx, runtime);
        if (g_ps2GuestUnwinding)
            return;
        if (global)
            g_breakPendingCam = cam;
        if (model)
        {
            if (breakRd32(rdram, cam + 0x274u) == kFullScale)
                breakWr32(rdram, cam + 0x274u, kWideScale);
            breakPendingRestore(rdram);
        }
    }

    void breakStartHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x380440(lado)
    {
        if (ctx->pc == 0x00380440u && !g_ps2GuestUnwinding)
        {
            if (g_breakSnap)
                ps2GsStoreImageSnapshot(rdram, runtime, 15360u, 4u, 0u, 256u, 256u);
        }
        g_breakStartOrig(rdram, ctx, runtime);
    }

    void breakVsync(PS2Runtime &runtime, uint8_t *rdram, uint64_t tick)
    {
        const bool active = breakRd32(rdram, kBreakTask) != 0u;
        // fim do efeito: o GL volta a usar a textura da VRAM em 15360 (o bloom do proximo UJ usa a mesma area)
        static bool s_wasActive = false;
        if (s_wasActive && !active)
            ps2GlUn5HiresRequest(2, 0u, 0u, 0u);
        s_wasActive = active;
        // a camera do modelo nao veio (efeito acabou no meio): a global volta depois de 2 vsyncs
        static uint32_t s_pend = 0, s_age = 0;
        s_age = g_breakPendingCam && g_breakPendingCam == s_pend ? s_age + 1u : 0u;
        s_pend = g_breakPendingCam;
        if (s_age >= 2u)
            breakPendingRestore(rdram);
        // [diag] PS2_UN5_BREAK_SHOT=1: a tela exibida em alguns pontos do efeito (ps2_debug_dumps/quebra_<vsyncs>.ppm)
        static const bool s_shots = std::getenv("PS2_UN5_BREAK_SHOT") != nullptr;
        static uint64_t s_t0 = 0;
        static bool s_was = false;
        if (s_shots)
        {
            if (active && !s_was)
                s_t0 = tick;
            if (s_t0)
            {
                static const uint64_t kAt[] = {1, 3, 6, 10, 15, 20, 30, 45, 60, 90};
                for (uint64_t at : kAt)
                    if (tick - s_t0 == at)
                    {
                        char path[96];
                        std::snprintf(path, sizeof(path), "ps2_debug_dumps/quebra_%03llu.ppm", (unsigned long long)at);
                        ps2GsDumpDisplay(rdram, &runtime, path);
                    }
                if (tick - s_t0 > 90u)
                    s_t0 = 0;
            }
        }
        s_was = active;
    }

    // [diag] PS2_UN5_BREAK_SHOT=1: fases do desenho do efeito (0x37fe20(arg): 1 = imagem parada, -1 = quebra) e todo
    // avanco de animacao (0x1bf9a0(anim, delta, a2)) da ANM_strbreak (*(gp-0x68)) enquanto o efeito existe
    PS2Runtime::RecompiledFunction g_breakDrawOrig = nullptr, g_breakAnimOrig = nullptr;
    void breakDrawDiag(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x37fe20(arg)
    {
        static int32_t s_last = 0x7FFFFFFF;
        static unsigned s_n = 0;
        const int32_t arg = static_cast<int32_t>(getRegU32(ctx, 4));
        if (ctx->pc == 0x0037FE20u && s_n < 400u)
        {
            ++s_n;
            const uint32_t anim = breakRd32(rdram, 0x617EF0u - 0x68u) & 0x01FFFFFFu;
            std::fprintf(stderr, "[UN5 break] desenho arg=%d v%llu f%llu anim=0x%x +0x94=%04x +0x100=%08x%s\n", arg,
                         (unsigned long long)g_un5FpsVsyncTick,
                         (unsigned long long)g_ps2GameFrames.load(std::memory_order_relaxed), anim,
                         anim ? (breakRd32(rdram, anim + 0x94u) & 0xFFFFu) : 0u, anim ? breakRd32(rdram, anim + 0x100u) : 0u,
                         arg != s_last ? " <- fase" : "");
            s_last = arg;
        }
        g_breakDrawOrig(rdram, ctx, runtime);
    }
    void breakAnimDiag(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x1bf9a0(anim, delta, a2)
    {
        const uint32_t anim = getRegU32(ctx, 4) & 0x01FFFFFFu;
        if (ctx->pc == 0x001BF9A0u && anim && anim == (breakRd32(rdram, 0x617EF0u - 0x68u) & 0x01FFFFFFu))
        {
            static unsigned s_n = 0;
            if (s_n++ < 400u)
                std::fprintf(stderr, "[UN5 break] avanco anim=0x%x delta=0x%x a2=%u ra=0x%x v%llu shift=%d animFull=%d\n", anim,
                             getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 31),
                             (unsigned long long)g_un5FpsVsyncTick, g_un5FpsShift, g_un5FpsAnimFull);
        }
        g_breakAnimOrig(rdram, ctx, runtime);
    }

    void applyUn5Break(PS2Runtime &runtime)
    {
        if (std::getenv("PS2_UN5_BREAK_SHOT"))
        {
            g_breakDrawOrig = runtime.lookupFunction(0x0037FE20u);
            if (g_breakDrawOrig)
                runtime.replaceFunction(0x0037FE20u, &breakDrawDiag);
            g_breakAnimOrig = runtime.lookupFunction(0x001BF9A0u);
            if (g_breakAnimOrig)
                runtime.replaceFunction(0x001BF9A0u, &breakAnimDiag);
        }
        if (const char *e = std::getenv("PS2_UN5_BREAK_SNAP"); e && e[0] == '0')
            g_breakSnap = false;
        if (const char *e = std::getenv("PS2_UN5_BREAK_WIDE"); e && e[0] == '0')
            g_breakWide = false;
        g_breakStartOrig = runtime.lookupFunction(0x00380440u);
        if (g_breakStartOrig)
            runtime.replaceFunction(0x00380440u, &breakStartHook);
        ps2_game_overrides::addVsyncHook(&breakVsync);
        if (g_breakWide)
        {
            g_breakProjOrig = runtime.lookupFunction(0x0010E430u);
            if (g_breakProjOrig)
                runtime.replaceFunction(0x0010E430u, &breakProjHook);
        }
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 strbreak", "SLES_556.05", 0x00100008u, 0u, applyUn5Break);

// ---------------------------------------------------------------- [diag] atores da luta (clone do taunt, suportes)
// PS2_UN5_ACTORLOG=1: depois de cada chamada do taunt do Naruto (0x2A27B0) e por 400 vsyncs, a cada vsync, as escalas
// dos lados no gerenciador (*(gp+0x50) +0xC8/+0xCC) e cada ator da lista (+0x14, proximo em +0x60): tipo (pela tabela
// 0x8B7C30), dt (+0x278), posicao (+0x30), relogio (+0x438), estado (+0x7E) e velocidade da animacao (motion +0x94).
namespace
{
    PS2Runtime::RecompiledFunction g_actPlayerOrig = nullptr, g_actTauntOrig = nullptr;
    uint32_t g_actGp = 0;
    uint64_t g_actTick = 0, g_actUntil = 0;
    uint32_t g_actLines = 0;
    std::FILE *g_actF = nullptr;

    uint32_t actRd(const uint8_t *ram, uint32_t a)
    {
        a &= 0x01FFFFFFu;
        return a + 4u <= PS2_RAM_SIZE ? *reinterpret_cast<const uint32_t *>(ram + a) : 0u;
    }
    float actRf(const uint8_t *ram, uint32_t a)
    {
        const uint32_t v = actRd(ram, a);
        float f;
        std::memcpy(&f, &v, sizeof(f));
        return f;
    }

    // objetos que passaram pelo update de personagem (0x254c70) e o vsync da ultima vez (jogadores e suportes)
    uint32_t g_actObj[12] = {};
    uint64_t g_actObjTick[12] = {};

    void actPlayerHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_actGp)
            g_actGp = getRegU32(ctx, 28);
        const uint32_t o = getRegU32(ctx, 4) & 0x01FFFFFFu;
        int slot = -1;
        for (int i = 0; i < 12; ++i)
            if (g_actObj[i] == o || (slot < 0 && (!g_actObj[i] || g_actObjTick[i] + 600u < g_actTick)))
                slot = i;
        for (int i = 0; i < 12; ++i)
            if (g_actObj[i] == o)
                slot = i;
        if (slot >= 0)
        {
            g_actObj[slot] = o;
            g_actObjTick[slot] = g_actTick;
        }
        // [diag] PS2_UN5_UPDLOG=1 (un5_upd.log): cada update de personagem (0x254c70) com os timers de hit (+0x200 hit stop,
        // +0x224 trava de re-hit, flags +0x226) e o hit atual (+0xE54/+0xE5C/+0xE3C), antes e depois
        static std::FILE *s_upd = [] { return std::getenv("PS2_UN5_UPDLOG") ? std::fopen("un5_upd.log", "w") : nullptr; }();
        static uint32_t s_updLines = 0;
        if (s_upd && s_updLines < 1000000u)
        {
            ++s_updLines;
            std::fprintf(s_upd, "vs %llu gf %llu sh %d c 0x%x preA40 %08x pre t200 %d/%.2f t224 %d/%.2f f %x E54 %x E5C %d E3C %x 1AC %.3f", static_cast<unsigned long long>(g_actTick),
                         static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), g_un5FpsShift, o, actRd(rdram, o + 0xA40u),
                         static_cast<int32_t>(actRd(rdram, o + 0x20Cu)), actRf(rdram, o + 0x214u), static_cast<int32_t>(actRd(rdram, o + 0x230u)),
                         actRf(rdram, o + 0x238u), actRd(rdram, o + 0x224u) >> 16, actRd(rdram, o + 0xE54u),
                         static_cast<int>(static_cast<int16_t>(actRd(rdram, o + 0xE5Cu))), actRd(rdram, o + 0xE3Cu), actRf(rdram, o + 0x1ACu));
        }
        g_actPlayerOrig(rdram, ctx, runtime);
        if (s_upd && s_updLines < 1000000u)
        {
            std::fprintf(s_upd, " | pos t200 %d/%.2f t224 %d/%.2f f %x E54 %x E5C %d E3C %x 1DC %d/%.2f w60 %08x st %x/%x A40 %08x\n", static_cast<int32_t>(actRd(rdram, o + 0x20Cu)),
                         actRf(rdram, o + 0x214u), static_cast<int32_t>(actRd(rdram, o + 0x230u)), actRf(rdram, o + 0x238u), actRd(rdram, o + 0x224u) >> 16,
                         actRd(rdram, o + 0xE54u), static_cast<int>(static_cast<int16_t>(actRd(rdram, o + 0xE5Cu))), actRd(rdram, o + 0xE3Cu),
                         static_cast<int32_t>(actRd(rdram, o + 0x1E8u)), actRf(rdram, o + 0x1F0u), actRd(rdram, o + 0x60u),
                         actRd(rdram, o + 0x18Cu) >> 16, actRd(rdram, o + 0x190u) & 0xFFFFu, actRd(rdram, o + 0xA40u));
            if ((s_updLines & 255u) == 0u)
                std::fflush(s_upd);
        }
    }

    void actTauntHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_actGp)
            g_actGp = getRegU32(ctx, 28);
        if (g_actF && g_actUntil < g_actTick + 400u && g_actLines < 40000u)
            std::fprintf(g_actF, "[UN5 ator] vs %llu taunt obj=0x%x 0x6C=%.3f\n", static_cast<unsigned long long>(g_actTick),
                         getRegU32(ctx, 4), actRf(rdram, getRegU32(ctx, 4) + 0x6Cu));
        g_actUntil = g_actTick + 400u;
        g_actTauntOrig(rdram, ctx, runtime);
    }

    void actVsync(PS2Runtime &, uint8_t *rdram, uint64_t tick)
    {
        g_actTick = tick;
        static const bool s_always = [] { const char *e = std::getenv("PS2_UN5_ACTORLOG"); return e && e[0] == 's'; }();
        if (!g_actGp || (!s_always && tick > g_actUntil) || g_actLines >= 40000u)
            return;
        if ((actRd(rdram, 0x6C6D20u) & 0xFFFFFFu) != 0x4C5442u) // "BTL"
            return;
        const uint32_t mgr = actRd(rdram, g_actGp + 0x50u) & 0x01FFFFFFu;
        if (!mgr)
            return;
        const uint32_t btl = actRd(rdram, g_actGp - 0x1F0u) & 0x01FFFFFFu;
        const uint32_t p0 = btl ? actRd(rdram, btl + 0xDE4u) & 0x01FFFFFFu : 0u, p1 = btl ? actRd(rdram, btl + 0xDE8u) & 0x01FFFFFFu : 0u;
        // no modo "sempre" so escreve com algum ator na lista ou outro personagem (alem de P0/P1) atualizado agora
        bool other = false;
        for (int i = 0; i < 12; ++i)
            if (g_actObj[i] && g_actObj[i] != p0 && g_actObj[i] != p1 && g_actObjTick[i] + 2u >= tick)
                other = true;
        const uint32_t supm = actRd(rdram, g_actGp + 0xC0u) & 0x01FFFFFFu;
        const bool hasSup = supm && (actRd(rdram, supm + 4u) || actRd(rdram, supm + 8u));
        const bool exh = (p0 && actRd(rdram, p0 + 0xB00u)) || (p1 && actRd(rdram, p1 + 0xB00u)); // extra hit em curso
        if (s_always && !other && !hasSup && !exh && !g_un5WidgetCalls && !(actRd(rdram, mgr + 0x14u) & 0x01FFFFFFu) && tick % 120u)
            return;
        ++g_actLines;
        std::fprintf(g_actF, "[UN5 ator] vs %llu shift %d lados %.3f %.3f", static_cast<unsigned long long>(tick), g_un5FpsShift,
                     actRf(rdram, mgr + 0xC8u), actRf(rdram, mgr + 0xCCu));
        if (g_un5WidgetCalls)
        {
            const uint32_t w = g_un5WidgetLast & 0x01FFFFFFu;
            std::fprintf(g_actF, " | widget %u 0x%x esc %.3f alpha %.3f cont %d saida %d", g_un5WidgetCalls, w, actRf(rdram, w + 0xA04u),
                         actRf(rdram, w + 0x34u), static_cast<int32_t>(actRd(rdram, w + 0x478u)), static_cast<int>(rdram[w + 0x480u]));
            g_un5WidgetCalls = 0;
        }
        uint32_t a = actRd(rdram, mgr + 0x14u) & 0x01FFFFFFu;
        for (int n = 0; a && n < 12; ++n, a = actRd(rdram, a + 0x60u) & 0x01FFFFFFu)
        {
            const uint32_t ent = actRd(rdram, a + 0x74u);
            const int type = ent >= 0x8B7C30u ? static_cast<int>((ent - 0x8B7C30u) / 0x68u) : -1;
            const uint32_t mo = actRd(rdram, a + 0x64u) & 0x01FFFFFFu;
            const int spd = mo ? static_cast<int>(*reinterpret_cast<const uint16_t *>(rdram + mo + 0x94u)) : -1;
            std::fprintf(g_actF, " | 0x%x t%x dt %.3f x %.1f y %.1f z %.1f clk %d st %d a94 %d", a, type, actRf(rdram, a + 0x278u),
                         actRf(rdram, a + 0x30u), actRf(rdram, a + 0x34u), actRf(rdram, a + 0x38u),
                         static_cast<int>(actRd(rdram, a + 0x438u)), static_cast<int>(static_cast<int16_t>(actRd(rdram, a + 0x7Eu))), spd);
        }
        const uint32_t sup = actRd(rdram, g_actGp + 0xC0u) & 0x01FFFFFFu;
        for (uint32_t i = 0; sup && i < 2u; ++i)
        {
            const uint32_t a = actRd(rdram, sup + 4u + 4u * i) & 0x01FFFFFFu;
            if (!a)
                continue;
            const uint32_t ent = actRd(rdram, a + 0x74u);
            const int type = ent >= 0x8B7C30u ? static_cast<int>((ent - 0x8B7C30u) / 0x68u) : -1;
            const uint32_t mo = actRd(rdram, a + 0x64u) & 0x01FFFFFFu;
            const int spd = mo ? static_cast<int>(*reinterpret_cast<const uint16_t *>(rdram + mo + 0x94u)) : -1;
            std::fprintf(g_actF, " | SUP%u 0x%x t%x dt %.3f 27C %u x %.1f y %.1f z %.1f clk %d st %d a94 %d", i, a, type, actRf(rdram, a + 0x278u),
                         rdram[(a + 0x27Cu) & 0x01FFFFFFu], actRf(rdram, a + 0x30u), actRf(rdram, a + 0x34u), actRf(rdram, a + 0x38u),
                         static_cast<int>(actRd(rdram, a + 0x438u)), static_cast<int>(static_cast<int16_t>(actRd(rdram, a + 0x7Eu))), spd);
        }
        // personagens atualizados por 0x254c70 neste vsync (P0/P1 = objeto da luta *(gp-0x1F0) +0xDE4/+0xDE8)
        for (int i = 0; i < 12; ++i)
        {
            const uint32_t c = g_actObj[i];
            if (!c || g_actObjTick[i] + 2u < tick)
                continue;
            const uint32_t mo = actRd(rdram, c + 0xE70u) & 0x01FFFFFFu;
            std::fprintf(g_actF, " | %s 0x%x 1AC %.3f 1B0 %.3f 1B4 %.3f x %.1f y %.1f z %.1f st %d B00 %x B08 %d a94 %d t224 %d/%.2f t200 %d/%.2f E3C %x E54 %x E5C %d q1C4 %d", c == p0 ? "P0" : c == p1 ? "P1" : "PX", c,
                         actRf(rdram, c + 0x1ACu), actRf(rdram, c + 0x1B0u), actRf(rdram, c + 0x1B4u), actRf(rdram, c + 0x30u),
                         actRf(rdram, c + 0x34u), actRf(rdram, c + 0x38u), static_cast<int>(static_cast<int16_t>(actRd(rdram, c + 0x18Eu))),
                         actRd(rdram, c + 0xB00u), static_cast<int>(static_cast<int16_t>(actRd(rdram, c + 0xB08u))),
                         mo ? static_cast<int>(*reinterpret_cast<const uint16_t *>(rdram + mo + 0x94u)) : -1,
                         static_cast<int32_t>(actRd(rdram, c + 0x230u)), actRf(rdram, c + 0x238u), static_cast<int32_t>(actRd(rdram, c + 0x20Cu)),
                         actRf(rdram, c + 0x214u), actRd(rdram, c + 0xE3Cu), actRd(rdram, c + 0xE54u), static_cast<int>(static_cast<int16_t>(actRd(rdram, c + 0xE5Cu))),
                         static_cast<int32_t>(actRd(rdram, c + 0x1C4u)));
        }
        std::fprintf(g_actF, "\n");
        std::fflush(g_actF);
    }

    // [diag] PS2_UN5_MOVELOG=1 (un5_mov.log): cada chamada de 0x221b30 (o comando de movimento do golpe chegou no quadro
    // N da animacao?) com N definido: o bloco de animacao conferido, o resultado e a velocidade +0x994/+0x998.
    std::FILE *g_movF = nullptr;
    uint32_t g_movLines = 0;
    uint64_t g_movTick = 0;
    PS2Runtime::RecompiledFunction g_movOrig = nullptr, g_movCmdOrig = nullptr;

    void movFrameHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x221b30(personagem, comando, modo)
    {
        const uint32_t c = getRegU32(ctx, 4) & 0x01FFFFFFu, cmd = getRegU32(ctx, 5) & 0x01FFFFFFu, mode = getRegU32(ctx, 6);
        g_movOrig(rdram, ctx, runtime);
        const uint32_t w0 = actRd(rdram, cmd);
        const int n = static_cast<int16_t>(w0 >> 16);
        if (!g_movF || n == 0x7FFF || g_movLines >= 1000000u)
            return;
        ++g_movLines;
        const uint32_t b = c + ((w0 & 2u) ? 0x1DCu : 0x1B8u);
        // motion do personagem (+0xE70): quadros, tempo 8.8 (+0x98 << 8 | +0x96) e velocidade +0x94
        const uint32_t mo = actRd(rdram, c + 0xE70u) & 0x01FFFFFFu;
        const uint32_t mh = mo ? actRd(rdram, mo + 0x90u) & 0x01FFFFFFu : 0u;
        if (mo)
            std::fprintf(g_movF, "vs %llu motion nf %d t 0x%x vel %u\n", static_cast<unsigned long long>(g_movTick),
                         mh ? static_cast<int32_t>(actRd(rdram, mh + 0xCu)) : -1,
                         (actRd(rdram, mo + 0x98u) << 8) + (actRd(rdram, mo + 0x94u) >> 16), actRd(rdram, mo + 0x94u) & 0xFFFFu);
        std::fprintf(g_movF, "vs %llu shift %d c 0x%x cmd 0x%x fl %04x N %d modo %u | bloco %s fl %x int %d/%d t %.2f/%.2f/%.2f ac %.2f | ret %u | v %.2f %.2f 1AC %.3f st %d/%x a %d | t224 %d/%.2f f %x E54 %x E5C %d E58 %x C74 %x E3C %x\n",
                     static_cast<unsigned long long>(g_movTick), g_un5FpsShift, c, cmd, w0 & 0xFFFFu, n, mode, (w0 & 2u) ? "1DC" : "1B8",
                     (actRd(rdram, b) >> 16) & 0xFFFFu, static_cast<int32_t>(actRd(rdram, b + 8u)), static_cast<int32_t>(actRd(rdram, b + 0xCu)),
                     actRf(rdram, b + 0x10u), actRf(rdram, b + 0x14u), actRf(rdram, b + 0x18u), actRf(rdram, b + 0x1Cu), getRegU32(ctx, 2) & 0xFFu,
                     actRf(rdram, c + 0x994u), actRf(rdram, c + 0x998u), actRf(rdram, c + 0x1ACu),
                     static_cast<int>(static_cast<int16_t>(actRd(rdram, c + 0x18Cu) >> 16)), (actRd(rdram, c + 0x190u) & 0xFFFFu),
                     static_cast<int>(static_cast<int16_t>(actRd(rdram, c + 0x190u) >> 16)), static_cast<int32_t>(actRd(rdram, c + 0x230u)),
                     actRf(rdram, c + 0x238u), actRd(rdram, c + 0x224u) >> 16, actRd(rdram, c + 0xE54u), static_cast<int>(static_cast<int16_t>(actRd(rdram, c + 0xE5Cu))),
                     actRd(rdram, c + 0xE58u), actRd(rdram, c + 0xC74u), actRd(rdram, c + 0xE3Cu));
    }
    void movCmdHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x222140(personagem, comando, ...)
    {
        const uint32_t c = getRegU32(ctx, 4) & 0x01FFFFFFu;
        const float v0 = actRf(rdram, c + 0x994u);
        g_movCmdOrig(rdram, ctx, runtime);
        const float v1 = actRf(rdram, c + 0x994u);
        // [diag] PS2_UN5_MOVEWATCH=1: no primeiro empurrao de entrada da luta (0 -> 20) a 60/120, watchpoint na posicao
        // (+0x30) desse personagem: cada pc novo que escreve vai para o stderr
        static const bool s_moveWatch = std::getenv("PS2_UN5_MOVEWATCH") != nullptr;
        static bool s_watchArmed = false;
        // [diag] PS2_UN5_MOVEDUMP=1: a partir do empurrao de entrada (0 -> 20), grava a estrutura do personagem (4 KB) nas
        // chamadas 20..36 deste comando em un5_char_<shift>_<n>.bin, para comparar antes/depois da virada
        static const bool s_moveDump = std::getenv("PS2_UN5_MOVEDUMP") != nullptr;
        static uint32_t s_dumpChar = 0, s_dumpCall = 0;
        if (s_moveDump)
        {
            if (v0 == 0.0f && v1 == 20.0f && s_dumpChar == 0)
            {
                s_dumpChar = c;
                s_dumpCall = 0;
            }
            if (c == s_dumpChar)
            {
                ++s_dumpCall;
                if (s_dumpCall >= 20 && s_dumpCall <= 36)
                {
                    char name[64];
                    std::snprintf(name, sizeof(name), "un5_char_%d_%02u.bin", g_un5FpsShift, s_dumpCall);
                    if (FILE *df = std::fopen(name, "wb"))
                    {
                        std::fwrite(rdram + c, 1, 0x1000, df);
                        std::fclose(df);
                    }
                }
                if (s_dumpCall > 36)
                    s_dumpChar = 0xFFFFFFFFu; // uma vez por luta; a proxima luta reinicia abaixo
            }
            if (v0 == 0.0f && v1 == 20.0f && s_dumpChar == 0xFFFFFFFFu)
            {
                s_dumpChar = c;
                s_dumpCall = 1;
            }
        }
        if (s_moveWatch && !s_watchArmed && g_un5FpsShift && v0 == 0.0f && v1 == 20.0f)
        {
            s_watchArmed = true;
            // PS2_UN5_MOVEWATCH=<offset hex> escolhe o campo (1 = +0x30, a posicao)
            uint32_t off = static_cast<uint32_t>(std::strtoul(std::getenv("PS2_UN5_MOVEWATCH"), nullptr, 16));
            if (off <= 1u)
                off = 0x30u;
            ps2WatchArm(rdram, c + off);
            std::fprintf(stderr, "[UN5 mov] watchpoint em 0x%x (personagem 0x%x + 0x%x)\n", c + off, c, off);
        }
        if (g_movF && v1 != v0 && g_movLines < 1000000u)
        {
            ++g_movLines;
            std::fprintf(g_movF, "vs %llu c 0x%x 0x222140: v %.2f -> %.2f pos %.2f %.2f %.2f\n", static_cast<unsigned long long>(g_movTick),
                         c, v0, v1, actRf(rdram, c + 0x30u), actRf(rdram, c + 0x34u), actRf(rdram, c + 0x38u));
        }
    }
    // hits: os setters dos timers de hit delay (0x22bbe0: +0x200 com hit+0x30; 0x22bf50: +0x224 com hit+0x32), com o quadro
    // da animacao do personagem e do outro, e os timers depois
    PS2Runtime::RecompiledFunction g_hitVitOrig = nullptr, g_hitAtkOrig = nullptr;
    void hitLog(uint8_t *rdram, R5900Context *ctx, const char *what, uint32_t c, uint32_t hit, int n)
    {
        if (!g_movF || g_movLines >= 1000000u)
            return;
        ++g_movLines;
        const uint32_t o = actRd(rdram, c + 0x20u) & 0x01FFFFFFu;
        std::fprintf(g_movF,
                     "vs %llu shift %d HIT %s c 0x%x hit 0x%x N %d a2 %u ret %u | anim %.2f st %x/%d t200 %d t224 %d stun %d 1AC %.3f | outro 0x%x anim %.2f st %x/%d t200 %d t224 %d\n",
                     static_cast<unsigned long long>(g_movTick), g_un5FpsShift, what, c, hit, n, getRegU32(ctx, 6) & 0xFFu, getRegU32(ctx, 2) & 0xFFu,
                     actRf(rdram, c + 0x1CCu), actRd(rdram, c + 0x190u) & 0xFFFFu, static_cast<int>(static_cast<int16_t>(actRd(rdram, c + 0x190u) >> 16)),
                     static_cast<int32_t>(actRd(rdram, c + 0x20Cu)), static_cast<int32_t>(actRd(rdram, c + 0x230u)),
                     static_cast<int32_t>(actRd(rdram, c + 0x254u)), actRf(rdram, c + 0x1ACu), o, o ? actRf(rdram, o + 0x1CCu) : 0.0f,
                     o ? actRd(rdram, o + 0x190u) & 0xFFFFu : 0u, o ? static_cast<int>(static_cast<int16_t>(actRd(rdram, o + 0x190u) >> 16)) : 0,
                     o ? static_cast<int32_t>(actRd(rdram, o + 0x20Cu)) : 0, o ? static_cast<int32_t>(actRd(rdram, o + 0x230u)) : 0);
    }
    void hitVitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x22bbe0(personagem, hit, flag)
    {
        const uint32_t c = getRegU32(ctx, 4) & 0x01FFFFFFu, hit = getRegU32(ctx, 5) & 0x01FFFFFFu;
        g_hitVitOrig(rdram, ctx, runtime);
        hitLog(rdram, ctx, "t200", c, hit, static_cast<int16_t>(actRd(rdram, hit + 0x30u) & 0xFFFFu));
    }
    void hitAtkHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x22bf50(personagem, hit)
    {
        const uint32_t c = getRegU32(ctx, 4) & 0x01FFFFFFu, hit = getRegU32(ctx, 5) & 0x01FFFFFFu;
        g_hitAtkOrig(rdram, ctx, runtime);
        hitLog(rdram, ctx, "t224", c, hit, static_cast<int16_t>(actRd(rdram, hit + 0x30u) >> 16));
    }

    // hitbox de quem bate (0x227240(personagem, entrada, slot, motion, t0, bloco t1): janela +4/+6 da entrada; desligou se
    // chamou 0x2277d0) e o registro na vitima (0x22a0a0(vitima, entrada): +0xE54 golpe atual, +0xE5C hits restantes)
    PS2Runtime::RecompiledFunction g_hbOrig = nullptr, g_hbOffOrig = nullptr, g_hitRegOrig = nullptr;
    int g_hbOff = 0;
    void hbOffHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_hbOff = 1;
        g_hbOffOrig(rdram, ctx, runtime);
    }
    void hbHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x227240
    {
        const uint32_t c = getRegU32(ctx, 4) & 0x01FFFFFFu, e = getRegU32(ctx, 5) & 0x01FFFFFFu, b = getRegU32(ctx, 9) & 0x01FFFFFFu;
        const uint32_t slot = getRegU32(ctx, 6), mo = getRegU32(ctx, 7) & 0x01FFFFFFu;
        g_hbOff = 0;
        g_hbOrig(rdram, ctx, runtime);
        if (!g_movF || !e || !b || g_movLines >= 1000000u)
            return;
        const uint32_t w = actRd(rdram, e + 4u);
        const int ini = static_cast<int16_t>(w & 0xFFFFu), fim = static_cast<int16_t>(w >> 16);
        if (ini == -0x7FFF || fim == -0x7FFF)
            return;
        ++g_movLines;
        // slot do hitbox (+0xC98 + slot * 0x50: raio; +0xCA0: posicao) e a posicao do personagem e do outro
        const uint32_t hs = c + 0xC98u + (slot & 7u) * 0x50u, o = actRd(rdram, c + 0x20u) & 0x01FFFFFFu;
        std::fprintf(g_movF, "vs %llu HB c 0x%x slot %u janela %d..%d | int %d/%d t %.2f ac %.2f motion %.2f | %s | r %.1f hb %.1f %.1f %.1f | pos %.1f %.1f %.1f | outro %.1f %.1f %.1f\n",
                     static_cast<unsigned long long>(g_movTick), c, slot, ini, fim, static_cast<int32_t>(actRd(rdram, b + 8u)),
                     static_cast<int32_t>(actRd(rdram, b + 0xCu)), actRf(rdram, b + 0x14u), actRf(rdram, b + 0x1Cu),
                     mo ? static_cast<float>(actRd(rdram, mo + 0xF0u)) / 256.0f : -1.0f, g_hbOff ? "off" : "ON",
                     actRf(rdram, hs), actRf(rdram, hs + 8u), actRf(rdram, hs + 0xCu), actRf(rdram, hs + 0x10u), actRf(rdram, c + 0x30u),
                     actRf(rdram, c + 0x34u), actRf(rdram, c + 0x38u), o ? actRf(rdram, o + 0x30u) : 0.0f, o ? actRf(rdram, o + 0x34u) : 0.0f,
                     o ? actRf(rdram, o + 0x38u) : 0.0f);
    }
    void hitRegHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x22a0a0
    {
        const uint32_t v = getRegU32(ctx, 4) & 0x01FFFFFFu, e = getRegU32(ctx, 5) & 0x01FFFFFFu;
        const uint32_t e0 = actRd(rdram, v + 0xE54u) & 0x01FFFFFFu;
        const int n0 = static_cast<int16_t>(actRd(rdram, v + 0xE5Cu) & 0xFFFFu);
        g_hitRegOrig(rdram, ctx, runtime);
        if (!g_movF || !e || g_movLines >= 1000000u)
            return;
        ++g_movLines;
        std::fprintf(g_movF, "vs %llu REG v 0x%x e 0x%x | E54 0x%x -> 0x%x E5C %d -> %d | t224 %d\n", static_cast<unsigned long long>(g_movTick), v, e, e0,
                     actRd(rdram, v + 0xE54u) & 0x01FFFFFFu, n0, static_cast<int16_t>(actRd(rdram, v + 0xE5Cu) & 0xFFFFu),
                     static_cast<int32_t>(actRd(rdram, v + 0x230u)));
    }

    // [diag] lado da vitima 0x227f80(vitima, modo): modo 1 = projetil/ator (+0xE58), com o retorno e os campos do ator
    PS2Runtime::RecompiledFunction g_hitVicOrig = nullptr;
    void hitVicHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // 0x227f80
    {
        const uint32_t v = getRegU32(ctx, 4) & 0x01FFFFFFu, mode = getRegU32(ctx, 5);
        const uint32_t a = actRd(rdram, v + 0xE58u) & 0x01FFFFFFu;
        const uint32_t retAddr = getRegU32(ctx, 31);
        g_hitVicOrig(rdram, ctx, runtime);
        if (!g_movF || g_movLines >= 1000000u || mode != 1u)
            return;
        ++g_movLines;
        std::fprintf(g_movF, "vs %llu VIC v 0x%x modo %u ra 0x%x ret %d | ator 0x%x mg %04x c %d 208 %d 78 %d 26e %02x 284 %d 7a %d 50 0x%x | v18e %d 9ba %d 95a %d 230 %d E3C %x\n",
                     static_cast<unsigned long long>(g_movTick), v, mode, retAddr, static_cast<int32_t>(getRegU32(ctx, 2)), a,
                     a ? (actRd(rdram, a) >> 16) & 0xFFFFu : 0u, a ? static_cast<int32_t>(actRd(rdram, a + 0xCu)) : 0,
                     a ? static_cast<int8_t>(actRd(rdram, a + 0x208u) & 0xFFu) : 0, a ? static_cast<int16_t>(actRd(rdram, a + 0x78u) & 0xFFFFu) : 0,
                     a ? (actRd(rdram, a + 0x26Cu) >> 16) & 0xFFu : 0u, a ? static_cast<int>(actRd(rdram, a + 0x284u) & 0xFFu) : 0,
                     a ? static_cast<int16_t>((actRd(rdram, a + 0x78u) >> 16) & 0xFFFFu) : 0, a ? actRd(rdram, a + 0x50u) : 0u,
                     static_cast<int16_t>((actRd(rdram, v + 0x18Cu) >> 16) & 0xFFFFu), static_cast<int16_t>((actRd(rdram, v + 0x9B8u) >> 16) & 0xFFFFu),
                     static_cast<int16_t>((actRd(rdram, v + 0x958u) >> 16) & 0xFFFFu), static_cast<int32_t>(actRd(rdram, v + 0x230u)),
                     actRd(rdram, v + 0xE3Cu));
    }

    void movVsync(PS2Runtime &, uint8_t *, uint64_t tick)
    {
        g_movTick = tick;
        if (g_movF && (tick % 60u) == 0u)
            std::fflush(g_movF);
    }

    // [diag] PS2_UN5_MOVELOG: colisao do passo do personagem com o cenario (0x2185b0(de, para, ...)) vinda do update
    // 0x252e90 (ra 0x254670): segmento antes/depois e o resultado
    PS2Runtime::RecompiledFunction g_movColOrig = nullptr;
    void movColHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31), a = getRegU32(ctx, 4), b = getRegU32(ctx, 5);
        const bool log = g_movF && ra == 0x254670u && g_movLines < 1000000u;
        auto rf = [&](uint32_t addr) { const uint32_t v = ujLoad32(rdram, ctx, runtime, addr); float f; std::memcpy(&f, &v, 4); return f; };
        float bx = 0, bz = 0;
        const uint32_t s1 = a - 0x40u; // rascunho do update (scratchpad): +0 base, +0x20 deslocamento, +0x40 de, +0x50 para
        if (log)
        {
            bx = rf(b);
            bz = rf(b + 8u);
        }
        g_movColOrig(rdram, ctx, runtime);
        if (!log)
            return;
        ++g_movLines;
        std::fprintf(g_movF, "vs %llu col base %.2f %.2f desl %.2f %.2f de %.2f %.2f para %.2f %.2f -> %.2f %.2f ret %.3f\n",
                     static_cast<unsigned long long>(g_movTick), rf(s1), rf(s1 + 8u), rf(s1 + 0x20u), rf(s1 + 0x28u), rf(a), rf(a + 8u),
                     bx, bz, rf(b), rf(b + 8u), ctx->f[0]);
    }

    void applyUn5MoveLog(PS2Runtime &runtime)
    {
        if (!std::getenv("PS2_UN5_MOVELOG"))
            return;
        g_movF = std::fopen("un5_mov.log", "w");
        g_movOrig = runtime.lookupFunction(0x00221B30u);
        g_movCmdOrig = runtime.lookupFunction(0x00222140u);
        if (g_movF && g_movOrig && g_movCmdOrig)
        {
            runtime.replaceFunction(0x00221B30u, &movFrameHook);
            runtime.replaceFunction(0x00222140u, &movCmdHook);
            g_movColOrig = runtime.lookupFunction(0x002185B0u);
            if (g_movColOrig)
                runtime.replaceFunction(0x002185B0u, &movColHook);
            g_hitVitOrig = runtime.lookupFunction(0x0022BBE0u);
            g_hitAtkOrig = runtime.lookupFunction(0x0022BF50u);
            if (g_hitVitOrig)
                runtime.replaceFunction(0x0022BBE0u, &hitVitHook);
            if (g_hitAtkOrig)
                runtime.replaceFunction(0x0022BF50u, &hitAtkHook);
            g_hbOrig = runtime.lookupFunction(0x00227240u);
            g_hbOffOrig = runtime.lookupFunction(0x002277D0u);
            g_hitRegOrig = runtime.lookupFunction(0x0022A0A0u);
            if (g_hbOrig && g_hbOffOrig)
            {
                runtime.replaceFunction(0x00227240u, &hbHook);
                runtime.replaceFunction(0x002277D0u, &hbOffHook);
            }
            if (g_hitRegOrig)
                runtime.replaceFunction(0x0022A0A0u, &hitRegHook);
            g_hitVicOrig = runtime.lookupFunction(0x00227F80u);
            if (g_hitVicOrig)
                runtime.replaceFunction(0x00227F80u, &hitVicHook);
            ps2_game_overrides::addVsyncHook(&movVsync);
            std::fprintf(stderr, "[UN5 mov] log do movimento dos golpes em un5_mov.log\n");
        }
    }

    void applyUn5ActorLog(PS2Runtime &runtime)
    {
        applyUn5MoveLog(runtime);
        if (std::getenv("PS2_UN5_UPDLOG") && !std::getenv("PS2_UN5_ACTORLOG"))
        {
            g_actPlayerOrig = runtime.lookupFunction(0x00254C70u);
            if (g_actPlayerOrig)
                runtime.replaceFunction(0x00254C70u, &actPlayerHook);
            ps2_game_overrides::addVsyncHook([](PS2Runtime &, uint8_t *, uint64_t tick) { g_actTick = tick; });
            return;
        }
        if (!std::getenv("PS2_UN5_ACTORLOG"))
            return;
        g_actF = std::fopen("un5_atores.log", "w");
        if (!g_actF)
        {
            std::fprintf(stderr, "[UN5 ator] nao abriu un5_atores.log\n");
            return;
        }
        g_actPlayerOrig = runtime.lookupFunction(0x00254C70u);
        g_actTauntOrig = runtime.lookupFunction(0x002A27B0u);
        if (g_actPlayerOrig)
            runtime.replaceFunction(0x00254C70u, &actPlayerHook);
        if (g_actTauntOrig)
            runtime.replaceFunction(0x002A27B0u, &actTauntHook);
        ps2_game_overrides::addVsyncHook(&actVsync);
        std::fprintf(stderr, "[UN5 ator] log dos atores da luta em un5_atores.log (pasta de trabalho)\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 actor log", "SLES_556.05", 0x00100008u, 0u, applyUn5ActorLog);

// [diag] PS2_UN5_ADVLOG: avancos de animacao (0x1bf9a0) durante a luta do RPG, agregados por (quem chamou, quem chamou o
// avanco generico 0x7bf0d0, motion): a cada 30 vsyncs uma linha "M" por chave com contagem e ultimo delta (para achar
// qual objeto anima um efeito, ex. o espiral do Rasengan). Chamado pelo 0x1bf9dc do cpppatch.
int g_un5AnimLog = 0;
namespace
{
    struct AnimKey
    {
        uint32_t ra1, ra2, motion, count, delta;
    };
    AnimKey g_animKeys[256];
    uint32_t g_animKeyN = 0;
    std::mutex g_animMx;
}
void un5FpsAnimLog(const uint8_t *rdram, uint32_t motion, uint32_t delta, uint32_t sp)
{
    if (*reinterpret_cast<const uint32_t *>(rdram + 0x617FE4u) == 0u) // so com a luta do RPG (controlador *(gp+0xF4))
        return;
    sp &= 0x01FFFFFFu;
    if (sp + 0xE0u > PS2_RAM_SIZE)
        return;
    const uint32_t ra1 = *reinterpret_cast<const uint32_t *>(rdram + sp + 0x90u);
    const uint32_t ra2 = (ra1 == 0x7BF144u || ra1 == 0x7BF1CCu) ? *reinterpret_cast<const uint32_t *>(rdram + sp + 0xA0u + 0x30u) : 0u;
    std::lock_guard<std::mutex> lk(g_animMx);
    for (uint32_t i = 0; i < g_animKeyN; ++i)
        if (g_animKeys[i].ra1 == ra1 && g_animKeys[i].ra2 == ra2 && g_animKeys[i].motion == motion)
        {
            ++g_animKeys[i].count;
            g_animKeys[i].delta = delta;
            return;
        }
    if (g_animKeyN < 256u)
        g_animKeys[g_animKeyN++] = AnimKey{ra1, ra2, motion, 1u, delta};
}

// ---------------------------------------------------------------- [diag] objetos do modo aventura (RPG)
// PS2_UN5_ADVLOG=1: com o overlay ADV carregado, a cada vsync (ate 40 mil linhas, em un5_adv.log na pasta de trabalho)
// os personagens da lista do gerenciador (0x77a270: *(mgr+0xC), proximo em +0x828; atualizados por 0x76c200: pos +0x10,
// vel +0x240, deslocamento +0x250, +0x26C/+0x270/+0x274) e os objetos da outra lista (*(mgr+0x1C), proximo em +0x4E0;
// vtable em +0, palavras de +0x10 e +0x30) - para achar o que ainda anda rapido em 60 fps (suportes, shurikens).
namespace ps2ovl_ADV
{
    void FUN_0077a270_0x77a270(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
void ps2WatchArm(uint8_t *rdram, uint32_t guestAddr); // ee_watchpoint.cpp
namespace
{
    uint32_t g_advMgr = 0;
    uint64_t g_advTick = 0;
    std::FILE *g_advF = nullptr;
    uint32_t g_advLines = 0;

    void advMgrHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_advMgr = getRegU32(ctx, 4) & 0x01FFFFFFu;
        ps2ovl_ADV::FUN_0077a270_0x77a270(rdram, ctx, runtime);
    }

    void advVsync(PS2Runtime &, uint8_t *rdram, uint64_t tick)
    {
        g_advTick = tick;
        if (!g_advF || !g_advMgr || g_advLines >= 40000u)
            return;
        if (actRd(rdram, 0x6C6D00u) != 0x336F574Du || actRd(rdram, 0x6C6D04u) != 2u) // 'MWo3', overlay 2 = ADV
            return;
        if ((tick % 30u) == 0u)
        {
            std::lock_guard<std::mutex> lk(g_animMx);
            for (uint32_t i = 0; i < g_animKeyN; ++i)
                std::fprintf(g_advF, "M vs %llu ra 0x%x ra2 0x%x motion 0x%x n %u delta %u\n", static_cast<unsigned long long>(tick),
                             g_animKeys[i].ra1, g_animKeys[i].ra2, g_animKeys[i].motion, g_animKeys[i].count, g_animKeys[i].delta);
            g_animKeyN = 0;
        }
        ++g_advLines;
        std::fprintf(g_advF, "vs %llu shift %d", static_cast<unsigned long long>(tick), g_un5FpsShift);
        uint32_t c = actRd(rdram, g_advMgr + 0xCu) & 0x01FFFFFFu;
        for (int n = 0; c && n < 8; ++n, c = actRd(rdram, c + 0x828u) & 0x01FFFFFFu)
            std::fprintf(g_advF, " | C 0x%x p %.1f %.1f %.1f v %.2f %.2f %.2f d %.2f %.2f %.2f 26C %.3f 270 %.3f 274 %.3f", c, actRf(rdram, c + 0x10u),
                         actRf(rdram, c + 0x14u), actRf(rdram, c + 0x18u), actRf(rdram, c + 0x240u), actRf(rdram, c + 0x244u),
                         actRf(rdram, c + 0x248u), actRf(rdram, c + 0x250u), actRf(rdram, c + 0x254u), actRf(rdram, c + 0x258u),
                         actRf(rdram, c + 0x26Cu), actRf(rdram, c + 0x270u), actRf(rdram, c + 0x274u));
        uint32_t o = actRd(rdram, g_advMgr + 0x1Cu) & 0x01FFFFFFu;
        // PS2_UN5_ADVWATCH=1: watchpoint na posicao X do primeiro suporte (vtable 0x60e3c0) que aparecer
        static const bool s_watch = [] { const char *e = std::getenv("PS2_UN5_ADVWATCH"); return e && e[0] == '1'; }();
        static bool s_armed = false;
        for (uint32_t w = o; s_watch && !s_armed && w; w = actRd(rdram, w + 0x4E0u) & 0x01FFFFFFu)
            if (actRd(rdram, w) == 0x0060E3C0u)
            {
                s_armed = true;
                ps2WatchArm(rdram, w + 0x10u);
            }
        for (int n = 0; o && n < 12; ++n, o = actRd(rdram, o + 0x4E0u) & 0x01FFFFFFu)
            std::fprintf(g_advF, " | O 0x%x vt 0x%x 10: %.1f %.1f %.1f 30: %.2f %.2f %.2f", o, actRd(rdram, o), actRf(rdram, o + 0x10u),
                         actRf(rdram, o + 0x14u), actRf(rdram, o + 0x18u), actRf(rdram, o + 0x30u), actRf(rdram, o + 0x34u),
                         actRf(rdram, o + 0x38u));
        // combate do RPG: controlador *(gp+0xF4) (camara lenta +0x160/+0x188), lutadores nas listas +0x130/+0x140 (proximo
        // em +0xAC0): pos, vel (+0x2B0, z em +0x29C), dt = +0x40 * +0x220, estado +0x6A0/+0x6A4, inteiros dos blocos
        // +0x1B8/+0x6D4/+0x6F8/+0x1DC e IA (+0x210: espera +0xA8)
        const uint32_t bctl = actRd(rdram, 0x617FE4u) & 0x01FFFFFFu;
        if (bctl && bctl < 0x02000000u - 0x200u)
        {
            std::fprintf(g_advF, " | B 0x%x sl %u %.2f", bctl, actRd(rdram, bctl + 0x160u), actRf(rdram, bctl + 0x188u));
            for (uint32_t side = 0; side < 2u; ++side)
            {
                uint32_t p = actRd(rdram, bctl + 0x130u + side * 16u) & 0x01FFFFFFu;
                for (int n = 0; p && n < 6; ++n, p = actRd(rdram, p + 0xAC0u) & 0x01FFFFFFu)
                {
                    const uint32_t ai = actRd(rdram, p + 0x210u) & 0x01FFFFFFu;
                    std::fprintf(g_advF, " | P%u 0x%x p %.1f %.1f %.1f v %.2f %.2f %.2f dt %.3f*%.3f st %d/%d t %d %d %d %d ai %d",
                                 side, p, actRf(rdram, p + 0x10u), actRf(rdram, p + 0x14u), actRf(rdram, p + 0x18u),
                                 actRf(rdram, p + 0x2B0u), actRf(rdram, p + 0x2B4u), actRf(rdram, p + 0x29Cu), actRf(rdram, p + 0x40u),
                                 actRf(rdram, p + 0x220u), static_cast<int32_t>(actRd(rdram, p + 0x6A0u)),
                                 static_cast<int32_t>(actRd(rdram, p + 0x6A4u)), static_cast<int32_t>(actRd(rdram, p + 0x1C4u)),
                                 static_cast<int32_t>(actRd(rdram, p + 0x6E0u)), static_cast<int32_t>(actRd(rdram, p + 0x704u)),
                                 static_cast<int32_t>(actRd(rdram, p + 0x1E8u)),
                                 ai ? static_cast<int32_t>(actRd(rdram, ai + 0xB4u)) : -9);
                }
            }
        }
        std::fprintf(g_advF, "\n");
        if ((g_advLines & 63u) == 0u)
            std::fflush(g_advF);
    }

    // alocacoes (_Malloc 0x1176c0) com o ADV carregado: as 5 primeiras de cada (quem chamou, tamanho), com o vsync
    PS2Runtime::RecompiledFunction g_advMallocOrig = nullptr;
    struct AllocKey
    {
        uint32_t ra, size, count;
    };
    AllocKey g_advAllocs[512] = {};
    uint32_t g_advAllocN = 0;

    void advMallocHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t size = getRegU32(ctx, 4), ra = getRegU32(ctx, 31);
        g_advMallocOrig(rdram, ctx, runtime);
        if (!g_advF || actRd(rdram, 0x6C6D00u) != 0x336F574Du || actRd(rdram, 0x6C6D04u) != 2u)
            return;
        AllocKey *k = nullptr;
        for (uint32_t i = 0; i < g_advAllocN; ++i)
            if (g_advAllocs[i].ra == ra && g_advAllocs[i].size == size)
                k = &g_advAllocs[i];
        if (!k && g_advAllocN < 512u)
            k = &g_advAllocs[g_advAllocN++], *k = AllocKey{ra, size, 0u};
        if (k && ++k->count <= 5u)
            std::fprintf(g_advF, "A vs %llu malloc(0x%x) ra=0x%x -> 0x%x (vez %u)\n", static_cast<unsigned long long>(g_advTick), size, ra,
                         getRegU32(ctx, 2), k->count);
    }

    void applyUn5AdvLog(PS2Runtime &runtime)
    {
        if (!std::getenv("PS2_UN5_ADVLOG"))
            return;
        g_advF = std::fopen("un5_adv.log", "w");
        if (!g_advF)
            return;
        g_un5AnimLog = 1;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x0077A270u, &advMgrHook))
            std::fprintf(stderr, "[UN5 adv] sem 0x77a270 no overlay ADV\n");
        g_advMallocOrig = runtime.lookupFunction(0x001176C0u);
        if (g_advMallocOrig)
            runtime.replaceFunction(0x001176C0u, &advMallocHook);
        ps2_game_overrides::addVsyncHook(&advVsync);
        std::fprintf(stderr, "[UN5 adv] log dos objetos do modo aventura em un5_adv.log\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 adv log", "SLES_556.05", 0x00100008u, 0u, applyUn5AdvLog);

// ---------------------------------------------------------------- [diag] script das cutscenes (ADV)
// PS2_UN5_EVLOG=1: cada comando do script de evento executado (gerenciador 0x81d1d0, roda o script em 0x81b750; no do
// comando: args (char*) em +0..+0x18, id em +0x1C, proximo em +0x20; nomes na tabela 0x861c00 {nome, funcao}) com o
// vsync, o quadro do jogo e o estado do executor (+0x40; espera do WaitTime: contador +0xC ate passar de +0x10), em
// un5_ev.log na pasta de trabalho - para comparar o tempo da mesma cutscene em 30 e 60 fps.
namespace ps2ovl_ADV
{
    void FUN_0081d1d0_0x81d1d0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    std::FILE *g_evF = nullptr;
    uint32_t g_evLines = 0;
    uint8_t g_evLastState = 0xFF;

    void evStr(const uint8_t *rdram, uint32_t a, char *out, size_t n)
    {
        a &= 0x01FFFFFFu;
        size_t i = 0;
        for (; a && i + 1 < n && a + i < PS2_RAM_SIZE && rdram[a + i]; ++i)
            out[i] = static_cast<char>(rdram[a + i]);
        out[i] = 0;
    }

    void evMgrHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mgr = getRegU32(ctx, 4) & 0x01FFFFFFu;
        const uint32_t run = actRd(rdram, mgr + 0x34u) & 0x01FFFFFFu;
        const uint32_t node0 = run ? actRd(rdram, run + 0x44u) & 0x01FFFFFFu : 0u;
        ps2ovl_ADV::FUN_0081d1d0_0x81d1d0(rdram, ctx, runtime);
        if (!g_evF || !run || g_evLines >= 200000u)
            return;
        const uint32_t node1 = actRd(rdram, run + 0x44u) & 0x01FFFFFFu;
        const unsigned long long vs = static_cast<unsigned long long>(g_un5FpsVsyncTick);
        const unsigned long long gf = static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed));
        uint32_t n = node0;
        for (int i = 0; n && n != node1 && i < 64; ++i, n = actRd(rdram, n + 0x20u) & 0x01FFFFFFu)
        {
            const uint32_t id = actRd(rdram, n + 0x1Cu);
            char name[40] = "?", arg[48];
            if (id < 0x87u)
                evStr(rdram, actRd(rdram, 0x861C00u + id * 8u), name, sizeof(name));
            std::fprintf(g_evF, "vs %llu f %llu k %d | %s", vs, gf, 1 << g_un5FpsShift, name);
            for (uint32_t j = 0; j < 7u; ++j)
            {
                const uint32_t ap = actRd(rdram, n + 4u * j);
                if (!ap)
                    break;
                evStr(rdram, ap, arg, sizeof(arg));
                std::fprintf(g_evF, " [%s]", arg);
            }
            std::fprintf(g_evF, "\n");
            ++g_evLines;
        }
        const uint8_t st = rdram[run + 0x40u];
        if (st != g_evLastState)
        {
            std::fprintf(g_evF, "vs %llu f %llu k %d   estado %u (c %d alvo %d)\n", vs, gf, 1 << g_un5FpsShift, st,
                         static_cast<int>(actRd(rdram, run + 0xCu)), static_cast<int>(actRd(rdram, run + 0x10u)));
            g_evLastState = st;
            ++g_evLines;
        }
        if ((g_evLines & 31u) == 0u)
            std::fflush(g_evF);
    }

    void applyUn5EvLog(PS2Runtime &)
    {
        if (!std::getenv("PS2_UN5_EVLOG"))
            return;
        g_evF = std::fopen("un5_ev.log", "w");
        if (!g_evF)
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x0081D1D0u, &evMgrHook))
            std::fprintf(stderr, "[UN5 ev] sem 0x81d1d0 no overlay ADV\n");
        else
            std::fprintf(stderr, "[UN5 ev] log do script das cutscenes em un5_ev.log\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 event log", "SLES_556.05", 0x00100008u, 0u, applyUn5EvLog);

// ---------------------------------------------------------------- [diag] eventos do RPG e NPCs (ADV)
extern std::atomic<uint64_t> g_ps2EeIdleNs;      // EeScheduler.cpp
extern std::atomic<uint64_t> g_ps2GsQueueFullNs; // gs_threaded_backend.cpp
extern std::atomic<uint64_t> g_ps2GsCallWaitNs;
extern std::atomic<uint32_t> *g_ps2CallHist; // ps2_runtime.cpp (PS2_CALL_HIST=1)
// PS2_UN5_NPCLOG=1 (un5_npc.log na pasta de trabalho): a cada vsync com o ADV carregado, quando algo muda:
// - E: eventos ativos (lista [[gp+0x198]+0xC], proximo +0xBC): id +0x10, PC +0x14 e a instrucao no PC (registros de
//   0x2C em +0x24: cond h+0, kind h+2, op h+4, args i32 de +0x8)
// - N: NPCs da fase (gerenciador *(gp+0x1A4), lista +0xD20 + fase*16, proximo +0x280): id +0x130, fase +0x67,
//   estado +0x69, carga +0x6B/+0x6C, modelo +0x8C, alfa +0x180/+0x184
// - S: chamadas da fabrica de NPC 0x729510 (args e resultado)
namespace ps2ovl_ADV
{
    void FUN_00729510_0x729510(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void FUN_007f4150_0x7f4150(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    std::FILE *g_npcF = nullptr;
    uint32_t g_npcLines = 0;
    std::string g_npcLastE, g_npcLastN;

    bool npcAdvLoaded(const uint8_t *rdram)
    {
        return actRd(rdram, 0x6C6D00u) == 0x336F574Du && actRd(rdram, 0x6C6D04u) == 2u;
    }

    void npcSpawnHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a1 = getRegU32(ctx, 5), a2 = getRegU32(ctx, 6), a3 = getRegU32(ctx, 7), t0 = getRegU32(ctx, 8),
                       t1 = getRegU32(ctx, 9), t2 = getRegU32(ctx, 10), t3 = getRegU32(ctx, 11), ra = getRegU32(ctx, 31);
        ps2ovl_ADV::FUN_00729510_0x729510(rdram, ctx, runtime);
        if (g_npcF && g_npcLines < 300000u)
        {
            std::fprintf(g_npcF, "vs %llu k %d S spawn id %d a2 %d stage %d mode %d t1 %d t2 %d ev 0x%x ra 0x%x -> 0x%x\n",
                         static_cast<unsigned long long>(g_un5FpsVsyncTick), 1 << g_un5FpsShift, static_cast<int32_t>(a1),
                         static_cast<int32_t>(a2), static_cast<int32_t>(a3), static_cast<int32_t>(t0), static_cast<int32_t>(t1),
                         static_cast<int32_t>(t2), t3, ra, getRegU32(ctx, 2));
            ++g_npcLines;
        }
    }

    // C: comando de evento executado (0x7f4150, a0 = evento; registro de 0x2C em [+0x24] + PC*0x2C): loga quando o
    // (evento, PC) muda, com kind/op/args, para medir quanto tempo cada comando fica rodando
    uint32_t g_cmdLast[64][2] = {};
    void evCmdHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ev = getRegU32(ctx, 4) & 0x01FFFFFFu;
        if (g_npcF && g_npcLines < 300000u && ev)
        {
            const uint32_t pc = actRd(rdram, ev + 0x14u);
            uint32_t slot = 0;
            while (slot < 64u && g_cmdLast[slot][0] && g_cmdLast[slot][0] != ev)
                ++slot;
            if (slot < 64u && (g_cmdLast[slot][0] != ev || g_cmdLast[slot][1] != pc))
            {
                g_cmdLast[slot][0] = ev;
                g_cmdLast[slot][1] = pc;
                const uint32_t r = (actRd(rdram, ev + 0x24u) & 0x01FFFFFFu) + pc * 0x2Cu;
                auto h = [&](uint32_t o) { return static_cast<int16_t>(rdram[r + o] | (rdram[r + o + 1u] << 8)); };
                std::fprintf(g_npcF, "vs %llu f %llu C ev 0x%x id %d pc %u cond %d kind 0x%x op 0x%x args %d %d %d %d %d %d\n",
                             static_cast<unsigned long long>(g_un5FpsVsyncTick),
                             static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), ev,
                             static_cast<int32_t>(actRd(rdram, ev + 0x10u)), pc, h(0), h(2) & 0xFFFF, h(4) & 0xFFFF,
                             static_cast<int32_t>(actRd(rdram, r + 0x8u)), static_cast<int32_t>(actRd(rdram, r + 0xCu)),
                             static_cast<int32_t>(actRd(rdram, r + 0x10u)), static_cast<int32_t>(actRd(rdram, r + 0x14u)),
                             static_cast<int32_t>(actRd(rdram, r + 0x18u)), static_cast<int32_t>(actRd(rdram, r + 0x1Cu)));
                ++g_npcLines;
            }
        }
        ps2ovl_ADV::FUN_007f4150_0x7f4150(rdram, ctx, runtime);
    }

    // leitura de arquivo da engine (0x1c2d80 abre, 0x1c2eb0 le esperando com DelayThread, 0x1c2e90 fecha): entradas
    // com o vsync; DelayThread chamado de dentro da leitura (ra 0x1c2e00..0x1c3300) contado por vsync
    PS2Runtime::RecompiledFunction g_npcOpenOrig = nullptr, g_npcReadOrig = nullptr, g_npcCloseOrig = nullptr,
                                   g_npcDelayOrig = nullptr;
    uint32_t g_npcDelays = 0, g_npcDelayUs = 0, g_npcDelayOther = 0;
    void npcIo(const char *what, uint8_t *rdram, R5900Context *ctx)
    {
        if (!g_npcF || g_npcLines >= 300000u || !npcAdvLoaded(rdram))
            return;
        char name[64] = "";
        if (what[0] == 'o')
            evStr(rdram, getRegU32(ctx, 4), name, sizeof(name));
        std::fprintf(g_npcF, "vs %llu f %llu IO %s a0 0x%x a1 0x%x a2 0x%x ra 0x%x %s\n", static_cast<unsigned long long>(g_un5FpsVsyncTick),
                     static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), what, getRegU32(ctx, 4),
                     getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 31), name);
        ++g_npcLines;
    }
    // com PS2_CALL_HIST=1: histograma de chamadas da janela antes do 1o arquivo adv/char aberto (un5_npc_hist_pre.txt) e
    // de la ate o fechamento dele (un5_npc_hist_load.txt); fora disso zera a cada 240 vsyncs
    int g_npcHistState = 0; // 0 antes, 1 carregando, 2 feito
    uint64_t g_npcHistFrames = 0, g_npcHistVs = 0;
    void npcHistDump(const char *file)
    {
        if (!g_ps2CallHist)
            return;
        const uint64_t f = g_ps2GameFrames.load(std::memory_order_relaxed);
        std::FILE *o = std::fopen(file, "w");
        if (o)
            std::fprintf(o, "# flips %llu vsyncs %llu\n", static_cast<unsigned long long>(f - g_npcHistFrames),
                         static_cast<unsigned long long>(g_un5FpsVsyncTick - g_npcHistVs));
        for (uint32_t i = 0; i < (0x2000000u >> 2); ++i)
        {
            const uint32_t c = g_ps2CallHist[i].exchange(0, std::memory_order_relaxed);
            if (c && o)
                std::fprintf(o, "%08x\t%u\n", i << 2, c);
        }
        if (o)
            std::fclose(o);
        g_npcHistFrames = f;
        g_npcHistVs = g_un5FpsVsyncTick;
    }
    void npcOpenHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        npcIo("open", rdram, ctx);
        if (g_npcF && g_npcHistState == 0 && npcAdvLoaded(rdram))
        {
            char name[64] = "";
            evStr(rdram, getRegU32(ctx, 4), name, sizeof(name));
            if (std::strstr(name, "adv/char/"))
            {
                npcHistDump("un5_npc_hist_pre.txt");
                g_npcHistState = 1;
            }
        }
        g_npcOpenOrig(rdram, ctx, runtime);
    }
    void npcReadHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { npcIo("read", rdram, ctx); g_npcReadOrig(rdram, ctx, runtime); }
    void npcCloseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        npcIo("close", rdram, ctx);
        if (g_npcHistState == 1)
        {
            npcHistDump("un5_npc_hist_load.txt");
            g_npcHistState = 2;
        }
        g_npcCloseOrig(rdram, ctx, runtime);
    }
    void npcDelayHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        if (ra >= 0x1C2E00u && ra < 0x1C3300u)
            ++g_npcDelays, g_npcDelayUs += getRegU32(ctx, 4);
        else
            ++g_npcDelayOther;
        g_npcDelayOrig(rdram, ctx, runtime);
    }

    void npcVsync(PS2Runtime &, uint8_t *rdram, uint64_t tick)
    {
        // a cada 60 vsyncs: tempo do EE ocioso (sem thread pronta), esperando a fila da GS e chamadas da GS, em ms
        // (contadores sem zerar: diferenca com a leitura anterior)
        if (g_npcF && g_npcHistState == 0 && (tick % 240u) == 0u)
            npcHistDump(nullptr == g_npcF ? "" : "un5_npc_hist_tmp.txt");
        static uint64_t s_idle0 = 0, s_q0 = 0, s_c0 = 0;
        static auto s_t0 = std::chrono::steady_clock::now();
        if (g_npcF && (tick % 60u) == 0u && g_npcLines < 300000u)
        {
            const uint64_t idle = g_ps2EeIdleNs.load(std::memory_order_relaxed), q = g_ps2GsQueueFullNs.load(std::memory_order_relaxed),
                           c = g_ps2GsCallWaitNs.load(std::memory_order_relaxed);
            const auto now = std::chrono::steady_clock::now();
            std::fprintf(g_npcF, "vs %llu T host %.0f ms ocioso %.1f fila GS %.1f chamadas GS %.1f\n", static_cast<unsigned long long>(tick),
                         std::chrono::duration<double, std::milli>(now - s_t0).count(), (idle - s_idle0) / 1e6, (q - s_q0) / 1e6,
                         (c - s_c0) / 1e6);
            s_idle0 = idle, s_q0 = q, s_c0 = c, s_t0 = now;
            ++g_npcLines;
        }
        if (g_npcF && (g_npcDelays || g_npcDelayOther) && g_npcLines < 300000u)
        {
            std::fprintf(g_npcF, "vs %llu D leitura %u (%u us) outros %u\n", static_cast<unsigned long long>(tick), g_npcDelays,
                         g_npcDelayUs, g_npcDelayOther);
            ++g_npcLines;
            g_npcDelays = g_npcDelayUs = g_npcDelayOther = 0;
        }
        if (!g_npcF || g_npcLines >= 300000u || !npcAdvLoaded(rdram))
            return;
        char buf[256];
        std::string e, n;
        const uint32_t m = actRd(rdram, 0x617EF0u + 0x198u) & 0x01FFFFFFu;
        uint32_t ev = m ? actRd(rdram, m + 0xCu) & 0x01FFFFFFu : 0u;
        for (int i = 0; ev && i < 48; ++i, ev = actRd(rdram, ev + 0xBCu) & 0x01FFFFFFu)
        {
            const uint32_t id = actRd(rdram, ev + 0x10u), pc = actRd(rdram, ev + 0x14u);
            const uint32_t recs = actRd(rdram, ev + 0x24u) & 0x01FFFFFFu;
            if (recs && pc < 4096u)
            {
                const uint32_t r = recs + pc * 0x2Cu;
                std::snprintf(buf, sizeof(buf), " | ev %u pc %u %u %X:%X (%d %d %d %d %d %d)", id, pc, actRd(rdram, r) & 0xFFFFu,
                              actRd(rdram, r) >> 16, actRd(rdram, r + 4u) & 0xFFFFu, static_cast<int32_t>(actRd(rdram, r + 8u)),
                              static_cast<int32_t>(actRd(rdram, r + 0xCu)), static_cast<int32_t>(actRd(rdram, r + 0x10u)),
                              static_cast<int32_t>(actRd(rdram, r + 0x14u)), static_cast<int32_t>(actRd(rdram, r + 0x18u)),
                              static_cast<int32_t>(actRd(rdram, r + 0x20u)));
            }
            else
                std::snprintf(buf, sizeof(buf), " | ev %u pc %u", id, pc);
            e += buf;
        }
        const uint32_t nm = actRd(rdram, 0x617EF0u + 0x1A4u) & 0x01FFFFFFu;
        for (uint32_t st = 0; nm && st < 16u; ++st)
        {
            uint32_t p = actRd(rdram, nm + 0xD20u + st * 16u) & 0x01FFFFFFu;
            for (int i = 0; p && i < 64; ++i, p = actRd(rdram, p + 0x280u) & 0x01FFFFFFu)
            {
                std::snprintf(buf, sizeof(buf), " | 0x%x vt 0x%x id %d st %u/%u s69 %u ld %u/%u mdl 0x%x a %.2f/%.2f", p, actRd(rdram, p),
                              static_cast<int32_t>(actRd(rdram, p + 0x130u)), rdram[p + 0x64u], rdram[p + 0x67u], rdram[p + 0x69u],
                              rdram[p + 0x6Bu], rdram[p + 0x6Cu], actRd(rdram, p + 0x8Cu), actRf(rdram, p + 0x180u),
                              actRf(rdram, p + 0x184u));
                n += buf;
            }
        }
        const unsigned long long vs = static_cast<unsigned long long>(tick);
        const unsigned long long gf = static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed));
        if (e != g_npcLastE)
        {
            std::fprintf(g_npcF, "vs %llu f %llu k %d E%s\n", vs, gf, 1 << g_un5FpsShift, e.c_str());
            g_npcLastE = e;
            ++g_npcLines;
        }
        // alfa muda todo quadro durante o fade: so compara sem ele (string sem os " a ")
        std::string nKey;
        for (size_t i = 0; i < n.size();)
        {
            const size_t a = n.find(" a ", i);
            const size_t b = n.find(" | ", a == std::string::npos ? n.size() : a);
            if (a == std::string::npos)
            {
                nKey.append(n, i, std::string::npos);
                break;
            }
            nKey.append(n, i, a - i);
            i = b == std::string::npos ? n.size() : b;
        }
        if (nKey != g_npcLastN)
        {
            std::fprintf(g_npcF, "vs %llu f %llu k %d N%s\n", vs, gf, 1 << g_un5FpsShift, n.c_str());
            g_npcLastN = nKey;
            ++g_npcLines;
        }
        if ((g_npcLines & 15u) == 0u)
            std::fflush(g_npcF);
    }

    void applyUn5NpcLog(PS2Runtime &runtime)
    {
        if (!std::getenv("PS2_UN5_NPCLOG"))
            return;
        g_npcF = std::fopen("un5_npc.log", "w");
        if (!g_npcF)
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x00729510u, &npcSpawnHook))
            std::fprintf(stderr, "[UN5 npc] sem 0x729510 no overlay ADV\n");
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x007F4150u, &evCmdHook))
            std::fprintf(stderr, "[UN5 npc] sem 0x7f4150 no overlay ADV\n");
        struct { uint32_t a; PS2Runtime::RecompiledFunction *orig; PS2Runtime::RecompiledFunction hook; } io[] = {
            {0x001C2D80u, &g_npcOpenOrig, &npcOpenHook}, {0x001C2EB0u, &g_npcReadOrig, &npcReadHook},
            {0x001C2E90u, &g_npcCloseOrig, &npcCloseHook}, {0x0015FB18u, &g_npcDelayOrig, &npcDelayHook}};
        for (auto &h : io)
        {
            *h.orig = runtime.lookupFunction(h.a);
            if (*h.orig)
                runtime.replaceFunction(h.a, h.hook);
        }
        ps2_game_overrides::addVsyncHook(&npcVsync);
        std::fprintf(stderr, "[UN5 npc] log de eventos/NPCs do RPG em un5_npc.log\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 npc log", "SLES_556.05", 0x00100008u, 0u, applyUn5NpcLog);

// ---------------------------------------------------------------- gatilhos dos eventos do RPG (ADV) em 60/120
// O gerenciador de eventos (0x7f2bd0, todo quadro do mundo) chama o CheckBoot 0x7f0d90: confere os gatilhos (boot*) de
// todos os ~795 eventos (strcmp, listas, pre-carregadores dos que passam). E um custo fixo por quadro: a 120 fps ele
// roda 4x por segundo e come todo o tempo ocioso do EE - e e nesse tempo que rodam as threads de leitura da engine
// (0x1d41e0 le, 0x1d4390 monta o CCS; prioridades 126/127). Os NPCs de um mapa (adv/char/*.ccs) levavam ~600 quadros
// para aparecer em vez de ~25, e os scripts que esperam por eles paravam junto. Os gatilhos so comparam estado
// guardado, mas a conversa com NPCs depende dele todo quadro (pulando quadros a conversa nem abria): em 60/120 o
// CheckBoot so roda num de cada k quadros ENQUANTO algum NPC da fase esta carregando (+0x69 = 1/2), no ritmo de 30
// do original; fora disso roda todo quadro. PS2_UN5_FPS_BOOT=0 desliga.
namespace ps2ovl_ADV
{
    void FUN_007f0d90_0x7f0d90(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    uint32_t g_bootGateRun = 0; // chamadas seguidas com o gate ligado (trava contra NPC preso em carga)

    // Algum NPC da fase carregando (+0x69 = 1 pedindo o CCS, 2 montado e ainda nao ativo; 3 = ativo, 5 = conversa)
    bool npcLoadPending(uint8_t *rdram)
    {
        const uint32_t nm = actRd(rdram, 0x617EF0u + 0x1A4u) & 0x01FFFFFFu;
        bool pend = false;
        for (uint32_t st = 0; nm && !pend && st < 16u; ++st)
        {
            uint32_t p = actRd(rdram, nm + 0xD20u + st * 16u) & 0x01FFFFFFu;
            for (int i = 0; p && i < 64; ++i, p = actRd(rdram, p + 0x280u) & 0x01FFFFFFu)
                if (rdram[p + 0x69u] == 1u || rdram[p + 0x69u] == 2u)
                {
                    pend = true;
                    break;
                }
        }
        if (!pend)
        {
            g_bootGateRun = 0;
            return false;
        }
        return ++g_bootGateRun < (1200u << g_un5FpsShift);
    }

    void checkBootGateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_un5FpsShift && ctx->pc == 0x007F0D90u && npcLoadPending(rdram) && !un5FpsFrameStep())
        {
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        ps2ovl_ADV::FUN_007f0d90_0x7f0d90(rdram, ctx, runtime);
    }

    void applyUn5BootGate(PS2Runtime &)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        if (const char *e = std::getenv("PS2_UN5_FPS_BOOT"); e && e[0] == '0')
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x007F0D90u, &checkBootGateHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x7f0d90 no overlay ADV\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 boot gate", "SLES_556.05", 0x00100008u, 0u, applyUn5BootGate);

// [teste] 0x236600 (troca de mapa do RPG): PS2_UN5_FPS_MAPSW = mascara das correcoes (1 contadores, 2 deslocamento, 4 interpolacao); padrao 7
int un5FpsMapSw(int bit)
{
    static const int mask = []() {
        const char *e = std::getenv("PS2_UN5_FPS_MAPSW");
        const int m = e ? std::atoi(e) : 7;
        std::fprintf(stderr, "[UN5 fps] troca de mapa (0x236600): PS2_UN5_FPS_MAPSW = %d\n", m);
        return m;
    }();
    return (mask & bit) != 0;
}

// [desempenho] Aritmetica de double do jogo: a libgcc do EE faz tudo por software (dpadd/dpsub/dpmul/dpdiv/litodp com
// __unpack_d/__pack_d, ~3% da GameThread na luta a 120 fps). Com operandos e resultado normais (ou zero exato) a conta
// nativa em arredondamento para o mais proximo da o mesmo resultado IEEE; qualquer outro caso (NaN, infinito,
// denormal, os dois operandos zero, resultado zero que nao e exato) segue pela funcao original. PS2_UN5_DPNATIVE=0 desliga.
void dpadd_0x172540(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void dpsub_0x172598(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void dpmul_0x172600(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void dpdiv_0x172888(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void litodp_0x172b38(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
namespace
{
    inline bool dpNormal(uint64_t b)
    {
        const uint32_t e = static_cast<uint32_t>(b >> 52) & 0x7FFu;
        return e != 0u && e != 0x7FFu;
    }
    inline bool dpZero(uint64_t b) { return (b << 1) == 0u; }
    inline void dpReturn(R5900Context *ctx, uint64_t v)
    {
        ctx->r[2] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[2]), _mm_castsi128_pd(_mm_cvtsi64_si128(static_cast<int64_t>(v)))));
        ctx->pc = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31]));
    }

    template <int OP> // 0 soma, 1 subtracao, 2 multiplicacao, 3 divisao
    void dpNativeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint64_t ab = static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[4]));
        const uint64_t bb = static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[5]));
        const bool an = dpNormal(ab), bn = dpNormal(bb);
        const bool ok = OP == 3 ? (an && bn) : ((an || dpZero(ab)) && (bn || dpZero(bb)) && (an || bn));
        if (ok)
        {
            const unsigned int csr = _mm_getcsr();
            const bool setCsr = (csr & 0xFFC0u) != 0x1F80u;
            if (setCsr)
                _mm_setcsr(0x1F80u);
            const __m128d a = _mm_castsi128_pd(_mm_cvtsi64_si128(static_cast<int64_t>(ab)));
            const __m128d b = _mm_castsi128_pd(_mm_cvtsi64_si128(static_cast<int64_t>(bb)));
            const __m128d r = OP == 0 ? _mm_add_sd(a, b) : OP == 1 ? _mm_sub_sd(a, b) : OP == 2 ? _mm_mul_sd(a, b) : _mm_div_sd(a, b);
            if (setCsr)
                _mm_setcsr(csr);
            const uint64_t rb = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_castpd_si128(r)));
            // zero: exato na soma/subtracao de normais (x - x) e na multiplicacao por zero; fora disso e underflow
            if (dpNormal(rb) || (dpZero(rb) && (OP <= 1 || (OP == 2 && !(an && bn)))))
            {
                dpReturn(ctx, rb);
                return;
            }
        }
        (OP == 0 ? dpadd_0x172540 : OP == 1 ? dpsub_0x172598 : OP == 2 ? dpmul_0x172600 : dpdiv_0x172888)(rdram, ctx, runtime);
    }

    void litodpNativeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int64_t v = _mm_cvtsi128_si64(ctx->r[4]);
        if (v != static_cast<int64_t>(static_cast<int32_t>(v)))
        {
            litodp_0x172b38(rdram, ctx, runtime);
            return;
        }
        const double d = static_cast<double>(static_cast<int32_t>(v)); // exato
        uint64_t rb;
        std::memcpy(&rb, &d, sizeof(rb));
        dpReturn(ctx, rb);
    }

    void applyUn5DpNative(PS2Runtime &runtime)
    {
        if (const char *e = std::getenv("PS2_UN5_DPNATIVE"); e && e[0] == '0')
            return;
        runtime.replaceFunction(0x00172540u, &dpNativeHook<0>);
        runtime.replaceFunction(0x00172598u, &dpNativeHook<1>);
        runtime.replaceFunction(0x00172600u, &dpNativeHook<2>);
        runtime.replaceFunction(0x00172888u, &dpNativeHook<3>);
        runtime.replaceFunction(0x00172B38u, &litodpNativeHook);
        std::fprintf(stderr, "[UN5] double nativo: dpadd/dpsub/dpmul/dpdiv/litodp (PS2_UN5_DPNATIVE=0 desliga)\n");
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 double nativo", "SLES_556.05", 0x00100008u, 0u, applyUn5DpNative);

// Janelas do historico de entrada da luta (quadros do jogo): dash X, X em 0x704500 (7) e duplo toque do detector de
// comandos 0x704d60 (16). Padrao: x k em 60/120. [diag] PS2_UN5_DASHWIN=0 deixa as janelas do jogo.
// The two fighters thrown back at the end of an Ultimate Jutsu are in the state of the dash clash (5 / 0x5B). Set when the
// fight's manager lets them go (0x2585a4), read where a clash may start (0x24db70).
static uint64_t g_clashRelease = ~0ull;
void un5FpsClashRelease() { g_clashRelease = g_ps2GameFrames.load(std::memory_order_relaxed); }
bool un5FpsClashHeld()
{
    const uint64_t now = g_ps2GameFrames.load(std::memory_order_relaxed);
    return g_un5FpsShift && g_clashRelease != ~0ull && now >= g_clashRelease && now - g_clashRelease < (2ull << g_un5FpsShift);
}
int un5FpsCmdWindow(int w)
{
    static const bool s_off = [] { const char *e = std::getenv("PS2_UN5_DASHWIN"); return e && e[0] == '0'; }();
    return s_off ? w : (w << g_un5FpsShift);
}

// [diag] PS2_UN5_DASHLOG=1 (un5_dash.log): por quadro do jogo, o personagem do lado 1 depois de copiar a entrada
// (0x256300 -> 0x21e660): tipo/indice do golpe (+0x18E/+0x190), botoes +0x338, +0x98A, registro atual do historico do
// controle (+0 / +4 / +8). Grava quando algo muda.
void un5DashLog(const uint8_t *rdram, uint32_t ch)
{
    static FILE *s_f = std::getenv("PS2_UN5_DASHLOG") ? std::fopen("un5_dash.log", "w") : nullptr;
    if (!s_f || !ch)
        return;
    auto r32 = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
    auto r16 = [&](uint32_t a) { int16_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 2); return (int)v; };
    if (rdram[(ch + 0x60u) & 0x01FFFFFFu] & 1u)
        return;
    const uint32_t ctl = r32(ch + 0x24u);
    uint32_t h0 = 0, h4 = 0, h8 = 0, ac = 0;
    if (ctl)
    {
        const uint32_t e = r32(ctl + 0x94u) + r32(ctl + 0x9Cu) * 0x18u;
        h0 = r32(e), h4 = r32(e + 4u), h8 = r32(e + 8u), ac = r32(ctl + 0xACu);
    }
    const int t = r16(ch + 0x18Eu), i = r16(ch + 0x190u);
    const uint32_t b = r32(ch + 0x338u);
    static int s_t = -1, s_i = -1;
    static uint32_t s_b = ~0u, s_h4 = ~0u;
    if (t == s_t && i == s_i && b == s_b && h4 == s_h4)
        return;
    s_t = t, s_i = i, s_b = b, s_h4 = h4;
    std::fprintf(s_f, "f=%llu sh=%d mv=%d/%02x btn=%08x ac=%08x 98a=%d h0=%08x h4=%08x h8=%08x\n",
                 static_cast<unsigned long long>(g_ps2GameFrames.load(std::memory_order_relaxed)), g_un5FpsShift, t, i,
                 b, ac, r16(ch + 0x98Au), h0, h4, h8);
    std::fflush(s_f);
}

// Animacoes dos mapas (objetos do script BIN_bgdata*, docs/UN5_BGDATA.md) em 60/120: o Update() de cada objeto roda uma
// vez por quadro do jogo e a maioria anda um passo fixo por chamada, entao tudo girava/balancava/rolava k vezes mais
// rapido. Os objetos com ANM_ (AnimObject etc.) ja estavam certos: passam pelo avanco central 0x1bf9a0 (/ k). Por classe:
//   - dt do cenario (bg+8, normalmente 1.0) / k so durante a chamada: Sway 0x3ab9c0, UV scroll 0x3adbc0 e 0x3b66f0,
//     bandeira 0x3a95b0 (o pano ja tem o caminho de passo parcial), copa de arvore 0x3a9090, EffectB 0x3a8c80 (Draw);
//     nao da para deixar bg+8 em 1/k o tempo todo: as classes com ANM_ (inclusive as dos overlays) multiplicam a
//     velocidade da animacao por ele e ficariam / k duas vezes;
//   - passo guardado no objeto / k so durante a chamada: RotatingObject 0x3aa680 (+0x50), SwingObject 0x3b4110 (+0x94),
//     LeafSway 0x3b33c0 (+0x38/+0x3C/+0x40), rotacao de 0x3b5380 (ops 85/114, +0x68/+0x6C/+0x70), GlobalLeaves
//     0x3acb60 (+0x28);
//   - simulacoes com contadores inteiros / sorteios (grama 0x3a9fb0 e 0x3b2bb0, par pendurado 0x3ae460, LightGlow
//     0x3b4b90, ops 56/96, sequencia 0x3bde70): andam num de cada k quadros do jogo (un5FpsFrameStep).
// PS2_UN5_FPS_BG=0 desliga. [diag] PS2_UN5_BGLOG=1 conta as chamadas por funcao a cada 10 s.
namespace
{
    struct BgFix
    {
        uint32_t addr;
        uint8_t gate;   // 1 = roda num de cada k quadros
        uint8_t bgDt;   // 1 = escala bg+8 (bg = *(obj+4))
        uint16_t off[3]; // campos float do objeto escalados (0 = fim)
        PS2Runtime::RecompiledFunction orig;
        bool pending;   // valores trocados ainda nao devolvidos (a chamada foi desenrolada por uma troca de thread)
        int n;
        uint32_t at[4], bits[4];
        uint32_t calls, skips;
    };
    BgFix g_bgFix[] = {
        {0x003AB9C0u, 0, 1, {0, 0, 0}},
        {0x003ADBC0u, 0, 1, {0, 0, 0}},
        {0x003B66F0u, 0, 1, {0, 0, 0}},
        {0x003A95B0u, 0, 1, {0, 0, 0}},
        {0x003A9090u, 0, 1, {0, 0, 0}},
        {0x003A8C80u, 0, 1, {0, 0, 0}},
        {0x003AA680u, 0, 0, {0x50, 0, 0}},
        {0x003B4110u, 0, 0, {0x94, 0, 0}},
        {0x003B33C0u, 0, 0, {0x38, 0x3C, 0x40}},
        {0x003B5380u, 0, 0, {0x68, 0x6C, 0x70}},
        {0x003ACB60u, 0, 0, {0x28, 0, 0}},
        {0x003A9FB0u, 1, 0, {0, 0, 0}},
        {0x003B2BB0u, 1, 0, {0, 0, 0}},
        {0x003AE460u, 1, 0, {0, 0, 0}},
        {0x003B4B90u, 1, 0, {0, 0, 0}},
        {0x003AFEC0u, 1, 0, {0, 0, 0}},
        {0x003B96E0u, 1, 0, {0, 0, 0}},
        {0x003BDE70u, 1, 0, {0, 0, 0}},
    };
    constexpr int kBgFixCount = static_cast<int>(sizeof(g_bgFix) / sizeof(g_bgFix[0]));
    bool g_bgLog = false;

    void bgFixRestore(uint8_t *rdram, BgFix &f)
    {
        for (int i = 0; i < f.n; ++i)
            std::memcpy(rdram + f.at[i], &f.bits[i], 4);
        f.n = 0;
        f.pending = false;
    }

    void bgFixRun(BgFix &f, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != f.addr)
        {
            // volta de uma chamada desenrolada: termina e devolve os valores
            f.orig(rdram, ctx, runtime);
            if (f.pending && !g_ps2GuestUnwinding)
                bgFixRestore(rdram, f);
            return;
        }
        if (f.pending)
            bgFixRestore(rdram, f);
        if (g_bgLog)
        {
            ++f.calls;
            static auto s_t0 = std::chrono::steady_clock::now();
            if (std::chrono::steady_clock::now() - s_t0 > std::chrono::seconds(10))
            {
                s_t0 = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[UN5 bg] shift %d:", g_un5FpsShift);
                for (BgFix &g : g_bgFix)
                {
                    if (g.calls)
                        std::fprintf(stderr, " %x=%u/%u", g.addr, g.calls, g.skips);
                    g.calls = g.skips = 0;
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (!g_un5FpsShift)
        {
            f.orig(rdram, ctx, runtime);
            return;
        }
        if (f.gate)
        {
            if (!un5FpsFrameStep())
            {
                ++f.skips;
                setReturnU32(ctx, 0u);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
            f.orig(rdram, ctx, runtime);
            return;
        }
        const uint32_t obj = getRegU32(ctx, 4) & 0x01FFFFFFu;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        auto scale = [&](uint32_t a) {
            a &= 0x01FFFFFFu;
            if (a < 0x00100000u || a > 0x01FFFFF8u || f.n >= 4)
                return;
            float v;
            std::memcpy(&f.bits[f.n], rdram + a, 4);
            std::memcpy(&v, rdram + a, 4);
            v *= inv;
            std::memcpy(rdram + a, &v, 4);
            f.at[f.n++] = a;
        };
        f.n = 0;
        if (obj >= 0x00100000u && obj < 0x01FFFF00u)
        {
            if (f.bgDt)
            {
                uint32_t bg;
                std::memcpy(&bg, rdram + obj + 4u, 4);
                if (bg)
                    scale(bg + 8u);
            }
            for (uint16_t o : f.off)
                if (o)
                    scale(obj + o);
        }
        f.pending = f.n != 0;
        f.orig(rdram, ctx, runtime);
        if (f.pending && !g_ps2GuestUnwinding)
            bgFixRestore(rdram, f);
    }

    template <int I>
    void bgFixHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bgFixRun(g_bgFix[I], rdram, ctx, runtime);
    }
    template <int... I>
    constexpr std::array<PS2Runtime::RecompiledFunction, sizeof...(I)> bgFixHooks(std::integer_sequence<int, I...>)
    {
        return {{&bgFixHook<I>...}};
    }

    void applyUn5BgAnim(PS2Runtime &runtime)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        if (const char *e = std::getenv("PS2_UN5_FPS_BG"); e && e[0] == '0')
            return;
        g_bgLog = std::getenv("PS2_UN5_BGLOG") != nullptr;
        static const auto s_hooks = bgFixHooks(std::make_integer_sequence<int, kBgFixCount>{});
        for (int i = 0; i < kBgFixCount; ++i)
        {
            g_bgFix[i].orig = runtime.lookupFunction(g_bgFix[i].addr);
            if (g_bgFix[i].orig)
                runtime.replaceFunction(g_bgFix[i].addr, s_hooks[i]);
            else
                std::fprintf(stderr, "[UN5 fps] sem 0x%x (animacao de mapa)\n", g_bgFix[i].addr);
        }
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 bg anim", "SLES_556.05", 0x00100008u, 0u, applyUn5BgAnim);

// Minimapa do RPG (ccAdvMapCtrl, update 0x755900 uma vez por quadro do jogo; desenho 0x755a20 / pontos 0x755f20): o
// pulso das bolinhas (NPCs e missao) e o par alpha +0x3C (desce 0.02 por quadro) e escala +0x40 (sobe 0.1 por quadro),
// que recomeca em 0.5 / 1.0 quando o alpha passa de zero (25 quadros). Em 60/120 piscava k vezes mais rapido: os dois
// passos viram / k (refeitos depois da chamada a partir dos valores de antes). PS2_UN5_FPS_MINIMAP=0 desliga.
namespace ps2ovl_ADV
{
    void FUN_00755900_0x755900(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    void miniMapPulseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_obj = 0;
        static float s_a = 0.0f, s_s = 0.0f;
        if (ctx->pc == 0x00755900u)
        {
            s_obj = g_un5FpsShift ? (getRegU32(ctx, 4) & 0x01FFFFFFu) : 0u;
            if (s_obj < 0x00100000u || s_obj > 0x01FFFF00u)
                s_obj = 0u;
            if (s_obj)
            {
                std::memcpy(&s_a, rdram + s_obj + 0x3Cu, 4);
                std::memcpy(&s_s, rdram + s_obj + 0x40u, 4);
            }
        }
        ps2ovl_ADV::FUN_00755900_0x755900(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        float a = s_a - 0.02f * inv, s = s_s + 0.1f * inv;
        if (a < 0.0f)
        {
            a = 0.5f;
            s = 1.0f;
        }
        std::memcpy(rdram + s_obj + 0x3Cu, &a, 4);
        std::memcpy(rdram + s_obj + 0x40u, &s, 4);
        s_obj = 0u;
    }

    void applyUn5MiniMap(PS2Runtime &)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        if (const char *e = std::getenv("PS2_UN5_FPS_MINIMAP"); e && e[0] == '0')
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x00755900u, &miniMapPulseHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x755900 no overlay ADV\n");
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 minimapa", "SLES_556.05", 0x00100008u, 0u, applyUn5MiniMap);

// Engrenagens da HUD do RPG (ADVGAUGE.CCS, ccAdvPlayerGauge; 0x6d4180 chamada por 0x6d3ca0 uma vez por quadro do
// jogo): com o valor +0x234 do jogador em 100 o angulo +0x10 do objeto *(gauge+4) anda 10 graus por quadro (volta em
// 360). Em 60/120 girava k vezes mais rapido: o avanco vira / k (refeito depois da chamada). PS2_UN5_FPS_ADVGEAR=0
// desliga.
namespace ps2ovl_ADV
{
    void FUN_006d4180_0x6d4180(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    void advGearHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_obj = 0;
        static float s_ang = 0.0f;
        if (ctx->pc == 0x006D4180u)
        {
            s_obj = 0u;
            const uint32_t g = getRegU32(ctx, 4) & 0x01FFFFFFu;
            if (g_un5FpsShift && g >= 0x00100000u && g < 0x01FFFF00u)
            {
                std::memcpy(&s_obj, rdram + g + 4u, 4);
                s_obj &= 0x01FFFFFFu;
                if (s_obj < 0x00100000u || s_obj > 0x01FFFF00u)
                    s_obj = 0u;
                else
                    std::memcpy(&s_ang, rdram + s_obj + 0x10u, 4);
            }
        }
        ps2ovl_ADV::FUN_006d4180_0x6d4180(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        float now;
        std::memcpy(&now, rdram + s_obj + 0x10u, 4);
        if (now != s_ang)
        {
            float a = s_ang + 10.0f / static_cast<float>(1 << g_un5FpsShift);
            if (a > 360.0f)
                a -= 360.0f;
            std::memcpy(rdram + s_obj + 0x10u, &a, 4);
        }
        s_obj = 0u;
    }

    void applyUn5AdvGear(PS2Runtime &)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        if (const char *e = std::getenv("PS2_UN5_FPS_ADVGEAR"); e && e[0] == '0')
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x006D4180u, &advGearHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x6d4180 no overlay ADV\n");
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 adv gear", "SLES_556.05", 0x00100008u, 0u, applyUn5AdvGear);

// Engrenagens da HUD do RPG fora da luta (ccAdvGauge, update 0x7bab00 uma vez por quadro do jogo; desenho 0x7b9d20 ->
// 0x7b9af0 com o angulo): a fase +0x54 anda (1/300) * velocidade +0x58 por quadro (volta em 1.0) e a velocidade desce
// 0.2 por quadro ate 1.0; o passo linear 0x78f2f0 leva +0x4C a 0 de 0.2 em 0.2. Em 60/120 tudo isso andava k vezes
// mais rapido: os tres passos viram / k (refeitos depois da chamada a partir dos valores de antes).
// PS2_UN5_FPS_ADVGEAR=0 desliga (junto com 0x6d4180).
namespace ps2ovl_ADV
{
    void FUN_007bab00_0x7bab00(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    void advGaugeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_obj = 0;
        static float s_ph = 0.0f, s_sp = 0.0f, s_4c = 0.0f;
        if (ctx->pc == 0x007BAB00u)
        {
            s_obj = g_un5FpsShift ? (getRegU32(ctx, 4) & 0x01FFFFFFu) : 0u;
            if (s_obj < 0x00100000u || s_obj > 0x01FFFF00u)
                s_obj = 0u;
            if (s_obj)
            {
                std::memcpy(&s_4c, rdram + s_obj + 0x4Cu, 4);
                std::memcpy(&s_ph, rdram + s_obj + 0x54u, 4);
                std::memcpy(&s_sp, rdram + s_obj + 0x58u, 4);
            }
        }
        ps2ovl_ADV::FUN_007bab00_0x7bab00(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        float ph = s_ph + (1.0f / 300.0f) * s_sp * inv;
        if (ph > 1.0f)
            ph -= 1.0f;
        float sp = s_sp - 0.2f * inv;
        if (sp < 1.0f)
            sp = 1.0f;
        float n4c;
        std::memcpy(&n4c, rdram + s_obj + 0x4Cu, 4);
        n4c = s_4c + (n4c - s_4c) * inv;
        std::memcpy(rdram + s_obj + 0x4Cu, &n4c, 4);
        std::memcpy(rdram + s_obj + 0x54u, &ph, 4);
        std::memcpy(rdram + s_obj + 0x58u, &sp, 4);
        s_obj = 0u;
    }

    void applyUn5AdvGauge(PS2Runtime &)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        if (const char *e = std::getenv("PS2_UN5_FPS_ADVGEAR"); e && e[0] == '0')
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x007BAB00u, &advGaugeHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x7bab00 no overlay ADV\n");
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 adv gauge", "SLES_556.05", 0x00100008u, 0u, applyUn5AdvGauge);

// Modo shuriken do RPG (L1) em 60/120:
// - camera da mira 0x724410 (uma vez por quadro do jogo): estado +0x90 = 0 na entrada (alvo +0x10..+0x18 e angulos
//   +0x20..+0x28 chegam por lerp 0.4 por quadro), 1 mirando (aceleracao +0xD0 sobe 0.05 por quadro ate a intensidade
//   do analogico; inclinacao +0x20 e giro +0x28 andam 0.05 * intensidade * aceleracao por quadro);
// - gerenciador de camera 0x725420: o FOV (*(ger+4) + 0xC) chega por lerp 0.2 por quadro (25 no modo shuriken, 45..75
//   no mapa) ou 0.6 com +0xB0 ligado; o modo +0x7C = 4 copia o FOV pronto (fica como esta).
// Tudo andava k vezes mais rapido. Depois da chamada o avanco de cada campo e refeito a partir do valor de antes:
// lerp f -> 1 - (1 - f)^(1/k), passo fixo -> / k. PS2_UN5_FPS_SHURIKEN=0 desliga.
namespace ps2ovl_ADV
{
    void FUN_00724410_0x724410(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void FUN_00725420_0x725420(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    inline float shkRdF(const uint8_t *rdram, uint32_t a)
    {
        float v;
        std::memcpy(&v, rdram + a, 4);
        return v;
    }

    void shurikenCamHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const uint16_t kOff[7] = {0x10, 0x14, 0x18, 0x20, 0x24, 0x28, 0xD0};
        static uint32_t s_obj = 0, s_state = 0;
        static float s_old[7];
        if (ctx->pc == 0x00724410u)
        {
            s_obj = g_un5FpsShift ? (getRegU32(ctx, 4) & 0x01FFFFFFu) : 0u;
            if (s_obj < 0x00100000u || s_obj > 0x01FFFF00u)
                s_obj = 0u;
            if (s_obj)
            {
                std::memcpy(&s_state, rdram + s_obj + 0x90u, 4);
                for (int i = 0; i < 7; ++i)
                    s_old[i] = shkRdF(rdram, s_obj + kOff[i]);
            }
        }
        ps2ovl_ADV::FUN_00724410_0x724410(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        const float lerp = un5FpsLerpK(0.4f) / 0.4f;
        const float pi = 3.14159265f;
        for (int i = 0; i < 7; ++i)
        {
            float now = shkRdF(rdram, s_obj + kOff[i]);
            float d = now - s_old[i];
            const bool angle = i >= 3 && i <= 5;
            if (angle)
            {
                if (d > pi)
                    d -= 2.0f * pi;
                else if (d < -pi)
                    d += 2.0f * pi;
            }
            if (d == 0.0f || !std::isfinite(d) || (i == 6 && now == 0.0f)) // +0xD0 = 0: analogico solto, zera na hora
                continue;
            float v = s_old[i] + d * ((s_state == 0u && i != 6) ? lerp : inv);
            if (angle)
            {
                if (v > pi)
                    v -= 2.0f * pi;
                else if (v < -pi)
                    v += 2.0f * pi;
            }
            std::memcpy(rdram + s_obj + kOff[i], &v, 4);
        }
        s_obj = 0u;
    }

    void advCamFovHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_cam = 0, s_fast = 0;
        static float s_fov = 0.0f;
        if (ctx->pc == 0x00725420u)
        {
            s_cam = 0u;
            const uint32_t mgr = getRegU32(ctx, 4) & 0x01FFFFFFu;
            if (g_un5FpsShift && mgr >= 0x00100000u && mgr < 0x01FFFF00u)
            {
                uint32_t mode = 0;
                std::memcpy(&mode, rdram + mgr + 0x7Cu, 4);
                std::memcpy(&s_fast, rdram + mgr + 0xB0u, 4);
                std::memcpy(&s_cam, rdram + mgr + 4u, 4);
                s_cam &= 0x01FFFFFFu;
                if (mode == 4u || s_cam < 0x00100000u || s_cam > 0x01FFFF00u)
                    s_cam = 0u;
                else
                    s_fov = shkRdF(rdram, s_cam + 0xCu);
            }
        }
        ps2ovl_ADV::FUN_00725420_0x725420(rdram, ctx, runtime);
        if (!s_cam || g_ps2GuestUnwinding)
            return;
        const float now = shkRdF(rdram, s_cam + 0xCu);
        const float d = now - s_fov;
        if (d != 0.0f && std::isfinite(d))
        {
            const float f = s_fast ? 0.6f : 0.2f;
            const float v = s_fov + d * (un5FpsLerpK(f) / f);
            std::memcpy(rdram + s_cam + 0xCu, &v, 4);
        }
        s_cam = 0u;
    }

    void applyUn5Shuriken(PS2Runtime &)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        if (const char *e = std::getenv("PS2_UN5_FPS_SHURIKEN"); e && e[0] == '0')
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x00724410u, &shurikenCamHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x724410 no overlay ADV\n");
        if (!ps2_game_overrides::replaceOverlayFunction("ADV", 0x00725420u, &advCamFovHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x725420 no overlay ADV\n");
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 shuriken", "SLES_556.05", 0x00100008u, 0u, applyUn5Shuriken);

// HUD da luta (BATTLEGAUGE.CCS, gerenciador criado em 0x730790) em 60/120. Tres updates rodam uma vez por quadro do
// jogo e por lado, e andavam k vezes mais rapido:
// - engrenagens 0x7314e0: angulos +0x10/+0x14/+0x18 += velocidade +0xC * tabela 0x8dc6d8 (a velocidade vai a 8 ou 1 pelo
//   passo linear 0x6d4760, que ja e / k) -> avanco / k;
// - icone do ajudante 0x732a90 (estado +0xB = 1/2: pronto): anel +0x24 += 0.02 e alpha +0x28 -= 0.03 por quadro, volta
//   em 0.5 para 0 / 0.6 -> passos / k;
// - barra de chakra 0x734190 (0x7337e0 + 0x733970 + 0x733b00): velocidade das chamas +0x38 (lerp 0.1), fase +0x68 +=
//   (1/90) * +0x38, pulso +0x3C += 3 graus (com o nivel +0x20 < 4 rebate em pi/2), trecho piscando +0x30 sobe 0.5 por
//   quadro e pisca +0x40 a cada 2 quadros (contador +0x41), contador +0x18 (0..11), brilhos +0x54 (-0.1), +0x58 (-1/30)
//   e +0x1C (+-0.02). Passos / k; os contadores inteiros so andam num de cada k quadros (un5FpsFrameStep). As chamas em
//   si sao ANM_ (0x1bf9a0, ja / k).
// Cada campo e refeito depois da chamada a partir do valor de antes. PS2_UN5_FPS_BTLHUD=0 desliga.
namespace ps2ovl_BTL
{
    void FUN_007314e0_0x7314e0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void FUN_00732a90_0x732a90(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void FUN_00734190_0x734190(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void FUN_006c82c0_0x6c82c0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void FUN_00727ce0_0x727ce0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
namespace
{
    inline void hudWrF(uint8_t *rdram, uint32_t a, float v) { std::memcpy(rdram + a, &v, 4); }
    inline uint32_t hudObj(R5900Context *ctx)
    {
        const uint32_t o = getRegU32(ctx, 4) & 0x01FFFFFFu;
        return (g_un5FpsShift && o >= 0x00100000u && o < 0x01FFFF00u) ? o : 0u;
    }
    constexpr float kHudPi = 3.14159265f;

    void btlGearHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_obj = 0;
        static float s_old[3];
        if (ctx->pc == 0x007314E0u)
        {
            s_obj = hudObj(ctx);
            if (s_obj)
                for (int i = 0; i < 3; ++i)
                    s_old[i] = shkRdF(rdram, s_obj + 0x10u + 4u * i);
        }
        ps2ovl_BTL::FUN_007314e0_0x7314e0(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        for (int i = 0; i < 3; ++i)
        {
            float d = shkRdF(rdram, s_obj + 0x10u + 4u * i) - s_old[i];
            if (d > kHudPi)
                d -= 2.0f * kHudPi;
            else if (d < -kHudPi)
                d += 2.0f * kHudPi;
            if (d == 0.0f || !std::isfinite(d))
                continue;
            float v = s_old[i] + d * inv;
            if (v > kHudPi)
                v -= 2.0f * kHudPi;
            else if (v < -kHudPi)
                v += 2.0f * kHudPi;
            hudWrF(rdram, s_obj + 0x10u + 4u * i, v);
        }
        s_obj = 0u;
    }

    void btlSupportIconHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_obj = 0;
        static float s_ring = 0.0f, s_alpha = 0.0f;
        if (ctx->pc == 0x00732A90u)
        {
            s_obj = hudObj(ctx);
            if (s_obj)
            {
                s_ring = shkRdF(rdram, s_obj + 0x24u);
                s_alpha = shkRdF(rdram, s_obj + 0x28u);
            }
        }
        ps2ovl_BTL::FUN_00732a90_0x732a90(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        const uint8_t st = rdram[s_obj + 0xBu];
        if (st == 1u || st == 2u)
        {
            const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
            float ring = s_ring + 0.02f * inv, alpha = s_alpha - 0.03f * inv;
            if (!(ring < 0.5f))
            {
                ring = 0.0f;
                alpha = 0.6f;
            }
            if (alpha < 0.0f)
                alpha = 0.0f;
            hudWrF(rdram, s_obj + 0x24u, ring);
            hudWrF(rdram, s_obj + 0x28u, alpha);
        }
        s_obj = 0u;
    }

    void btlChakraHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_obj = 0, s_cnt = 0;
        static float s_1c, s_30, s_38, s_3c, s_54, s_58, s_68;
        static uint8_t s_40, s_41;
        if (ctx->pc == 0x00734190u)
        {
            s_obj = hudObj(ctx);
            if (s_obj)
            {
                s_1c = shkRdF(rdram, s_obj + 0x1Cu);
                s_30 = shkRdF(rdram, s_obj + 0x30u);
                s_38 = shkRdF(rdram, s_obj + 0x38u);
                s_3c = shkRdF(rdram, s_obj + 0x3Cu);
                s_54 = shkRdF(rdram, s_obj + 0x54u);
                s_58 = shkRdF(rdram, s_obj + 0x58u);
                s_68 = shkRdF(rdram, s_obj + 0x68u);
                std::memcpy(&s_cnt, rdram + s_obj + 0x18u, 4);
                s_40 = rdram[s_obj + 0x40u];
                s_41 = rdram[s_obj + 0x41u];
            }
        }
        ps2ovl_BTL::FUN_00734190_0x734190(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        const uint32_t o = s_obj;
        s_obj = 0u;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        // passos fixos: +0x1C (+-0.02 com limites), +0x30 (so a subida de 0.5; a descida e um corte)
        hudWrF(rdram, o + 0x1Cu, s_1c + (shkRdF(rdram, o + 0x1Cu) - s_1c) * inv);
        if (const float n = shkRdF(rdram, o + 0x30u); n > s_30)
            hudWrF(rdram, o + 0x30u, s_30 + (n - s_30) * inv);
        // contagens regressivas que voltam a 1.0 de uma vez: so a descida e escalada
        if (const float n = shkRdF(rdram, o + 0x54u); n < s_54)
            hudWrF(rdram, o + 0x54u, s_54 + (n - s_54) * inv);
        if (const float n = shkRdF(rdram, o + 0x58u); n < s_58)
            hudWrF(rdram, o + 0x58u, s_58 + (n - s_58) * inv);
        // velocidade das chamas (lerp 0.1) e a fase que ela empurra
        const float sp = s_38 + (shkRdF(rdram, o + 0x38u) - s_38) * (un5FpsLerpK(0.1f) / 0.1f);
        hudWrF(rdram, o + 0x38u, sp);
        float ph = s_68 + (1.0f / 90.0f) * sp * inv;
        if (ph > 1.0f)
            ph -= 1.0f;
        hudWrF(rdram, o + 0x68u, ph);
        // pulso: 3 graus por quadro, rebate em pi/2 com o nivel < 4, volta a 0 em pi
        float a = s_3c;
        if (rdram[o + 0x20u] < 4u && a > kHudPi * 0.5f)
            a = kHudPi - a;
        a += 0.0523599f * inv;
        if (!(a < kHudPi))
            a = 0.0f;
        hudWrF(rdram, o + 0x3Cu, a);
        // contadores inteiros: pisca (+0x40/+0x41, zerados quando nao ha trecho piscando) e +0x18
        if (!un5FpsFrameStep())
        {
            std::memcpy(rdram + o + 0x18u, &s_cnt, 4);
            if (shkRdF(rdram, o + 0x30u) > 0.0f)
            {
                rdram[o + 0x40u] = s_40;
                rdram[o + 0x41u] = s_41;
            }
        }
    }

    // Aviso de comando (TEX_xcommand, 0x6c82c0; "Unleash Ultimate Jutsu" + botao): o texto pisca com o contador +0x24
    // (0..10, inverte +0x26) e o botao pulsa com +0x22 (0..39, volta +0x18/+0x1C a 1.0), +0x18 -= 0.05 e +0x1C += 0.025
    // por quadro. Em 60/120 os contadores so andam num de cada k quadros e os passos sao / k. Os tempos do comando
    // (+0x2A, +0x57A) ficam como estao.
    void btlCommandHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_obj = 0;
        static int16_t s_22, s_24;
        static uint8_t s_26;
        static float s_14, s_18, s_1c;
        static uint8_t s_20;
        if (ctx->pc == 0x006C82C0u)
        {
            s_obj = hudObj(ctx);
            if (s_obj)
            {
                std::memcpy(&s_22, rdram + s_obj + 0x22u, 2);
                std::memcpy(&s_24, rdram + s_obj + 0x24u, 2);
                s_26 = rdram[s_obj + 0x26u];
                s_20 = rdram[s_obj + 0x20u];
                s_14 = shkRdF(rdram, s_obj + 0x14u);
                s_18 = shkRdF(rdram, s_obj + 0x18u);
                s_1c = shkRdF(rdram, s_obj + 0x1Cu);
            }
        }
        ps2ovl_BTL::FUN_006c82c0_0x6c82c0(rdram, ctx, runtime);
        if (!s_obj || g_ps2GuestUnwinding)
            return;
        const uint32_t o = s_obj;
        s_obj = 0u;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        const bool step = un5FpsFrameStep() != 0;
        int16_t n22;
        std::memcpy(&n22, rdram + o + 0x22u, 2);
        const bool reset = n22 < s_22;
        const float n18 = shkRdF(rdram, o + 0x18u), n1c = shkRdF(rdram, o + 0x1Cu);
        if (reset && !step)
        {
            // a volta do pulso fica para o quadro de 30 fps: desfaz e anda so o passo
            if (s_18 > 0.0f)
            {
                hudWrF(rdram, o + 0x18u, s_18 - 0.05f * inv);
                hudWrF(rdram, o + 0x1Cu, s_1c + 0.025f * inv);
            }
            else
            {
                hudWrF(rdram, o + 0x18u, s_18);
                hudWrF(rdram, o + 0x1Cu, s_1c);
            }
        }
        else if (!reset)
        {
            if (n18 < s_18)
                hudWrF(rdram, o + 0x18u, s_18 + (n18 - s_18) * inv);
            if (n1c > s_1c)
                hudWrF(rdram, o + 0x1Cu, s_1c + (n1c - s_1c) * inv);
        }
        // Fade out: +0x14 -= 0.15 per frame, and the prompt is off (+0x20 = 0) once it gets to zero.
        const float n14 = shkRdF(rdram, o + 0x14u);
        if (s_20 && s_14 > 0.0f && n14 < s_14)
        {
            const float v = s_14 - 0.15f * inv;
            if (v > 0.0f)
            {
                hudWrF(rdram, o + 0x14u, v);
                rdram[o + 0x20u] = s_20;
            }
        }
        // The pulse is a second copy of the text (scale +0x1C, opacity +0x18). The divided steps can end just below zero,
        // and a negative opacity wraps to an opaque, 1.5x text on top of the real one.
        if (shkRdF(rdram, o + 0x18u) < 0.0f)
            hudWrF(rdram, o + 0x18u, 0.0f);
        if (!step)
        {
            std::memcpy(rdram + o + 0x22u, &s_22, 2);
            int16_t n24;
            std::memcpy(&n24, rdram + o + 0x24u, 2);
            if (n24 == s_24 + 1 || (n24 == 0 && s_24 > 0))
            {
                std::memcpy(rdram + o + 0x24u, &s_24, 2);
                rdram[o + 0x26u] = s_26;
            }
        }
    }

    // Garras em volta dos itens (painel de itens 0x727ce0, desenhadas por 0x3848c0 com o angulo do sub-objeto
    // *(painel+0xC)): +0xC += 2pi * velocidade(+0x10) / 360 e +0x14 += 2pi * (+0x18) / 360 por quadro. Avanco / k.
    void btlItemPanelHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_sub = 0;
        static float s_a[2];
        if (ctx->pc == 0x00727CE0u)
        {
            s_sub = 0u;
            if (const uint32_t o = hudObj(ctx))
            {
                uint32_t sub;
                std::memcpy(&sub, rdram + o + 0xCu, 4);
                sub &= 0x01FFFFFFu;
                if (sub >= 0x00100000u && sub < 0x01FFFF00u)
                {
                    s_sub = sub;
                    s_a[0] = shkRdF(rdram, sub + 0xCu);
                    s_a[1] = shkRdF(rdram, sub + 0x14u);
                }
            }
        }
        ps2ovl_BTL::FUN_00727ce0_0x727ce0(rdram, ctx, runtime);
        if (!s_sub || g_ps2GuestUnwinding)
            return;
        const float inv = 1.0f / static_cast<float>(1 << g_un5FpsShift);
        static const uint32_t kOff[2] = {0xCu, 0x14u};
        for (int i = 0; i < 2; ++i)
        {
            float d = shkRdF(rdram, s_sub + kOff[i]) - s_a[i];
            if (d > kHudPi)
                d -= 2.0f * kHudPi;
            else if (d < -kHudPi)
                d += 2.0f * kHudPi;
            if (d == 0.0f || !std::isfinite(d))
                continue;
            float v = s_a[i] + d * inv;
            if (v > kHudPi)
                v -= 2.0f * kHudPi;
            else if (v < -kHudPi)
                v += 2.0f * kHudPi;
            hudWrF(rdram, s_sub + kOff[i], v);
        }
        s_sub = 0u;
    }

    void applyUn5BtlHud(PS2Runtime &)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        if (const char *e = std::getenv("PS2_UN5_FPS_BTLHUD"); e && e[0] == '0')
            return;
        if (!ps2_game_overrides::replaceOverlayFunction("BTL", 0x007314E0u, &btlGearHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x7314e0 no overlay BTL\n");
        if (!ps2_game_overrides::replaceOverlayFunction("BTL", 0x00732A90u, &btlSupportIconHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x732a90 no overlay BTL\n");
        if (!ps2_game_overrides::replaceOverlayFunction("BTL", 0x006C82C0u, &btlCommandHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x6c82c0 no overlay BTL\n");
        if (!ps2_game_overrides::replaceOverlayFunction("BTL", 0x00727CE0u, &btlItemPanelHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x727ce0 no overlay BTL\n");
        if (!ps2_game_overrides::replaceOverlayFunction("BTL", 0x00734190u, &btlChakraHook))
            std::fprintf(stderr, "[UN5 fps] sem 0x734190 no overlay BTL\n");
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 btl hud", "SLES_556.05", 0x00100008u, 0u, applyUn5BtlHud);

// [diag] PS2_UN5_PREPLOG=1: preparacao do Ultimate Jutsu (triangulo). Registra, por personagem, as mudancas de nivel +0x80
// / janela +0x82 / custo +0x7C no update 0x254c70 e quem desfaz a preparacao (0x22d8a0, com o ra).
namespace
{
    PS2Runtime::RecompiledFunction g_prepOrigUpd = nullptr, g_prepOrigEnd = nullptr;
    long long prepMs()
    {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }
    void prepUpdHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == 0x00254C70u)
        {
            const uint32_t c = getRegU32(ctx, 4) & 0x01FFFFFFu;
            if (c >= 0x00100000u && c < 0x01FFF000u)
            {
                static int16_t s_lv[2] = {0, 0}, s_w[2] = {0, 0};
                static uint32_t s_n[2] = {0, 0};
                const int side = rdram[c + 0x60u] & 1;
                int16_t lv, w, mt, mi;
                std::memcpy(&lv, rdram + c + 0x80u, 2);
                std::memcpy(&w, rdram + c + 0x82u, 2);
                std::memcpy(&mt, rdram + c + 0x18Eu, 2);
                std::memcpy(&mi, rdram + c + 0x190u, 2);
                ++s_n[side];
                if (lv != s_lv[side] || (w != s_w[side] && (w == 0 || s_w[side] == 0 || w > s_w[side])))
                    std::fprintf(stderr, "[prep] t=%lld n=%u sh=%d side=%d lv %d->%d win %d->%d cost=%.2f mv=%d/%d\n", prepMs(),
                                 s_n[side], g_un5FpsShift, side, s_lv[side], lv, s_w[side], w, shkRdF(rdram, c + 0x7Cu), mt, mi);
                s_lv[side] = lv;
                s_w[side] = w;
            }
        }
        g_prepOrigUpd(rdram, ctx, runtime);
    }
    void prepEndHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == 0x0022D8A0u)
        {
            const uint32_t c = getRegU32(ctx, 4) & 0x01FFFFFFu;
            if (c >= 0x00100000u && c < 0x01FFF000u)
            {
                int16_t lv, w, mt, mi;
                std::memcpy(&lv, rdram + c + 0x80u, 2);
                std::memcpy(&w, rdram + c + 0x82u, 2);
                std::memcpy(&mt, rdram + c + 0x18Eu, 2);
                std::memcpy(&mi, rdram + c + 0x190u, 2);
                if (lv || w)
                    std::fprintf(stderr, "[prep] t=%lld END ra=%08x a1=%u side=%d lv=%d win=%d cost=%.2f mv=%d/%d\n", prepMs(),
                                 getRegU32(ctx, 31), getRegU32(ctx, 5), rdram[c + 0x60u] & 1, lv, w, shkRdF(rdram, c + 0x7Cu), mt, mi);
            }
        }
        g_prepOrigEnd(rdram, ctx, runtime);
    }
    void applyUn5PrepLog(PS2Runtime &runtime)
    {
        if (const char *e = std::getenv("PS2_UN5_PREPLOG"); !e || e[0] != '1')
            return;
        g_prepOrigUpd = runtime.lookupFunction(0x00254C70u);
        g_prepOrigEnd = runtime.lookupFunction(0x0022D8A0u);
        if (g_prepOrigUpd)
            runtime.replaceFunction(0x00254C70u, &prepUpdHook);
        if (g_prepOrigEnd)
            runtime.replaceFunction(0x0022D8A0u, &prepEndHook);
        std::fprintf(stderr, "[prep] log ligado (%d %d)\n", g_prepOrigUpd != nullptr, g_prepOrigEnd != nullptr);
    }
}
PS2_REGISTER_GAME_OVERRIDE("UN5 prep log", "SLES_556.05", 0x00100008u, 0u, applyUn5PrepLog);
