#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopMemory;

    // HLE of the ROM libsd library for IRX modules that import it directly
    // (e.g. CRI ADX's cri_adxi.irx). Only used when no physical libsd is loaded.
    //
    // Voices are not synthesized; what is modelled is the SPU2 core input
    // (sceSdBlockTrans AutoDMA): 48 kHz 16-bit stereo PCM laid out in 512-byte
    // L/R blocks. The buffer is consumed block by block at 48 kHz of IOP time and
    // handed to the host, the transfer interrupt handler fires on each half like
    // the SPU2 DMA does, and sceSdBlockTransStatus reports the live position.
    class IopLibSd
    {
    public:
        IopLibSd(IopHost &host, IopMemory &memory);

        void reset();
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);

        // Advances the core input streams by IOP time. Returns true when a guest
        // interrupt handler ran.
        bool service(uint64_t currentCycle, IopGuestExecutor &executor);
        [[nodiscard]] uint64_t nextEventCycle(uint64_t fallback) const noexcept;

    private:
        struct Handler
        {
            uint32_t function = 0u;
            uint32_t argument = 0u;
            uint32_t gp = 0u;
        };

        struct BlockTransfer
        {
            bool active = false;
            bool loop = false;
            uint32_t base = 0u;
            uint32_t size = 0u;
            uint32_t position = 0u;
            uint64_t nextCycle = 0u;
        };

        bool consumeBlock(uint32_t core);
        void fireTransferInterrupt(uint32_t core, IopGuestExecutor &executor);

        IopHost &m_host;
        IopMemory &m_memory;
        std::array<BlockTransfer, 2> m_block{};
        std::array<Handler, 2> m_transHandler{};
        std::array<bool, 2> m_voiceTransPending{};
        std::array<uint32_t, 2> m_blocksPlayed{};
        std::array<uint32_t, 2> m_skippedBlocks{};
        std::array<int, 2> m_peak{};
        std::array<size_t, 2> m_minQueued{SIZE_MAX, SIZE_MAX};
        std::unordered_map<uint32_t, uint32_t> m_params;
        std::unordered_map<uint32_t, uint32_t> m_switches;
        std::unordered_map<uint32_t, uint32_t> m_addrs;
        std::unordered_map<uint32_t, uint32_t> m_coreAttrs;
        std::vector<uint8_t> m_spuRam;
        std::vector<int16_t> m_scratch;
        uint32_t m_logCount = 0u;

    };
}
