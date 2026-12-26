// Helpers do codigo gerado por tools/gen_vu1.py (vu1_jit_gen.inc). So incluido por ps2_vu1_jit.cpp.
//
// Modelo (estilo BT3-Recomp): cada par roda inteiro, sem os pipelines por ciclo do interpretador.
// - Resultado do upper vai para um temporario, o lower roda lendo os valores antigos, e o upper e
//   gravado depois (o upper ganha se os dois escrevem o mesmo VF, como no interpretador).
// - SSE com MXCSR em arredondamento para zero + FTZ/DAZ: mesmo valor do interpretador para
//   operandos normais. Inf/NaN na entrada nao sao limitados (o interpretador limita).
// - Q (DIV/SQRT/RSQRT), P (EFU) e clip ficam pendentes ate cyc chegar no ciclo pronto (um ciclo
//   por par, mais as esperas de WAITQ/WAITP/DIV ocupado). Sem stalls de FMAC.
// - Flags MAC (Z/S por lane) so sao calculadas nas FMAC que um leitor ve. Em programas que leem o
//   status (FSAND/FSEQ/FSOR) todas as FMAC calculam: o status (Z/S atuais e acumulados, FSSET) anda na
//   mesma fila da MAC, 4 ciclos depois, como no interpretador. U/O/I/D nao sao calculados.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

// Auxiliares quentes: o codigo gerado e uma funcao enorme por programa e o MSVC para de inlinar
// dentro dela (V, clampF, storeVF... apareciam como chamadas, ~1/3 do tempo da VU1 na luta).
#if defined(_MSC_VER)
#define VJ_FI __forceinline
#define VJ_NOINLINE __declspec(noinline)
#define VJ_VCALL __vectorcall
#else
#define VJ_FI inline __attribute__((always_inline))
#define VJ_NOINLINE __attribute__((noinline))
#define VJ_VCALL
#endif

struct VU1JitCtx
{
    VU1Interpreter &vu;
    VU1State &st;
    uint8_t *data;
    uint32_t dataMask;
    uint64_t cyc;
    uint64_t budget;
    // Q
    bool qPend;
    float qVal;
    uint64_t qReady;
    // P
    bool pPend;
    float pVal;
    uint64_t pReady;
    // clip
    bool clipPend;
    uint32_t clipVal;
    uint64_t clipReady;
    uint32_t workClip;
    // valor antigo de VI que o branch do par seguinte le (readBranchVi do interpretador)
    int bkReg;
    int32_t bkVal;
    // flags MAC pendentes (prontas 4 ciclos depois da FMAC), em ordem
    uint32_t macHead;
    uint32_t macCount;
    uint32_t macVal[8];
    uint64_t macReady[8];
    uint8_t macKind[8]; // 0 = FMAC (MAC + status Z/S), 1 = FSSET (status acumulado)
    uint32_t macExtra[8]; // FMAC: flags do produto (Z/S) que vao so para o acumulado (produto-soma)
    // Stalls dinamicos (como o calculatePairReadyCycle do interpretador): ciclo em que cada VF (por
    // componente), VI e ACC fica pronto. Zero = pronto.
    uint64_t vfr[32][4];
    uint64_t vir[16];
    uint64_t accr[4];
    // XGKICK em curso: o PATH1 ainda esta lendo o pacote; uma escrita em [xgLo, xgHi) (o que ele ainda nao leu)
    // acompanha antes (xgCatchUp)
    bool xgPend = false;
    uint8_t *xgLo = nullptr;
    uint8_t *xgHi = nullptr;
};

// ps2_vu1_jit.cpp: ciclo do codigo gerado passado ao jitXgkick; depois dele, se o XGKICK continua em curso e a faixa
// (bytes da memoria de dados) que o PATH1 ainda vai ler
extern thread_local uint64_t g_vu1JitXgCyc;
extern thread_local bool g_vu1JitXgActive;
extern thread_local uint32_t g_vu1JitXgLo;
extern thread_local uint32_t g_vu1JitXgHi;

namespace vu1jit
{
    enum Result : int
    {
        kEnded = 0,  // E-bit: programa terminou, st.pc = proximo par
        kBudget = 1, // estourou o limite de ciclos, st.pc = onde continuar
        kBail = 2,   // o interpretador continua em st.pc
        kNoEntry = 3, // st.pc nao e entrada do despacho (gen_vu1.py so aceita entradas reais): como kBail
        kNext = 4    // so entre os pedacos de um programa (gen_vu1.py chunkify): continua em pcIO
    };

    static VJ_FI float f32bits(uint32_t bits)
    {
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    }

    static VJ_FI __m128 V(VU1JitCtx &J, int r) { return _mm_loadu_ps(J.st.vf[r]); }
    static VJ_FI __m128 ACC(VU1JitCtx &J) { return _mm_loadu_ps(J.st.acc); }
    // Operando normalizado como no interpretador (normalizeOperand): expoente 255 (Inf/NaN) vira +-MAX com o sinal.
    // So nos programas da VU0: os registradores sao os do modo macro do EE, onde o codigo recompilado pode deixar Inf.
    static VJ_FI __m128 normOp(__m128 v)
    {
        const __m128i b = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i special = _mm_cmpeq_epi32(_mm_and_si128(b, expMask), expMask);
        const __m128i fixed = _mm_or_si128(_mm_and_si128(b, _mm_set1_epi32(static_cast<int>(0x80000000u))), _mm_set1_epi32(0x7F7FFFFF));
        return _mm_castsi128_ps(_mm_or_si128(_mm_andnot_si128(special, b), _mm_and_si128(special, fixed)));
    }
    static VJ_FI __m128 NV(VU1JitCtx &J, int r) { return normOp(V(J, r)); }
    static VJ_FI __m128 NACC(VU1JitCtx &J) { return normOp(ACC(J)); }

    template <int L>
    static VJ_FI __m128 bc(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(L, L, L, L)); }

    // dest do VU: x=8 y=4 z=2 w=1 -> mascara de blend (bit i = lane i)
    template <int D>
    static VJ_FI __m128 blendDest(__m128 old, __m128 val)
    {
        constexpr int m = ((D >> 3) & 1) | (((D >> 2) & 1) << 1) | (((D >> 1) & 1) << 2) | ((D & 1) << 3);
        if constexpr (m == 0xF)
            return val;
        else if constexpr (m == 0)
            return old;
        else
            return _mm_blend_ps(old, val, m);
    }

    template <int D>
    static VJ_FI void storeVF(VU1JitCtx &J, int r, __m128 val)
    {
        if (r == 0)
            return;
        if constexpr (D == 0xF)
            _mm_storeu_ps(J.st.vf[r], val);
        else
            _mm_storeu_ps(J.st.vf[r], blendDest<D>(_mm_loadu_ps(J.st.vf[r]), val));
    }

    template <int D>
    static VJ_FI void storeACC(VU1JitCtx &J, __m128 val)
    {
        if constexpr (D == 0xF)
            _mm_storeu_ps(J.st.acc, val);
        else
            _mm_storeu_ps(J.st.acc, blendDest<D>(_mm_loadu_ps(J.st.acc), val));
    }

    static VJ_FI void resolveQ(VU1JitCtx &J, uint64_t &cyc)
    {
        if (J.qPend && cyc >= J.qReady)
        {
            J.st.q = J.qVal;
            J.qPend = false;
        }
    }
    static VJ_FI void waitQ(VU1JitCtx &J, uint64_t &cyc)
    {
        if (J.qPend)
        {
            if (cyc < J.qReady)
                cyc = J.qReady;
            J.st.q = J.qVal;
            J.qPend = false;
        }
    }
    static VJ_FI void issueQ(VU1JitCtx &J, uint64_t &cyc, float value, uint32_t latency)
    {
        waitQ(J, cyc); // DIV com outro em andamento espera ele terminar
        J.qPend = true;
        J.qVal = value;
        J.qReady = cyc + latency;
    }
    static VJ_FI void resolveP(VU1JitCtx &J, uint64_t &cyc)
    {
        if (J.pPend && cyc >= J.pReady)
        {
            J.st.p = J.pVal;
            J.pPend = false;
        }
    }
    static VJ_FI void waitP(VU1JitCtx &J, uint64_t &cyc)
    {
        if (J.pPend)
        {
            if (cyc < J.pReady)
                cyc = J.pReady;
            J.st.p = J.pVal;
            J.pPend = false;
        }
    }
    // EFU ocupada: o par espera ate o recurso liberar, um ciclo antes do resultado (m_efuResourceReady do
    // interpretador). Gerado no inicio do par, antes do upper.
    static VJ_FI void waitEfu(VU1JitCtx &J, uint64_t &cyc)
    {
        if (J.pPend && cyc + 1u < J.pReady)
            cyc = J.pReady - 1u;
    }
    static VJ_FI void issueP(VU1JitCtx &J, uint64_t &cyc, float value, uint32_t latency)
    {
        if (J.pPend)
        {
            // o resultado antigo fica visivel no ciclo seguinte; nenhum lower deste par le o P
            waitEfu(J, cyc);
            J.st.p = J.pVal;
            J.pPend = false;
        }
        J.pPend = true;
        J.pVal = value;
        J.pReady = cyc + latency;
    }
    static VJ_FI void resolveClip(VU1JitCtx &J, uint64_t &cyc)
    {
        if (J.clipPend && cyc >= J.clipReady)
        {
            J.st.clip = J.clipVal;
            J.clipPend = false;
        }
    }
    static VJ_FI void issueClip(VU1JitCtx &J, uint64_t &cyc, uint32_t value)
    {
        if (J.clipPend)
            J.st.clip = J.clipVal;
        J.workClip = value & 0xFFFFFFu;
        J.clipPend = true;
        J.clipVal = J.workClip;
        J.clipReady = cyc + 4u;
    }
    // MAC: Z nos bits 0-3 e S nos bits 4-7, lane x = 8 ... w = 1 (so as lanes do dest).
    // U/O nao sao calculados.
    template <int D>
    static VJ_FI uint32_t macOf(__m128 v)
    {
        static constexpr uint8_t rev4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        const int z = _mm_movemask_ps(_mm_cmpeq_ps(v, _mm_setzero_ps()));
        const int s = _mm_movemask_ps(v);
        return (static_cast<uint32_t>(rev4[z]) | (static_cast<uint32_t>(rev4[s]) << 4)) & static_cast<uint32_t>(D | (D << 4));
    }
    // Entrada da fila de flags chegando: como o commitReadyPipelines do interpretador.
    static VJ_FI void applyFlagEntry(VU1JitCtx &J, uint32_t slot)
    {
        const uint32_t val = J.macVal[slot];
        if (J.macKind[slot] == 1u)
        {
            J.st.status = (J.st.status & 0x03Fu) | (val & 0xFC0u);
            return;
        }
        J.st.mac = val;
        // Z, S, U (underflow) e O (overflow) de qualquer componente; as stickies (<< 6) acumulam
        const uint32_t cur = ((val & 0xFu) ? 1u : 0u) | ((val & 0xF0u) ? 2u : 0u) | ((val & 0xF00u) ? 4u : 0u) | ((val & 0xF000u) ? 8u : 0u);
        J.st.status = (J.st.status & 0xFF0u) | cur | ((cur | J.macExtra[slot]) << 6);
    }
    static VJ_FI void resolveMac(VU1JitCtx &J, uint64_t &cyc)
    {
        while (J.macCount && J.macReady[J.macHead] <= cyc)
        {
            applyFlagEntry(J, J.macHead);
            J.macHead = (J.macHead + 1u) & 7u;
            --J.macCount;
        }
    }
    static VJ_FI void pushFlagEntry(VU1JitCtx &J, uint64_t &cyc, uint32_t value, uint8_t kind, uint32_t extra = 0u)
    {
        if (J.macCount == 8u)
        {
            applyFlagEntry(J, J.macHead);
            J.macHead = (J.macHead + 1u) & 7u;
            --J.macCount;
        }
        const uint32_t slot = (J.macHead + J.macCount) & 7u;
        J.macVal[slot] = value;
        J.macReady[slot] = cyc + 4u;
        J.macKind[slot] = kind;
        J.macExtra[slot] = extra;
        ++J.macCount;
    }
    static VJ_FI void pushMac(VU1JitCtx &J, uint64_t &cyc, uint32_t mac) { pushFlagEntry(J, cyc, mac, 0u); }
    // Produto-soma (MADD/MSUB/MADDA/MSUBA/OPMSUB...): Z/S do produto entram no status acumulado,
    // como o calculateFmacProductSticky do interpretador.
    static VJ_FI void pushMacProd(VU1JitCtx &J, uint64_t &cyc, uint32_t mac, uint32_t prodMac)
    {
        pushFlagEntry(J, cyc, mac, 0u, ((prodMac & 0xFu) ? 1u : 0u) | ((prodMac & 0xF0u) ? 2u : 0u));
    }
    static VJ_FI void pushFsset(VU1JitCtx &J, uint64_t &cyc, uint32_t imm) { pushFlagEntry(J, cyc, imm & 0xFC0u, 1u); }

    static VJ_FI uint64_t umax(uint64_t a, uint64_t b) { return a > b ? a : b; }

    static VJ_FI void stallTo(VU1JitCtx &J, uint64_t &cyc, uint64_t ready)
    {
        if (ready > cyc)
            cyc = ready;
    }

    // The results on their way outside the registers: Q, P, clip and the flags.
    static inline void drainPend(VU1JitCtx &J, uint64_t &cyc)
    {
        uint64_t end = cyc;
        if (J.qPend)
            end = std::max(end, J.qReady);
        if (J.pPend)
            end = std::max(end, J.pReady);
        if (J.clipPend)
            end = std::max(end, J.clipReady);
        for (uint32_t k = 0, i = J.macHead; k < J.macCount; ++k, i = (i + 1u) & 7u)
            end = std::max(end, J.macReady[i]);
        cyc = end;
    }

    // Antes de sair ou de um par lento: tudo que esta pendente vira estado.
    // Fim do programa (E-bit): o interpretador avanca ate todo resultado pendente ser gravado
    // (flushPipelines), e o ciclo final conta isso. Chamar antes do syncAll.
    static inline void drainCycles(VU1JitCtx &J, uint64_t &cyc)
    {
        uint64_t end = cyc;
        for (int r = 1; r < 32; ++r)
            for (int c = 0; c < 4; ++c)
                end = std::max(end, J.vfr[r][c]);
        for (int r = 1; r < 16; ++r)
            end = std::max(end, J.vir[r]);
        for (int c = 0; c < 4; ++c)
            end = std::max(end, J.accr[c]);
        drainPend(J, end);
        cyc = end;
    }

    static inline void syncAll(VU1JitCtx &J)
    {
        while (J.macCount)
        {
            applyFlagEntry(J, J.macHead);
            J.macHead = (J.macHead + 1u) & 7u;
            --J.macCount;
        }
        if (J.qPend)
        {
            J.st.q = J.qVal;
            J.qPend = false;
        }
        if (J.pPend)
        {
            J.st.p = J.pVal;
            J.pPend = false;
        }
        if (J.clipPend)
        {
            J.st.clip = J.clipVal;
            J.clipPend = false;
        }
    }

    static VJ_FI uint8_t *qw(VU1JitCtx &J, int32_t index)
    {
        return J.data + ((static_cast<uint32_t>(index) * 16u) & J.dataMask);
    }

    // jitXgkick com estes enderecos: copia o que o PATH1 ja leu ate g_vu1JitXgCyc / termina o pacote em curso
    constexpr uint32_t kXgkickCatchUp = 0xFFFFFFFFu;
    constexpr uint32_t kXgkickFinish = 0xFFFFFFFEu;

    // O PATH1 le o pacote enquanto o programa segue (~1 qword a cada 2 ciclos): antes de uma escrita, o que ele ja
    // teria lido sai com o valor antigo; o resto vai com o que o programa gravar (ver jitXgkick).
    static VJ_FI void xgState(VU1JitCtx &J)
    {
        J.xgPend = g_vu1JitXgActive;
        J.xgLo = J.data + g_vu1JitXgLo;
        J.xgHi = J.data + g_vu1JitXgHi;
    }

    static VJ_NOINLINE void xgCatchUp(VU1JitCtx &J, uint64_t cyc)
    {
        g_vu1JitXgCyc = cyc;
        J.vu.jitXgkick(kXgkickCatchUp);
        xgState(J);
    }

    static VJ_FI void xgkick(VU1JitCtx &J, uint64_t cyc, uint32_t qwordAddress)
    {
        g_vu1JitXgCyc = cyc;
        J.vu.jitXgkick(qwordAddress);
        xgState(J);
    }

    template <int D>
    static VJ_FI void storeMem(VU1JitCtx &J, uint64_t cyc, uint8_t *p, __m128 val)
    {
        // so escritas no que o PATH1 ainda nao leu do pacote em curso mudam o pacote
        if (J.xgPend && p >= J.xgLo && p < J.xgHi)
            xgCatchUp(J, cyc);
        if constexpr (D == 0xF)
            _mm_storeu_ps(reinterpret_cast<float *>(p), val);
        else
            _mm_storeu_ps(reinterpret_cast<float *>(p), blendDest<D>(_mm_loadu_ps(reinterpret_cast<float *>(p)), val));
    }

    static VJ_FI int32_t rb(VU1JitCtx &J, int r)
    {
        return J.bkReg == r ? J.bkVal : J.st.vi[r];
    }

    // MAX/MINI: compara os bits como sinal-magnitude (sem limpar denormais), como o interpretador.
    static VJ_FI __m128i minMaxKey(__m128 v)
    {
        const __m128i bits = _mm_castps_si128(v);
        const __m128i mag = _mm_and_si128(bits, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i neg = _mm_srai_epi32(bits, 31);
        return _mm_sub_epi32(_mm_xor_si128(mag, neg), neg);
    }
    static VJ_FI __m128 vmax(__m128 a, __m128 b)
    {
        const __m128 gt = _mm_castsi128_ps(_mm_cmpgt_epi32(minMaxKey(a), minMaxKey(b)));
        return _mm_blendv_ps(b, a, gt);
    }
    static VJ_FI __m128 vmin(__m128 a, __m128 b)
    {
        const __m128 lt = _mm_castsi128_ps(_mm_cmpgt_epi32(minMaxKey(b), minMaxKey(a)));
        return _mm_blendv_ps(b, a, lt);
    }

    // FTOIn: trunca f*escala com saturacao (INT_MAX/INT_MIN pelo sinal), como vuFloatToInt.
    static VJ_FI __m128 ftoi(__m128 f, float scale)
    {
        const __m128 s = scale == 1.0f ? f : _mm_mul_ps(f, _mm_set1_ps(scale));
        __m128i iv = _mm_cvttps_epi32(s);
        const __m128i bad = _mm_cmpeq_epi32(iv, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        if (_mm_movemask_epi8(bad))
        {
            const __m128i neg = _mm_srai_epi32(_mm_castps_si128(s), 31);
            const __m128i sat = _mm_or_si128(_mm_and_si128(neg, _mm_set1_epi32(static_cast<int>(0x80000000u))),
                                             _mm_andnot_si128(neg, _mm_set1_epi32(0x7FFFFFFF)));
            iv = _mm_or_si128(_mm_and_si128(bad, sat), _mm_andnot_si128(bad, iv));
        }
        return _mm_castsi128_ps(iv);
    }
    static VJ_FI __m128 itof(__m128 v, float scale)
    {
        const __m128 f = _mm_cvtepi32_ps(_mm_castps_si128(v));
        return scale == 1.0f ? f : _mm_mul_ps(f, _mm_set1_ps(scale));
    }
    static VJ_FI __m128 vabs(__m128 v)
    {
        return _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    }
    // OPMULA/OPMSUB: (y*z', z*x', x*y', 0)
    // Flags MAC (Z/S/U/O por componente) do resultado exato, como o normalizeFmacExactResult do
    // interpretador: em double o produto de dois floats e exato e a soma preserva sinal e zero. O sinal
    // de um produto vetorial quase nulo (teste de face do UN5) sai do valor exato, nao do float arredondado.
    enum ExactOp { EX_ADD, EX_SUB, EX_MUL, EX_MADD, EX_MSUB };
    // Testes por bits: std::isnan/isinf/signbit viravam chamadas ao CRT (_fdtest/_fdclass) por componente,
    // ~6% da thread do EE na luta.
    static VJ_FI double exactOperand(float v)
    {
        uint32_t b;
        std::memcpy(&b, &v, 4);
        if ((b & 0x7F800000u) == 0x7F800000u) // NaN/Inf
            return (b >> 31) ? -3.4028234663852886e38 : 3.4028234663852886e38;
        return static_cast<double>(v);
    }
    static VJ_FI uint32_t exactLaneFlags(double r, uint32_t lane)
    {
        uint32_t mac = 0u;
        uint64_t rb;
        std::memcpy(&rb, &r, 8);
        const double m = std::fabs(r);
        if (rb >> 63)
            mac |= lane << 4;
        if (m == 0.0)
            mac |= lane;
        else if (m < 1.1754943508222875e-38)
            mac |= lane | (lane << 8);
        else if (m > 3.4028234663852886e38)
            mac |= lane << 12;
        return mac;
    }
    // CPU com FMA3 (e o SO salvando os registradores AVX): o caminho rapido do exactMac. PS2X_VU_EXACT_FAST=0 desliga.
    // Constantes globais (inline): um static local custava a checagem de inicializacao entre threads a cada chamada
    // (~3% da thread do VIF1).
    inline bool exactFmaDetect()
    {
        {
#if defined(_MSC_VER)
            int r[4];
            __cpuid(r, 1);
            const bool fma = (r[2] & (1 << 12)) != 0, osxsave = (r[2] & (1 << 27)) != 0, avx = (r[2] & (1 << 28)) != 0;
            if (!fma || !osxsave || !avx || (_xgetbv(0) & 6u) != 6u)
                return false;
            const char *e = std::getenv("PS2X_VU_EXACT_FAST");
            return !(e && e[0] == '0');
#else
            return false;
#endif
        }
    }
    inline const bool g_exactFma = exactFmaDetect();
    // PS2X_VU_EXACT_CHECK=1: o caminho rapido tambem calcula em double e conta as diferencas (exactCheckReport)
    inline const bool g_exactCheck = [] { const char *e = std::getenv("PS2X_VU_EXACT_CHECK"); return e && e[0] == '1'; }();
    static VJ_FI bool exactFmaOk() { return g_exactFma; }
    static VJ_FI bool exactCheckOn() { return g_exactCheck; }
    void exactCheckReport(int fast, uint32_t exact); // ps2_vu1_jit.cpp

    // Fora de linha (com os vetores em registradores): inline em ~15 mil pontos o MSVC dava a um programa da luta um
    // frame de 1,8 MB e a thread estourava a pilha.
    template <int D, int OP>
    static VJ_NOINLINE uint32_t VJ_VCALL exactMacFull(__m128 a, __m128 b, __m128 acc)
    {
        // Mesmo calculo do exactLaneFlags por lane, em SSE2 double (2 lanes por registrador): o produto de dois
        // floats e exato em double e a soma arredonda sob o mesmo MXCSR que a versao escalar usava. Operando
        // Inf/NaN vira +-MAX (normOp = exactOperand). Lanes fora do dest nao dao flag.
        if constexpr ((D & 0xF) == 0)
            return 0u;
        static constexpr uint8_t rev4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        // Caminho rapido: com um arredondamento so (ADD/SUB/MUL, ou MADD/MSUB por FMA) o resultado em float tem o
        // sinal do exato sempre que nao e zero, e |float| em [2^-125, 2^127] garante |exato| entre MIN e MAX (sem Z,
        // U nem O). Se todas as lanes do dest caem ai, as flags sao so o sinal; senao o calculo em double abaixo.
        // Sem normOp: um operando Inf/NaN sempre da resultado Inf/NaN, que fica fora da faixa e vai para o exato.
        int fastMac = -1;
        if (exactFmaOk())
        {
            __m128 rf;
            if constexpr (OP == EX_ADD)
                rf = _mm_add_ps(a, b);
            else if constexpr (OP == EX_SUB)
                rf = _mm_sub_ps(a, b);
            else if constexpr (OP == EX_MUL)
                rf = _mm_mul_ps(a, b);
            else if constexpr (OP == EX_MADD)
                rf = _mm_fmadd_ps(a, b, acc);
            else
                rf = _mm_fnmadd_ps(a, b, acc);
            const __m128 m = _mm_and_ps(rf, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
            const int okm = _mm_movemask_ps(_mm_and_ps(_mm_cmpge_ps(m, _mm_castsi128_ps(_mm_set1_epi32(0x01000000))),   // 2^-125
                                                       _mm_cmple_ps(m, _mm_castsi128_ps(_mm_set1_epi32(0x7F000000))))); // 2^127
            constexpr uint32_t dm = static_cast<uint32_t>(D & 0xF);
            if ((rev4[okm] & dm) == dm)
            {
                if (!exactCheckOn())
                    return (rev4[_mm_movemask_ps(rf)] & dm) << 4;
                fastMac = static_cast<int>((rev4[_mm_movemask_ps(rf)] & dm) << 4);
            }
        }
        a = normOp(a);
        b = normOp(b);
        const __m128d xl = _mm_cvtps_pd(a), xh = _mm_cvtps_pd(_mm_movehl_ps(a, a));
        const __m128d yl = _mm_cvtps_pd(b), yh = _mm_cvtps_pd(_mm_movehl_ps(b, b));
        __m128d rl, rh;
        if constexpr (OP == EX_ADD)
        {
            rl = _mm_add_pd(xl, yl);
            rh = _mm_add_pd(xh, yh);
        }
        else if constexpr (OP == EX_SUB)
        {
            rl = _mm_sub_pd(xl, yl);
            rh = _mm_sub_pd(xh, yh);
        }
        else if constexpr (OP == EX_MUL)
        {
            rl = _mm_mul_pd(xl, yl);
            rh = _mm_mul_pd(xh, yh);
        }
        else
        {
            acc = normOp(acc);
            const __m128d zl = _mm_cvtps_pd(acc), zh = _mm_cvtps_pd(_mm_movehl_ps(acc, acc));
            if constexpr (OP == EX_MADD)
            {
                rl = _mm_add_pd(zl, _mm_mul_pd(xl, yl));
                rh = _mm_add_pd(zh, _mm_mul_pd(xh, yh));
            }
            else
            {
                rl = _mm_sub_pd(zl, _mm_mul_pd(xl, yl));
                rh = _mm_sub_pd(zh, _mm_mul_pd(xh, yh));
            }
        }
        const __m128d absMask = _mm_castsi128_pd(_mm_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
        const __m128d ml = _mm_and_pd(rl, absMask), mh = _mm_and_pd(rh, absMask);
        const __m128d fmin = _mm_set1_pd(1.1754943508222875e-38), fmax = _mm_set1_pd(3.4028234663852886e38);
        const __m128d zero = _mm_setzero_pd();
        // bits na ordem x=1 y=2 z=4 w=8 (movemask), depois rev4 para a ordem da VU (x=8 ... w=1)
        const int sgn = _mm_movemask_pd(rl) | (_mm_movemask_pd(rh) << 2);
        const int small = _mm_movemask_pd(_mm_cmplt_pd(ml, fmin)) | (_mm_movemask_pd(_mm_cmplt_pd(mh, fmin)) << 2);
        const int isZero = _mm_movemask_pd(_mm_cmpeq_pd(ml, zero)) | (_mm_movemask_pd(_mm_cmpeq_pd(mh, zero)) << 2);
        const int big = _mm_movemask_pd(_mm_cmpgt_pd(ml, fmax)) | (_mm_movemask_pd(_mm_cmpgt_pd(mh, fmax)) << 2);
        constexpr uint32_t d = static_cast<uint32_t>(D & 0xF);
        // zero exato: Z; |r| < MIN: Z e U; |r| > MAX: O; sinal: S
        const uint32_t exactFlags = (rev4[small] & d) | ((rev4[sgn] & d) << 4) | ((rev4[small & ~isZero] & d) << 8) | ((rev4[big] & d) << 12);
        if (fastMac >= 0)
            exactCheckReport(fastMac, exactFlags);
        return exactFlags;
    }
    inline const bool g_exactInline = g_exactFma && !g_exactCheck;
    // The usual case in place (no call, the other registers stay where they are): the fast path of exactMacFull.
    template <int D, int OP>
    static VJ_FI uint32_t exactMac(__m128 a, __m128 b, __m128 acc)
    {
        if constexpr ((D & 0xF) == 0)
            return 0u;
        if (g_exactInline) [[likely]]
        {
            __m128 r;
            if constexpr (OP == EX_ADD)
                r = _mm_add_ps(a, b);
            else if constexpr (OP == EX_SUB)
                r = _mm_sub_ps(a, b);
            else if constexpr (OP == EX_MUL)
                r = _mm_mul_ps(a, b);
            else if constexpr (OP == EX_MADD)
                r = _mm_fmadd_ps(a, b, acc);
            else
                r = _mm_fnmadd_ps(a, b, acc);
            // |r| in [2^-125, 2^127] as integers of the bits, one compare: |r| - 2^-125 below the length of the range
            const __m128i m = _mm_and_si128(_mm_castps_si128(r), _mm_set1_epi32(0x7FFFFFFF));
            const __m128i off = _mm_sub_epi32(m, _mm_set1_epi32(0x01000000));
            const __m128i bad = _mm_or_si128(_mm_cmpgt_epi32(off, _mm_set1_epi32(0x7E000000)), off);
            constexpr int lanes = ((D >> 3) & 1) | (((D >> 2) & 1) << 1) | (((D >> 1) & 1) << 2) | ((D & 1) << 3);
            if ((_mm_movemask_ps(_mm_castsi128_ps(bad)) & lanes) == 0) [[likely]]
            {
                static constexpr uint8_t rev4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
                return static_cast<uint32_t>(rev4[_mm_movemask_ps(r) & lanes]) << 4;
            }
        }
        return exactMacFull<D, OP>(a, b, acc);
    }
    // OPMSUB: acc - s(yzx) * t(zxy), w = 0
    template <int D>
    static inline uint32_t exactOpMsub(__m128 s, __m128 t, __m128 acc)
    {
        const __m128 a = _mm_shuffle_ps(s, s, _MM_SHUFFLE(3, 0, 2, 1));
        const __m128 b = _mm_shuffle_ps(t, t, _MM_SHUFFLE(3, 1, 0, 2));
        uint32_t mac = exactMac<(D & 0xE), EX_MSUB>(a, b, acc);
        if (D & 1)
            mac |= exactLaneFlags(0.0, 1u);
        return mac;
    }

    // OPMULA: s(yzx) * t(zxy), w = 0
    template <int D>
    static inline uint32_t exactOpMul(__m128 s, __m128 t)
    {
        const __m128 a = _mm_shuffle_ps(s, s, _MM_SHUFFLE(3, 0, 2, 1));
        const __m128 b = _mm_shuffle_ps(t, t, _MM_SHUFFLE(3, 1, 0, 2));
        uint32_t mac = exactMac<(D & 0xE), EX_MUL>(a, b, _mm_setzero_ps());
        if (D & 1)
            mac |= exactLaneFlags(0.0, 1u);
        return mac;
    }

    // Resultado de FMAC satura em +-MAX como na VU (nao existe Inf/NaN): em IEEE o estouro virava Inf e depois NaN
    // (Inf - Inf), que o microprograma da VU0 do UN5 devolvia ao EE em VF21. NaN vira -MAX (o maxps devolve o segundo).
    static VJ_FI __m128 clampF(__m128 v)
    {
        const __m128 mx = _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFF));
        const __m128 mn = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
        return _mm_min_ps(_mm_max_ps(v, mn), mx);
    }

    // Valor do resultado pelas flags exatas, como o normalizeFmacExactResult do interpretador: estouro (O) vira +-MAX e
    // zero/underflow (Z) vira +-0, com o sinal exato (S). Perto de MAX o float com arredondamento para zero ficava
    // 1-2 ULP abaixo quando o resultado exato estourava.
    template <int D>
    static VJ_NOINLINE __m128 VJ_VCALL fixExactSlow(__m128 v, uint32_t mac)
    {
        alignas(16) uint32_t b[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(b), _mm_castps_si128(v));
        for (int c = 0; c < 4; ++c)
        {
            const uint32_t lane = 8u >> c;
            if ((D & lane) == 0)
                continue;
            const uint32_t sign = (mac & (lane << 4)) ? 0x80000000u : 0u;
            if (mac & (lane << 12))
                b[c] = sign | 0x7F7FFFFFu;
            else if (mac & lane)
                b[c] = sign;
        }
        return _mm_castsi128_ps(_mm_load_si128(reinterpret_cast<const __m128i *>(b)));
    }
    template <int D>
    static VJ_FI __m128 fixExact(__m128 v, uint32_t mac)
    {
        return ((mac & 0xF00Fu) == 0u) ? v : fixExactSlow<D>(v, mac);
    }

    static VJ_FI __m128 opProduct(__m128 s, __m128 t)
    {
        const __m128 a = _mm_shuffle_ps(s, s, _MM_SHUFFLE(3, 0, 2, 1));
        const __m128 b = _mm_shuffle_ps(t, t, _MM_SHUFFLE(3, 1, 0, 2));
        return _mm_mul_ps(a, b);
    }
    static VJ_FI __m128 zeroW(__m128 v)
    {
        return _mm_blend_ps(v, _mm_setzero_ps(), 8);
    }

    static inline uint32_t clipFlags(VU1JitCtx &J, int fs, int ft)
    {
        uint32_t wBits;
        std::memcpy(&wBits, &J.st.vf[ft][3], 4);
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        uint32_t flags = 0;
        for (int c = 0; c < 3; ++c)
        {
            uint32_t b;
            std::memcpy(&b, &J.st.vf[fs][c], 4);
            if (static_cast<int32_t>(b) > limit)
                flags |= 1u << (c * 2);
            if (static_cast<int32_t>(b ^ 0x80000000u) > limit)
                flags |= 2u << (c * 2);
        }
        return flags;
    }

    static VJ_FI float lane(__m128 v, int c)
    {
        alignas(16) float t[4];
        _mm_store_ps(t, v);
        return t[c];
    }
    static VJ_FI float vfLane(VU1JitCtx &J, int r, int c) { return J.st.vf[r][c]; }
    static VJ_FI float flushDenormal(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        if ((b & 0x7F800000u) == 0u)
            b &= 0x80000000u;
        std::memcpy(&f, &b, 4);
        return f;
    }

    // Registers in local variables (tools/vu1_blocks.py)
    template <int D>
    static VJ_FI void setV(__m128 &dst, __m128 val) { dst = blendDest<D>(dst, val); }
    template <int C>
    static VJ_FI float laneOf(__m128 v) { return _mm_cvtss_f32(C == 0 ? v : _mm_shuffle_ps(v, v, _MM_SHUFFLE(C, C, C, C))); }
    template <int C>
    static VJ_FI uint32_t laneBits(__m128 v) { return static_cast<uint32_t>(_mm_extract_epi32(_mm_castps_si128(v), C)); }
    static VJ_FI int32_t rbv(VU1JitCtx &J, int r, int32_t value) { return J.bkReg == r ? J.bkVal : value; }
    static VJ_FI uint8_t *qwv(uint8_t *data, uint32_t mask, int32_t index)
    {
        return data + ((static_cast<uint32_t>(index) * 16u) & mask);
    }
    // clipFlags: x > w, x < -w, y > w... as integers of the floats' bits
    static VJ_FI uint32_t clipFlagsV(__m128 fs, __m128 ft)
    {
        const __m128i wb = _mm_shuffle_epi32(_mm_castps_si128(ft), 0xFF);
        const __m128i mag = _mm_and_si128(wb, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i den = _mm_cmpeq_epi32(_mm_and_si128(wb, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
        const __m128i limit = _mm_blendv_epi8(mag, _mm_set1_epi32(0x007FFFFF), den);
        const __m128i v = _mm_castps_si128(fs);
        const __m128i over = _mm_cmpgt_epi32(v, limit);
        const __m128i under = _mm_cmpgt_epi32(_mm_xor_si128(v, _mm_set1_epi32(static_cast<int>(0x80000000u))), limit);
        // x> x< y> y< and z> z< ..: bit pairs in the order of the flags
        const int lo = _mm_movemask_ps(_mm_castsi128_ps(_mm_unpacklo_epi32(over, under)));
        const int hi = _mm_movemask_ps(_mm_castsi128_ps(_mm_unpackhi_epi32(over, under)));
        return static_cast<uint32_t>(lo | ((hi & 3) << 4));
    }

    static inline void opDIV(VU1JitCtx &J, uint64_t &cyc, float num, float den)
    {
        num = flushDenormal(num);
        den = flushDenormal(den);
        float r;
        if (den == 0.0f)
        {
            const bool neg = (std::signbit(num) != std::signbit(den));
            r = neg ? -3.402823466e+38f : 3.402823466e+38f;
        }
        else
            r = num / den;
        issueQ(J, cyc, flushDenormal(r), 7u);
    }
    static inline void opSQRT(VU1JitCtx &J, uint64_t &cyc, float v)
    {
        v = flushDenormal(v);
        issueQ(J, cyc, _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(std::fabs(v)))), 7u);
    }
    static inline void opRSQRT(VU1JitCtx &J, uint64_t &cyc, float num, float rad)
    {
        num = flushDenormal(num);
        rad = flushDenormal(rad);
        const float den = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(std::fabs(rad))));
        float r;
        if (den != 0.0f)
            r = num / den;
        else
            r = std::signbit(num) ? -3.402823466e+38f : 3.402823466e+38f;
        issueQ(J, cyc, flushDenormal(r), 13u);
    }
    static VJ_FI float fsqrt(float v) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(v))); }
    static inline void opESADD(VU1JitCtx &J, uint64_t &cyc, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        issueP(J, cyc, x * x + y * y + z * z, 11u);
    }
    static inline void opERSADD(VU1JitCtx &J, uint64_t &cyc, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        const float s = x * x + y * y + z * z;
        issueP(J, cyc, s != 0.0f ? 1.0f / s : s, 18u);
    }
    static inline void opELENG(VU1JitCtx &J, uint64_t &cyc, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        issueP(J, cyc, fsqrt(x * x + y * y + z * z), 18u);
    }
    static inline void opERLENG(VU1JitCtx &J, uint64_t &cyc, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        const float l = fsqrt(x * x + y * y + z * z);
        issueP(J, cyc, l != 0.0f ? 1.0f / l : l, 24u);
    }
    static inline void opESUM(VU1JitCtx &J, uint64_t &cyc, int r)
    {
        float s = 0.0f;
        for (int c = 0; c < 4; ++c)
            s += flushDenormal(J.st.vf[r][c]);
        issueP(J, cyc, s, 12u);
    }
    static inline void opERSQRT(VU1JitCtx &J, uint64_t &cyc, float v)
    {
        float r = flushDenormal(v);
        if (r >= 0.0f)
        {
            r = fsqrt(r);
            if (r != 0.0f)
                r = 1.0f / r;
        }
        issueP(J, cyc, r, 18u);
    }
    static inline void opESQRT(VU1JitCtx &J, uint64_t &cyc, float v)
    {
        v = flushDenormal(v);
        issueP(J, cyc, v >= 0.0f ? fsqrt(v) : v, 12u);
    }
    static inline void opERCPR(VU1JitCtx &J, uint64_t &cyc, float v)
    {
        v = flushDenormal(v);
        issueP(J, cyc, v != 0.0f ? 1.0f / v : v, 12u);
    }
}
