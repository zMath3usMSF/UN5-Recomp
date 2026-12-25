// Overrides especificos do Naruto Shippuden: Ultimate Ninja 5 (SLES_556.05).
// Ficam aqui (e nao no TOML) para nao mudar os headers do PCH e evitar rebuild completo.
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Definido no MPEG.cpp: relogio do audio do PSS em us (-1 = sem audio).
extern std::atomic<int64_t> g_un5MpegAudioClockUs;
extern std::atomic<uint32_t> g_un5GetPicCalls;
extern std::atomic<uint32_t> g_un5GetPicAudioWaits;
extern std::atomic<int64_t> g_un5GetPicFrontMs;
extern std::atomic<int64_t> g_un5GetPicAudioMs;
extern std::atomic<uint32_t> g_un5GetPicQueued;
extern std::atomic<uint32_t> g_un5MpegSyncDropped;

void ps2SetVideoModePal(bool pal); // EeScheduler.cpp
void ps2NoteGameFrame();            // ps2_runtime.cpp (FPS do contador na tela)
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey);
#pragma comment(lib, "user32.lib")
extern void (*g_un5DiagLog)(const char *line); // MPEG.cpp
extern std::atomic<uint32_t> g_ps2VBlankPeriodUs; // EeScheduler.cpp
extern std::atomic<bool> g_ps2Widescreen;     // ps2_runtime.cpp (F1 > Video)
uint32_t g_un5ScreenObj = 0;                 // objeto de tela registrado pelo setter 0x10eed0 (patch em un5_fps.cpppatch)
int un5WideOn() { return g_ps2Widescreen.load(std::memory_order_relaxed) ? 1 : 0; } // patches de widescreen (un5_fps.cpppatch)
// Matriz de tela da camera (cam+0x100, montada em 0x10dd00; icones/barras sobre objetos 3D via 0x10e480/0x3837b0):
// escala Y (+0xd4 do temporario, gravada em 0x10e0a0) e centro Y (+0x34, gravado em 0x10e120) no widescreen.
// PS2_UN5_ICONSY / PS2_UN5_ICONCY trocam os fatores para teste; PS2_UN5_ICONLOG=1 loga as matrizes (stderr).
namespace
{
    PS2Runtime *g_un5IconRt = nullptr; // applyUn5Overrides: para escrever no scratchpad (o s0 de 0x10dd00 e 0x70000000+)
    void un5IconStore(uint8_t *rdram, uint32_t addr, float v)
    {
        if ((addr & 0xF0000000u) == 0x70000000u)
        {
            if (g_un5IconRt)
                std::memcpy(g_un5IconRt->memory().getScratchpad() + (addr & 0x3FFCu), &v, 4);
        }
        else
            std::memcpy(rdram + (addr & PS2_RAM_MASK), &v, 4);
    }
    float un5EnvF(const char *name, float def)
    {
        const char *v = std::getenv(name);
        return (v && *v) ? (float)std::atof(v) : def;
    }
}
void un5WideIconScaleY(uint8_t *rdram, R5900Context *ctx)
{
    if (!un5WideOn())
        return;
    static const float k = un5EnvF("PS2_UN5_ICONSY", 512.0f / 688.0f);
    float v = ctx->f[0] * k;
    un5IconStore(rdram, GPR_U32(ctx, 16) + 0xD4u, v);
}
void un5WideIconCenterY(uint8_t *rdram, R5900Context *ctx)
{
    if (!un5WideOn())
        return;
    static const float k = un5EnvF("PS2_UN5_ICONCY", 1.0f); // multiplica o centro Y (0x290/2)
    float v = ctx->f[0] * k;
    un5IconStore(rdram, GPR_U32(ctx, 16) + 0x34u, v);
}
void un5WideIconDiag(const uint8_t *rdram, R5900Context *ctx)
{
    static const bool on = std::getenv("PS2_UN5_ICONLOG") != nullptr;
    static unsigned n = 0;
    if (!on || (n++ % 120u) != 0u)
        return;
    uint32_t obj;
    std::memcpy(&obj, rdram + ((GPR_U32(ctx, 29) + 0x60u) & PS2_RAM_MASK), 4);
    uint32_t disp;
    std::memcpy(&disp, rdram + ((GPR_U32(ctx, 28) - 0x3F4u) & PS2_RAM_MASK), 4);
    uint16_t dw, dh;
    float d10, f[16];
    std::memcpy(&dw, rdram + ((disp + 8u) & PS2_RAM_MASK), 2);
    std::memcpy(&dh, rdram + ((disp + 10u) & PS2_RAM_MASK), 2);
    std::memcpy(&d10, rdram + ((disp + 0x10u) & PS2_RAM_MASK), 4);
    std::fprintf(stderr, "[UN5 icon] cam=0x%x wide=%d disp w=%u h=%u +10=%g", obj, un5WideOn(), dw, dh, d10);
    const uint32_t offs[] = {0x268u, 0x26cu, 0x270u, 0x274u, 0x278u, 0x284u, 0x288u, 0x28cu, 0x290u, 0x294u, 0x298u, 0x29cu, 0x2a0u};
    for (uint32_t o : offs)
    {
        float v;
        std::memcpy(&v, rdram + ((obj + o) & PS2_RAM_MASK), 4);
        std::fprintf(stderr, " +%x=%g", o, v);
    }
    for (uint32_t m : {0x40u, 0xc0u, 0x100u, 0x180u})
    {
        std::memcpy(f, rdram + ((obj + m) & PS2_RAM_MASK), 64);
        std::fprintf(stderr, "\n  M%x:", m);
        for (int i = 0; i < 16; ++i)
            std::fprintf(stderr, " %g", f[i]);
    }
    std::fprintf(stderr, "\n");
}
extern std::atomic<int> g_ps2DrawDist;       // ps2_runtime.cpp (F1 > Game)
// draw distance do RPG (un5_fps.cpppatch): os bits do float base * multiplicador
uint32_t un5DrawDistBits(float base)
{
    const float v = base * (float)g_ps2DrawDist.load(std::memory_order_relaxed);
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}
// Cheats (F1 > Game), dos .pnach NoExtraHit / NoJankenpon / NoLinkedCharacter do UN5 Modding Workshop. As trocas de
// instrucao ficam no modulo PNACH_CHEATS (tools/overlays/un5_cheats.cpppatch, lidas por estas funcoes a cada execucao);
// as escritas de dados do "sem suporte" ficam em un5CheatsVsync, abaixo.
extern std::atomic<bool> g_ps2NoExtraHit, g_ps2NoJankenpon, g_ps2NoSupport; // ps2_runtime.cpp
int un5CheatNoExtraHit() { return g_ps2NoExtraHit.load(std::memory_order_relaxed) ? 1 : 0; }
int un5CheatNoJankenpon() { return g_ps2NoJankenpon.load(std::memory_order_relaxed) ? 1 : 0; }
int un5CheatNoSupport() { return g_ps2NoSupport.load(std::memory_order_relaxed) ? 1 : 0; }
// c.lt.s do EE (usado pelos patches de tools/overlays/un5_fixes.cpppatch): comparacao numerica sem NaN. No EE o expoente 255 e
// um numero grande (+-2^128..2^129) e o expoente 0 vale zero; o "<" do host da falso com esses operandos.
int un5Ps2FLt(float a, float b)
{
    auto key = [](float f) -> int64_t
    {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        if ((u & 0x7F800000u) == 0u)
            u &= 0x80000000u; // desnormal = zero
        const int64_t mag = static_cast<int64_t>(u & 0x7FFFFFFFu);
        return (u & 0x80000000u) ? -mag : mag;
    };
    return key(a) < key(b) ? 1 : 0;
}

namespace
{
    // NoLinkedCharacter: 0x25 no byte 0x5DD731 (ELF), uma entrada nova "%__" na tabela de 3 bytes do BTL em 0x8E9510
    // (0x8E9576 = entrada 0x22, os limites 0x22/0x24 viram 0x26 no cpppatch) e 0x25 no ultimo byte das 62 entradas
    // de 8 bytes em 0x8E9300. Ligado: a cada vsync, como o patch=1 do PCSX2 (o BTL e recarregado a cada luta).
    // Desligado depois de ligado: volta os bytes originais (0 no ELF e no BTL.BIN) uma vez.
    bool un5BtlLoaded(const uint8_t *rdram)
    {
        uint32_t h[2];
        std::memcpy(h, rdram + 0x6C6D00u, sizeof(h));
        return h[0] == 0x336F574Du && h[1] == 1u; // 'MWo3', overlay 1 = BTL
    }

    void un5NoSupportWrite(uint8_t *rdram, bool on)
    {
        rdram[0x5DD731u] = on ? 0x25u : 0u;
        if (!un5BtlLoaded(rdram))
            return;
        const uint32_t entry = on ? 0x005F5F25u : 0u;
        std::memcpy(rdram + 0x8E9576u, &entry, 4);
        for (uint32_t a = 0x8E9307u; a <= 0x8E94EFu; a += 8u)
            rdram[a] = on ? 0x25u : 0u;
    }

    bool g_un5NoSupportApplied = false;
    void un5CheatsVsync(PS2Runtime &, uint8_t *rdram, uint64_t)
    {
        if (un5CheatNoSupport())
        {
            un5NoSupportWrite(rdram, true);
            g_un5NoSupportApplied = true;
        }
        else if (g_un5NoSupportApplied)
        {
            un5NoSupportWrite(rdram, false);
            g_un5NoSupportApplied = false;
        }
    }
}
// barra de vida do bandido (0x73f7c0, un5_fps.cpppatch): 1 = longe demais para mostrar. Mesma conta do desenho do
// bandido (0x73e860): distancia de bandido+0x10 ate o ponto em 0x85F790, limite original 5000 (sem o draw distance).
int un5BanditBarFar(const uint8_t *rdram, uint32_t bandit)
{
    float d2 = 0.0f;
    for (uint32_t i = 0; i < 3; ++i)
    {
        float a, b;
        std::memcpy(&a, rdram + ((bandit + 0x10u + i * 4u) & PS2_RAM_MASK), 4);
        std::memcpy(&b, rdram + ((0x85F790u + i * 4u) & PS2_RAM_MASK), 4);
        d2 += (a - b) * (a - b);
    }
    return d2 > 5000.0f * 5000.0f;
}
float g_un5AdvBandX = -224.0f;               // widescreen do ADV: x das faixas das janelas (o f28 do mod; un5_fps.cpppatch)

// Widescreen em tempo real: Cam_ScreenSetup (0x10eee0) monta a matriz 2D da tela (obj+0x1c0) so quando a tela e criada,
// com a escala X 0.75 (0x10ee48) e o deslocamento 672 (0x10f08c) do widescreen. Cada chamada fica guardada (objeto,
// argumentos e um hash da matriz); quando o widescreen muda, o flip refaz as que ainda tem a mesma matriz.
namespace
{
    // PS2_UN5_DIAG=1: liga os hooks de diagnostico antigos (logs de sprite/camera/angulos/animacao) em applyUn5Overrides.
    const bool g_un5Diag = [] { const char *e = std::getenv("PS2_UN5_DIAG"); return e && e[0] == '1'; }();

    struct Un5ScreenSetup
    {
        uint32_t obj;
        float args[7]; // f12..f18
        bool hudScale; // veio de 0x10eea0 (o f12 e o 0.75/1.0 do widescreen)
        uint32_t hash;
    };
    Un5ScreenSetup g_un5ScreenSetups[64];
    unsigned g_un5ScreenSetupCount = 0u;
    Un5ScreenSetup g_un5ScreenSetupPending{};

    uint32_t un5ScreenMatrixHash(const uint8_t *rdram, uint32_t obj)
    {
        uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < 0x40u; ++i)
            h = (h ^ rdram[(obj + 0x1C0u + i) & PS2_RAM_MASK]) * 16777619u;
        return h;
    }
}

void un5WideScreenSetupBegin(R5900Context *ctx)
{
    Un5ScreenSetup &p = g_un5ScreenSetupPending;
    p.obj = getRegU32(ctx, 4);
    for (int i = 0; i < 7; ++i)
        p.args[i] = ctx->f[12 + i];
    p.hudScale = getRegU32(ctx, 31) == 0x0010EEBCu;
}

void un5WideScreenSetupEnd(const uint8_t *rdram)
{
    Un5ScreenSetup p = g_un5ScreenSetupPending;
    if (p.obj == 0u)
        return;
    p.hash = un5ScreenMatrixHash(rdram, p.obj);
    unsigned i = 0u;
    while (i < g_un5ScreenSetupCount && g_un5ScreenSetups[i].obj != p.obj)
        ++i;
    if (i == g_un5ScreenSetupCount)
    {
        if (g_un5ScreenSetupCount == 64u) // cheio: descarta a mais antiga
        {
            std::memmove(&g_un5ScreenSetups[0], &g_un5ScreenSetups[1], sizeof(g_un5ScreenSetups[0]) * 63u);
            i = 63u;
        }
        else
            ++g_un5ScreenSetupCount;
    }
    g_un5ScreenSetups[i] = p;
}

// Escala X das cameras (obj+0x274, setter 0x10eed0) que vem do 0.75 do widescreen (0x10f5f8, via 0x10f4f0 -> 0x10f640):
// guardadas para trocar 0.75 <-> 1.0 quando o widescreen muda.
int g_un5CamWideScale = 0;                   // 1 durante a chamada 0x10f4f0 -> 0x10f640 (un5_fps.cpppatch)
unsigned g_un5WideHits[1024];                // [diag] execucoes de cada ponto do widescreen (un5_fps.cpppatch)
uint32_t g_un5WideHitAddr[1024];
// [diag] PS2_WIDE_LOG: com o widescreen ligado, grava em un5_wide_rects.txt (uma vez por chamador e valores) os sprites
// 2D largos (ccSprite::MakePacketStr 0x1d14d0: x +0x50, y +0x54, largura +0x58, altura +0x5c) e os efeitos de tela
// (0x184e60 e cia., retangulo f12..f15) que ainda chegam com largura 512: o que falta corrigir.
void un5WideDiag(uint32_t func, const uint8_t *rdram, R5900Context *ctx)
{
    static const bool on = std::getenv("PS2_WIDE_LOG") != nullptr;
    if (!on || !un5WideOn())
        return;
    float r[4];
    uint32_t caller = getRegU32(ctx, 31);
    if (func == 0x001D14D0u)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        std::memcpy(r, rdram + ((obj + 0x50u) & PS2_RAM_MASK), sizeof(r));
        if (!(r[2] >= 256.0f && r[2] <= 4096.0f))
            return;
        if (caller == 0x001D14B4u) // via MakePacket: o chamador de verdade esta no quadro dele
            caller = getRegU32(ctx, 29) ? *reinterpret_cast<const uint32_t *>(rdram + (getRegU32(ctx, 29) & PS2_RAM_MASK)) : caller;
    }
    else
    {
        for (int i = 0; i < 4; ++i)
            r[i] = ctx->f[12 + i];
        if (r[2] != 512.0f)
            return;
    }
    static std::mutex m;
    static std::vector<uint64_t> seen;
    const uint64_t key = (static_cast<uint64_t>(caller) << 32) ^ (static_cast<uint64_t>(static_cast<int32_t>(r[0])) << 16) ^ static_cast<uint64_t>(static_cast<int32_t>(r[2])) ^ func;
    std::lock_guard<std::mutex> lk(m);
    if (std::find(seen.begin(), seen.end(), key) != seen.end() || seen.size() > 4000u)
        return;
    seen.push_back(key);
    if (FILE *f = std::fopen("un5_wide_rects.txt", "a"))
    {
        std::fprintf(f, "%s 0x%06x chamador 0x%06x x=%g y=%g w=%g h=%g\n", func == 0x001D14D0u ? "sprite" : "efeito", func, caller, r[0], r[1], r[2], r[3]);
        std::fclose(f);
    }
}

// Sprites de tela cheia (x = 0, largura 512) dos menus: so durante o MakePacket viram x = -128, largura 768; os campos
// voltam logo depois, entao desligar o widescreen vale na hora (un5_fps.cpppatch: faixa de descricao 0x38ea7c).
namespace
{
    uint32_t g_un5WideSprObj = 0u;
    float g_un5WideSprSave[3];
}

void un5WideSpriteFull(uint8_t *rdram, uint32_t obj)
{
    g_un5WideSprObj = 0u;
    if (!un5WideOn() || obj == 0u)
        return;
    uint8_t *p = rdram + ((obj + 0x50u) & PS2_RAM_MASK);
    float r[3];
    std::memcpy(r, p, sizeof(r)); // x, y, largura
    if (std::fabs(r[0]) > 0.5f || r[2] != 512.0f)
        return;
    std::memcpy(g_un5WideSprSave, r, sizeof(r));
    const float x = -128.0f, w = 768.0f;
    std::memcpy(p, &x, sizeof(x));
    std::memcpy(p + 8, &w, sizeof(w));
    g_un5WideSprObj = obj;
}

void un5WideSpriteRestore(uint8_t *rdram)
{
    if (g_un5WideSprObj == 0u)
        return;
    std::memcpy(rdram + ((g_un5WideSprObj + 0x50u) & PS2_RAM_MASK), g_un5WideSprSave, sizeof(g_un5WideSprSave));
    g_un5WideSprObj = 0u;
}

// Fundo dos icones da selecao de personagem: a mesma conta do init 0x5e6160 (com as constantes do mod no widescreen),
// refeita quando os paineis sao criados (0x3c6e04) para seguir o widescreen em tempo real.
void un5WideCharselPanels(uint8_t *rdram)
{
    const bool wide = un5WideOn() != 0;
    int16_t s[2];
    std::memcpy(s, rdram + 0x5BA234u, sizeof(s));
    const float w = (216.0f + static_cast<float>(s[0] * 2) - 40.0f) + (wide ? 121.0f : 20.0f);
    const float h = (80.0f + static_cast<float>(s[1] * 2) - 12.0f) - 34.0f;
    const float half = w / 2.0f;
    std::memcpy(rdram + 0x5DD558u, &w, sizeof(w));
    std::memcpy(rdram + 0x5DD560u, &h, sizeof(h));
    const int16_t wi = static_cast<int16_t>(static_cast<int32_t>(w)), hi = static_cast<int16_t>(static_cast<int32_t>(h));
    const int16_t x0 = static_cast<int16_t>(static_cast<int32_t>((wide ? 76.0f : 126.0f) - half));
    const int16_t x1 = static_cast<int16_t>(static_cast<int32_t>((wide ? 438.0f : 386.0f) - half));
    std::memcpy(rdram + 0x5BA252u, &x0, 2);
    std::memcpy(rdram + 0x5BA256u, &wi, 2);
    std::memcpy(rdram + 0x5BA258u, &hi, 2);
    std::memcpy(rdram + 0x5BA25Cu, &x1, 2);
    std::memcpy(rdram + 0x5BA260u, &wi, 2);
    std::memcpy(rdram + 0x5BA262u, &hi, 2);
}

namespace
{
    uint32_t g_un5WideCams[32];
    unsigned g_un5WideCamCount = 0u;
}

void un5WideCamScaleSet(uint32_t obj)
{
    if (!g_un5CamWideScale || obj == 0u)
        return;
    for (unsigned i = 0; i < g_un5WideCamCount; ++i)
        if (g_un5WideCams[i] == obj)
            return;
    if (g_un5WideCamCount == 32u)
    {
        std::memmove(&g_un5WideCams[0], &g_un5WideCams[1], sizeof(g_un5WideCams[0]) * 31u);
        g_un5WideCamCount = 31u;
    }
    g_un5WideCams[g_un5WideCamCount++] = obj;
}

// Extra Hit (0x334b80): 0x10e670 refaz a camera principal da luta em 4:3. No widescreen a camera (0x2B0 bytes, o
// tamanho alocado por 0x10a360) e guardada antes da chamada e restaurada depois; o fim tambem roda na retomada depois
// de uma preempcao dentro de 0x10e670 (label 0x334c9c), entao o pendente fica guardado ate la.
namespace
{
    uint32_t g_un5WideKeepCam = 0u;
    uint8_t g_un5WideKeepBuf[0x2B0];
}

void un5WideCamKeepBegin(const uint8_t *rdram, uint32_t cam)
{
    g_un5WideKeepCam = 0u;
    if (!un5WideOn() || cam == 0u || (cam & PS2_RAM_MASK) + sizeof(g_un5WideKeepBuf) > PS2_RAM_SIZE)
        return;
    std::memcpy(g_un5WideKeepBuf, rdram + (cam & PS2_RAM_MASK), sizeof(g_un5WideKeepBuf));
    g_un5WideKeepCam = cam;
}

void un5WideCamKeepEnd(uint8_t *rdram)
{
    if (g_un5WideKeepCam == 0u)
        return;
    uint8_t *p = rdram + (g_un5WideKeepCam & PS2_RAM_MASK);
    static int logged = 0;
    if (logged < 4) // [diag] o que 0x10e670 mudou na camera
    {
        ++logged;
        std::string s;
        for (uint32_t o = 0; o < sizeof(g_un5WideKeepBuf); o += 4)
            if (std::memcmp(p + o, g_un5WideKeepBuf + o, 4) != 0)
            {
                char b[32];
                std::snprintf(b, sizeof(b), " +%x", o);
                s += b;
            }
        std::fprintf(stderr, "[UN5 wide] Extra Hit: camera 0x%x restaurada, campos:%s\n", g_un5WideKeepCam, s.c_str());
    }
    std::memcpy(p, g_un5WideKeepBuf, sizeof(g_un5WideKeepBuf));
    g_un5WideKeepCam = 0u;
}

namespace
{
    void un5WideRefreshCams(uint8_t *rdram, bool wide)
    {
        const float from = wide ? 1.0f : 0.75f, to = wide ? 0.75f : 1.0f;
        for (unsigned i = 0; i < g_un5WideCamCount; ++i)
        {
            uint8_t *p = rdram + ((g_un5WideCams[i] + 0x274u) & PS2_RAM_MASK);
            float v;
            std::memcpy(&v, p, sizeof(v));
            if (v == from) // senao o objeto ja nao e a camera (ou o jogo trocou a escala)
                std::memcpy(p, &to, sizeof(to));
        }
    }

    // [diag] PS2_WIDE_LOG: a cada troca do widescreen, quantas vezes cada ponto rodou desde a troca anterior
    // (un5_wide_hits.txt na pasta do jogo). Ponto que so roda na criacao de algo nao muda em tempo real.
    void un5WideDumpHits(unsigned flips, bool wide)
    {
        static const bool on = std::getenv("PS2_WIDE_LOG") != nullptr;
        if (!on)
            return;
        if (FILE *f = std::fopen("un5_wide_hits.txt", "a"))
        {
            std::fprintf(f, "== troca para %s, %u flips desde a anterior\n", wide ? "ligado" : "desligado", flips);
            for (unsigned i = 0; i < 1024u; ++i)
                if (g_un5WideHits[i])
                {
                    const uint32_t a = g_un5WideHitAddr[i];
                    std::fprintf(f, "%u %s:0x%x %u\n", i, (a >> 28) == 1u ? "BTL" : (a >> 28) == 2u ? "ADV" : (a >> 28) == 3u ? "ETC" : "ELF", a & 0x0FFFFFFFu, g_un5WideHits[i]);
                }
            std::fclose(f);
        }
        std::memset(g_un5WideHits, 0, sizeof(g_un5WideHits));
    }

    void un5WideRefreshScreens(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, bool wide)
    {
        un5WideRefreshCams(rdram, wide);
        if (!runtime->hasFunction(0x0010EEE0u))
            return;
        unsigned redone = 0u;
        const unsigned n = g_un5ScreenSetupCount;
        for (unsigned i = 0; i < n; ++i)
        {
            const Un5ScreenSetup e = g_un5ScreenSetups[i];
            if (un5ScreenMatrixHash(rdram, e.obj) != e.hash)
                continue; // objeto liberado ou matriz refeita pelo jogo
            R5900Context c = *ctx;
            SET_GPR_U32(&c, 4, e.obj);
            for (int k = 0; k < 7; ++k)
                c.f[12 + k] = e.args[k];
            if (e.hudScale)
                c.f[12] = wide ? 0.75f : 1.0f;
            SET_GPR_U32(&c, 29, (getRegU32(ctx, 29) - 0x1000u) & ~0xFu);
            SET_GPR_U32(&c, 31, 0x0010EEBCu); // como se viesse de 0x10eea0 (mantem o hudScale no registro novo)
            if (!e.hudScale)
                SET_GPR_U32(&c, 31, 0u);
            c.pc = 0x0010EEE0u;
            for (uint32_t steps = 0u; c.pc != 0u && c.pc != 0x0010EEBCu && steps < 100000u; ++steps)
            {
                if (!runtime->hasFunction(c.pc))
                    break;
                runtime->lookupFunction(c.pc)(rdram, &c, runtime);
            }
            ++redone;
        }
        std::fprintf(stderr, "[UN5 wide] widescreen %s: %u de %u telas refeitas\n", wide ? "ligado" : "desligado", redone, n);
    }
}

namespace
{
    PS2Runtime::RecompiledFunction g_origRfmaiError = nullptr;

    std::string guestString(const uint8_t *rdram, uint32_t address)
    {
        std::string text;
        if (address == 0u)
            return "(null)";
        for (uint32_t i = 0; i < 256u; ++i)
        {
            const char c = static_cast<char>(rdram[(address + i) & PS2_RAM_MASK]);
            if (c == '\0')
                break;
            text.push_back(c);
        }
        return text;
    }

    // RFMAI_Error(file, line, funcName, arg, errCode): erro interno do ROFS da CRI (leitor do DATA.CVM).
    // So registra no log e chama a funcao original.
    void loggedRfmaiError(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::fprintf(stderr, "[UN5 ROFS erro] %s:%u em %s arg=0x%x codigo=%d ra=0x%x\n",
                     guestString(rdram, getRegU32(ctx, 4)).c_str(),
                     getRegU32(ctx, 5),
                     guestString(rdram, getRegU32(ctx, 6)).c_str(),
                     getRegU32(ctx, 7),
                     static_cast<int32_t>(getRegU32(ctx, 8)),
                     getRegU32(ctx, 31));
        if (g_origRfmaiError)
            g_origRfmaiError(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction g_origSrdReqRdDvd = nullptr;
    uint32_t g_reqRing[8][3] = {};
    uint32_t g_reqRingPos = 0;

    // SRD_ReqRdDvd(srd, lsn, nsct, buf, ...): pede leitura ao leitor de DVD da CRI.
    // Retorna 0 quando o objeto SRD ainda esta ocupado (estado 1 ou 2). Loga essas recusas.
    void loggedSrdReqRdDvd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t srd = getRegU32(ctx, 4);
        const uint32_t lsn = getRegU32(ctx, 5);
        const uint32_t nsct = getRegU32(ctx, 6);
        const int stateBefore = static_cast<int8_t>(rdram[(srd + 2u) & PS2_RAM_MASK]);
        const uint32_t ra = getRegU32(ctx, 31);
        g_reqRing[g_reqRingPos & 7u][0] = lsn;
        g_reqRing[g_reqRingPos & 7u][1] = nsct;
        g_reqRing[g_reqRingPos & 7u][2] = getRegU32(ctx, 7);
        ++g_reqRingPos;
        g_origSrdReqRdDvd(rdram, ctx, runtime);
        static uint32_t logged = 0;
        if (getRegU32(ctx, 2) == 0u && logged < 64u)
        {
            ++logged;
            std::fprintf(stderr, "[UN5 SRD] ReqRdDvd RECUSADO srd=0x%x estado=%d lsn=0x%x nsct=%u ra=0x%x global_busy=%u\n",
                         srd, stateBefore, lsn, nsct, ra,
                         rdram[0x003FD624u & PS2_RAM_MASK] | (rdram[0x003FD625u & PS2_RAM_MASK] << 8));
        }
    }

    // SRD_Create/SRD_Destroy: o leitor de DVD da CRI tem UM objeto global (0x3fd5e8).
    // Se alguem cria e nunca destroi, todo pedido seguinte falha (RFHN_ReqRdG -204).
    PS2Runtime::RecompiledFunction g_origSrdCreate = nullptr;
    PS2Runtime::RecompiledFunction g_origSrdDestroy = nullptr;
    uint32_t g_lastSrdCreatorRa = 0;
    uint32_t g_lastSrdCreatorRa2 = 0;

    // Contadores: quem deveria "fechar" a leitura terminada (estado 3) e chamar SRD_Destroy.
    PS2Runtime::RecompiledFunction g_origDvCiExecServer = nullptr;
    PS2Runtime::RecompiledFunction g_origSrdExecServer = nullptr;
    uint32_t g_dvCiExecServerCalls = 0;
    uint32_t g_srdExecServerCalls = 0;
    uint32_t guestU32(const uint8_t *rdram, uint32_t address)
    {
        return *reinterpret_cast<const uint32_t *>(rdram + (address & PS2_RAM_MASK));
    }

    // Atencao: funcao recompilada pode "pausar" no meio (checkpoint do scheduler) e retornar antes
    // de terminar; depois ela e retomada direto pelo pc. Por isso so logo coisas na ENTRADA.
    PS2Runtime::RecompiledFunction g_origDvCiExecHndl = nullptr;
    uint32_t g_execServerResumes = 0;
    uint32_t g_execServerLockedAtEntry = 0;
    uint32_t g_execHndlCalls = 0;
    uint32_t g_execHndlStuckCalls = 0;
    int g_execHndlMaxIndex = -1;
    uint32_t g_execHndlPerIndex[40] = {};
    uint32_t g_execHndlDonePerIndex[40] = {};
    uint32_t g_execHndlLastSrd[40] = {};

    void loggedDvCiExecHndl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t h = getRegU32(ctx, 4);
        if (ctx->pc == 0x00142F78u)
        {
            ++g_execHndlCalls;
            if (h >= 0x003FEB30u && h < 0x003FEB30u + 40u * 0x48u)
            {
                const int idx = static_cast<int>((h - 0x003FEB30u) / 0x48u);
                if (idx > g_execHndlMaxIndex)
                    g_execHndlMaxIndex = idx;
                ++g_execHndlPerIndex[idx];
                g_execHndlLastSrd[idx] = guestU32(rdram, h + 0x1Cu);
                const uint32_t srdNow = g_execHndlLastSrd[idx];
                if (srdNow != 0u && rdram[(srdNow + 2u) & PS2_RAM_MASK] == 3u)
                    ++g_execHndlDonePerIndex[idx];
            }
            const uint32_t srd = guestU32(rdram, h + 0x1Cu);
            if (srd != 0u && rdram[(srd + 2u) & PS2_RAM_MASK] == 3u)
            {
                ++g_execHndlStuckCalls;
                static uint32_t logged = 0;
                if (logged < 8u)
                {
                    ++logged;
                    std::fprintf(stderr, "[UN5 SRD] ExecHndl entrou com leitura terminada h=0x%x estadoHandle=%d\n",
                                 h, static_cast<int8_t>(rdram[(h + 2u) & PS2_RAM_MASK]));
                }
            }
        }
        g_origDvCiExecHndl(rdram, ctx, runtime);
    }

    void countedDvCiExecServer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == 0x00143040u)
        {
            ++g_dvCiExecServerCalls;
            if (guestU32(rdram, 0x003FEAC0u) != 0u)
                ++g_execServerLockedAtEntry;
        }
        else
        {
            ++g_execServerResumes;
        }
        g_origDvCiExecServer(rdram, ctx, runtime);
    }
    void countedSrdExecServer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_srdExecServerCalls;
        g_origSrdExecServer(rdram, ctx, runtime);
    }


    // CORRECAO: no runtime o sceCdRead e instantaneo, entao a leitura do handle (ex.: RPGVOICE.AFS)
    // fica pronta (estado 3) mas o SRD so e liberado na proxima passada do dvCiExecServer.
    // Nesse intervalo o ROFS (DATA.CVM) tenta ler, o SRD_Create falha e o ROFS da erro -204.
    // Aqui fazemos o mesmo que o dvCiExecHndl faz no estado 3 (fecha a leitura e libera o SRD),
    // so que na hora, e tentamos o SRD_Create de novo.
    bool reapFinishedSrdRead(uint8_t *rdram, uint32_t obj, uint32_t &handleIndex)
    {
        if (rdram[obj & PS2_RAM_MASK] == 0u || rdram[(obj + 2u) & PS2_RAM_MASK] != 3u)
            return false;
        if (guestU32(rdram, 0x003FEAC0u) != 0u) // dvCiExecServer rodando agora: deixa com ele
            return false;
        for (uint32_t i = 0; i < 40u; ++i)
        {
            const uint32_t h = 0x003FEB30u + i * 0x48u;
            if (rdram[h & PS2_RAM_MASK] != 1u || guestU32(rdram, h + 0x1Cu) != obj ||
                rdram[(h + 2u) & PS2_RAM_MASK] != 2u)
                continue;
            auto u32 = [&](uint32_t a) -> uint32_t & { return *reinterpret_cast<uint32_t *>(rdram + (a & PS2_RAM_MASK)); };
            // dvCiExecHndl, caso estado 3 (0x142fe0)
            const uint32_t nsct = u32(h + 0x10u);
            u32(h + 0x14u) = nsct;
            u32(h + 0x0Cu) = u32(h + 0x0Cu) + nsct;
            rdram[(h + 2u) & PS2_RAM_MASK] = 1u;
            // SRD_Destroy: srd_reset_obj (memset 0x38) + contador
            std::memset(rdram + (obj & PS2_RAM_MASK), 0, 0x38u);
            u32(0x003FD64Cu) = u32(0x003FD64Cu) + 1u;
            u32(h + 0x1Cu) = 0u;
            handleIndex = i;
            return true;
        }
        return false;
    }

    void loggedSrdCreate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t sp = getRegU32(ctx, 29);
        // ra do chamador do dvCiReqRd (salvo em sp+0x20 do frame dele)
        const uint32_t ra2 = *reinterpret_cast<const uint32_t *>(rdram + ((sp + 0x20u) & PS2_RAM_MASK));
        g_origSrdCreate(rdram, ctx, runtime);
        uint32_t reapedIndex = 0;
        // ctx->pc == ra: a funcao terminou de verdade (nao pausou no meio)
        if (ctx->pc == ra && getRegU32(ctx, 2) == 0u && reapFinishedSrdRead(rdram, 0x003FD5E8u, reapedIndex))
        {
            SET_GPR_U32(ctx, 31, ra);
            ctx->pc = 0x00140A80u;
            g_origSrdCreate(rdram, ctx, runtime);
            static uint32_t reapLogged = 0;
            if (reapLogged < 16u)
            {
                ++reapLogged;
                std::fprintf(stderr, "[UN5 SRD] SRD ocupado com leitura pronta do handle[%u]: liberado e Create de novo -> %s\n",
                             reapedIndex, (ctx->pc == ra && getRegU32(ctx, 2) != 0u) ? "ok" : "falhou");
            }
        }
        static uint32_t okLogged = 0;
        static uint32_t failLogged = 0;
        const uint32_t obj = 0x003FD5E8u;
        if (getRegU32(ctx, 2) != 0u)
        {
            g_lastSrdCreatorRa = ra;
            g_lastSrdCreatorRa2 = ra2;
            if (okLogged < 24u)
            {
                ++okLogged;
                std::fprintf(stderr, "[UN5 SRD] Create ok ra=0x%x chamador=0x%x\n", ra, ra2);
            }
        }
        else if (failLogged < 32u)
        {
            ++failLogged;
            std::fprintf(stderr, "[UN5 SRD] Create FALHOU (ocupado) ra=0x%x chamador=0x%x | dono ra=0x%x chamador=0x%x usado=%d f1=%d estado=%d pend=%u lock=%u\n",
                         ra, ra2, g_lastSrdCreatorRa, g_lastSrdCreatorRa2,
                         static_cast<int8_t>(rdram[obj & PS2_RAM_MASK]),
                         static_cast<int8_t>(rdram[(obj + 1u) & PS2_RAM_MASK]),
                         static_cast<int8_t>(rdram[(obj + 2u) & PS2_RAM_MASK]),
                         *reinterpret_cast<const uint32_t *>(rdram + ((obj + 4u) & PS2_RAM_MASK)),
                         *reinterpret_cast<const uint32_t *>(rdram + (0x003FD624u & PS2_RAM_MASK)));
            // Tabela de handles do dvCi: 40 entradas de 0x48 bytes em 0x3feb30. Procura quem usa o SRD.
            std::fprintf(stderr, "[UN5 SRD]   dvCiExecServer chamadas=%u retomadas=%u lockOcupadoNaEntrada=%u lock=%u | ExecHndl chamadas=%u comLeituraTerminada=%u maiorIndice=%d | SRD_ExecServer chamadas=%u\n",
                         g_dvCiExecServerCalls, g_execServerResumes, g_execServerLockedAtEntry, guestU32(rdram, 0x003FEAC0u),
                         g_execHndlCalls, g_execHndlStuckCalls, g_execHndlMaxIndex, g_srdExecServerCalls);
            g_execHndlMaxIndex = -1;
            for (uint32_t i = 0; i < 40u; ++i)
            {
                if (g_execHndlPerIndex[i] != 0u)
                    std::fprintf(stderr, "[UN5 SRD]   ExecHndl no handle[%u]: entradas=%u comLeituraTerminada=%u srd=0x%x\n",
                                 i, g_execHndlPerIndex[i], g_execHndlDonePerIndex[i], g_execHndlLastSrd[i]);
                g_execHndlPerIndex[i] = 0u;
                g_execHndlDonePerIndex[i] = 0u;
            }
            for (uint32_t i = 0; i < 40u; ++i)
            {
                const uint32_t h = 0x003FEB30u + i * 0x48u;
                if (i == 0u && failLogged <= 2u)
                {
                    std::fprintf(stderr, "[UN5 SRD]   ultimos ReqRdDvd (total=%u):", g_reqRingPos);
                    for (uint32_t k = 0; k < 8u; ++k)
                    {
                        const uint32_t *r = g_reqRing[(g_reqRingPos + k) & 7u];
                        std::fprintf(stderr, " [lsn=0x%x n=%u buf=0x%x]", r[0], r[1], r[2]);
                    }
                    std::fprintf(stderr, "\n");
                }
                if (rdram[h & PS2_RAM_MASK] == 1u && failLogged <= 2u)
                {
                    std::fprintf(stderr, "[UN5 SRD]   dump handle[%u]:", i);
                    for (uint32_t w = 0; w < 0x48u; w += 4u)
                        std::fprintf(stderr, " %08x", guestU32(rdram, h + w));
                    std::fprintf(stderr, "\n");
                }
                if (guestU32(rdram, h + 0x1Cu) == obj || rdram[(h + 2u) & PS2_RAM_MASK] >= 2u)
                {
                    std::fprintf(stderr, "[UN5 SRD]   handle[%u]=0x%x aberto=%d estado=%d srd=0x%x\n", i, h,
                                 static_cast<int8_t>(rdram[h & PS2_RAM_MASK]),
                                 static_cast<int8_t>(rdram[(h + 2u) & PS2_RAM_MASK]),
                                 guestU32(rdram, h + 0x1Cu));
                }
            }
        }
    }

    void loggedSrdDestroy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t logged = 0;
        if (logged < 24u)
        {
            ++logged;
            std::fprintf(stderr, "[UN5 SRD] Destroy ra=0x%x estado=%d\n", getRegU32(ctx, 31),
                         static_cast<int8_t>(rdram[(getRegU32(ctx, 4) + 2u) & PS2_RAM_MASK]));
        }
        g_origSrdDestroy(rdram, ctx, runtime);
    }

    // [UN5 diag] ccSprite: FUN_001d1180 fecha o pacote do sprite (textura + estado + sprites).
    // +0x20 = quantos sprites foram adicionados; se for 0 so sai textura/estado (o que vemos no VIF1).
    PS2Runtime::RecompiledFunction g_origSpriteFlush = nullptr;
    PS2Runtime::RecompiledFunction g_origSpriteMakePacketStr = nullptr;
    PS2Runtime::RecompiledFunction g_origSpriteSetPrim = nullptr;
    unsigned long long g_spriteFlushCalls = 0, g_spriteFlushWithSprites = 0, g_spriteMakeCalls = 0, g_spriteSetPrimCalls = 0;

    void wrU32(uint8_t *rdram, uint32_t a, uint32_t v)
    {
        std::memcpy(rdram + (a & PS2_RAM_MASK), &v, 4);
    }
    uint32_t rdU32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 4);
        return v;
    }

    void loggedSpriteFlush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        const uint32_t count = rdU32(rdram, obj + 0x20u);
        ++g_spriteFlushCalls;
        if (count != 0u)
            ++g_spriteFlushWithSprites;
        if (g_spriteFlushCalls <= 30u || (g_spriteFlushCalls % 600u) == 0u)
        {
            std::fprintf(stderr, "[UN5 sprite] flush #%llu obj=0x%x ra=0x%x +0=0x%x +4=0x%x +0xc=%u sprites(+0x20)=%u buf(+0x2c)=0x%x +0xd0=0x%x | comSprites=%llu make=%llu setprim=%llu\n",
                         g_spriteFlushCalls, obj, getRegU32(ctx, 31), rdU32(rdram, obj), rdU32(rdram, obj + 4u),
                         rdU32(rdram, obj + 0xCu), count, rdU32(rdram, obj + 0x2Cu), rdU32(rdram, obj + 0xD0u),
                         g_spriteFlushWithSprites, g_spriteMakeCalls, g_spriteSetPrimCalls);
        }
        g_origSpriteFlush(rdram, ctx, runtime);
    }

    void countedSpriteMakePacketStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_spriteMakeCalls;
        const uint32_t obj = getRegU32(ctx, 4);
        const uint32_t str = getRegU32(ctx, 5);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t gp = getRegU32(ctx, 28);
        const uint32_t workBase = rdU32(rdram, rdU32(rdram, gp - 0x3F4u) + 0x1C0u);
        const uint32_t countBefore = rdU32(rdram, obj + 0x20u);
        g_origSpriteMakePacketStr(rdram, ctx, runtime);
        if (g_spriteMakeCalls <= 8u)
        {
            const bool done = (ctx->pc == ra);
            std::fprintf(stderr, "[UN5 sprite] MakePacketStr #%llu obj=0x%x str=%02x %02x %02x %02x a2=%u terminou=%d sprites %u->%u max(+0x24)=%u flags(+4)=0x%x\n",
                         g_spriteMakeCalls, obj, rdram[str & PS2_RAM_MASK], rdram[(str + 1u) & PS2_RAM_MASK],
                         rdram[(str + 2u) & PS2_RAM_MASK], rdram[(str + 3u) & PS2_RAM_MASK], getRegU32(ctx, 6), done ? 1 : 0,
                         countBefore, rdU32(rdram, obj + 0x20u), rdU32(rdram, obj + 0x24u), rdU32(rdram, obj + 4u));
            std::fprintf(stderr, "[UN5 sprite]   obj:");
            for (uint32_t w = 0; w < 0x80u; w += 4u)
                std::fprintf(stderr, " %08x", rdU32(rdram, obj + w));
            // A area de trabalho fica no scratchpad (0x70000000).
            const uint8_t *spr = runtime->memory().getScratchpad();
            auto workU32 = [&](uint32_t a) -> uint32_t
            {
                uint32_t v = 0;
                if ((a & 0xF0000000u) == 0x70000000u)
                    std::memcpy(&v, spr + (a & 0x3FFCu), 4);
                else
                    v = rdU32(rdram, a);
                return v;
            };
            std::fprintf(stderr, "\n[UN5 sprite]   work=0x%x +0xd0:", workBase);
            for (uint32_t w = 0xD0u; w < 0x130u; w += 4u)
                std::fprintf(stderr, " %08x", workU32(workBase + w));
            {
                // Camera usada na projecao (FUN_0010f1b0): matriz em cam+0x1c0 (4 vetores).
                uint32_t owner = rdU32(rdram, obj + 0xD0u);
                if (owner == 0u)
                    owner = rdU32(rdram, gp - 0x3FCu);
                const uint32_t cam = rdU32(rdram, owner + 0x3Cu);
                std::fprintf(stderr, "\n[UN5 sprite]   owner=0x%x cam=0x%x mat(+0x1c0):", owner, cam);
                for (uint32_t w = 0x1C0u; w < 0x210u; w += 4u)
                {
                    const uint32_t v = workU32(cam + w);
                    float f;
                    std::memcpy(&f, &v, 4);
                    std::fprintf(stderr, " %g", f);
                }
            }
            std::fprintf(stderr, "\n[UN5 sprite]   work +0x150:");
            for (uint32_t w = 0x150u; w < 0x200u; w += 4u)
                std::fprintf(stderr, " %08x", workU32(workBase + w));
            std::fprintf(stderr, "\n");
        }
    }

    void countedSpriteSetPrim(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_spriteSetPrimCalls;
        if (g_spriteSetPrimCalls <= 10u)
            std::fprintf(stderr, "[UN5 sprite] SetPrim obj=0x%x a1=%u a2=%u ra=0x%x\n", getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 31));
        g_origSpriteSetPrim(rdram, ctx, runtime);
    }

    void un5SomTxt(const char *fmt, ...);
    float guestF32Any(uint8_t *rdram, PS2Runtime *runtime, uint32_t a);

    // [UN5 3D] Contagem das chamadas de desenho de modelo (0x194390 -> 0x194530) e de quem chama.
    struct Un5CallCount
    {
        uint32_t addr;
        PS2Runtime::RecompiledFunction orig;
        uint32_t calls;
        uint32_t ras[8];
        uint32_t raCalls[8];
    };
    Un5CallCount g_un5Draw[] = {{0x00194390u, nullptr, 0u, {}, {}}, {0x00194530u, nullptr, 0u, {}, {}}};

    template <size_t N>
    void un5CountedDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        Un5CallCount &c = g_un5Draw[N];
        ++c.calls;
        const uint32_t ra = getRegU32(ctx, 31);
        for (uint32_t i = 0; i < 8u; ++i)
        {
            if (c.ras[i] == ra || c.ras[i] == 0u)
            {
                c.ras[i] = ra;
                ++c.raCalls[i];
                break;
            }
        }
        c.orig(rdram, ctx, runtime);
    }

    std::string un5DrawSummary()
    {
        std::string out;
        char buf[96];
        for (Un5CallCount &c : g_un5Draw)
        {
            std::snprintf(buf, sizeof(buf), " | 0x%x=%u", c.addr, c.calls);
            out += buf;
            for (uint32_t i = 0; i < 8u && c.ras[i]; ++i)
            {
                std::snprintf(buf, sizeof(buf), " ra%x:%u", c.ras[i], c.raCalls[i]);
                out += buf;
                c.ras[i] = 0u;
                c.raCalls[i] = 0u;
            }
            c.calls = 0u;
        }
        return out;
    }

    // [UN5 3D] Teste de visibilidade FUN_00195aa0: microprograma VU0 via VCALLMSR (CMSAR0 = t0).
    // Retorno v0 = vi1 do VU0; 0 = descartado.
    PS2Runtime::RecompiledFunction g_origVisTest = nullptr;
    uint32_t g_visCalls = 0u, g_visZero = 0u, g_visLogged = 0u;

    void loggedVisTest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t t0 = getRegU32(ctx, 8);
        const uint32_t a2 = getRegU32(ctx, 6), a3 = getRegU32(ctx, 7);
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5);
        g_origVisTest(rdram, ctx, runtime);
        const uint32_t v0 = getRegU32(ctx, 2);
        ++g_visCalls;
        if (v0 == 0u)
            ++g_visZero;
        static uint32_t s_dumps = 0u;
        if (v0 == 0u && g_visCalls > 20u && s_dumps < 3u)
        {
            ++s_dumps;
            if (s_dumps == 1u)
            {
                if (std::FILE *bf = std::fopen("un5_vu0.bin", "wb"))
                {
                    const uint8_t *code = runtime->memory().getVU0Code();
                    const uint8_t *data = runtime->memory().getVU0Data();
                    if (code)
                        std::fwrite(code, 1, PS2_VU0_CODE_SIZE, bf);
                    if (data)
                        std::fwrite(data, 1, PS2_VU0_DATA_SIZE, bf);
                    std::fclose(bf);
                }
            }
            auto vec = [&](uint32_t addr) {
                char b[160];
                std::snprintf(b, sizeof(b), "[%g %g %g %g]", guestF32Any(rdram, runtime, addr), guestF32Any(rdram, runtime, addr + 4u),
                              guestF32Any(rdram, runtime, addr + 8u), guestF32Any(rdram, runtime, addr + 12u));
                return std::string(b);
            };
            un5SomTxt("VISIB-FALHA #%u a0=0x%x a1=0x%x a2=0x%x a3=0x%x | vf13(+220)=%s vf14(+230)=%s vf15(+200)=%s vf16(+210)=%s | vf1..4(a3)=%s %s %s %s | vf18,19(a0)=%s %s | vf20(a1)=%s | vf1 depois=[%g %g %g %g] clip=0x%x mac=0x%x status=0x%x",
                      g_visCalls, a0, a1, a2, a3, vec(a2 + 0x220u).c_str(), vec(a2 + 0x230u).c_str(), vec(a2 + 0x200u).c_str(), vec(a2 + 0x210u).c_str(),
                      vec(a3).c_str(), vec(a3 + 0x10u).c_str(), vec(a3 + 0x20u).c_str(), vec(a3 + 0x30u).c_str(), vec(a0).c_str(), vec(a0 + 0x10u).c_str(), vec(a1).c_str(),
                      _mm_cvtss_f32(ctx->vu0_vf[1]), _mm_cvtss_f32(_mm_shuffle_ps(ctx->vu0_vf[1], ctx->vu0_vf[1], 0x55)),
                      _mm_cvtss_f32(_mm_shuffle_ps(ctx->vu0_vf[1], ctx->vu0_vf[1], 0xAA)), _mm_cvtss_f32(_mm_shuffle_ps(ctx->vu0_vf[1], ctx->vu0_vf[1], 0xFF)),
                      ctx->vu0_clip_flags, ctx->vu0_mac_flags, ctx->vu0_status);
        }
        if (g_visLogged < 12u || (g_visCalls % 2000u) == 0u)
        {
            ++g_visLogged;
            const uint8_t *code = runtime->memory().getVU0Code();
            uint32_t nz = 0u, w[4] = {};
            const uint32_t at = (t0 & 0x1FFu) << 3;
            if (code)
            {
                for (uint32_t i = 0; i < PS2_VU0_CODE_SIZE; i += 4u)
                    nz += (*reinterpret_cast<const uint32_t *>(code + i) != 0u) ? 1u : 0u;
                std::memcpy(w, code + at, sizeof(w));
            }
            float bb[8] = {}, m[4] = {};
            std::memcpy(bb, rdram + (a3 & 0x1FFFFF0u), sizeof(bb));
            std::memcpy(m, rdram + ((a2 + 0x200u) & 0x1FFFFF0u), sizeof(m));
            un5SomTxt("VISIB #%u t0=0x%x cmsar0=0x%x v0=%u vi1=%u zeros=%u/%u | vu0 code: %u palavras!=0, em 0x%x: %08x %08x %08x %08x | vpu_stat=0x%x tpc=0x%x | bbox=[%g %g %g %g | %g %g %g %g] mat+200=[%g %g %g %g]",
                      g_visCalls, t0, ctx->vu0_cmsar0, v0, ctx->vi[1], g_visZero, g_visCalls, nz, at, w[0], w[1], w[2], w[3],
                      ctx->vu0_vpu_stat, ctx->vu0_tpc, bb[0], bb[1], bb[2], bb[3], bb[4], bb[5], bb[6], bb[7], m[0], m[1], m[2], m[3]);
        }
    }

    // [UN5 diag] Matriz de tela da camera: FUN_0010eee0(cam, ...) monta cam+0x1c0 usando
    // sceVu0MulMatrix (0x152dd8) sobre matrizes no scratchpad. No log ela aparece zerada.
    PS2Runtime::RecompiledFunction g_origCamScreenSetup = nullptr;
    PS2Runtime::RecompiledFunction g_origVu0MulMatrix = nullptr;
    unsigned long long g_camScreenSetupCalls = 0, g_vu0MulMatrixCalls = 0;
    bool g_inCamScreenSetup = false;

    float guestF32Any(uint8_t *rdram, PS2Runtime *runtime, uint32_t a)
    {
        uint32_t v = 0;
        if ((a & 0xF0000000u) == 0x70000000u)
            std::memcpy(&v, runtime->memory().getScratchpad() + (a & 0x3FFCu), 4);
        else
            v = rdU32(rdram, a);
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }

    void printMatrix(uint8_t *rdram, PS2Runtime *runtime, const char *label, uint32_t a)
    {
        std::fprintf(stderr, " %s@0x%x=[", label, a);
        for (uint32_t i = 0; i < 16u; ++i)
            std::fprintf(stderr, "%s%g", i ? (i % 4u == 0u ? " | " : " ") : "", guestF32Any(rdram, runtime, a + i * 4u));
        std::fprintf(stderr, "]");
    }

    void loggedCamScreenSetup(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_camScreenSetupCalls;
        const uint32_t cam = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const bool log = g_camScreenSetupCalls <= 6u;
        if (log)
            std::fprintf(stderr, "[UN5 cam] setup tela #%llu cam=0x%x ra=0x%x f12..f18= %g %g %g %g %g %g %g\n",
                         g_camScreenSetupCalls, cam, ra, ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15],
                         ctx->f[16], ctx->f[17], ctx->f[18]);
        g_inCamScreenSetup = log;
        g_origCamScreenSetup(rdram, ctx, runtime);
        g_inCamScreenSetup = false;
        if (g_camScreenSetupCalls % 100u == 1u)
        {
            std::string m;
            char b[32];
            for (uint32_t i = 0; i < 16u; ++i)
            {
                std::snprintf(b, sizeof(b), "%s%g", i ? (i % 4u == 0u ? " | " : " ") : "", guestF32Any(rdram, runtime, cam + 0x1C0u + i * 4u));
                m += b;
            }
            un5SomTxt("CAMERA #%llu cam=0x%x ra=0x%x tela(+0x1c0)=[%s]", g_camScreenSetupCalls, cam, ra, m.c_str());
        }
        if (log)
        {
            std::fprintf(stderr, "[UN5 cam]   terminou=%d", ctx->pc == ra ? 1 : 0);
            printMatrix(rdram, runtime, "cam+0x1c0", cam + 0x1C0u);
            std::fprintf(stderr, "\n");
        }
    }

    // [UN5 F9] Num quadro depois do F9, grava cada sceVu0MulMatrix (ra, ponteiros, a, b, resultado).
    int g_un5CallLogFrames = 0;
    bool g_un5ForceDump = false; // dump automatico (corredor no mesmo tempo do savestate camera2)
    std::FILE *un5CallLog()
    {
        static std::FILE *f = std::fopen("un5_f9_calls.txt", "w");
        return f;
    }

    void un5CallLogMatrix(uint8_t *rdram, PS2Runtime *runtime, const char *label, uint32_t a)
    {
        std::FILE *f = un5CallLog();
        std::fprintf(f, "  %s@%x:", label, a);
        for (uint32_t i = 0; i < 16u; ++i)
            std::fprintf(f, "%s%.6g", (i % 4u) ? " " : " | ", guestF32Any(rdram, runtime, a + i * 4u));
        std::fprintf(f, "\n");
    }

    void loggedVu0MulMatrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool f9Log = g_un5CallLogFrames > 0 && un5CallLog();
        if (f9Log)
        {
            std::fprintf(un5CallLog(), "MulMatrix ra=0x%x dst=%x a1=%x a2=%x\n", getRegU32(ctx, 31), getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6));
            un5CallLogMatrix(rdram, runtime, "a1", getRegU32(ctx, 5));
            un5CallLogMatrix(rdram, runtime, "a2", getRegU32(ctx, 6));
        }
        const uint32_t f9Dst = getRegU32(ctx, 4);
        ++g_vu0MulMatrixCalls;
        const uint32_t dst = getRegU32(ctx, 4);
        const uint32_t m0 = getRegU32(ctx, 5);
        const uint32_t m1 = getRegU32(ctx, 6);
        const uint32_t ra = getRegU32(ctx, 31);
        const bool log = g_inCamScreenSetup;
        if (log)
        {
            std::fprintf(stderr, "[UN5 cam] sceVu0MulMatrix #%llu ra=0x%x", g_vu0MulMatrixCalls, ra);
            printMatrix(rdram, runtime, "a", m0);
            printMatrix(rdram, runtime, "b", m1);
            std::fprintf(stderr, "\n");
        }
        g_origVu0MulMatrix(rdram, ctx, runtime);
        if (f9Log)
            un5CallLogMatrix(rdram, runtime, "out", f9Dst);
        static uint32_t s_meshMulCalls = 0u;
        if (ra == 0x00194694u && ((++s_meshMulCalls) <= 6u || (s_meshMulCalls % 3000u) == 0u))
        {
            auto mat = [&](uint32_t addr) {
                std::string out;
                char b[64];
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    std::snprintf(b, sizeof(b), "%s%g", (i % 4u) ? " " : (i ? " | " : ""), guestF32Any(rdram, runtime, addr + i * 4u));
                    out += b;
                }
                return out;
            };
            un5SomTxt("MULMAT malha #%u dst=0x%x a=0x%x [%s] b=0x%x [%s] -> [%s]", s_meshMulCalls, dst, m0, mat(m0).c_str(), m1, mat(m1).c_str(), mat(dst).c_str());
        }
        if (log)
        {
            std::fprintf(stderr, "[UN5 cam]   terminou=%d", ctx->pc == ra ? 1 : 0);
            printMatrix(rdram, runtime, "dst", dst);
            std::fprintf(stderr, "\n");
        }
    }

    // [UN5 pad] Maquina de estados do controle do jogo. obj+0x43 = estado (0x40 = pronto, so
    // entao os botoes sao lidos), +0x42 = modo (data[1]>>4), +0x41 = flag, +0x47/+0x48 = porta/slot.
    PS2Runtime::RecompiledFunction g_origPadSetup = nullptr;
    PS2Runtime::RecompiledFunction g_origPadUpdate = nullptr;
    uint32_t g_padLogCount = 0u;

    void logPadObj(const char *tag, uint8_t *rdram, uint32_t obj, uint32_t ra, uint8_t before)
    {
        const uint8_t after = rdram[(obj + 0x43u) & PS2_RAM_MASK];
        if (g_padLogCount >= 2000u || (before == after && tag[0] == 's'))
            return;
        ++g_padLogCount;
        auto b = [&](uint32_t off) { return static_cast<unsigned>(rdram[(obj + off) & PS2_RAM_MASK]); };
        std::fprintf(stderr, "[UN5 pad] %s obj=0x%x porta=%u slot=%u estado 0x%02x->0x%02x modo(+42)=%u +41=%u data=%02x %02x %02x %02x botoes(+64)=0x%x terminou=%d\n",
                     tag, obj, b(0x47), b(0x48), before, after, b(0x42), b(0x41), b(8), b(9), b(10), b(11),
                     rdU32(rdram, obj + 0x64u), 1);
        std::string raw;
        char hx[8];
        for (uint32_t i = 0; i < 0x80u; ++i)
        {
            std::snprintf(hx, sizeof(hx), "%s%02x", (i % 16u) ? "" : " |", b(i));
            raw += hx;
        }
        un5SomTxt("PAD %s obj=0x%x ra=0x%x estado 0x%02x->0x%02x botoes(+64)=0x%x obj[0..7f]:%s", tag, obj, ra, before, after, rdU32(rdram, obj + 0x64u), raw.c_str());
        (void)ra;
    }

    void loggedPadSetup(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint8_t before = rdram[(obj + 0x43u) & PS2_RAM_MASK];
        g_origPadSetup(rdram, ctx, runtime);
        if (ctx->pc == ra)
            logPadObj("setup", rdram, obj, ra, before);
    }

    void loggedPadUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint8_t s_lastState[2] = {0xFFu, 0xFFu};
        static uint32_t s_lastButtons[2] = {0u, 0u};
        const uint32_t obj = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint8_t before = rdram[(obj + 0x43u) & PS2_RAM_MASK];
        g_origPadUpdate(rdram, ctx, runtime);
        if (ctx->pc != ra)
            return;
        const unsigned port = rdram[(obj + 0x47u) & PS2_RAM_MASK] & 1u;
        const uint8_t after = rdram[(obj + 0x43u) & PS2_RAM_MASK];
        const uint32_t buttons = rdU32(rdram, obj + 0x64u);
        if (after != s_lastState[port] || buttons != s_lastButtons[port] || before != after)
        {
            s_lastState[port] = after;
            s_lastButtons[port] = buttons;
            logPadObj("update", rdram, obj, ra, before);
        }
    }

    // [UN5 trava CRIWARE] thread 8 fica pronta com prioridade 1 em 0x15dce0 (dentro de
    // FUN_0015dc20, chamada por FUN_001021d0). Conta as chamadas e de onde vem, para ver se e
    // um laco de espera ocupada que nunca deixa as threads 6 e 7 rodarem.
    PS2Runtime::RecompiledFunction g_orig1021d0 = nullptr;
    uint64_t g_calls1021d0 = 0u;

    void counted1021d0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_calls1021d0;
        if (g_calls1021d0 <= 20u || (g_calls1021d0 % 20000u) == 0u)
        {
            std::fprintf(stderr, "[UN5 trava] FUN_001021d0 #%llu ra=0x%x a0=0x%x a1=0x%x a2=0x%x a3=0x%x t0=0x%x\n",
                         static_cast<unsigned long long>(g_calls1021d0), getRegU32(ctx, 31), getRegU32(ctx, 4),
                         getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 7), getRegU32(ctx, 8));
        }
        {
            // FUN_0015dc20 percorre a tabela em [[a0+0x40]+0x60] com contador [[a0+0x40]+0x64]
            // (no maximo 0x40 entradas). Se o contador for lixo, o laco nunca termina.
            const uint32_t obj = getRegU32(ctx, 4);
            const uint32_t t3 = rdU32(rdram, obj + 0x40u);
            std::fprintf(stderr, "[UN5 trava] obj=0x%x [+0x40]=0x%x tabela=0x%x contador=%d | obj:", obj, t3,
                         rdU32(rdram, t3 + 0x60u), static_cast<int32_t>(rdU32(rdram, t3 + 0x64u)));
            for (uint32_t w = 0; w < 0x80u; w += 4u)
                std::fprintf(stderr, " %08x", rdU32(rdram, obj + w));
            std::fprintf(stderr, " | t3:");
            for (uint32_t w = 0x40u; w < 0x80u; w += 4u)
                std::fprintf(stderr, " %08x", rdU32(rdram, t3 + w));
            std::fprintf(stderr, "\n");
        }
        g_orig1021d0(rdram, ctx, runtime);
        std::fprintf(stderr, "[UN5 trava] FUN_001021d0 #%llu voltou (pc=0x%x)\n",
                     static_cast<unsigned long long>(g_calls1021d0), ctx->pc);
    }

    // [UN5 video] Fila de quadros do video PSS: FUN_00101620 poe um quadro (conta em fila+0x1c,
    // capacidade em +0x20), FUN_001052e0 (exibicao por campo) liga a flag gp-0x3a8 e
    // FUN_00105120 (callback do pacote, chamado pelo handler DMAC do VIF1 0x108d10 via 0x108f00)
    // tira o quadro. Se a fila nao esvazia, a thread do video fica presa em 0x101c68.
    constexpr uint32_t kUn5Gp = 0x00617EF0u;
    PS2Runtime::RecompiledFunction g_origMovEnq = nullptr;
    PS2Runtime::RecompiledFunction g_origMovShow = nullptr;
    PS2Runtime::RecompiledFunction g_origMovPktCb = nullptr;
    PS2Runtime::RecompiledFunction g_origVif1Hndl = nullptr;
    PS2Runtime::RecompiledFunction g_origVif1Pkt = nullptr;
    bool g_movDiag = false;
    uint32_t g_movLogs = 0u;

    bool movLogOk() { return g_movDiag && g_movLogs < 400u && ++g_movLogs; }

    void movQueue(const char *tag, uint8_t *rdram, R5900Context *ctx)
    {
        const uint32_t q = rdU32(rdram, kUn5Gp - 0x3C8u);
        std::fprintf(stderr, "[UN5 video] %s ra=0x%x fila=0x%x cont=%d cap=%d cab=%d ativo(gp-3b0)=%u flag(gp-3a8)=%u\n",
                     tag, getRegU32(ctx, 31), q, static_cast<int32_t>(rdU32(rdram, q + 0x1Cu)),
                     static_cast<int32_t>(rdU32(rdram, q + 0x20u)), static_cast<int32_t>(rdU32(rdram, q + 0x18u)),
                     rdU32(rdram, kUn5Gp - 0x3B0u), rdU32(rdram, kUn5Gp - 0x3A8u));
    }

    std::atomic<uint32_t> g_un5MovEnqCount{0};
    std::atomic<uint32_t> g_un5MovShowCount{0};
    std::atomic<uint32_t> g_un5MovEnqTotal{0}; // nunca zera (o de cima zera a cada RITMO)
    std::atomic<uint32_t> g_un5MovPktCount{0};
    std::atomic<uint32_t> g_un5MovHeldCount{0};
    std::atomic<uint32_t> g_un5MovFullSpins{0};
    PS2Runtime::RecompiledFunction g_origMovSlot = nullptr;
    // FUN_001015b0: buffer livre da fila de tela (0 = cheia; a thread do video gira em 0x101c60).
    void countedMovSlot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_origMovSlot(rdram, ctx, runtime);
        if (getRegU32(ctx, 2) == 0u)
            g_un5MovFullSpins.fetch_add(1u, std::memory_order_relaxed);
    }

    void loggedMovEnq(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_un5MovEnqCount.fetch_add(1u, std::memory_order_relaxed);
        g_un5MovEnqTotal.fetch_add(1u, std::memory_order_relaxed);
        g_movDiag = true;
        if (movLogOk())
            movQueue("poe quadro", rdram, ctx);
        g_origMovEnq(rdram, ctx, runtime);
    }

    void loggedMovShow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool log = movLogOk();
        if (log)
            movQueue("exibe(antes)", rdram, ctx);
        // O jogo mostra cada quadro do video por 2 trocas de tela (estado 2 -> 1 -> 0, preso ao
        // campo par/impar): a 60 quadros/s isso da os 30 do PSS. Quando o jogo roda mais
        // devagar (aqui o GS em CPU deixa a ~30), isso cortava o video pela metade. Se ja
        // passaram 2+ vsyncs desde a ultima troca, pula o estado intermediario.
        {
            static uint64_t s_lastTick = 0u;
            const uint64_t tick = runtime->eeScheduler().currentVSyncTick();
            const bool slow = tick - s_lastTick >= 2u;
            s_lastTick = tick;
            const uint32_t queue = rdU32(rdram, kUn5Gp - 0x3C8u);
            if (slow && queue != 0u && rdU32(rdram, kUn5Gp - 0x3B0u) != 0u)
            {
                const uint32_t count = rdU32(rdram, queue + 0x1Cu);
                const uint32_t cap = rdU32(rdram, queue + 0x20u);
                const uint32_t w = rdU32(rdram, queue + 0x18u);
                if (count != 0u && cap != 0u && cap <= 8u)
                {
                    const uint32_t entry = queue + ((w + cap - count) % cap) * 12u;
                    uint8_t *state = &rdram[entry & PS2_RAM_MASK];
                    if (rdU32(rdram, entry) == 2u)
                        std::memcpy(state, "\x01\x00\x00\x00", 4u);
                }
            }
        }
        g_un5MovShowCount.fetch_add(1u, std::memory_order_relaxed);
        g_origMovShow(rdram, ctx, runtime);
        if (log)
            movQueue("exibe(depois)", rdram, ctx);
    }

    // No fim do PSS (filme+0x3a == 1) o jogo tira quadro da fila mesmo com so 1 nela.
    // No PS2 isso dura 1-2 quadros; aqui o runtime tem dezenas decodificados na frente,
    // entao a fila esvaziava a cada quadro e o pacote alternado mostrava um quadro velho
    // (pisca). Segura o modo de fim ate a fila ficar parada uns quadros (decoder acabou).
    bool g_movDecodeDone = false;
    PS2Runtime::RecompiledFunction g_origMpegIsEnd = nullptr;
    void un5MpegIsEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_origMpegIsEnd(rdram, ctx, runtime);
        if (getRegU32(ctx, 2) != 0u)
            g_movDecodeDone = true;
    }

    void loggedMovPktCb(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool log = movLogOk();
        if (log)
            movQueue("callback pacote(antes)", rdram, ctx);
        const uint32_t movie = rdU32(rdram, kUn5Gp - 0x3B4u);
        const uint32_t queue = rdU32(rdram, kUn5Gp - 0x3C8u);
        uint8_t *endFlag = (movie != 0u) ? &rdram[(movie + 0x3Au) & PS2_RAM_MASK] : nullptr;
        bool held = false;
        if (endFlag && *endFlag == 0u)
            g_movDecodeDone = false; // filme novo
        // Ao apertar Start o jogo liga o fim (0x3a) sem o decoder acabar, para de pedir quadros e
        // a thread do video espera a fila zerar (0x101d7c). Segurar ai travava o jogo. Por isso so
        // segura enquanto quadros novos continuam chegando na fila.
        static uint32_t s_lastEnq = 0u;
        static uint32_t s_heldNoEnq = 0u;
        const uint32_t enqNow = g_un5MovEnqTotal.load(std::memory_order_relaxed);
        if (enqNow != s_lastEnq)
        {
            s_lastEnq = enqNow;
            s_heldNoEnq = 0u;
        }
        if (endFlag && *endFlag == 1u && queue != 0u && !g_movDecodeDone &&
            rdU32(rdram, queue + 0x1Cu) < 2u && s_heldNoEnq < 8u)
        {
            *endFlag = 0u;
            held = true;
            ++s_heldNoEnq;
        }
        g_un5MovPktCount.fetch_add(1u, std::memory_order_relaxed);
        if (held)
            g_un5MovHeldCount.fetch_add(1u, std::memory_order_relaxed);
        g_origMovPktCb(rdram, ctx, runtime);
        if (held)
            *endFlag = 1u;
        if (log)
            movQueue("callback pacote(depois)", rdram, ctx);
    }

    void loggedVif1Hndl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (movLogOk())
        {
            PS2Memory &m = runtime->memory();
            std::fprintf(stderr, "[UN5 video] handler DMAC VIF1 chcr=0x%08x madr=0x%08x qwc=0x%x tadr=0x%08x asr0=0x%08x dstat=0x%08x\n",
                         m.read32(0x10009000u), m.read32(0x10009010u), m.read32(0x10009020u), m.read32(0x10009030u),
                         m.read32(0x10009040u), m.read32(0x1000E010u));
        }
        g_origVif1Hndl(rdram, ctx, runtime);
    }

    void loggedVif1Pkt(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (movLogOk())
        {
            const uint32_t pkt = getRegU32(ctx, 4);
            std::fprintf(stderr, "[UN5 video]   pacote=0x%x +4=0x%x cb(+18)=0x%x arg(+1c)=0x%x tag2=0x%08x_%08x\n",
                         pkt, rdU32(rdram, pkt + 4u), rdU32(rdram, pkt + 0x18u), rdU32(rdram, pkt + 0x1Cu),
                         rdU32(rdram, pkt + 0x14u), rdU32(rdram, pkt + 0x10u));
        }
        g_origVif1Pkt(rdram, ctx, runtime);
    }

    // [UN5 video] Audio do PSS: o video so comeca (gp-0x3b0=1) quando a fila de quadros esta cheia
    // e FUN_00104430 diz que o audio pre-carregou (obj[gp-0x3d8]: +0x54 >= +0x48).
    // FUN_001046a0 e o callback de audio do demux (copia o PCM para o buffer +0x30, soma em +0x38).
    // Diagnostico do fade de tela (ccEffScFade): 0x314620 adiciona um fade, 0x313dd0 atualiza,
    // 0x3141d0 desenha os tristrips sem textura (fundo preto/branco entre as logos).
    PS2Runtime::RecompiledFunction g_origFadeAdd = nullptr;
    PS2Runtime::RecompiledFunction g_origFadeUpdate = nullptr;
    PS2Runtime::RecompiledFunction g_origFadeDraw = nullptr;
    uint32_t g_fadeLogLines = 0;
    uint32_t g_fadeLastSig[4] = {};

    float fadeF(const uint8_t *rdram, uint32_t a)
    {
        const uint32_t v = guestU32(rdram, a);
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }

    void fadeDumpSlots(const char *tag, uint8_t *rdram, uint32_t obj, bool onlyChanged)
    {
        for (uint32_t i = 0; i < 4u; ++i)
        {
            const uint32_t s = obj + i * 0x50u;
            const uint32_t sig = guestU32(rdram, s + 4u) ^ (guestU32(rdram, s + 8u) << 8) ^ (guestU32(rdram, s + 0x2Cu) << 16) ^ guestU32(rdram, s + 0x30u);
            if (onlyChanged && sig == g_fadeLastSig[i])
                continue;
            g_fadeLastSig[i] = sig;
            if (g_fadeLogLines >= 600u)
                return;
            ++g_fadeLogLines;
            std::fprintf(stderr, "[UN5 fade] %s obj=0x%x slot%u f4=0x%x f8=0x%x t=%d dur=%d p14=0x%x p18=0x%x a0=0x%x a1=0x%x rect=%.1f,%.1f,%.1f,%.1f w34=0x%x w38=0x%x\n",
                         tag, obj, i, guestU32(rdram, s + 4u), guestU32(rdram, s + 8u),
                         static_cast<int32_t>(guestU32(rdram, s + 0xCu)), static_cast<int32_t>(guestU32(rdram, s + 0x10u)),
                         guestU32(rdram, s + 0x14u), guestU32(rdram, s + 0x18u), guestU32(rdram, s + 0x2Cu), guestU32(rdram, s + 0x30u),
                         fadeF(rdram, s + 0x1Cu), fadeF(rdram, s + 0x20u), fadeF(rdram, s + 0x24u), fadeF(rdram, s + 0x28u),
                         guestU32(rdram, s + 0x34u), guestU32(rdram, s + 0x38u));
        }
    }

    void loggedFadeAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        if (g_fadeLogLines < 600u)
        {
            ++g_fadeLogLines;
            std::fprintf(stderr, "[UN5 fade] ADD obj=0x%x dur=%d p14=0x%x p18=0x%x a0=0x%x a1=0x%x flags=0x%x ra=0x%x\n",
                         obj, static_cast<int32_t>(getRegU32(ctx, 5)), getRegU32(ctx, 6), getRegU32(ctx, 7),
                         getRegU32(ctx, 8), getRegU32(ctx, 9), getRegU32(ctx, 10), getRegU32(ctx, 31));
        }
        g_origFadeAdd(rdram, ctx, runtime);
        fadeDumpSlots("apos ADD", rdram, obj, false);
    }

    void loggedFadeUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        g_origFadeUpdate(rdram, ctx, runtime);
        fadeDumpSlots("update", rdram, obj, true);
    }

    void loggedFadeDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t calls = 0;
        const uint32_t obj = getRegU32(ctx, 4);
        if ((calls++ % 30u) == 0u && g_fadeLogLines < 600u)
        {
            ++g_fadeLogLines;
            std::fprintf(stderr, "[UN5 fade] DRAW #%u obj=0x%x ctx=0x%x n=%u gpbuf=0x%x/%d\n", calls, obj, getRegU32(ctx, 5),
                         getRegU32(ctx, 6), guestU32(rdram, kUn5Gp - 0x438u), static_cast<int32_t>(guestU32(rdram, kUn5Gp - 0x434u)));
        }
        g_origFadeDraw(rdram, ctx, runtime);
    }

    // Diagnostico da cor de fundo: 0x107610 grava a cor (preto/branco) no sprite de limpeza
    // que vai no fim do pacote de copia fb0->fb112 (ctx+0x1d8).
    PS2Runtime::RecompiledFunction g_origSetBgColor = nullptr;

    void loggedSetBgColor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t lines = 0;
        static uint32_t lastColor = 0xDEADBEEFu;
        const uint32_t gctx = getRegU32(ctx, 4);
        const uint32_t color = getRegU32(ctx, 5) & 0xFFFFFFu;
        const uint32_t ra = getRegU32(ctx, 31);
        g_origSetBgColor(rdram, ctx, runtime);
        if (lines >= 200u || color == lastColor)
            return;
        lastColor = color;
        ++lines;
        const uint32_t pkt = guestU32(rdram, gctx + 0x1D8u);
        std::fprintf(stderr, "[UN5 fundo] cor=0x%06x ra=0x%x ctx=0x%x pkt=0x%x", color, ra, gctx, pkt);
        if (pkt != 0u)
        {
            const uint32_t qwc = guestU32(rdram, pkt) & 0xFFFFu;
            const uint32_t t = pkt + (qwc << 4) - 0x50u;
            std::fprintf(stderr, " tag0=%08x_%08x_%08x_%08x qwc=%u gif=%08x_%08x_%08x_%08x tmpl:",
                         guestU32(rdram, pkt + 12u), guestU32(rdram, pkt + 8u), guestU32(rdram, pkt + 4u), guestU32(rdram, pkt),
                         qwc, guestU32(rdram, pkt + 0x1Cu), guestU32(rdram, pkt + 0x18u), guestU32(rdram, pkt + 0x14u), guestU32(rdram, pkt + 0x10u));
            for (uint32_t q = 0; q < 6u; ++q)
                std::fprintf(stderr, " %08x%08x@%02x", guestU32(rdram, t + q * 16u + 4u), guestU32(rdram, t + q * 16u), guestU32(rdram, t + q * 16u + 8u) & 0xFFu);
        }
        std::fprintf(stderr, "\n");
    }

    // Audio dos PSS: o jogo manda o PCM do video para um buffer do IOP e toca em AutoDMA
    // (sceSdRemote rSdBlockTrans 0x80e0, canal 1, modo LOOP). O avanco do audio e o fim
    // do video vem de rSdBlockTransStatus (0x8100), que devolve o endereco tocando agora.
    // O libsd do runtime nao responde nada, entao o endereco nunca andava e o video nunca
    // terminava. Aqui o canal 1 tem um relogio: 48 kHz estereo 16 bits pelos vsyncs.
    // Saida do audio dos PSS. O alimentador do jogo (0x1008e0) copia o PCM do anel do EE
    // para o buffer do SPU2 no IOP; aqui a mesma copia vai para um AudioStream do raylib.
    // Formato do PSS: 48 kHz, 16 bits, blocos de 512 bytes L e 512 bytes R.
    // O relogio do rSdBlockTransStatus anda pelo que o stream ja tocou.
    // Diagnostico do audio do PSS num arquivo proprio (un5_som.txt, ao lado do exe de trabalho),
    // para nao misturar com o log do console. Cada linha com o tempo desde o inicio.
    void un5SomTxt(const char *fmt, ...)
    {
        static std::FILE *f = std::fopen("un5_som.txt", "w");
        static std::mutex m;
        static const auto t0 = std::chrono::steady_clock::now();
        if (!f)
            return;
        std::lock_guard<std::mutex> lock(m);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(f, "%10.1f ", ms);
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(f, fmt, ap);
        va_end(ap);
        std::fputc('\n', f);
        std::fflush(f);
    }

    struct Un5PssAudio
    {
        std::mutex mutex;
        std::vector<int16_t> ring = std::vector<int16_t>(48000u * 2u * 4u); // 4 s estereo
        size_t readPos = 0u;
        size_t count = 0u; // amostras (L+R contam 2)
        std::vector<uint8_t> pending;
        std::atomic<uint64_t> playedBytes{0u}; // so amostras reais tocadas
        uint64_t pushedBytes = 0u;              // bytes que o jogo mandou (com o pre-enchimento)
        std::atomic<uint32_t> underruns{0u};    // callbacks que faltou amostra
        std::atomic<uint32_t> callbacks{0u};
        std::atomic<uint32_t> minLevel{0xFFFFFFFFu}; // menor nivel do anel (amostras) antes de ler
        std::atomic<bool> playing{false};
        bool prerolled = false; // so comeca a tocar com algum som guardado (protegido por mutex)
        bool rebuffering = false; // o som acabou no meio e esta re-enchendo (protegido por mutex)
        int endianBias = 0; // blocos seguidos que pareceram deslocados 1 byte (ver un5PssAudioPush)
        bool streamReady = false;
        AudioStream stream{};
        // Taxa do PCM do PSS (SShd do primeiro pacote de audio do video). O stream do host e
        // sempre 48 kHz: com 44,1 kHz (NARUTO10.PSS) o PCM e reamostrado ao entrar no anel.
        std::atomic<uint32_t> sourceRate{48000u};
        double resamplePhase = 0.0; // posicao entre a amostra anterior e a atual (0..1)
        int16_t resamplePrevL = 0;
        int16_t resamplePrevR = 0;
        bool resampleHasPrev = false;
    };
    Un5PssAudio g_pssAudio;

    // PS2_AUDIO_DUMP=1: grava a saida do stream do PSS (audio_pss_out.raw, 48 kHz estereo s16).
    std::FILE *un5PssOutDump()
    {
        static std::FILE *f = []() -> std::FILE *
        {
            const char *e = std::getenv("PS2_AUDIO_DUMP");
            return (e && e[0] == '1') ? std::fopen("audio_pss_out.raw", "wb") : nullptr;
        }();
        return f;
    }

    void un5PssAudioCallback(void *buffer, unsigned int frames)
    {
        int16_t *out = static_cast<int16_t *>(buffer);
        const size_t want = static_cast<size_t>(frames) * 2u;
        size_t got = 0u;
        bool started = false;
        {
            std::lock_guard<std::mutex> lock(g_pssAudio.mutex);
            const size_t cap = g_pssAudio.ring.size();
            // No inicio do PSS espera ~500 ms de som guardado antes de tocar. Se o som acabar no
            // meio (a leitura atrasou), para e espera ~150 ms de novo, em vez de tocar aos
            // pedacos com silencio no meio (o chiado).
            constexpr size_t kPrerollSamples = 48000u * 2u * 5u / 10u;
            constexpr size_t kRebufferSamples = 48000u * 2u * 15u / 100u;
            const size_t need = g_pssAudio.rebuffering ? kRebufferSamples : kPrerollSamples;
            if (!g_pssAudio.prerolled && g_pssAudio.playing.load(std::memory_order_acquire) &&
                g_pssAudio.count >= need)
            {
                g_pssAudio.prerolled = true;
                g_pssAudio.rebuffering = false;
            }
            got = g_pssAudio.prerolled ? (std::min)(want, g_pssAudio.count) : 0u;
            started = g_pssAudio.prerolled || g_pssAudio.rebuffering;
            if (g_pssAudio.count < g_pssAudio.minLevel.load(std::memory_order_relaxed))
                g_pssAudio.minLevel.store(static_cast<uint32_t>(g_pssAudio.count), std::memory_order_relaxed);
            for (size_t i = 0; i < got; ++i)
            {
                out[i] = g_pssAudio.ring[g_pssAudio.readPos];
                g_pssAudio.readPos = (g_pssAudio.readPos + 1u) % cap;
            }
            g_pssAudio.count -= got;
            if (g_pssAudio.prerolled && got < want)
            {
                g_pssAudio.prerolled = false;
                g_pssAudio.rebuffering = true;
            }
        }
        for (size_t i = got; i < want; ++i)
            out[i] = 0;
        if (std::FILE *dump = un5PssOutDump())
            std::fwrite(out, sizeof(int16_t), want, dump);
        if (!started)
            return;
        if (g_pssAudio.playing.load(std::memory_order_acquire))
        {
            g_pssAudio.callbacks.fetch_add(1u, std::memory_order_relaxed);
            if (got < want)
                g_pssAudio.underruns.fetch_add(1u, std::memory_order_relaxed);
            g_pssAudio.playedBytes.fetch_add(static_cast<uint64_t>(got) * 2u, std::memory_order_acq_rel);
            // Relogio do video: anda com o som de verdade tocado, entao numa pausa para
            // re-encher o video espera junto. Se a pausa passar de 300 ms, volta a andar em
            // tempo real para o video nunca ficar parado esperando um som que nao vem.
            static uint64_t s_clockBytes = 0u;
            static uint64_t s_stallBytes = 0u;
            if (g_un5MpegAudioClockUs.load(std::memory_order_acquire) < 0)
            {
                s_clockBytes = 0u;
                s_stallBytes = 0u;
            }
            const uint64_t realBytes = static_cast<uint64_t>(got) * 2u;
            const uint64_t missingBytes = static_cast<uint64_t>(want - got) * 2u;
            s_clockBytes += realBytes;
            if (realBytes != 0u)
                s_stallBytes = 0u;
            if (missingBytes != 0u)
            {
                s_stallBytes += missingBytes;
                if (s_stallBytes > 48000ull * 4ull * 3ull / 10ull)
                    s_clockBytes += missingBytes;
            }
            g_un5MpegAudioClockUs.store(static_cast<int64_t>(s_clockBytes * 1000000ull / (48000ull * 4ull)), std::memory_order_release);
        }
    }

    bool un5PssAudioEnsureStream()
    {
        if (g_pssAudio.streamReady)
            return true;
        if (!IsAudioDeviceReady())
            return false;
        g_pssAudio.stream = LoadAudioStream(48000u, 16u, 2u);
        if (!IsAudioStreamValid(g_pssAudio.stream))
            return false;
        SetAudioStreamCallback(g_pssAudio.stream, &un5PssAudioCallback);
        PlayAudioStream(g_pssAudio.stream);
        g_pssAudio.streamReady = true;
        std::fprintf(stderr, "[UN5 som] stream de audio do PSS aberto (48 kHz estereo)\n");
        return true;
    }

    void un5PssAudioDecodePending();

    uint32_t g_un5EeOverflowPackets = 0u; // pacotes de audio recusados pelo anel do EE (ver loggedMovAudioCb)
    std::deque<std::vector<uint8_t>> g_un5AudioRetry;

    void un5PssAudioPushHost(const uint8_t *data, size_t bytes)
    {
        std::lock_guard<std::mutex> lock(g_pssAudio.mutex);
        g_pssAudio.pending.insert(g_pssAudio.pending.end(), data, data + bytes);
        un5PssAudioDecodePending();
    }

    void un5PssAudioPush(const uint8_t *rdram, uint32_t addr, uint32_t bytes)
    {
        std::lock_guard<std::mutex> lock(g_pssAudio.mutex);
        {
            // Diagnostico: guarda os primeiros 4 MB crus do audio do PSS para analise.
            static std::FILE *dump = std::fopen("un5_pss_audio.raw", "wb");
            static uint32_t dumped = 0u;
            if (dump && dumped < (64u << 20))
            {
                for (uint32_t i = 0; i < bytes; ++i)
                    std::fputc(rdram[(addr + i) & PS2_RAM_MASK], dump);
                dumped += bytes;
                std::fflush(dump);
            }
        }
        const bool first = g_pssAudio.pushedBytes == 0u;
        g_pssAudio.pushedBytes += bytes;
        for (uint32_t i = 0; i < bytes; ++i)
            g_pssAudio.pending.push_back(rdram[(addr + i) & PS2_RAM_MASK]);
        if (first)
        {
            static uint32_t hdrLogs = 0u;
            if (hdrLogs++ < 6u)
            {
                std::fprintf(stderr, "[UN5 som] inicio do PCM (%u bytes):", bytes);
                for (uint32_t i = 0; i < 48u && i < g_pssAudio.pending.size(); ++i)
                    std::fprintf(stderr, " %02x", g_pssAudio.pending[i]);
                std::fprintf(stderr, "\n");
            }
        }
        un5PssAudioDecodePending();
    }

    // Decodifica os blocos completos de pending para o anel (chamar com o mutex travado).
    void un5PssAudioDecodePending()
    {
        const size_t cap = g_pssAudio.ring.size();
        size_t done = 0u;
        while (g_pssAudio.pending.size() - done >= 1024u)
        {
            const uint8_t *blk = g_pssAudio.pending.data() + done;
            // O PCM do PSS e little-endian (SShd tipo 1 = PCM 16 bits LE, canais em blocos de
            // 512 bytes; e assim que o FFmpeg le .ads/.pss). Mas na abertura o fluxo chega
            // deslocado 1 byte (o dump mostra ela "big-endian" numa execucao e "little" em outra),
            // e lido assim vira chiado. Se por alguns blocos seguidos o som fica mais liso lido ao
            // contrario, e porque esta 1 byte fora: descarta 1 byte e volta a ler little-endian.
            uint64_t diffBe = 0u, diffLe = 0u;
            {
                int prevBe = 0, prevLe = 0;
                for (uint32_t k = 0; k < 256u; ++k)
                {
                    const int be = static_cast<int16_t>((blk[k * 2u] << 8) | blk[k * 2u + 1u]);
                    const int le = static_cast<int16_t>(blk[k * 2u] | (blk[k * 2u + 1u] << 8));
                    if (k != 0u)
                    {
                        diffBe += static_cast<uint64_t>(be > prevBe ? be - prevBe : prevBe - be);
                        diffLe += static_cast<uint64_t>(le > prevLe ? le - prevLe : prevLe - le);
                    }
                    prevBe = be;
                    prevLe = le;
                }
            }
            if ((std::min)(diffBe, diffLe) > 255u * 16u) // blocos quase em silencio nao dizem nada
            {
                g_pssAudio.endianBias = diffBe < diffLe ? (std::min)(8, g_pssAudio.endianBias + 1) : 0;
                if (g_pssAudio.endianBias >= 4)
                {
                    g_pssAudio.endianBias = 0;
                    g_pssAudio.pending.erase(g_pssAudio.pending.begin() + static_cast<std::ptrdiff_t>(done));
                    un5SomTxt("REALINHOU descartei 1 byte depois de %llu bytes", static_cast<unsigned long long>(g_pssAudio.pushedBytes));
                    static uint32_t s_shiftLogs = 0u;
                    if (s_shiftLogs++ < 20u)
                        std::fprintf(stderr, "[UN5 som] PCM fora de alinhamento: descartei 1 byte (depois de %llu bytes)\n",
                                     static_cast<unsigned long long>(g_pssAudio.pushedBytes));
                    continue;
                }
            }
            const bool bigEndian = false;
            auto pushFrame = [&](int16_t l, int16_t r)
            {
                if (g_pssAudio.count + 2u > cap) // cheio: descarta o mais velho
                {
                    g_pssAudio.readPos = (g_pssAudio.readPos + 2u) % cap;
                    g_pssAudio.count -= 2u;
                }
                const size_t w = (g_pssAudio.readPos + g_pssAudio.count) % cap;
                g_pssAudio.ring[w] = l;
                g_pssAudio.ring[(w + 1u) % cap] = r;
                g_pssAudio.count += 2u;
            };
            const uint32_t srcRate = g_pssAudio.sourceRate.load(std::memory_order_relaxed);
            const double step = static_cast<double>(srcRate) / 48000.0;
            for (uint32_t k = 0; k < 256u; ++k)
            {
                const int16_t l = bigEndian ? static_cast<int16_t>((blk[k * 2u] << 8) | blk[k * 2u + 1u])
                                            : static_cast<int16_t>(blk[k * 2u] | (blk[k * 2u + 1u] << 8));
                const int16_t r = bigEndian ? static_cast<int16_t>((blk[512u + k * 2u] << 8) | blk[512u + k * 2u + 1u])
                                            : static_cast<int16_t>(blk[512u + k * 2u] | (blk[512u + k * 2u + 1u] << 8));
                if (srcRate == 48000u)
                {
                    pushFrame(l, r);
                    continue;
                }
                // Interpolacao linear entre a amostra anterior e esta, a 48 kHz.
                if (!g_pssAudio.resampleHasPrev)
                {
                    g_pssAudio.resamplePrevL = l;
                    g_pssAudio.resamplePrevR = r;
                    g_pssAudio.resampleHasPrev = true;
                    g_pssAudio.resamplePhase = 0.0;
                }
                while (g_pssAudio.resamplePhase < 1.0)
                {
                    const double t = g_pssAudio.resamplePhase;
                    pushFrame(static_cast<int16_t>(std::lround(g_pssAudio.resamplePrevL + (l - g_pssAudio.resamplePrevL) * t)),
                              static_cast<int16_t>(std::lround(g_pssAudio.resamplePrevR + (r - g_pssAudio.resamplePrevR) * t)));
                    g_pssAudio.resamplePhase += step;
                }
                g_pssAudio.resamplePhase -= 1.0;
                g_pssAudio.resamplePrevL = l;
                g_pssAudio.resamplePrevR = r;
            }
            done += 1024u;
        }
        g_pssAudio.pending.erase(g_pssAudio.pending.begin(), g_pssAudio.pending.begin() + static_cast<std::ptrdiff_t>(done));
    }

    void un5PssAudioClear()
    {
        std::lock_guard<std::mutex> lock(g_pssAudio.mutex);
        g_pssAudio.readPos = 0u;
        g_pssAudio.count = 0u;
        g_pssAudio.pending.clear();
        g_pssAudio.pushedBytes = 0u;
        g_pssAudio.prerolled = false;
        g_pssAudio.rebuffering = false;
        g_pssAudio.endianBias = 0;
        g_pssAudio.resamplePhase = 0.0;
        g_pssAudio.resampleHasPrev = false;
        g_un5AudioRetry.clear();
    }

    // 0x1008e0(dst1, len1, dst2, len2, src1, srcLen1, src2, srcLen2): copia o PCM do anel
    // do EE para o buffer do SPU2 e devolve quantos bytes copiou.
    PS2Runtime::RecompiledFunction g_origMovAudioCopy = nullptr;
    uint32_t g_un5EeRingDrains = 0u;
    uint32_t g_statCopies = 0u, g_statCopyBytes = 0u, g_statFeeds = 0u, g_statEeFillMax = 0u, g_statEeFillSum = 0u, g_statEeSize = 0u;

    // 0x100c20: alimentador do audio, chamado uma vez por volta da thread de leitura.
    PS2Runtime::RecompiledFunction g_origMovAudioFeed = nullptr;
    void un5MovAudioFeed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        if (obj != 0u)
        {
            const uint32_t fill = rdU32(rdram, obj + 0x38u);
            g_statEeSize = rdU32(rdram, obj + 0x3Cu);
            g_statEeFillSum += fill;
            g_statEeFillMax = (std::max)(g_statEeFillMax, fill);
            ++g_statFeeds;
            if (fill == 0u && !g_un5AudioRetry.empty())
            {
                // Sem callback novo (fim do video) e o anel vazio: o resto da fila vai direto.
                for (const std::vector<uint8_t> &q : g_un5AudioRetry)
                    un5PssAudioPushHost(q.data() + 4, q.size() - 4u);
                un5SomTxt("FILA direto para o som: %zu pacotes", g_un5AudioRetry.size());
                g_un5AudioRetry.clear();
            }
        }
        g_origMovAudioFeed(rdram, ctx, runtime);
    }
    void un5MovAudioCopy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t src1 = getRegU32(ctx, 8);
        const uint32_t len1 = getRegU32(ctx, 9);
        const uint32_t src2 = getRegU32(ctx, 10);
        g_origMovAudioCopy(rdram, ctx, runtime);
        uint32_t n = getRegU32(ctx, 2);
        if (static_cast<int32_t>(n) <= 0 || n > 0x100000u)
            return;
        ++g_statCopies;
        g_statCopyBytes += n;
        {
            static uint32_t s_oddLogs = 0u;
            if (((n | len1) & 1u) != 0u && s_oddLogs++ < 20u)
                std::fprintf(stderr, "[UN5 som] copia com tamanho impar: n=%u len1=%u src1=0x%x src2=0x%x\n", n, len1, src1, src2);
        }
        {
            const uint32_t objC = rdU32(rdram, kUn5Gp - 0x3D8u);
            un5SomTxt("COPIA n=%u len1=%u src1=0x%x src2=0x%x anelEE=%u total=%llu", n, len1, src1, src2,
                      objC ? rdU32(rdram, objC + 0x38u) : 0u, static_cast<unsigned long long>(g_pssAudio.pushedBytes));
        }
        const uint32_t a = (std::min)(n, len1);
        un5PssAudioPush(rdram, src1, a);
        if (n > a)
            un5PssAudioPush(rdram, src2, n - a);
    }

    PS2Runtime::RecompiledFunction g_origSdRemote = nullptr;
    struct Un5SdBlock
    {
        bool active = false;
        uint32_t base = 0u;
        uint32_t size = 0u;
        uint32_t startOffset = 0u;
        uint64_t startTick = 0u;
        uint32_t stoppedAddr = 0u;
    };
    Un5SdBlock g_sdBlock;
    constexpr uint64_t kUn5SdBytesPerSecond = 48000u * 4u;
    constexpr uint64_t kUn5VSyncHz = 60u;
    constexpr uint64_t kUn5SdExtraBytes = 0xC000u;

    uint32_t un5SdBlockAddr(PS2Runtime *runtime)
    {
        if (!g_sdBlock.active || g_sdBlock.size == 0u)
            return g_sdBlock.stoppedAddr;
        uint64_t played = 0u;
        if (g_pssAudio.streamReady)
        {
            // Diz ao jogo que tocou um pouco a mais (ate kUn5SdExtraBytes, nunca alem do que
            // ele mandou): assim ele mantem mais audio no nosso anel e a thread do video
            // pode atrasar sem o som picotar.
            uint64_t pushed = 0u;
            {
                std::lock_guard<std::mutex> lock(g_pssAudio.mutex);
                pushed = g_pssAudio.pushedBytes;
            }
            // O anel do EE (48 KB) enche em rajadas quando o demux anda e transborda se o
            // buffer do SPU2 (24 KB) nao liberar espaco. Entao o "SPU2" aceita tudo na hora:
            // o nosso anel de 2 s guarda o som e toca no tempo real.
            (void)kUn5SdExtraBytes;
            played = pushed;
        }
        else
            played = ((runtime->eeScheduler().currentVSyncTick() - g_sdBlock.startTick) * kUn5SdBytesPerSecond) / kUn5VSyncHz;
        return g_sdBlock.base + static_cast<uint32_t>((g_sdBlock.startOffset + played) % g_sdBlock.size);
    }

    void un5SdRemote(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t logs = 0;
        const uint32_t cmd = getRegU32(ctx, 5);
        const uint32_t chan = getRegU32(ctx, 6);
        if (chan == 1u && (cmd == 0x80E0u || cmd == 0x8100u))
        {
            uint32_t result = 0u;
            if (cmd == 0x80E0u)
            {
                const uint32_t mode = getRegU32(ctx, 7);
                if ((mode & 0x3u) == 0x2u) // STOP: devolve onde parou
                {
                    result = un5SdBlockAddr(runtime);
                    g_sdBlock.stoppedAddr = result;
                    g_sdBlock.active = false;
                    g_pssAudio.playing.store(false, std::memory_order_release);
                    g_un5MpegAudioClockUs.store(-1, std::memory_order_release);
                    un5PssAudioClear();
                }
                else
                {
                    g_sdBlock.base = getRegU32(ctx, 8);
                    g_sdBlock.size = getRegU32(ctx, 9);
                    const uint32_t from = getRegU32(ctx, 10);
                    g_sdBlock.startOffset = (from >= g_sdBlock.base && g_sdBlock.size != 0u) ? (from - g_sdBlock.base) % g_sdBlock.size : 0u;
                    g_sdBlock.startTick = runtime->eeScheduler().currentVSyncTick();
                    g_sdBlock.active = true;
                    g_movDecodeDone = false;
                    un5PssAudioEnsureStream();
                    g_pssAudio.playedBytes.store(0u, std::memory_order_release);
                    g_un5MpegAudioClockUs.store(-1, std::memory_order_release);
                    g_pssAudio.playing.store(true, std::memory_order_release);
                }
                un5SomTxt("BLOCKTRANS modo=0x%x buf=0x%x tam=0x%x inicio=0x%x -> 0x%x total=%llu", mode, g_sdBlock.base,
                          g_sdBlock.size, g_sdBlock.startOffset, result, static_cast<unsigned long long>(g_pssAudio.pushedBytes));
                if (logs < 16u)
                {
                    ++logs;
                    std::fprintf(stderr, "[UN5 som] BlockTrans canal=1 modo=0x%x buf=0x%x tam=0x%x inicio=0x%x -> 0x%x\n",
                                 mode, g_sdBlock.base, g_sdBlock.size, g_sdBlock.startOffset, result);
                }
            }
            else
            {
                result = un5SdBlockAddr(runtime) & 0xFFFFFFu;
                using clock = std::chrono::steady_clock;
                static clock::time_point lastStat = clock::now();
                static uint32_t statLogs = 0u;
                const auto now = clock::now();
                if (g_pssAudio.streamReady && now - lastStat > std::chrono::seconds(2) && statLogs < 40u)
                {
                    ++statLogs;
                    lastStat = now;
                    size_t level = 0u;
                    {
                        std::lock_guard<std::mutex> lock(g_pssAudio.mutex);
                        level = g_pssAudio.count;
                    }
                    std::fprintf(stderr, "[UN5 som] anel=%zu ms (min %u ms) faltas=%u/%u callbacks | alimentador %u voltas, %u copias, %u ms de som | anel EE medio=%u max=%u tam=%u esvaziou=%u transbordou=%u\n",
                                 level / 96u, g_pssAudio.minLevel.exchange(0xFFFFFFFFu) / 96u,
                                 g_pssAudio.underruns.exchange(0u), g_pssAudio.callbacks.exchange(0u),
                                 g_statFeeds, g_statCopies, g_statCopyBytes / 192u,
                                 g_statFeeds ? g_statEeFillSum / g_statFeeds : 0u, g_statEeFillMax, g_statEeSize, g_un5EeRingDrains, g_un5EeOverflowPackets);
                    g_un5EeOverflowPackets = 0u;
                    g_un5EeRingDrains = 0u;
                    g_statFeeds = g_statCopies = g_statCopyBytes = g_statEeFillSum = g_statEeFillMax = 0u;
                }
            }
            SET_GPR_U32(ctx, 2, result);
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_origSdRemote(rdram, ctx, runtime);
    }
    // Threads do video (leitura do CD e decodificacao, prioridade 0x7d) ficam em loop
    // chamando RotateThreadReadyQueue enquanto esperam buffer. No PS2 isso leva tempo de
    // verdade (CD, IPU); aqui cada volta conta so algumas dezenas de ciclos, entao o relogio
    // do EE quase nao anda e o vsync (que precisa de ciclos E tempo real) atrasa muito.
    // Cada yield conta ~2 ms de ciclos; o vsync continua preso ao tempo real.
    PS2Runtime::RecompiledFunction g_origMovYield = nullptr;
    constexpr uint32_t kUn5MovYieldCycles = static_cast<uint32_t>(EeScheduler::kEeClockHz / 500u);

    void un5MovYield(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        runtime->eeScheduler().accountCycles(kUn5MovYieldCycles);
        g_origMovYield(rdram, ctx, runtime);
    }

    // Diagnostico de desempenho: tempo de host gasto em cada funcao chamada pelo flip
    // e nas funcoes do video. Impresso junto com o [UN5 ritmo].
    struct Un5Prof
    {
        uint32_t addr;
        const char *name;
        PS2Runtime::RecompiledFunction orig;
        double ms;
        uint32_t calls;
    };
    Un5Prof g_un5Prof[] = {
        {0x001066E0u, "flip_1066e0", nullptr, 0.0, 0u},
        {0x0015ED20u, "FlushCache", nullptr, 0.0, 0u},
        {0x001076D0u, "flip_1076d0", nullptr, 0.0, 0u},
        {0x00109EC0u, "envio_109ec0", nullptr, 0.0, 0u},
        {0x00107A20u, "vsync_107a20", nullptr, 0.0, 0u},
        {0x0015F6B8u, "intc_15f6b8", nullptr, 0.0, 0u},
        {0x00113680u, "pad_113680", nullptr, 0.0, 0u},
        {0x00106640u, "f_106640", nullptr, 0.0, 0u},
        {0x00108830u, "f_108830", nullptr, 0.0, 0u},
        {0x001878E0u, "f_1878e0", nullptr, 0.0, 0u},
        {0x0010D8B0u, "f_10d8b0", nullptr, 0.0, 0u},
        {0x00159628u, "GetPicture", nullptr, 0.0, 0u},
        {0x0015D820u, "DemuxPssRing", nullptr, 0.0, 0u},
        {0x00100C20u, "alimentador", nullptr, 0.0, 0u},
        {0x001007D0u, "yield", nullptr, 0.0, 0u},
        // [UN5 3D] funcoes que montam MSCAL/MSCNT/XGKICK para o VU1 (achadas pelo lui 0x1400/0x1700)
        {0x001903A0u, "vu1_1903a0", nullptr, 0.0, 0u},
        {0x00190B70u, "vu1_190b70", nullptr, 0.0, 0u},
        {0x00192D30u, "vu1_192d30", nullptr, 0.0, 0u},
        {0x001933F0u, "vu1_1933f0", nullptr, 0.0, 0u},
        {0x00195B40u, "vu1_195b40", nullptr, 0.0, 0u},
        {0x00195EE0u, "vu1_195ee0", nullptr, 0.0, 0u},
        {0x00198F10u, "vu1_198f10", nullptr, 0.0, 0u},
        {0x001C8800u, "vu1_1c8800", nullptr, 0.0, 0u},
        {0x001C8B80u, "vu1_1c8b80", nullptr, 0.0, 0u},
        {0x00197300u, "vu1_197300", nullptr, 0.0, 0u},
        {0x001B25C0u, "vu1_1b25c0", nullptr, 0.0, 0u},
        {0x001B3770u, "vu1_1b3770", nullptr, 0.0, 0u},
    };
    constexpr size_t kUn5ProfCount = sizeof(g_un5Prof) / sizeof(g_un5Prof[0]);

    template <size_t N>
    void un5Profiled(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        struct Guard
        {
            std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
            ~Guard()
            {
                g_un5Prof[N].ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                ++g_un5Prof[N].calls;
            }
        } guard;
        g_un5Prof[N].orig(rdram, ctx, runtime);
    }

    template <size_t... I>
    void un5InstallProf(PS2Runtime &runtime, std::index_sequence<I...>)
    {
        PS2Runtime::RecompiledFunction fns[] = {&un5Profiled<I>...};
        for (size_t i = 0; i < kUn5ProfCount; ++i)
        {
            g_un5Prof[i].orig = runtime.lookupFunction(g_un5Prof[i].addr);
            if (g_un5Prof[i].orig)
                runtime.replaceFunction(g_un5Prof[i].addr, fns[i]);
        }
    }

    void un5PrintProf(uint64_t cycles)
    {
        std::fprintf(stderr, "[UN5 tempo] ciclos EE=%.1fM |", static_cast<double>(cycles) / 1.0e6);
        for (auto &p : g_un5Prof)
        {
            if (p.calls != 0u)
                std::fprintf(stderr, " %s=%.0fms/%u", p.name, p.ms, p.calls);
            p.ms = 0.0;
            p.calls = 0u;
        }
        std::fprintf(stderr, "\n");
    }

    // Mede o ritmo do loop principal (0x108320 = troca de quadro do jogo).
    void un5MathSelfTest(uint8_t *rdram, const R5900Context *liveCtx, PS2Runtime *runtime);
    uint32_t g_un5Frame = 0u;
    std::FILE *un5AxisFile()
    {
        static std::FILE *f = g_un5Diag ? std::fopen("un5_axis.txt", "w") : nullptr;
        return f;
    }
    void un5DumpAng(uint32_t frame);
    void un5DumpMemHotkey(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void un5ReevalHotkey(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    // [UN5 pilha] O jr $ra de 0x31b4e0 volta para 0xde6dd0 (ponteiro de objeto) no acerto do soco.
    // Confere o quadro de 0x80 bytes do chamador antes/depois de 0x1bf9a0, 0x1bfeb0 e 0x31cc50
    // quando chamadas de dentro de 0x31b4e0, e mostra o que mudou.
    struct Un5StackWatch
    {
        uint32_t addr;
        PS2Runtime::RecompiledFunction orig;
    };
    Un5StackWatch g_un5StackWatch[4] = {{0x001BF9A0u, nullptr}, {0x001BFEB0u, nullptr}, {0x0031CC50u, nullptr}, {0x0031B4E0u, nullptr}};

    template <int I>
    void un5StackWatched(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        if (I == 3)
        {
            // 0x31b4e0: ra de entrada fora do codigo (main 0x100000-0x5fffff, overlays 0x6c6d00-0x93ffff)?
            static std::atomic<unsigned> s_entryLogs{0u};
            const bool bad = ra < 0x100000u || (ra >= 0x600000u && ra < 0x6C6D00u) || ra >= 0x940000u;
            if (bad && s_entryLogs.fetch_add(1u) < 50u)
                std::fprintf(stderr, "[UN5 pilha] 0x31b4e0 entrou com ra=0x%x a0=0x%x sp=0x%x pc=0x%x\n", ra, getRegU32(ctx, 4),
                             getRegU32(ctx, 29), ctx->pc);
            g_un5StackWatch[I].orig(rdram, ctx, runtime);
            return;
        }
        const uint32_t sp = getRegU32(ctx, 29) & 0x1FFFFFFu;
        const bool watch = ra >= 0x0031B4E0u && ra < 0x0031B6D0u && sp + 0x80u <= 0x2000000u;
        uint32_t before[32];
        if (watch)
            std::memcpy(before, rdram + sp, sizeof(before));
        const uint32_t a0 = getRegU32(ctx, 4);
        g_un5StackWatch[I].orig(rdram, ctx, runtime);
        if (!watch)
            return;
        static std::atomic<unsigned> s_logs{0u};
        for (uint32_t i = 0; i < 32u; ++i)
        {
            uint32_t now;
            std::memcpy(&now, rdram + sp + i * 4u, 4u);
            if (now != before[i] && s_logs.fetch_add(1u) < 200u)
                std::fprintf(stderr, "[UN5 pilha] func 0x%x (ra=0x%x a0=0x%x sp=0x%x) mudou quadro do chamador +0x%02x: %08x -> %08x\n",
                             g_un5StackWatch[I].addr, ra, a0, sp, i * 4u, before[i], now);
        }
    }

    // [UN5 ccs] PS2_UN5_CCSLOG=1: cada carga de .ccs (0x116fe0) e a carga dos arquivos comuns
    // (0x1edd50: cw2/effect0x/gauge/particle/shade) vao para o stderr, com o retorno.
    const bool g_un5CcsLog = [] { const char *e = std::getenv("PS2_UN5_CCSLOG"); return e && e[0] == '1'; }();
    PS2Runtime::RecompiledFunction g_origCcsLoad = nullptr;
    PS2Runtime::RecompiledFunction g_origCmnLoad = nullptr;
    void un5CcsLoad(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), ra = getRegU32(ctx, 31);
        const std::string name = guestString(rdram, a0);
        g_origCcsLoad(rdram, ctx, runtime);
        std::fprintf(stderr, "[UN5 ccs] quadro %u carga '%s' a1=%u ra=0x%x -> v0=0x%x\n", g_un5Frame, name.c_str(), a1, ra, getRegU32(ctx, 2));
    }
    void un5CmnLoad(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::fprintf(stderr, "[UN5 ccs] quadro %u arquivos comuns: inicio (ra=0x%x)\n", g_un5Frame, getRegU32(ctx, 31));
        g_origCmnLoad(rdram, ctx, runtime);
        std::fprintf(stderr, "[UN5 ccs] quadro %u arquivos comuns: fim\n", g_un5Frame);
    }

    // PS2_UN5_RAMDUMP_SECS=a,b: grava a RAM do EE em ps2_debug_dumps/un5_ee_<s>.bin nesses segundos.
    void un5TimedRamDump(uint8_t *rdram)
    {
        static const std::vector<double> s_secs = []
        {
            std::vector<double> v;
            for (const char *p = std::getenv("PS2_UN5_RAMDUMP_SECS"); p && *p;)
            {
                char *end = nullptr;
                const double t = std::strtod(p, &end);
                if (end == p)
                    break;
                v.push_back(t);
                p = (*end == ',') ? end + 1 : end;
            }
            return v;
        }();
        static const auto s_t0 = std::chrono::steady_clock::now();
        static size_t s_next = 0u;
        if (s_next >= s_secs.size() ||
            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count() < s_secs[s_next])
            return;
        char name[160];
        std::snprintf(name, sizeof(name), "ps2_debug_dumps/un5_ee_%05.1f.bin", s_secs[s_next++]);
        if (std::FILE *f = std::fopen(name, "wb"))
        {
            std::fwrite(rdram, 1, 32u * 1024u * 1024u, f);
            std::fclose(f);
            std::fprintf(stderr, "[UN5 dump] %s (quadro %u)\n", name, g_un5Frame);
        }
    }

    // [diag] PS2_WIDE_LOG: cada tela criada por 0x10e670 (objeto, quem chamou, escala +0x274/+0x278 no fim)
    PS2Runtime::RecompiledFunction g_origScreenInit = nullptr;
    void un5ScreenInitLogged(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4), ra = getRegU32(ctx, 31);
        g_origScreenInit(rdram, ctx, runtime);
        static const bool on = std::getenv("PS2_WIDE_LOG") != nullptr;
        if (on)
        {
            uint32_t sx, sy;
            std::memcpy(&sx, rdram + ((obj + 0x274u) & PS2_RAM_MASK), 4);
            std::memcpy(&sy, rdram + ((obj + 0x278u) & PS2_RAM_MASK), 4);
            std::fprintf(stderr, "[UN5 tela] 0x10e670 obj=0x%x chamador=0x%x +0x274=%08x +0x278=%08x\n", obj, ra - 8u, sx, sy);
        }
    }

    PS2Runtime::RecompiledFunction g_origFlip = nullptr;
    void loggedFlip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2NoteGameFrame();
        un5TimedRamDump(rdram);
        {
            static uint32_t s_angFrame = 0u;
            if ((++s_angFrame % 60u) == 0u)
                un5DumpAng(s_angFrame);
        }
        if (g_un5CallLogFrames > 0)
        {
            --g_un5CallLogFrames;
            if (un5CallLog())
                std::fprintf(un5CallLog(), "----- fim do quadro\n"), std::fflush(un5CallLog());
        }
        un5DumpMemHotkey(rdram, ctx, runtime);
        un5ReevalHotkey(rdram, ctx, runtime);
        ++g_un5Frame;
        if (un5AxisFile() && (g_un5Frame % 60u) == 0u)
            std::fflush(un5AxisFile());
        static bool s_mathTested = false;
        if (!s_mathTested)
        {
            s_mathTested = true;
            un5MathSelfTest(rdram, ctx, runtime);
        }
        using clock = std::chrono::steady_clock;
        static clock::time_point last{};
        static uint64_t lastTick = 0u;
        static uint32_t count = 0u;
        static uint32_t logs = 0u;
        static double busyMs = 0.0;
        static uint64_t lastCycle = 0u;
        {
            // Diagnostico: o jogo troca NTSC/PAL nos videos? Registra quando SMODE1/SMODE2/DISPLAY1 mudam.
            auto &gs = runtime->memory().gs();
            static uint64_t s1 = ~0ull, s2 = ~0ull, d1 = ~0ull;
            if (gs.smode1 != s1 || gs.smode2 != s2 || gs.display1 != d1)
            {
                s1 = gs.smode1;
                s2 = gs.smode2;
                d1 = gs.display1;
                un5SomTxt("GSMODO smode1=0x%llx smode2=0x%llx display1=0x%llx vsync=%u us", static_cast<unsigned long long>(s1),
                          static_cast<unsigned long long>(s2), static_cast<unsigned long long>(d1),
                          g_ps2VBlankPeriodUs.load());
            }
        }
        const auto t0 = clock::now();
        if (count == 0u)
        {
            last = t0;
            lastCycle = runtime->eeScheduler().snapshot().eeCycle;
            lastTick = runtime->eeScheduler().currentVSyncTick();
        }
        g_origFlip(rdram, ctx, runtime);
        // Widescreen 16:9 (F1): escala X da tela do jogo em 0,75 (a Y fica em 1,0), como o hack de widescreen do PCSX2,
        // so que no objeto que o setter 0x10eed0 registrou (nao num endereco fixo). O aspecto da imagem nao muda.
        {
            static int s_wideApplied = -1;
            static unsigned s_wideFlips = 0u;
            const int wideNow = un5WideOn();
            ++s_wideFlips;
            if (s_wideApplied >= 0 && wideNow != s_wideApplied)
            {
                un5WideDumpHits(s_wideFlips, wideNow != 0);
                s_wideFlips = 0u;
                un5WideRefreshScreens(rdram, ctx, runtime, wideNow != 0);
            }
            s_wideApplied = wideNow;
        }
        // O setter roda para toda tela criada por 0x10e670 (menus, cenas, efeitos, cameras), entao o objeto guardado
        // pode ser liberado e a memoria reaproveitada: gravar 0.75 ali todo quadro corrompia o heap ate o jogo crashar
        // (JALR para 0 em 0x3589dc com a0 = 0x3f400000). So grava enquanto +0x274 for 0.75/1.0 e +0x278 (escala Y,
        // nunca mexida aqui) for a mesma de quando o objeto apareceu; senao esquece o objeto.
        {
            static uint32_t s_obj = 0u;
            static float s_scaleY = 0.0f;
            if (g_un5ScreenObj != s_obj)
            {
                s_obj = g_un5ScreenObj;
                static const bool wideLog = std::getenv("PS2_WIDE_LOG") != nullptr;
                if (wideLog)
                    std::fprintf(stderr, "[UN5 tela] flip: escala 0.75 agora no obj=0x%x\n", s_obj);
                if (s_obj)
                    std::memcpy(&s_scaleY, rdram + ((s_obj + 0x278u) & PS2_RAM_MASK), sizeof(s_scaleY));
            }
            if (s_obj)
            {
                uint8_t *p = rdram + ((s_obj + 0x274u) & PS2_RAM_MASK);
                float curX, curY;
                std::memcpy(&curX, p, sizeof(curX));
                std::memcpy(&curY, p + 4, sizeof(curY));
                if ((curX == 0.75f || curX == 1.0f) && curY == s_scaleY)
                {
                    const float scaleX = g_ps2Widescreen.load(std::memory_order_relaxed) ? 0.75f : 1.0f;
                    std::memcpy(p, &scaleX, sizeof(scaleX));
                }
                else
                {
                    std::fprintf(stderr, "[UN5 wide] objeto de tela 0x%x liberado (+0x274=%08x +0x278=%08x), parando de gravar a escala\n",
                                 s_obj, *reinterpret_cast<const uint32_t *>(p), *reinterpret_cast<const uint32_t *>(p + 4));
                    g_un5ScreenObj = 0u;
                    s_obj = 0u;
                }
            }
        }
        busyMs += std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        if (++count % 60u == 0u && logs < 2000u)
        {
            ++logs;
            const auto now = clock::now();
            const uint64_t tick = runtime->eeScheduler().currentVSyncTick();
            const double spanMs = std::chrono::duration<double, std::milli>(now - last).count();
            const unsigned shown = g_un5MovEnqCount.exchange(0u, std::memory_order_relaxed);
            const unsigned dropped = g_un5MpegSyncDropped.exchange(0u, std::memory_order_relaxed);
            std::fprintf(stderr, "[UN5 ritmo] 60 quadros em %.0f ms, vsyncs=%llu, dentro do flip=%.0f ms, video mostrados=%u descartados=%u\n",
                         spanMs, static_cast<unsigned long long>(tick - lastTick), busyMs, shown, dropped);
            // [diag] PS2_PEEK=endereco,bytes (hex): imprime as palavras da RAM do EE; PS2_PEEK_FIND=a,b (hex): acha
            // pares de palavras seguidas (a,b) na RAM (ex.: 3f400000,3f800000 = o par do widescreen).
            if (const char *pk = std::getenv("PS2_PEEK"))
            {
                unsigned a = 0, n = 0;
                if (std::sscanf(pk, "%x,%u", &a, &n) == 2)
                {
                    std::fprintf(stderr, "[peek] %08x:", a);
                    for (unsigned o = 0; o < n && o < 256; o += 4)
                    {
                        uint32_t w;
                        std::memcpy(&w, rdram + ((a + o) & PS2_RAM_MASK), 4);
                        std::fprintf(stderr, " %08x", w);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            if (const char *pf = std::getenv("PS2_PEEK_FIND"))
            {
                unsigned va = 0, vb = 0;
                if (std::sscanf(pf, "%x,%x", &va, &vb) == 2)
                {
                    unsigned found = 0;
                    for (uint32_t a = 0x700000u; a + 8 <= 0x2000000u && found < 24; a += 4)
                    {
                        uint32_t w0, w1;
                        std::memcpy(&w0, rdram + a, 4);
                        if (w0 != va)
                            continue;
                        std::memcpy(&w1, rdram + a + 4, 4);
                        if (w1 == vb)
                        {
                            std::fprintf(stderr, "[peek] par %08x,%08x em %08x\n", va, vb, a);
                            ++found;
                        }
                    }
                }
            }
            un5SomTxt("RITMO 60 quadros em %.0f ms vsyncs=%llu flip=%.0f ms video mostrados=%u descartados=%u", spanMs,
                      static_cast<unsigned long long>(tick - lastTick), busyMs, shown, dropped);
            // [UN5 tex0] PS2_TEX0_SCAN=1: procura na RAM do EE os TEX0 das faiscas (sem os bits de CLD)
            // e mostra onde estao, com 64 bytes antes e 32 depois.
            static const bool s_tex0Scan = std::getenv("PS2_TEX0_SCAN") != nullptr;
            if (s_tex0Scan)
            {
                static const uint64_t kVals[] = {0x0005958595b05f30ull, 0x000596c596c05da0ull, 0x0005900555b05480ull};
                const uint64_t mask = 0x1FFFFFFFFFFFFFFFull;
                unsigned hits = 0u;
                for (uint32_t a = 0; a + 8u <= 0x2000000u && hits < 12u; a += 8u)
                {
                    uint64_t v;
                    std::memcpy(&v, rdram + a, 8u);
                    for (uint64_t k : kVals)
                    {
                        if ((v & mask) != k)
                            continue;
                        ++hits;
                        std::fprintf(stderr, "[UN5 tex0] 0x%08x = %016llx |", a, static_cast<unsigned long long>(v));
                        for (int o = -64; o < 32; o += 4)
                            if (a + o < 0x2000000u)
                                std::fprintf(stderr, "%s%08x", o == 0 ? " [" : " ", rdU32(rdram, a + o));
                        std::fprintf(stderr, "\n");
                    }
                }
                std::fprintf(stderr, "[UN5 tex0] varredura: %u ocorrencias\n", hits);
            }
            {
                const uint32_t q = rdU32(rdram, kUn5Gp - 0x3C8u);
                const uint32_t movie = rdU32(rdram, kUn5Gp - 0x3B4u);
                uint32_t cont = 0u, cap = 0u, cab = 0u, frontState = 0xFFu;
                if (q != 0u)
                {
                    cont = rdU32(rdram, q + 0x1Cu);
                    cap = rdU32(rdram, q + 0x20u);
                    cab = rdU32(rdram, q + 0x18u);
                    if (cont != 0u && cap != 0u && cap <= 8u)
                        frontState = rdU32(rdram, q + ((cab + cap - cont) % cap) * 12u);
                }
                size_t hostCount = 0u;
                bool prerolled = false, rebuf = false;
                {
                    std::lock_guard<std::mutex> lock(g_pssAudio.mutex);
                    hostCount = g_pssAudio.count;
                    prerolled = g_pssAudio.prerolled;
                    rebuf = g_pssAudio.rebuffering;
                }
                un5SomTxt("ESTADO filaTela cont=%u cap=%u cab=%u frente=%u gp3b0=%u gp3a8=%u fim3a=%u | exibe=%u pacote=%u segurou=%u filaCheia=%u | "
                          "getpic=%u esperasSom=%u quadro=%lld ms som=%lld ms fila=%u relogio=%lld ms | anelHost=%zu ms preroll=%d rebuf=%d tocando=%d",
                          cont, cap, cab, frontState, rdU32(rdram, kUn5Gp - 0x3B0u), rdU32(rdram, kUn5Gp - 0x3A8u),
                          movie ? static_cast<unsigned>(rdram[(movie + 0x3Au) & PS2_RAM_MASK]) : 0xFFu,
                          g_un5MovShowCount.exchange(0u), g_un5MovPktCount.exchange(0u), g_un5MovHeldCount.exchange(0u), g_un5MovFullSpins.exchange(0u),
                          g_un5GetPicCalls.exchange(0u), g_un5GetPicAudioWaits.exchange(0u),
                          static_cast<long long>(g_un5GetPicFrontMs.load()), static_cast<long long>(g_un5GetPicAudioMs.load()),
                          g_un5GetPicQueued.load(), static_cast<long long>(g_un5MpegAudioClockUs.load() / 1000),
                          hostCount * 1000u / (48000u * 2u), prerolled ? 1 : 0, rebuf ? 1 : 0,
                          g_pssAudio.playing.load() ? 1 : 0);
            }
            {
                // Threads do EE: id, entrada, prioridade, estado (0 rodando 1 pronta 2 esperando 3 esp+susp
                // 4 suspensa 5 dormente), motivo da espera (id), pc e ra onde parou.
                const EeKernelSnapshot snap = runtime->eeScheduler().snapshot();
                un5SomTxt("DESENHO 3D%s", un5DrawSummary().c_str());
                std::string line = "THREADS rodando=" + std::to_string(snap.runningThreadId);
                char buf[160];
                for (const EeThreadSnapshot &t : snap.threads)
                {
                    if (t.status == EeThreadStatus::Dormant)
                        continue;
                    std::snprintf(buf, sizeof(buf), " | t%d ent=0x%x pri=%d est=%d esp=%d(%d) pc=0x%x ra=0x%x inv=%u", t.id, t.entry,
                                  t.currentPriority, static_cast<int>(t.status), static_cast<int>(t.waitReason), t.waitId, t.pc,
                                  t.ra, t.invocationDepth);
                    line += buf;
                }
                for (const EeSemaphoreSnapshot &sm : snap.semaphores)
                {
                    if (sm.waiters == 0u)
                        continue;
                    std::snprintf(buf, sizeof(buf), " | sema%d cont=%d max=%d esperando=%u", sm.id, sm.count, sm.maxCount, sm.waiters);
                    line += buf;
                }
                un5SomTxt("%s", line.c_str());
            }
            const uint64_t cyc = runtime->eeScheduler().snapshot().eeCycle;
            un5PrintProf(cyc - lastCycle);
            lastCycle = cyc;
            last = now;
            lastTick = tick;
            busyMs = 0.0;
        }
    }

    PS2Runtime::RecompiledFunction g_origMovAudioReady = nullptr;
    PS2Runtime::RecompiledFunction g_origMovAudioCb = nullptr;

    // ADXB_CopyExtraBufSte (0x127078)(buf, n, offR, cnt): o decodificador ADX da CRI escreve as
    // amostras que passam do fim do anel de PCM (n amostras por canal) numa area extra logo depois
    // e esta funcao copia de volta para o inicio do anel: L de buf+n para buf, R de buf+offR+n
    // para buf+offR (memcpy2 0x127048, 16 bits). No recompilado a copia do R (o tail-call depois da
    // primeira chamada) deixava o inicio do anel R com o pedaco antigo: a cada 8192 amostras
    // (341 ms a 24 kHz) o canal direito tocava ~4 ms velhos = as pipocadas da tela de titulo.
    // Aqui as duas copias sao feitas direto, sem chamada intermediaria.
    // ADXB_EndDecode (0x127108)(adxb): o anel de PCM do ADX (24 kHz) e [L: n][extra L][R: n][extra R],
    // R em buf+offR (offR = n + 96). Quem le o anel para mandar ao IOP le alem do fim do canal R
    // (as 96 amostras da area extra) em vez de voltar ao inicio; a area extra so e atualizada
    // quando o decodificador transborda (ADXB_CopyExtraBufSte), o que no UN5 quase nunca acontece
    // (ele para exatamente no fim). Ficava congelada com um pedaco antigo, e a cada 8192 amostras
    // (341 ms) o canal direito tocava ~4 ms velhos: as pipocadas da tela de titulo.
    // Depois de cada decodificacao, o inicio de cada canal e espelhado na area extra dele.
    PS2Runtime::RecompiledFunction g_origAdxEndDecode = nullptr;
    void un5AdxEndDecode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        g_origAdxEndDecode(rdram, ctx, runtime);
        if (obj == 0u || obj + 0x60u >= PS2_RAM_SIZE)
            return;
        const uint32_t buf = rdU32(rdram, obj + 0x5Cu); // 0x14(adxb+0x48): anel de PCM
        const uint32_t n = rdU32(rdram, obj + 0x40u);    // amostras por canal
        const uint32_t offR = rdU32(rdram, obj + 0x44u); // inicio do canal R
        if (buf == 0u || n == 0u || n > 0x10000u || offR < n || offR - n > 0x400u)
            return;
        const uint32_t extra = offR - n;
        if (static_cast<uint64_t>(buf) + 2ull * (static_cast<uint64_t>(offR) + n + extra) > PS2_RAM_SIZE)
            return;
        uint8_t *base = rdram + buf;
        std::memmove(base + 2u * n, base, 2u * extra);                         // extra L <- inicio L
        std::memmove(base + 2u * (offR + n), base + 2u * offR, 2u * extra);    // extra R <- inicio R
    }
    uint32_t g_movAudioCbCalls = 0u;
    uint32_t g_movAudioReadyLogs = 0u;

    void movAudio(const char *tag, uint8_t *rdram)
    {
        const uint32_t a = rdU32(rdram, kUn5Gp - 0x3D8u);
        const uint32_t mov = rdU32(rdram, kUn5Gp - 0x3B4u);
        std::fprintf(stderr, "[UN5 video] %s audio=0x%x temAudio(mov+36)=%u estado=%d +2c=%d buf(+30)=0x%x +34=%d dados(+38)=%d tam(+3c)=%d +40=%d iop(+44)=0x%x alvo(+48)=%d +4c=%d enviado(+54)=%d callbacksAudio=%u\n",
                     tag, a, rdram[(mov + 0x36u) & PS2_RAM_MASK], static_cast<int32_t>(rdU32(rdram, a)),
                     static_cast<int32_t>(rdU32(rdram, a + 0x2Cu)), rdU32(rdram, a + 0x30u),
                     static_cast<int32_t>(rdU32(rdram, a + 0x34u)), static_cast<int32_t>(rdU32(rdram, a + 0x38u)),
                     static_cast<int32_t>(rdU32(rdram, a + 0x3Cu)), static_cast<int32_t>(rdU32(rdram, a + 0x40u)),
                     rdU32(rdram, a + 0x44u), static_cast<int32_t>(rdU32(rdram, a + 0x48u)),
                     static_cast<int32_t>(rdU32(rdram, a + 0x4Cu)), static_cast<int32_t>(rdU32(rdram, a + 0x54u)),
                     g_movAudioCbCalls);
    }

    void loggedMovAudioReady(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        g_origMovAudioReady(rdram, ctx, runtime);
        if (g_movAudioReadyLogs < 60u)
        {
            ++g_movAudioReadyLogs;
            std::fprintf(stderr, "[UN5 video] audio pronto? -> %d (terminou=%d)\n", static_cast<int32_t>(getRegU32(ctx, 2)),
                         ctx->pc == ra ? 1 : 0);
            movAudio("  ", rdram);
        }
    }

    // O callback de audio do demux (0x1046a0) copia o PCM para o anel do EE (48 KB) e, se nao
    // couber, copia so o que cabe e joga o resto fora: era o chiado no comeco dos PSS, quando o
    // demux entrega muito audio de uma vez. Antes de copiar, se nao couber, roda o alimentador
    // (0x100c20) para esvaziar o anel no "SPU". Mesmo esquema do despacho de callbacks do MPEG:
    // contexto copiado, pilha abaixo da atual, repetindo ate a funcao voltar (pc=0).
    void un5DrainEeAudioRing(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = rdU32(rdram, kUn5Gp - 0x3D8u);
        const uint32_t cb = getRegU32(ctx, 5);
        if (obj == 0u || cb == 0u || !g_origMovAudioFeed)
            return;
        const uint32_t need = rdU32(rdram, cb + 0xCu);
        for (int pass = 0; pass < 4; ++pass)
        {
            const uint32_t fill = rdU32(rdram, obj + 0x38u);
            const uint32_t size = rdU32(rdram, obj + 0x3Cu);
            if (size == 0u || fill + need <= size)
                return;
            R5900Context feedCtx = *ctx;
            SET_GPR_U32(&feedCtx, 4, obj);
            SET_GPR_U32(&feedCtx, 29, (getRegU32(ctx, 29) - 0x1000u) & ~0xFu);
            SET_GPR_U32(&feedCtx, 31, 0u);
            feedCtx.pc = 0x00100C20u;
            g_origMovAudioFeed(rdram, &feedCtx, runtime);
            for (uint32_t steps = 0u; feedCtx.pc != 0u && steps < 100000u; ++steps)
            {
                if (!runtime->hasFunction(feedCtx.pc))
                    break;
                runtime->lookupFunction(feedCtx.pc)(rdram, &feedCtx, runtime);
            }
            ++g_un5EeRingDrains;
            if (rdU32(rdram, obj + 0x38u) >= fill)
                return; // nao andou (o "SPU" nao aceitou): nao insiste
        }
    }

    // Pacotes de audio que o callback do jogo recusou (anel do EE cheio, ret=0), com os 4 bytes
    // de cabecalho, na ordem. No PS2 o libmpeg para o demux quando o callback devolve 0 e entrega
    // o mesmo pacote de novo depois; o demux do runtime nao faz isso e o pacote sumia. Visto no
    // un5_som.txt: na segunda vez da abertura o anel enche (48627/49152) antes do som comecar,
    // o pacote de 4077 bytes e recusado e todo o resto fica deslocado (o chiado).

    void un5RingRead(const uint8_t *rdram, uint32_t addr, uint32_t ringBase, uint32_t ringSize, uint8_t *out, uint32_t n)
    {
        for (uint32_t i = 0; i < n; ++i, ++addr)
        {
            while (ringSize != 0u && addr >= ringBase + ringSize)
                addr -= ringSize;
            out[i] = rdram[addr & PS2_RAM_MASK];
        }
    }
    void un5RingWrite(uint8_t *rdram, uint32_t addr, uint32_t ringBase, uint32_t ringSize, const uint8_t *in, uint32_t n)
    {
        for (uint32_t i = 0; i < n; ++i, ++addr)
        {
            while (ringSize != 0u && addr >= ringBase + ringSize)
                addr -= ringSize;
            rdram[addr & PS2_RAM_MASK] = in[i];
        }
    }

    // Entrega os pacotes guardados pelo proprio callback do jogo, enquanto couberem no anel do EE.
    // Usa o lugar do pacote atual no anel do demux como rascunho (salva e restaura os bytes e o len).
    void un5DeliverRetriedAudio(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t obj)
    {
        const uint32_t cb = getRegU32(ctx, 5);
        const uint32_t ringBase = getRegU32(ctx, 6);
        const uint32_t ringSize = rdU32(rdram, ringBase + 0x60008u);
        const uint32_t dataAddr = rdU32(rdram, cb + 8u);
        const uint32_t origLen = rdU32(rdram, cb + 0xCu);
        std::vector<uint8_t> saved;
        while (!g_un5AudioRetry.empty())
        {
            const std::vector<uint8_t> &q = g_un5AudioRetry.front();
            const uint32_t qLen = static_cast<uint32_t>(q.size());
            const uint32_t fill = rdU32(rdram, obj + 0x38u);
            const uint32_t size = rdU32(rdram, obj + 0x3Cu);
            if (fill + (qLen - 4u) > size)
                break;
            saved.resize(qLen);
            un5RingRead(rdram, dataAddr, ringBase, ringSize, saved.data(), qLen);
            un5RingWrite(rdram, dataAddr, ringBase, ringSize, q.data(), qLen);
            wrU32(rdram, cb + 0xCu, qLen);
            R5900Context c = *ctx;
            SET_GPR_U32(&c, 31, 0u);
            c.pc = 0x001046A0u;
            g_origMovAudioCb(rdram, &c, runtime);
            const uint32_t ret = getRegU32(&c, 2);
            un5RingWrite(rdram, dataAddr, ringBase, ringSize, saved.data(), qLen);
            wrU32(rdram, cb + 0xCu, origLen);
            un5SomTxt("REENTREGOU len=%u anelEE %u -> %u ret=%u (faltam %zu)", qLen, fill, rdU32(rdram, obj + 0x38u), ret,
                      g_un5AudioRetry.size() - 1u);
            if (ret == 0u)
                break;
            g_un5AudioRetry.pop_front();
        }
    }

    void loggedMovAudioCb(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        un5DrainEeAudioRing(rdram, ctx, runtime);
        ++g_movAudioCbCalls;
        const uint32_t cbData = getRegU32(ctx, 5);
        const uint32_t ringBase = getRegU32(ctx, 6);
        const uint32_t obj = rdU32(rdram, kUn5Gp - 0x3D8u);
        const uint32_t len = cbData ? rdU32(rdram, cbData + 0xCu) : 0u;
        const uint32_t dataAddr = cbData ? rdU32(rdram, cbData + 8u) : 0u;
        const bool usable = obj != 0u && ringBase != 0u && len > 4u && len < 0x10000u;
        if (usable && len >= 28u)
        {
            // Primeiro pacote do video: 4 bytes de cabecalho + "SShd" tamanho tipo taxa canais.
            uint8_t head[28];
            un5RingRead(rdram, dataAddr, ringBase, rdU32(rdram, ringBase + 0x60008u), head, sizeof(head));
            if (std::memcmp(head + 4, "SShd", 4) == 0)
            {
                uint32_t rate = 0u, channels = 0u;
                std::memcpy(&rate, head + 16, 4);
                std::memcpy(&channels, head + 20, 4);
                if (rate >= 8000u && rate <= 96000u)
                {
                    g_pssAudio.sourceRate.store(rate, std::memory_order_relaxed);
                    std::fprintf(stderr, "[UN5 som] audio do PSS: %u Hz, %u canais%s\n", rate, channels,
                                 rate != 48000u ? " (reamostrado para 48 kHz)" : "");
                    un5SomTxt("SSHD taxa=%u canais=%u", rate, channels);
                }
            }
        }
        auto keepPacket = [&]()
        {
            std::vector<uint8_t> raw(len);
            un5RingRead(rdram, dataAddr, ringBase, rdU32(rdram, ringBase + 0x60008u), raw.data(), len);
            g_un5AudioRetry.push_back(std::move(raw));
            ++g_un5EeOverflowPackets;
        };
        if (usable && !g_un5AudioRetry.empty())
        {
            un5DeliverRetriedAudio(rdram, ctx, runtime, obj);
            if (!g_un5AudioRetry.empty())
            {
                // Ainda tem pacote antigo esperando: este vai para a fila atras dele (a ordem importa).
                keepPacket();
                un5SomTxt("CB #%u dados=0x%x len=%u FILA (%zu esperando)", g_movAudioCbCalls, dataAddr, len, g_un5AudioRetry.size());
                SET_GPR_U32(ctx, 2, 1u);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
        }
        if (g_movAudioCbCalls <= 12u)
        {
            std::fprintf(stderr, "[UN5 video] callback audio #%u tipo=%u dados=0x%x len=%u ring=0x%x\n", g_movAudioCbCalls,
                         rdU32(rdram, cbData), dataAddr, len, ringBase);
        }
        const uint32_t fillBefore = obj ? rdU32(rdram, obj + 0x38u) : 0u;
        g_origMovAudioCb(rdram, ctx, runtime);
        const uint32_t ret = getRegU32(ctx, 2);
        {
            const uint32_t fillNow = obj ? rdU32(rdram, obj + 0x38u) : 0u;
            const uint32_t sizeNow = obj ? rdU32(rdram, obj + 0x3Cu) : 0u;
            const bool odd = len > 4u && fillNow - fillBefore != len - 4u;
            un5SomTxt("CB #%u dados=0x%x len=%u anelEE %u -> %u (tam %u) ret=%u%s", g_movAudioCbCalls, dataAddr, len, fillBefore,
                      fillNow, sizeNow, ret, odd ? " NAO_COPIOU_TUDO" : "");
        }
        if (usable && ret == 0u)
        {
            keepPacket();
            std::fprintf(stderr, "[UN5 som] anel do EE cheio: pacote de audio guardado para entregar de novo\n");
        }
        if (g_movAudioCbCalls <= 12u)
            movAudio("  depois do callback:", rdram);
    }

    // SetGsCrt(interlace, modo, campo): modo 2 = NTSC, 3 = PAL. O jogo e PAL (SLES, tela de 512
    // linhas): o vsync passa a 50 Hz, como no PS2. Ver g_ps2VBlankPeriodUs no EeScheduler.
    PS2Runtime::RecompiledFunction g_origSetGsCrt = nullptr;
    void un5SetGsCrt(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mode = getRegU32(ctx, 5);
        ps2SetVideoModePal(mode == 3u);
        std::fprintf(stderr, "[UN5 video] SetGsCrt interlace=%u modo=%u campo=%u -> vsync %s\n", getRegU32(ctx, 4), mode,
                     getRegU32(ctx, 6), mode == 3u ? "50 Hz (PAL)" : "60 Hz");
        un5SomTxt("MODO SetGsCrt modo=%u -> %s", mode, mode == 3u ? "50 Hz" : "60 Hz");
        g_origSetGsCrt(rdram, ctx, runtime);
    }
    // sceGsResetGraph(0, interlace, omode, ffmode) vai para o stub do runtime, que nao chama o
    // SetGsCrt: entao o modo tambem e lido aqui (omode 2 = NTSC, 3 = PAL).
    PS2Runtime::RecompiledFunction g_origResetGraph = nullptr;
    void un5ResetGraph(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 4) == 0u)
        {
            const uint32_t omode = getRegU32(ctx, 6);
            ps2SetVideoModePal(omode == 3u);
            std::fprintf(stderr, "[UN5 video] sceGsResetGraph omode=%u -> vsync %s\n", omode, omode == 3u ? "50 Hz (PAL)" : "60 Hz");
            un5SomTxt("MODO sceGsResetGraph omode=%u -> %s", omode, omode == 3u ? "50 Hz" : "60 Hz");
        }
        g_origResetGraph(rdram, ctx, runtime);
    }

    // [UN5 teste] Roda uma vez as funcoes de matematica recompiladas do jogo com entradas
    // conhecidas e compara com o host. Saida: linhas "[UN5 mat]" no stderr.
    void un5MathSelfTest(uint8_t *rdram, const R5900Context *liveCtx, PS2Runtime *runtime)
    {
        std::FILE *matf = std::fopen("un5_mat.txt", "w");
        if (!matf)
            matf = stderr;
        auto run = [&](uint32_t addr, R5900Context &c) -> bool {
            PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(addr);
            if (!fn)
                return false;
            c.r[31] = _mm_set_epi64x(0, 0x00100008);
            c.pc = addr;
            fn(rdram, &c, runtime);
            return true;
        };
        auto setD = [](R5900Context &c, int reg, double v) {
            uint64_t raw;
            std::memcpy(&raw, &v, 8);
            c.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(raw));
        };
        auto getD = [](const R5900Context &c, int reg) {
            const uint64_t raw = static_cast<uint64_t>(_mm_extract_epi64(c.r[reg], 0));
            double v;
            std::memcpy(&v, &raw, 8);
            return v;
        };
        struct F1 { const char *name; uint32_t addr; float (*host)(float); };
        const F1 f1[] = {
            {"sinf", 0x001700A8u, [](float x) { return std::sin(x); }},
            {"cosf", 0x0016FD78u, [](float x) { return std::cos(x); }},
            {"tanf", 0x00170190u, [](float x) { return std::tan(x); }},
            {"atanf", 0x0016FAA8u, [](float x) { return std::atan(x); }},
            {"acosf", 0x0016C2A8u, [](float x) { return std::acos(x); }},
            {"asinf", 0x0016C6D0u, [](float x) { return std::asin(x); }},
            {"sqrtf", 0x0016D000u, [](float x) { return std::sqrt(x); }},
            {"fabsf", 0x0016FE50u, [](float x) { return std::fabs(x); }},
            {"floorf", 0x0016FE78u, [](float x) { return std::floor(x); }},
        };
        const float in1[] = {0.5f, -0.5f, 0.785398f, 2.0f, -2.5f, 0.1f};
        for (const F1 &f : f1)
            for (float x : in1)
            {
                R5900Context c = *liveCtx;
                c.f[12] = x;
                c.f[0] = -12345.0f;
                if (!run(f.addr, c))
                    continue;
                const float want = f.host(x);
                const bool ok = (std::isnan(want) && std::isnan(c.f[0])) || std::fabs(c.f[0] - want) <= 1e-4f * std::max(1.0f, std::fabs(want));
                std::fprintf(matf, "[UN5 mat] %s %-6s(%g) = %.7g host %.7g\n", ok ? "ok  " : "ERRO", f.name, x, c.f[0], want);
            }
        const float yx[][2] = {{1.f, 1.f}, {1.f, -1.f}, {-1.f, -1.f}, {-1.f, 1.f}, {0.f, -1.f}, {0.5f, 2.f}, {-3.f, 0.25f}};
        for (auto &p : yx)
        {
            R5900Context c = *liveCtx;
            c.f[12] = p[0];
            c.f[13] = p[1];
            c.f[0] = -12345.0f;
            if (run(0x0016CA70u, c))
            {
                const float want = std::atan2(p[0], p[1]);
                std::fprintf(matf, "[UN5 mat] %s atan2f(%g,%g) = %.7g host %.7g\n", std::fabs(c.f[0] - want) < 1e-4f ? "ok  " : "ERRO", p[0], p[1], c.f[0], want);
            }
            c = *liveCtx;
            setD(c, 4, p[0]);
            setD(c, 5, p[1]);
            if (run(0x0016B270u, c))
            {
                const double want = std::atan2(static_cast<double>(p[0]), static_cast<double>(p[1]));
                std::fprintf(matf, "[UN5 mat] %s atan2(%g,%g) = %.10g host %.10g\n", std::fabs(getD(c, 2) - want) < 1e-9 ? "ok  " : "ERRO", p[0], p[1], getD(c, 2), want);
            }
        }
        const double ind[] = {0.5, -0.5, 2.0, 3.5, -7.25, 10.0};
        struct D1 { const char *name; uint32_t addr; double (*host)(double); };
        const D1 d1[] = {
            {"sin", 0x0016F970u, [](double x) { return std::sin(x); }},
            {"cos", 0x0016F388u, [](double x) { return std::cos(x); }},
            {"atan", 0x0016EE78u, [](double x) { return std::atan(x); }},
            {"sqrt", 0x0016BF88u, [](double x) { return std::sqrt(x); }},
            {"floor", 0x0016F4E8u, [](double x) { return std::floor(x); }},
            {"fabs", 0x0016F4B0u, [](double x) { return std::fabs(x); }},
        };
        for (const D1 &f : d1)
            for (double x : ind)
            {
                R5900Context c = *liveCtx;
                setD(c, 4, x);
                if (!run(f.addr, c))
                    continue;
                const double want = f.host(x);
                const double got = getD(c, 2);
                const bool ok = (std::isnan(want) && std::isnan(got)) || std::fabs(got - want) <= 1e-9 * std::max(1.0, std::fabs(want));
                std::fprintf(matf, "[UN5 mat] %s %-6s(%g) = %.10g host %.10g\n", ok ? "ok  " : "ERRO", f.name, x, got, want);
            }
        // float <-> double do compilador (0x172108 = __extendsfdf2, 0x172cc0 = __truncdfsf2).
        for (float x : in1)
        {
            R5900Context c = *liveCtx;
            c.f[12] = x;
            if (run(0x00172108u, c))
                std::fprintf(matf, "[UN5 mat] %s extendsfdf2(%g) = %.10g\n", getD(c, 2) == static_cast<double>(x) ? "ok  " : "ERRO", x, getD(c, 2));
            c = *liveCtx;
            setD(c, 4, static_cast<double>(x) * 1.5);
            if (run(0x00172CC0u, c))
                std::fprintf(matf, "[UN5 mat] %s truncdfsf2(%g) = %.7g\n", c.f[0] == static_cast<float>(static_cast<double>(x) * 1.5) ? "ok  " : "ERRO", static_cast<double>(x) * 1.5, c.f[0]);
        }
        // atan2 double em faixas grandes de |y/x| e helpers de soft-float.
        const double yx2[][2] = {{24.6, -1.0}, {1.0, -0.04}, {-24.6, -1.0}, {100.0, -1.0}, {24.6, 1.0}, {0.9857, -0.04}, {3.0, -0.5}, {1.0, -0.4}, {1.0, -0.3}, {1e-3, -1.0}};
        for (auto &p : yx2)
        {
            R5900Context c = *liveCtx;
            setD(c, 4, p[0]);
            setD(c, 5, p[1]);
            if (run(0x0016B270u, c))
            {
                const double want = std::atan2(p[0], p[1]);
                std::fprintf(matf, "[UN5 mat] %s atan2(%g,%g) = %.10g host %.10g\n", std::fabs(getD(c, 2) - want) < 1e-9 ? "ok  " : "ERRO", p[0], p[1], getD(c, 2), want);
            }
        }
        const double ab[][2] = {{3.141592653589793, 1.5306}, {1.5306, 1.2246e-16}, {2.0, 0.5}, {-1.5, 2.25}, {24.6, -1.0}, {1.0, 3.0}, {1e10, 1e-10}, {0.75, 0.75}};
        struct D2 { const char *name; uint32_t addr; double (*host)(double, double); };
        const D2 d2[] = {
            {"sub172598", 0x00172598u, [](double a, double b) { return a - b; }},
            {"add172540?", 0x00172540u, [](double a, double b) { return a + b; }},
            {"div172888", 0x00172888u, [](double a, double b) { return a / b; }},
        };
        for (const D2 &f : d2)
            for (auto &p : ab)
            {
                R5900Context c = *liveCtx;
                setD(c, 4, p[0]);
                setD(c, 5, p[1]);
                if (!run(f.addr, c))
                    continue;
                const double want = f.host(p[0], p[1]);
                const double got = getD(c, 2);
                std::fprintf(matf, "[UN5 mat] %s %s(%g,%g) = %.17g host %.17g\n", std::fabs(got - want) <= 1e-12 * std::max(1.0, std::fabs(want)) ? "ok  " : "ERRO", f.name, p[0], p[1], got, want);
            }
        // dpmul / dpcmp / conversoes.
        for (auto &p : ab)
        {
            R5900Context c = *liveCtx;
            setD(c, 4, p[0]);
            setD(c, 5, p[1]);
            if (run(0x00172600u, c))
                std::fprintf(matf, "[UN5 mat] %s dpmul(%g,%g) = %.17g host %.17g\n", getD(c, 2) == p[0] * p[1] ? "ok  " : "ERRO", p[0], p[1], getD(c, 2), p[0] * p[1]);
            c = *liveCtx;
            setD(c, 4, p[0]);
            setD(c, 5, p[1]);
            if (run(0x00172AE8u, c))
            {
                const int32_t got = static_cast<int32_t>(getRegU32(&c, 2));
                const int want = (p[0] < p[1]) ? -1 : (p[0] > p[1] ? 1 : 0);
                std::fprintf(matf, "[UN5 mat] %s dpcmp(%g,%g) = %d (v0 64=0x%llx) quer sinal %d\n", ((got < 0) == (want < 0) && (got > 0) == (want > 0)) ? "ok  " : "ERRO", p[0], p[1], got,
                             static_cast<unsigned long long>(_mm_extract_epi64(c.r[2], 0)), want);
            }
        }
        const double cv[] = {0.0, 1.0, -1.0, 128.0, 447.5, -3.75, 65536.0, 4294967296.0, 1e12, -1e12};
        for (double x : cv)
        {
            R5900Context c = *liveCtx;
            setD(c, 4, x);
            if (run(0x00172BF0u, c))
                std::fprintf(matf, "[UN5 mat] %s dptoli(%g) = %lld (v0 64=0x%llx)\n", static_cast<int64_t>(static_cast<int32_t>(getRegU32(&c, 2))) == static_cast<int64_t>(static_cast<int32_t>(x)) ? "ok  " : "ERRO?", x,
                             static_cast<long long>(_mm_extract_epi64(c.r[2], 0)), static_cast<unsigned long long>(_mm_extract_epi64(c.r[2], 0)));
            c = *liveCtx;
            setD(c, 4, x);
            if (run(0x00172D18u, c))
                std::fprintf(matf, "[UN5 mat] info dptoul(%g) = 0x%llx\n", x, static_cast<unsigned long long>(_mm_extract_epi64(c.r[2], 0)));
            c = *liveCtx;
            c.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(x));
            if (run(0x00172B38u, c))
                std::fprintf(matf, "[UN5 mat] %s litodp(%lld) = %.17g\n", getD(c, 2) == static_cast<double>(static_cast<int32_t>(static_cast<int64_t>(x))) ? "ok  " : "ERRO?", static_cast<long long>(x), getD(c, 2));
            c = *liveCtx;
            c.f[12] = static_cast<float>(x);
            if (run(0x00171E58u, c))
                std::fprintf(matf, "[UN5 mat] info fixunssfdi(%g) = 0x%llx\n", x, static_cast<unsigned long long>(_mm_extract_epi64(c.r[2], 0)));
        }
        if (matf != stderr)
            std::fclose(matf);
        std::fflush(stderr);
    }

    // [UN5 angulos] Quem chama as funcoes de rotacao/trigonometria e com qual angulo.
    // Arquivo un5_ang.txt, um bloco a cada 60 trocas de quadro.
    enum Un5ArgKind { kArgF12, kArgD0, kArgD01, kArgVecA2, kArgAnim, kArgObj };
    struct Un5AngFn
    {
        const char *name;
        uint32_t addr;
        Un5ArgKind kind;
        PS2Runtime::RecompiledFunction orig;
    };
    Un5AngFn g_un5Ang[] = {
        {"RotZ", 0x00153170u, kArgF12, nullptr},
        {"RotX", 0x00153218u, kArgF12, nullptr},
        {"RotY", 0x001532C0u, kArgF12, nullptr},
        {"RotXYZ", 0x00153368u, kArgVecA2, nullptr},
        {"sinf", 0x001700A8u, kArgF12, nullptr},
        {"cosf", 0x0016FD78u, kArgF12, nullptr},
        {"tanf", 0x00170190u, kArgF12, nullptr},
        {"atanf", 0x0016FAA8u, kArgF12, nullptr},
        {"atan2f", 0x0016CA70u, kArgF12, nullptr},
        {"acosf", 0x0016C2A8u, kArgF12, nullptr},
        {"asinf", 0x0016C6D0u, kArgF12, nullptr},
        {"sin", 0x0016F970u, kArgD0, nullptr},
        {"cos", 0x0016F388u, kArgD0, nullptr},
        {"atan", 0x0016EE78u, kArgD0, nullptr},
        {"atan2", 0x0016B270u, kArgD01, nullptr},
        {"dadd", 0x00172540u, kArgD01, nullptr},
        {"dsub", 0x00172598u, kArgD01, nullptr},
        {"ddiv", 0x00172888u, kArgD01, nullptr},
        {"dmul", 0x00172600u, kArgD01, nullptr},
        {"dcmp", 0x00172AE8u, kArgD01, nullptr},
        {"fixunssfdi", 0x00171E58u, kArgF12, nullptr},
        {"fixsfdi", 0x00171F80u, kArgF12, nullptr},
        {"floatdisf", 0x00171BE0u, kArgF12, nullptr},
        {"AnimRot", 0x001A7B70u, kArgAnim, nullptr},
        {"AnimKey", 0x001A8280u, kArgAnim, nullptr},
        {"ObjMtx", 0x001A0270u, kArgObj, nullptr},
    };
    constexpr size_t kUn5AngCount = sizeof(g_un5Ang) / sizeof(g_un5Ang[0]);
    struct Un5AngSite
    {
        uint32_t fn, ra, calls;
        float a[3];
        float lo, hi;
        float ret;
    };
    std::vector<Un5AngSite> g_un5AngSites;
    std::mutex g_un5AngMutex;

    double un5RegD(const R5900Context *ctx, int reg)
    {
        const uint64_t raw = static_cast<uint64_t>(_mm_extract_epi64(ctx->r[reg], 0));
        double v;
        std::memcpy(&v, &raw, sizeof(v));
        return v;
    }

    template <size_t N>
    void un5AngTraced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const Un5AngFn &f = g_un5Ang[N];
        const uint32_t ra = getRegU32(ctx, 31);
        float a[3] = {};
        switch (f.kind)
        {
        case kArgF12: a[0] = ctx->f[12]; a[1] = ctx->f[13]; break;
        case kArgD0: a[0] = static_cast<float>(un5RegD(ctx, 4)); break;
        case kArgD01: a[0] = static_cast<float>(un5RegD(ctx, 4)); a[1] = static_cast<float>(un5RegD(ctx, 5)); break;
        case kArgVecA2: std::memcpy(a, rdram + (getRegU32(ctx, 6) & PS2_RAM_MASK), sizeof(a)); break;
        case kArgAnim: a[0] = static_cast<float>(static_cast<int32_t>(getRegU32(ctx, 6))); a[1] = static_cast<float>(getRegU32(ctx, 7)); break;
        case kArgObj: std::memcpy(a, rdram + (getRegU32(ctx, 6) & PS2_RAM_MASK), sizeof(a)); break;
        }
        const uint32_t outMtx = getRegU32(ctx, 4);
        f.orig(rdram, ctx, runtime);
        float ret = 0.0f;
        if (f.kind == kArgD0 || f.kind == kArgD01)
            ret = (f.addr == 0x00172AE8u) ? static_cast<float>(static_cast<int32_t>(getRegU32(ctx, 2))) : static_cast<float>(un5RegD(ctx, 2));
        else if (f.kind == kArgAnim)
        {
            // Linha 0 e 1 da matriz de saida (rotacao) em a[2] e ret.
            float m[8];
            std::memcpy(m, rdram + (outMtx & PS2_RAM_MASK), sizeof(m));
            a[2] = m[1];
            ret = m[4];
        }
        else if (f.kind != kArgObj && N >= 4)
            ret = ctx->f[0];
        std::lock_guard<std::mutex> lock(g_un5AngMutex);
        for (Un5AngSite &site : g_un5AngSites)
        {
            if (site.fn == N && site.ra == ra && (f.kind != kArgAnim || site.a[1] == a[1]))
            {
                ++site.calls;
                std::memcpy(site.a, a, sizeof(a));
                site.lo = std::min(site.lo, a[0]);
                site.hi = std::max(site.hi, a[0]);
                site.ret = ret;
                return;
            }
        }
        if (g_un5AngSites.size() < 512u)
            g_un5AngSites.push_back({static_cast<uint32_t>(N), ra, 1u, {a[0], a[1], a[2]}, a[0], a[0], ret});
    }

    // [diag] PS2_UN5_RTP=1: sceVu0RotTransPers (0x1538A8, projecao dos fios do Kankuro TS e outros): chama a original e registra
    // entrada, matriz e saida quando o ponto cai longe da tela (|x|,|y| > 900 px do centro ou w <= 0).
    PS2Runtime::RecompiledFunction g_origRtp = nullptr;
    void un5RtpTraced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t out = getRegU32(ctx, 4), mtx = getRegU32(ctx, 5), in = getRegU32(ctx, 6);
        auto rd = [&](uint32_t a, void *dst, size_t n)
        {
            if ((a & 0xF0000000u) == 0x70000000u)
                std::memcpy(dst, runtime->memory().getScratchpad() + (a & 0x3FF0u), n);
            else
                std::memcpy(dst, rdram + (a & PS2_RAM_MASK), n);
        };
        const uint32_t mode = getRegU32(ctx, 7), ra = getRegU32(ctx, 31);
        float v[4], m[16];
        rd(in, v, sizeof(v));
        rd(mtx, m, sizeof(m));
        g_origRtp(rdram, ctx, runtime);
        int32_t o[4];
        rd(out, o, sizeof(o));
        const float w = v[0] * m[3] + v[1] * m[7] + v[2] * m[11] + v[3] * m[15];
        static std::atomic<uint32_t> s_n{0};
        const float xpx = static_cast<float>(o[0]) / 16.0f - 2304.0f, ypx = static_cast<float>(o[1]) / 16.0f - 2272.0f;
        if (mode != 0u || (ra & 0xFFFFF000u) != 0x00216000u || (std::fabs(xpx) < 700.0f && std::fabs(ypx) < 700.0f && w > 0.0f))
            return;
        if (std::fabs(v[0]) < 1e6f && std::fabs(v[1]) < 1e6f && std::fabs(v[2]) < 1e6f)
            return;
        if (s_n.load() == 0u || (s_n.load() % 20u) == 0u)
        {
            const uint32_t obj = getRegU32(ctx, 20);
            uint32_t tbl = 0;
            rd(obj, &tbl, 4);
            float tf[40] = {}, of[24] = {};
            if (tbl >= 0x100000u && tbl < 0x02000000u)
                rd(tbl + 0x60u, tf, 8u * 4u + 16u);
            rd(obj + 0x28u, of, 24u * 4u);
            uint32_t ow[48] = {}, tw[48] = {};
            rd(obj, ow, sizeof(ow));
            if (tbl >= 0x100000u && tbl < 0x02000000u)
                rd(tbl, tw, sizeof(tw));
            std::fprintf(stderr, "[RTP-OBJ] obj=%08x tbl=%08x\n", obj, tbl);
            for (int k = 0; k < 48; k += 4)
                std::fprintf(stderr, "  obj+%02x: %08x %08x %08x %08x   tbl+%02x: %08x %08x %08x %08x\n", k * 4, ow[k], ow[k + 1], ow[k + 2], ow[k + 3], k * 4, tw[k], tw[k + 1], tw[k + 2], tw[k + 3]);
        }
        if (s_n.fetch_add(1) >= 60u)
            return;
        std::fprintf(stderr, "[RTP] s3=%08x s1=%08x s4=%08x s5=%08x ra=%08x in(%g %g %g %g) w=%g out(%d %d %d %d) px(%.1f %.1f)\n"
                             "      M0(%g %g %g %g) M1(%g %g %g %g) M2(%g %g %g %g) M3(%g %g %g %g)\n",
                     getRegU32(ctx, 19), getRegU32(ctx, 17), getRegU32(ctx, 20), getRegU32(ctx, 21), ra, v[0], v[1], v[2], v[3], w, o[0], o[1], o[2], o[3], xpx, ypx, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11],
                     m[12], m[13], m[14], m[15]);
    }

    // [diag] PS2_UN5_RTP=1: ccRandRange (0x1810D0) = f12 * (int32 genrand / 2^31) em double por software; o resultado nunca passa de |f12|.
    PS2Runtime::RecompiledFunction g_origRandRange = nullptr;
    void un5RandRangeTraced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float in = ctx->f[12];
        const uint32_t ra = getRegU32(ctx, 31);
        g_origRandRange(rdram, ctx, runtime);
        const float out = ctx->f[0];
        static std::atomic<uint32_t> s_bad{0}, s_all{0};
        ++s_all;
        if (!(std::fabs(out) <= std::fabs(in) * 1.001f) && s_bad.fetch_add(1) < 40u)
        {
            uint32_t ib, ob;
            std::memcpy(&ib, &in, 4);
            std::memcpy(&ob, &out, 4);
            std::fprintf(stderr, "[RAND] ERRO ra=%08x in=%g (%08x) out=%g (%08x) chamadas=%u\n", ra, in, ib, out, ob, s_all.load());
        }
    }

    // [diag] PS2_UN5_RTP=1: 0x217A20 (grava amplitude/decaimento do fio) e 0x2AC820 (chamador do Kankuro): registra argumentos absurdos.
    PS2Runtime::RecompiledFunction g_origStrAmp = nullptr, g_origStrAmp2 = nullptr;
    void un5StrAmpLog(const char *tag, R5900Context *ctx)
    {
        const float a = ctx->f[12], b = ctx->f[13];
        uint32_t ab, bb;
        std::memcpy(&ab, &a, 4);
        std::memcpy(&bb, &b, 4);
        static std::atomic<uint32_t> s_n{0};
        if ((std::fabs(a) > 1e6f || std::fabs(b) > 1e6f || (ab & 0x7F800000u) == 0x7F800000u || (bb & 0x7F800000u) == 0x7F800000u) && s_n.fetch_add(1) < 40u)
            std::fprintf(stderr, "[STRAMP] %s ra=%08x a0=%08x a1=%08x a2=%08x f12=%g (%08x) f13=%g (%08x)\n", tag, getRegU32(ctx, 31), getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6), a, ab, b, bb);
    }
    void un5StrAmpTraced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        un5StrAmpLog("217A20", ctx);
        g_origStrAmp(rdram, ctx, runtime);
    }
    void un5StrAmp2Traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        un5StrAmpLog("2AC820", ctx);
        g_origStrAmp2(rdram, ctx, runtime);
    }

    template <size_t... I>
    void un5InstallAng(PS2Runtime &runtime, std::index_sequence<I...>)
    {
        ((g_un5Ang[I].orig = runtime.lookupFunction(g_un5Ang[I].addr),
          g_un5Ang[I].orig ? (void)runtime.replaceFunction(g_un5Ang[I].addr, &un5AngTraced<I>) : (void)0),
         ...);
    }

    void un5DumpAng(uint32_t frame)
    {
        static std::FILE *f = g_un5Diag ? std::fopen("un5_ang.txt", "w") : nullptr;
        if (!f)
            return;
        std::lock_guard<std::mutex> lock(g_un5AngMutex);
        std::fprintf(f, "=== quadro %u (%zu locais)\n", frame, g_un5AngSites.size());
        for (const Un5AngSite &s : g_un5AngSites)
            std::fprintf(f, "%-7s ra=0x%06x n=%-6u ult=(%g %g %g) faixa=[%g, %g] ret=%g\n", g_un5Ang[s.fn].name, s.ra, s.calls,
                         s.a[0], s.a[1], s.a[2], s.lo, s.hi, s.ret);
        std::fflush(f);
        g_un5AngSites.clear();
    }

    // [UN5 dump] F9 grava a memoria do EE (32 MB), scratchpad e VU0/VU1 para comparar com um
    // savestate do PCSX2: un5_ee_<n>.bin, un5_spr_<n>.bin, un5_vu_<n>.bin (vu0 code/data, vu1 code/data)
    // e un5_regs_<n>.txt.
    void un5DumpMemHotkey(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool s_wasDown = false;
        const bool down = (GetAsyncKeyState(0x78 /* VK_F9 */) & 0x8000) != 0;
        const bool pressed = down && !s_wasDown;
        s_wasDown = down;
        if (!pressed && !g_un5ForceDump)
            return;
        static int s_n = 0;
        ++s_n;
        if (g_un5ForceDump)
        {
            g_un5ForceDump = false;
            s_n = 99;
        }
        char name[64];
        auto dump = [&](const char *prefix, const uint8_t *p, size_t n) {
            std::snprintf(name, sizeof(name), "un5_%s_%d.bin", prefix, s_n);
            if (std::FILE *f = std::fopen(name, "wb"))
            {
                if (p)
                    std::fwrite(p, 1, n, f);
                std::fclose(f);
            }
        };
        auto &mem = runtime->memory();
        dump("ee", rdram, 32u * 1024u * 1024u);
        dump("spr", mem.getScratchpad(), 16u * 1024u);
        std::snprintf(name, sizeof(name), "un5_vu_%d.bin", s_n);
        if (std::FILE *f = std::fopen(name, "wb"))
        {
            const uint8_t *parts[4] = {mem.getVU0Code(), mem.getVU0Data(), mem.getVU1Code(), mem.getVU1Data()};
            const size_t sizes[4] = {4096u, 4096u, 16384u, 16384u};
            for (int i = 0; i < 4; ++i)
            {
                static const uint8_t zeros[16384] = {};
                std::fwrite(parts[i] ? parts[i] : zeros, 1, sizes[i], f);
            }
            std::fclose(f);
        }
        std::snprintf(name, sizeof(name), "un5_regs_%d.txt", s_n);
        if (std::FILE *f = std::fopen(name, "w"))
        {
            for (int i = 0; i < 32; ++i)
                std::fprintf(f, "vf%02d %g %g %g %g\n", i, ctx->vu0_vf[i].m128_f32[0], ctx->vu0_vf[i].m128_f32[1],
                             ctx->vu0_vf[i].m128_f32[2], ctx->vu0_vf[i].m128_f32[3]);
            std::fprintf(f, "pc 0x%x ra 0x%x sp 0x%x gp 0x%x\n", ctx->pc, getRegU32(ctx, 31), getRegU32(ctx, 29), getRegU32(ctx, 28));
            std::fclose(f);
        }
        std::fprintf(stderr, "[UN5 dump] memoria gravada (#%d)\n", s_n);
        g_un5CallLogFrames = 2;
        if (un5CallLog())
            std::fprintf(un5CallLog(), "===== F9 #%d\n", s_n);
    }

    // [UN5 F10] Reavalia a animacao do pincel (0x1bf9a0 com delta 0) e grava a saida de cada
    // avaliador de trilha (0x1a9720 / 0x1a7b70 / 0x1a93c0 / 0x1aa130) em un5_f10_tracks.txt.
    struct Un5TrackFn
    {
        const char *name;
        uint32_t addr;
        PS2Runtime::RecompiledFunction orig;
    };
    Un5TrackFn g_un5TrackFns[] = {
        {"trans", 0x001A9720u, nullptr},
        {"rot", 0x001A7B70u, nullptr},
        {"f93c0", 0x001A93C0u, nullptr},
        {"faa130", 0x001AA130u, nullptr},
        {"axisAng", 0x0010C160u, nullptr},
        {"rotXYZ", 0x00153368u, nullptr},
    };
    bool g_un5TrackLog = false;
    uint32_t g_un5BrushAnim[2] = {0u, 0u};
    PS2Runtime::RecompiledFunction g_origClipPlay = nullptr;

    std::FILE *un5TrackFile()
    {
        static std::FILE *f = std::fopen("un5_f10_tracks.txt", "w");
        return f;
    }

    template <size_t N>
    void un5TrackTraced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        Un5TrackFn &fn = g_un5TrackFns[N];
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), a2 = getRegU32(ctx, 6), a3 = getRegU32(ctx, 7);
        const uint32_t ra = getRegU32(ctx, 31);
        float in[4] = {};
        if (g_un5TrackLog && N >= 4)
            std::memcpy(in, rdram + ((N == 4 ? a1 : a2) & PS2_RAM_MASK), sizeof(in));
        uint32_t trackHdr = 0u;
        if (g_un5TrackLog && N < 4)
        {
            const uint32_t pp = rdU32(rdram, a1);
            trackHdr = rdU32(rdram, pp);
        }
        const float f12 = ctx->f[12];
        float axisIn[4] = {};
        const uint32_t st = getRegU32(ctx, 18); // $s2 = estado da trilha em 0x1a7b70
        float accBefore[12] = {};
        uint32_t stTime = 0u, stKey = 0u;
        if (N == 4)
        {
            std::memcpy(axisIn, rdram + (a1 & PS2_RAM_MASK), sizeof(axisIn));
            if (st >= 0x100000u && st < 0x2000000u)
            {
                std::memcpy(accBefore, rdram + st, sizeof(accBefore));
                stTime = rdU32(rdram, st + 0x40u);
                stKey = rdU32(rdram, st + 0x44u);
            }
        }
        fn.orig(rdram, ctx, runtime);
        if (N == 4 && un5AxisFile())
        {
            std::fprintf(un5AxisFile(), "q%u   s2=%x t=%u key=%x acc=(%.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f)\n", g_un5Frame, st, stTime, stKey,
                         accBefore[0], accBefore[1], accBefore[2], accBefore[4], accBefore[5], accBefore[6], accBefore[8], accBefore[9], accBefore[10]);
            float m[16];
            for (uint32_t i = 0; i < 16u; ++i)
                m[i] = guestF32Any(rdram, runtime, a0 + i * 4u);
            std::fprintf(un5AxisFile(), "q%u axisAng ra=0x%x out=%x key=%x eixo=(%.6g %.6g %.6g) ang=%.6g -> r0=(%.4f %.4f %.4f) r1=(%.4f %.4f %.4f)\n",
                         g_un5Frame, ra, a0, a1, axisIn[0], axisIn[1], axisIn[2], axisIn[3], m[0], m[1], m[2], m[4], m[5], m[6]);
        }
        if (!g_un5TrackLog || !un5TrackFile())
            return;
        std::FILE *f = un5TrackFile();
        std::fprintf(f, "%s ra=0x%x a0=%x a1=%x a2=%x a3=%x f12=%g hdr=%x in=(%g %g %g %g) out:", fn.name, ra, a0, a1, a2, a3, f12, trackHdr,
                     in[0], in[1], in[2], in[3]);
        const uint32_t outAddr = a0;
        for (uint32_t i = 0; i < 16u; ++i)
            std::fprintf(f, "%s%.6g", (i % 4u) ? " " : " | ", guestF32Any(rdram, runtime, outAddr + i * 4u));
        std::fprintf(f, "\n");
    }

    PS2Runtime::RecompiledFunction g_origAnimInit1 = nullptr, g_origAnimInit2 = nullptr;
    void un5LogInit(const char *tag, uint8_t *rdram, R5900Context *ctx)
    {
        if (!un5AxisFile())
            return;
        std::fprintf(un5AxisFile(), "q%u INIT %s ra=0x%x a0=%x a1=%x a2=%x a3=%x\n", g_un5Frame, tag, getRegU32(ctx, 31), getRegU32(ctx, 4), getRegU32(ctx, 5),
                     getRegU32(ctx, 6), getRegU32(ctx, 7));
    }
    void un5AnimInit1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        un5LogInit("1a8280", rdram, ctx);
        const uint32_t a0 = getRegU32(ctx, 4);
        g_origAnimInit1(rdram, ctx, runtime);
        if (un5AxisFile() && a0 >= 0x100000u && a0 < 0x2000000u)
        {
            float m[12];
            std::memcpy(m, rdram + a0, sizeof(m));
            std::fprintf(un5AxisFile(), "q%u   apos init a0: (%.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f) t=%u key=%x\n", g_un5Frame, m[0], m[1], m[2], m[4], m[5], m[6],
                         m[8], m[9], m[10], rdU32(rdram, a0 + 0x40u), rdU32(rdram, a0 + 0x44u));
        }
    }
    void un5AnimInit2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        un5LogInit("1bc1f0", rdram, ctx);
        g_origAnimInit2(rdram, ctx, runtime);
    }

    template <size_t... I>
    void un5InstallTrack(PS2Runtime &runtime, std::index_sequence<I...>)
    {
        ((g_un5TrackFns[I].orig = runtime.lookupFunction(g_un5TrackFns[I].addr),
          g_un5TrackFns[I].orig ? (void)runtime.replaceFunction(g_un5TrackFns[I].addr, &un5TrackTraced<I>) : (void)0),
         ...);
    }

    // 0x1bf9a0(animObj, delta, flag): guarda os objetos de animacao tocados (ate 32) e quem chamou.
    uint32_t g_un5AnimObjs[32] = {};
    uint32_t g_un5AnimRas[32] = {};
    uint32_t g_un5AnimCount = 0u;
    void un5ClipPlay(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        bool seen = false;
        for (uint32_t i = 0; i < g_un5AnimCount; ++i)
            seen = seen || g_un5AnimObjs[i] == obj;
        if (!seen && g_un5AnimCount < 32u)
        {
            g_un5AnimRas[g_un5AnimCount] = getRegU32(ctx, 31);
            g_un5AnimObjs[g_un5AnimCount++] = obj;
        }
        g_origClipPlay(rdram, ctx, runtime);
        // Corredor (clipe de 57 trilhas): dump automatico quando o tempo passa de 14122,
        // o mesmo tempo do savestate camera2 do PCSX2.
        static bool s_corridorDumped = false;
        const uint32_t clip = rdU32(rdram, obj + 0x90u);
        if (!s_corridorDumped && clip >= 0x100000u && clip < 0x2000000u && rdU32(rdram, clip + 0x1Cu) == 57u &&
            rdU32(rdram, obj + 0xF0u) >= 14122u)
        {
            s_corridorDumped = true;
            g_un5ForceDump = true;
            un5DumpMemHotkey(rdram, ctx, runtime);
            if (std::FILE *f = std::fopen("un5_99_tempo.txt", "w"))
            {
                std::fprintf(f, "tempo=%u obj=%x clip=%x\n", rdU32(rdram, obj + 0xF0u), obj, clip);
                std::fclose(f);
            }
        }
    }

    void un5ReevalHotkey(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool s_wasDown = false;
        const bool down = (GetAsyncKeyState(0x79 /* VK_F10 */) & 0x8000) != 0;
        const bool pressed = down && !s_wasDown;
        s_wasDown = down;
        if (!pressed || !g_origClipPlay || !un5TrackFile())
            return;
        std::fprintf(un5TrackFile(), "F10: %u objetos de animacao\n", g_un5AnimCount);
        for (uint32_t k = 0; k < g_un5AnimCount; ++k)
        {
            const uint32_t obj = g_un5AnimObjs[k];
            std::fprintf(un5TrackFile(), "===== F10 anim obj=%x ra=%x time=%u clip=%x\n", obj, g_un5AnimRas[k], rdU32(rdram, obj + 0xF0u), rdU32(rdram, obj + 0x90u));
            const uint32_t clip = rdU32(rdram, obj + 0x90u), tracks = rdU32(rdram, obj + 0x100u);
            if (clip < 0x100000u || clip >= 0x2000000u || tracks < 0x100000u || tracks >= 0x2000000u)
                continue;
            R5900Context c = *ctx;
            c.r[4] = _mm_set_epi64x(0, obj);
            c.r[5] = _mm_set_epi64x(0, 0);
            c.r[6] = _mm_set_epi64x(0, 0);
            c.r[31] = _mm_set_epi64x(0, 0x00100008);
            g_un5TrackLog = true;
            g_origClipPlay(rdram, &c, runtime);
            g_un5TrackLog = false;
        }
        std::fflush(un5TrackFile());
        std::fprintf(stderr, "[UN5 F10] animacao do pincel reavaliada\n");
    }

    void applyUn5Overrides(PS2Runtime &runtime)
    {
        g_un5DiagLog = [](const char *line) { un5SomTxt("%s", line); };
        g_un5IconRt = &runtime;
        ps2_game_overrides::addVsyncHook(&un5CheatsVsync); // "sem suporte" (F1 > Game)
        // 0x1733c0 veio com o nome sceCdLayerSearchFile (match de outro jogo), mas faz o papel de
        // sceCdSearchFile: faz bind no RPC 0x80000597 do cdvdfsv, que o IOP emulado nao tem,
        // e fica num loop infinito de espera + retry. Usa o handler do runtime.
        ps2_game_overrides::bindAddressHandler(runtime, 0x001733C0u, "sceCdSearchFile");
        // 0x1736c0 veio como sceSifLoadModuleBuffer (nome errado), entao rodava o stub de carregar
        // modulo do IOP. Na verdade e sceCdSearchFile(file, name): so chama 0x1733c0 com layer 0.
        // O video de abertura (\PSS\OPENING.PSS) e procurado por aqui; com o stub errado o lsn
        // ficava com lixo (0x618270) e o sceCdStRead nunca lia nada.
        ps2_game_overrides::bindAddressHandler(runtime, 0x001736C0u, "sceCdSearchFile");

        // libpad: estas funcoes vieram sem nome (FUN_...) e rodavam o codigo original, que le o
        // buffer DMA do padman no IOP (que nao existe aqui). Resultado: o jogo nunca via os botoes.
        // Identificadas pelo codigo: 0x1755b0 copia dmastr->data (scePadRead), 0x175668 devolve
        // o byte de estado +0x70 (scePadGetState), 0x175768 grava +0x71 (scePadSetReqState).
        ps2_game_overrides::bindAddressHandler(runtime, 0x001755B0u, "scePadRead");
        ps2_game_overrides::bindAddressHandler(runtime, 0x00175668u, "scePadGetState");
        ps2_game_overrides::bindAddressHandler(runtime, 0x00175730u, "scePadStateIntToStr");
        ps2_game_overrides::bindAddressHandler(runtime, 0x00175768u, "scePadSetReqState");
        // libmpeg (video PSS da abertura): sceMpegCreate ja vai para o runtime, mas estas vieram
        // sem nome e rodavam o codigo original sobre o buffer que o sceMpegCreate do runtime nao
        // inicializa. Resultado: laco infinito em 0x15dce0 (contador de callbacks com lixo).
        ps2_game_overrides::bindAddressHandler(runtime, 0x0015DC20u, "sceMpegAddStrCallback");
        ps2_game_overrides::bindAddressHandler(runtime, 0x0015D820u, "sceMpegDemuxPssRing");
        ps2_game_overrides::bindAddressHandler(runtime, 0x00159748u, "sceMpegIsEnd");
        ps2_game_overrides::bindAddressHandler(runtime, 0x00159758u, "sceMpegIsRefBuffEmpty");
        ps2_game_overrides::bindAddressHandler(runtime, 0x001595E0u, "sceMpegDelete");
        g_origPadSetup = runtime.lookupFunction(0x00114130u);
        runtime.replaceFunction(0x00114130u, &loggedPadSetup);
        g_origPadUpdate = runtime.lookupFunction(0x00113910u);
        runtime.replaceFunction(0x00113910u, &loggedPadUpdate);
        g_origMovEnq = runtime.lookupFunction(0x00101620u);
        runtime.replaceFunction(0x00101620u, &loggedMovEnq);
        g_origMovSlot = runtime.lookupFunction(0x001015B0u);
        runtime.replaceFunction(0x001015B0u, &countedMovSlot);
        g_origMovShow = runtime.lookupFunction(0x001052E0u);
        runtime.replaceFunction(0x001052E0u, &loggedMovShow);
        g_origMovPktCb = runtime.lookupFunction(0x00105120u);
        runtime.replaceFunction(0x00105120u, &loggedMovPktCb);
        g_origVif1Hndl = runtime.lookupFunction(0x00108D10u);
        runtime.replaceFunction(0x00108D10u, &loggedVif1Hndl);
        g_origVif1Pkt = runtime.lookupFunction(0x00108F00u);
        runtime.replaceFunction(0x00108F00u, &loggedVif1Pkt);
        g_origMovAudioReady = runtime.lookupFunction(0x00104430u);
        runtime.replaceFunction(0x00104430u, &loggedMovAudioReady);
        g_origMovAudioCb = runtime.lookupFunction(0x001046A0u);
        runtime.replaceFunction(0x001046A0u, &loggedMovAudioCb);
        g_origAdxEndDecode = runtime.lookupFunction(0x00127108u);
        if (g_origAdxEndDecode)
            runtime.replaceFunction(0x00127108u, &un5AdxEndDecode);
        g_origMovYield = runtime.lookupFunction(0x001007D0u);
        if (g_origMovYield)
            runtime.replaceFunction(0x001007D0u, &un5MovYield);
        if (std::getenv("PS2_UN5_STACKWATCH"))
        {
            g_un5StackWatch[0].orig = runtime.lookupFunction(g_un5StackWatch[0].addr);
            g_un5StackWatch[1].orig = runtime.lookupFunction(g_un5StackWatch[1].addr);
            g_un5StackWatch[2].orig = runtime.lookupFunction(g_un5StackWatch[2].addr);
            if (g_un5StackWatch[0].orig)
                runtime.replaceFunction(g_un5StackWatch[0].addr, &un5StackWatched<0>);
            if (g_un5StackWatch[1].orig)
                runtime.replaceFunction(g_un5StackWatch[1].addr, &un5StackWatched<1>);
            if (g_un5StackWatch[2].orig)
                runtime.replaceFunction(g_un5StackWatch[2].addr, &un5StackWatched<2>);
            g_un5StackWatch[3].orig = runtime.lookupFunction(g_un5StackWatch[3].addr);
            if (g_un5StackWatch[3].orig)
                runtime.replaceFunction(g_un5StackWatch[3].addr, &un5StackWatched<3>);
        }
        g_origScreenInit = runtime.lookupFunction(0x0010E670u);
        if (g_origScreenInit)
            runtime.replaceFunction(0x0010E670u, &un5ScreenInitLogged);
        g_origFlip = runtime.lookupFunction(0x00108320u);
        if (g_origFlip)
            runtime.replaceFunction(0x00108320u, &loggedFlip);
        g_origMovAudioFeed = runtime.lookupFunction(0x00100C20u);
        if (g_origMovAudioFeed)
            runtime.replaceFunction(0x00100C20u, &un5MovAudioFeed);
        g_origMovAudioCopy = runtime.lookupFunction(0x001008E0u);
        if (g_origMovAudioCopy)
            runtime.replaceFunction(0x001008E0u, &un5MovAudioCopy);
        g_origMpegIsEnd = runtime.lookupFunction(0x00159748u);
        if (g_origMpegIsEnd)
            runtime.replaceFunction(0x00159748u, &un5MpegIsEnd);
        g_origResetGraph = runtime.lookupFunction(0x0014F5C0u);
        if (g_origResetGraph)
            runtime.replaceFunction(0x0014F5C0u, &un5ResetGraph);
        g_origSetGsCrt = runtime.lookupFunction(0x0015E6A0u);
        if (g_origSetGsCrt)
            runtime.replaceFunction(0x0015E6A0u, &un5SetGsCrt);
        g_origSdRemote = runtime.lookupFunction(0x0016AEE8u);
        if (g_origSdRemote)
            runtime.replaceFunction(0x0016AEE8u, &un5SdRemote);
        g_origSetBgColor = runtime.lookupFunction(0x00107610u);
        if (g_origSetBgColor)
            runtime.replaceFunction(0x00107610u, &loggedSetBgColor);
        g_origFadeAdd = runtime.lookupFunction(0x00314620u);
        if (g_origFadeAdd)
            runtime.replaceFunction(0x00314620u, &loggedFadeAdd);
        g_origFadeUpdate = runtime.lookupFunction(0x00313DD0u);
        if (g_origFadeUpdate)
            runtime.replaceFunction(0x00313DD0u, &loggedFadeUpdate);
        g_origFadeDraw = runtime.lookupFunction(0x003141D0u);
        if (g_origFadeDraw)
            runtime.replaceFunction(0x003141D0u, &loggedFadeDraw);
        if (g_un5Diag)
        {
            g_orig1021d0 = runtime.lookupFunction(0x001021D0u);
            runtime.replaceFunction(0x001021D0u, &counted1021d0);
        }

        // Diagnostico: loga os erros do ROFS (montagem do DATA.CVM com a senha cc2fuku).
        g_origRfmaiError = runtime.lookupFunction(0x0011F9B0u);
        runtime.replaceFunction(0x0011F9B0u, &loggedRfmaiError);

        // Diagnostico: loga quando o leitor de DVD da CRI recusa um pedido por estar ocupado.
        g_origSrdReqRdDvd = runtime.lookupFunction(0x00140BA8u);
        runtime.replaceFunction(0x00140BA8u, &loggedSrdReqRdDvd);

        g_origSrdCreate = runtime.lookupFunction(0x00140A80u);
        runtime.replaceFunction(0x00140A80u, &loggedSrdCreate);
        g_origSrdDestroy = runtime.lookupFunction(0x00140B08u);
        runtime.replaceFunction(0x00140B08u, &loggedSrdDestroy);
        g_origDvCiExecServer = runtime.lookupFunction(0x00143040u);
        runtime.replaceFunction(0x00143040u, &countedDvCiExecServer);
        g_origDvCiExecHndl = runtime.lookupFunction(0x00142F78u);
        runtime.replaceFunction(0x00142F78u, &loggedDvCiExecHndl);
        g_origSrdExecServer = runtime.lookupFunction(0x001415E0u);
        runtime.replaceFunction(0x001415E0u, &countedSrdExecServer);

        if (const char *e = std::getenv("PS2_UN5_RTP"); e && e[0] == '1')
        {
            g_origRtp = runtime.lookupFunction(0x001538A8u);
            if (g_origRtp)
                runtime.replaceFunction(0x001538A8u, &un5RtpTraced);
            g_origRandRange = runtime.lookupFunction(0x001810D0u);
            if (g_origRandRange)
                runtime.replaceFunction(0x001810D0u, &un5RandRangeTraced);
            g_origStrAmp = runtime.lookupFunction(0x00217A20u);
            if (g_origStrAmp)
                runtime.replaceFunction(0x00217A20u, &un5StrAmpTraced);
            g_origStrAmp2 = runtime.lookupFunction(0x002AC820u);
            if (g_origStrAmp2)
                runtime.replaceFunction(0x002AC820u, &un5StrAmp2Traced);
        }

        // Diagnosticos antigos (sprites, desenho 3D, camera, angulos, trilhas de animacao, tempos): envolvem funcoes
        // quentes (sinf/cosf/dmul, matrizes, animacao) e gravam un5_axis.txt sem parar. Na luta a 60 fps custavam
        // uma boa parte da GameThread. PS2_UN5_DIAG=1 liga de novo.
        if (g_un5Diag)
        {
            g_origSpriteFlush = runtime.lookupFunction(0x001D1180u);
            runtime.replaceFunction(0x001D1180u, &loggedSpriteFlush);
            g_origSpriteMakePacketStr = runtime.lookupFunction(0x001D14D0u);
            runtime.replaceFunction(0x001D14D0u, &countedSpriteMakePacketStr);
            g_origSpriteSetPrim = runtime.lookupFunction(0x001D0F30u);
            runtime.replaceFunction(0x001D0F30u, &countedSpriteSetPrim);
            g_un5Draw[0].orig = runtime.lookupFunction(g_un5Draw[0].addr);
            runtime.replaceFunction(g_un5Draw[0].addr, &un5CountedDraw<0>);
            g_un5Draw[1].orig = runtime.lookupFunction(g_un5Draw[1].addr);
            runtime.replaceFunction(g_un5Draw[1].addr, &un5CountedDraw<1>);
            g_origVisTest = runtime.lookupFunction(0x00195AA0u);
            runtime.replaceFunction(0x00195AA0u, &loggedVisTest);
            g_origCamScreenSetup = runtime.lookupFunction(0x0010EEE0u);
            runtime.replaceFunction(0x0010EEE0u, &loggedCamScreenSetup);
            g_origVu0MulMatrix = runtime.lookupFunction(0x00152DD8u);
            runtime.replaceFunction(0x00152DD8u, &loggedVu0MulMatrix);

            un5InstallProf(runtime, std::make_index_sequence<kUn5ProfCount>{});
            un5InstallAng(runtime, std::make_index_sequence<kUn5AngCount>{});
            un5InstallTrack(runtime, std::make_index_sequence<sizeof(g_un5TrackFns) / sizeof(g_un5TrackFns[0])>{});
            g_origAnimInit1 = runtime.lookupFunction(0x001A8280u);
            if (g_origAnimInit1)
                runtime.replaceFunction(0x001A8280u, &un5AnimInit1);
            g_origAnimInit2 = runtime.lookupFunction(0x001BC1F0u);
            if (g_origAnimInit2)
                runtime.replaceFunction(0x001BC1F0u, &un5AnimInit2);
            g_origClipPlay = runtime.lookupFunction(0x001BF9A0u);
            if (g_origClipPlay)
                runtime.replaceFunction(0x001BF9A0u, &un5ClipPlay);
        }
        if (g_un5CcsLog)
        {
            g_origCcsLoad = runtime.lookupFunction(0x00116FE0u);
            if (g_origCcsLoad)
                runtime.replaceFunction(0x00116FE0u, &un5CcsLoad);
            g_origCmnLoad = runtime.lookupFunction(0x001EDD50u);
            if (g_origCmnLoad)
                runtime.replaceFunction(0x001EDD50u, &un5CmnLoad);
        }
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 overrides", "SLES_556.05", 0x00100008u, 0u, applyUn5Overrides);
