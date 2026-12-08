#include <vector>
// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <smmintrin.h>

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
static uint32_t s_un5DirectRemainQw = 0u;
// Resto de um MPG que nao coube no bloco de DMA atual (continua no proximo bloco).
static uint32_t s_vif1MpgRemainBytes = 0u;
static uint32_t s_vif1MpgDest = 0u;
// UNPACK cujos dados atravessam o fim do bloco de DMA: junta o comando e os dados ate
// completar e entao processa como um UNPACK inteiro.
static std::vector<uint8_t> s_vif1PendingUnpack;
static uint32_t s_vif1PendingUnpackNeed = 0u;
static bool s_un5DirectRemainHl = false;
// Tag PACKED/REGLIST do PATH2 cujos dados passam do fim do DIRECT/DIRECTHL: no PS2 o GIF continua a tag com os qwords
// do proximo DIRECT. Guarda tag + dados ate completar e manda a unidade inteira (UN5: rastro do shuriken, lista de
// 36..72 vertices dividida em DIRECTHL de 33 qw + o resto; lido como tags novas, virava FRAME/XYZ de lixo).
static std::vector<uint8_t> s_path2Carry;
static uint64_t s_path2CarryNeed = 0u; // bytes que ainda faltam
static bool s_path2CarryHl = false;
constexpr uint64_t kPath2CarryMax = 4u * 1024u * 1024u; // tag maior que isso e lixo: nao segura

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    auto sendPath2Data = [&](const uint8_t *p, uint32_t qw, bool directHl, uint32_t cmd)
    {
        if (s_path2CarryNeed != 0u)
        {
            const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(s_path2CarryNeed, static_cast<uint64_t>(qw) * 16u));
            s_path2Carry.insert(s_path2Carry.end(), p, p + take);
            s_path2CarryNeed -= take;
            p += take;
            qw -= take / 16u;
            if (s_path2CarryNeed != 0u)
                return;
            std::vector<uint8_t> unit;
            unit.swap(s_path2Carry);
            un5RecordDirect(2u, cmd, unit.data(), static_cast<uint32_t>(unit.size() / 16u), 0u);
            submitGifPacket(GifPathId::Path2, unit.data(), static_cast<uint32_t>(unit.size()), true, s_path2CarryHl);
        }
        while (qw != 0u)
        {
            if (m_vif1PendingPath2ImageQwc != 0u)
            {
                const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, qw);
                // buffer reaproveitado (so cresce): antes um vector novo e zerado a cada pedaco de imagem
                static thread_local std::vector<uint8_t> imagePacket;
                if (imagePacket.size() < 16u + static_cast<size_t>(chunkQw) * 16u)
                    imagePacket.resize(16u + static_cast<size_t>(chunkQw) * 16u);
                std::memset(imagePacket.data(), 0, 16u);
                const uint64_t imageTag =
                    static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                    ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                    (static_cast<uint64_t>(kGifFmtImage) << 58);
                std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
                std::memcpy(imagePacket.data() + 16u, p, static_cast<size_t>(chunkQw) * 16u);
                un5RecordDirect(1u, cmd, p, chunkQw, m_vif1PendingPath2ImageQwc - chunkQw);
                submitGifPacket(GifPathId::Path2, imagePacket.data(), 16u + chunkQw * 16u, true, m_vif1PendingPath2DirectHl);
                p += chunkQw * 16u;
                qw -= chunkQw;
                m_vif1PendingPath2ImageQwc -= chunkQw;
                if (m_vif1PendingPath2ImageQwc == 0u)
                    m_vif1PendingPath2DirectHl = false;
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
                    s_path2Carry.assign(p + ovOff, p + qw * 16u);
                    s_path2CarryNeed = ovUnit - (static_cast<uint64_t>(qw) * 16u - static_cast<uint64_t>(ovOff));
                    s_path2CarryHl = directHl;
                    un5RecordDirect(0u, cmd, p, qw, 0u);
                    static uint32_t s_carryLogs = 0u;
                    if (s_carryLogs < 4u)
                    {
                        ++s_carryLogs;
                        std::fprintf(stderr, "[UN5 vif1] DIRECT%s qw=%u: tag %s em 0x%llx continua no proximo DIRECT (faltam %llu bytes)\n",
                                     directHl ? "HL" : "", qw, ((ovTag >> 58) & 3u) == 0u ? "PACKED" : "REGLIST",
                                     static_cast<unsigned long long>(ovOff), static_cast<unsigned long long>(s_path2CarryNeed));
                    }
                    break;
                }
            }
            submitGifPacket(GifPathId::Path2, p, qw * 16u, true, directHl);
            const uint32_t pendingImageQw = pendingGifImageQwc(p, qw * 16u);
            un5RecordDirect(0u, cmd, p, qw, pendingImageQw);
            if (pendingImageQw != 0u)
            {
                m_vif1PendingPath2ImageQwc = pendingImageQw;
                m_vif1PendingPath2DirectHl = directHl;
            }
            break;
        }
    };


    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        if (s_vif1PendingUnpackNeed != 0u)
        {
            const uint32_t take = std::min<uint32_t>(s_vif1PendingUnpackNeed, sizeBytes - pos);
            if (take == 0u)
                break;
            s_vif1PendingUnpack.insert(s_vif1PendingUnpack.end(), data + pos, data + pos + take);
            s_vif1PendingUnpackNeed -= take;
            pos += take;
            if (s_vif1PendingUnpackNeed == 0u)
            {
                std::vector<uint8_t> assembled;
                assembled.swap(s_vif1PendingUnpack);
                processVIF1Data(assembled.data(), static_cast<uint32_t>(assembled.size()));
            }
            continue;
        }

        // Resto de um MPG que atravessou o fim do bloco de DMA anterior: o microcodigo
        // continua no inicio deste bloco, sem codigo VIF na frente.
        if (s_vif1MpgRemainBytes != 0u)
        {
            const uint32_t chunk = std::min<uint32_t>(s_vif1MpgRemainBytes, sizeBytes - pos);
            if (chunk == 0u)
                break;
            if (m_vu1Code && s_vif1MpgDest < PS2_VU1_CODE_SIZE)
            {
                const uint32_t copy = std::min<uint32_t>(chunk, PS2_VU1_CODE_SIZE - s_vif1MpgDest);
                std::memcpy(m_vu1Code + s_vif1MpgDest, data + pos, copy);
                markVU1CodeModified();
            }
            s_vif1MpgDest += chunk;
            s_vif1MpgRemainBytes -= chunk;
            pos += chunk;
            continue;
        }

        // [UN5 fix] Resto de um DIRECT/DIRECTHL que nao coube neste bloco de DMA:
        // os dados continuam no inicio do proximo bloco, sem codigo VIF na frente.
        if (s_un5DirectRemainQw != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }
            const uint32_t chunkQw = std::min<uint32_t>(s_un5DirectRemainQw, availableQw);
            sendPath2Data(data + pos, chunkQw, s_un5DirectRemainHl, 0u);
            pos += chunkQw * 16u;
            s_un5DirectRemainQw -= chunkQw;
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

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
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            // O microcodigo pode atravessar o fim deste bloco de DMA (cadeias com REF):
            // copia o que ha aqui e guarda o resto para o inicio do proximo bloco.
            const uint32_t available = sizeBytes - pos;
            const uint32_t here = std::min<uint32_t>(mpgBytes, available);
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && here > 0u)
            {
                const uint32_t copyBytes = std::min<uint32_t>(here, PS2_VU1_CODE_SIZE - destAddr);
                // Reenvio do mesmo microprograma nao invalida o codigo ja compilado.
                if (std::memcmp(m_vu1Code + destAddr, data + pos, copyBytes) != 0)
                {
                    std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                    markVU1CodeModified();
                }
            }
            if (here < mpgBytes)
            {
                s_vif1MpgRemainBytes = mpgBytes - here;
                s_vif1MpgDest = destAddr + here;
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
                s_un5DirectRemainQw = fullQw - qwCount;
                s_un5DirectRemainHl = directHl;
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
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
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
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (totalBytes > 0u && pos + totalBytes > sizeBytes)
            {
                // Os dados continuam no proximo bloco de DMA: guarda comando + dados.
                s_vif1PendingUnpack.resize(4u);
                std::memcpy(s_vif1PendingUnpack.data(), &cmd, 4u);
                s_vif1PendingUnpack.insert(s_vif1PendingUnpack.end(), data + pos, data + sizeBytes);
                s_vif1PendingUnpackNeed = totalBytes - (sizeBytes - pos);
                pos = sizeBytes;
                break;
            }

            static FastUnpackCheck *s_check = vif1FastUnpackCheck() ? new FastUnpackCheck() : nullptr;
            bool checkFast = false;
            if (m_vu1Data && totalBytes > 0u && vif1FastUnpackOn())
            {
                UnpackParams u{writeVectorCount, vuAddr, cl, wl, vif1_regs.mode & 3u, maskEnable, vif1_regs.mask,
                               vif1_regs.row, vif1_regs.col};
                if (s_check)
                {
                    // resultado do rapido em s_check, a memoria real segue pelo generico abaixo e e comparada no fim
                    std::memcpy(s_check->vu, m_vu1Data, sizeof(s_check->vu));
                    std::memcpy(s_check->row, vif1_regs.row, sizeof(s_check->row));
                    u.row = s_check->row;
                    checkFast = unpackFast(s_check->vu, data + pos, vn, vl, zeroExtend, u);
                }
                else if (unpackFast(m_vu1Data, data + pos, vn, vl, zeroExtend, u))
                {
                    pos += totalBytes;
                    continue;
                }
            }

            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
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
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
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
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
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
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            if (checkFast)
            {
                ++s_check->n;
                const bool same = std::memcmp(s_check->vu, m_vu1Data, sizeof(s_check->vu)) == 0 &&
                                  std::memcmp(s_check->row, vif1_regs.row, sizeof(s_check->row)) == 0;
                if (!same && ++s_check->bad <= 20u)
                    std::fprintf(stderr, "[vif1 unpack] rapido diferente: vn=%u vl=%u num=%u cl=%u wl=%u modo=%u addr=0x%x\n", vn, vl,
                                 writeVectorCount, cl, wl, vif1_regs.mode & 3u, vuAddr);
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
