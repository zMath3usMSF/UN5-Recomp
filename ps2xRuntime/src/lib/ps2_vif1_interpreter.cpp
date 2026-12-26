#include <vector>
// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <smmintrin.h>
#include "vif1_lane.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    // UNPACK rapido (SSE): mesmo resultado do laco generico do processVIF1Data (campos que o formato nao escreve
    // ficam como estavam, soma da linha nos modos 1/2, mascara, ciclos de preenchimento com CL < WL), sem divisao
    // nem decisao por campo. PS2_VIF1_FASTUNPACK=0 volta ao generico.
    bool vif1FastUnpackOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_VIF1_FASTUNPACK"); return !(e && e[0] == '0'); }();
        return s_on;
    }
    // [diag] PS2_VIF1_FASTUNPACK=check: roda o rapido numa copia, depois o generico, e compara (memoria da VU1 e ROW)
    bool vif1FastUnpackCheck()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_VIF1_FASTUNPACK"); return e && e[0] == 'c'; }();
        return s_on;
    }
    struct FastUnpackCheck
    {
        uint8_t vu[16384];
        uint32_t row[4];
        uint64_t n = 0, bad = 0;
    };

    // v = o que esta no destino; devolve com os campos do formato trocados. Le so os bytes do vetor.
    template <uint32_t VN, uint32_t VL, bool ZE>
    inline __m128i unpackDecode(const uint8_t *src, __m128i v)
    {
        constexpr uint32_t comps = VN + 1u;
        auto load16 = [&](uint32_t off) { uint16_t r; std::memcpy(&r, src + off, 2); return static_cast<uint32_t>(r); };
        auto load32 = [&] { int r; std::memcpy(&r, src, 4); return r; };
        constexpr int keep = comps == 2u ? 0x0F : 0x3F; // palavras de 16 bits escritas (V2: x,y; V3: x,y,z)
        __m128i x;
        if constexpr (VL == 3u)
        {
            const uint32_t p = load16(0);
            return _mm_setr_epi32(p & 0x1F, (p >> 5) & 0x1F, (p >> 10) & 0x1F, (p >> 15) & 1);
        }
        else if constexpr (VL == 0u)
        {
            if constexpr (comps == 1u)
                return _mm_set1_epi32(load32());
            else if constexpr (comps == 4u)
                return _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
            else
            {
                x = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(src));
                if constexpr (comps == 3u)
                {
                    int z;
                    std::memcpy(&z, src + 8, 4);
                    x = _mm_insert_epi32(x, z, 2);
                }
                return _mm_blend_epi16(v, x, keep);
            }
        }
        else if constexpr (VL == 1u)
        {
            if constexpr (comps == 4u)
                x = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(src));
            else if constexpr (comps == 1u)
                x = _mm_cvtsi32_si128(static_cast<int>(load16(0)));
            else
            {
                x = _mm_cvtsi32_si128(load32());
                if constexpr (comps == 3u)
                    x = _mm_insert_epi16(x, static_cast<int>(load16(4)), 2);
            }
            x = ZE ? _mm_cvtepu16_epi32(x) : _mm_cvtepi16_epi32(x);
        }
        else
        {
            if constexpr (comps == 4u)
                x = _mm_cvtsi32_si128(load32());
            else if constexpr (comps == 1u)
                x = _mm_cvtsi32_si128(src[0]);
            else if constexpr (comps == 2u)
                x = _mm_cvtsi32_si128(static_cast<int>(load16(0)));
            else
                x = _mm_cvtsi32_si128(static_cast<int>(load16(0) | (static_cast<uint32_t>(src[2]) << 16)));
            x = ZE ? _mm_cvtepu8_epi32(x) : _mm_cvtepi8_epi32(x);
        }
        if constexpr (comps == 1u)
            return _mm_shuffle_epi32(x, 0);
        else if constexpr (comps == 4u)
            return x;
        else
            return _mm_blend_epi16(v, x, keep);
    }

    struct UnpackParams
    {
        uint32_t count, vuAddr, cl, wl, mode;
        bool masked;
        uint32_t mask;
        uint32_t *row;
        const uint32_t *col;
    };

    template <uint32_t VN, uint32_t VL, bool ZE>
    void unpackFastT(uint8_t *vu, const uint8_t *src, const UnpackParams &u)
    {
        constexpr uint32_t bytesPerVector = VL == 3u ? 2u : (VN + 1u) * (VL == 0u ? 4u : VL == 1u ? 2u : 1u);
        const bool add = VL != 3u && (u.mode == 1u || u.mode == 2u);
        const bool diff = add && u.mode == 2u;
        const uint32_t cl = u.cl, wl = u.wl;
        __m128i row = _mm_loadu_si128(reinterpret_cast<const __m128i *>(u.row));

        if (!u.masked && cl >= wl)
        {
            uint32_t cyc = 0u, blk = 0u;
            for (uint32_t i = 0; i < u.count; ++i, src += bytesPerVector)
            {
                __m128i *dst = reinterpret_cast<__m128i *>(vu + ((u.vuAddr + blk + cyc) & 0x3FFu) * 16u);
                if (++cyc == wl)
                {
                    cyc = 0u;
                    blk += cl;
                }
                __m128i v = unpackDecode<VN, VL, ZE>(src, _mm_loadu_si128(dst));
                if (add)
                {
                    v = _mm_add_epi32(v, row);
                    if (diff)
                        row = v;
                }
                _mm_storeu_si128(dst, v);
            }
        }
        else
        {
            // por ciclo de mascara (0..3): quais campos vem do dado, da ROW e da COL (o resto fica)
            __m128i selData[4], selRow[4], selCol[4];
            for (uint32_t k = 0; k < 4u; ++k)
            {
                int d[4], r[4], c[4];
                for (uint32_t f = 0; f < 4u; ++f)
                {
                    const uint32_t spec = u.masked ? (u.mask >> ((k * 4u + f) * 2u)) & 3u : 0u;
                    d[f] = spec == 0u ? -1 : 0;
                    r[f] = spec == 1u ? -1 : 0;
                    c[f] = spec == 2u ? -1 : 0;
                }
                selData[k] = _mm_setr_epi32(d[0], d[1], d[2], d[3]);
                selRow[k] = _mm_setr_epi32(r[0], r[1], r[2], r[3]);
                selCol[k] = _mm_setr_epi32(c[0], c[1], c[2], c[3]);
            }
            uint32_t cyc = 0u, blk = 0u;
            for (uint32_t i = 0; i < u.count; ++i)
            {
                const uint32_t k = cyc < 3u ? cyc : 3u;
                const bool data = cl >= wl || cyc < cl; // senao: ciclo de preenchimento, sem dado (usa a ROW)
                __m128i *dst = reinterpret_cast<__m128i *>(vu + ((u.vuAddr + (cl >= wl ? blk + cyc : i)) & 0x3FFu) * 16u);
                if (++cyc == wl)
                {
                    cyc = 0u;
                    blk += cl;
                }
                const __m128i old = _mm_loadu_si128(dst);
                __m128i sd = selData[k], sr = selRow[k], v = old;
                if (data)
                {
                    v = unpackDecode<VN, VL, ZE>(src, old);
                    src += bytesPerVector;
                    if (add)
                    {
                        v = _mm_add_epi32(v, row);
                        if (diff)
                            row = _mm_blendv_epi8(row, v, sd);
                    }
                }
                else
                {
                    sr = _mm_or_si128(sr, sd);
                    sd = _mm_setzero_si128();
                }
                __m128i out = _mm_blendv_epi8(old, v, sd);
                out = _mm_blendv_epi8(out, row, sr);
                out = _mm_blendv_epi8(out, _mm_set1_epi32(static_cast<int>(u.col[k])), selCol[k]);
                _mm_storeu_si128(dst, out);
            }
        }
        if (diff)
            _mm_storeu_si128(reinterpret_cast<__m128i *>(u.row), row);
    }

    bool unpackFast(uint8_t *vu, const uint8_t *src, uint32_t vn, uint32_t vl, bool zeroExtend, const UnpackParams &u)
    {
#define UN5_UNPACK_CASE(N, L)                                                                                   \
    case (L << 2) | N:                                                                                          \
        if (zeroExtend)                                                                                         \
            unpackFastT<N, L, true>(vu, src, u);                                                                \
        else                                                                                                    \
            unpackFastT<N, L, false>(vu, src, u);                                                               \
        return true;
        switch ((vl << 2) | vn)
        {
            UN5_UNPACK_CASE(0, 0) UN5_UNPACK_CASE(1, 0) UN5_UNPACK_CASE(2, 0) UN5_UNPACK_CASE(3, 0)
            UN5_UNPACK_CASE(0, 1) UN5_UNPACK_CASE(1, 1) UN5_UNPACK_CASE(2, 1) UN5_UNPACK_CASE(3, 1)
            UN5_UNPACK_CASE(0, 2) UN5_UNPACK_CASE(1, 2) UN5_UNPACK_CASE(2, 2) UN5_UNPACK_CASE(3, 2)
            UN5_UNPACK_CASE(3, 3)
        default:
            return false; // V1/V2/V3-5: o generico (copia crua)
        }
#undef UN5_UNPACK_CASE
    }

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage)
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }

    // [UN5 diag] offset da tag PACKED/REGLIST cujos dados passam do fim do DIRECT (o resto chega no proximo
    // DIRECT e hoje seria lido como tags novas), ou -1.
    int64_t un5Path2TagOverflow(const uint8_t *data, uint32_t sizeBytes, uint64_t &tagOut, uint64_t &unitBytesOut)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            const uint32_t tagOff = offset;
            offset += 16u;
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            uint64_t payloadBytes = 0u;
            if (flg == 0u)
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            else if (flg == 1u)
                payloadBytes = ((static_cast<uint64_t>(nloop) * nreg * 8ull) + 15ull) & ~15ull;
            else if (flg == kGifFmtImage)
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
            else
                return -1;
            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
            {
                tagOut = tagLo;
                unitBytesOut = 16ull + payloadBytes;
                return flg == kGifFmtImage ? -1 : static_cast<int64_t>(tagOff);
            }
            offset += static_cast<uint32_t>(payloadBytes);
        }
        return -1;
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    // Reenvio do mesmo microprograma nao invalida o codigo ja compilado.
                    if (std::memcmp(m_vu0Code + destAddr, data + pos, copyBytes) != 0)
                    {
                        std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                        markVU0CodeModified();
                    }
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

// [UN5 diag] historico dos ultimos comandos DIRECT do VIF1 (para achar pacote GIF sem tag).
namespace
{
    struct Un5DirectEvent
    {
        uint32_t cmd;
        uint32_t qw;
        uint32_t pendingAfter;
        uint64_t q0lo, q0hi, qLastLo, qLastHi;
        uint32_t kind; // 0 = DIRECT, 1 = continuacao de imagem pendente
    };
    Un5DirectEvent s_un5Ring[8] = {};
    uint32_t s_un5RingPos = 0;
    uint32_t s_un5BigDumps = 0;

    void un5RecordDirect(uint32_t kind, uint32_t cmd, const uint8_t *p, uint32_t qw, uint32_t pendingAfter)
    {
        Un5DirectEvent &e = s_un5Ring[s_un5RingPos & 7u];
        e = {};
        e.kind = kind;
        e.cmd = cmd;
        e.qw = qw;
        e.pendingAfter = pendingAfter;
        if (qw > 0u)
        {
            std::memcpy(&e.q0lo, p, 8);
            std::memcpy(&e.q0hi, p + 8, 8);
            std::memcpy(&e.qLastLo, p + (qw - 1u) * 16u, 8);
            std::memcpy(&e.qLastHi, p + (qw - 1u) * 16u + 8, 8);
        }
        ++s_un5RingPos;
        if (qw >= 4096u && s_un5BigDumps < 4u)
        {
            ++s_un5BigDumps;
            std::fprintf(stderr, "[UN5 vif1] DIRECT grande (qw=%u). Ultimos comandos:\n", qw);
            for (uint32_t k = 0; k < 8u; ++k)
            {
                const Un5DirectEvent &r = s_un5Ring[(s_un5RingPos + k) & 7u];
                std::fprintf(stderr, "[UN5 vif1]   %s cmd=0x%08x qw=%u pendenteDepois=%u primeiro=%016llx_%016llx ultimo=%016llx_%016llx\n",
                             r.kind ? "IMG-PEND" : "DIRECT  ", r.cmd, r.qw, r.pendingAfter,
                             static_cast<unsigned long long>(r.q0hi), static_cast<unsigned long long>(r.q0lo),
                             static_cast<unsigned long long>(r.qLastHi), static_cast<unsigned long long>(r.qLastLo));
            }
        }
    }
}

// [UN5 diag] imprime os ultimos DIRECT do VIF1 (sentinela de FRAME estranho em gs_frontend.cpp).
void un5DumpVif1DirectRing()
{
    for (uint32_t k = 0; k < 8u; ++k)
    {
        const Un5DirectEvent &r = s_un5Ring[(s_un5RingPos + k) & 7u];
        std::fprintf(stderr, "[UN5 vif1]   %s cmd=0x%08x qw=%u pendenteDepois=%u primeiro=%016llx_%016llx ultimo=%016llx_%016llx\n",
                     r.kind == 2u ? "CARRY   " : (r.kind ? "IMG-PEND" : "DIRECT  "), r.cmd, r.qw, r.pendingAfter,
                     static_cast<unsigned long long>(r.q0hi), static_cast<unsigned long long>(r.q0lo),
                     static_cast<unsigned long long>(r.qLastHi), static_cast<unsigned long long>(r.qLastLo));
    }
}

// [UN5 fix] Envia dados de um DIRECT/DIRECTHL ao GIF (PATH2) mantendo o estado do GIF entre comandos.
// No PS2, se um GIF tag IMAGE pede N qwords e o DIRECT acaba antes, os pixels chegam no(s)
// PROXIMO(S) DIRECT/DIRECTHL (o VIF continua lendo codigos VIF normalmente). O runtime antes
// lia os bytes seguintes crus (incluindo o codigo VIF), desalinhava tudo e desenhava lixo.
// Um MPG que nao coube no bloco de DMA continua no proximo; um UNPACK tambem (junta comando + dados e processa inteiro).
// Tag PACKED/REGLIST do PATH2 cujos dados passam do fim do DIRECT/DIRECTHL: no PS2 o GIF continua a tag com os qwords
// do proximo DIRECT. Guarda tag + dados ate completar e manda a unidade inteira (UN5: rastro do shuriken, lista de
// 36..72 vertices dividida em DIRECTHL de 33 qw + o resto; lido como tags novas, virava FRAME/XYZ de lixo).
static Vif1Carry s_mainCarry;
constexpr uint64_t kPath2CarryMax = 4u * 1024u * 1024u; // tag maior que isso e lixo: nao segura

// --- A list on two cores (vif1_lane.h) ---
thread_local Vif1Lane *t_vif1Lane = nullptr;
thread_local int t_vif1Walk = 0;
thread_local Vif1Packets *t_vif1Out = nullptr;
std::atomic<bool> *g_vif1OutReady = nullptr;
VU1Interpreter *g_ps2Vu1Main = nullptr;
extern GS *g_ps2DirectGifGs; // ps2_memory.cpp
bool ps2GifAsyncEnabled();
bool ps2Vif1AsyncOnWorker();
std::atomic<uint64_t> g_vif1SplitLists{0}, g_vif1HelperNs{0}, g_vif1SplitWaitNs{0};

void Vif1Packets::add(const uint8_t *data, uint32_t size, int path)
{
    pkts.push_back(Packet{static_cast<uint32_t>(bytes.size()), size, path, _mm_getcsr() & ~0x3Fu});
    bytes.insert(bytes.end(), data, data + size);
}

namespace
{
    using SplitClock = std::chrono::steady_clock;
    uint64_t nsSince(SplitClock::time_point t0)
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(SplitClock::now() - t0).count());
    }
    constexpr uint32_t kSplitMinBytes = 128u << 10; // (waking the helper costs more than a small list)
    thread_local bool t_vif1Splitting = false;
    int splitMode() // 0 no, 1 yes, 2 check
    {
        static const int s_mode = []
        {
            const char *e = std::getenv("PS2_VU1_SPLIT");
            const unsigned cores = std::thread::hardware_concurrency();
            int m = e && e[0] == '0' ? 0 : e && e[0] == 'c' ? 2 : e && e[0] ? 1 : cores >= 8u ? 1 : 0; // (on six there is no core free for it: measured, no gain)
            for (const char *d : {"PS2X_VU1DUMP", "PS2X_VU1RING", "PS2X_VU1_REC", "PS2X_XGKICK_CHECK"}) // they follow one VU1
                m = std::getenv(d) ? 0 : m;
            std::fprintf(stderr, "[VIF1 split] %s (%u logical processors)\n", m == 0 ? "off" : m == 1 ? "on: lists on two cores" : "check", cores);
            return m;
        }();
        return s_mode;
    }

    // Every VIF code of a list: fn(position, code, immediate); it may return true to stop. False = the list ends inside a code's data.
    template <class Fn>
    bool scanOps(const uint8_t *data, uint32_t size, uint32_t cycle, Fn &&fn)
    {
        uint64_t pos = 0;
        while (pos + 4u <= size)
        {
            uint32_t cmd;
            std::memcpy(&cmd, data + pos, 4);
            const uint32_t at = static_cast<uint32_t>(pos), op = (cmd >> 24) & 0x7Fu, imm = cmd & 0xFFFFu, num = (cmd >> 16) & 0xFFu;
            pos += 4u;
            if ((op & 0x60u) == 0x60u)
            {
                const uint32_t vn = (op >> 2) & 3u, vl = op & 3u;
                const uint32_t bytes = vl == 3u ? (vn == 3u ? 2u : (vn + 1u) * 2u) : (vn + 1u) * (4u >> vl);
                const uint32_t cl = std::max(1u, cycle & 0xFFu), wl = std::max(1u, (cycle >> 8) & 0xFFu), n = num ? num : 256u;
                const uint32_t src = cl < wl ? n / wl * cl + std::min(n % wl, cl) : n;
                pos += (src * bytes + 3u) & ~3u;
                continue;
            }
            if (op == VIF_STCYCL)
                cycle = imm;
            else if (op == VIF_STMASK)
                pos += 4u;
            else if (op == VIF_STROW || op == VIF_STCOL)
                pos += 16u;
            else if (op == VIF_MPG)
                pos += (num ? num : 256u) * 8u;
            else if (op == VIF_DIRECT || op == VIF_DIRECTHL)
                pos += (imm ? imm : 65536u) * 16ull;
            if constexpr (std::is_same_v<decltype(fn(at, op, imm)), bool>)
            {
                if (fn(at, op, imm))
                    return true;
            }
            else
                fn(at, op, imm);
        }
        return pos <= size;
    }

    // Some programs leave parts of their packets as an earlier one wrote them (vertices past the end, the ADC bit): the
    // second part also runs the last calls before the cut, for what they leave in memory; their packets are dropped.
    // PS2_VU1_SPLIT=check over 4400 lists of a fight and of the village: 64 calls were not enough for 80 of them, 128 for
    // 14, 256 for none. (What earlier programs leave in the registers was never read.)
    constexpr uint32_t kWarmCalls = 320u;
    constexpr uint32_t kMinCalls = 500u; // fewer: not worth waking the helper

    // Both threads walk the list and find the same place by themselves: the first load of a program at address 0, called
    // right after, once `cutCalls` calls have gone by.
    struct CutFinder
    {
        uint32_t warmCalls = 0, cutCalls = 0;
        uint32_t calls = 0, warmFrom = 0;
        bool warm = false, stopped = false; // stopped: MSKPATH3 before the cut (PATH3's packets go between the programs')
        uint32_t entry = 0;

        void aim(uint32_t cut)
        {
            *this = CutFinder{};
            cutCalls = cut;
            warmCalls = cut > kWarmCalls + 40u ? cut - kWarmCalls - 40u : 0u;
        }
        // a load at address 0 (its code at p): 0 nothing, 1 the second part's programs start, 2 the cut
        int load(const uint8_t *p, uint32_t left, uint32_t cycle)
        {
            int r = 0;
            if (!warm && calls >= warmCalls)
            {
                warm = true;
                warmFrom = calls;
                r = 1;
            }
            if (warm && calls >= cutCalls && (calls - warmFrom >= kWarmCalls || warmFrom == 0u))
            {
                bool called = false;
                scanOps(p, left, cycle, [&](uint32_t, uint32_t op, uint32_t imm) -> bool
                        {
                            called = op == VIF_MSCAL || op == VIF_MSCALF;
                            entry = imm;
                            return called || op == VIF_MSCNT || op == VIF_MSKPATH3;
                        });
                if (called)
                    r = 2;
            }
            return r;
        }
    };
    uint32_t s_cutEntry = 0; // [check] 100 + the address of the first call after the cut; 1 MSKPATH3, 2 no cut
    Vif1Packets *s_keep = nullptr;
    uint32_t s_callsSeen = 0; // the VIF1's own walk of the list at hand

    // Lists of a kind (by size) come every frame or every other: how many calls, and which share the first part gets
    struct ListKind
    {
        uint32_t size = 0, calls = 0, used = 0;
        double share = 0.55;
    };
    ListKind s_kinds[8];
    ListKind *kindOf(uint32_t size)
    {
        ListKind *best = nullptr;
        uint32_t dist = size / 8u;
        for (ListKind &k : s_kinds)
        {
            const uint32_t d = k.size > size ? k.size - size : size - k.size;
            if (k.size && d < dist)
            {
                dist = d;
                best = &k;
            }
        }
        return best;
    }
    void noteList(ListKind *k, uint32_t size, uint32_t calls)
    {
        static uint32_t s_now = 0;
        if (!k)
        {
            k = &s_kinds[0];
            for (ListKind &o : s_kinds)
                if (o.used < k->used)
                    k = &o;
            k->share = 0.55;
        }
        k->size = size;
        k->calls = calls;
        k->used = ++s_now;
    }

    thread_local CutFinder *t_cutFinder = nullptr;

    struct Helper
    {
        Vif1Lane lane;
        std::atomic<bool> done{true};
        uint64_t ns = 0;
        CutFinder find;

        void start(PS2Memory *mem, const uint8_t *data, uint32_t size)
        {
            if (!m_started)
            {
                m_started = true;
                std::thread([this] { loop(); }).detach();
            }
            done.store(false, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_mem = mem;
                m_data = data;
                m_size = size;
                m_job = true;
            }
            m_work.notify_one();
        }
        void wait()
        {
            for (int i = 0; i < 2000 && !done.load(std::memory_order_acquire); ++i)
                _mm_pause();
            if (done.load(std::memory_order_acquire))
                return;
            std::unique_lock<std::mutex> lock(m_mutex);
            m_idle.wait(lock, [this] { return done.load(std::memory_order_acquire); });
        }

    private:
        std::mutex m_mutex;
        std::condition_variable m_work, m_idle;
        PS2Memory *m_mem = nullptr;
        const uint8_t *m_data = nullptr;
        uint32_t m_size = 0;
        bool m_job = false, m_started = false;

        void loop()
        {
#if defined(_WIN32)
            SetThreadDescription(GetCurrentThread(), L"Vu1Helper");
#endif
            t_vif1Lane = &lane;
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_work.wait(lock, [this] { return m_job; });
                    m_job = false;
                }
                const auto t0 = SplitClock::now();
                t_cutFinder = &find;
                m_mem->processVIF1Data(m_data, m_size);
                t_cutFinder = nullptr;
                ns = nsSince(t0);
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    done.store(true, std::memory_order_release);
                }
                m_idle.notify_one();
            }
        }
    };
    Helper &helper()
    {
        static Helper *s = new Helper(); // never destroyed: the thread is detached
        return *s;
    }

    // [check] What of a packet the GS looks at: the rest of each qword is cleared.
    void onlyWhatCounts(std::vector<uint8_t> &p)
    {
        size_t a = 0;
        while (a + 16u <= p.size())
        {
            uint64_t lo, hi;
            std::memcpy(&lo, &p[a], 8);
            std::memcpy(&hi, &p[a + 8], 8);
            const uint32_t nloop = lo & 0x7FFFu, flg = (lo >> 58) & 3u;
            const uint32_t nreg = ((lo >> 60) & 15u) ? static_cast<uint32_t>((lo >> 60) & 15u) : 16u;
            const uint64_t tag = lo & 0xFC00000000000000ull;
            if (nloop == 0u) // nothing but its end bit is looked at
            {
                const uint64_t end = lo & 0x8000u;
                std::memcpy(&p[a], &end, 8);
                std::memset(&p[a + 8], 0, 8);
                a += 16u;
                continue;
            }
            const uint64_t used = tag | (lo & 0x0003FFFF0000FFFFull & ~0x0003C00000000000ull) | (lo & 0x03FFC00000000000ull);
            std::memcpy(&p[a], &used, 8);
            const uint64_t regs = nreg == 16u ? hi : hi & ((1ull << (nreg * 4u)) - 1u);
            std::memcpy(&p[a + 8], &regs, 8);
            a += 16u;
            // the first vertices of a strip or a fan draw nothing, with the bit that says so (ADC) or without
            const uint32_t prim = (lo >> 46) & 1u ? static_cast<uint32_t>((lo >> 47) & 7u) : 0u;
            uint32_t quiet = prim == 4u || prim == 5u ? 2u : prim == 2u ? 1u : 0u;
            if (flg == 0u)
            {
                for (uint32_t i = 0; i < nloop * nreg && a + 16u <= p.size(); ++i, a += 16u)
                {
                    uint32_t w[4];
                    std::memcpy(w, &p[a], 16);
                    const uint32_t reg = (hi >> ((i % nreg) * 4u)) & 15u;
                    if (reg == 1u) // RGBA
                        for (uint32_t &x : w)
                            x &= 0xFFu;
                    else if (reg == 2u) // STQ
                        w[3] = 0u;
                    else if (reg == 3u) // UV
                        w[0] &= 0x3FFFu, w[1] &= 0x3FFFu, w[2] = w[3] = 0u;
                    else if (reg == 4u) // XYZF2
                        w[0] &= 0xFFFFu, w[1] &= 0xFFFFu, w[2] &= 0x0FFFFFF0u, w[3] &= 0x00008FF0u;
                    else if (reg == 5u) // XYZ2
                        w[0] &= 0xFFFFu, w[1] &= 0xFFFFu, w[3] &= 0x8000u;
                    else if (reg == 14u) // A+D
                        w[2] &= 0xFFu, w[3] = 0u;
                    else if (reg == 15u)
                        w[0] = w[1] = w[2] = w[3] = 0u;
                    else if (reg == 0u)
                        w[0] &= 0x7FFu, w[1] = w[2] = w[3] = 0u;
                    if ((reg == 4u || reg == 5u) && quiet)
                    {
                        w[3] &= ~0x8000u;
                        --quiet;
                    }
                    std::memcpy(&p[a], w, 16);
                }
            }
            else if (flg == 1u)
                a += (static_cast<size_t>(nloop) * nreg + 1u) / 2u * 16u;
            else
                a += static_cast<size_t>(nloop) * 16u;
        }
    }

    void compareCut(const Vif1Packets &whole, const Vif1Packets &cut, size_t first, bool sameState)
    {
        static uint64_t s_lists = 0, s_pkts = 0, s_second = 0, s_raw = 0, s_counts = 0, s_firstDiff = 0, s_state = 0, s_shape = 0, s_shown = 0;
        static std::map<uint32_t, uint32_t> s_byEntry, s_listsByEntry;
        ++s_lists;
        s_pkts += whole.pkts.size();
        s_second += whole.pkts.size() - std::min(first, whole.pkts.size());
        s_state += sameState ? 0u : 1u;
        if (whole.pkts.size() != cut.pkts.size())
            ++s_shape;
        else
            for (size_t i = 0; i < whole.pkts.size(); ++i)
            {
                const auto &a = whole.pkts[i], &b = cut.pkts[i];
                if (a.size != b.size || a.path != b.path || a.csr != b.csr)
                {
                    ++s_shape;
                    continue;
                }
                if (std::memcmp(&whole.bytes[a.off], &cut.bytes[b.off], a.size) == 0)
                    continue;
                ++s_raw;
                std::vector<uint8_t> x(&whole.bytes[a.off], &whole.bytes[a.off] + a.size), y(&cut.bytes[b.off], &cut.bytes[b.off] + a.size);
                onlyWhatCounts(x);
                onlyWhatCounts(y);
                if (x == y)
                    continue;
                ++s_counts;
                ++s_byEntry[s_cutEntry];
                s_firstDiff += i < first ? 1u : 0u;
                if (s_shown < 40u)
                {
                    ++s_shown;
                    size_t o = 0;
                    while (std::memcmp(&x[o], &y[o], 16) == 0)
                        o += 16u;
                    uint32_t q[4], r[4];
                    std::memcpy(q, &x[o], 16);
                    std::memcpy(r, &y[o], 16);
                    std::fprintf(stderr, "[VIF1 check] entry %u list %llu packet %zu (cut at %zu) path %d, %u bytes, qword %zu: %08x %08x %08x %08x / %08x %08x %08x %08x\n",
                                 s_cutEntry, static_cast<unsigned long long>(s_lists), i, first, a.path, a.size, o / 16u, q[0], q[1], q[2], q[3], r[0], r[1], r[2], r[3]);
                }
            }
        ++s_listsByEntry[s_cutEntry];
        if (s_lists % 200u == 0u)
        {
            for (const auto &e : s_listsByEntry)
                std::fprintf(stderr, "[VIF1 check] first call at %u: %u lists, %u packets differ\n", e.first, e.second, s_byEntry[e.first]);
            std::fprintf(stderr, "[VIF1 check] %llu lists, %llu packets (%llu after a cut): other shape %llu, other bytes %llu, of them in what the GS uses %llu "
                                 "(%llu before the cut); other VIF state %llu\n",
                         static_cast<unsigned long long>(s_lists), static_cast<unsigned long long>(s_pkts), static_cast<unsigned long long>(s_second),
                         static_cast<unsigned long long>(s_shape), static_cast<unsigned long long>(s_raw), static_cast<unsigned long long>(s_counts),
                         static_cast<unsigned long long>(s_firstDiff), static_cast<unsigned long long>(s_state));
        }
    }
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    Vif1Lane *const lane = t_vif1Lane;
    if (!lane && sizeBytes >= kSplitMinBytes && !t_vif1Splitting && ps2Vif1AsyncOnWorker() && splitMode() != 0)
    {
        ListKind *kind = kindOf(sizeBytes);
        s_callsSeen = 0;
        t_vif1Splitting = true;
        if (!(kind && kind->calls >= kMinCalls && s_mainCarry.none() && m_vif1PendingPath2ImageQwc == 0u && !m_path3Masked && g_ps2Vu1Main &&
              g_ps2DirectGifGs && m_gifArbiter && m_gifArbiter->empty() && ps2GifAsyncEnabled()))
        {
            processVIF1Data(data, sizeBytes); // as always, and its calls are counted for the next one
            t_vif1Splitting = false;
            noteList(kind, sizeBytes, s_callsSeen);
            return;
        }
        else
        {
            static CutFinder s_find; // (ours; the helper has its own)
            // no cut: the helper has run all there is, and what it leaves is what the list leaves
            auto adoptHelper = [&]
            {
                std::memcpy(m_vu1Data, helper().lane.data, PS2_VU1_DATA_SIZE);
                g_ps2Vu1Main->state() = helper().lane.vu.state();
            };
            auto prepare = [&](Vif1Lane &l)
            {
                if (std::memcmp(l.code, m_vu1Code, sizeof(l.code)) != 0)
                {
                    std::memcpy(l.code, m_vu1Code, sizeof(l.code));
                    ++l.codeGen;
                }
                std::memcpy(l.data, m_vu1Data, sizeof(l.data));
                l.regs = vif1_regs;
                l.carry = Vif1Carry{};
                l.imageQwc = 0u;
                l.imageHl = false;
                l.vu.state() = g_ps2Vu1Main->state();
            };
            if (splitMode() == 2)
            {
                // both ways, one after the other: as always (this is what is drawn), and cut
                static Vif1Packets s_whole, s_cut;
                static std::unique_ptr<VU1Interpreter> s_vu = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
                static std::vector<uint8_t> s_code(PS2_VU1_CODE_SIZE), s_data(PS2_VU1_DATA_SIZE), s_dataEnd(PS2_VU1_DATA_SIZE);
                static std::atomic<bool> s_never{false};
                s_whole.clear();
                s_cut.clear();
                *s_vu = *g_ps2Vu1Main;
                std::memcpy(s_code.data(), m_vu1Code, s_code.size());
                std::memcpy(s_data.data(), m_vu1Data, s_data.size());
                const VIFRegisters regs0 = vif1_regs;
                const bool masked0 = m_path3Masked;
                static double s_step = 0.0; // another place each time
                s_step += 0.137;
                const uint32_t aim = static_cast<uint32_t>(kind->calls * (0.02 + 0.95 * (s_step - std::floor(s_step))));
                prepare(helper().lane);
                g_vif1OutReady = &s_never;
                t_vif1Out = &s_whole;
                processVIF1Data(data, sizeBytes);
                // the state after the whole list is the one kept
                const VU1State endVu = g_ps2Vu1Main->state();
                const VIFRegisters endRegs = vif1_regs;
                const Vif1Carry endCarry = s_mainCarry;
                const uint32_t endImage = m_vif1PendingPath2ImageQwc;
                const bool endHl = m_vif1PendingPath2DirectHl, endMasked = m_path3Masked;
                std::vector<uint8_t> endCode(m_vu1Code, m_vu1Code + PS2_VU1_CODE_SIZE);
                std::memcpy(s_dataEnd.data(), m_vu1Data, s_dataEnd.size());
                auto atStart = [&]
                {
                    *g_ps2Vu1Main = *s_vu;
                    std::memcpy(m_vu1Code, s_code.data(), s_code.size());
                    std::memcpy(m_vu1Data, s_data.data(), s_data.size());
                    markVU1CodeModified();
                    vif1_regs = regs0;
                    s_mainCarry = Vif1Carry{};
                    m_vif1PendingPath2ImageQwc = 0u;
                    m_vif1PendingPath2DirectHl = false;
                    m_path3Masked = masked0;
                };
                atStart();
                t_vif1Out = nullptr;
                Vif1Lane &l = helper().lane;
                l.out = &s_cut;
                t_vif1Lane = &l;
                helper().find.aim(aim);
                t_cutFinder = &helper().find;
                processVIF1Data(data, sizeBytes);
                t_cutFinder = nullptr;
                t_vif1Lane = nullptr;
                l.out = nullptr;
                atStart();
                const size_t firstPkts = s_cut.pkts.size();
                s_never.store(false);
                s_find.aim(aim);
                t_cutFinder = &s_find;
                t_vif1Walk = s_find.warmCalls == 0u ? 2 : 1;
                s_keep = &s_cut;
                s_callsSeen = 0;
                processVIF1Data(data, sizeBytes);
                if (t_cutFinder)
                    adoptHelper();
                s_cutEntry = s_find.stopped ? 1u : t_cutFinder ? 2u : 100u + s_find.entry;
                t_cutFinder = nullptr;
                t_vif1Walk = 0;
                compareCut(s_whole, s_cut, firstPkts, std::memcmp(&endRegs, &vif1_regs, sizeof(endRegs)) == 0 &&
                                                          std::memcmp(endCode.data(), m_vu1Code, endCode.size()) == 0 &&
                                                          endImage == m_vif1PendingPath2ImageQwc && endCarry.path2 == s_mainCarry.path2);
                g_ps2Vu1Main->state() = endVu;
                vif1_regs = endRegs;
                s_mainCarry = endCarry;
                m_vif1PendingPath2ImageQwc = endImage;
                m_vif1PendingPath2DirectHl = endHl;
                m_path3Masked = endMasked;
                std::memcpy(m_vu1Code, endCode.data(), endCode.size());
                std::memcpy(m_vu1Data, s_dataEnd.data(), s_dataEnd.size());
                markVU1CodeModified();
                t_vif1Out = &s_whole;
                ps2Vif1OutFlush();
                t_vif1Splitting = false;
                noteList(kind, sizeBytes, s_callsSeen);
                return;
            }
            static Vif1Packets s_out;
            Helper &h = helper();
            const uint32_t aim = static_cast<uint32_t>(kind->calls * kind->share);
            prepare(h.lane);
            h.find.aim(aim);
            h.start(this, data, sizeBytes);
            const auto t1 = SplitClock::now();
            s_find.aim(aim);
            t_cutFinder = &s_find;
            t_vif1Walk = s_find.warmCalls == 0u ? 2 : 1;
            s_out.clear();
            g_vif1OutReady = &h.done;
            s_keep = &s_out;
            processVIF1Data(data, sizeBytes);
            const uint64_t mine = nsSince(t1);
            const bool cut = t_cutFinder == nullptr && !s_find.stopped;
            const auto t2 = SplitClock::now();
            h.wait();
            g_vif1SplitWaitNs.fetch_add(nsSince(t2), std::memory_order_relaxed);
            if (t_cutFinder)
                adoptHelper();
            t_cutFinder = nullptr;
            t_vif1Walk = 0;
            if (t_vif1Out)
                ps2Vif1OutFlush();
            t_vif1Splitting = false;
            noteList(kind, sizeBytes, s_callsSeen);
            if (cut)
            {
                g_vif1SplitLists.fetch_add(1u, std::memory_order_relaxed);
                // the cut moves toward where both take the same time
                const double a = static_cast<double>(h.ns), b = static_cast<double>(mine);
                kind->share = std::min(0.9, std::max(0.1, kind->share + 0.1 * (b - a) / (a + b + 1.0)));
            }
            else
                kind->share = std::max(0.1, kind->share - 0.02);
            g_vif1HelperNs.fetch_add(h.ns, std::memory_order_relaxed);
            return;
        }
    }

    // the helper's or the VIF1's own
    uint8_t *const vuCode = lane ? lane->code : m_vu1Code;
    uint8_t *const vuData = lane ? lane->data : m_vu1Data;
    VIFRegisters &regs = lane ? lane->regs : vif1_regs;
    Vif1Carry &carry = lane ? lane->carry : s_mainCarry;
    uint32_t &imageQwc = lane ? lane->imageQwc : m_vif1PendingPath2ImageQwc;
    bool &imageHl = lane ? lane->imageHl : m_vif1PendingPath2DirectHl;
    auto codeModified = [&]
    {
        if (lane)
            ++lane->codeGen;
        else
            markVU1CodeModified();
    };

    auto sendPath2Data = [&](const uint8_t *p, uint32_t qw, bool directHl, uint32_t cmd)
    {
        if (carry.path2Need != 0u)
        {
            const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(carry.path2Need, static_cast<uint64_t>(qw) * 16u));
            carry.path2.insert(carry.path2.end(), p, p + take);
            carry.path2Need -= take;
            p += take;
            qw -= take / 16u;
            if (carry.path2Need != 0u)
                return;
            std::vector<uint8_t> unit;
            unit.swap(carry.path2);
            if (!lane) un5RecordDirect(2u, cmd, unit.data(), static_cast<uint32_t>(unit.size() / 16u), 0u);
            submitGifPacket(GifPathId::Path2, unit.data(), static_cast<uint32_t>(unit.size()), true, carry.path2Hl);
        }
        while (qw != 0u)
        {
            if (imageQwc != 0u)
            {
                const uint32_t chunkQw = std::min<uint32_t>(imageQwc, qw);
                // buffer reaproveitado (so cresce): antes um vector novo e zerado a cada pedaco de imagem
                static thread_local std::vector<uint8_t> imagePacket;
                if (imagePacket.size() < 16u + static_cast<size_t>(chunkQw) * 16u)
                    imagePacket.resize(16u + static_cast<size_t>(chunkQw) * 16u);
                std::memset(imagePacket.data(), 0, 16u);
                const uint64_t imageTag =
                    static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                    ((imageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                    (static_cast<uint64_t>(kGifFmtImage) << 58);
                std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
                std::memcpy(imagePacket.data() + 16u, p, static_cast<size_t>(chunkQw) * 16u);
                if (!lane) un5RecordDirect(1u, cmd, p, chunkQw, imageQwc - chunkQw);
                submitGifPacket(GifPathId::Path2, imagePacket.data(), 16u + chunkQw * 16u, true, imageHl);
                p += chunkQw * 16u;
                qw -= chunkQw;
                imageQwc -= chunkQw;
                if (imageQwc == 0u)
                    imageHl = false;
                continue;
            }

            {
                uint64_t ovTag = 0u, ovUnit = 0u;
                const int64_t ovOff = un5Path2TagOverflow(p, qw * 16u, ovTag, ovUnit);
                if (ovOff >= 0 && ovUnit <= kPath2CarryMax)
                {
                    // manda as tags completas e segura a ultima ate o proximo DIRECT completar os dados
                    if (ovOff > 0)
                        submitGifPacket(GifPathId::Path2, p, static_cast<uint32_t>(ovOff), true, directHl);
                    carry.path2.assign(p + ovOff, p + qw * 16u);
                    carry.path2Need = ovUnit - (static_cast<uint64_t>(qw) * 16u - static_cast<uint64_t>(ovOff));
                    carry.path2Hl = directHl;
                    if (!lane) un5RecordDirect(0u, cmd, p, qw, 0u);
                    static uint32_t s_carryLogs = 0u;
                    if (s_carryLogs < 4u)
                    {
                        ++s_carryLogs;
                        std::fprintf(stderr, "[UN5 vif1] DIRECT%s qw=%u: tag %s em 0x%llx continua no proximo DIRECT (faltam %llu bytes)\n",
                                     directHl ? "HL" : "", qw, ((ovTag >> 58) & 3u) == 0u ? "PACKED" : "REGLIST",
                                     static_cast<unsigned long long>(ovOff), static_cast<unsigned long long>(carry.path2Need));
                    }
                    break;
                }
            }
            submitGifPacket(GifPathId::Path2, p, qw * 16u, true, directHl);
            const uint32_t pendingImageQw = pendingGifImageQwc(p, qw * 16u);
            if (!lane) un5RecordDirect(0u, cmd, p, qw, pendingImageQw);
            if (pendingImageQw != 0u)
            {
                imageQwc = pendingImageQw;
                imageHl = directHl;
            }
            break;
        }
    };


    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        if (carry.unpackNeed != 0u)
        {
            const uint32_t take = std::min<uint32_t>(carry.unpackNeed, sizeBytes - pos);
            if (take == 0u)
                break;
            carry.unpack.insert(carry.unpack.end(), data + pos, data + pos + take);
            carry.unpackNeed -= take;
            pos += take;
            if (carry.unpackNeed == 0u)
            {
                std::vector<uint8_t> assembled;
                assembled.swap(carry.unpack);
                processVIF1Data(assembled.data(), static_cast<uint32_t>(assembled.size()));
            }
            continue;
        }

        // Resto de um MPG que atravessou o fim do bloco de DMA anterior: o microcodigo
        // continua no inicio deste bloco, sem codigo VIF na frente.
        if (carry.mpgRemainBytes != 0u)
        {
            const uint32_t chunk = std::min<uint32_t>(carry.mpgRemainBytes, sizeBytes - pos);
            if (chunk == 0u)
                break;
            if (vuCode && carry.mpgDest < PS2_VU1_CODE_SIZE)
            {
                const uint32_t copy = std::min<uint32_t>(chunk, PS2_VU1_CODE_SIZE - carry.mpgDest);
                std::memcpy(vuCode + carry.mpgDest, data + pos, copy);
                codeModified();
            }
            carry.mpgDest += chunk;
            carry.mpgRemainBytes -= chunk;
            pos += chunk;
            continue;
        }

        // [UN5 fix] Resto de um DIRECT/DIRECTHL que nao coube neste bloco de DMA:
        // os dados continuam no inicio do proximo bloco, sem codigo VIF na frente.
        if (carry.directRemainQw != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }
            const uint32_t chunkQw = std::min<uint32_t>(carry.directRemainQw, availableQw);
            sendPath2Data(data + pos, chunkQw, carry.directRemainHl, 0u);
            pos += chunkQw * 16u;
            carry.directRemainQw -= chunkQw;
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        if (!lane)
        {
            // [UN5 diag] histograma de comandos VIF1 (ve se o jogo chama microprogramas do VU1).
            static uint64_t s_un5VifOps[128] = {};
            static uint64_t s_un5VifTotal = 0;
            ++s_un5VifOps[(cmd >> 24) & 0x7F];
            if (s_un5VifTotal >= 20000u && s_un5VifTotal < 20400u)
                std::fprintf(stderr, "[UN5 vifseq] #%llu cmd=0x%08x pos=%u/%u\n",
                             static_cast<unsigned long long>(s_un5VifTotal), cmd, pos - 4u, sizeBytes);
            static const bool s_diag = [] { const char *e = std::getenv("PS2_UN5_DIAG"); return e && e[0] == '1'; }(); // PS2_UN5_DIAG=1 liga
            if ((++s_un5VifTotal % 5000u) == 0u && s_diag)
            {
                uint64_t unpack = 0;
                for (uint32_t k = 0x60; k < 0x80; ++k)
                    unpack += s_un5VifOps[k];
                std::fprintf(stderr, "[UN5 vif1ops] total=%llu NOP=%llu STCYCL=%llu OFFSET=%llu BASE=%llu ITOP=%llu STMOD=%llu MSKPATH3=%llu MARK=%llu FLUSHE=%llu FLUSH=%llu FLUSHA=%llu MSCAL=%llu MSCALF=%llu MSCNT=%llu STMASK=%llu STROW=%llu STCOL=%llu MPG=%llu DIRECT=%llu DIRECTHL=%llu UNPACK=%llu\n",
                             (unsigned long long)s_un5VifTotal, (unsigned long long)s_un5VifOps[0], (unsigned long long)s_un5VifOps[1],
                             (unsigned long long)s_un5VifOps[2], (unsigned long long)s_un5VifOps[3], (unsigned long long)s_un5VifOps[4],
                             (unsigned long long)s_un5VifOps[5], (unsigned long long)s_un5VifOps[6], (unsigned long long)s_un5VifOps[7],
                             (unsigned long long)s_un5VifOps[0x10], (unsigned long long)s_un5VifOps[0x11], (unsigned long long)s_un5VifOps[0x13],
                             (unsigned long long)s_un5VifOps[0x14], (unsigned long long)s_un5VifOps[0x15], (unsigned long long)s_un5VifOps[0x17],
                             (unsigned long long)s_un5VifOps[0x20], (unsigned long long)s_un5VifOps[0x30], (unsigned long long)s_un5VifOps[0x31],
                             (unsigned long long)s_un5VifOps[0x4A], (unsigned long long)s_un5VifOps[0x50], (unsigned long long)s_un5VifOps[0x51],
                             (unsigned long long)unpack);
            }
        }
        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        regs.code = cmd;
        regs.num = num;
        if (irq)
            regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            regs.ofst = imm & 0x3FFu;
            regs.tops = regs.base & 0x3FFu;
            regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            if (t_cutFinder)
            {
                t_cutFinder->stopped = true;
                t_cutFinder = nullptr;
                if (lane)
                    return;
                // the helper has run all before this: go on from there, alone
                if (splitMode() != 2)
                    helper().wait();
                std::memcpy(vuData, helper().lane.data, PS2_VU1_DATA_SIZE);
                g_ps2Vu1Main->state() = helper().lane.vu.state();
                t_vif1Walk = 0;
                t_vif1Out = splitMode() == 2 ? s_keep : nullptr;
            }
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            regs.mark = imm;
            regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = regs.tops & 0x3FFu;
            const uint32_t runItop = regs.itops & 0x3FFu;
            regs.top = runTop;
            if (t_cutFinder)
                ++t_cutFinder->calls;
            if (!lane)
                ++s_callsSeen;
            regs.itop = runItop;

            const bool dbf = (regs.stat & (1u << 7)) != 0u;
            if (dbf)
                regs.tops = regs.base & 0x3FFu;
            else
                regs.tops = (regs.base + regs.ofst) & 0x3FFu;
            regs.stat ^= (1u << 7); // toggle DBF

            if (t_vif1Walk == 1)
                continue;
            if (lane)
                lane->vu.execute(vuCode, PS2_VU1_CODE_SIZE, vuData, PS2_VU1_DATA_SIZE, *g_ps2DirectGifGs, this, startPC, runTop, runItop, 65536);
            else if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = regs.tops & 0x3FFu;
            const uint32_t runItop = regs.itops & 0x3FFu;
            regs.top = runTop;
            if (t_cutFinder)
                ++t_cutFinder->calls;
            if (!lane)
                ++s_callsSeen;
            regs.itop = runItop;

            const bool dbf = (regs.stat & (1u << 7)) != 0u;
            if (dbf)
                regs.tops = regs.base & 0x3FFu;
            else
                regs.tops = (regs.base + regs.ofst) & 0x3FFu;
            regs.stat ^= (1u << 7); // toggle DBF

            if (t_vif1Walk == 1)
                continue;
            if (lane)
                lane->vu.resume(vuCode, PS2_VU1_CODE_SIZE, vuData, PS2_VU1_DATA_SIZE, *g_ps2DirectGifGs, this, runTop, runItop, 65536);
            else if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            if (t_cutFinder && imm == 0u)
            {
                const int at = t_cutFinder->load(data + pos - 4u, sizeBytes - pos + 4u, regs.cycle);
                if (at == 2)
                {
                    t_cutFinder = nullptr;
                    if (lane)
                        return; // the rest is the other's
                    t_vif1Walk = 0;
                    t_vif1Out = s_keep;
                }
                else if (at == 1 && !lane)
                    t_vif1Walk = 2;
            }
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            // O microcodigo pode atravessar o fim deste bloco de DMA (cadeias com REF):
            // copia o que ha aqui e guarda o resto para o inicio do proximo bloco.
            const uint32_t available = sizeBytes - pos;
            const uint32_t here = std::min<uint32_t>(mpgBytes, available);
            if (vuCode && destAddr < PS2_VU1_CODE_SIZE && here > 0u)
            {
                const uint32_t copyBytes = std::min<uint32_t>(here, PS2_VU1_CODE_SIZE - destAddr);
                // Reenvio do mesmo microprograma nao invalida o codigo ja compilado.
                if (std::memcmp(vuCode + destAddr, data + pos, copyBytes) != 0)
                {
                    std::memcpy(vuCode + destAddr, data + pos, copyBytes);
                    codeModified();
                }
            }
            if (here < mpgBytes)
            {
                carry.mpgRemainBytes = mpgBytes - here;
                carry.mpgDest = destAddr + here;
                pos = sizeBytes;
                break;
            }
            pos += mpgBytes;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;

            const bool directHl = (opcode == VIF_DIRECTHL);
            if (truncated)
            {
                const uint32_t fullQw = (imm == 0u) ? 65536u : imm;
                carry.directRemainQw = fullQw - qwCount;
                carry.directRemainHl = directHl;
            }
            if (qwCount > 0)
            {
                sendPath2Data(data + pos, qwCount, directHl, cmd);
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = regs.cycle & 0xFFu;
            uint32_t wl = (regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (totalBytes > 0u && pos + totalBytes > sizeBytes)
            {
                // Os dados continuam no proximo bloco de DMA: guarda comando + dados.
                carry.unpack.resize(4u);
                std::memcpy(carry.unpack.data(), &cmd, 4u);
                carry.unpack.insert(carry.unpack.end(), data + pos, data + sizeBytes);
                carry.unpackNeed = totalBytes - (sizeBytes - pos);
                pos = sizeBytes;
                break;
            }

            static FastUnpackCheck *const s_checkAll = vif1FastUnpackCheck() ? new FastUnpackCheck() : nullptr;
            FastUnpackCheck *const s_check = lane ? nullptr : s_checkAll;
            bool checkFast = false;
            if (vuData && totalBytes > 0u && vif1FastUnpackOn())
            {
                UnpackParams u{writeVectorCount, vuAddr, cl, wl, regs.mode & 3u, maskEnable, regs.mask,
                               regs.row, regs.col};
                if (s_check)
                {
                    // resultado do rapido em s_check, a memoria real segue pelo generico abaixo e e comparada no fim
                    std::memcpy(s_check->vu, vuData, sizeof(s_check->vu));
                    std::memcpy(s_check->row, regs.row, sizeof(s_check->row));
                    u.row = s_check->row;
                    checkFast = unpackFast(s_check->vu, data + pos, vn, vl, zeroExtend, u);
                }
                else if (unpackFast(vuData, data + pos, vn, vl, zeroExtend, u))
                {
                    pos += totalBytes;
                    continue;
                }
            }

            if (vuData && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, vuData + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = packed & 0x1Fu;
                        decompressed[1] = (packed >> 5) & 0x1Fu;
                        decompressed[2] = (packed >> 10) & 0x1Fu;
                        decompressed[3] = (packed >> 15) & 0x01u;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (regs.mode == 0u || regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(vuData + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + regs.row[field];
                                    if (mode == 2u)
                                        regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(vuData + destOff, lanes, sizeof(lanes));
                }
            }
            if (checkFast)
            {
                ++s_check->n;
                const bool same = std::memcmp(s_check->vu, vuData, sizeof(s_check->vu)) == 0 &&
                                  std::memcmp(s_check->row, regs.row, sizeof(s_check->row)) == 0;
                if (!same && ++s_check->bad <= 20u)
                    std::fprintf(stderr, "[vif1 unpack] rapido diferente: vn=%u vl=%u num=%u cl=%u wl=%u modo=%u addr=0x%x\n", vn, vl,
                                 writeVectorCount, cl, wl, regs.mode & 3u, vuAddr);
                if ((s_check->n & 0xFFFFu) == 0u)
                    std::fprintf(stderr, "[vif1 unpack] %llu conferidos, %llu diferentes\n", static_cast<unsigned long long>(s_check->n),
                                 static_cast<unsigned long long>(s_check->bad));
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
}
