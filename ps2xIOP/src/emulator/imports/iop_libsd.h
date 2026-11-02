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
    // Two things are modelled:
    // - the SPU2 core input (sceSdBlockTrans AutoDMA): 48 kHz 16-bit stereo PCM laid out
    //   in 512-byte L/R blocks. The buffer is consumed block by block at 48 kHz of IOP time
    //   and handed to the host, the transfer interrupt handler fires on each half like the
    //   SPU2 DMA does, and sceSdBlockTransStatus reports the live position.
    // - the 48 SPU2 voices (2 cores x 24): SPU RAM filled by sceSdVoiceTrans, ADPCM decode
    //   with loop flags, ADSR, pitch and volume, keyed by KON/KOFF. This is what the Sony
    //   synthesizers (modhsyn: HD/BD banks, modssyn) drive, so sound effects play. Reverb,
    //   noise and pitch modulation are not modelled. The voice mix runs on the same 48 kHz
    //   IOP clock and goes to the host as its own stream.
    class IopLibSd
    {
        uint32_t m_blockEvents = 0u; // [diag] eventos de BlockTrans registrados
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

        struct Voice
        {
            // Registers as written through libsd.
            uint16_t volL = 0u;
            uint16_t volR = 0u;
            uint16_t pitch = 0u;
            uint16_t adsr1 = 0u;
            uint16_t adsr2 = 0u;
            uint32_t ssa = 0u;  // start address, bytes
            uint32_t lsax = 0u; // loop address, bytes
            bool lsaxWritten = false; // LSAX set by software since the last key-on

            // Playback state.
            bool active = false;
            bool loopManual = false;
            uint32_t blockAddr = 0u; // block being played
            uint32_t loopAddr = 0u;
            uint8_t blockFlags = 0u;
            int16_t samples[28]{};
            uint32_t sampleIndex = 0u;
            uint32_t counter = 0u; // 12-bit fraction of the pitch accumulator
            int32_t hist1 = 0;
            int32_t hist2 = 0;
            int32_t previous = 0; // last sample, for interpolation

            enum class Phase : uint8_t
            {
                Off,
                Attack,
                Decay,
                Sustain,
                Release,
            };
            Phase phase = Phase::Off;
            int32_t envelope = 0; // 0..0x7FFF
            uint32_t envCounter = 0u;
        };

        Voice &voiceFor(uint32_t entry) { return m_voices[(entry & 1u) * 24u + ((entry >> 1) & 0x1Fu) % 24u]; }
        uint32_t setParam(uint32_t entry, uint32_t value);
        uint32_t getParam(uint32_t entry);
        uint32_t setSwitch(uint32_t entry, uint32_t value);
        uint32_t getSwitch(uint32_t entry);
        uint32_t setAddr(uint32_t entry, uint32_t value);
        uint32_t getAddr(uint32_t entry);
        uint32_t procBatch(uint32_t batch, uint32_t returns, uint32_t count, uint32_t voiceMask, bool extended);
        void keyOn(uint32_t index);
        void keyOff(uint32_t index);
        void decodeBlock(uint32_t index);
        int32_t nextVoiceSample(uint32_t index);
        void tickEnvelope(Voice &voice);
        void mixVoices(uint32_t frames);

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
        std::array<Voice, 48> m_voices{};
        uint32_t m_endx[2]{};
        bool m_voicesStarted = false; // first key-on seen: from then on the mix is streamed
        uint64_t m_voiceNextCycle = 0u;
        uint32_t m_keyOnCount = 0u;
        std::vector<int16_t> m_voiceMix;
        std::vector<uint8_t> m_spuRam;
        std::vector<int16_t> m_scratch;
        uint32_t m_logCount = 0u;

    };
}
