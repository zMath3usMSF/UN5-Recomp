// [diag] Watchpoint de hardware (DR0) numa palavra da RAM do EE, so para escritas da thread do EE.
//   PS2_WATCH_ADDR=b6fce0   endereco do EE (hex)
//   PS2_WATCH_VAL=d5a710    opcional: quando a palavra recebe esse valor, imprime as ultimas escritas
// Cada escrita guarda o pc/ra/sp do jogo (o codigo gerado poe ctx->pc antes de cada instrucao) e o RIP do host.
// Feito para o travamento "pc no heap" do UN5 (ra salvo na pilha trocado por um endereco do heap).
#include "ps2_runtime.h"

#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

R5900Context *volatile g_ps2WatchCtx = nullptr; // contexto do jogo rodando agora (EeScheduler::run)

#ifdef _WIN32
namespace
{
    constexpr DWORD kInstallCode = 0xE0505357u; // excecao propria para pegar o CONTEXT da thread do EE
    volatile uint32_t *g_watchHost = nullptr;
    uint32_t g_watchGuest = 0;
    uint32_t g_watchVal = 0;
    bool g_hasVal = false;
    uint32_t g_hits = 0;
    uint32_t g_reports = 0;

    struct Hit
    {
        uint32_t value, pc, ra, sp;
        uint64_t rip;
    };
    Hit g_ring[16] = {};
    uint32_t g_ringPos = 0;
    bool g_handlerAdded = false;
    uint32_t g_pcs[64] = {}; // pcs distintos que escreveram (ps2WatchArm)
    uint32_t g_pcCount = 0;
    bool g_logPcs = false;
    bool g_watchRead = false; // ps2WatchArmRW: leituras tambem (RW0=11)

    LONG CALLBACK watchHandler(EXCEPTION_POINTERS *info)
    {
        const DWORD code = info->ExceptionRecord->ExceptionCode;
        CONTEXT *c = info->ContextRecord;
        if (code == kInstallCode)
        {
            c->Dr0 = reinterpret_cast<DWORD64>(g_watchHost);
            // L0=1, RW0=01 (escrita), LEN0=11 (4 bytes)
            c->Dr7 = (c->Dr7 & ~0xF0003ull) | 0x1ull | ((g_watchRead ? 0x3ull : 0x1ull) << 16) | (0x3ull << 18);
            c->ContextFlags |= CONTEXT_DEBUG_REGISTERS; // sem isso o NtContinue ignora os DR
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (code != EXCEPTION_SINGLE_STEP || !(c->Dr6 & 1u))
            return EXCEPTION_CONTINUE_SEARCH;
        c->Dr6 = 0;
        const uint32_t value = *g_watchHost;
        Hit h{};
        h.value = value;
        h.rip = c->Rip;
        if (R5900Context *ctx = g_ps2WatchCtx)
        {
            h.pc = ctx->pc;
            h.ra = getRegU32(ctx, 31);
            h.sp = getRegU32(ctx, 29);
        }
        g_ring[g_ringPos++ & 15u] = h;
        ++g_hits;
        if (g_logPcs && g_pcCount < 32u)
        {
            bool seen = false;
            for (uint32_t k = 0; k < g_pcCount; ++k)
                seen = seen || g_pcs[k] == h.pc;
            if (!seen)
            {
                g_pcs[g_pcCount++] = h.pc;
                std::fprintf(stderr, "[EE watch] novo pc escrevendo %08x: pc=%08x ra=%08x valor=%08x (escrita #%u)\n", g_watchGuest, h.pc, h.ra,
                             value, g_hits);
            }
        }
        if (g_hits == 1u || (g_hits & (g_hits - 1u)) == 0u && g_hits >= 1024u)
            std::fprintf(stderr, "[EE watch] escrita #%u: valor=%08x pc=%08x ra=%08x sp=%08x\n", g_hits, value, h.pc, h.ra, h.sp);
        if (g_hasVal && value == g_watchVal && g_reports < 4u)
        {
            ++g_reports;
            std::fprintf(stderr, "[EE watch] %08x <- %08x (escrita #%u). Ultimas escritas (mais antiga primeiro):\n", g_watchGuest, value, g_hits);
            for (uint32_t k = 0; k < 16u; ++k)
            {
                const Hit &r = g_ring[(g_ringPos + k) & 15u];
                if (!r.rip)
                    continue;
                std::fprintf(stderr, "[EE watch]   valor=%08x pc=%08x ra=%08x sp=%08x rip=%016llx\n", r.value, r.pc, r.ra, r.sp,
                             static_cast<unsigned long long>(r.rip));
            }
            std::fflush(stderr);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
}
#endif

// Chamado na thread do EE (EeScheduler::run) antes de rodar o jogo.
void ps2WatchInstall(uint8_t *rdram)
{
#ifdef _WIN32
    const char *a = std::getenv("PS2_WATCH_ADDR");
    if (!a || !a[0] || !rdram)
        return;
    g_watchGuest = static_cast<uint32_t>(std::strtoul(a, nullptr, 16)) & PS2_RAM_MASK & ~3u;
    if (const char *v = std::getenv("PS2_WATCH_VAL"); v && v[0])
    {
        g_watchVal = static_cast<uint32_t>(std::strtoul(v, nullptr, 16));
        g_hasVal = true;
    }
    g_watchHost = reinterpret_cast<volatile uint32_t *>(rdram + g_watchGuest);
    AddVectoredExceptionHandler(1, watchHandler);
    g_handlerAdded = true;
    RaiseException(kInstallCode, 0, 0, nullptr);
    std::fprintf(stderr, "[EE watch] watchpoint em %08x (host %p)%s\n", g_watchGuest, (void *)g_watchHost, g_hasVal ? "" : " sem valor alvo");
#else
    (void)rdram;
#endif
}

// Arma o watchpoint agora num endereco do EE (na thread que chama, a do EE) e imprime cada pc novo que escreve nele.
void ps2WatchArm(uint8_t *rdram, uint32_t guestAddr)
{
#ifdef _WIN32
    g_watchRead = false;
    if (!rdram)
        return;
    g_watchGuest = guestAddr & PS2_RAM_MASK & ~3u;
    g_watchHost = reinterpret_cast<volatile uint32_t *>(rdram + g_watchGuest);
    g_logPcs = true;
    g_pcCount = 0;
    if (!g_handlerAdded)
    {
        AddVectoredExceptionHandler(1, watchHandler);
        g_handlerAdded = true;
    }
    RaiseException(kInstallCode, 0, 0, nullptr);
    std::fprintf(stderr, "[EE watch] armado em %08x\n", g_watchGuest);
#else
    (void)rdram;
    (void)guestAddr;
#endif
}

// Como ps2WatchArm, mas pega leituras tambem: imprime cada pc novo que le ou escreve a palavra.
void ps2WatchArmRW(uint8_t *rdram, uint32_t guestAddr)
{
    ps2WatchArm(rdram, guestAddr);
#ifdef _WIN32
    g_watchRead = true;
    RaiseException(kInstallCode, 0, 0, nullptr);
#endif
}
