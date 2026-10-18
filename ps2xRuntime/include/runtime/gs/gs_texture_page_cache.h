#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace GSMem
{
    // Cache de paginas de textura (copia de 8 KB por pagina). Antes guardava uma pagina so:
    // o filtro bilinear le 4 texels que muitas vezes caem em paginas vizinhas, e cada troca
    // copiava 8 KB de novo (milhares de vezes por quadro). Agora guarda 8 paginas (LRU).
    class TexturePageCache
    {
    public:
        static constexpr uint32_t kPageSize = 8192u;
        static constexpr uint32_t kEntries = 8u;

        void Invalidate() noexcept
        {
            for (uint32_t i = 0; i < kEntries; ++i)
                m_pageBase[i] = UINT32_MAX;
            m_last = 0u;
        }

        // byteAddress is the wrapped, swizzled VRAM address. Reads straight from VRAM:
        // the old 8 KB page copies went stale when the game uploaded a new frame
        // (white squares/mixed frames in the video) and cost a memcpy on every miss.
        const uint8_t* Resolve(const uint8_t* vram, uint32_t byteAddress) noexcept
        {
            return vram + byteAddress;
        }

    private:
        alignas(64) std::array<std::array<uint8_t, kPageSize>, kEntries> m_bytes{};
        uint32_t m_pageBase[kEntries] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
                                         UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
        uint64_t m_stamp[kEntries] = {};
        uint64_t m_clock = 0u;
        uint32_t m_last = 0u;
    };
}
