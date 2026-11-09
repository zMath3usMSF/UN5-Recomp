// UN5: a TELA DE IDIOMA rodando com a logica do decomp (UN5-Decomp/src/system/cclangscreen.cpp, ccmisc3d.cpp, cclang.cpp).
// Incluido no fim de ps2_runtime.cpp. As funcoes abaixo substituem as recompiladas do ELF (replaceFunction) e fazem o que o
// codigo decompilado faz, lendo e escrevendo a memoria do jogo pelo rdram. Sprites, GS, VU1 e arquivos continuam sendo o
// codigo recompilado, chamado de dentro daqui.
//
// Cuidado com o escalonador: ele e cooperativo e, quando preempta, TODAS as molduras voltam ate ele (g_ps2GuestUnwinding) e a
// thread retoma em ctx->pc. Um codigo do host que chama uma funcao recompilada e segue em frente nao sobrevive a isso. Por
// isso cada funcao que chama codigo do jogo e uma maquina de estados retomavel: uma lista de "passos"; cada passo mexe na
// memoria do jogo e pode pedir UMA chamada a uma funcao recompilada (dispatchGuestBranch, como o codigo gerado). O endereco
// de retorno da chamada e kContAddr, que tambem e uma funcao do host e retoma a lista de onde parou; o estado fica numa
// tabela indexada pelo sp da funcao.
//
// Ligado so com PS2_UN5_DECOMP_LANG=1 (padrao: desligado, o jogo roda como sempre).
#include "game_overrides.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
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
    inline uint32_t fbits(float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; }

    std::atomic<uint32_t> g_calls[8];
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

    // ---- maquina de estados retomavel ----
    struct Call
    {
        uint32_t addr = 0;
        uint32_t a0 = 0;
        uint32_t a1 = 0;
        uint32_t a2 = 0;
        float f[4] = {0, 0, 0, 0};
        bool useF = false;
    };

    struct Frame;
    using Step = std::function<bool(Frame &, Call &)>; // true = pede a chamada 'Call'

    struct Frame
    {
        std::vector<Step> steps;
        size_t next = 0;
        uint32_t lastV0 = 0; // $v0 da ultima chamada
        uint32_t L[6] = {0, 0, 0, 0, 0, 0}; // locais dos passos
        uint32_t retRa = 0;
        uint32_t result = 0; // $v0 ao terminar
    };

    std::mutex g_framesMutex;
    std::map<uint32_t, Frame> g_frames; // chave: sp da funcao

    // Executa os passos pendentes. Devolve false se o escalonador preemptou (quem chamou tambem volta).
    bool runFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt, Frame &fr)
    {
        while (fr.next < fr.steps.size())
        {
            Call c;
            if (!fr.steps[fr.next++](fr, c))
                continue;
            ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(c.a0)));
            ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(c.a1)));
            ctx->r[6] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(c.a2)));
            if (c.useF)
                for (int i = 0; i < 4; ++i)
                    ctx->f[12 + i] = c.f[i];
            setReturnU32(ctx, 0);
            SET_GPR_U32(ctx, 31, kContAddr);
            ctx->pc = c.addr;
            if (!rt->dispatchGuestBranch(rdram, ctx, c.addr, 0x003D0C60u, kContAddr, PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                return false;
            fr.lastV0 = getRegU32(ctx, 2);
        }
        return true;
    }

    void finish(R5900Context *ctx, Frame &fr)
    {
        setReturnU32(ctx, fr.result);
        SET_GPR_U32(ctx, 31, fr.retRa);
        ctx->pc = fr.retRa;
    }

    // Retoma depois que uma chamada preemptada terminou (o $ra dela era kContAddr).
    void ovCont(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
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
        fr->lastV0 = getRegU32(ctx, 2);
        if (!runFrame(rdram, ctx, rt, *fr))
            return;
        finish(ctx, *fr);
        std::lock_guard<std::mutex> lock(g_framesMutex);
        g_frames.erase(sp);
    }

    // Instala o Frame (indexado pelo sp) e o executa; 'ret' vira o $v0 final.
    void startFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt, Frame &&fr)
    {
        const uint32_t sp = getRegU32(ctx, 29);
        fr.retRa = getRegU32(ctx, 31);
        Frame *slot;
        {
            std::lock_guard<std::mutex> lock(g_framesMutex);
            slot = &(g_frames[sp] = std::move(fr));
        }
        if (!runFrame(rdram, ctx, rt, *slot))
            return; // preemptado: ovCont continua
        finish(ctx, *slot);
        std::lock_guard<std::mutex> lock(g_framesMutex);
        g_frames.erase(sp);
    }

    // Passo que so chama uma funcao com argumentos fixos.
    Step stepCall(uint32_t addr, uint32_t a0, uint32_t a1 = 0, uint32_t a2 = 0)
    {
        return [=](Frame &, Call &c) { c.addr = addr; c.a0 = a0; c.a1 = a1; c.a2 = a2; return true; };
    }

    // ---- 0x003D3DC0: indice interno do idioma do console ----
    void ovLangFromConsole(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        note(2, "func_003D3DC0 (idioma do console)");
        Frame fr;
        fr.steps.push_back(stepCall(0x0014EF80u, 0)); // sceScfGetLanguage
        fr.steps.push_back([](Frame &f, Call &) {
            switch (static_cast<int32_t>(f.lastV0))
            {
            case 2: f.result = 1; break;
            case 4: f.result = 2; break;
            case 3: f.result = 4; break;
            case 5: f.result = 3; break;
            default: f.result = 0; break;
            }
            return false;
        });
        startFrame(rdram, ctx, rt, std::move(fr));
    }

    // ---- 0x003D09D0: monta a tela (controle de camada + 4 sprites) e escolhe a opcao inicial ----
    // Passos para criar um sprite: new(0xF8) -> [construtor] -> grava em self+off -> SetPrim -> textura -> camada.
    void addSprite(Frame &fr, uint8_t *rdram, uint32_t self, uint32_t off, uint32_t primA, uint32_t primB)
    {
        fr.steps.push_back(stepCall(0x001176C0u, 0xF8u));
        fr.steps.push_back([](Frame &f, Call &c) {
            f.L[2] = f.lastV0; // s
            f.L[3] = 0;
            if (f.L[2])
            {
                c.addr = 0x001D0E10u;
                c.a0 = f.L[2];
                f.L[3] = 1;
                return true;
            }
            return false;
        });
        fr.steps.push_back([=](Frame &f, Call &c) {
            if (f.L[3])
                f.L[2] = f.lastV0;
            wr32(rdram, self + off, f.L[2]);
            c.addr = 0x001D0F30u; // SetPrim
            c.a0 = f.L[2];
            c.a1 = primA;
            c.a2 = primB;
            return true;
        });
        fr.steps.push_back([](Frame &f, Call &c) {
            c.addr = 0x001D2940u;
            c.a0 = f.L[2];
            c.a1 = f.L[1]; // textura
            c.a2 = 1;
            return true;
        });
        fr.steps.push_back([=](Frame &f, Call &) {
            wr32(rdram, f.L[2] + 0xD0u, rd32(rdram, self));
            return false;
        });
    }

    void ovLangScreenCtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        note(3, "func_003D09D0 (cria a tela de idioma)");
        const uint32_t self = getRegU32(ctx, 4);
        Frame fr;
        fr.result = self;
        fr.steps.push_back(stepCall(0x001176C0u, 0x40u)); // camada de controle
        fr.steps.push_back([](Frame &f, Call &c) {
            f.L[0] = f.lastV0; // ctl
            if (!f.L[0])
                return false;
            c.addr = 0x00110550u;
            c.a0 = f.L[0] + 8u;
            return true;
        });
        fr.steps.push_back([=](Frame &f, Call &c) {
            if (!f.L[0])
                return false;
            wr32(rdram, f.L[0] + 0x28u, 0);
            wr32(rdram, f.L[0] + 0x2Cu, 0);
            c.addr = 0x0010A360u;
            c.a0 = f.L[0];
            c.a1 = 0x180u;
            c.a2 = 0u;
            return true;
        });
        fr.steps.push_back([=](Frame &f, Call &c) {
            wr32(rdram, self + 0x00u, f.L[0]);
            wr32(rdram, self + 0x08u, 0);
            wr32(rdram, self + 0x0Cu, 0);
            wr16(rdram, self + 0x18u, 0x1000);
            if (!rd32(rdram, 0x00617EF4u))
            {
                f.L[4] = 1; // sem arquivo de sprites: pula a criacao
                return false;
            }
            c.addr = 0x001AC950u;
            c.a0 = rd32(rdram, 0x00617EF4u);
            c.a1 = 0x005BA4D8u;
            c.a2 = 0u;
            return true;
        });
        // Os passos de sprite so valem se havia o arquivo; checamos com f.L[4] dentro do primeiro passo de cada grupo.
        auto guarded = [](Step s) -> Step {
            return [s](Frame &f, Call &c) { return f.L[4] ? false : s(f, c); };
        };
        auto setTex = [](Frame &f, Call &) { f.L[1] = f.lastV0; return false; };
        fr.steps.push_back(guarded(setTex));
        struct Spr { uint32_t off, a, b; };
        const Spr sprites[] = {{4, 1, 0}, {8, 5, 0}, {0x10, 1, 1}};
        for (const Spr &sp : sprites)
        {
            Frame tmp;
            addSprite(tmp, rdram, self, sp.off, sp.a, sp.b);
            for (Step &s : tmp.steps)
                fr.steps.push_back(guarded(std::move(s)));
        }
        fr.steps.push_back(guarded([=](Frame &f, Call &c) {
            (void)f;
            c.addr = 0x001AC950u;
            c.a0 = rd32(rdram, 0x00617EF4u);
            c.a1 = 0x005BA4E8u;
            c.a2 = 0u;
            return true;
        }));
        fr.steps.push_back(guarded(setTex));
        {
            Frame tmp;
            addSprite(tmp, rdram, self, 0xC, 5, 0);
            for (Step &s : tmp.steps)
                fr.steps.push_back(guarded(std::move(s)));
        }
        fr.steps.push_back([=](Frame &, Call &) {
            wr16(rdram, self + 0x1Cu, 0x333);
            wr16(rdram, self + 0x1Au, 0);
            wr16(rdram, self + 0x20u, 0);
            wr32(rdram, self + 0x24u, fbits(100.0f));
            wr32(rdram, self + 0x30u, fbits(50.0f));
            wr32(rdram, self + 0x34u, fbits(50.0f));
            wr32(rdram, self + 0x28u, 0);
            wr32(rdram, self + 0x2Cu, 0);
            return false;
        });
        fr.steps.push_back(stepCall(0x0014EF80u, 0)); // sceScfGetLanguage (func_003D3DC0 inline: nao aninha override com override)
        fr.steps.push_back([=](Frame &f, Call &) {
            uint32_t idx;
            switch (static_cast<int32_t>(f.lastV0))
            {
            case 2: idx = 1; break;
            case 4: idx = 2; break;
            case 3: idx = 4; break;
            case 5: idx = 3; break;
            default: idx = 0; break;
            }
            wr16(rdram, self + 0x1Eu, static_cast<int16_t>(rd32(rdram, 0x005BA4A0u + idx * 4u)));
            wr32(rdram, self + 0x14u, 1);
            return false;
        });
        startFrame(rdram, ctx, rt, std::move(fr));
    }

    // ---- 0x003D0C60: quadro da tela (direcional, X, animacao, desenho). Devolve 1 quando o idioma foi confirmado ----
    void ovLangScreenUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        note(4, "func_003D0C60 (atualiza a tela de idioma)");
        const uint32_t self = getRegU32(ctx, 4);
        const int mode = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t pad = rd32(rdram, 0x00617AFCu);
        const uint32_t in = rd32(rdram, pad + 0x84u);
        Frame fr;
        auto call = [&](uint32_t addr, uint32_t a0) { fr.steps.push_back(stepCall(addr, a0)); };
        auto callF = [&](uint32_t addr, uint32_t a0, uint32_t a1, float f12, float f13, float f14, float f15) {
            fr.steps.push_back([=](Frame &, Call &c) {
                c.addr = addr; c.a0 = a0; c.a1 = a1;
                c.f[0] = f12; c.f[1] = f13; c.f[2] = f14; c.f[3] = f15; c.useF = true;
                return true;
            });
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
            ctx->pc = getRegU32(ctx, 31);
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
            fr.result = 1;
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
        startFrame(rdram, ctx, rt, std::move(fr));
    }

    void applyUn5DecompLang(PS2Runtime &runtime)
    {
        const char *e = std::getenv("PS2_UN5_DECOMP_LANG");
        if (!e || e[0] != '1')
            return;
        runtime.replaceFunction(0x003D4110u, &ovLangGet);
        runtime.replaceFunction(0x003D4000u, &ovLangSet);
        runtime.replaceFunction(0x003D3DC0u, &ovLangFromConsole);
        runtime.replaceFunction(0x003D09D0u, &ovLangScreenCtor);
        runtime.replaceFunction(0x003D0C60u, &ovLangScreenUpdate);
        runtime.replaceFunction(kContAddr, &ovCont);
        std::fprintf(stderr, "[UN5 decomp] tela de idioma com a logica do decomp ligada (PS2_UN5_DECOMP_LANG=1)\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 decomp lang", "SLES_556.05", 0x00100008u, 0u, applyUn5DecompLang);
