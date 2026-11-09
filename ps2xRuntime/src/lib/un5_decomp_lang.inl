// UN5: a TELA DE IDIOMA rodando com a logica do decomp (UN5-Decomp/src/system/cclangscreen.cpp, ccmisc3d.cpp, cclang.cpp).
// As funcoes abaixo substituem as recompiladas do ELF (replaceFunction) e fazem o que o codigo decompilado faz, lendo e
// escrevendo a memoria do jogo pelo rdram. O resto (sprites, GS, VU1, arquivos) continua o codigo recompilado, que e chamado
// de dentro daqui. Ligado so com PS2_UN5_DECOMP_LANG=1 (padrao: desligado, o jogo roda como sempre).
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
    PS2Runtime *g_rt = nullptr;
    PS2Runtime::RecompiledFunction g_origUpdate = nullptr;
    bool g_passthrough = false; // PS2_UN5_DECOMP_LANG=2: so repassa para a funcao recompilada (teste do mecanismo)

    inline uint32_t rd32(const uint8_t *m, uint32_t a) { uint32_t v; std::memcpy(&v, m + (a & PS2_RAM_MASK), 4); return v; }
    inline int16_t rd16(const uint8_t *m, uint32_t a) { int16_t v; std::memcpy(&v, m + (a & PS2_RAM_MASK), 2); return v; }
    inline void wr32(uint8_t *m, uint32_t a, uint32_t v) { std::memcpy(m + (a & PS2_RAM_MASK), &v, 4); }
    inline void wr16(uint8_t *m, uint32_t a, int16_t v) { std::memcpy(m + (a & PS2_RAM_MASK), &v, 2); }

    // Chama uma funcao recompilada do jogo a partir do codigo do host. Usa o proprio contexto (como os outros overrides) e
    // restaura os registradores de argumento/retorno ao final.
    struct Guest
    {
        uint8_t *rdram;
        R5900Context *ctx;
        PS2Runtime *rt;

        uint32_t call(uint32_t addr, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0)
        {
            static std::atomic<uint32_t> traced{0};
            const bool tr = traced.fetch_add(1) < 40;
            if (tr)
                std::fprintf(stderr, "[UN5 decomp] chama 0x%08x a0=%08x a1=%08x\n", addr, a0, a1);
            const __m128i ra = ctx->r[31];
            const __m128i sp = ctx->r[29];
            ctx->r[4] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(a0)));
            ctx->r[5] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(a1)));
            ctx->r[6] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(a2)));
            ctx->r[7] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(a3)));
            ctx->r[31] = _mm_set_epi64x(0, 0x00100008);
            ctx->pc = addr;
            PS2Runtime::RecompiledFunction fn = rt->lookupFunction(addr);
            if (fn)
                fn(rdram, ctx, rt);
            const uint32_t v0 = getRegU32(ctx, 2);
            if (tr)
                std::fprintf(stderr, "[UN5 decomp]   voltou 0x%08x v0=%08x\n", addr, v0);
            ctx->r[31] = ra;
            ctx->r[29] = sp;
            return v0;
        }

        // Igual a call(), com os argumentos de ponto flutuante f12-f15 (convencao do MWCPS2).
        uint32_t callF(uint32_t addr, uint32_t a0, uint32_t a1, float f12, float f13, float f14, float f15)
        {
            ctx->f[12] = f12;
            ctx->f[13] = f13;
            ctx->f[14] = f14;
            ctx->f[15] = f15;
            return call(addr, a0, a1);
        }
    };

    inline void ret(R5900Context *ctx, uint32_t v0)
    {
        setReturnU32(ctx, v0);
        ctx->pc = getRegU32(ctx, 31);
    }

    std::atomic<uint32_t> g_calls[8];
    void note(int i, const char *name)
    {
        if (g_calls[i].fetch_add(1) == 0)
            std::fprintf(stderr, "[UN5 decomp] %s rodando com o codigo do decomp\n", name);
    }


    void dumpState(const char *tag, const uint8_t *rdram, uint32_t self, uint32_t v0)
    {
        static std::atomic<uint32_t> n{0};
        const uint32_t k = n.fetch_add(1);
        if (k >= 12)
            return;
        std::fprintf(stderr, "[ESTADO %s #%u] v0=%u self:", tag, k, v0);
        for (uint32_t o = 0x14; o <= 0x38; o += 4)
            std::fprintf(stderr, " %08x", rd32(rdram, self + o));
        const uint32_t sp = rd32(rdram, self + 4);
        std::fprintf(stderr, " | spr4 +0x20=%08x +0x24=%08x +0x2c=%08x +0xd0=%08x +0xd4=%08x\n", rd32(rdram, sp + 0x20), rd32(rdram, sp + 0x24), rd32(rdram, sp + 0x2C), rd32(rdram, sp + 0xD0), rd32(rdram, sp + 0xD4));
    }

    // 0x003D4110: idioma atual
    void ovLangGet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        note(0, "func_003D4110 (idioma atual)");
        ret(ctx, rd32(rdram, 0x00611C10u));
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

    // 0x003D3DC0: indice interno do idioma do console
    void ovLangFromConsole(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        note(2, "func_003D3DC0 (idioma do console)");
        Guest g{rdram, ctx, rt};
        int r = static_cast<int32_t>(g.call(0x0014EF80u)); // sceScfGetLanguage
        int idx;
        switch (r)
        {
        case 2: idx = 1; break;
        case 4: idx = 2; break;
        case 3: idx = 4; break;
        case 5: idx = 3; break;
        default: idx = 0; break;
        }
        ret(ctx, static_cast<uint32_t>(idx));
    }

    // 0x003D09D0: monta a tela (controle de camada + 4 sprites) e escolhe a opcao inicial
    void ovLangScreenCtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        note(3, "func_003D09D0 (cria a tela de idioma)");
        Guest g{rdram, ctx, rt};
        const uint32_t self = getRegU32(ctx, 4);
        auto newSprite = [&]() -> uint32_t {
            uint32_t s = g.call(0x001176C0u, 0xF8u);
            if (s)
                s = g.call(0x001D0E10u, s);
            return s;
        };
        uint32_t ctl = g.call(0x001176C0u, 0x40u);
        if (ctl)
        {
            g.call(0x00110550u, ctl + 8u);
            wr32(rdram, ctl + 0x28u, 0);
            wr32(rdram, ctl + 0x2Cu, 0);
            g.call(0x0010A360u, ctl, 0x180u, 0u);
        }
        wr32(rdram, self + 0x00u, ctl);
        wr32(rdram, self + 0x08u, 0);
        wr32(rdram, self + 0x0Cu, 0);
        wr16(rdram, self + 0x18u, 0x1000);
        if (rd32(rdram, 0x00617EF4u))
        {
            uint32_t tex = g.call(0x001AC950u, rd32(rdram, 0x00617EF4u), 0x005BA4D8u, 0u);
            uint32_t s = newSprite();
            wr32(rdram, self + 4u, s);
            g.call(0x001D0F30u, s, 1u, 0u);
            g.call(0x001D2940u, s, tex, 1u);
            wr32(rdram, s + 0xD0u, rd32(rdram, self));
            s = newSprite();
            wr32(rdram, self + 8u, s);
            g.call(0x001D0F30u, s, 5u, 0u);
            g.call(0x001D2940u, s, tex, 1u);
            wr32(rdram, s + 0xD0u, rd32(rdram, self));
            s = newSprite();
            wr32(rdram, self + 0x10u, s);
            g.call(0x001D0F30u, s, 1u, 1u);
            g.call(0x001D2940u, s, tex, 1u);
            wr32(rdram, s + 0xD0u, rd32(rdram, self));
            tex = g.call(0x001AC950u, rd32(rdram, 0x00617EF4u), 0x005BA4E8u, 0u);
            s = newSprite();
            wr32(rdram, self + 0xCu, s);
            g.call(0x001D0F30u, s, 5u, 0u);
            g.call(0x001D2940u, s, tex, 1u);
            wr32(rdram, s + 0xD0u, rd32(rdram, self));
        }
        wr16(rdram, self + 0x1Cu, 0x333);
        wr16(rdram, self + 0x1Au, 0);
        wr16(rdram, self + 0x20u, 0);
        const float f100 = 100.0f, f50 = 50.0f;
        uint32_t b;
        std::memcpy(&b, &f100, 4);
        wr32(rdram, self + 0x24u, b);
        std::memcpy(&b, &f50, 4);
        wr32(rdram, self + 0x30u, b);
        wr32(rdram, self + 0x34u, b);
        wr32(rdram, self + 0x28u, 0);
        wr32(rdram, self + 0x2Cu, 0);
        const uint32_t idx = g.call(0x003D3DC0u); // (passa pelo override acima)
        wr16(rdram, self + 0x1Eu, static_cast<int16_t>(rd32(rdram, 0x005BA4A0u + idx * 4u)));
        wr32(rdram, self + 0x14u, 1);
        ret(ctx, self);
    }

    // 0x003D0C60: quadro da tela (direcional, X, animacao, desenho). Devolve 1 quando o idioma foi confirmado.
    void ovLangScreenUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (g_passthrough)
        {
            const uint32_t selfP = getRegU32(ctx, 4);
            g_origUpdate(rdram, ctx, rt);
            dumpState("pass", rdram, selfP, getRegU32(ctx, 2));
            return;
        }
        note(4, "func_003D0C60 (atualiza a tela de idioma)");
        {
            static std::atomic<uint32_t> n{0};
            const uint32_t k = n.fetch_add(1);
            if (k < 30 || (k % 300) == 0)
                std::fprintf(stderr, "[UN5 decomp] update #%u self=%08x modo=%d\n", k, getRegU32(ctx, 4), static_cast<int>(getRegU32(ctx, 5)));
        }
        Guest g{rdram, ctx, rt};
        const uint32_t self = getRegU32(ctx, 4);
        const int mode = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t pad = rd32(rdram, 0x00617AFCu);
        const uint32_t in = rd32(rdram, pad + 0x84u);
        int done = 0;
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
            ret(ctx, 0);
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
            g.call(0x003D4000u, rd32(rdram, 0x005BA4C0u + static_cast<uint32_t>(sel) * 4u));
            done = 1;
        }
        wr32(rdram, 0x00617AF4u, rd32(rdram, self));
        if (prog != 0.0f)
        {
            g.callF(0x001F1A00u, rd32(rdram, self + 4u), 0x005DD900u, 0.0f, 0.0f, 1.0f, 1.0f);
            for (int i = 0; i < 5; ++i)
            {
                const int sel = rd16(rdram, self + 0x1Eu);
                if (sel == i)
                    g.callF(0x001F1A00u, rd32(rdram, self + 8u), 0x005DD920u + i * 0x18u + 0x78u,
                            static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA548u + i * 8u))),
                            static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA54Cu + i * 8u))), 1.0f, 1.0f);
                else
                    g.callF(0x001F1A00u, rd32(rdram, self + 0xCu), 0x005DD920u + i * 0x18u,
                            static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA520u + i * 8u))),
                            static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA524u + i * 8u))), 1.0f, 1.0f);
            }
            const int sel = rd16(rdram, self + 0x1Eu);
            g.callF(0x001F1A00u, rd32(rdram, self + 0x10u), 0x005BA500u, 30.0f,
                    static_cast<float>(static_cast<int32_t>(rd32(rdram, 0x005BA54Cu + static_cast<uint32_t>(sel) * 8u))), 1.0f,
                    1.0f);
        }
        g.call(0x001D1180u, rd32(rdram, self + 4u));
        g.call(0x001D1180u, rd32(rdram, self + 0x10u));
        g.call(0x001D1180u, rd32(rdram, self + 8u));
        g.call(0x001D1180u, rd32(rdram, self + 0xCu));
        dumpState("decomp", rdram, self, static_cast<uint32_t>(done));
        ret(ctx, static_cast<uint32_t>(done));
    }

    void applyUn5DecompLang(PS2Runtime &runtime)
    {
        const char *e = std::getenv("PS2_UN5_DECOMP_LANG");
        if (!e || (e[0] != '1' && e[0] != '2'))
            return;
        g_rt = &runtime;
        g_passthrough = (e[0] == '2');
        g_origUpdate = runtime.lookupFunction(0x003D0C60u);
        runtime.replaceFunction(0x003D4110u, &ovLangGet);
        runtime.replaceFunction(0x003D4000u, &ovLangSet);
        runtime.replaceFunction(0x003D3DC0u, &ovLangFromConsole);
        runtime.replaceFunction(0x003D09D0u, &ovLangScreenCtor);
        runtime.replaceFunction(0x003D0C60u, &ovLangScreenUpdate);
        std::fprintf(stderr, "[UN5 decomp] tela de idioma com a logica do decomp ligada (PS2_UN5_DECOMP_LANG=1)\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("UN5 decomp lang", "SLES_556.05", 0x00100008u, 0u, applyUn5DecompLang);
