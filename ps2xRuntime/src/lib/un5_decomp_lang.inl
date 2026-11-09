// UN5: a TELA DE IDIOMA rodando com a logica do decomp (UN5-Decomp/src/system/cclangscreen.cpp e ccmisc3d.cpp).
// Incluido no fim de ps2_runtime.cpp. As funcoes abaixo substituem as recompiladas do ELF (replaceFunction) e fazem o que o
// codigo decompilado faz, lendo e escrevendo a memoria do jogo pelo rdram. Sprites, GS, VU1 e arquivos continuam sendo o
// codigo recompilado, chamado de dentro daqui.
//
// Cuidado com o escalonador: ele e cooperativo e, quando preempta, TODAS as molduras voltam ate ele (g_ps2GuestUnwinding) e a
// thread retoma em ctx->pc. Um codigo do host que chama uma funcao recompilada e segue em frente nao sobrevive a isso. Por
// isso a atualizacao da tela (func_003D0C60) e uma maquina de estados retomavel: calcula tudo primeiro, monta a lista de
// chamadas a funcoes recompiladas e as executa uma a uma com dispatchGuestBranch; o endereco de retorno de cada chamada
// e um endereco "continuacao" (kContAddr) que tambem e uma funcao do host e retoma a lista de onde parou (o estado fica numa
// tabela indexada pelo sp da funcao).
//
// Ligado so com PS2_UN5_DECOMP_LANG=1 (padrao: desligado, o jogo roda como sempre).
#include "game_overrides.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace
{
    constexpr uint32_t kContAddr = 0x005E6808u; // padding entre funcoes, dentro da tabela [0x100008, 0x5e6814)

    inline uint32_t rd32(const uint8_t *m, uint32_t a) { uint32_t v; std::memcpy(&v, m + (a & PS2_RAM_MASK), 4); return v; }
    inline int16_t rd16(const uint8_t *m, uint32_t a) { int16_t v; std::memcpy(&v, m + (a & PS2_RAM_MASK), 2); return v; }
    inline void wr16(uint8_t *m, uint32_t a, int16_t v) { std::memcpy(m + (a & PS2_RAM_MASK), &v, 2); }
    inline void wr32(uint8_t *m, uint32_t a, uint32_t v) { std::memcpy(m + (a & PS2_RAM_MASK), &v, 4); }

    std::atomic<uint32_t> g_calls[4];
    void note(int i, const char *name)
    {
        if (g_calls[i].fetch_add(1) == 0)
            std::fprintf(stderr, "[UN5 decomp] %s rodando com o codigo do decomp\n", name);
    }

    // 0x003D4110: idioma atual
    void ovLangGet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        note(0, "func_003D4110 (idioma atual)");
        setReturnU32(ctx, rd32(rdram, 0x00611C10u));
        ctx->pc = getRegU32(ctx, 31);
    }

    // 0x003D4000: grava o idioma (fora de 0..4 vira 0)
    void ovLangSet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        note(1, "func_003D4000 (grava o idioma)");
        int32_t lang = static_cast<int32_t>(getRegU32(ctx, 4));
        if (lang >= 0)
        {
            if (lang >= 5)
                lang = 0;
        }
        else
            lang = 0;
        wr32(rdram, 0x00611C10u, static_cast<uint32_t>(lang));
        ctx->pc = getRegU32(ctx, 31);
    }

    // ---- atualizacao da tela de idioma (retomavel) ----
    struct Call
    {
        uint32_t addr;
        uint32_t a0;
        uint32_t a1;
        float f[4];
        bool useF;
    };

    struct Frame
    {
        std::vector<Call> calls;
        size_t next = 0;
        uint32_t retPc = 0;
        uint32_t retRa = 0;
        uint32_t done = 0;
    };

    std::mutex g_framesMutex;
    std::map<uint32_t, Frame> g_frames; // chave: sp da funcao

    // Executa as chamadas pendentes. Devolve false se o escalonador preemptou (o chamador tambem volta).
    bool runCalls(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt, Frame &fr)
    {
        while (fr.next < fr.calls.size())
        {
            const Call c = fr.calls[fr.next++];
            ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(c.a0)));
            ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(c.a1)));
            if (c.useF)
                for (int i = 0; i < 4; ++i)
                    ctx->f[12 + i] = c.f[i];
            setReturnU32(ctx, 0);
            SET_GPR_U32(ctx, 31, kContAddr);
            ctx->pc = c.addr;
            if (!rt->dispatchGuestBranch(rdram, ctx, c.addr, 0x003D0C60u, kContAddr, PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                return false;
        }
        return true;
    }

    // Termina a funcao: devolve 'done' no $v0 e volta para quem chamou.
    void finish(R5900Context *ctx, Frame &fr)
    {
        setReturnU32(ctx, fr.done);
        SET_GPR_U32(ctx, 31, fr.retRa);
        ctx->pc = fr.retRa;
    }

    // Retoma depois que uma chamada preemptada terminou (o $ra dela era kContAddr).
    void ovLangCont(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t sp = getRegU32(ctx, 29);
        Frame *fr;
        {
            std::lock_guard<std::mutex> lock(g_framesMutex);
            auto it = g_frames.find(sp);
            if (it == g_frames.end())
            {
                std::fprintf(stderr, "[UN5 decomp] continuacao sem moldura (sp=%08x)\n", sp);
                return;
            }
            fr = &it->second;
        }
        if (!runCalls(rdram, ctx, rt, *fr))
            return;
        finish(ctx, *fr);
        std::lock_guard<std::mutex> lock(g_framesMutex);
        g_frames.erase(sp);
    }

    // 0x003D0C60: quadro da tela (direcional, X, animacao, desenho). Devolve 1 quando o idioma foi confirmado.
    void ovLangScreenUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        note(2, "func_003D0C60 (atualiza a tela de idioma)");
        const uint32_t self = getRegU32(ctx, 4);
        const int mode = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t pad = rd32(rdram, 0x00617AFCu);
        const uint32_t in = rd32(rdram, pad + 0x84u);
        Frame fr;
        fr.retRa = getRegU32(ctx, 31);
        fr.retPc = fr.retRa;
        auto call = [&](uint32_t addr, uint32_t a0, uint32_t a1 = 0) { fr.calls.push_back({addr, a0, a1, {0, 0, 0, 0}, false}); };
        auto callF = [&](uint32_t addr, uint32_t a0, uint32_t a1, float f12, float f13, float f14, float f15) {
            fr.calls.push_back({addr, a0, a1, {f12, f13, f14, f15}, true});
        };

        if (mode == 1)
            wr16(rdram, self + 0x1Cu, -0x333);
        const int v = rd16(rdram, self + 0x1Cu);
        if (v > 0)
        {
            wr16(rdram, self + 0x1Au, static_cast<int16_t>(rd16(rdram, self + 0x1Au) + v));
            if (rd16(rdram, self + 0x1Au) > 0x1000)
            {
                wr16(rdram, self + 0x1Au, 0x1000);
                wr16(rdram, self + 0x1Cu, 0);
            }
        }
        else if (v >= 0)
            wr16(rdram, self + 0x18u, static_cast<int16_t>((rd16(rdram, self + 0x18u) - 0x80) & 0xFFF));
        else
        {
            wr16(rdram, self + 0x1Au, static_cast<int16_t>(rd16(rdram, self + 0x1Au) + v));
            if (rd16(rdram, self + 0x1Au) < -0x1000)
            {
                wr16(rdram, self + 0x1Au, -0x1000);
                wr16(rdram, self + 0x1Cu, 0);
            }
        }
        const float prog = static_cast<float>(rd16(rdram, self + 0x1Au)) / 4096.0f;
        if (mode == 1 && rd16(rdram, self + 0x1Au) < 0)
        {
            setReturnU32(ctx, 0);
            ctx->pc = fr.retRa;
            return;
        }
        if (in & 0x1000u)
        {
            if (rd16(rdram, self + 0x1Eu) == 0)
                wr16(rdram, self + 0x1Eu, 4);
            else
                wr16(rdram, self + 0x1Eu, static_cast<int16_t>(rd16(rdram, self + 0x1Eu) - 1));
        }
        else if (in & 0x4000u)
        {
            wr16(rdram, self + 0x1Eu, static_cast<int16_t>((rd16(rdram, self + 0x1Eu) + 1) % 5));
        }
        else if (in & 0x40u)
        {
            const int sel = rd16(rdram, self + 0x1Eu);
            wr32(rdram, 0x00611C10u, rd32(rdram, 0x005BA4C0u + static_cast<uint32_t>(sel) * 4u)); // func_003D4000 (pura)
            fr.done = 1;
        }
        wr32(rdram, 0x00617AF4u, rd32(rdram, self));
        if (prog != 0.0f)
        {
            callF(0x001F1A00u, rd32(rdram, self + 4u), 0x005DD900u, 0.0f, 0.0f, 1.0f, 1.0f);
            for (int i = 0; i < 5; ++i)
            {
                const int sel = rd16(rdram, self + 0x1Eu);
                if (sel == i)
                    callF(0x001F1A00u, rd32(rdram, self + 8u), 0x005DD920u + i * 0x18u + 0x78u,
                          static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA548u + i * 8u))),
                          static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA54Cu + i * 8u))), 1.0f, 1.0f);
                else
                    callF(0x001F1A00u, rd32(rdram, self + 0xCu), 0x005DD920u + i * 0x18u,
                          static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA520u + i * 8u))),
                          static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA524u + i * 8u))), 1.0f, 1.0f);
            }
            const int sel = rd16(rdram, self + 0x1Eu);
            callF(0x001F1A00u, rd32(rdram, self + 0x10u), 0x005BA500u, 30.0f,
                  static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA54Cu + static_cast<uint32_t>(sel) * 8u))), 1.0f, 1.0f);
        }
        call(0x001D1180u, rd32(rdram, self + 4u));
        call(0x001D1180u, rd32(rdram, self + 0x10u));
        call(0x001D1180u, rd32(rdram, self + 8u));
        call(0x001D1180u, rd32(rdram, self + 0xCu));

        const uint32_t sp = getRegU32(ctx, 29);
        Frame *slot;
        {
            std::lock_guard<std::mutex> lock(g_framesMutex);
            slot = &(g_frames[sp] = std::move(fr));
        }
        if (!runCalls(rdram, ctx, rt, *slot))
            return; // preemptado: ovLangCont continua
        finish(ctx, *slot);
        std::lock_guard<std::mutex> lock(g_framesMutex);
        g_frames.erase(sp);
    }

    void applyUn5DecompLang(PS2Runtime &runtime)
    {
        const char *e = std::getenv("PS2_UN5_DECOMP_LANG");
        if (!e || e[0] != '1')
            return;
        runtime.replaceFunction(0x003D4110u, &ovLangGet);
        runtime.replaceFunction(0x003D4000u, &ovLangSet);
        runtime.replaceFunction(0x003D0C60u, &ovLangScreenUpdate);
        runtime.replaceFunction(kContAddr, &ovLangCont);
        std::fprintf(stderr, "[UN5 decomp] tela de idioma com a logica do decomp ligada (PS2_UN5_DECOMP_LANG=1)\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 decomp lang", "SLES_556.05", 0x00100008u, 0u, applyUn5DecompLang);
