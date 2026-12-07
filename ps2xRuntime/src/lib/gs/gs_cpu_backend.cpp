#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <immintrin.h>
#endif
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include <iostream>
#include <stdexcept>

using namespace GSInternal;

// Funcoes do laco por pixel do rasterizador: forcadas inline (o MSVC nao inlinava sozinho).
#if defined(_MSC_VER)
#define GS_PIXEL_INLINE __forceinline
#else
#define GS_PIXEL_INLINE inline __attribute__((always_inline))
#endif

#if defined(_WIN32)
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey);
#pragma comment(lib, "user32.lib")
#endif

namespace
{
    // lotes do SubmitMany: [0]=trechos por faixas [1]=prims neles [2]=prims em sequencia [3]=ns por faixas [4]=ns em sequencia
    std::atomic<uint64_t> g_un5Batch[5];
    int s_un5DumpPresentFb112 = 0; // depois de um dump da copia, grava o fb112 no proximo present
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    // static_cast<int>(std::floor(v)) sem a chamada de funcao (o MSVC com SSE2 nao gera roundss).
    // Mesmo resultado para |v| < 2^31 e para NaN.
    inline int floorToInt(float v)
    {
        const int i = static_cast<int>(v);
        return (v < static_cast<float>(i)) ? i - 1 : i;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    GS_PIXEL_INLINE int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    GS_PIXEL_INLINE bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    GS_PIXEL_INLINE PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    GS_PIXEL_INLINE bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    GS_PIXEL_INLINE TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    inline uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        // dst + trunc(delta * factor / 255) sem divisao: (n + 1 + (n >> 8)) >> 8 == n / 255
        // para 0 <= n <= 65025 (|delta| <= 255, factor <= 255); o sinal e tratado a parte
        // para manter o arredondamento para zero da versao com '/'. O resultado ja fica em 0..255.
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        const int n = delta * static_cast<int>(factor);
        const int m = n < 0 ? -n : n;
        const int q = (m + 1 + (m >> 8)) >> 8;
        return static_cast<uint8_t>(static_cast<int>(dst) + (n < 0 ? -q : q));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            // PSM que nao existe na GS: como no PCSX2 (GSLocalMemory comeca todas as entradas em 32 bits), vale CT32.
            // O UN5 baixa a tela com SPSM=11 no sceGsExecStoreImage (print do bloqueio de UJ, 0x10f9a0): lido como
            // nulo, a imagem dos cacos (TEX_strbreak) ficava preta.
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        }
    }
    Reset();
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}

void GSCpuBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_paletteValid = false;
    ++m_paletteEpoch;
    m_texturePageCache.Invalidate();
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || batch.vertexCount == 0u)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    DrawPrimitive(batch);
    g_un5Batch[2].fetch_add(1u, std::memory_order_relaxed);
    g_un5Batch[4].fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    m_paletteValid = false;
    ++m_paletteEpoch;
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    if (tex0.csm == 0u && thirtyTwoBit)
    {
        // CSM1 de 32 bits (o caso do jogo): o CLUT e um canto 16x16 de uma pagina CT32, linear no cbp. Palavra de cada
        // entrada calculada uma vez, no lugar de ReadTexture (switch de formato + endereco) 256 vezes por troca de CLUT.
        static const std::array<uint16_t, 256> s_word = []
        {
            std::array<uint16_t, 256> t{};
            for (uint32_t i = 0; i < 256u; ++i)
            {
                const uint32_t source = swizzleClutIndexCSM1(i);
                const uint32_t x = source & 0x0Fu, y = source >> 4u;
                const uint32_t block = (y >> 3u) * 2u + (x >> 3u);
                const uint32_t by = y & 7u, bx = x & 7u;
                t[i] = static_cast<uint16_t>(block * 64u + (by >> 1u) * 16u + (bx >> 1u) * 4u + (bx & 1u) + (by & 1u) * 2u);
            }
            return t;
        }();
        const uint32_t base = tex0.cbp * 256u;
        const uint32_t rawMask = tex0.cpsm == GS_PSM_CT24 ? 0x00FFFFFFu : 0xFFFFFFFFu;
        for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
        {
            uint32_t raw;
            std::memcpy(&raw, m_vram + ((base + s_word[entry] * 4u) & 0x3FFFFCu), 4u);
            raw &= rawMask;
            const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & 0x0FFu;
            m_clut[destination] = static_cast<uint16_t>(raw & 0xFFFFu);
            m_clut[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
        return;
    }

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY); 
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            m_clut[destination] = static_cast<uint16_t>(raw);
        }
        else
        {
            m_clut[destination] = static_cast<uint16_t>(raw & 0xFFFFu);
            m_clut[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
    }
}

void GSCpuBackend::Flush()
{
    // CPU backend is immediate. GPU backends may submit command buffers here.
}

void GSCpuBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_texturePageCache.Invalidate();
}

void GSCpuBackend::Sync(GSSyncReason)
{
    // CPU backend is immediate. GPU backends may wait on fences/readbacks here.
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

// UN5: sprites grandes sao desenhados em varias threads (faixas de linhas). Cada thread usa
// seu proprio cache de paginas de textura, porque o m_texturePageCache nao e thread-safe.
namespace
{
    thread_local GSMem::TexturePageCache *t_un5PageCache = nullptr;

    // Renderizacao por faixas (SubmitMany): a thread de indice t_bandIndex (de t_bandCount) so
    // desenha as linhas y com (y / 8) % t_bandCount == t_bandIndex. -1 = desenha tudo.
    thread_local int t_bandIndex = -1;
    thread_local int t_bandCount = 1;
    constexpr int kBandRowShift = 3;

    inline bool bandOwnsRow(int y)
    {
        return t_bandIndex < 0 ||
               static_cast<int>(static_cast<uint32_t>(y >> kBandRowShift) % static_cast<uint32_t>(t_bandCount)) == t_bandIndex;
    }
    // So uma thread por lote atualiza estatisticas e logs de diagnostico.
    inline bool bandIsPrimary() { return t_bandIndex <= 0; }
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return GSMem::ReadTexture(t_un5PageCache ? *t_un5PageCache : m_texturePageCache, m_vram, psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

// [UN5 diag] Primitivas que cobrem quase a tela toda (fundos, fades) vao para un5_gs_big.txt,
// junto com as limpezas de tela. Serve para comparar a transicao dos logos com o original.
namespace
{
    std::atomic<uint32_t> g_un5PresentCount{0u};
    // Contagem por quadro: primitivas sem/com textura e area aproximada (bbox) de cada.
    std::atomic<uint32_t> g_un5FrameUntexPrims{0u};
    std::atomic<uint64_t> g_un5FrameUntexArea{0u};
    std::atomic<uint32_t> g_un5FrameTexPrims{0u};
    std::atomic<uint64_t> g_un5FrameTexArea{0u};
    std::mutex g_un5BigMutex;

    // [UN5 perf] Quem gasta pixel: por tipo de primitiva e estado (textura, blend, filtro...).
    struct Un5PrimStat
    {
        uint32_t count = 0u;
        uint64_t area = 0u;
    };
    std::mutex g_un5PrimStatMutex;
    std::vector<std::pair<uint64_t, Un5PrimStat>> g_un5PrimStats;
    uint32_t g_un5PrimStatLogs = 0u;

    void un5PrimStat(int kind, const GSDrawState &state, uint64_t area)
    {
        const auto &ctx = state.context;
        const uint64_t test = ctx.test;
        uint64_t key = static_cast<uint64_t>(kind);
        key |= static_cast<uint64_t>(state.prim.tme ? 1u : 0u) << 4;
        key |= static_cast<uint64_t>(state.prim.fst ? 1u : 0u) << 5;
        key |= static_cast<uint64_t>(state.prim.abe ? 1u : 0u) << 6;
        key |= static_cast<uint64_t>(state.prim.iip ? 1u : 0u) << 7;
        key |= static_cast<uint64_t>(state.prim.fge ? 1u : 0u) << 8;
        key |= static_cast<uint64_t>(state.linearFilter ? 1u : 0u) << 9;
        key |= static_cast<uint64_t>(test & 1u) << 10;                // ATE
        key |= static_cast<uint64_t>((test >> 16) & 1u) << 11;        // ZTE
        key |= static_cast<uint64_t>((test >> 17) & 3u) << 12;        // ZTST
        key |= static_cast<uint64_t>(ctx.zbuf.zmask ? 1u : 0u) << 14;
        key |= static_cast<uint64_t>(state.prim.tme ? (ctx.tex0.psm & 0x3Fu) : 0x3Fu) << 16;
        key |= static_cast<uint64_t>(ctx.frame.psm & 0x3Fu) << 24;
        key |= static_cast<uint64_t>(ctx.tex0.tfx & 3u) << 32;
        key |= static_cast<uint64_t>(ctx.alpha & 0xFFu) << 40;
        std::lock_guard<std::mutex> lock(g_un5PrimStatMutex);
        for (auto &e : g_un5PrimStats)
        {
            if (e.first == key)
            {
                ++e.second.count;
                e.second.area += area;
                return;
            }
        }
        g_un5PrimStats.push_back({key, Un5PrimStat{1u, area}});
    }

    // [UN5 perf] tempo de host por tipo de trabalho do GS, somado entre dois logs.
    enum Un5GsTime { kUn5TTri, kUn5TSprite, kUn5TLine, kUn5TUpload, kUn5TLocal, kUn5TPresent, kUn5TCount };
    std::atomic<uint64_t> g_un5GsTimeNs[kUn5TCount];
    // area de sprites: [0]=texturizado rapido [1]=texturizado lento [2]=sem textura rapido [3]=sem textura lento
    std::atomic<uint64_t> g_un5SpriteArea[4];
    // tempo e pixels por caminho: [0]=tex CT32 direto [1]=tex rapido generico [2]=tex lento [3]=limpeza rapida [4]=sem textura lento
    std::atomic<uint64_t> g_un5PathNs[5];
    std::atomic<uint64_t> g_un5PathPx[5];
    struct Un5PathTimer
    {
        int idx;
        uint64_t px;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        Un5PathTimer(int i, uint64_t p) : idx(i), px(p) {}
        ~Un5PathTimer()
        {
            g_un5PathNs[idx].fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - t0).count()),
                                       std::memory_order_relaxed);
            g_un5PathPx[idx].fetch_add(px, std::memory_order_relaxed);
        }
    };
    struct Un5GsTimer
    {
        int idx;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        explicit Un5GsTimer(int i) : idx(i) {}
        ~Un5GsTimer()
        {
            g_un5GsTimeNs[idx].fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - t0).count()),
                                         std::memory_order_relaxed);
        }
    };

    void un5PrimStatFlush(uint32_t frame)
    {
        std::lock_guard<std::mutex> lock(g_un5PrimStatMutex);
        // A cada ~4 s (antes: a cada 120 presents, so os 30 primeiros; nao pegava a lentidao do menu).
        (void)frame;
        static auto s_lastFlush = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - s_lastFlush < std::chrono::seconds(4) || g_un5PrimStatLogs >= 2000u)
            return;
        s_lastFlush = std::chrono::steady_clock::now();
        ++g_un5PrimStatLogs;
        std::sort(g_un5PrimStats.begin(), g_un5PrimStats.end(),
                  [](const auto &a, const auto &b) { return a.second.area > b.second.area; });
        static const char *kKinds[] = {"?", "tri", "sprite", "line"};
        {
            static auto s_last = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            uint64_t t[kUn5TCount];
            for (int i = 0; i < kUn5TCount; ++i)
                t[i] = g_un5GsTimeNs[i].exchange(0u, std::memory_order_relaxed) / 1000000u;
            std::fprintf(stderr, "[UN5 perf] tempo em %lld ms: tri=%llu sprite=%llu linha=%llu upload=%llu copiaVram=%llu present=%llu (ms)\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last).count()),
                         (unsigned long long)t[0], (unsigned long long)t[1], (unsigned long long)t[2],
                         (unsigned long long)t[3], (unsigned long long)t[4], (unsigned long long)t[5]);
            uint64_t a[4];
            for (int i = 0; i < 4; ++i)
                a[i] = g_un5SpriteArea[i].exchange(0u, std::memory_order_relaxed) / 1000u;
            std::fprintf(stderr, "[UN5 perf] sprites (mil px): tex rapido=%llu tex lento=%llu semtex rapido=%llu semtex lento=%llu\n",
                         (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
            static const char *kPathNames[5] = {"texCT32", "texRapido", "texLento", "limpeza", "semtexLento"};
            std::fprintf(stderr, "[UN5 perf] caminhos:");
            for (int i = 0; i < 5; ++i)
            {
                const uint64_t ns = g_un5PathNs[i].exchange(0u, std::memory_order_relaxed);
                const uint64_t px = g_un5PathPx[i].exchange(0u, std::memory_order_relaxed);
                if (px != 0u)
                    std::fprintf(stderr, " %s=%llums/%llukpx(%.1fns/px)", kPathNames[i], (unsigned long long)(ns / 1000000u),
                                 (unsigned long long)(px / 1000u), static_cast<double>(ns) / static_cast<double>(px));
            }
            std::fprintf(stderr, "\n");
            uint64_t bt[5];
            for (int i = 0; i < 5; ++i)
                bt[i] = g_un5Batch[i].exchange(0u, std::memory_order_relaxed);
            std::fprintf(stderr, "[UN5 perf] lotes: faixas=%llu trechos/%llu prims em %llu ms | sequencia=%llu prims em %llu ms\n",
                         (unsigned long long)bt[0], (unsigned long long)bt[1], (unsigned long long)(bt[3] / 1000000u),
                         (unsigned long long)bt[2], (unsigned long long)(bt[4] / 1000000u));
            s_last = now;
        }
        std::fprintf(stderr, "[UN5 perf] 120 quadros, primitivas por area (top 8):\n");
        for (size_t i = 0; i < g_un5PrimStats.size() && i < 8u; ++i)
        {
            const uint64_t k = g_un5PrimStats[i].first;
            std::fprintf(stderr, "[UN5 perf]   %s n=%u area=%llu tme=%u fst=%u abe=%u iip=%u fge=%u lin=%u ate=%u zte=%u ztst=%u zmask=%u texpsm=0x%x fbpsm=0x%x tfx=%u alpha=0x%x\n",
                         kKinds[k & 3u], g_un5PrimStats[i].second.count,
                         static_cast<unsigned long long>(g_un5PrimStats[i].second.area),
                         unsigned((k >> 4) & 1u), unsigned((k >> 5) & 1u), unsigned((k >> 6) & 1u), unsigned((k >> 7) & 1u),
                         unsigned((k >> 8) & 1u), unsigned((k >> 9) & 1u), unsigned((k >> 10) & 1u), unsigned((k >> 11) & 1u),
                         unsigned((k >> 12) & 3u), unsigned((k >> 14) & 1u), unsigned((k >> 16) & 0x3Fu), unsigned((k >> 24) & 0x3Fu),
                         unsigned((k >> 32) & 3u), unsigned((k >> 40) & 0xFFu));
        }
        g_un5PrimStats.clear();
    }

    // Log de cada primitiva/transferencia/present em un5_gs_big.txt. Desligado; PS2_UN5_BIGLOG=<segundos>
    // liga a partir desse tempo desde o inicio (ate 60000 linhas).
    bool un5BigLogOn()
    {
        static const char *s_env = std::getenv("PS2_UN5_BIGLOG");
        // PS2_UN5_BIGLOG=F8: comeca quando F8 for apertado (Windows).
        if (s_env && (s_env[0] == 'F' || s_env[0] == 'f'))
        {
            static std::atomic<bool> s_on{false};
            if (s_on.load(std::memory_order_relaxed))
                return true;
#if defined(_WIN32)
            static std::atomic<int64_t> s_lastPoll{0};
            const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count();
            if (nowMs - s_lastPoll.load(std::memory_order_relaxed) >= 50)
            {
                s_lastPoll.store(nowMs, std::memory_order_relaxed);
                if (GetAsyncKeyState(0x77 /* VK_F8 */) & 0x8000)
                {
                    s_on.store(true, std::memory_order_relaxed);
                    std::fprintf(stderr, "[UN5 biglog] F8: gravando un5_gs_big.txt\n");
                }
            }
#endif
            return s_on.load(std::memory_order_relaxed);
        }
        static const double s_start = s_env ? std::atof(s_env) : -1.0;
        if (s_start < 0.0)
            return false;
        static const auto s_t0 = std::chrono::steady_clock::now();
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count() >= s_start;
    }
#define kUn5BigLogEnabled un5BigLogOn()

    void un5BigLog(const char *fmt, ...)
    {
        if (!kUn5BigLogEnabled)
            return;
        static FILE *s_file = nullptr;
        static uint32_t s_lines = 0u;
        std::lock_guard<std::mutex> lock(g_un5BigMutex);
        if (s_lines >= 60000u)
            return;
        if (!s_file)
        {
            s_file = std::fopen("un5_gs_big.txt", "w");
            if (!s_file)
            {
                s_lines = 60000u;
                return;
            }
        }
        va_list args;
        va_start(args, fmt);
        std::vfprintf(s_file, fmt, args);
        va_end(args);
        ++s_lines;
        std::fflush(s_file);
    }
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    if (bandIsPrimary())
    {
        ++m_workSerial;
        const int nv = (state.prim.type == GS_PRIM_SPRITE) ? 2 : 3;
        float x0 = batch.vertices[0].x, x1 = x0, y0 = batch.vertices[0].y, y1 = y0;
        for (int i = 1; i < nv; ++i)
        {
            x0 = std::min(x0, batch.vertices[i].x);
            x1 = std::max(x1, batch.vertices[i].x);
            y0 = std::min(y0, batch.vertices[i].y);
            y1 = std::max(y1, batch.vertices[i].y);
        }
        const uint64_t area = static_cast<uint64_t>(std::max(0.0f, x1 - x0)) * static_cast<uint64_t>(std::max(0.0f, y1 - y0));
        if (state.prim.tme)
        {
            g_un5FrameTexPrims.fetch_add(1u, std::memory_order_relaxed);
            g_un5FrameTexArea.fetch_add(area, std::memory_order_relaxed);
        }
        else
        {
            g_un5FrameUntexPrims.fetch_add(1u, std::memory_order_relaxed);
            g_un5FrameUntexArea.fetch_add(area, std::memory_order_relaxed);
        }
        // Sem textura e com area razoavel: candidatos a fundo/limpeza feitos em faixas.
        const bool untexBig = !state.prim.tme && area >= 4096u;
        (void)untexBig;
        // Por enquanto todas as primitivas: a copia fb0->fb112 e feita em faixas de 64 px.
        if (kUn5BigLogEnabled)
        {
            const GSVertex &c = batch.vertices[nv - 1];
            un5BigLog("f=%u prim t=%u tme=%u abe=%u iip=%u fst=%u ctxt=%u box=(%.0f,%.0f)-(%.0f,%.0f) ofs=(%d,%d) rgba=(%u,%u,%u,%u) rgba0=(%u,%u,%u,%u) "
                      "fbp=%u fbw=%u fpsm=0x%x fbmsk=0x%x zbp=%u zpsm=0x%x zmsk=%u test=0x%llx alpha=0x%llx pabe=%u fba=%llu "
                      "tbp=%u tbw=%u tpsm=0x%x tw=%u th=%u tcc=%u tfx=%u scis=(%d,%d)-(%d,%d) uv0=(%u,%u) uv1=(%u,%u) cbp=%u\n",
                      g_un5PresentCount.load(std::memory_order_relaxed),
                      static_cast<unsigned>(state.prim.type), static_cast<unsigned>(state.prim.tme), static_cast<unsigned>(state.prim.abe),
                      static_cast<unsigned>(state.prim.iip), static_cast<unsigned>(state.prim.fst), static_cast<unsigned>(state.prim.ctxt),
                      x0, y0, x1, y1, ctx.xyoffset.ofx >> 4, ctx.xyoffset.ofy >> 4,
                      static_cast<unsigned>(c.r), static_cast<unsigned>(c.g), static_cast<unsigned>(c.b), static_cast<unsigned>(c.a),
                      static_cast<unsigned>(batch.vertices[0].r), static_cast<unsigned>(batch.vertices[0].g),
                      static_cast<unsigned>(batch.vertices[0].b), static_cast<unsigned>(batch.vertices[0].a),
                      static_cast<unsigned>(ctx.frame.fbp), static_cast<unsigned>(ctx.frame.fbw), static_cast<unsigned>(ctx.frame.psm),
                      static_cast<unsigned>(ctx.frame.fbmsk), static_cast<unsigned>(ctx.zbuf.zbp), static_cast<unsigned>(ctx.zbuf.psm),
                      static_cast<unsigned>(ctx.zbuf.zmask), static_cast<unsigned long long>(ctx.test), static_cast<unsigned long long>(ctx.alpha),
                      static_cast<unsigned>(state.pabe), static_cast<unsigned long long>(ctx.fba),
                      static_cast<unsigned>(ctx.tex0.tbp0), static_cast<unsigned>(ctx.tex0.tbw), static_cast<unsigned>(ctx.tex0.psm),
                      static_cast<unsigned>(ctx.tex0.tw), static_cast<unsigned>(ctx.tex0.th), static_cast<unsigned>(ctx.tex0.tcc),
                      static_cast<unsigned>(ctx.tex0.tfx),
                      static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.y0), static_cast<int>(ctx.scissor.x1), static_cast<int>(ctx.scissor.y1),
                      static_cast<unsigned>(batch.vertices[0].u >> 4), static_cast<unsigned>(batch.vertices[0].v >> 4),
                      static_cast<unsigned>(c.u >> 4), static_cast<unsigned>(c.v >> 4), static_cast<unsigned>(ctx.tex0.cbp));
        }
    }
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
    {
        Un5GsTimer timer(kUn5TSprite);
        DrawSprite(batch);
        break;
    }
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
    {
        Un5GsTimer timer(kUn5TTri);
        DrawTriangle(batch);
        break;
    }
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
    {
        Un5GsTimer timer(kUn5TLine);
        DrawLine(batch);
        break;
    }
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        if (bandOwnsRow(py))
            WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
    if (kUn5BigLogEnabled && bandIsPrimary())
    {
        // Depois da ultima faixa da copia fb0 -> fb112 (sprite ctxt 1, x 448..512): compara o fb112 com o
        // fb0 escalado (v = y * 448 / 512) e conta os pixels diferentes (RGB).
        if (state.prim.type == GS_PRIM_SPRITE && ctx.frame.fbp == 112u && state.prim.tme && batch.vertices[1].x >= 511.0f)
        {
            uint32_t diff = 0u, total = 0u, fx = 0u, fy = 0u, fa = 0u, fb = 0u;
            for (uint32_t y = 0; y < 512u; y += 4u)
                for (uint32_t x = 0; x < 512u; x += 4u)
                {
                    const uint32_t a = ReadVramUnlocked(0u, 112u * 32u, 8u, x, y) & 0xFFFFFFu;
                    const uint32_t b = ReadVramUnlocked(0u, 0u, 8u, x, (y * 448u) / 512u) & 0xFFFFFFu;
                    ++total;
                    if (a != b && diff++ == 0u)
                    {
                        fx = x; fy = y; fa = a; fb = b;
                    }
                }
            static int s_copyDumps = 0;
            const int un5CopyIdx = s_copyDumps++;
            if (un5CopyIdx == 3 || un5CopyIdx == 60 || un5CopyIdx == 120)
            {
                auto dump = [&](const char *path, uint32_t base, uint32_t h)
                {
                    if (std::FILE *f = std::fopen(path, "wb"))
                    {
                        std::fprintf(f, "P6\n512 %u\n255\n", h);
                        for (uint32_t y = 0; y < h; ++y)
                            for (uint32_t x = 0; x < 512u; ++x)
                            {
                                const uint32_t c = ReadVramUnlocked(0u, base, 8u, x, y);
                                const unsigned char rgb[3] = {static_cast<unsigned char>(c), static_cast<unsigned char>(c >> 8), static_cast<unsigned char>(c >> 16)};
                                std::fwrite(rgb, 1, 3, f);
                            }
                        std::fclose(f);
                    }
                };
                char p0[128], p1[128];
                std::snprintf(p0, sizeof(p0), "ps2_debug_dumps/copy_fb0_%03d.ppm", un5CopyIdx);
                std::snprintf(p1, sizeof(p1), "ps2_debug_dumps/copy_fb112_%03d.ppm", un5CopyIdx);
                dump(p0, 0u, 448u);
                dump(p1, 112u * 32u, 512u);
                s_un5DumpPresentFb112 = 1;
            }
            un5BigLog("   copia: fb112 vs fb0 escalado: %u/%u diferentes, primeiro (%u,%u) fb112=%06x fb0=%06x | uv1=(%u,%u) tex0 tbp=%u tbw=%u psm=0x%x tw=%u th=%u\n",
                      diff, total, fx, fy, fa, fb, static_cast<unsigned>(batch.vertices[1].u >> 4), static_cast<unsigned>(batch.vertices[1].v >> 4),
                      static_cast<unsigned>(ctx.tex0.tbp0), static_cast<unsigned>(ctx.tex0.tbw), static_cast<unsigned>(ctx.tex0.psm),
                      static_cast<unsigned>(ctx.tex0.tw), static_cast<unsigned>(ctx.tex0.th));
        }
        // pixel do titulo "Mode Select" (fb0, 100,40) e da barra de baixo (100,420) depois da primitiva
        un5BigLog("   pix fb0(100,40)=%08x fb0(100,420)=%08x fb112(100,40)=%08x\n",
                  ReadVramUnlocked(0u, 0u, 8u, 100u, 40u), ReadVramUnlocked(0u, 0u, 8u, 100u, 420u),
                  ReadVramUnlocked(0u, 112u * 32u, 8u, 100u, 40u));
    }
}

// UN5: endereco PSMCT32 calculado direto (mesma conta do PixelStorageTraits<C32>::Address,
// sem a tabela de 256 KB por pixel). Devolve o byte em VRAM, ja com o wrap de 4 MB.
namespace
{
    constexpr uint8_t kUn5BlockC32[4][8] = {
        {0, 1, 4, 5, 16, 17, 20, 21},
        {2, 3, 6, 7, 18, 19, 22, 23},
        {8, 9, 12, 13, 24, 25, 28, 29},
        {10, 11, 14, 15, 26, 27, 30, 31},
    };
    constexpr uint8_t kUn5ColumnC32[8][8] = {
        {0, 1, 4, 5, 8, 9, 12, 13},
        {2, 3, 6, 7, 10, 11, 14, 15},
        {16, 17, 20, 21, 24, 25, 28, 29},
        {18, 19, 22, 23, 26, 27, 30, 31},
        {32, 33, 36, 37, 40, 41, 44, 45},
        {34, 35, 38, 39, 42, 43, 46, 47},
        {48, 49, 52, 53, 56, 57, 60, 61},
        {50, 51, 54, 55, 58, 59, 62, 63},
    };

    inline uint32_t un5C32Byte(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t page = (bp >> 5u) + (y >> 5u) * bw + (x >> 6u);
        const uint32_t pixel = page * 2048u + ((bp & 31u) + kUn5BlockC32[(y >> 3u) & 3u][(x >> 3u) & 7u]) * 64u +
                               kUn5ColumnC32[y & 7u][x & 7u];
        return (pixel * 4u) & (0x400000u - 4u);
    }

    // As tabelas de bloco e coluna do PSMCT32 se separam em parte da linha + parte da coluna
    // (Block[y][x] = Block[y][0] + Block[0][x], idem Column). Entao o endereco e
    // (un5C32RowBytes(y) + un5C32ColBytes(x)) & (4 MB - 4): a parte da linha sai uma vez por
    // linha e a da coluna vem de uma tabela por sprite. Mesmo resultado do un5C32Byte.
    inline uint32_t un5C32RowBytes(uint32_t bp, uint32_t bw, uint32_t y)
    {
        return (((bp >> 5u) + (y >> 5u) * bw) * 2048u + ((bp & 31u) + kUn5BlockC32[(y >> 3u) & 3u][0]) * 64u +
                kUn5ColumnC32[y & 7u][0]) * 4u;
    }
    inline uint32_t un5C32ColBytes(uint32_t x)
    {
        return ((x >> 6u) * 2048u + kUn5BlockC32[0][(x >> 3u) & 7u] * 64u + kUn5ColumnC32[0][x & 7u]) * 4u;
    }
    constexpr uint32_t kUn5VramMask4 = 0x400000u - 4u;

    // PSMZ32/Z24: mesmo layout do PSMCT32 com a tabela de blocos trocada (BlockZ32 = BlockC32 ^ 24).
    inline uint32_t un5Z32Byte(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t page = (bp >> 5u) + (y >> 5u) * bw + (x >> 6u);
        const uint32_t pixel = page * 2048u + ((bp & 31u) + (kUn5BlockC32[(y >> 3u) & 3u][(x >> 3u) & 7u] ^ 24u)) * 64u +
                               kUn5ColumnC32[y & 7u][x & 7u];
        return (pixel * 4u) & kUn5VramMask4;
    }

    // Versao separada linha + coluna do un5Z32Byte. O ^24 troca os bits 3 e 4 do bloco: o bit 3
    // vem so da parte da linha (Block[y][0] in {0,2,8,10}) e o bit 4 so da coluna, entao
    // (Block[y][0] ^ 8) + (Block[0][x] ^ 16) == Block[y][x] ^ 24.
    inline uint32_t un5Z32RowBytes(uint32_t bp, uint32_t bw, uint32_t y)
    {
        return (((bp >> 5u) + (y >> 5u) * bw) * 2048u + ((bp & 31u) + (kUn5BlockC32[(y >> 3u) & 3u][0] ^ 8u)) * 64u +
                kUn5ColumnC32[y & 7u][0]) * 4u;
    }
    inline uint32_t un5Z32ColBytes(uint32_t x)
    {
        return ((x >> 6u) * 2048u + (kUn5BlockC32[0][(x >> 3u) & 7u] ^ 16u) * 64u + kUn5ColumnC32[0][x & 7u]) * 4u;
    }
}

void GSCpuBackend::PreparePixelPipe(const GSDrawState &state, GSPixelPipe &p) const
{
    const auto &ctx = state.context;
    p.scissorX0 = ctx.scissor.x0;
    p.scissorX1 = ctx.scissor.x1;
    p.scissorY0 = ctx.scissor.y0;
    p.scissorY1 = ctx.scissor.y1;
    p.fge = state.prim.fge;
    p.fogR = state.fogR;
    p.fogG = state.fogG;
    p.fogB = state.fogB;
    p.fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    p.fbw = std::max<u32>(ctx.frame.fbw, 1u);
    p.fpsm = ctx.frame.psm;
    p.zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    p.zpsm = ctx.zbuf.psm;
    // CT16/CT16S/Z16/Z16S: (psm & 7) == 2.
    p.fb16 = (p.fpsm & 0x7u) == 2u;
    p.fb32 = p.fpsm == GS_PSM_CT32 || p.fpsm == GS_PSM_CT24;
    p.z32 = p.zpsm == GS_PSM_Z32 || p.zpsm == GS_PSM_Z24;
    p.test = ctx.test;
    // ZTE=0: sem teste de Z e sem escrita no Z-buffer (como PCSX2). Sem isso a copia
    // fb0->fb112 do UN5 (ZBUF_2 zbp=0) escreve Z por cima do fb0 enquanto le dele.
    p.zTestEnabled = ((ctx.test >> 16) & 1u) != 0u;
    p.ztestMethod = p.zTestEnabled ? static_cast<uint8_t>((ctx.test >> 17) & 3u) : 1u;
    p.dateNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (p.fpsm == GS_PSM_CT32 || p.fpsm == GS_PSM_CT16 || p.fpsm == GS_PSM_CT16S);
    p.abe = state.prim.abe;
    p.pabe = state.pabe;
    const uint64_t alphaReg = ctx.alpha;
    p.asel = static_cast<uint8_t>(alphaReg & 3);
    p.bsel = static_cast<uint8_t>((alphaReg >> 2) & 3);
    p.csel = static_cast<uint8_t>((alphaReg >> 4) & 3);
    p.dsel = static_cast<uint8_t>((alphaReg >> 6) & 3);
    p.fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);
    p.fbmsk = ctx.frame.fbmsk;
    p.fbaOr = (ctx.fba & 0x1ull) != 0ull && p.fpsm != GS_PSM_CT24;
    p.zmask = ctx.zbuf.zmask;
}

GS_PIXEL_INLINE bool GSCpuBackend::EarlyZPass(const GSPixelPipe &p, int x, int y, uint32_t z) const
{
    switch (p.ztestMethod)
    {
    case 0:
        return false;
    case 1:
        return true;
    default:
        break;
    }
    if (!p.z32)
        return true; // Z16: fica para o WritePixel
    uint32_t stored;
    std::memcpy(&stored, m_vram + un5Z32Byte(p.zbp, p.fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y)), 4u);
    if (p.zpsm == GS_PSM_Z24)
        stored &= 0x00FFFFFFu;
    return p.ztestMethod == 2 ? z >= stored : z > stored;
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    GSPixelPipe pipe;
    PreparePixelPipe(state, pipe);
    WritePixel(pipe, x, y, z, r, g, b, a, fog);
}

GS_PIXEL_INLINE void GSCpuBackend::WritePixel(const GSPixelPipe &p, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    if (x < p.scissorX0 || x > p.scissorX1 || y < p.scissorY0 || y > p.scissorY1)
        return;

    if (p.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, p.fogR);
        g = applyFog(g, p.fogG);
        b = applyFog(b, p.fogB);
    }

    const u32 fbp = p.fbp;
    const u32 fbw = p.fbw;
    const u32 fpsm = p.fpsm;
    const u32 zbp = p.zbp;
    const u32 zpsm = p.zpsm;

    const PixelWriteMask writeMask = classifyAlphaTest(p.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;

    // small optimization, avoid reading the framebuffer for simple draws
    const bool frmw = p.dateNeedsRead || (writeMask.writesFramebuffer() && ((p.fbmsk != 0) || p.abe || preserveDestinationAlpha));

    // CT32/CT24 e Z32/Z24 (o caso comum): endereco calculado aqui, uma vez para leitura e
    // escrita, em vez de duas chamadas por ponteiro de funcao com a tabela de pagina.
    uint8_t *const vram = m_vram;
    const uint32_t fbOff = p.fb32 ? un5C32Byte(fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y)) : 0u;

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        if (p.fb32)
        {
            std::memcpy(&rawFramebufferPixel, vram + fbOff, 4u);
            if (fpsm == GS_PSM_CT24)
                rawFramebufferPixel &= 0x00FFFFFFu;
        }
        else
            rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (p.fb16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(p.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    const bool writeZ = p.zTestEnabled && writeMask.writeDepth && !p.zmask;
    const uint32_t zOff = (p.z32 && (writeZ || p.ztestMethod >= 2u)) ? un5Z32Byte(zbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y)) : 0u;
    auto readZ = [&]() -> uint32_t
    {
        if (!p.z32)
            return ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        uint32_t value;
        std::memcpy(&value, vram + zOff, 4u);
        return zpsm == GS_PSM_Z24 ? (value & 0x00FFFFFFu) : value;
    };

    bool zpass = false;
    switch (p.ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        zpass = static_cast<uint32_t>(z) >= readZ();
        break;
    case 3:
        zpass = static_cast<uint32_t>(z) > readZ();
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        // PABE disables alpha blending when the source alpha MSB is clear.
        if (p.abe && !(p.pabe && (a & 0x80u) == 0u))
        {
            const int dr = static_cast<int>(fbrgba & 0xFF);
            const int dg = static_cast<int>((fbrgba >> 8) & 0xFF);
            const int db = static_cast<int>((fbrgba >> 16) & 0xFF);
            const int da = static_cast<int>((fbrgba >> 24) & 0xFF);

            auto pickRGB = [](uint8_t sel, int cs, int cd) -> int
            {
                if (sel == 0)
                    return cs;
                if (sel == 1)
                    return cd;
                return 0;
            };
            const int cAlpha = (p.csel == 0) ? a : (p.csel == 1) ? da
                                                                 : p.fix;

            r = clampU8(((pickRGB(p.asel, r, dr) - pickRGB(p.bsel, r, dr)) * cAlpha >> 7) + pickRGB(p.dsel, r, dr));
            g = clampU8(((pickRGB(p.asel, g, dg) - pickRGB(p.bsel, g, dg)) * cAlpha >> 7) + pickRGB(p.dsel, g, dg));
            b = clampU8(((pickRGB(p.asel, b, db) - pickRGB(p.bsel, b, db)) * cAlpha >> 7) + pickRGB(p.dsel, b, db));
        }

        if (writeMask.writeAlpha && p.fbaOr)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (p.fbmsk != 0)
        {
            pixel = (pixel & ~p.fbmsk) | (fbrgba & p.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (p.fb16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        if (fpsm == GS_PSM_CT32)
            std::memcpy(vram + fbOff, &pixel, 4u);
        else if (fpsm == GS_PSM_CT24)
        {
            // CT24 preserva o byte alto (mesmo RMW do WriteCT24).
            uint32_t old;
            std::memcpy(&old, vram + fbOff, 4u);
            pixel = (old & 0xFF000000u) | (pixel & 0x00FFFFFFu);
            std::memcpy(vram + fbOff, &pixel, 4u);
        }
        else
            WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
    }

    if (writeZ)
    {
        if (zpsm == GS_PSM_Z32)
            std::memcpy(vram + zOff, &z, 4u);
        else if (zpsm == GS_PSM_Z24)
        {
            uint32_t old;
            std::memcpy(&old, vram + zOff, 4u);
            const uint32_t value = (old & 0xFF000000u) | (static_cast<uint32_t>(z) & 0x00FFFFFFu);
            std::memcpy(vram + zOff, &value, 4u);
        }
        else
            WriteVramUnlocked(zpsm, zbp, fbw, x, y, z);
    }
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(m_clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

namespace
{
    enum GSTexSamplerKind : uint8_t
    {
        kTexKindCT32 = 0,      // CT32: texel direto, TEXA nao muda nada
        kTexKindCT24 = 1,      // CT24: RGB + TA0/AEM
        kTexKindGeneric32 = 2, // Z32/Z24: leitura generica + TEXA
        kTexKind16 = 3,        // CT16/CT16S/Z16/Z16S
        kTexKindIndexed = 4,   // T8H/T4HL/T4HH: paleta pre-convertida
        kTexKindInvalid = 5,
        kTexKindT8 = 6,        // T8: leitura direta do PSMT8 + paleta
        kTexKindT4 = 7,        // T4: leitura direta do PSMT4 + paleta
    };
}

void GSCpuBackend::PrepareSampler(const GSDrawState &state, GSTexSampler &out)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;
    const uint64_t clamp = ctx.clamp;

    out.texW = state.textureWidth;
    out.texH = state.textureHeight;
    out.texWf = static_cast<float>(out.texW);
    out.texHf = static_cast<float>(out.texH);
    out.wrapU = static_cast<uint8_t>(clamp & 0x3u);
    out.wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    out.minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    out.maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    out.minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    out.maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
    out.psm = tex.psm;
    out.tbp = tex.tbp0;
    out.tbw = tex.tbw;
    out.fst = state.prim.fst;
    out.linear = state.linearFilter;
    out.texa = state.texa;
    out.palette = nullptr;
    out.indexTable = nullptr;

    switch (tex.psm)
    {
    case GS_PSM_CT32:
        out.kind = kTexKindCT32;
        break;
    case GS_PSM_CT24:
        out.kind = kTexKindCT24;
        break;
    case GS_PSM_Z32:
    case GS_PSM_Z24:
        out.kind = kTexKindGeneric32;
        break;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        out.kind = kTexKind16;
        break;
    case GS_PSM_T8:
    case GS_PSM_T8H:
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
    {
        out.kind = kTexKindIndexed;
        // A paleta so depende da CLUT carregada, do formato/CSM/CSA, de ser 4 ou 8 bits e do
        // TEXA. Antes o LookupCLUT (com applyTexa) rodava em cada texel, 4x com bilinear.
        const bool fourBit = isFourBitIndexedPsm(tex.psm);
        const uint64_t key = static_cast<uint64_t>(tex.cpsm & 0x3Fu) |
                             (static_cast<uint64_t>(tex.csm & 0x1u) << 6) |
                             (static_cast<uint64_t>(tex.csa & 0x1Fu) << 7) |
                             (static_cast<uint64_t>(fourBit ? 1u : 0u) << 12) |
                             (static_cast<uint64_t>(state.texa.ta0) << 16) |
                             (static_cast<uint64_t>(state.texa.ta1) << 24) |
                             (static_cast<uint64_t>(state.texa.aem ? 1u : 0u) << 32);
        // Cache por thread (as threads de um lote por faixas preparam primitivas ao mesmo tempo);
        // m_paletteEpoch muda quando a CLUT e recarregada.
        struct ThreadPalette
        {
            const GSCpuBackend *owner = nullptr;
            uint64_t epoch = 0;
            uint64_t key = 0;
            std::array<uint32_t, 256> colors{};
        };
        thread_local ThreadPalette t_palette;
        if (t_palette.owner != this || t_palette.epoch != m_paletteEpoch || t_palette.key != key)
        {
            const uint32_t count = fourBit ? 16u : 256u;
            for (uint32_t i = 0; i < count; ++i)
                t_palette.colors[i] = LookupCLUT(state, static_cast<uint8_t>(i), tex.cpsm, tex.csm, tex.csa, tex.psm);
            t_palette.owner = this;
            t_palette.epoch = m_paletteEpoch;
            t_palette.key = key;
        }
        out.palette = t_palette.colors.data();
        if (tex.psm == GS_PSM_T8)
        {
            out.kind = kTexKindT8;
            out.indexTable = GSMem::PageTableP8Data();
        }
        else if (tex.psm == GS_PSM_T4)
        {
            out.kind = kTexKindT4;
            out.indexTable = GSMem::PageTableP4Data();
        }
        break;
    }
    default:
        out.kind = kTexKindInvalid;
        break;
    }

    // PS2_GS_TEXDUMP=tbp[,tbp...]: grava a textura (cor ja pela paleta e o alpha) em
    // ps2_debug_dumps/tex_<tbp>_<psm>_<n>.ppm na primeira vez de cada segundo em que e usada.
    static const char *s_texDumpEnv = std::getenv("PS2_GS_TEXDUMP");
    if (s_texDumpEnv && out.kind != kTexKindInvalid)
    {
        bool match = false;
        for (const char *p = s_texDumpEnv; *p;)
        {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p, &end, 10);
            if (end == p)
                break;
            if (v == tex.tbp0)
                match = true;
            p = (*end == ',') ? end + 1 : end;
        }
        static std::mutex s_texDumpMutex;
        static std::atomic<uint32_t> s_texDumpCount{0u};
        static std::chrono::steady_clock::time_point s_lastDump{};
        if (match)
        {
            std::lock_guard<std::mutex> lock(s_texDumpMutex);
            const auto now = std::chrono::steady_clock::now();
            if (now - s_lastDump >= std::chrono::seconds(1) && s_texDumpCount.load() < 64u)
            {
                s_lastDump = now;
                const uint32_t n = s_texDumpCount.fetch_add(1u);
                const uint32_t w = out.texW, h = out.texH;
                char name[160];
                std::snprintf(name, sizeof(name), "ps2_debug_dumps/tex_%u_%02x_%u.ppm", static_cast<unsigned>(tex.tbp0), static_cast<unsigned>(tex.psm), n);
                if (FILE *f = std::fopen(name, "wb"))
                {
                    // Cor a esquerda, alpha (escala de cinza) a direita.
                    std::fprintf(f, "P6\n%u %u\n255\n", w * 2u, h);
                    std::vector<uint8_t> row(w * 6u);
                    uint32_t maxA = 0u, nonZero = 0u;
                    for (uint32_t y = 0; y < h; ++y)
                    {
                        for (uint32_t x = 0; x < w; ++x)
                        {
                            const uint32_t c = SamplePoint(out, static_cast<int>(x), static_cast<int>(y));
                            const uint8_t a = static_cast<uint8_t>(c >> 24);
                            maxA = std::max<uint32_t>(maxA, a);
                            nonZero += (c != 0u) ? 1u : 0u;
                            row[x * 3u + 0u] = static_cast<uint8_t>(c);
                            row[x * 3u + 1u] = static_cast<uint8_t>(c >> 8);
                            row[x * 3u + 2u] = static_cast<uint8_t>(c >> 16);
                            const uint8_t ga = static_cast<uint8_t>(std::min<uint32_t>(255u, a * 2u));
                            row[(w + x) * 3u + 0u] = ga;
                            row[(w + x) * 3u + 1u] = ga;
                            row[(w + x) * 3u + 2u] = ga;
                        }
                        std::fwrite(row.data(), 1, row.size(), f);
                    }
                    std::fclose(f);
                    if (out.palette)
                    {
                        uint32_t rawNonZero = 0u, rawWordNonZero = 0u, palNonZero = 0u;
                        for (uint32_t y = 0; y < h; ++y)
                            for (uint32_t x = 0; x < w; ++x)
                            {
                                rawNonZero += ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, x, y) != 0u ? 1u : 0u;
                                rawWordNonZero += ReadVramUnlocked(GS_PSM_CT32, tex.tbp0, tex.tbw, x, y) != 0u ? 1u : 0u;
                            }
                        const uint32_t count = isFourBitIndexedPsm(tex.psm) ? 16u : 256u;
                        for (uint32_t i = 0; i < count; ++i)
                            palNonZero += out.palette[i] != 0u ? 1u : 0u;
                        std::fprintf(stderr, "[GS texdump]   indices!=0: %u  palavras CT32!=0: %u  paleta!=0: %u/%u  pal[1]=%08x pal[last]=%08x\n",
                                     rawNonZero, rawWordNonZero, palNonZero, count, out.palette[1], out.palette[count - 1]);
                    }
                    std::fprintf(stderr, "[GS texdump] %s %ux%u tbw=%u cbp=%u cpsm=0x%x maxA=%u texels!=0: %u\n", name, w, h,
                                 static_cast<unsigned>(tex.tbw), static_cast<unsigned>(tex.cbp), static_cast<unsigned>(tex.cpsm), maxA, nonZero);
                }
            }
        }
    }
}

namespace
{
    // Mesmo endereco do PixelStorageTraits<P8/P4>::Address + Read (ja com o wrap de 4 MB),
    // sem a chamada para o outro arquivo nem o switch do ReadTexture.
    inline uint32_t readT8Inline(const uint8_t *vram, const uint16_t *table, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t page = (bp >> 5u) + (y >> 6u) * ((bw * 64u) / 128u) + (x >> 7u);
        const uint32_t pixel = page * 8192u + (bp & 31u) * 256u + table[(y & 63u) * 128u + (x & 127u)];
        return vram[pixel & (0x400000u - 1u)];
    }

    inline uint32_t readT4Inline(const uint8_t *vram, const uint16_t *table, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t page = (bp >> 5u) + (y >> 7u) * ((bw * 64u) / 128u) + (x >> 7u);
        const uint32_t pixel = page * 16384u + (bp & 31u) * 512u + table[(y & 127u) * 128u + (x & 127u)];
        return (vram[(pixel >> 1u) & (0x400000u - 1u)] >> ((pixel & 1u) * 4u)) & 0x0Fu;
    }
}

GS_PIXEL_INLINE uint32_t GSCpuBackend::ReadIndexedTexel(const GSTexSampler &sampler, uint32_t u, uint32_t v) const
{
    if (sampler.kind == kTexKindT8)
        return readT8Inline(m_vram, sampler.indexTable, sampler.tbp, sampler.tbw, u, v);
    return readT4Inline(m_vram, sampler.indexTable, sampler.tbp, sampler.tbw, u, v);
}

GS_PIXEL_INLINE uint32_t GSCpuBackend::SamplePoint(const GSTexSampler &sampler, int sampleU, int sampleV)
{
    sampleU = wrapTextureCoordinate(sampleU, sampler.texW, sampler.wrapU, sampler.minU, sampler.maxU);
    sampleV = wrapTextureCoordinate(sampleV, sampler.texH, sampler.wrapV, sampler.minV, sampler.maxV);

    switch (sampler.kind)
    {
    case kTexKindCT32:
    {
        uint32_t texel;
        std::memcpy(&texel, m_vram + un5C32Byte(sampler.tbp, sampler.tbw, static_cast<uint32_t>(sampleU), static_cast<uint32_t>(sampleV)), 4u);
        return texel;
    }
    case kTexKindCT24:
    {
        uint32_t texel;
        std::memcpy(&texel, m_vram + un5C32Byte(sampler.tbp, sampler.tbw, static_cast<uint32_t>(sampleU), static_cast<uint32_t>(sampleV)), 4u);
        return applyTexa(sampler.texa, GS_PSM_CT24, texel & 0x00FFFFFFu);
    }
    case kTexKindGeneric32:
        return applyTexa(sampler.texa, sampler.psm, ReadTextureVramUnlocked(sampler.psm, sampler.tbp, sampler.tbw, sampleU, sampleV));
    case kTexKind16:
        return applyTexa(sampler.texa, sampler.psm,
                         Rgba5551ToRgba8888(static_cast<u16>(ReadTextureVramUnlocked(sampler.psm, sampler.tbp, sampler.tbw, sampleU, sampleV))));
    case kTexKindT8:
    case kTexKindT4:
        return sampler.palette[ReadIndexedTexel(sampler, static_cast<uint32_t>(sampleU), static_cast<uint32_t>(sampleV))];
    case kTexKindIndexed:
        return sampler.palette[static_cast<u8>(ReadTextureVramUnlocked(sampler.psm, sampler.tbp, sampler.tbw, sampleU, sampleV))];
    default:
        return 0xFFFF00FFu;
    }
}

GS_PIXEL_INLINE uint32_t GSCpuBackend::SampleTexture(const GSTexSampler &sampler, float s, float t, float q, uint16_t u, uint16_t v)
{
    float texUf, texVf;
    if (sampler.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * sampler.texWf;
        texVf = t * invQ * sampler.texHf;
    }

    if (!sampler.linear)
    {
        return SamplePoint(sampler, static_cast<int>(texUf), static_cast<int>(texVf));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = floorToInt(sampleU);
    const int v0 = floorToInt(sampleV);
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    // Bilinear em ponto fixo (pesos de 8 bits), os 4 canais de uma vez. Antes eram 4 chamadas
    // a lerpChannel com float + lround por pixel, que era ~20% do tempo de CPU no profiler.
    const int wx = clampInt(static_cast<int>(fx * 256.0f + 0.5f), 0, 256);
    const int wy = clampInt(static_cast<int>(fy * 256.0f + 0.5f), 0, 256);

    // Texels com peso zero nao precisam ser lidos. Em copias 1:1 (como fb0 -> fb112 do UN5)
    // o peso horizontal e 0, e isso corta metade das leituras de VRAM.
    if (wx == 0 && wy == 0)
        return SamplePoint(sampler, u0, v0);
    uint32_t c00, c10, c01, c11;
    if (sampler.kind == kTexKindT8 || sampler.kind == kTexKindT4)
    {
        // Textura indexada (o caso da tela de titulo): wrap de cada eixo uma vez e leitura inline.
        const uint32_t wu0 = static_cast<uint32_t>(wrapTextureCoordinate(u0, sampler.texW, sampler.wrapU, sampler.minU, sampler.maxU));
        const uint32_t wv0 = static_cast<uint32_t>(wrapTextureCoordinate(v0, sampler.texH, sampler.wrapV, sampler.minV, sampler.maxV));
        const uint32_t wu1 = static_cast<uint32_t>(wrapTextureCoordinate(u1, sampler.texW, sampler.wrapU, sampler.minU, sampler.maxU));
        const uint32_t wv1 = static_cast<uint32_t>(wrapTextureCoordinate(v1, sampler.texH, sampler.wrapV, sampler.minV, sampler.maxV));
        const uint32_t *pal = sampler.palette;
        c00 = pal[ReadIndexedTexel(sampler, wu0, wv0)];
        c10 = (wx != 0) ? pal[ReadIndexedTexel(sampler, wu1, wv0)] : c00;
        c01 = (wy != 0) ? pal[ReadIndexedTexel(sampler, wu0, wv1)] : c00;
        c11 = (wx != 0 && wy != 0) ? pal[ReadIndexedTexel(sampler, wu1, wv1)] : ((wx != 0) ? c10 : c01);
    }
    else
    {
        c00 = SamplePoint(sampler, u0, v0);
        c10 = (wx != 0) ? SamplePoint(sampler, u1, v0) : c00;
        c01 = (wy != 0) ? SamplePoint(sampler, u0, v1) : c00;
        c11 = (wx != 0 && wy != 0) ? SamplePoint(sampler, u1, v1) : ((wx != 0) ? c10 : c01);
    }
    uint32_t out = 0u;
    for (int shift = 0; shift < 32; shift += 8)
    {
        const int p00 = static_cast<int>((c00 >> shift) & 0xFFu);
        const int p10 = static_cast<int>((c10 >> shift) & 0xFFu);
        const int p01 = static_cast<int>((c01 >> shift) & 0xFFu);
        const int p11 = static_cast<int>((c11 >> shift) & 0xFFu);
        const int top = (p00 << 8) + (p10 - p00) * wx;
        const int bottom = (p01 << 8) + (p11 - p01) * wx;
        const int value = ((top << 8) + (bottom - top) * wy + 32768) >> 16;
        out |= static_cast<uint32_t>(clampInt(value, 0, 255)) << shift;
    }
    return out;
}

namespace
{
    // Pool fixo de threads para o desenho de sprites. Antes era std::async por sprite, e o
    // custo de criar/acordar threads (tempo de kernel no profiler) comia o ganho.
    class Un5SpritePool
    {
    public:
        explicit Un5SpritePool(int workers)
        {
            for (int i = 0; i < workers; ++i)
                m_threads.emplace_back([this] { workerLoop(); });
        }

        int workers() const { return static_cast<int>(m_threads.size()); }

        // Roda job(i) para i em [0, count) e espera todos terminarem. O chamador tambem pega itens.
        //
        // Os itens saem de uma palavra atomica (geracao | count | proximo indice) por CAS, sem
        // mutex por item, e os workers giram um pouco antes de dormir: no Windows acordar uma
        // thread pela condition_variable custava dezenas de us por triangulo, e a thread do GS
        // passava ~20% do tempo esperando o join.
        void run(int count, const std::function<void(int)> &job)
        {
            m_job.store(&job, std::memory_order_relaxed);
            m_pending.store(count, std::memory_order_relaxed);
            m_generation = (m_generation + 1u) & kGenMask;
            m_word.store((m_generation << kGenShift) | (static_cast<uint64_t>(count) << kCountShift), std::memory_order_seq_cst);
            if (m_sleepers.load(std::memory_order_seq_cst) > 0)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_cv.notify_all();
            }
            while (claimAndRun())
            {
            }
            for (uint32_t spin = 0; m_pending.load(std::memory_order_acquire) != 0; ++spin)
            {
                if (spin < 4096u)
                    cpuRelax();
                else
                    std::this_thread::yield();
            }
        }

    private:
        static constexpr uint64_t kIndexMask = (1ull << 20) - 1ull;
        static constexpr uint32_t kCountShift = 20;
        static constexpr uint32_t kGenShift = 40;
        static constexpr uint64_t kGenMask = (1ull << 24) - 1ull;

        static void cpuRelax()
        {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
            _mm_pause();
#else
            std::this_thread::yield();
#endif
        }

        bool hasWork() const
        {
            const uint64_t v = m_word.load(std::memory_order_acquire);
            return (v & kIndexMask) < ((v >> kCountShift) & kIndexMask);
        }

        // Pega um item da geracao atual e roda. Um CAS que deu certo garante que a geracao nao
        // terminou (o item ainda nao foi feito), entao m_job ainda e o job dela.
        bool claimAndRun()
        {
            uint64_t v = m_word.load(std::memory_order_acquire);
            for (;;)
            {
                const uint64_t index = v & kIndexMask;
                if (index >= ((v >> kCountShift) & kIndexMask))
                    return false;
                if (m_word.compare_exchange_weak(v, v + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    const std::function<void(int)> *job = m_job.load(std::memory_order_relaxed);
                    (*job)(static_cast<int>(index));
                    m_pending.fetch_sub(1, std::memory_order_acq_rel);
                    return true;
                }
            }
        }

        void workerLoop()
        {
            for (;;)
            {
                if (claimAndRun())
                    continue;
                // Uns 50-100 us girando antes de dormir: os triangulos grandes chegam em sequencia.
                bool found = false;
                for (uint32_t spin = 0; spin < 2000u; ++spin)
                {
                    if (hasWork())
                    {
                        found = true;
                        break;
                    }
                    cpuRelax();
                }
                if (found)
                    continue;
                std::unique_lock<std::mutex> lock(m_mutex);
                m_sleepers.fetch_add(1, std::memory_order_seq_cst);
                m_cv.wait(lock, [this] { return hasWork(); });
                m_sleepers.fetch_sub(1, std::memory_order_seq_cst);
            }
        }

        std::vector<std::thread> m_threads;
        std::mutex m_mutex;
        std::condition_variable m_cv;
        std::atomic<const std::function<void(int)> *> m_job{nullptr};
        std::atomic<uint64_t> m_word{0};
        std::atomic<int> m_pending{0};
        std::atomic<int> m_sleepers{0};
        uint64_t m_generation = 0; // so o chamador (uma thread por vez) mexe
    };

    Un5SpritePool *un5SpritePool()
    {
        static Un5SpritePool *s_pool = []() -> Un5SpritePool *
        {
            const char *e = std::getenv("PS2_GS_THREADS");
            int n = e ? std::atoi(e) : static_cast<int>(std::thread::hardware_concurrency());
            n = std::clamp(n, 1, 8);
            return n > 1 ? new Un5SpritePool(n - 1) : nullptr;
        }();
        return s_pool;
    }
}

template <typename RowFn>
static void DrawSpriteRowsParallel(int y0, int y1, int width, RowFn &rowFn, long long minArea = 131072)
{
    const int rows = y1 - y0 + 1;
    if (rows <= 0 || width <= 0)
        return;
    if (t_bandIndex >= 0)
    {
        // Lote por faixas: esta thread desenha so as faixas de 8 linhas dela, sem o pool.
        const int step = 1 << kBandRowShift;
        int s = y0 >= 0 ? (y0 & ~(step - 1)) : -((-y0 + step - 1) & ~(step - 1));
        for (; s <= y1; s += step)
        {
            if (!bandOwnsRow(s))
                continue;
            rowFn(std::max(s, y0), std::min(s + step - 1, y1));
        }
        return;
    }
    Un5SpritePool *pool = un5SpritePool();
    // Sprites pequenos nao compensam o custo de acordar as threads: no Windows acordar e esperar
    // o pool custa dezenas a centenas de us por sprite, mais que desenhar 30 mil pixels direto
    // (o video do UN5 tem ~25 sprites assim por quadro).
    const long long area = static_cast<long long>(rows) * width;
    // Faixas menores que o numero de threads (4 por thread, minimo 8 linhas), tiradas da fila
    // por quem estiver livre: num triangulo as faixas tem area muito diferente, e com uma faixa
    // por thread o chamador ficava esperando a mais cheia (workers ~85% parados no profiler).
    const int chunks = (pool && area >= minArea && rows >= 16) ? std::min((pool->workers() + 1) * 4, rows / 8) : 1;
    if (chunks <= 1)
    {
        rowFn(y0, y1);
        return;
    }
    const int per = (rows + chunks - 1) / chunks;
    const std::function<void(int)> job = [&](int c)
    {
        const int a = y0 + c * per;
        const int b = std::min(y1, a + per - 1);
        if (a > b)
            return;
        static thread_local GSMem::TexturePageCache s_cache;
        s_cache.Invalidate();
        GSMem::TexturePageCache *previous = t_un5PageCache;
        t_un5PageCache = &s_cache;
        rowFn(a, b);
        t_un5PageCache = previous;
    };
    pool->run(chunks, job);
}


namespace
{
    // Faixa de blocos de 256 bytes (meio-aberta) que uma superficie pode tocar. Conservador:
    // largura inteira do buffer e altura ate o fim do scissor / da textura, 4 bytes por pixel
    // para formatos de 32 bits e +1 pagina de folga.
    struct BlockRange
    {
        uint32_t begin = 0;
        uint32_t end = 0;
        bool overlaps(const BlockRange &o) const { return begin < o.end && o.begin < end; }
    };

    uint32_t bitsPerPixel(uint32_t psm)
    {
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 16u;
        case GS_PSM_T8:
            return 8u;
        case GS_PSM_T4:
            return 4u;
        default:
            return 32u; // CT32/CT24/Z32/Z24 e T8H/T4HL/T4HH (que moram em blocos de 32 bits)
        }
    }

    BlockRange surfaceBlocks(uint32_t baseBlock, uint32_t widthPx, uint32_t heightPx, uint32_t psm)
    {
        const uint64_t bytes = static_cast<uint64_t>(std::max<uint32_t>(widthPx, 64u)) * heightPx * bitsPerPixel(psm) / 8u;
        const uint64_t blocks = (bytes + 255u) / 256u + 32u;
        BlockRange r;
        r.begin = baseBlock;
        r.end = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(baseBlock) + blocks, 0xFFFFFFFFull));
        return r;
    }

    struct PrimFootprint
    {
        BlockRange writes[2];
        int writeCount = 0;
        BlockRange read;
        bool readsTexture = false;
        uint64_t area = 0;
    };

    PrimFootprint primFootprint(const GSPrimitiveBatch &batch)
    {
        PrimFootprint fp;
        const auto &ctx = batch.state.context;
        const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u) * 64u;
        const uint32_t rows = static_cast<uint32_t>(std::max(static_cast<int>(ctx.scissor.y1), 0)) + 1u;
        fp.writes[fp.writeCount++] = surfaceBlocks(GSInternal::framePageBaseToBlock(ctx.frame.fbp), fbw, rows, ctx.frame.psm);
        if (((ctx.test >> 16) & 1u) != 0u)
            fp.writes[fp.writeCount++] = surfaceBlocks(GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw, rows, ctx.zbuf.psm);
        if (batch.state.prim.tme)
        {
            fp.readsTexture = true;
            const uint32_t tw = std::max<uint32_t>(ctx.tex0.tbw, 1u) * 64u;
            const uint32_t th = 1u << std::min<uint32_t>(ctx.tex0.th, 10u);
            fp.read = surfaceBlocks(ctx.tex0.tbp0, tw, th, ctx.tex0.psm);
        }
        const int nv = batch.state.prim.type == GS_PRIM_SPRITE ? 2 : (batch.state.prim.type <= GS_PRIM_LINESTRIP ? 2 : 3);
        float x0 = batch.vertices[0].x, x1 = x0, y0 = batch.vertices[0].y, y1 = y0;
        for (int i = 1; i < nv && i < 3; ++i)
        {
            x0 = std::min(x0, batch.vertices[i].x);
            x1 = std::max(x1, batch.vertices[i].x);
            y0 = std::min(y0, batch.vertices[i].y);
            y1 = std::max(y1, batch.vertices[i].y);
        }
        fp.area = static_cast<uint64_t>(std::max(1.0f, x1 - x0 + 1.0f)) * static_cast<uint64_t>(std::max(1.0f, y1 - y0 + 1.0f));
        return fp;
    }

    bool bandsEnabled()
    {
        static const bool s_on = []
        {
            const char *e = std::getenv("PS2_GS_BANDS");
            return !(e && e[0] == '0');
        }();
        return s_on;
    }
    bool bandCheckEnabled()
    {
        static const bool s_on = []
        {
            const char *e = std::getenv("PS2_GS_BANDCHECK");
            return e && e[0] == '1';
        }();
        return s_on;
    }
}

void GSCpuBackend::SubmitMany(const GSPrimitiveBatch *batches, size_t count)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || count == 0u)
        return;
    Un5SpritePool *pool = un5SpritePool();
    if (!pool || !bandsEnabled() || count < 2u)
    {
        for (size_t i = 0; i < count; ++i)
            if (batches[i].vertexCount != 0u)
                DrawPrimitive(batches[i]);
        return;
    }

    // Corta a lista em trechos sem dependencia de memoria entre primitivas: nenhuma le textura
    // de onde outra do trecho escreve (nem escreve onde outra le). Dentro de um trecho cada
    // pixel e desenhado por uma thread so, na ordem das primitivas: o resultado e o mesmo do
    // desenho em sequencia. Primitiva que le o proprio framebuffer vai pelo caminho normal.
    size_t i = 0;
    while (i < count)
    {
        std::vector<BlockRange> written;
        std::vector<BlockRange> read;
        size_t end = i;
        size_t soloAt = SIZE_MAX;
        uint64_t area = 0;
        while (end < count)
        {
            const GSPrimitiveBatch &b = batches[end];
            if (b.vertexCount == 0u)
            {
                ++end;
                continue;
            }
            const PrimFootprint fp = primFootprint(b);
            bool selfOverlap = false;
            bool conflict = false;
            if (fp.readsTexture)
            {
                for (int w = 0; w < fp.writeCount; ++w)
                    selfOverlap = selfOverlap || fp.read.overlaps(fp.writes[w]);
                for (const BlockRange &r : written)
                    conflict = conflict || fp.read.overlaps(r);
            }
            for (int w = 0; w < fp.writeCount; ++w)
                for (const BlockRange &r : read)
                    conflict = conflict || fp.writes[w].overlaps(r);
            if (selfOverlap)
            {
                if (end == i)
                    soloAt = end; // sozinha, pelo caminho normal
                break;
            }
            if (conflict)
                break;
            for (int w = 0; w < fp.writeCount; ++w)
                written.push_back(fp.writes[w]);
            if (fp.readsTexture)
                read.push_back(fp.read);
            area += fp.area;
            ++end;
        }
        if (soloAt != SIZE_MAX)
        {
            DrawPrimitive(batches[soloAt]);
            i = soloAt + 1;
            continue;
        }
        const size_t runBegin = i;
        const size_t runCount = end - i;
        i = end;
        // Trecho pequeno: o custo de sincronizar as threads nao compensa.
        if (runCount < 2u || area < 16384u)
        {
            const auto t0 = std::chrono::steady_clock::now();
            for (size_t k = runBegin; k < runBegin + runCount; ++k)
                if (batches[k].vertexCount != 0u)
                    DrawPrimitive(batches[k]);
            g_un5Batch[2].fetch_add(runCount, std::memory_order_relaxed);
            g_un5Batch[4].fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
            continue;
        }
        const auto un5BandT0 = std::chrono::steady_clock::now();
        struct Un5BandTimer
        {
            std::chrono::steady_clock::time_point t0;
            size_t n;
            ~Un5BandTimer()
            {
                g_un5Batch[0].fetch_add(1u, std::memory_order_relaxed);
                g_un5Batch[1].fetch_add(n, std::memory_order_relaxed);
                g_un5Batch[3].fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
            }
        } un5BandTimer{un5BandT0, runCount};

        const int bands = pool->workers() + 1;
        const std::function<void(int)> job = [&](int band)
        {
            static thread_local GSMem::TexturePageCache s_cache;
            s_cache.Invalidate();
            GSMem::TexturePageCache *previousCache = t_un5PageCache;
            t_un5PageCache = &s_cache;
            t_bandIndex = band;
            t_bandCount = bands;
            for (size_t k = runBegin; k < runBegin + runCount; ++k)
                if (batches[k].vertexCount != 0u)
                    DrawPrimitive(batches[k]);
            t_bandIndex = -1;
            t_bandCount = 1;
            t_un5PageCache = previousCache;
        };

        if (!bandCheckEnabled())
        {
            pool->run(bands, job);
            continue;
        }
        // PS2_GS_BANDCHECK=1: desenha por faixas, guarda, desfaz, desenha em sequencia e compara.
        static uint64_t s_checkedRuns = 0, s_badRuns = 0;
        std::vector<uint8_t> before(m_vram, m_vram + m_vramSize);
        pool->run(bands, job);
        std::vector<uint8_t> banded(m_vram, m_vram + m_vramSize);
        std::memcpy(m_vram, before.data(), m_vramSize);
        for (size_t k = runBegin; k < runBegin + runCount; ++k)
            if (batches[k].vertexCount != 0u)
                DrawPrimitive(batches[k]);
        size_t diffBytes = 0;
        for (size_t b = 0; b < m_vramSize; ++b)
            diffBytes += banded[b] != m_vram[b];
        ++s_checkedRuns;
        if (diffBytes != 0u)
            ++s_badRuns;
        if (diffBytes != 0u || (s_checkedRuns % 2000u) == 0u)
            std::fprintf(stderr, "[GS bandcheck] trechos=%llu diferentes=%llu (este: %zu prims, %zu bytes diferentes)\n",
                         static_cast<unsigned long long>(s_checkedRuns), static_cast<unsigned long long>(s_badRuns),
                         runCount, diffBytes);
    }
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;
    // [UN5 diag] tremor: loga quando o XYOFFSET (fracao inclusa) ou a origem do fb muda.
    {
        static uint32_t s_lastOfs[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
        static int s_ofsLogs = 0;
        const int c = state.prim.ctxt ? 1 : 0;
        const uint32_t key = (static_cast<uint32_t>(ctx.xyoffset.ofx) << 16) ^ static_cast<uint32_t>(ctx.xyoffset.ofy) ^ (static_cast<uint32_t>(ctx.frame.fbp) << 26);
        if (bandIsPrimary() && key != s_lastOfs[c] && s_ofsLogs < 80)
        {
            s_lastOfs[c] = key;
            ++s_ofsLogs;
            std::fprintf(stderr, "[UN5 ofs] ctxt=%d ofx=%u ofy=%u (%.4f,%.4f) fbp=%u y0=%.2f\n", c, static_cast<unsigned>(ctx.xyoffset.ofx), static_cast<unsigned>(ctx.xyoffset.ofy),
                         ctx.xyoffset.ofx / 16.0, ctx.xyoffset.ofy / 16.0, static_cast<unsigned>(ctx.frame.fbp), static_cast<double>(batch.vertices[0].y));
        }
    }

    // Como a GS: o pixel (x, y) entra quando x0 <= x < x1 (amostra no pixel inteiro, posicao com 1/16) e a
    // coordenada de textura e linear entre os dois vertices, avaliada no pixel inteiro (sem o +0.5 do centro), o que
    // tambem espelha a textura quando x0 > x1. O HUD do UN5 usa y=17.5 e v=78.9375 com o v invertido; truncando tudo
    // para inteiro a barra de vida subia meia linha e a textura escorregava uma linha.
    const float fx0 = v0.x - static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
    const float fy0 = v0.y - static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
    const float fx1 = v1.x - static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
    const float fy1 = v1.y - static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
    u32 z1 = static_cast<u32>(v1.z);

    const int unclippedX0 = static_cast<int>(std::ceil(std::min(fx0, fx1)));
    const int unclippedY0 = static_cast<int>(std::ceil(std::min(fy0, fy1)));
    const int unclippedX1 = static_cast<int>(std::ceil(std::max(fx0, fx1))) - 1;
    const int unclippedY1 = static_cast<int>(std::ceil(std::max(fy0, fy1))) - 1;
    if (unclippedX1 < unclippedX0 || unclippedY1 < unclippedY0)
        return; // nao cobre nenhum pixel
    const int spanX = unclippedX1 - unclippedX0 + 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);
    const uint64_t un5Area = static_cast<uint64_t>(drawX1 - drawX0 + 1) * static_cast<uint64_t>(drawY1 - drawY0 + 1);
    if (bandIsPrimary())
        un5PrimStat(2, state, un5Area);

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        // [UN5 diag] sprites do contexto 2 (copia fb0 -> fb112): mostra coordenadas e UV.
        {
            static int s_un5Ctx2Logs = 0;
            if (state.prim.ctxt && s_un5Ctx2Logs < 24)
            {
                ++s_un5Ctx2Logs;
                std::fprintf(stderr, "[UN5 copia] xy=(%.1f,%.1f)-(%.1f,%.1f) ofs=(%d,%d) uv=(%u,%u)-(%u,%u) st=(%g,%g)-(%g,%g) q=%g,%g fst=%d tex tbp=%u tbw=%u psm=0x%x %dx%d clamp=0x%llx frame fbp=%u fbw=%u scissor=%d..%d/%d..%d\n",
                             v0.x, v0.y, v1.x, v1.y, ofx, ofy, v0.u, v0.v, v1.u, v1.v, v0.s, v0.t, v1.s, v1.t, v0.q, v1.q,
                             state.prim.fst ? 1 : 0, tex.tbp0, tex.tbw, tex.psm, texW, texH,
                             static_cast<unsigned long long>(ctx.clamp), ctx.frame.fbp, ctx.frame.fbw,
                             ctx.scissor.x0, ctx.scissor.x1, ctx.scissor.y0, ctx.scissor.y1);
            }
        }

        float u0f, v0f, u1f, v1f;
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u) / 16.0f;
            v0f = static_cast<float>(v0.v) / 16.0f;
            u1f = static_cast<float>(v1.u) / 16.0f;
            v1f = static_cast<float>(v1.v) / 16.0f;
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }
        // coordenada de textura no pixel inteiro (coluna x ou linha y)
        const float duDx = (u1f - u0f) / (fx1 - fx0);
        const float dvDy = (v1f - v0f) / (fy1 - fy0);
        auto texUAt = [&](int x) { return u0f + (static_cast<float>(x) - fx0) * duDx; };
        auto texVAt = [&](int y) { return v0f + (static_cast<float>(y) - fy0) * dvDy; };

        // Caminho rapido: sprite com 1 texel por pixel na horizontal (a vertical pode escalar,
        // como a copia fb0 448 linhas -> fb112 512 linhas e os quadros de video), textura 32/24
        // bits, fb 32 bits, sem blend, fog, alpha test, DATE ou Z. Na horizontal cada pixel cai
        // inteiro num texel (peso bilinear 0: u com fracao .5 no bilinear, como o uv 0.5 da copia); na
        // vertical a linha e os pesos sao calculados uma vez por linha com a mesma conta do SampleTexture.
        // Mesmo resultado, bem menos trabalho.
        {
            const uint64_t test = ctx.test;
            const bool zte = ((test >> 16) & 1u) != 0u;
            const bool zOk = !zte || ((((test >> 17) & 3u) == 1u) && ctx.zbuf.zmask);
            // texel da coluna x = x + u0i (u0 - x0 menos o meio texel do bilinear, quando inteiro)
            const float uOff = u0f - fx0 - (state.linearFilter ? 0.5f : 0.0f);
            const int u0i = static_cast<int>(std::floor(uOff)) + unclippedX0;
            const bool rowCopy = state.prim.fst && duDx == 1.0f &&
                                 (!state.linearFilter || uOff == std::floor(uOff)) &&
                                 u0i >= 0 && u0i + spanX <= texW &&
                                 (ctx.clamp & 0x2u) == 0u; // U em REPEAT/CLAMP: dentro da textura nao muda nada
            const bool fast = rowCopy && !state.prim.abe && !state.prim.fge &&
                              (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_CT24) &&
                              ctx.frame.psm == GS_PSM_CT32 &&
                              (test & 1u) == 0u && ((test >> 14) & 1u) == 0u && zOk;
            if (fast)
            {
                const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
                const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
                const u32 fbmsk = ctx.frame.fbmsk;
                const bool fba = (ctx.fba & 0x1ull) != 0ull;
                const uint64_t clampReg = ctx.clamp;
                const uint8_t wrapV = static_cast<uint8_t>((clampReg >> 2) & 0x3u);
                const uint16_t minV = static_cast<uint16_t>((clampReg >> 24) & 0x3FFu);
                const uint16_t maxV = static_cast<uint16_t>((clampReg >> 34) & 0x3FFu);
                const bool linear = state.linearFilter;
                auto readTexel = [&](int tu, int tv) -> uint32_t
                {
                    return applyTexa(state.texa, static_cast<uint8_t>(tex.psm),
                                     ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, tu, tv));
                };
                // Caso mais comum do video/copia: textura e fb CT32, sem mascara, e a cor final e o
                // proprio texel (DECAL, ou MODULATE com cor do vertice 0x80). Le/grava direto na VRAM.
                const bool identity = ctx.tex0.tfx == 1u ||
                                      (ctx.tex0.tfx == 0u && r == 0x80u && g == 0x80u && b == 0x80u && (a == 0x80u || !ctx.tex0.tcc));
                const bool modulate = !identity && ctx.tex0.tfx == 0u;
                if (tex.psm == GS_PSM_CT32 && (identity || modulate) && m_vram && m_vramSize >= 0x400000u)
                {
                    Un5PathTimer pathTimer(0, un5Area);
                    uint8_t *vram = m_vram;
                    const uint32_t tbp = tex.tbp0;
                    const uint32_t tbw = tex.tbw;
                    const uint32_t alphaOr = fba ? 0x80000000u : 0u;
                    const bool keepTexAlpha = ctx.tex0.tcc != 0u;
                    const uint32_t vertexAlpha = static_cast<uint32_t>(a) << 24;
                    // Parte da coluna do endereco, uma vez por sprite (textura e fb).
                    const int spanW = drawX1 - drawX0 + 1;
                    thread_local std::vector<uint32_t> s_texCol, s_fbCol;
                    s_texCol.resize(static_cast<size_t>(std::max(spanW, 0)));
                    s_fbCol.resize(static_cast<size_t>(std::max(spanW, 0)));
                    for (int i = 0; i < spanW; ++i)
                    {
                        s_texCol[static_cast<size_t>(i)] = un5C32ColBytes(static_cast<uint32_t>(u0i + (drawX0 + i - unclippedX0)));
                        s_fbCol[static_cast<size_t>(i)] = un5C32ColBytes(static_cast<uint32_t>(drawX0 + i));
                    }
                    const uint32_t *texCol = s_texCol.data();
                    const uint32_t *fbCol = s_fbCol.data();
                    const bool plainCopy = identity && keepTexAlpha && !fba && fbmsk == 0u;
                    auto drawRowsC32 = [&](int rowBegin, int rowEnd)
                    {
                        for (int y = rowBegin; y <= rowEnd; ++y)
                        {
                            // Mesma conta de linha/peso do drawRowsFast abaixo.
                            const float texVf = texVAt(y);
                            const int fixedV = clampInt(static_cast<int>((texVf * 16.0f) + 0.5f), 0, 0xFFFF);
                            const float sampleVf = static_cast<float>(fixedV) / 16.0f;
                            int rowA = 0;
                            int rowB = 0;
                            int wy = 0;
                            if (!linear)
                            {
                                rowA = wrapTextureCoordinate(static_cast<int>(sampleVf), texH, wrapV, minV, maxV);
                            }
                            else
                            {
                                const float sv = sampleVf - 0.5f;
                                const int vA = static_cast<int>(std::floor(sv));
                                wy = clampInt(static_cast<int>((sv - static_cast<float>(vA)) * 256.0f + 0.5f), 0, 256);
                                rowA = wrapTextureCoordinate(vA, texH, wrapV, minV, maxV);
                                rowB = wrapTextureCoordinate(vA + 1, texH, wrapV, minV, maxV);
                            }
                            const uint32_t texRowA = un5C32RowBytes(tbp, tbw, static_cast<uint32_t>(rowA));
                            const uint32_t texRowB = un5C32RowBytes(tbp, tbw, static_cast<uint32_t>(rowB));
                            const uint32_t fbRow = un5C32RowBytes(fbp, fbw, static_cast<uint32_t>(y));
                            if (plainCopy && wy == 0)
                            {
                                // Copia pura (video e copia de fb): so le e grava.
                                for (int i = 0; i < spanW; ++i)
                                {
                                    uint32_t texel;
                                    std::memcpy(&texel, vram + ((texRowA + texCol[i]) & kUn5VramMask4), 4u);
                                    std::memcpy(vram + ((fbRow + fbCol[i]) & kUn5VramMask4), &texel, 4u);
                                }
                                continue;
                            }
                            for (int x = drawX0; x <= drawX1; ++x)
                            {
                                const int i = x - drawX0;
                                uint32_t texel;
                                std::memcpy(&texel, vram + ((texRowA + texCol[i]) & kUn5VramMask4), 4u);
                                if (wy != 0)
                                {
                                    uint32_t c01;
                                    std::memcpy(&c01, vram + ((texRowB + texCol[i]) & kUn5VramMask4), 4u);
                                    uint32_t out = 0u;
                                    for (int shift = 0; shift < 32; shift += 8)
                                    {
                                        const int top = static_cast<int>((texel >> shift) & 0xFFu) << 8;
                                        const int bottom = static_cast<int>((c01 >> shift) & 0xFFu) << 8;
                                        const int value = ((top << 8) + (bottom - top) * wy + 32768) >> 16;
                                        out |= static_cast<uint32_t>(clampInt(value, 0, 255)) << shift;
                                    }
                                    texel = out;
                                }
                                if (modulate)
                                {
                                    // MODULATE: canal = min(255, (texel * vertice) >> 7), igual ao combineTexture.
                                    const uint32_t mr = std::min<uint32_t>(255u, ((texel & 0xFFu) * r) >> 7);
                                    const uint32_t mg = std::min<uint32_t>(255u, (((texel >> 8) & 0xFFu) * g) >> 7);
                                    const uint32_t mb = std::min<uint32_t>(255u, (((texel >> 16) & 0xFFu) * b) >> 7);
                                    const uint32_t ma = keepTexAlpha ? std::min<uint32_t>(255u, ((texel >> 24) * a) >> 7) : a;
                                    texel = mr | (mg << 8) | (mb << 16) | (ma << 24);
                                }
                                else if (!keepTexAlpha)
                                    texel = (texel & 0x00FFFFFFu) | vertexAlpha;
                                texel |= alphaOr;
                                uint8_t *dst = vram + ((fbRow + fbCol[i]) & kUn5VramMask4);
                                if (fbmsk != 0u)
                                {
                                    // FBMSK: bits em 1 mantem o valor que ja esta no fb (a copia do UN5 preserva o alfa).
                                    uint32_t old;
                                    std::memcpy(&old, dst, 4u);
                                    texel = (texel & ~fbmsk) | (old & fbmsk);
                                }
                                std::memcpy(dst, &texel, 4u);
                            }
                        }
                    };
                    g_un5SpriteArea[0].fetch_add(un5Area, std::memory_order_relaxed);
                    DrawSpriteRowsParallel(drawY0, drawY1, drawX1 - drawX0 + 1, drawRowsC32);
                    return;
                }
                Un5PathTimer pathTimer(1, un5Area);
                auto drawRowsFast = [&](int rowBegin, int rowEnd)
                {
                    for (int y = rowBegin; y <= rowEnd; ++y)
                    {
                        const float texVf = texVAt(y);
                        const int fixedV = clampInt(static_cast<int>((texVf * 16.0f) + 0.5f), 0, 0xFFFF);
                        const float sampleVf = static_cast<float>(fixedV) / 16.0f;
                        int rowA = 0;
                        int rowB = 0;
                        int wy = 0;
                        if (!linear)
                        {
                            rowA = wrapTextureCoordinate(static_cast<int>(sampleVf), texH, wrapV, minV, maxV);
                        }
                        else
                        {
                            const float sv = sampleVf - 0.5f;
                            const int vA = static_cast<int>(std::floor(sv));
                            wy = clampInt(static_cast<int>((sv - static_cast<float>(vA)) * 256.0f + 0.5f), 0, 256);
                            rowA = wrapTextureCoordinate(vA, texH, wrapV, minV, maxV);
                            rowB = wrapTextureCoordinate(vA + 1, texH, wrapV, minV, maxV);
                        }
                        for (int x = drawX0; x <= drawX1; ++x)
                        {
                            const int tu = u0i + (x - unclippedX0);
                            uint32_t texel = readTexel(tu, rowA);
                            if (wy != 0)
                            {
                                const uint32_t c01 = readTexel(tu, rowB);
                                uint32_t out = 0u;
                                for (int shift = 0; shift < 32; shift += 8)
                                {
                                    const int top = static_cast<int>((texel >> shift) & 0xFFu) << 8;
                                    const int bottom = static_cast<int>((c01 >> shift) & 0xFFu) << 8;
                                    const int value = ((top << 8) + (bottom - top) * wy + 32768) >> 16;
                                    out |= static_cast<uint32_t>(clampInt(value, 0, 255)) << shift;
                                }
                                texel = out;
                            }
                            const TextureCombineResult color = combineTexture(tex, r, g, b, a,
                                                                              static_cast<uint8_t>(texel), static_cast<uint8_t>(texel >> 8),
                                                                              static_cast<uint8_t>(texel >> 16), static_cast<uint8_t>(texel >> 24));
                            u32 pixel = pack32(color.r, color.g, color.b, fba ? static_cast<uint8_t>(color.a | 0x80u) : color.a);
                            if (fbmsk != 0u)
                                pixel = (pixel & ~fbmsk) | (ReadVramUnlocked(GS_PSM_CT32, fbp, fbw, x, y) & fbmsk);
                            WriteVramUnlocked(GS_PSM_CT32, fbp, fbw, x, y, pixel);
                        }
                    }
                };
                g_un5SpriteArea[0].fetch_add(un5Area, std::memory_order_relaxed);
                DrawSpriteRowsParallel(drawY0, drawY1, drawX1 - drawX0 + 1, drawRowsFast);
                return;
            }
        }

        GSTexSampler sampler;
        PrepareSampler(state, sampler);
        GSPixelPipe pipe;
        PreparePixelPipe(state, pipe);
        // A coordenada U so depende da coluna: calculada uma vez por sprite (mesma conta de antes).
        const int colCount = drawX1 - drawX0 + 1;
        thread_local std::vector<float> s_slowU;
        thread_local std::vector<uint16_t> s_slowFixedU;
        s_slowU.resize(static_cast<size_t>(std::max(colCount, 0)));
        s_slowFixedU.resize(static_cast<size_t>(std::max(colCount, 0)));
        for (int i = 0; i < colCount; ++i)
        {
            const float texUf = texUAt(drawX0 + i);
            s_slowU[static_cast<size_t>(i)] = texUf / static_cast<float>(texW);
            s_slowFixedU[static_cast<size_t>(i)] = static_cast<uint16_t>(clampInt(static_cast<int>((texUf * 16.0f) + 0.5f), 0, 0xFFFF));
        }
        const float *slowU = s_slowU.data();
        const uint16_t *slowFixedU = s_slowFixedU.data();
        auto drawRows = [&](int rowBegin, int rowEnd)
        {
        for (int y = rowBegin; y <= rowEnd; ++y)
        {
            const float texVf = texVAt(y);
            const uint16_t sampleV = static_cast<uint16_t>(clampInt(static_cast<int>((texVf * 16.0f) + 0.5f), 0, 0xFFFF));
            const float texT = texVf / static_cast<float>(texH);

            for (int x = drawX0; x <= drawX1; ++x)
            {
                const int i = x - drawX0;
                uint32_t texel = 0xFFFF00FFu;
                if (state.prim.fst)
                {
                    texel = SampleTexture(sampler, 0.0f, 0.0f, 1.0f, slowFixedU[i], sampleV);
                }
                else
                {
                    texel = SampleTexture(sampler, slowU[i], texT, 1.0f, 0u, 0u);
                }

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                WritePixel(pipe, x, y, z1, color.r, color.g, color.b, color.a, v1.fog);
            }
        }
        };
        g_un5SpriteArea[1].fetch_add(un5Area, std::memory_order_relaxed);
        Un5PathTimer pathTimer(2, un5Area);
        {
            static int s_slowLogs = 0;
            if (s_slowLogs < 30 && un5Area >= 16384u)
            {
                ++s_slowLogs;
                std::fprintf(stderr, "[UN5 perf] sprite lento: xy=(%d,%d)-(%d,%d) uv=(%.1f,%.1f)-(%.1f,%.1f) fst=%d tex %dx%d psm=0x%x clamp=0x%llx abe=%d fge=%d test=0x%llx zmask=%d fbpsm=0x%x\n",
                             unclippedX0, unclippedY0, unclippedX1, unclippedY1, u0f, v0f, u1f, v1f, state.prim.fst ? 1 : 0,
                             texW, texH, static_cast<unsigned>(tex.psm), static_cast<unsigned long long>(ctx.clamp),
                             state.prim.abe ? 1 : 0, state.prim.fge ? 1 : 0, static_cast<unsigned long long>(ctx.test),
                             ctx.zbuf.zmask ? 1 : 0, static_cast<unsigned>(ctx.frame.psm));
            }
        }
        DrawSpriteRowsParallel(drawY0, drawY1, drawX1 - drawX0 + 1, drawRows);
    }
    else
    {
        // Caminho rapido: sprite sem textura (limpeza de cor/Z, ~230 mil pixels por quadro no
        // video do UN5) sem blend, fog, alpha test, DATE, mascara de fb, Z em ALWAYS ou desligado.
        // Mesmo resultado do WritePixel, sem refazer os testes por pixel.
        {
            const uint64_t test = ctx.test;
            const bool zte = ((test >> 16) & 1u) != 0u;
            const bool fastClear = !state.prim.abe && !state.prim.fge &&
                                   ctx.frame.psm == GS_PSM_CT32 && ctx.frame.fbmsk == 0u &&
                                   (test & 1u) == 0u && ((test >> 14) & 1u) == 0u &&
                                   (!zte || ((test >> 17) & 3u) == 1u);
            if (fastClear)
            {
                const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
                const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
                const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                const u32 zpsm = ctx.zbuf.psm;
                const bool writeZ = zte && !ctx.zbuf.zmask;
                const bool fba = (ctx.fba & 0x1ull) != 0ull;
                const u32 pixel = pack32(r, g, b, fba ? static_cast<uint8_t>(a | 0x80u) : a);
                Un5PathTimer pathTimer(3, un5Area);
                uint8_t *vram = m_vram;
                // Parte da coluna do endereco (fb e Z) uma vez por sprite; Z32/Z24 gravados direto.
                const bool zInline = zpsm == GS_PSM_Z32 || zpsm == GS_PSM_Z24;
                const int spanW = drawX1 - drawX0 + 1;
                thread_local std::vector<uint32_t> s_clrFbCol, s_clrZCol;
                s_clrFbCol.resize(static_cast<size_t>(spanW));
                s_clrZCol.resize(static_cast<size_t>(spanW));
                for (int i = 0; i < spanW; ++i)
                {
                    s_clrFbCol[static_cast<size_t>(i)] = un5C32ColBytes(static_cast<uint32_t>(drawX0 + i));
                    s_clrZCol[static_cast<size_t>(i)] = un5Z32ColBytes(static_cast<uint32_t>(drawX0 + i));
                }
                const uint32_t *fbCol = s_clrFbCol.data();
                const uint32_t *zCol = s_clrZCol.data();
                const uint32_t z24 = z1 & 0x00FFFFFFu;
                auto drawRowsClear = [&](int rowBegin, int rowEnd)
                {
                    for (int y = rowBegin; y <= rowEnd; ++y)
                    {
                        const uint32_t fbRow = un5C32RowBytes(fbp, fbw, static_cast<uint32_t>(y));
                        for (int i = 0; i < spanW; ++i)
                            std::memcpy(vram + ((fbRow + fbCol[i]) & kUn5VramMask4), &pixel, 4u);
                        if (!writeZ)
                            continue;
                        if (!zInline)
                        {
                            for (int x = drawX0; x <= drawX1; ++x)
                                WriteVramUnlocked(zpsm, zbp, fbw, x, y, z1);
                            continue;
                        }
                        const uint32_t zRow = un5Z32RowBytes(zbp, fbw, static_cast<uint32_t>(y));
                        if (zpsm == GS_PSM_Z32)
                        {
                            for (int i = 0; i < spanW; ++i)
                                std::memcpy(vram + ((zRow + zCol[i]) & kUn5VramMask4), &z1, 4u);
                        }
                        else
                        {
                            // Z24 preserva o byte alto (mesmo RMW do WriteZ24).
                            for (int i = 0; i < spanW; ++i)
                            {
                                uint8_t *dst = vram + ((zRow + zCol[i]) & kUn5VramMask4);
                                uint32_t old;
                                std::memcpy(&old, dst, 4u);
                                old = (old & 0xFF000000u) | z24;
                                std::memcpy(dst, &old, 4u);
                            }
                        }
                    }
                };
                g_un5SpriteArea[2].fetch_add(un5Area, std::memory_order_relaxed);
                DrawSpriteRowsParallel(drawY0, drawY1, drawX1 - drawX0 + 1, drawRowsClear);
                return;
            }
        }
        GSPixelPipe pipe;
        PreparePixelPipe(state, pipe);
        auto drawRows = [&](int rowBegin, int rowEnd)
        {
            for (int y = rowBegin; y <= rowEnd; ++y)
                for (int x = drawX0; x <= drawX1; ++x)
                    WritePixel(pipe, x, y, z1, r, g, b, a, v1.fog);
        };
        g_un5SpriteArea[3].fetch_add(un5Area, std::memory_order_relaxed);
        Un5PathTimer pathTimer(4, un5Area);
        DrawSpriteRowsParallel(drawY0, drawY1, drawX1 - drawX0 + 1, drawRows);
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    if (maxX >= minX && maxY >= minY && bandIsPrimary())
        un5PrimStat(1, state, static_cast<uint64_t>(std::fabs(denom) * 0.5f));
    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    GSTexSampler sampler;
    if (state.prim.tme)
        PrepareSampler(state, sampler);
    GSPixelPipe pipe;
    PreparePixelPipe(state, pipe);

    // Linhas independentes: triangulos grandes sao divididos entre as threads do pool.
    auto drawRows = [&](int rowStart, int rowEnd)
    {
    // Cada peso e linear em px na linha: w = A*px + B. Calcula o trecho [xs, xe] onde os tres
    // ficam >= -eps em vez de varrer a caixa inteira (num tristrip de tela cheia metade da
    // caixa fica fora de cada triangulo). O teste por pixel continua la como garantia.
    const float a0 = (fy1 - fy2) * winding * invAbsDenom;
    const float a1 = (fy2 - fy0) * winding * invAbsDenom;
    // Copias locais de tudo que o laco por pixel le. Capturado por referencia, o compilador
    // tinha que reler vertices e estado da memoria depois de cada gravacao na VRAM (podia ser
    // alias). Mesmas contas, na mesma ordem: resultado identico.
    const float c0 = fy1 - fy2, c1 = fy2 - fy0;
    const float d0 = fx2 - fx1, d1 = fx0 - fx2;
    const float ex2 = fx2, ey2 = fy2;
    const float wind = winding, inv = invAbsDenom;
    const double z0 = v0.z, z1 = v1.z, z2 = v2.z;
    const float r0 = v0.r, r1 = v1.r, r2 = v2.r;
    const float g0 = v0.g, g1 = v1.g, g2 = v2.g;
    const float bb0 = v0.b, bb1 = v1.b, bb2 = v2.b;
    const float al0 = v0.a, al1 = v1.a, al2 = v2.a;
    const float s0 = v0.s, s1 = v1.s, s2 = v2.s;
    const float t0 = v0.t, t1 = v1.t, t2 = v2.t;
    const float q0 = v0.q, q1 = v1.q, q2 = v2.q;
    const float uu0 = v0.u, uu1 = v1.u, uu2 = v2.u;
    const float vv0 = v0.v, vv1 = v1.v, vv2 = v2.v;
    const float f0 = v0.fog, f1 = v1.fog, f2 = v2.fog;
    const uint8_t flatR = v2.r, flatG = v2.g, flatB = v2.b, flatA = v2.a;
    const bool iip = state.prim.iip, tme = state.prim.tme, fst = state.prim.fst;
    const GSTex0Reg tex = ctx.tex0;
    const GSTexSampler smp = sampler;
    const GSPixelPipe pp = pipe;
    for (int y = rowStart; y <= rowEnd; ++y)
    {
        float py = static_cast<float>(y) + 0.5f;
        const float k0 = d0 * (py - ey2);
        const float k1 = d1 * (py - ey2);
        const float b0 = (((fy1 - fy2) * (-fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
        const float b1 = (((fy2 - fy0) * (-fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
        // w2 = 1 - w0 - w1
        const float a2 = -a0 - a1;
        const float b2 = 1.0f - b0 - b1;
        float lo = static_cast<float>(minX);
        float hi = static_cast<float>(maxX) + 1.0f;
        bool rowEmpty = false;
        auto clip = [&](float A, float B)
        {
            const float limit = -kEdgeEpsilon - B;
            if (A > 1.0e-12f)
                lo = std::max(lo, limit / A);
            else if (A < -1.0e-12f)
                hi = std::min(hi, limit / A);
            else if (B < -kEdgeEpsilon)
                rowEmpty = true;
        };
        clip(a0, b0);
        clip(a1, b1);
        clip(a2, b2);
        if (rowEmpty || lo > hi)
            continue;
        // px = x + 0.5; margem de 1 pixel para cada lado por causa de arredondamento.
        const int xs = std::max(minX, static_cast<int>(std::floor(lo - 0.5f)) - 1);
        const int xe = std::min(maxX, static_cast<int>(std::ceil(hi - 0.5f)) + 1);
        for (int x = xs; x <= xe; ++x)
        {
            float px = static_cast<float>(x) + 0.5f;

            float w0 = ((c0 * (px - ex2) + k0) * wind) * inv;
            float w1 = ((c1 * (px - ex2) + k1) * wind) * inv;
            float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;

            double z = z0 * w0 + z1 * w1 + z2 * w2;
            const u32 zInt = static_cast<u32>(z + 0.5);
            // Z antes da textura: se o teste de Z falha o GS nao grava nada (nem fb nem Z),
            // entao o pixel pode ser descartado antes do bilinear. Mesmo resultado.
            if (!EarlyZPass(pp, x, y, zInt))
                continue;

            uint8_t r, g, b, a;
            if (iip)
            {
                r = clampU8(static_cast<int>(r0 * w0 + r1 * w1 + r2 * w2));
                g = clampU8(static_cast<int>(g0 * w0 + g1 * w1 + g2 * w2));
                b = clampU8(static_cast<int>(bb0 * w0 + bb1 * w1 + bb2 * w2));
                a = clampU8(static_cast<int>(al0 * w0 + al1 * w1 + al2 * w2));
            }
            else
            {
                r = flatR;
                g = flatG;
                b = flatB;
                a = flatA;
            }

            if (tme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (fst)
                {
                    iu = static_cast<uint16_t>(uu0 * w0 + uu1 * w1 + uu2 * w2);
                    iv = static_cast<uint16_t>(vv0 * w0 + vv1 * w1 + vv2 * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = s0 * w0 + s1 * w1 + s2 * w2;
                    it = t0 * w0 + t1 * w1 + t2 * w2;
                    iq = q0 * w0 + q1 * w1 + q2 * w2;
                    iu = 0;
                    iv = 0;
                }

                uint32_t texel = SampleTexture(smp, is, it, iq, iu, iv);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            const uint8_t fog = clampU8(static_cast<int>(f0 * w0 + f1 * w1 + f2 * w2));
            WritePixel(pp, x, y, zInt, r, g, b, a, fog);
        }
    }
    };
    // Triangulos custam bem mais por pixel que sprites (perspectiva, bilinear, blend, Z): a tela
    // de titulo do UN5 tem ~13 por quadro com ~47 mil px cada (~2,5 ms cada em uma thread so).
    // Com o limite dos sprites (131072 px de caixa) quase nenhum ia para o pool.
    DrawSpriteRowsParallel(minY, maxY, maxX - minX + 1, drawRows, state.prim.tme ? 16384 : 65536);
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    GSPixelPipe pipe;
    PreparePixelPipe(state, pipe);

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        if (bandOwnsRow(y0))
            WritePixel(pipe, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // A VRAM transfer can overwrite texture pages: drop stale cached copies.
    m_texturePageCache.Invalidate();
    m_transfer = command;
    if (static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh >= 4096u)
        un5BigLog("f=%u xfer dir=%u dbp=%u dbw=%u dpsm=0x%x sbp=%u spsm=0x%x rr=%ux%u dsa=(%u,%u) ssa=(%u,%u)\n",
                  g_un5PresentCount.load(std::memory_order_relaxed), static_cast<unsigned>(command.direction),
                  static_cast<unsigned>(command.bitbltbuf.dbp), static_cast<unsigned>(command.bitbltbuf.dbw),
                  static_cast<unsigned>(command.bitbltbuf.dpsm), static_cast<unsigned>(command.bitbltbuf.sbp),
                  static_cast<unsigned>(command.bitbltbuf.spsm), static_cast<unsigned>(command.trxreg.rrw),
                  static_cast<unsigned>(command.trxreg.rrh), static_cast<unsigned>(command.trxpos.dsax),
                  static_cast<unsigned>(command.trxpos.dsay), static_cast<unsigned>(command.trxpos.ssax),
                  static_cast<unsigned>(command.trxpos.ssay));
    // PS2_GS_XFERLOG=1: toda transferencia (qualquer destino) em ps2_debug_dumps/xferlog.txt.
    static std::FILE *s_xferLog = [] { const char *e = std::getenv("PS2_GS_XFERLOG"); return (e && e[0] == '1') ? std::fopen("ps2_debug_dumps/xferlog.txt", "w") : nullptr; }();
    if (s_xferLog)
    {
        std::fprintf(s_xferLog, "f=%u dir=%u dbp=%u dbw=%u dpsm=0x%x sbp=%u sbw=%u spsm=0x%x rr=%ux%u dsa=(%u,%u) ssa=(%u,%u)\n",
                     g_un5PresentCount.load(std::memory_order_relaxed), static_cast<unsigned>(command.direction),
                     static_cast<unsigned>(command.bitbltbuf.dbp), static_cast<unsigned>(command.bitbltbuf.dbw),
                     static_cast<unsigned>(command.bitbltbuf.dpsm), static_cast<unsigned>(command.bitbltbuf.sbp),
                     static_cast<unsigned>(command.bitbltbuf.sbw), static_cast<unsigned>(command.bitbltbuf.spsm),
                     static_cast<unsigned>(command.trxreg.rrw), static_cast<unsigned>(command.trxreg.rrh),
                     static_cast<unsigned>(command.trxpos.dsax), static_cast<unsigned>(command.trxpos.dsay),
                     static_cast<unsigned>(command.trxpos.ssax), static_cast<unsigned>(command.trxpos.ssay));
        std::fflush(s_xferLog);
    }
    static const bool s_texDump = std::getenv("PS2_GS_TEXDUMP") != nullptr; // getenv por transferencia custava ~1% da thread da GS
    if (s_texDump)
    {
        const uint32_t dbp = command.bitbltbuf.dbp;
        // Fim aproximado em blocos (pagina inteira por linha de paginas), para pegar uploads
        // grandes que comecam antes da faixa e a cobrem.
        const uint32_t psmBits = 32u; // superestima (H-formats moram em paginas de 32 bits)
        const uint32_t bytes = (static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh + 63u) *
                               std::max<uint32_t>(1u, command.bitbltbuf.dbw) * 64u * psmBits / 8u;
        const uint32_t end = dbp + bytes / 256u;
        const bool hits = dbp < 14000u && end >= 4800u;
        if (hits)
            std::fprintf(stderr, "[GS xferlog] f=%u dir=%u dbp=%u dbw=%u dpsm=0x%x sbp=%u spsm=0x%x rr=%ux%u dsa=(%u,%u)\n",
                         g_un5PresentCount.load(std::memory_order_relaxed), static_cast<unsigned>(command.direction), dbp,
                         static_cast<unsigned>(command.bitbltbuf.dbw), static_cast<unsigned>(command.bitbltbuf.dpsm),
                         static_cast<unsigned>(command.bitbltbuf.sbp), static_cast<unsigned>(command.bitbltbuf.spsm),
                         static_cast<unsigned>(command.trxreg.rrw), static_cast<unsigned>(command.trxreg.rrh),
                         static_cast<unsigned>(command.trxpos.dsax), static_cast<unsigned>(command.trxpos.dsay));
    }
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

// [diag] PS2_UPLOAD_STATS=1: bytes de upload por formato e, no T4, quantos texels ja eram iguais na VRAM (a cada 5 s)
namespace
{
    bool uploadStatsOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UPLOAD_STATS"); return e && e[0] == '1'; }();
        return s_on;
    }
    uint64_t g_upBytes[64] = {};
    uint64_t g_upT4Px = 0, g_upT4Same = 0, g_upCalls = 0;
    uint64_t g_upPathPx[4] = {}; // T8 bloco, T8 linha, T4 bloco, T4 linha (texels)
    void uploadStatsTick()
    {
        static auto s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - s_last).count();
        if (secs < 5.0)
            return;
        s_last = now;
        std::fprintf(stderr, "[upload] por s: chamadas %.0f | CT32 %.0f KB CT16 %.0f KB T8 %.0f KB T4 %.0f KB T8H %.0f KB T4HL %.0f KB T4HH %.0f KB | "
                             "T4 iguais %.1f%% | texels/s T8 bloco %.1fM linha %.1fM T4 bloco %.1fM linha %.1fM\n",
                     g_upCalls / secs, g_upBytes[GS_PSM_CT32] / 1024.0 / secs, g_upBytes[GS_PSM_CT16] / 1024.0 / secs,
                     g_upBytes[GS_PSM_T8] / 1024.0 / secs, g_upBytes[GS_PSM_T4] / 1024.0 / secs, g_upBytes[GS_PSM_T8H] / 1024.0 / secs,
                     g_upBytes[GS_PSM_T4HL] / 1024.0 / secs, g_upBytes[GS_PSM_T4HH] / 1024.0 / secs,
                     g_upT4Px ? 100.0 * static_cast<double>(g_upT4Same) / static_cast<double>(g_upT4Px) : 0.0,
                     g_upPathPx[0] / 1e6 / secs, g_upPathPx[1] / 1e6 / secs, g_upPathPx[2] / 1e6 / secs, g_upPathPx[3] / 1e6 / secs);
        std::memset(g_upBytes, 0, sizeof(g_upBytes));
        std::memset(g_upPathPx, 0, sizeof(g_upPathPx));
        g_upT4Px = g_upT4Same = g_upCalls = 0;
    }
}

// T4 por bloco: num bloco de 32x16 texels os 512 nibbles ocupam 256 bytes seguidos da VRAM e os dois nibbles de cada
// byte vem de linhas diferentes da textura (y e y+2...). Gravar texel a texel era ler-modificar-escrever meio byte (~1/3
// da thread da GS no UN5, ~120 mi de texels/s). Aqui cada byte do bloco junta os seus dois texels da origem (tabela
// inversa da columnTable4) e e escrito uma vez. PS2_UPLOAD_T4BLOCK=0 desliga; PS2_UPLOAD_CHECK=1 confere cada texel.
namespace
{
    struct T4BlockInv
    {
        uint8_t x[512];
        uint8_t y[512];
    };
    const T4BlockInv &t4BlockInv()
    {
        static const T4BlockInv s_inv = []
        {
            T4BlockInv inv{};
            for (uint32_t y = 0; y < 16u; ++y)
                for (uint32_t x = 0; x < 32u; ++x)
                {
                    const uint32_t n = GSPSMT4::columnTable4[y][x];
                    inv.x[n] = static_cast<uint8_t>(x);
                    inv.y[n] = static_cast<uint8_t>(y);
                }
            return inv;
        }();
        return s_inv;
    }
    // T8 por bloco: bloco de 16x16 texels = 256 bytes seguidos da VRAM. Cada byte do bloco vem de (x, y) da tabela
    // inversa da columnTable8 e e escrito uma vez (o caminho por linha procurava a tabela da pagina texel a texel).
    struct T8BlockInv
    {
        uint8_t x[256];
        uint8_t y[256];
    };
    const T8BlockInv &t8BlockInv()
    {
        static const T8BlockInv s_inv = []
        {
            T8BlockInv inv{};
            for (uint32_t y = 0; y < 16u; ++y)
                for (uint32_t x = 0; x < 16u; ++x)
                {
                    const uint32_t n = GSPSMT8::columnTable8[y][x];
                    inv.x[n] = static_cast<uint8_t>(x);
                    inv.y[n] = static_cast<uint8_t>(y);
                }
            return inv;
        }();
        return s_inv;
    }

    // 16 bytes do destino juntados de varios vetores de origem com pshufb (um por vetor que contribui).
    struct Gather16
    {
        int n = 0;
        uint8_t vec[16] = {};
        __m128i mask[16] = {};
    };
    Gather16 makeGather16(const uint8_t (&vecOf)[16], const uint8_t (&byteOf)[16])
    {
        Gather16 g;
        for (int v = 0; v < 256; ++v)
        {
            alignas(16) uint8_t m[16];
            bool used = false;
            for (int i = 0; i < 16; ++i)
            {
                const bool mine = vecOf[i] == v;
                m[i] = mine ? byteOf[i] : 0x80u;
                used = used || mine;
            }
            if (!used)
                continue;
            g.vec[g.n] = static_cast<uint8_t>(v);
            g.mask[g.n] = _mm_load_si128(reinterpret_cast<const __m128i *>(m));
            ++g.n;
        }
        // completa 4 fontes com mascara toda zero: os blocos T8/T4 usam no maximo 4, e o gather16 sai sem laco
        for (int k = g.n; k < 4; ++k)
            g.mask[k] = _mm_set1_epi8(static_cast<char>(0x80));
        return g;
    }
    inline __m128i gather16(const __m128i *src, const Gather16 &g)
    {
        if (g.n <= 4)
        {
            const __m128i a = _mm_or_si128(_mm_shuffle_epi8(src[g.vec[0]], g.mask[0]), _mm_shuffle_epi8(src[g.vec[1]], g.mask[1]));
            const __m128i b = _mm_or_si128(_mm_shuffle_epi8(src[g.vec[2]], g.mask[2]), _mm_shuffle_epi8(src[g.vec[3]], g.mask[3]));
            return _mm_or_si128(a, b);
        }
        __m128i r = _mm_shuffle_epi8(src[g.vec[0]], g.mask[0]);
        for (int k = 1; k < g.n; ++k)
            r = _mm_or_si128(r, _mm_shuffle_epi8(src[g.vec[k]], g.mask[k]));
        return r;
    }
    // Os 16 vetores de 16 bytes de um bloco T8 (16x16 texels): de que linhas da textura vem cada byte.
    struct T8Gather
    {
        Gather16 out[16];
    };
    const T8Gather &t8Gather()
    {
        static const T8Gather s_g = []
        {
            const T8BlockInv &inv = t8BlockInv();
            T8Gather t;
            for (int g = 0; g < 16; ++g)
            {
                uint8_t vecOf[16], byteOf[16];
                for (int i = 0; i < 16; ++i)
                {
                    vecOf[i] = inv.y[g * 16 + i];
                    byteOf[i] = inv.x[g * 16 + i];
                }
                t.out[g] = makeGather16(vecOf, byteOf);
            }
            return t;
        }();
        return s_g;
    }

    // Bloco T4 (32x16 texels, 256 bytes): cada byte junta o nibble baixo de um texel e o alto de outro. A origem e
    // aberta em 32 vetores de 16 texels (1 byte cada): linha * 2 + metade.
    struct T4Gather
    {
        Gather16 lo[16], hi[16];
    };
    const T4Gather &t4Gather()
    {
        static const T4Gather s_g = []
        {
            const T4BlockInv &inv = t4BlockInv();
            T4Gather t;
            for (int g = 0; g < 16; ++g)
            {
                for (int half = 0; half < 2; ++half)
                {
                    uint8_t vecOf[16], byteOf[16];
                    for (int i = 0; i < 16; ++i)
                    {
                        const int n = 2 * (g * 16 + i) + half;
                        vecOf[i] = static_cast<uint8_t>(inv.y[n] * 2 + inv.x[n] / 16);
                        byteOf[i] = static_cast<uint8_t>(inv.x[n] % 16);
                    }
                    (half ? t.hi : t.lo)[g] = makeGather16(vecOf, byteOf);
                }
            }
            return t;
        }();
        return s_g;
    }
    bool uploadT8BlockOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UPLOAD_T8BLOCK"); return !(e && e[0] == '0'); }();
        return s_on;
    }
    bool uploadT4BlockOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UPLOAD_T4BLOCK"); return !(e && e[0] == '0'); }();
        return s_on;
    }
    bool uploadCheckOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UPLOAD_CHECK"); return e && e[0] == '1'; }();
        return s_on;
    }
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    Un5GsTimer un5Timer(kUn5TUpload);
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_workSerial;
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    const bool upStats = uploadStatsOn();
    if (upStats)
    {
        g_upBytes[m_transfer.bitbltbuf.dpsm & 63u] += sizeBytes;
        ++g_upCalls;
        uploadStatsTick();
    }
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;
    m_texturePageCache.Invalidate();

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;

    auto advancePixel = [&](uint32_t count)
    {
        const uint32_t totalPixels = m_transferState.totalPixels;
        m_transferState.copiedPixels =
            std::min<uint32_t>(totalPixels, m_transferState.copiedPixels + count);

        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            return;
        }

        m_transferState.x = dsax + (m_transferState.copiedPixels % rrw);
        m_transferState.y = m_transfer.trxpos.dsay + (m_transferState.copiedPixels / rrw);
    };

    // Pixels que cabem no resto da linha atual, nos dados que sobraram e no total da transferencia.
    const WriteVramFunc writeFn = m_writeVramFuncs[dpsm & 0x3Fu];
    auto uploadRun = [&](uint32_t bytesPerPixel) -> uint32_t
    {
        const uint32_t rowLeft = rrw - (m_transferState.copiedPixels % rrw);
        return std::min<uint32_t>(std::min<uint32_t>(rowLeft, (sizeBytes - offset) / bytesPerPixel),
                                  m_transferState.totalPixels - m_transferState.copiedPixels);
    };

    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            if (sizeBytes - offset < 4u)
                return;
            // UN5: CT32 escreve a linha inteira de uma vez (o quadro do video tem ~290 mil pixels).
            if (dpsm == GS_PSM_CT32 && m_vramSize >= 0x400000u)
            {
                const uint32_t rowLeft = rrw - (m_transferState.copiedPixels % rrw);
                const uint32_t run = std::min<uint32_t>(std::min<uint32_t>(rowLeft, (sizeBytes - offset) / 4u),
                                                        m_transferState.totalPixels - m_transferState.copiedPixels);
                const uint32_t ty = m_transferState.y;
                const uint32_t tx = m_transferState.x;
                // Parte da linha uma vez (mesmo endereco do un5C32Byte, ver un5C32RowBytes).
                const uint32_t rowBytes = un5C32RowBytes(dbp, dbw, ty);
                for (uint32_t i = 0; i < run; ++i)
                    std::memcpy(m_vram + ((rowBytes + un5C32ColBytes(tx + i)) & kUn5VramMask4), data + offset + i * 4u, 4u);
                offset += run * 4u;
                advancePixel(run);
                break;
            }
            uint32_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 4u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            if (sizeBytes - offset < 3u)
                return;
            // Trecho ate o fim da linha de uma vez: o advancePixel faz divisao/modulo.
            const uint32_t run = uploadRun(3u);
            const uint32_t tx = m_transferState.x;
            const uint32_t ty = m_transferState.y;
            for (uint32_t i = 0; i < run; ++i)
            {
                const uint8_t *src = data + offset + i * 3u;
                const uint32_t value = static_cast<uint32_t>(src[0]) |
                                       (static_cast<uint32_t>(src[1]) << 8u) |
                                       (static_cast<uint32_t>(src[2]) << 16u);
                writeFn(m_vram, dbp, dbw, tx + i, ty, value);
            }
            offset += run * 3u;
            advancePixel(run);
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            if (sizeBytes - offset < 2u)
                return;
            const uint32_t run = uploadRun(2u);
            const uint32_t tx = m_transferState.x;
            const uint32_t ty = m_transferState.y;
            for (uint32_t i = 0; i < run; ++i)
            {
                uint16_t value = 0u;
                std::memcpy(&value, data + offset + i * 2u, sizeof(value));
                writeFn(m_vram, dbp, dbw, tx + i, ty, value);
            }
            offset += run * 2u;
            advancePixel(run);
            break;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
        {
            const uint32_t run = uploadRun(1u);
            const uint32_t tx = m_transferState.x;
            const uint32_t ty = m_transferState.y;
            if (dpsm == GS_PSM_T8H && m_vramSize >= 0x400000u)
            {
                // T8H: byte alto (bits 24-31) do pixel CT32, mesma tabela do WriteP8H (PageTableC32).
                const uint32_t rowBytes = un5C32RowBytes(dbp, dbw, ty);
                for (uint32_t i = 0; i < run; ++i)
                    m_vram[((rowBytes + un5C32ColBytes(tx + i)) & kUn5VramMask4) + 3u] = data[offset + i];
            }
            else if (dpsm == GS_PSM_T8 && m_vramSize >= 0x400000u && uploadT8BlockOn() && tx == dsax && (dsax & 15u) == 0u &&
                     (ty & 15u) == 0u && (rrw & 15u) == 0u && sizeBytes - offset >= 16u * rrw &&
                     m_transferState.totalPixels - m_transferState.copiedPixels >= 16u * rrw)
            {
                // 16 linhas inteiras de blocos alinhados: bloco a bloco. Endereco do bloco igual ao caminho por linha abaixo.
                const T8Gather &gather = t8Gather();
                const uint16_t *table = GSMem::PageTableP8Data() + (ty & 63u) * 128u;
                const uint32_t rowPage = (dbp >> 5u) + (ty >> 6u) * ((dbw * 64u) / 128u);
                const uint32_t blockBase = (dbp & 31u) * 256u;
                const uint8_t *src = data + offset;
                for (uint32_t bx = 0; bx < rrw; bx += 16u)
                {
                    const uint32_t x = dsax + bx;
                    const uint32_t pixel = (rowPage + (x >> 7u)) * 8192u + blockBase + table[x & 127u];
                    uint8_t *dstBlock = m_vram + (pixel & (0x400000u - 256u));
                    const uint8_t *srcBlock = src + bx;
                    __m128i rows[16];
                    for (uint32_t r = 0; r < 16u; ++r)
                        rows[r] = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBlock + r * rrw));
                    for (uint32_t g = 0; g < 16u; ++g)
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstBlock + 16u * g), gather16(rows, gather.out[g]));
                }
                if (uploadCheckOn())
                {
                    static uint64_t s_checked = 0, s_bad = 0;
                    for (uint32_t yy = 0; yy < 16u; ++yy)
                        for (uint32_t xx = 0; xx < rrw; ++xx)
                        {
                            const uint32_t want = src[yy * rrw + xx];
                            const uint32_t got = m_readVramFuncs[GS_PSM_T8](m_vram, dbp, dbw, dsax + xx, ty + yy) & 0xFFu;
                            ++s_checked;
                            if (want != got && ++s_bad <= 10u)
                                std::fprintf(stderr, "[upload T8 bloco] diferente em (%u,%u) dbp=%u dbw=%u: %u em vez de %u\n", dsax + xx, ty + yy,
                                             dbp, dbw, got, want);
                        }
                    if ((s_checked & ((1ull << 26) - 1u)) < 16u * rrw)
                        std::fprintf(stderr, "[upload T8 bloco] %llu texels conferidos, %llu diferentes\n", static_cast<unsigned long long>(s_checked),
                                     static_cast<unsigned long long>(s_bad));
                }
                if (upStats)
                    g_upPathPx[0] += 16u * rrw;
                offset += 16u * rrw;
                advancePixel(16u * rrw);
                break;
            }
            else if (dpsm == GS_PSM_T8 && m_vramSize >= 0x400000u)
            {
                // Mesmo endereco do readT8Inline/WriteP8, com a parte da linha calculada uma vez
                // (o WriteP8 por pixel era ~7% do GameThread na tela de titulo).
                const uint16_t *table = GSMem::PageTableP8Data() + (ty & 63u) * 128u;
                const uint32_t rowPage = (dbp >> 5u) + (ty >> 6u) * ((dbw * 64u) / 128u);
                const uint32_t blockBase = (dbp & 31u) * 256u;
                for (uint32_t i = 0; i < run; ++i)
                {
                    const uint32_t x = tx + i;
                    const uint32_t pixel = (rowPage + (x >> 7u)) * 8192u + blockBase + table[x & 127u];
                    m_vram[pixel & (0x400000u - 1u)] = data[offset + i];
                }
                if (upStats)
                    g_upPathPx[1] += run;
            }
            else
            {
                for (uint32_t i = 0; i < run; ++i)
                    writeFn(m_vram, dbp, dbw, tx + i, ty, data[offset + i]);
            }
            offset += run;
            advancePixel(run);
            break;
        }
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            // 16 linhas inteiras de blocos alinhados: bloco a bloco (ver t4BlockInv)
            if (dpsm == GS_PSM_T4 && m_vramSize >= 0x400000u && uploadT4BlockOn() && m_transferState.x == dsax && (dsax & 31u) == 0u &&
                (m_transferState.y & 15u) == 0u && (rrw & 31u) == 0u && sizeBytes - offset >= 8u * rrw &&
                m_transferState.totalPixels - m_transferState.copiedPixels >= 16u * rrw)
            {
                const T4Gather &gather = t4Gather();
                const uint32_t rowBytes = rrw / 2u;
                const uint32_t ty = m_transferState.y;
                const uint8_t *src = data + offset;
                for (uint32_t bx = 0; bx < rrw; bx += 32u)
                {
                    const uint32_t blockByte = (GSPSMT4::addrPSMT4(dbp, dbw, dsax + bx, ty) >> 1u) & (0x400000u - 256u);
                    uint8_t *dstBlock = m_vram + blockByte;
                    const uint8_t *srcBlock = src + bx / 2u;
                    const __m128i low4 = _mm_set1_epi8(0x0F);
                    __m128i texels[32];
                    for (uint32_t r = 0; r < 16u; ++r)
                    {
                        const __m128i row = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBlock + r * rowBytes));
                        const __m128i even = _mm_and_si128(row, low4);                    // texel par: nibble baixo
                        const __m128i odd = _mm_and_si128(_mm_srli_epi16(row, 4), low4); // impar: nibble alto
                        texels[2u * r] = _mm_unpacklo_epi8(even, odd);
                        texels[2u * r + 1u] = _mm_unpackhi_epi8(even, odd);
                    }
                    for (uint32_t g = 0; g < 16u; ++g)
                    {
                        const __m128i lo = gather16(texels, gather.lo[g]);
                        const __m128i hi = _mm_slli_epi16(gather16(texels, gather.hi[g]), 4); // valores < 16: sem vazar
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstBlock + 16u * g), _mm_or_si128(lo, hi));
                    }
                }
                if (uploadCheckOn())
                {
                    static uint64_t s_checked = 0, s_bad = 0;
                    for (uint32_t yy = 0; yy < 16u; ++yy)
                        for (uint32_t xx = 0; xx < rrw; ++xx)
                        {
                            const uint32_t want = (src[yy * rowBytes + (xx >> 1u)] >> ((xx & 1u) * 4u)) & 0x0Fu;
                            const uint32_t got = m_readVramFuncs[GS_PSM_T4](m_vram, dbp, dbw, dsax + xx, ty + yy) & 0x0Fu;
                            ++s_checked;
                            if (want != got && ++s_bad <= 10u)
                                std::fprintf(stderr, "[upload T4 bloco] diferente em (%u,%u) dbp=%u dbw=%u: %u em vez de %u\n", dsax + xx, ty + yy,
                                             dbp, dbw, got, want);
                        }
                    if ((s_checked & ((1ull << 26) - 1u)) < 16u * rrw)
                        std::fprintf(stderr, "[upload T4 bloco] %llu texels conferidos, %llu diferentes\n", static_cast<unsigned long long>(s_checked),
                                     static_cast<unsigned long long>(s_bad));
                }
                if (upStats)
                    g_upPathPx[2] += 16u * rrw;
                offset += 8u * rrw;
                advancePixel(16u * rrw);
                break;
            }
            if (dpsm == GS_PSM_T4 && m_vramSize >= 0x400000u && (m_transferState.copiedPixels & 1u) == 0u)
            {
                // Trecho par ate o fim da linha: dois pixels por byte, sem divisao/modulo por pixel.
                // Endereco igual ao readT4Inline/WriteP4.
                const uint32_t rowLeft = rrw - (m_transferState.copiedPixels % rrw);
                uint32_t run = std::min<uint32_t>(std::min<uint32_t>(rowLeft, (sizeBytes - offset) * 2u),
                                                  m_transferState.totalPixels - m_transferState.copiedPixels);
                run &= ~1u;
                if (run != 0u)
                {
                    const uint32_t tx = m_transferState.x;
                    const uint32_t ty = m_transferState.y;
                    const uint16_t *table = GSMem::PageTableP4Data() + (ty & 127u) * 128u;
                    const uint32_t rowPage = (dbp >> 5u) + (ty >> 7u) * ((dbw * 64u) / 128u);
                    const uint32_t blockBase = (dbp & 31u) * 512u;
                    for (uint32_t i = 0; i < run; ++i)
                    {
                        const uint32_t x = tx + i;
                        const uint32_t pixel = (rowPage + (x >> 7u)) * 16384u + blockBase + table[x & 127u];
                        const uint32_t value = (data[offset + (i >> 1u)] >> ((i & 1u) * 4u)) & 0x0Fu;
                        uint8_t &dst = m_vram[(pixel >> 1u) & (0x400000u - 1u)];
                        const uint32_t shift = (pixel & 1u) * 4u;
                        if (upStats)
                        {
                            ++g_upT4Px;
                            g_upT4Same += ((dst >> shift) & 0x0Fu) == value ? 1u : 0u;
                        }
                        dst = static_cast<uint8_t>((dst & ~(0x0Fu << shift)) | (value << shift));
                    }
                    if (upStats)
                        g_upPathPx[3] += run;
                    offset += run / 2u;
                    advancePixel(run);
                    break;
                }
            }
            if (dpsm != GS_PSM_T4 && m_vramSize >= 0x400000u && (m_transferState.copiedPixels & 1u) == 0u)
            {
                // T4HL/T4HH: nibble baixo/alto do byte alto do pixel CT32 (bits 24-27 / 28-31), como WriteP4HL/HH.
                const uint32_t rowLeft = rrw - (m_transferState.copiedPixels % rrw);
                uint32_t run = std::min<uint32_t>(std::min<uint32_t>(rowLeft, (sizeBytes - offset) * 2u),
                                                  m_transferState.totalPixels - m_transferState.copiedPixels);
                run &= ~1u;
                if (run != 0u)
                {
                    const uint32_t tx = m_transferState.x;
                    const uint32_t rowBytes = un5C32RowBytes(dbp, dbw, m_transferState.y);
                    const bool high = dpsm == GS_PSM_T4HH;
                    for (uint32_t i = 0; i < run; ++i)
                    {
                        const uint32_t value = (data[offset + (i >> 1u)] >> ((i & 1u) * 4u)) & 0x0Fu;
                        uint8_t &dst = m_vram[((rowBytes + un5C32ColBytes(tx + i)) & kUn5VramMask4) + 3u];
                        dst = high ? static_cast<uint8_t>((dst & 0x0Fu) | (value << 4u)) : static_cast<uint8_t>((dst & 0xF0u) | value);
                    }
                    offset += run / 2u;
                    advancePixel(run);
                    break;
                }
            }
            const uint8_t packed = data[offset++];
            const uint32_t firstPixel = m_transferState.copiedPixels;
            WriteVramUnlocked(dpsm, dbp, dbw,
                              dsax + (firstPixel % rrw),
                              m_transfer.trxpos.dsay + (firstPixel / rrw),
                              packed & 0x0Fu);
            if (firstPixel + 1u < m_transferState.totalPixels)
            {
                const uint32_t secondPixel = firstPixel + 1u;
                WriteVramUnlocked(dpsm, dbp, dbw,
                                  dsax + (secondPixel % rrw),
                                  m_transfer.trxpos.dsay + (secondPixel / rrw),
                                  (packed >> 4u) & 0x0Fu);
            }
            advancePixel(std::min<uint32_t>(2u, m_transferState.totalPixels - firstPixel));
            break;
        }
        default:
            return;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    Un5GsTimer un5Timer(kUn5TLocal);
    ++m_workSerial;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_workSerial;
    if (!m_vram || context.frame.fbw == 0u)
        return false;
    m_texturePageCache.Invalidate();
    un5BigLog("f=%u clear rgba=0x%08x fbp=%u fbw=%u fpsm=0x%x fbmsk=0x%x scis=(%d,%d)-(%d,%d)\n",
              g_un5PresentCount.load(std::memory_order_relaxed), rgba,
              static_cast<unsigned>(context.frame.fbp), static_cast<unsigned>(context.frame.fbw),
              static_cast<unsigned>(context.frame.psm), static_cast<unsigned>(context.frame.fbmsk),
              static_cast<int>(context.scissor.x0), static_cast<int>(context.scissor.y0),
              static_cast<int>(context.scissor.x1), static_cast<int>(context.scissor.y1));

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    // UN5: fb CT32 no layout da VRAM (o caso normal): endereco por linha + coluna, sem a
    // funcao de leitura generica por pixel.
    if (useLocalMemoryLayout && frame.psm == GS_PSM_CT32 && m_vramSize >= 0x400000u && width <= kHostFrameWidth && height <= kHostFrameHeight)
    {
        thread_local std::vector<uint32_t> s_col;
        s_col.resize(width);
        for (uint32_t x = 0; x < width; ++x)
            s_col[x] = un5C32ColBytes(sourceOriginX + x);
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
            const uint32_t row = un5C32RowBytes(basePtr, fbw, sourceOriginY + y);
            for (uint32_t x = 0; x < width; ++x)
            {
                uint32_t color;
                std::memcpy(&color, m_vram + ((row + s_col[x]) & kUn5VramMask4), 4u);
                if (!preserveAlpha)
                    color |= 0xFF000000u;
                std::memcpy(dst + x * 4u, &color, 4u);
            }
        }
        return true;
    }

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

// Total de quadros com desenho novo que chegaram ao present (lido pelo contador de fps na tela).
std::atomic<uint64_t> g_gsNewFramesTotal{0};

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    Un5GsTimer un5Timer(kUn5TPresent);
    {
        // [GS fps] quadros com desenho novo desde o present anterior, por segundo: e o fps que
        // aparece na tela (o host apresenta a cada vsync, mesmo sem quadro novo do jogo).
        static uint64_t s_lastSerial = ~0ull;
        static uint32_t s_newFrames = 0u;
        static auto s_start = std::chrono::steady_clock::now();
        const uint64_t serial = m_workSerial;
        if (serial != s_lastSerial)
        {
            s_lastSerial = serial;
            ++s_newFrames;
            g_gsNewFramesTotal.fetch_add(1u, std::memory_order_relaxed);
        }
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - s_start).count();
        if (seconds >= 2.0)
        {
            std::fprintf(stderr, "[GS fps] quadros novos=%.1f/s\n", s_newFrames / seconds);
            s_newFrames = 0u;
            s_start = now;
        }
    }
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    {
        const uint32_t f = g_un5PresentCount.fetch_add(1u, std::memory_order_relaxed);
        un5PrimStatFlush(f);
        un5BigLog("f=%u present pmode=0x%llx bgcolor=0x%llx dispfb1=0x%llx display1=0x%llx dispfb2=0x%llx pref=%u prefFbp=%u "
                  "untex=%u/%llu tex=%u/%llu\n",
                  f, static_cast<unsigned long long>(request.pmode), static_cast<unsigned long long>(request.bgcolor),
                  static_cast<unsigned long long>(request.dispfb1), static_cast<unsigned long long>(request.display1),
                  static_cast<unsigned long long>(request.dispfb2),
                  request.hasPreferredSource ? 1u : 0u, static_cast<unsigned>(request.preferredSource.fbp),
                  g_un5FrameUntexPrims.exchange(0u), static_cast<unsigned long long>(g_un5FrameUntexArea.exchange(0u)),
                  g_un5FrameTexPrims.exchange(0u), static_cast<unsigned long long>(g_un5FrameTexArea.exchange(0u)));
    }
    thread_local std::vector<uint8_t> snapshot;
    thread_local GSCpuBackend snapshotCopy;
    PresentationFrame presented;
    const GSCpuBackend *source = this;
    if (m_presentInPlace)
    {
        // So a thread do GS mexe na VRAM (GSThreadedBackend): converte direto, sem copiar 4 MB.
        if (!m_vram || m_vramSize == 0u)
            return {};
        presented = PresentFromLocalMemory(request);
    }
    else
    {
        SnapshotVram(snapshot);
        if (snapshot.empty())
            return {};
        snapshotCopy.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
        presented = snapshotCopy.PresentFromLocalMemory(request);
        source = &snapshotCopy;
    }
    const GSCpuBackend &snapshotBackend = *source;
    if (s_un5DumpPresentFb112)
    {
        s_un5DumpPresentFb112 = 0;
        static int s_n = 0;
        char path[128];
        std::snprintf(path, sizeof(path), "ps2_debug_dumps/present_fb112_%d.ppm", s_n++);
        if (std::FILE *f = std::fopen(path, "wb"))
        {
            std::fprintf(f, "P6\n512 512\n255\n");
            for (uint32_t y = 0; y < 512u; ++y)
                for (uint32_t x = 0; x < 512u; ++x)
                {
                    const uint32_t c = snapshotBackend.ReadVramUnlocked(0u, 112u * 32u, 8u, x, y);
                    const unsigned char rgb[3] = {static_cast<unsigned char>(c), static_cast<unsigned char>(c >> 8), static_cast<unsigned char>(c >> 16)};
                    std::fwrite(rgb, 1, 3, f);
                }
            std::fclose(f);
        }
        if (presented && presented.width)
        {
            std::snprintf(path, sizeof(path), "ps2_debug_dumps/present_out_%d.ppm", s_n - 1);
            if (std::FILE *f = std::fopen(path, "wb"))
            {
                std::fprintf(f, "P6\n%u %u\n255\n", presented.width, presented.height);
                for (uint32_t y = 0; y < presented.height; ++y)
                    for (uint32_t x = 0; x < presented.width; ++x)
                        std::fwrite(presented.pixels.data() + (size_t(y) * kHostFrameWidth + x) * 4u, 1, 3, f);
                std::fclose(f);
            }
        }
    }

    // [UN5 diag] Uma vez so (no present 300): salva fb0, fb112, a textura em 15360 (indices T8)
    // e a imagem apresentada em ps2_debug_dumps/*.ppm para ver onde a imagem some.
    static int s_un5PresentCount = 0;
    // [UN5 diag] tremor: centro vertical (ponderado pelo brilho) de fb0, fb112 e da imagem final,
    // por present, para ver se o deslocamento vem do jogo, da copia ou da apresentacao.
    if (s_un5PresentCount >= 40 && s_un5PresentCount < 100)
    {
        auto centroid = [&](uint32_t fbBlock) -> double
        {
            double sw = 0.0, sy = 0.0;
            for (uint32_t y = 0; y < 512u; y += 1u)
                for (uint32_t x = 0; x < 512u; x += 8u)
                {
                    const uint32_t c = snapshotBackend.ReadVram(0x00u, fbBlock, 8u, x, y);
                    const double l = double(c & 0xFFu) + double((c >> 8) & 0xFFu) + double((c >> 16) & 0xFFu);
                    sw += l;
                    sy += l * y;
                }
            return sw > 0.0 ? sy / sw : -1.0;
        };
        double cp = -1.0;
        if (presented && presented.width && presented.height)
        {
            double sw = 0.0, sy = 0.0;
            for (uint32_t y = 0; y < presented.height; ++y)
                for (uint32_t x = 0; x < presented.width; x += 8u)
                {
                    const uint8_t *px = presented.pixels.data() + (size_t(y) * kHostFrameWidth + x) * 4u;
                    const double l = double(px[0]) + px[1] + px[2];
                    sw += l;
                    sy += l * y;
                }
            cp = sw > 0.0 ? sy / sw : -1.0;
        }
        std::fprintf(stderr, "[UN5 tremor] present=%d vsync=%llu smode2=0x%llx centro fb0=%.2f fb112=%.2f final=%.2f %ux%u\n",
                     s_un5PresentCount, static_cast<unsigned long long>(request.vsyncTick),
                     static_cast<unsigned long long>(request.smode2), centroid(0u), centroid(112u * 32u), cp,
                     presented.width, presented.height);
    }
    // PS2_UN5_DUMP_PRESENT=N troca o present do dump (padrao 300).
    static const int s_un5DumpAt = [] { const char *e = std::getenv("PS2_UN5_DUMP_PRESENT"); return e ? std::atoi(e) : 300; }();
    // PS2_UN5_DUMP_SECS=a,b,c: tambem grava nesses segundos desde o primeiro present.
    static const std::vector<double> s_un5DumpSecs = []
    {
        std::vector<double> v;
        for (const char *p = std::getenv("PS2_UN5_DUMP_SECS"); p && *p;)
        {
            char *end = nullptr;
            const double t = std::strtod(p, &end);
            if (end == p)
                break;
            v.push_back(t);
            p = (*end == ',') ? end + 1 : end;
        }
        return v;
    }();
    static const auto s_un5FirstPresent = std::chrono::steady_clock::now();
    static size_t s_un5NextDumpSec = 0u;
    bool un5DumpNow = (++s_un5PresentCount == s_un5DumpAt);
    if (s_un5NextDumpSec < s_un5DumpSecs.size() &&
        std::chrono::duration<double>(std::chrono::steady_clock::now() - s_un5FirstPresent).count() >= s_un5DumpSecs[s_un5NextDumpSec])
    {
        ++s_un5NextDumpSec;
        un5DumpNow = true;
    }
    if (un5DumpNow)
    {
        auto writePpm = [](const char *path, uint32_t w, uint32_t h, auto &&pixelAt)
        {
            FILE *f = std::fopen(path, "wb");
            if (!f)
            {
                std::fprintf(stderr, "[UN5 vram] nao consegui abrir %s\n", path);
                return;
            }
            std::fprintf(f, "P6\n%u %u\n255\n", w, h);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint32_t c = pixelAt(x, y);
                    const unsigned char rgb[3] = {static_cast<unsigned char>(c & 0xFFu),
                                                  static_cast<unsigned char>((c >> 8) & 0xFFu),
                                                  static_cast<unsigned char>((c >> 16) & 0xFFu)};
                    std::fwrite(rgb, 1, 3, f);
                }
            std::fclose(f);
            std::fprintf(stderr, "[UN5 vram] salvo %s (%ux%u)\n", path, w, h);
        };
        char un5Fb0Path[160];
        if (s_un5NextDumpSec > 0u && !s_un5DumpSecs.empty())
        {
            // VRAM inteira (4 MB, como a GS guarda) para comparar com o GS.bin de um savestate da PCSX2.
            char vramPath[160];
            std::snprintf(vramPath, sizeof(vramPath), "ps2_debug_dumps/un5_vram_%05.1f.bin", s_un5DumpSecs[s_un5NextDumpSec - 1u]);
            std::vector<uint8_t> vram;
            snapshotBackend.SnapshotVram(vram);
            if (FILE *f = std::fopen(vramPath, "wb"))
            {
                std::fwrite(vram.data(), 1, vram.size(), f);
                std::fclose(f);
                std::fprintf(stderr, "[UN5 vram] salvo %s (present %d)\n", vramPath, s_un5PresentCount);
            }
            std::snprintf(un5Fb0Path, sizeof(un5Fb0Path), "ps2_debug_dumps/un5_fb0_%05.1f.ppm", s_un5DumpSecs[s_un5NextDumpSec - 1u]);
        }
        else
            std::snprintf(un5Fb0Path, sizeof(un5Fb0Path), "ps2_debug_dumps/un5_fb0.ppm");
        writePpm(un5Fb0Path, 512u, 512u, [&](uint32_t x, uint32_t y)
                 { return snapshotBackend.ReadVram(0x00u, 0u * 32u, 8u, x, y); });
        writePpm("ps2_debug_dumps/un5_fb112.ppm", 512u, 512u, [&](uint32_t x, uint32_t y)
                 { return snapshotBackend.ReadVram(0x00u, 112u * 32u, 8u, x, y); });
        writePpm("ps2_debug_dumps/un5_tex15360.ppm", 512u, 512u, [&](uint32_t x, uint32_t y)
                 { const uint32_t i = snapshotBackend.ReadVram(0x13u, 15360u, 8u, x, y) & 0xFFu; return i | (i << 8) | (i << 16); });
        if (presented && presented.width && presented.height && presented.pixels.size() >= size_t(presented.width) * presented.height * 4u)
        {
            const PresentationFrame &pf = presented;
            writePpm("ps2_debug_dumps/un5_present.ppm", pf.width, pf.height, [&](uint32_t x, uint32_t y)
                     { const uint8_t *p = &pf.pixels[(size_t(y) * pf.width + x) * 4u]; return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16); });
        }
        std::fprintf(stderr, "[UN5 vram] present: fbp=%u src=%u %ux%u\n", presented.displayFbp, presented.sourceFbp, presented.width, presented.height);
    }
    return presented;
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    // Em modo campo (FFMD=1) o original mostrava so as linhas pares ou impares, alternando a cada
    // vsync. Isso faz a imagem tremer 1 linha para cima e para baixo. Mostrando o quadro inteiro
    // (weave) o resultado fica estavel, como num deinterlace. Para voltar ao antigo: PS2_GS_FIELD_BOB=1.
    static const bool s_fieldBob = [] { const char *e = std::getenv("PS2_GS_FIELD_BOB"); return e && e[0] == '1'; }();
    const bool fieldMode = s_fieldBob && smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    // Os dois circuitos mostrando o mesmo buffer do mesmo jeito (a luta do UN5: PMODE 0x7f07, DISPFB1 == DISPFB2,
    // DISPLAY1 == DISPLAY2): o circuito 2 cobre a tela toda e a mistura do 1 por cima da a mesma cor (delta 0), entao o
    // resultado e uma copia so. Antes: duas copias, o fundo e a mistura pixel a pixel (~3 ms por quadro).
    if (valid1 && valid2 && !pmode.slbg && request.dispfb1 == request.dispfb2 && request.display1 == request.display2)
    {
        GSFrameReg selected{};
        bool preferred = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected, result.pixels, preferred))
        {
            result.width = width1;
            result.height = height1;
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected.fbp;
            return result;
        }
        result.pixels.clear();
    }

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}

void GSCpuBackend::DecodeTextureRgba(const GSDrawState &state, uint32_t w, uint32_t h, uint32_t *out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || !out)
        return;
    GSTexSampler sampler;
    PrepareSampler(state, sampler);
    sampler.wrapU = 0u; // REPEAT com as coordenadas dentro da textura: le o texel como esta
    sampler.wrapV = 0u;
    sampler.texW = static_cast<int>(w);
    sampler.texH = static_cast<int>(h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            out[static_cast<size_t>(y) * w + x] = SamplePoint(sampler, static_cast<int>(x), static_cast<int>(y));
}

namespace
{
    // Retangulos de 32 bits por pixel (CT32/CT24/Z32/Z24) com o endereco linha + coluna, sem a funcao de leitura por
    // pixel: o backend OpenGL sobe e desce alvos inteiros por aqui. PS2_VRAMRECT_CHECK=1 confere com o caminho generico.
    bool vramRect32(uint32_t psm, bool &z, uint32_t &mask)
    {
        if (psm != GS_PSM_CT32 && psm != GS_PSM_CT24 && psm != GS_PSM_Z32 && psm != GS_PSM_Z24)
            return false;
        z = psm == GS_PSM_Z32 || psm == GS_PSM_Z24;
        mask = (psm == GS_PSM_CT24 || psm == GS_PSM_Z24) ? 0x00FFFFFFu : 0xFFFFFFFFu;
        return true;
    }

    const bool kVramRectCheck = []
    {
        const char *e = std::getenv("PS2_VRAMRECT_CHECK");
        return e && e[0] == '1';
    }();
}

void GSCpuBackend::ReadVramRect(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t *out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bool z = false;
    uint32_t mask = 0u;
    if (m_vram && m_vramSize >= 0x400000u && bw != 0u && vramRect32(psm, z, mask))
    {
        thread_local std::vector<uint32_t> s_col;
        s_col.resize(w);
        for (uint32_t x = 0; x < w; ++x)
            s_col[x] = z ? un5Z32ColBytes(x0 + x) : un5C32ColBytes(x0 + x);
        uint32_t bad = 0u;
        for (uint32_t y = 0; y < h; ++y)
        {
            const uint32_t row = z ? un5Z32RowBytes(base, bw, y0 + y) : un5C32RowBytes(base, bw, y0 + y);
            uint32_t *dst = out + static_cast<size_t>(y) * w;
            uint32_t x = 0;
            auto one = [&](uint32_t at)
            {
                uint32_t v;
                std::memcpy(&v, m_vram + ((row + s_col[at]) & kUn5VramMask4), 4u);
                dst[at] = v & mask;
            };
            while (x < w && ((x0 + x) & 7u) != 0u)
                one(x++);
            // 8 pixels de uma linha de bloco: 4 pares seguidos em +0, +16, +32 e +48 bytes (mesma coluna de 64 bytes)
            const __m128i vmask = _mm_set1_epi32(static_cast<int>(mask));
            for (; x + 8u <= w; x += 8u)
            {
                const uint8_t *p = m_vram + ((row + s_col[x]) & kUn5VramMask4);
                const __m128i a = _mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(p)),
                                                     _mm_loadl_epi64(reinterpret_cast<const __m128i *>(p + 16)));
                const __m128i b = _mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(p + 32)),
                                                     _mm_loadl_epi64(reinterpret_cast<const __m128i *>(p + 48)));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + x), _mm_and_si128(a, vmask));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + x + 4u), _mm_and_si128(b, vmask));
            }
            while (x < w)
                one(x++);
            if (kVramRectCheck)
                for (uint32_t cx = 0; cx < w; ++cx)
                    if (dst[cx] != ReadVramUnlocked(psm, base, bw, x0 + cx, y0 + y))
                        ++bad;
        }
        if (kVramRectCheck)
            std::fprintf(stderr, "[vramrect] leitura psm=0x%x %ux%u: %u diferentes\n", psm, w, h, bad);
        return;
    }
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            out[static_cast<size_t>(y) * w + x] = ReadVramUnlocked(psm, base, bw, x0 + x, y0 + y);
}

void GSCpuBackend::WriteVramRect(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, const uint32_t *in)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bool z = false;
    uint32_t mask = 0u;
    if (m_vram && m_vramSize >= 0x400000u && bw != 0u && vramRect32(psm, z, mask))
    {
        thread_local std::vector<uint32_t> s_col;
        s_col.resize(w);
        for (uint32_t x = 0; x < w; ++x)
            s_col[x] = z ? un5Z32ColBytes(x0 + x) : un5C32ColBytes(x0 + x);
        for (uint32_t y = 0; y < h; ++y)
        {
            const uint32_t row = z ? un5Z32RowBytes(base, bw, y0 + y) : un5C32RowBytes(base, bw, y0 + y);
            const uint32_t *src = in + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x)
            {
                uint8_t *ptr = m_vram + ((row + s_col[x]) & kUn5VramMask4);
                uint32_t v = src[x];
                if (mask != 0xFFFFFFFFu)
                {
                    // 24 bits: o byte alto da VRAM fica
                    uint32_t old;
                    std::memcpy(&old, ptr, 4u);
                    v = (old & 0xFF000000u) | (v & 0x00FFFFFFu);
                }
                std::memcpy(ptr, &v, 4u);
            }
        }
        if (kVramRectCheck)
        {
            uint32_t bad = 0u;
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                    if (ReadVramUnlocked(psm, base, bw, x0 + x, y0 + y) != (in[static_cast<size_t>(y) * w + x] & mask))
                        ++bad;
            std::fprintf(stderr, "[vramrect] escrita psm=0x%x %ux%u: %u diferentes\n", psm, w, h, bad);
        }
        ++m_workSerial;
        return;
    }
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            WriteVramUnlocked(psm, base, bw, x0 + x, y0 + y, in[static_cast<size_t>(y) * w + x]);
    ++m_workSerial;
}
