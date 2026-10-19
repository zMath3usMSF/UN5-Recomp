// Helpers do codigo gerado por tools/gen_vu1.py (vu1_jit_gen.inc). So incluido por ps2_vu1_jit.cpp.
//
// Modelo (estilo BT3-Recomp): cada par roda inteiro, sem os pipelines por ciclo do interpretador.
// - Resultado do upper vai para um temporario, o lower roda lendo os valores antigos, e o upper e
//   gravado depois (o upper ganha se os dois escrevem o mesmo VF, como no interpretador).
// - SSE com MXCSR em arredondamento para zero + FTZ/DAZ: mesmo valor do interpretador para
//   operandos normais. Inf/NaN na entrada nao sao limitados (o interpretador limita).
// - Q (DIV/SQRT/RSQRT), P (EFU) e clip ficam pendentes ate J.cyc chegar no ciclo pronto (um ciclo
//   por par, mais as esperas de WAITQ/WAITP/DIV ocupado). Sem stalls de FMAC.
// - Flags MAC/status nao sao calculadas: programas que leem flags nao sao compilados.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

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
};

namespace vu1jit
{
    enum Result : int
    {
        kEnded = 0,  // E-bit: programa terminou, st.pc = proximo par
        kBudget = 1, // estourou o limite de ciclos, st.pc = onde continuar
        kBail = 2    // o interpretador continua em st.pc
    };

    static inline float f32bits(uint32_t bits)
    {
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    }

    static inline __m128 V(VU1JitCtx &J, int r) { return _mm_loadu_ps(J.st.vf[r]); }
    static inline __m128 ACC(VU1JitCtx &J) { return _mm_loadu_ps(J.st.acc); }

    template <int L>
    static inline __m128 bc(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(L, L, L, L)); }

    // dest do VU: x=8 y=4 z=2 w=1 -> mascara de blend (bit i = lane i)
    template <int D>
    static inline __m128 blendDest(__m128 old, __m128 val)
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
    static inline void storeVF(VU1JitCtx &J, int r, __m128 val)
    {
        if (r == 0)
            return;
        if constexpr (D == 0xF)
            _mm_storeu_ps(J.st.vf[r], val);
        else
            _mm_storeu_ps(J.st.vf[r], blendDest<D>(_mm_loadu_ps(J.st.vf[r]), val));
    }

    template <int D>
    static inline void storeACC(VU1JitCtx &J, __m128 val)
    {
        if constexpr (D == 0xF)
            _mm_storeu_ps(J.st.acc, val);
        else
            _mm_storeu_ps(J.st.acc, blendDest<D>(_mm_loadu_ps(J.st.acc), val));
    }

    static inline void resolveQ(VU1JitCtx &J)
    {
        if (J.qPend && J.cyc >= J.qReady)
        {
            J.st.q = J.qVal;
            J.qPend = false;
        }
    }
    static inline void waitQ(VU1JitCtx &J)
    {
        if (J.qPend)
        {
            if (J.cyc < J.qReady)
                J.cyc = J.qReady;
            J.st.q = J.qVal;
            J.qPend = false;
        }
    }
    static inline void issueQ(VU1JitCtx &J, float value, uint32_t latency)
    {
        waitQ(J); // DIV com outro em andamento espera ele terminar
        J.qPend = true;
        J.qVal = value;
        J.qReady = J.cyc + latency;
    }
    static inline void resolveP(VU1JitCtx &J)
    {
        if (J.pPend && J.cyc >= J.pReady)
        {
            J.st.p = J.pVal;
            J.pPend = false;
        }
    }
    static inline void waitP(VU1JitCtx &J)
    {
        if (J.pPend)
        {
            if (J.cyc < J.pReady)
                J.cyc = J.pReady;
            J.st.p = J.pVal;
            J.pPend = false;
        }
    }
    static inline void issueP(VU1JitCtx &J, float value, uint32_t latency)
    {
        waitP(J);
        J.pPend = true;
        J.pVal = value;
        J.pReady = J.cyc + latency;
    }
    static inline void resolveClip(VU1JitCtx &J)
    {
        if (J.clipPend && J.cyc >= J.clipReady)
        {
            J.st.clip = J.clipVal;
            J.clipPend = false;
        }
    }
    static inline void issueClip(VU1JitCtx &J, uint32_t value)
    {
        if (J.clipPend)
            J.st.clip = J.clipVal;
        J.workClip = value & 0xFFFFFFu;
        J.clipPend = true;
        J.clipVal = J.workClip;
        J.clipReady = J.cyc + 4u;
    }
    // MAC: Z nos bits 0-3 e S nos bits 4-7, lane x = 8 ... w = 1 (so as lanes do dest).
    // U/O nao sao calculados.
    template <int D>
    static inline uint32_t macOf(__m128 v)
    {
        static constexpr uint8_t rev4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        const int z = _mm_movemask_ps(_mm_cmpeq_ps(v, _mm_setzero_ps()));
        const int s = _mm_movemask_ps(v);
        return (static_cast<uint32_t>(rev4[z]) | (static_cast<uint32_t>(rev4[s]) << 4)) & static_cast<uint32_t>(D | (D << 4));
    }
    static inline void resolveMac(VU1JitCtx &J)
    {
        while (J.macCount && J.macReady[J.macHead] <= J.cyc)
        {
            J.st.mac = J.macVal[J.macHead];
            J.macHead = (J.macHead + 1u) & 7u;
            --J.macCount;
        }
    }
    static inline void pushMac(VU1JitCtx &J, uint32_t mac)
    {
        if (J.macCount == 8u)
        {
            J.st.mac = J.macVal[J.macHead];
            J.macHead = (J.macHead + 1u) & 7u;
            --J.macCount;
        }
        const uint32_t slot = (J.macHead + J.macCount) & 7u;
        J.macVal[slot] = mac;
        J.macReady[slot] = J.cyc + 4u;
        ++J.macCount;
    }

    // Antes de sair ou de um par lento: tudo que esta pendente vira estado.
    static inline void syncAll(VU1JitCtx &J)
    {
        while (J.macCount)
        {
            J.st.mac = J.macVal[J.macHead];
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

    static inline uint8_t *qw(VU1JitCtx &J, int32_t index)
    {
        return J.data + ((static_cast<uint32_t>(index) * 16u) & J.dataMask);
    }

    template <int D>
    static inline void storeMem(VU1JitCtx &J, uint8_t *p, __m128 val)
    {
        if constexpr (D == 0xF)
            _mm_storeu_ps(reinterpret_cast<float *>(p), val);
        else
            _mm_storeu_ps(reinterpret_cast<float *>(p), blendDest<D>(_mm_loadu_ps(reinterpret_cast<float *>(p)), val));
    }

    static inline int32_t rb(VU1JitCtx &J, int r)
    {
        return J.bkReg == r ? J.bkVal : J.st.vi[r];
    }

    // MAX/MINI: compara os bits como sinal-magnitude (sem limpar denormais), como o interpretador.
    static inline __m128i minMaxKey(__m128 v)
    {
        const __m128i bits = _mm_castps_si128(v);
        const __m128i mag = _mm_and_si128(bits, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i neg = _mm_srai_epi32(bits, 31);
        return _mm_sub_epi32(_mm_xor_si128(mag, neg), neg);
    }
    static inline __m128 vmax(__m128 a, __m128 b)
    {
        const __m128 gt = _mm_castsi128_ps(_mm_cmpgt_epi32(minMaxKey(a), minMaxKey(b)));
        return _mm_blendv_ps(b, a, gt);
    }
    static inline __m128 vmin(__m128 a, __m128 b)
    {
        const __m128 lt = _mm_castsi128_ps(_mm_cmpgt_epi32(minMaxKey(b), minMaxKey(a)));
        return _mm_blendv_ps(b, a, lt);
    }

    // FTOIn: trunca f*escala com saturacao (INT_MAX/INT_MIN pelo sinal), como vuFloatToInt.
    static inline __m128 ftoi(__m128 f, float scale)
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
    static inline __m128 itof(__m128 v, float scale)
    {
        const __m128 f = _mm_cvtepi32_ps(_mm_castps_si128(v));
        return scale == 1.0f ? f : _mm_mul_ps(f, _mm_set1_ps(scale));
    }
    static inline __m128 vabs(__m128 v)
    {
        return _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    }
    // OPMULA/OPMSUB: (y*z', z*x', x*y', 0)
    static inline __m128 opProduct(__m128 s, __m128 t)
    {
        const __m128 a = _mm_shuffle_ps(s, s, _MM_SHUFFLE(3, 0, 2, 1));
        const __m128 b = _mm_shuffle_ps(t, t, _MM_SHUFFLE(3, 1, 0, 2));
        return _mm_mul_ps(a, b);
    }
    static inline __m128 zeroW(__m128 v)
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

    static inline float lane(__m128 v, int c)
    {
        alignas(16) float t[4];
        _mm_store_ps(t, v);
        return t[c];
    }
    static inline float vfLane(VU1JitCtx &J, int r, int c) { return J.st.vf[r][c]; }
    static inline float flushDenormal(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        if ((b & 0x7F800000u) == 0u)
            b &= 0x80000000u;
        std::memcpy(&f, &b, 4);
        return f;
    }

    static inline void opDIV(VU1JitCtx &J, float num, float den)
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
        issueQ(J, flushDenormal(r), 7u);
    }
    static inline void opSQRT(VU1JitCtx &J, float v)
    {
        v = flushDenormal(v);
        issueQ(J, _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(std::fabs(v)))), 7u);
    }
    static inline void opRSQRT(VU1JitCtx &J, float num, float rad)
    {
        num = flushDenormal(num);
        rad = flushDenormal(rad);
        const float den = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(std::fabs(rad))));
        float r;
        if (den != 0.0f)
            r = num / den;
        else
            r = std::signbit(num) ? -3.402823466e+38f : 3.402823466e+38f;
        issueQ(J, flushDenormal(r), 13u);
    }
    static inline float fsqrt(float v) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(v))); }
    static inline void opESADD(VU1JitCtx &J, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        issueP(J, x * x + y * y + z * z, 11u);
    }
    static inline void opERSADD(VU1JitCtx &J, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        const float s = x * x + y * y + z * z;
        issueP(J, s != 0.0f ? 1.0f / s : s, 18u);
    }
    static inline void opELENG(VU1JitCtx &J, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        issueP(J, fsqrt(x * x + y * y + z * z), 18u);
    }
    static inline void opERLENG(VU1JitCtx &J, int r)
    {
        const float x = flushDenormal(J.st.vf[r][0]), y = flushDenormal(J.st.vf[r][1]), z = flushDenormal(J.st.vf[r][2]);
        const float l = fsqrt(x * x + y * y + z * z);
        issueP(J, l != 0.0f ? 1.0f / l : l, 24u);
    }
    static inline void opESUM(VU1JitCtx &J, int r)
    {
        float s = 0.0f;
        for (int c = 0; c < 4; ++c)
            s += flushDenormal(J.st.vf[r][c]);
        issueP(J, s, 12u);
    }
    static inline void opERSQRT(VU1JitCtx &J, float v)
    {
        float r = flushDenormal(v);
        if (r >= 0.0f)
        {
            r = fsqrt(r);
            if (r != 0.0f)
                r = 1.0f / r;
        }
        issueP(J, r, 18u);
    }
    static inline void opESQRT(VU1JitCtx &J, float v)
    {
        v = flushDenormal(v);
        issueP(J, v >= 0.0f ? fsqrt(v) : v, 12u);
    }
    static inline void opERCPR(VU1JitCtx &J, float v)
    {
        v = flushDenormal(v);
        issueP(J, v != 0.0f ? 1.0f / v : v, 12u);
    }
}
