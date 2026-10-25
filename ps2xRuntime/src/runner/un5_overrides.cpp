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
extern void (*g_un5DiagLog)(const char *line); // MPEG.cpp
extern std::atomic<uint32_t> g_ps2VBlankPeriodUs; // EeScheduler.cpp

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

    void loggedVu0MulMatrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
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
        if (g_padLogCount >= 200u || (before == after && tag[0] == 's'))
            return;
        ++g_padLogCount;
        auto b = [&](uint32_t off) { return static_cast<unsigned>(rdram[(obj + off) & PS2_RAM_MASK]); };
        std::fprintf(stderr, "[UN5 pad] %s obj=0x%x porta=%u slot=%u estado 0x%02x->0x%02x modo(+42)=%u +41=%u data=%02x %02x %02x %02x botoes(+64)=0x%x terminou=%d\n",
                     tag, obj, b(0x47), b(0x48), before, after, b(0x42), b(0x41), b(8), b(9), b(10), b(11),
                     rdU32(rdram, obj + 0x64u), 1);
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
    PS2Runtime::RecompiledFunction g_origFlip = nullptr;
    void loggedFlip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2NoteGameFrame();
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
            un5SomTxt("RITMO 60 quadros em %.0f ms vsyncs=%llu flip=%.0f ms video mostrados=%u descartados=%u", spanMs,
                      static_cast<unsigned long long>(tick - lastTick), busyMs, shown, dropped);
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

    void applyUn5Overrides(PS2Runtime &runtime)
    {
        g_un5DiagLog = [](const char *line) { un5SomTxt("%s", line); };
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
        g_orig1021d0 = runtime.lookupFunction(0x001021D0u);
        runtime.replaceFunction(0x001021D0u, &counted1021d0);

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
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 overrides", "SLES_556.05", 0x00100008u, 0u, applyUn5Overrides);
