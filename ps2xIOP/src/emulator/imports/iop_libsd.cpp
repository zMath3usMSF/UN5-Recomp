#include "iop_libsd.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <cstdio>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kSpuRamSize = 2u * 1024u * 1024u;

        // SPU2 core input block: 256 L samples followed by 256 R samples.
        constexpr uint32_t kBlockBytes = 1024u;
        constexpr uint32_t kBlockFrames = 256u;

        // 36.864 MHz IOP clock / 48 kHz output rate.
        constexpr uint64_t kCyclesPerFrame = 768u;
        constexpr uint64_t kCyclesPerBlock = kCyclesPerFrame * kBlockFrames;

        constexpr uint32_t kMaxBlocksPerService = 4u;


        constexpr uint32_t kTransModeMask = 3u;
        constexpr uint32_t kTransModeWrite = 0u;
        constexpr uint32_t kTransModeRead = 1u;
        constexpr uint32_t kTransModeStop = 2u;
        constexpr uint32_t kTransModeWriteFrom = 3u;
        constexpr uint32_t kBlockLoop = 0x10u;
    }

    IopLibSd::IopLibSd(IopHost &host, IopMemory &memory)
        : m_host(host),
          m_memory(memory),
          m_spuRam(kSpuRamSize, 0u),
          m_scratch(kBlockFrames * 2u, 0)
    {
    }

    void IopLibSd::reset()
    {
        m_block = {};
        m_transHandler = {};
        m_voiceTransPending = {};
        m_blocksPlayed = {};
        m_peak = {};
        m_minQueued = {SIZE_MAX, SIZE_MAX};
        m_params.clear();
        m_switches.clear();
        m_addrs.clear();
        m_coreAttrs.clear();
        std::fill(m_spuRam.begin(), m_spuRam.end(), uint8_t{0});
        m_logCount = 0u;
    }

    bool IopLibSd::dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const uint32_t a2 = cpu.gpr[6];
        const uint32_t a3 = cpu.gpr[7];
        const uint32_t core = a0 & 1u;
        auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 2: // sceSdQuit
        case 4: // sceSdInit
            m_block = {};
            m_voiceTransPending = {};
            setV0(0u);
            return true;
        case 5: // sceSdSetParam(entry, value)
            m_params[a0 & 0xFFFFu] = a1 & 0xFFFFu;
            setV0(0u);
            return true;
        case 6: // sceSdGetParam(entry)
        {
            const auto it = m_params.find(a0 & 0xFFFFu);
            setV0(it != m_params.end() ? it->second : 0u);
            return true;
        }
        case 7: // sceSdSetSwitch(entry, value)
            m_switches[a0 & 0xFFFFu] = a1;
            setV0(0u);
            return true;
        case 8: // sceSdGetSwitch(entry)
        {
            const auto it = m_switches.find(a0 & 0xFFFFu);
            setV0(it != m_switches.end() ? it->second : 0u);
            return true;
        }
        case 9: // sceSdSetAddr(entry, value)
            m_addrs[a0 & 0xFFFFu] = a1;
            setV0(0u);
            return true;
        case 10: // sceSdGetAddr(entry)
        {
            const auto it = m_addrs.find(a0 & 0xFFFFu);
            setV0(it != m_addrs.end() ? it->second : 0u);
            return true;
        }
        case 11: // sceSdSetCoreAttr(entry, value)
            m_coreAttrs[a0 & 0xFFFFu] = a1 & 0xFFFFu;
            setV0(0u);
            return true;
        case 12: // sceSdGetCoreAttr(entry)
        {
            const auto it = m_coreAttrs.find(a0 & 0xFFFFu);
            setV0(it != m_coreAttrs.end() ? it->second : 0u);
            return true;
        }
        case 13: // sceSdNote2Pitch
        case 14: // sceSdPitch2Note
            setV0(0x1000u);
            return true;
        case 15: // sceSdProcBatch(batch, returns, num)
        case 16: // sceSdProcBatchEx(batch, returns, num, voice)
            setV0(a2);
            return true;
        case 17: // sceSdVoiceTrans(chan, mode, iopaddr, spuaddr, size)
        {
            const uint32_t size = m_memory.read32(cpu.gpr[29] + 16u);
            const uint32_t spuAddr = std::min(a3, kSpuRamSize);
            const uint32_t length = std::min(size, kSpuRamSize - spuAddr);
            const uint32_t mode = a1 & kTransModeMask;
            if (mode == kTransModeWrite)
                (void)m_memory.readRam(a2, m_spuRam.data() + spuAddr, length);
            else if (mode == kTransModeRead)
                (void)m_memory.writeRam(a2, m_spuRam.data() + spuAddr, length);
            m_voiceTransPending[core] = true;
            setV0(size);
            return true;
        }
        case 18: // sceSdBlockTrans(chan, mode, iopaddr, size, [startaddr])
        {
            BlockTransfer &block = m_block[core];
            const uint32_t mode = a1 & kTransModeMask;
            if (mode == kTransModeStop)
            {
                block.active = false;
                setV0(0u);
                return true;
            }
            block.active = a3 >= kBlockBytes;
            block.loop = (a1 & kBlockLoop) != 0u;
            block.base = a2;
            block.size = a3 & ~(kBlockBytes - 1u);
            block.position = 0u;
            if (mode == kTransModeWriteFrom && block.size != 0u)
            {
                const uint32_t start = m_memory.read32(cpu.gpr[29] + 16u);
                if (start >= block.base && start < block.base + block.size)
                    block.position = (start - block.base) & ~(kBlockBytes - 1u);
            }
            block.nextCycle = currentCycle;
            if (m_logCount++ < 16u)
            {
                char text[160];
                std::snprintf(text, sizeof(text),
                              "[libsd] BlockTrans core=%u mode=0x%x addr=0x%x size=0x%x",
                              core, a1, a2, a3);
                m_host.log(LogLevel::Info, text);
            }
            setV0(0u);
            return true;
        }
        case 19: // sceSdVoiceTransStatus(chan, flag)
            setV0(1u);
            return true;
        case 20: // sceSdBlockTransStatus(chan, flag)
        {
            const BlockTransfer &block = m_block[core];
            if (!block.active)
            {
                setV0(0u);
                return true;
            }
            const uint32_t half = block.position >= block.size / 2u ? 1u : 0u;
            setV0((half << 24) | ((block.base + block.position) & 0x00FFFFFFu));
            return true;
        }
        case 21: // sceSdSetTransCallback
        case 22: // sceSdSetIRQCallback
        case 27: // sceSdSetSpu2IntrHandler
            setV0(0u);
            return true;
        case 26: // sceSdSetTransIntrHandler(chan, handler, arg)
        {
            Handler &handler = m_transHandler[core];
            const uint32_t previous = handler.function;
            handler = {a1, a2, cpu.gpr[28]};
            setV0(previous);
            return true;
        }
        case 28: // sceSdGetTransIntrHandlerArgument(chan)
            setV0(m_transHandler[core].argument);
            return true;
        case 29: // sceSdGetSpu2IntrHandlerArgument
            setV0(0u);
            return true;
        case 30: // sceSdStopTrans(chan)
            m_block[core].active = false;
            setV0(0u);
            return true;
        case 23: // sceSdSetEffectAttr
        case 24: // sceSdGetEffectAttr
        case 25: // sceSdClearEffectWorkArea
        case 31: // sceSdCleanEffectWorkArea
        case 32: // sceSdSetEffectMode
        case 33: // sceSdSetEffectModeParams
            setV0(0u);
            return true;
        default:
            return false;
        }
    }

    bool IopLibSd::consumeBlock(uint32_t core)
    {
        BlockTransfer &block = m_block[core];
        uint8_t raw[kBlockBytes];
        if (!m_memory.readRam(block.base + block.position, raw, sizeof(raw)))
            std::fill(std::begin(raw), std::end(raw), uint8_t{0});
        for (uint32_t i = 0; i < kBlockFrames; ++i)
        {
            m_scratch[i * 2u] = static_cast<int16_t>(raw[i * 2u] | (raw[i * 2u + 1u] << 8));
            m_scratch[i * 2u + 1u] = static_cast<int16_t>(raw[512u + i * 2u] | (raw[512u + i * 2u + 1u] << 8));
        }
        m_host.audioCorePcm(core, m_scratch.data(), kBlockFrames);

        int peak = 0;
        for (const int16_t sample : m_scratch)
            peak = std::max(peak, sample < 0 ? -static_cast<int>(sample) : static_cast<int>(sample));
        m_peak[core] = std::max(m_peak[core], peak);
        // ~10 s of core input per line.
        if ((++m_blocksPlayed[core] % 1875u) == 0u)
        {
            char text[160];
            std::snprintf(text, sizeof(text), "[libsd] core %u input: %u blocks, peak %d, host queue min %u frames, blocos pulados %u",
                          core, m_blocksPlayed[core], m_peak[core], static_cast<unsigned>(m_minQueued[core]), m_skippedBlocks[core]);
            m_skippedBlocks[core] = 0u;
            m_host.log(LogLevel::Info, text);
            m_peak[core] = 0;
            m_minQueued[core] = SIZE_MAX;
        }

        const uint32_t half = block.size / 2u;
        const uint32_t before = block.position;
        block.position += kBlockBytes;
        bool interrupt = false;
        if (before < half && block.position >= half)
            interrupt = true;
        if (block.position >= block.size)
        {
            interrupt = true;
            block.position = 0u;
            if (!block.loop)
                block.active = false;
        }
        return interrupt;
    }

    void IopLibSd::fireTransferInterrupt(uint32_t core, IopGuestExecutor &executor)
    {
        const Handler handler = m_transHandler[core];
        if (handler.function != 0u)
            (void)executor.executeGuestFunctionWithBudget(handler.function, core, handler.argument, 0u, 0u, handler.gp, 100000u);
    }

    bool IopLibSd::service(uint64_t currentCycle, IopGuestExecutor &executor)
    {
        bool fired = false;
        for (uint32_t core = 0; core < 2u; ++core)
        {
            if (m_voiceTransPending[core])
            {
                m_voiceTransPending[core] = false;
                fireTransferInterrupt(core, executor);
                fired = true;
            }

            // The SPU2 drains the buffer at exactly 48 kHz of IOP time. The ring is
            // tiny (a few ms per half) and the driver refills it from data the EE
            // sends once per frame, so reading ahead of that clock would only pick up
            // halves the driver has not written yet. Jitter is absorbed by the host.
            for (uint32_t n = 0; n < kMaxBlocksPerService && m_block[core].active; ++n)
            {
                BlockTransfer &block = m_block[core];
                if (currentCycle < block.nextCycle)
                    break;
                const uint64_t catchUp = kCyclesPerBlock * kMaxBlocksPerService;
                const uint64_t floorCycle = currentCycle > catchUp ? currentCycle - catchUp : 0u;
                if (block.nextCycle + kCyclesPerBlock < floorCycle)
                    m_skippedBlocks[core] += static_cast<uint32_t>((floorCycle - block.nextCycle) / kCyclesPerBlock);
                block.nextCycle = std::max(block.nextCycle + kCyclesPerBlock, floorCycle);
                size_t queued = 0u;
                if (m_host.audioCoreQueuedFrames(core, queued))
                    m_minQueued[core] = std::min(m_minQueued[core], queued);
                if (consumeBlock(core))
                {
                    fireTransferInterrupt(core, executor);
                    fired = true;
                    // Let the driver refill the half it was just handed.
                    break;
                }
            }
        }
        return fired;
    }

    uint64_t IopLibSd::nextEventCycle(uint64_t fallback) const noexcept
    {
        uint64_t next = fallback;
        for (const BlockTransfer &block : m_block)
        {
            if (block.active)
                next = std::min(next, block.nextCycle);
        }
        return next;
    }
}
