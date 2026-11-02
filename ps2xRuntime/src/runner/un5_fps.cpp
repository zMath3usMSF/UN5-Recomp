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
#include "ps2_runtime.h"
#include "../lib/ps2_video_settings.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

uint32_t ps2ForcedVideoMode();            // EeScheduler.cpp: 2 = NTSC forcado
void ps2SetVBlankOverrideUs(uint32_t us); // EeScheduler.cpp: periodo do vsync por cima do modo (0 = o do modo)

// Lido pelas funcoes com o patch de fps (gerado em src/overlays/PNACH_NTSC).
int g_un5FpsShift = 0;

namespace
{
    constexpr uint32_t kBtlModeAddr = 0x6C6D20u; // "BTL" no cabecalho do overlay da luta carregado
    constexpr uint32_t kUjManagerAddr = 0x617E2Cu; // gerenciador do Ultimate Jutsu (!= 0 durante o UJ)
    constexpr uint32_t kBattleStatusPtr = 0x617D20u; // ponteiro para o estado da luta (0 fora dela)
    constexpr uint32_t kTimerRateAddr = 0x6C532Cu; // desconto do relogio da luta por quadro
    constexpr uint32_t kTimerRateBase = 0x44444u;

    uint32_t g_disp = 0;      // objeto Disp (endereco do EE) da ultima chamada de Disp_SetVsyncsPerFrame
    uint32_t g_requested = 1; // vsyncs por quadro que o jogo pediu
    bool g_uj = false;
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

    bool inUltimateJutsu(const uint8_t *ram)
    {
        uint32_t mgr = 0;
        return btlLoaded(ram) && rd32(ram, kUjManagerAddr, mgr) && mgr != 0u;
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
        if (g_requested == 2u && g_uj)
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

    void apply(const State &s)
    {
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
            g_rdram[g_disp + 1u] = static_cast<uint8_t>(s.vsyncs);
        if (static_cast<int>(s.periodUs) != g_appliedUs)
        {
            ps2SetVBlankOverrideUs(s.periodUs);
            g_appliedUs = static_cast<int>(s.periodUs);
        }
        ps2VideoSettings().activeFps.store(s.fps, std::memory_order_relaxed);
    }

    void onVsync(PS2Runtime &, uint8_t *rdram, uint64_t)
    {
        g_rdram = rdram;
        const uint32_t st = battleStatus(rdram);
        if (st != g_battleStatus)
        {
            g_battleStatus = st;
            if (std::getenv("PS2_UN5_FPS_LOG"))
                std::fprintf(stderr, "[UN5 fps] estado da luta: %u\n", st);
        }
        g_battle = st != 0u;
        const bool uj = inUltimateJutsu(rdram);
        if (uj != g_uj)
        {
            g_uj = uj;
            if (g_requested == 2u && wantedFps() != 30)
                std::fprintf(stderr, "[UN5 fps] Ultimate Jutsu %s: %s\n", uj ? "comecou" : "terminou", uj ? "25 fps (PAL)" : "volta ao escolhido");
        }
        apply(current());
    }

    void applyUn5Fps(PS2Runtime &runtime)
    {
        if (ps2ForcedVideoMode() != 2u)
            return;
        g_rdram = runtime.memory().getRDRAM();
        ps2_game_overrides::addVsyncHook(&onVsync);
        std::fprintf(stderr, "[UN5 fps] ritmo de quadros pela janela do F1 (agora %d fps)\n", wantedFps());
    }
}

// Disp_SetVsyncsPerFrame (0x1076a0) com o patch: guarda o pedido e devolve o que vale agora.
uint32_t un5FpsVsyncsPerFrame(uint32_t disp, uint32_t requested)
{
    g_disp = disp & 0x01FFFFFFu;
    g_requested = requested;
    const State s = current();
    g_un5FpsShift = s.shift;
    return s.vsyncs;
}

PS2_REGISTER_GAME_OVERRIDE("UN5 fps", "SLES_556.05", 0x00100008u, 0u, applyUn5Fps);
